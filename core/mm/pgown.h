/*
 * pgown.h - the physical-page ownership ledger (diagnostic only: it logs, it never changes what the core does).
 *
 * The core hands physical pages out to several owners that must never share one: guest RAM frames, the page-table reserve (and its node array), page-table pages in use by a pmap.  Guest frames the GPU server
 * maps (core/dev/dev_gpu.c: guest-page storage, Venus guest-memory blobs, pool chunks) move GUEST -> GPU while it may map them and back when it proved it no longer can.  Memory the
 * core only maps (window pages of shared-memory objects, direct-memory BO pages) must lie OUTSIDE the donated runs.  The ledger holds one 32-bit word per 4 KiB page of the donated runs: class, owner and the
 * call site of the last transition.  Every transition and every native mapping is checked against it:
 *
 *   claim/release   a page moves from one class to another (FREE -> GUEST at RAM take, RESERVE -> PT at a page-table allocation, ...); the page must be in the class the transition starts from.
 *   expect          a mapping of the page needs it to be in one of a set of classes (a guest leaf must map a GUEST page, never a page-table page or the reserve).
 *   untracked       a page of a window or a BO must not be a donated page at all.
 *   pt_check        a page-table page found in a tree, freed from one, must be a PT page owned by that pmap.
 *   alias           two live window slots covering the same memory (reported by window.c).
 *
 * A violation never stops anything: it is stored in a small lock-free ring (the mm and fault paths must not print) and written as ONE `ps5: pgown VIOLATION` line by lkl_pgown_flush(), which the once-a-second
 * trail carrier calls.  Lines are rate limited; the counters survive.  Cost: one array load per mapped page, one CAS per page-table page or RAM frame taken.  Position independent, no libc.
 */
#ifndef LKL_PGOWN_H
#define LKL_PGOWN_H

#ifndef LKL_PGOWN
#define LKL_PGOWN 1
#endif

enum lkl_pgown_class {
    PGO_FREE = 0,       /* donated, not claimed by anything yet */
    PGO_GUEST = 1,      /* a guest RAM frame */
    PGO_RESERVE = 2,    /* a page of the private page-table reserve, on the free list */
    PGO_META = 3,       /* the reserve's node array */
    PGO_PT = 4,         /* a page-table page in use (owner = its pmap) */
    PGO_GPU = 5,        /* a guest frame the GPU server maps (still the guest's page; released only on the server's proof) */
    PGO_CLASSES = 6
};
#define PGO_BIT(c) (1u << (c))

struct lkl_pgown_run {
    unsigned long long pa, bytes;
};

struct lkl_pgown_stats {
    unsigned long long armed_pages, claims, releases, checks, violations, dropped, lines;
};

/* The 12-bit owner id of an object (a pmap): never 0. */
unsigned lkl_pgown_owner(const void *object);

#if LKL_PGOWN
/* The ledger's size for these runs: 4 bytes per 4 KiB page. */
unsigned long long lkl_pgown_bytes(const struct lkl_pgown_run *runs, unsigned n);
/* Start tracking the donated runs (every page FREE), the ledger in `mem` (lkl_pgown_bytes of it, write-back memory the caller keeps until the disarm: on the PS5 the donation's own tail), or in the
 * kernel heap when mem is NULL.  A no-op when already armed or when memory is short (the detector is then simply off). */
void lkl_pgown_arm(const struct lkl_pgown_run *runs, unsigned n, void *mem);
/* Stop tracking (a heap ledger is freed). */
void lkl_pgown_disarm(void);
int lkl_pgown_armed(void);
/* Move [pa, pa + bytes) from class `from` to `to` for `owner`; every page not in `from` is a violation (kind `what`). */
void lkl_pgown_claim(const char *what, unsigned long long pa, unsigned long long bytes, unsigned from, unsigned to, unsigned owner, const char *site, int line);
/* Move a range back; the pages must be in class `from` (and, for owner != 0, owned by it). */
void lkl_pgown_release(const char *what, unsigned long long pa, unsigned long long bytes, unsigned from, unsigned to, unsigned owner, const char *site, int line);
/* A native mapping of [pa, pa + bytes): every tracked page must be in one of `mask` (PGO_BIT classes). */
void lkl_pgown_expect(const char *what, unsigned long long pa, unsigned long long bytes, unsigned mask, unsigned owner, const char *site, int line);
/* A window / BO page: it must NOT be a tracked (donated) page. */
void lkl_pgown_untracked(const char *what, unsigned long long pa, const char *site, int line);
/* Give a PT page its owner after allocation; check owner on later sight. */
void lkl_pgown_pt_assign(unsigned long long pa, unsigned owner, const char *site, int line);
void lkl_pgown_pt_check(const char *what, unsigned long long pa, unsigned owner, const char *site, int line);
/* Two live windows cover the same memory (a, b = slot ids, bytes the overlap). */
void lkl_pgown_alias(const char *what, unsigned long long a, unsigned long long b, unsigned long long bytes, const char *site, int line);
/* Write the pending violations to the ring log (at most a few lines per call).  Never from a path that holds the lease, a PTL or a pmap lock. */
void lkl_pgown_flush(void);
void lkl_pgown_stats_get(struct lkl_pgown_stats *out);
/* The class of the page of `pa` (PGO_CLASSES when it is not tracked). */
unsigned lkl_pgown_class_of(unsigned long long pa);
#else
static inline unsigned long long lkl_pgown_bytes(const struct lkl_pgown_run *r, unsigned n) { (void)r; (void)n; return 0; }
static inline void lkl_pgown_arm(const struct lkl_pgown_run *r, unsigned n, void *m) { (void)r; (void)n; (void)m; }
static inline void lkl_pgown_disarm(void) {}
static inline int lkl_pgown_armed(void) { return 0; }
static inline void lkl_pgown_claim(const char *w, unsigned long long p, unsigned long long b, unsigned f, unsigned t, unsigned o, const char *s, int l) { (void)w; (void)p; (void)b; (void)f; (void)t; (void)o; (void)s; (void)l; }
static inline void lkl_pgown_release(const char *w, unsigned long long p, unsigned long long b, unsigned f, unsigned t, unsigned o, const char *s, int l) { (void)w; (void)p; (void)b; (void)f; (void)t; (void)o; (void)s; (void)l; }
static inline void lkl_pgown_expect(const char *w, unsigned long long p, unsigned long long b, unsigned m, unsigned o, const char *s, int l) { (void)w; (void)p; (void)b; (void)m; (void)o; (void)s; (void)l; }
static inline void lkl_pgown_untracked(const char *w, unsigned long long p, const char *s, int l) { (void)w; (void)p; (void)s; (void)l; }
static inline void lkl_pgown_pt_assign(unsigned long long p, unsigned o, const char *s, int l) { (void)p; (void)o; (void)s; (void)l; }
static inline void lkl_pgown_pt_check(const char *w, unsigned long long p, unsigned o, const char *s, int l) { (void)w; (void)p; (void)o; (void)s; (void)l; }
static inline void lkl_pgown_alias(const char *w, unsigned long long a, unsigned long long b, unsigned long long n, const char *s, int l) { (void)w; (void)a; (void)b; (void)n; (void)s; (void)l; }
static inline void lkl_pgown_flush(void) {}
static inline void lkl_pgown_stats_get(struct lkl_pgown_stats *o) { (void)o; }
static inline unsigned lkl_pgown_class_of(unsigned long long pa) { (void)pa; return PGO_CLASSES; }
#endif

#define PGO_HERE __func__, __LINE__

#endif
