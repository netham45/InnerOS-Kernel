/*
 * hf_dirstream_host.c - core/include/hf_dirstream.h (the resumable directory stream of the PS5 hostfs readdir) against a synthetic FreeBSD 11 directory.
 * The fake "filesystem" hands out getdirentries chunks of up to 64 KiB of struct dirent (padded long reclen, whiteouts, fileno 0, "." and ".."), counts opens and reads, and
 * the checks are: every entry exactly once and in order through small caller buffers, through a caller that takes fewer entries than it was given, linear read count on a large
 * directory, no descriptor or buffer held between calls (an abandoned listing pins nothing), a fresh listing from the start, interleaved listings beyond the slot count, a
 * too-small buffer.
 * Output: one JSON line; exit status 0 = all checks passed.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hf_dirstream.h"

static int fails;
#define CHECK(c) do { if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

#define NFD 64
static struct { int used; char path[64]; long raw; } fds[NFD];
static long n_open, n_read, n_close, n_live_bufs;
static int td_a;

static long entries_of(const char *p) { return strcmp(p, "/big") == 0 ? 200000 : 700; }

/* The raw record number r of a directory with n real entries: 0 ".", 1 "..", then real entry k = (r-2)*3/4-ish: every fourth raw record after the start is junk (a whiteout, fileno 0). */
static int raw_rec(long r, long n, char *out, int *reclen, long *entry)
{
    struct hfds_dirent11 *d = (struct hfds_dirent11 *)out;
    long k;
    int nl;
    char name[300];

    *entry = -1;
    if (r == 0 || r == 1) {
        nl = (int)r + 1;
        memset(name, '.', nl);
        d->d_fileno = 2 + (unsigned)r;
        d->d_type = 4;
    } else if ((r - 2) % 4 == 3) {                  /* junk */
        if ((r - 2) / 4 * 3 >= n)
            return 0;
        nl = 5;
        memcpy(name, "junk0", 5);
        d->d_fileno = ((r - 2) / 4) % 2 ? 0 : 77;
        d->d_type = ((r - 2) / 4) % 2 ? 8 : 14;
    } else {
        k = (r - 2) / 4 * 3 + (r - 2) % 4;
        if (k >= n)
            return 0;
        *entry = k;
        nl = snprintf(name, sizeof(name), "e%07ld", k);
        if (k % 7 == 0)                              /* a long name */
            nl += snprintf(name + nl, sizeof(name) - nl, "_%0*d", 40 + (int)(k % 200), 1);
        d->d_fileno = 1000 + (unsigned)k;
        d->d_type = 8;
    }
    d->d_namlen = (unsigned char)nl;
    memcpy(d->d_name, name, nl);
    d->d_name[nl] = 0;
    *reclen = (8 + nl + 1 + 3) & ~3;
    if (r % 5 == 0)
        *reclen += 8 * (int)(r % 3);                 /* BFS-style padded reclen */
    d->d_reclen = (unsigned short)*reclen;
    return 1;
}

static int b_open(void *td, const char *path, int *fd)
{
    int i;

    (void)td;
    for (i = 0; i < NFD; i++)
        if (!fds[i].used) {
            fds[i].used = 1;
            fds[i].raw = 0;
            snprintf(fds[i].path, sizeof(fds[i].path), "%s", path);
            *fd = i;
            n_open++;
            return 0;
        }
    return 24;
}

static int b_read(void *td, const char *path, int fd, char *buf, int *got, lkl_s64 *base)
{
    long n = entries_of(fds[fd].path);
    int pos = 0, rl;
    long en;

    (void)td; (void)path;
    n_read++;
    CHECK(fds[fd].used);
    *base = fds[fd].raw;                /* the fake's directory offset is the raw record number */
    while (pos + 600 <= (int)HFDS_BUF && raw_rec(fds[fd].raw, n, buf + pos, &rl, &en)) {
        memset(buf + pos + 8 + (unsigned char)buf[pos + 7] + 1, 0, rl - (8 + (unsigned char)buf[pos + 7] + 1) > 0 ? rl - (8 + (unsigned char)buf[pos + 7] + 1) : 0);
        pos += rl;
        fds[fd].raw++;
    }
    *got = pos;
    return 0;
}

static int b_seek(void *td, int fd, lkl_s64 off) { (void)td; CHECK(fds[fd].used); fds[fd].raw = (long)off; return 0; }
static void b_close(void *td, int fd) { (void)td; CHECK(fds[fd].used); fds[fd].used = 0; n_close++; }
static void *b_alloc(lkl_u32 n) { n_live_bufs++; return malloc(n); }
static void b_release(void *p) { n_live_bufs--; free(p); }

static const struct hfds_ops ops = { b_open, b_read, b_seek, b_close, b_alloc, b_release };
static struct hfds ds;

/* One listing through callers' buffers of `len` bytes; the caller keeps at most `take` entries of each answer (0 = all).  Returns entries seen, -1 on error. */
static int live_fds(void)
{
    int i, n = 0;

    for (i = 0; i < NFD; i++)
        n += fds[i].used;
    return n;
}

