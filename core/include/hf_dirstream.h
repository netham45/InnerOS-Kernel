/*
 * hf_dirstream.h - resumable directory reads over a descriptor, for backends whose readdir takes the host's order and a position number (struct lkl_host_fs_ops.readdir).
 *
 * The ops are stateless by contract (path, first): a naive backend reopens the directory and skips `first` entries on every call, which is quadratic over a large directory.  This keeps
 * a few open directory descriptors, each with the chunk of FreeBSD 11 dirents it last read, keyed by (owner, path).  A call whose `first` lies in or after the cursor's current chunk
 * continues on the same descriptor: it re-walks at most that one chunk (a guest that took fewer entries than it was given asks for a position a little behind), then reads on.  A
 * call with first == 0, a position before the chunk, or no cursor starts afresh (so a second listing never sees a stale chunk).  A cursor ends at end of directory or on error; a
 * listing abandoned half way leaves its descriptor until a later listing needs the slot (at most HFDS_NCUR descriptors).  Without a free slot, or for a path that is too long, the read
 * is the stateless one (open, skip, close).  Freestanding: the backend supplies open/read/close/alloc/owner; no libc.
 *
 * Entry numbering is the backend contract's: "." and ".." and whiteouts and entries with d_fileno 0 are not numbered.
 */
#ifndef HF_DIRSTREAM_H
#define HF_DIRSTREAM_H

#include "lkl_host_fs.h"

#define HFDS_BUF   65536u              /* one chunk: BFS refuses a directory read of less than 64 KiB */
#define HFDS_NCUR  4
#define HFDS_PATH  512
#define HFDS_DT_WHT 14
#define HFDS_EINVAL 22
#define HFDS_ENOMEM 12

struct hfds_dirent11 { lkl_u32 d_fileno; lkl_u16 d_reclen; lkl_u8 d_type, d_namlen; char d_name[]; };

struct hfds_ops {
    int (*open)(void *td, const char *path, int *fd);                  /* errno */
    int (*read)(void *td, const char *path, int fd, char *buf, int *got);             /* next chunk of up to HFDS_BUF bytes of FreeBSD 11 dirents; *got = 0 at the end; errno */
    void (*close)(void *td, int fd);
    void *(*alloc)(lkl_u32 n);
    void (*release)(void *p);
    void *(*owner)(void *td);                                          /* whose descriptor table td's descriptors live in */
};

#define HFDS_FREE 0
#define HFDS_IDLE 1
#define HFDS_BUSY 2

struct hfds_cur {
    int state, fd, got, pad;
    void *owner;
    char *buf;
    lkl_u64 chunk_first;               /* the number of the first entry of buf */
    lkl_u64 stamp;
    char path[HFDS_PATH];
};

struct hfds {
    lkl_u32 lock;
    lkl_u32 pad;
    lkl_u64 clock;
    struct hfds_cur cur[HFDS_NCUR];
};

static inline int hfds_same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static inline int hfds_copy(char *dst, const char *src)
{
    int i;

    for (i = 0; i < HFDS_PATH; i++) {
        dst[i] = src[i];
        if (src[i] == 0)
            return 1;
    }
    return 0;                          /* too long */
}

static inline void hfds_lock(struct hfds *s) { while (__atomic_exchange_n(&s->lock, 1, __ATOMIC_ACQUIRE)) ; }
static inline void hfds_unlock(struct hfds *s) { __atomic_store_n(&s->lock, 0, __ATOMIC_RELEASE); }

/* Drop a cursor's descriptor and chunk (it is BUSY, ours). */
static inline void hfds_drop(const struct hfds_ops *o, void *td, struct hfds_cur *c, int have_fd)
{
    if (have_fd)
        o->close(td, c->fd);
    if (c->buf)
        o->release(c->buf);
    c->buf = NULL;
    c->got = 0;
}

