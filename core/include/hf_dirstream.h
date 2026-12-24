/*
 * hf_dirstream.h - resumable directory reads over a descriptor, for backends whose readdir takes the host's order and a position number (struct lkl_host_fs_ops.readdir).
 *
 * The ops are stateless by contract (path, first): a naive backend reopens the directory and skips `first` entries on every call, which is quadratic over a large directory.  This
 * remembers, for a few listings, only where a chunk of dirents starts: its directory offset and the number of its first entry.  A call whose `first` lies at or after that entry seeks
 * there and reads on.  Nothing is held between calls - no descriptor, no buffer, no owner - so a listing that is abandoned, or whose process is gone, pins nothing; its slot is simply
 * overwritten.  A position is a hint: with none (first == 0, a path that is too long, an evicted slot) the read is the stateless one (open, skip, close).
 * Freestanding: the backend supplies open/read/seek/close/alloc; no libc.
 *
 * Entry numbering is the backend contract's: "." and ".." and whiteouts and entries with d_fileno 0 are not numbered.
 */
#ifndef HF_DIRSTREAM_H
#define HF_DIRSTREAM_H

#include "lkl_host_fs.h"

#define HFDS_BUF   65536u              /* one chunk: BFS refuses a directory read of less than 64 KiB */
#define HFDS_NCUR  8
#define HFDS_PATH  512
#define HFDS_DT_WHT 14
#define HFDS_EINVAL 22
#define HFDS_ENOMEM 12

struct hfds_dirent11 { lkl_u32 d_fileno; lkl_u16 d_reclen; lkl_u8 d_type, d_namlen; char d_name[]; };

struct hfds_ops {
    int (*open)(void *td, const char *path, int *fd);                  /* errno */
    /* The next chunk of up to HFDS_BUF bytes of FreeBSD 11 dirents; *got = 0 at the end; *base = the directory offset the chunk was read at; errno. */
    int (*read)(void *td, const char *path, int fd, char *buf, int *got, lkl_s64 *base);
    int (*seek)(void *td, int fd, lkl_s64 off);                        /* to an offset an earlier read gave as *base; errno */
    void (*close)(void *td, int fd);
    void *(*alloc)(lkl_u32 n);
    void (*release)(void *p);
};

struct hfds_pos {
    lkl_s64 off;                       /* the directory offset of a chunk */
    lkl_u64 first;                     /* the number of its first entry */
    lkl_u64 stamp;                     /* 0 = free */
    char path[HFDS_PATH];
};

struct hfds {
    lkl_u32 lock;
    lkl_u32 pad;
    lkl_u64 clock;
    struct hfds_pos pos[HFDS_NCUR];
};

static inline int hfds_same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static inline void hfds_lock(struct hfds *s) { while (__atomic_exchange_n(&s->lock, 1, __ATOMIC_ACQUIRE)) ; }
static inline void hfds_unlock(struct hfds *s) { __atomic_store_n(&s->lock, 0, __ATOMIC_RELEASE); }

static inline int hfds_readdir(struct hfds *s, const struct hfds_ops *o, void *td, const char *path, lkl_u64 first, void *out, lkl_u32 len,
                               lkl_u32 *count, lkl_u32 *used, lkl_u32 *eof)
{
    struct hfds_pos *from = NULL, *v;
    lkl_u64 idx = 0, chunk_first = 0, from_stamp = 0;
    lkl_s64 off0 = 0, chunk_off = 0;
    lkl_u32 n = 0, off = 0, plen = 0;
    int e, full = 0, fd, i, got = 0, pos = 0;
    char *buf;

    *count = *used = *eof = 0;
    while (plen < HFDS_PATH && path[plen])
        plen++;
    if (first > 0 && plen < HFDS_PATH) {
        hfds_lock(s);
        for (i = 0; i < HFDS_NCUR; i++) {
            struct hfds_pos *c = &s->pos[i];

            if (c->stamp && c->first <= first && (from == NULL || c->first > from->first) && hfds_same(c->path, path))
                from = c;
        }
        if (from != NULL) {
            off0 = from->off;
            idx = from->first;
            from_stamp = from->stamp;
        }
        hfds_unlock(s);
    }
    e = o->open(td, path, &fd);
    if (e)
        return e;
    buf = o->alloc(HFDS_BUF);
    if (buf == NULL)
        e = HFDS_ENOMEM;
    if (e == 0 && from != NULL)
        e = o->seek(td, fd, off0);
    while (e == 0) {
        if (pos >= got) {              /* the chunk (or the lack of one) is spent: the next one starts at entry idx */
            lkl_s64 base = 0;

            if (n > 0)
                break;                 /* answer what this chunk gave: a caller that takes fewer entries than it was given then still asks inside this chunk */
            e = o->read(td, path, fd, buf, &got, &base);
            if (e)
                break;
            if (got <= 0) {
                *eof = 1;
                break;
            }
            chunk_off = base;
            chunk_first = idx;
            pos = 0;
        }
        while (pos < got) {
            struct hfds_dirent11 *d = (struct hfds_dirent11 *)(buf + pos);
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
    if (plen < HFDS_PATH) {
        hfds_lock(s);
        /* This listing's slot (if nobody took it meanwhile), else a free one, else the least recently used. */
        v = from != NULL && from->stamp == from_stamp ? from : NULL;
        if (e == 0 && !*eof) {
            for (i = 0; v == NULL && i < HFDS_NCUR; i++)
                if (s->pos[i].stamp == 0)
                    v = &s->pos[i];
            if (v == NULL)
                for (i = 0, v = &s->pos[0]; i < HFDS_NCUR; i++)
                    if (s->pos[i].stamp < v->stamp)
                        v = &s->pos[i];
            v->off = chunk_off;
            v->first = chunk_first;
            v->stamp = ++s->clock;
            for (i = 0; i <= (int)plen; i++)
                v->path[i] = path[i];
        } else if (v != NULL) {
            v->stamp = 0;              /* the listing ended */
        }
        hfds_unlock(s);
    }
    if (buf != NULL)
        o->release(buf);
    o->close(td, fd);
    if (e)
        return e;
    *count = n;
    *used = off;
    return 0;
}

#endif /* HF_DIRSTREAM_H */