static long list(void *td, const char *path, unsigned len, int take, long expect)
{
    char *buf = malloc(len);
    long idx = 0;
    int calls = 0;

    for (;;) {
        lkl_u32 count, used, eof, j;
        struct lkl_hfs_dirent *d = (struct lkl_hfs_dirent *)buf;
        int e = hfds_readdir(&ds, &ops, td, path, (lkl_u64)idx, buf, len, &count, &used, &eof), keep;

        CHECK(live_fds() == 0 && n_live_bufs == 0);

        if (e) {
            free(buf);
            return -1;
        }
        keep = take && (int)count > take ? take : (int)count;
        if (take > 1 && keep > 1 && (calls % 3) == 1)
            keep = 1 + (int)(calls % (unsigned)keep);
        for (j = 0; j < (lkl_u32)keep; j++) {
            char want[16];

            snprintf(want, sizeof(want), "e%07ld", idx);
            CHECK(strncmp(d->name, want, 8) == 0);
            CHECK(d->namlen >= 8 && d->reclen % 8 == 0 && d->reclen >= sizeof(*d) + d->namlen + 1);
            CHECK(d->ino == 1000 + (lkl_u64)idx);
            d = (struct lkl_hfs_dirent *)((char *)d + d->reclen);
            idx++;
        }
        calls++;
        if (eof && keep == (int)count)
            break;
        if (calls > 2000000) {
            idx = -1;
            break;
        }
    }
    free(buf);
    CHECK(idx == expect);
    return idx;
}

int main(void)
{
    long big = entries_of("/big");
    int i;
    char p[16];

    /* 1: a large directory through small buffers: reads linear in the number of calls, not quadratic in the directory */
    n_open = n_read = 0;
    CHECK(list(&td_a, "/big", 4096, 0, big) == big);
    CHECK(n_read <= n_open + big / 500 + 8);        /* one chunk per call; a re-read from the start would be millions */

    /* 2: the caller keeps fewer entries than it was given (asks for a position behind the last returned one) */
    n_open = n_read = 0;
    CHECK(list(&td_a, "/big", 4096, 5, big) == big);
    CHECK(n_read <= n_open + big / 500 + 8);

    /* 3: a listing abandoned half way (its process may be gone) holds nothing; a fresh one starts from the beginning */
    {
        char buf[4096];
        lkl_u32 c, u, e, k;
        lkl_u64 at = 0;

        for (k = 0; k < 200; k++) {
            CHECK(hfds_readdir(&ds, &ops, &td_a, "/big", at, buf, sizeof(buf), &c, &u, &e) == 0 && c > 0 && !e);
            at += c;
        }
        CHECK(live_fds() == 0 && n_live_bufs == 0);
    }
    CHECK(list(&td_a, "/big", 4096, 0, big) == big);

    /* 4: more concurrent listings than slots, interleaved, each complete */
    {
        char *bufs[8];
        long idx[8] = { 0 };
        int done[8] = { 0 }, left = 8;

        for (i = 0; i < 8; i++) {
            bufs[i] = malloc(2048);
            snprintf(p, sizeof(p), "/s%d", i);
        }
        while (left) {
            for (i = 0; i < 8; i++) {
                lkl_u32 c, u, e, j;
                struct lkl_hfs_dirent *d;

                if (done[i])
                    continue;
                snprintf(p, sizeof(p), "/s%d", i);
                CHECK(hfds_readdir(&ds, &ops, &td_a, p, (lkl_u64)idx[i], bufs[i], 2048, &c, &u, &e) == 0);
                d = (struct lkl_hfs_dirent *)bufs[i];
                for (j = 0; j < c; j++) {
                    char want[16];

                    snprintf(want, sizeof(want), "e%07ld", idx[i]);
                    CHECK(strncmp(d->name, want, 8) == 0);
                    idx[i]++;
                    d = (struct lkl_hfs_dirent *)((char *)d + d->reclen);
                }
                if (e) {
                    done[i] = 1;
                    left--;
                }
            }
        }
        for (i = 0; i < 8; i++) {
            CHECK(idx[i] == 700);
            free(bufs[i]);
        }
        CHECK(live_fds() == 0 && n_live_bufs == 0);
    }

    /* 5: a first entry that does not fit the caller's buffer */
    {
        char tiny[16];
        lkl_u32 c, u, e;

        CHECK(hfds_readdir(&ds, &ops, &td_a, "/s1", 0, tiny, sizeof(tiny), &c, &u, &e) == HFDS_EINVAL);
    }
    CHECK(live_fds() == 0 && n_live_bufs == 0);
    printf("{\"test\":\"hf_dirstream_host\",\"opens\":%ld,\"reads\":%ld,\"closes\":%ld,\"fails\":%d}\n", n_open, n_read, n_close, fails);
    return fails ? 1 : 0;
}