static inline int hfds_readdir(struct hfds *s, const struct hfds_ops *o, void *td, const char *path, lkl_u64 first, void *out, lkl_u32 len,
                               lkl_u32 *count, lkl_u32 *used, lkl_u32 *eof)
{
    struct hfds_cur local, *c = NULL;
    void *own = o->owner(td);
    lkl_u64 idx;
    lkl_u32 n = 0, off = 0;
    int e = 0, full = 0, pos = 0, fresh = 1, have_fd = 0, i, cached, pathok;

    *count = *used = *eof = 0;
    local.path[0] = 0;
    pathok = hfds_copy(local.path, path);
    if (pathok) {
        hfds_lock(s);
        if (first > 0)
            for (i = 0; i < HFDS_NCUR; i++)
                if (s->cur[i].state == HFDS_IDLE && s->cur[i].owner == own && s->cur[i].chunk_first <= first && s->cur[i].buf != NULL && hfds_same(s->cur[i].path, path)) {
                    c = &s->cur[i];
                    fresh = 0;
                    break;
                }
        if (c == NULL) {               /* a slot for a new stream: one of this path (stale), a free one, else the oldest of this owner */
            struct hfds_cur *v = NULL;

            for (i = 0; i < HFDS_NCUR; i++)
                if (s->cur[i].state == HFDS_IDLE && s->cur[i].owner == own && hfds_same(s->cur[i].path, path)) {
                    v = &s->cur[i];
                    break;
                }
            for (i = 0; v == NULL && i < HFDS_NCUR; i++)
                if (s->cur[i].state == HFDS_FREE)
                    v = &s->cur[i];
            for (i = 0; v == NULL && i < HFDS_NCUR; i++)
                if (s->cur[i].state == HFDS_IDLE && s->cur[i].owner == own && (v == NULL || s->cur[i].stamp < v->stamp))
                    v = &s->cur[i];
            c = v;
        }
        if (c != NULL) {
            int was_idle = c->state == HFDS_IDLE;

            c->state = HFDS_BUSY;
            hfds_unlock(s);
            if (fresh && was_idle) {
                hfds_drop(o, td, c, 1);
            }
        } else
            hfds_unlock(s);
    }
    cached = c != NULL;
    if (!cached)
        c = &local;
    if (fresh) {
        c->owner = own;
        c->buf = NULL;
        c->got = 0;
        c->chunk_first = 0;
        if (!hfds_copy(c->path, path))
            c->path[0] = 0;
        e = o->open(td, path, &c->fd);
        if (e == 0)
            have_fd = 1;
    } else
        have_fd = 1;
    if (e == 0 && c->buf == NULL) {
        c->buf = o->alloc(HFDS_BUF);
        if (c->buf == NULL)
            e = HFDS_ENOMEM;
    }
    idx = c->chunk_first;
    while (e == 0) {
        int got = c->got;

        if (pos >= got) {              /* the chunk (or the lack of one) is spent: the next one starts at entry idx */
            if (n > 0)
                break;                 /* answer what this chunk gave: a caller that takes fewer entries than it was given then still asks inside this chunk */
            e = o->read(td, path, c->fd, c->buf, &got);
            if (e)
                break;
            if (got <= 0) {
                *eof = 1;
                break;
            }
            c->got = got;
            c->chunk_first = idx;
            pos = 0;
        }
        while (pos < got) {
            struct hfds_dirent11 *d = (struct hfds_dirent11 *)(c->buf + pos);
            struct lkl_hfs_dirent *r;
            lkl_u32 rec, nl, k;

            if (d->d_reclen == 0) {
                pos = got;
                break;
            }
            pos += d->d_reclen;
            if (d->d_fileno == 0 || d->d_type == HFDS_DT_WHT)
                continue;
            nl = d->d_namlen;
            if ((nl == 1 && d->d_name[0] == '.') || (nl == 2 && d->d_name[0] == '.' && d->d_name[1] == '.'))
                continue;
            if (idx < first) {
                idx++;
                continue;
            }
            rec = (lkl_u32)((sizeof(*r) + nl + 1 + 7) & ~7u);
            if (off + rec > len) {
                full = 1;              /* not stored: the next call starts with it (it is still in the chunk) */
                break;
            }
            r = (struct lkl_hfs_dirent *)((char *)out + off);
            r->ino = d->d_fileno;
            r->reclen = rec;
            r->type = d->d_type;
            r->namlen = (lkl_u8)nl;
            r->pad = 0;
            for (k = 0; k < nl; k++)
                r->name[k] = d->d_name[k];
            for (k = nl; k < rec - sizeof(*r); k++)
                r->name[k] = 0;
            off += rec;
            n++;
            idx++;
        }
        if (full)
            break;
    }
    if (e == 0 && n == 0 && full)
        e = HFDS_EINVAL;               /* the first entry does not fit the caller's buffer */
    if (e == 0 && !*eof && cached) {
        hfds_lock(s);                  /* keep the stream for the next call */
        c->stamp = ++s->clock;
        c->state = HFDS_IDLE;
        hfds_unlock(s);
    } else {
        hfds_drop(o, td, c, have_fd);
        if (cached) {
            hfds_lock(s);
            c->state = HFDS_FREE;
            hfds_unlock(s);
        }
    }
    if (e)
        return e;
    *count = n;
    *used = off;
    return 0;
}

#endif /* HF_DIRSTREAM_H */
