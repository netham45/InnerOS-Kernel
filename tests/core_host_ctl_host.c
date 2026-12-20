/* Host test of the host view ops (core/entry/host_ctl.c) against a mocked process table, memory and physical memory. */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stddef.h>
#include "lkl_keep.h"
#include "lkl_host.h"
#include "lkl_host_backend.h"

struct lkl_kimports lkl_core_imports;
struct lkl_host_operations lkl_core_host_ops;
int (*lkl_win_phys_hook)(lkl_u64 addr, lkl_u32 prot, lkl_u64 *pa);
int lkl_win_is_phys(lkl_u64 addr) { return addr - LKL_HOST_PHYS_ALIAS_BASE < LKL_HOST_PHYS_ALIAS_LEN; }

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECK_EQ(a, b) do { long long _a = (long long)(a), _b = (long long)(b); checks++; if (_a != _b) { fails++; printf("FAIL %s:%d: %s == %s (%lld vs %lld)\n", __FILE__, __LINE__, #a, #b, _a, _b); } } while (0)

/* ---- the mock host ---------------------------------------------------------------------------------------------------------------------------------------- */
struct mproc { lkl_u32 pid; const char *name; lkl_u32 state, nthreads; int nmaps; const char *extra_name, *extra_val; };
static struct mproc procs[] = {
    { 1, "init", LKL_HOST_PS_NORMAL, 1, 3, NULL, NULL },
    { 42, "game", LKL_HOST_PS_NORMAL, 17, 20, "titleid", "CUSA00001" },
    { 77, "zomb", LKL_HOST_PS_ZOMBIE, 0, 0, NULL, NULL },
};
#define NPROCS 3
static unsigned char phys_mem[65536];
static lkl_u64 map_gen = 5;
static int map_bump_after_call;      /* bump the stamp after this many proc_maps calls (0 = never) */
static int maps_calls;
static lkl_u32 active_pid;
static int phys_calls;

static struct mproc *find(lkl_u32 pid) { for (int i = 0; i < NPROCS; i++) if (procs[i].pid == pid) return &procs[i]; return NULL; }

static int m_mem(struct lkl_host_mem_info *o)
{
    o->valid = LKL_HOST_MEM_V_TOTAL | LKL_HOST_MEM_V_FREE | LKL_HOST_MEM_V_WIRED;
    o->page_size = 4096; o->total_pages = 1000; o->free_pages = 400; o->wired_pages = 100;
    o->npools = 2;
    strcpy(o->pool[0].name, "direct"); o->pool[0].valid = LKL_HOST_POOL_V_FREE | LKL_HOST_POOL_V_LARGEST; o->pool[0].free = 1 << 20; o->pool[0].largest = 1 << 18;
    strcpy(o->pool[1].name, "flexible"); o->pool[1].valid = LKL_HOST_POOL_V_TOTAL; o->pool[1].total = 7 << 20;
    return 0;
}
static int m_list(lkl_u32 skip, lkl_u32 *pids, lkl_u32 max, lkl_u32 *total)
{
    *total = NPROCS;
    for (lkl_u32 i = skip; i < NPROCS && i - skip < max; i++) pids[i - skip] = procs[i].pid;
    return 0;
}
static int m_info(lkl_u32 pid, struct lkl_host_proc_info *o)
{
    struct mproc *p = find(pid);
    if (!p) return LKL_ESRCH;
    o->pid = pid; o->state = p->state; o->nthreads = p->nthreads; strcpy(o->name, p->name);
    strcpy(o->mem[0].name, "flexible"); o->mem[0].bytes = 1111;
    strcpy(o->mem[1].name, "direct"); o->mem[1].bytes = 2222;
    o->nmem = 2;
    if (p->extra_name) { strcpy(o->extra[0].name, p->extra_name); strcpy(o->extra[0].value, p->extra_val); o->nextra = 1; }
    return 0;
}
static int m_maps(lkl_u32 pid, lkl_u32 skip, struct lkl_host_map_entry *e, lkl_u32 max, lkl_u32 *n, lkl_u32 *total, lkl_u64 *gen)
{
    struct mproc *p = find(pid);
    if (!p) return LKL_ESRCH;
    maps_calls++;
    if (map_bump_after_call && maps_calls == map_bump_after_call) map_gen++;
    *total = p->nmaps; *gen = map_gen; *n = 0;
    for (int i = skip; i < p->nmaps && *n < max; i++, (*n)++) {
        memset(&e[*n], 0, sizeof(e[*n]));
        e[*n].start = 0x1000ull * (i + 1); e[*n].end = e[*n].start + 0x1000; e[*n].offset = i; e[*n].prot = i & 7; e[*n].flags = i & 1;
        snprintf(e[*n].name, sizeof(e[*n].name), "[m%d]", i);
    }
    return 0;
}
static int m_aget(lkl_u32 *pid, char name[LKL_HOST_NAME_MAX]) { if (!active_pid) return LKL_ENOENT; *pid = active_pid; strcpy(name, find(active_pid)->name); return 0; }
static int m_aset(lkl_u32 pid) { if (!find(pid)) return LKL_ESRCH; active_pid = pid; return 0; }
static int m_pinfo(lkl_u64 *max, lkl_u64 *base) { *max = sizeof(phys_mem); *base = 0xfffff80000000000ull; return 0; }
static int m_pageok(lkl_u64 pa) { return (pa < sizeof(phys_mem) && pa != 0x3000) ? 0 : LKL_ENXIO; }
static int m_pread(lkl_u64 pa, void *buf, lkl_u32 len) { phys_calls++; if (pa + len > sizeof(phys_mem)) return LKL_EFAULT; memcpy(buf, phys_mem + pa, len); return 0; }
static int m_pwrite(lkl_u64 pa, const void *buf, lkl_u32 len) { phys_calls++; if (pa + len > sizeof(phys_mem)) return LKL_EFAULT; memcpy(phys_mem + pa, buf, len); return 0; }

static struct lkl_host_backend full = { sizeof(struct lkl_host_backend), LKL_HOST_BACKEND_VERSION, "mock",
    m_mem, m_list, m_info, m_maps, m_aget, m_aset, m_pinfo, m_pread, m_pwrite };

/* ---- the user flavour: copy functions that count and can fail ------------------------------------------------------------------------------------------------ */
static int cin_fail, cout_fail, ncin, ncout;
static int c_in(void *d, const void *s, unsigned long n) { ncin++; if (cin_fail) return LKL_EFAULT; memcpy(d, s, n); return 0; }
static int c_out(void *d, const void *s, unsigned long n) { ncout++; if (cout_fail) return LKL_EFAULT; memcpy(d, s, n); return 0; }

static int K(unsigned op, void *a) { return lkl_host_ctl(op, a, LKL_CALL_KERNEL, NULL, NULL); }
static int U(unsigned op, void *a) { return lkl_host_ctl(op, a, LKL_CALL_USER, c_in, c_out); }
#define INIT(a) do { memset(&(a), 0, sizeof(a)); (a).size = sizeof(a); } while (0)

static void test_mem(void)
{
    struct lkl_ctl_host_mem_args a;
    for (int user = 0; user < 2; user++) {
        INIT(a);
        CHECK_EQ(user ? U(LKL_CTL_HOST_MEM, &a) : K(LKL_CTL_HOST_MEM, &a), 0);
        CHECK_EQ(a.info.page_size, 4096); CHECK_EQ(a.info.free_pages, 400); CHECK_EQ(a.info.wired_pages, 100); CHECK_EQ(a.info.total_pages, 1000);
        CHECK_EQ(a.info.npools, 2); CHECK(!strcmp(a.info.pool[0].name, "direct")); CHECK_EQ(a.info.pool[0].largest, 1 << 18);
        CHECK_EQ(a.info.pool[1].total, 7 << 20);
    }
    INIT(a); a.flags = 1; CHECK_EQ(K(LKL_CTL_HOST_MEM, &a), LKL_EINVAL);
    INIT(a); a.size = 8; CHECK_EQ(K(LKL_CTL_HOST_MEM, &a), LKL_EINVAL);
    INIT(a); cin_fail = 1; CHECK_EQ(U(LKL_CTL_HOST_MEM, &a), LKL_EFAULT); cin_fail = 0;
    INIT(a); cout_fail = 1; CHECK_EQ(U(LKL_CTL_HOST_MEM, &a), LKL_EFAULT); cout_fail = 0;
    CHECK_EQ(K(LKL_CTL_HOST_MEM, NULL), LKL_EINVAL);
}

static void test_phys(void)
{
    struct lkl_ctl_host_phys_info_args pi; struct lkl_ctl_host_phys_args a;
    unsigned char buf[4096], big[8192];
    INIT(pi);
    CHECK_EQ(K(LKL_CTL_HOST_PHYS_INFO, &pi), 0);
    CHECK_EQ(pi.phys_max, sizeof(phys_mem)); CHECK_EQ(pi.dmap_base, 0xfffff80000000000ull);
    CHECK_EQ(pi.alias_base, LKL_HOST_PHYS_ALIAS_BASE); CHECK_EQ(pi.alias_len, LKL_HOST_PHYS_ALIAS_LEN);
    CHECK_EQ(pi.caps, LKL_HOST_PHYS_C_READ | LKL_HOST_PHYS_C_WRITE);
    for (int i = 0; i < (int)sizeof(phys_mem); i++) phys_mem[i] = (unsigned char)(i * 7 + (i >> 8));
    for (int user = 0; user < 2; user++) {
        INIT(a); a.pa = 0x1234; a.buf = (unsigned long)buf; a.len = 3000; memset(buf, 0, sizeof(buf)); phys_calls = 0;
        CHECK_EQ(user ? U(LKL_CTL_HOST_PHYS_READ, &a) : K(LKL_CTL_HOST_PHYS_READ, &a), 0);
        CHECK(!memcmp(buf, phys_mem + 0x1234, 3000));
        CHECK_EQ(phys_calls, user ? 3 : 1);                     /* user flavour bounces in 1 KiB steps, kernel flavour uses the buffer directly */
        memset(buf, 0xa5, 100);
        INIT(a); a.pa = 0x8000; a.buf = (unsigned long)buf; a.len = 100;
        CHECK_EQ(user ? U(LKL_CTL_HOST_PHYS_WRITE, &a) : K(LKL_CTL_HOST_PHYS_WRITE, &a), 0);
        CHECK(!memcmp(phys_mem + 0x8000, buf, 100));
    }
    INIT(a); a.pa = 0; a.buf = (unsigned long)big; a.len = 4097; CHECK_EQ(K(LKL_CTL_HOST_PHYS_READ, &a), LKL_EINVAL);
    a.len = 0; CHECK_EQ(K(LKL_CTL_HOST_PHYS_READ, &a), LKL_EINVAL);
    a.len = 16; a.buf = 0; CHECK_EQ(K(LKL_CTL_HOST_PHYS_READ, &a), LKL_EINVAL);
    a.buf = (unsigned long)buf; a.pa = ~0ull - 4; CHECK_EQ(K(LKL_CTL_HOST_PHYS_READ, &a), LKL_EINVAL);   /* wraps the address space */
    a.pa = 0x20000; CHECK_EQ(K(LKL_CTL_HOST_PHYS_READ, &a), LKL_EFAULT);                                   /* the backend's own fault is passed through: no range check in the core */
    INIT(a); a.pa = 0x10; a.buf = (unsigned long)buf; a.len = 2000; cout_fail = 1; CHECK_EQ(U(LKL_CTL_HOST_PHYS_READ, &a), LKL_EFAULT); cout_fail = 0;
    /* a read-only backend */
    { struct lkl_host_backend ro = full; ro.phys_write = NULL; lkl_host_backend_test_set(&ro);
      INIT(pi); CHECK_EQ(K(LKL_CTL_HOST_PHYS_INFO, &pi), 0); CHECK_EQ(pi.caps, LKL_HOST_PHYS_C_READ);
      INIT(a); a.buf = (unsigned long)buf; a.len = 8; CHECK_EQ(K(LKL_CTL_HOST_PHYS_WRITE, &a), LKL_ENOSYS);
      lkl_host_backend_test_set(&full); }
    /* mappable: the host VM has a descriptor for every page below the end of the mock memory except page 3 (a hole) */
    { struct lkl_ctl_host_phys_map_args mp;
      INIT(mp); mp.pa = 0x1000; mp.npages = 2; CHECK_EQ(K(LKL_CTL_HOST_PHYS_MAPPABLE, &mp), 0);
      CHECK_EQ(U(LKL_CTL_HOST_PHYS_MAPPABLE, &mp), 0);
      INIT(mp); mp.pa = 0x2000; mp.npages = 2; CHECK_EQ(K(LKL_CTL_HOST_PHYS_MAPPABLE, &mp), LKL_ENXIO);        /* page 3 has no descriptor */
      INIT(mp); mp.pa = 0x3000; mp.npages = 1; CHECK_EQ(K(LKL_CTL_HOST_PHYS_MAPPABLE, &mp), LKL_ENXIO);
      INIT(mp); mp.pa = 0xf000; mp.npages = 2; CHECK_EQ(K(LKL_CTL_HOST_PHYS_MAPPABLE, &mp), LKL_ENXIO);        /* runs off the end of the mock memory */
      INIT(mp); mp.pa = 0x1001; mp.npages = 1; CHECK_EQ(K(LKL_CTL_HOST_PHYS_MAPPABLE, &mp), LKL_EINVAL);      /* not page aligned */
      INIT(mp); mp.pa = 0x1000; mp.npages = 0; CHECK_EQ(K(LKL_CTL_HOST_PHYS_MAPPABLE, &mp), LKL_EINVAL);
      INIT(mp); mp.pa = 0x1000; mp.npages = LKL_HOST_PHYS_MAP_PAGES + 1; CHECK_EQ(K(LKL_CTL_HOST_PHYS_MAPPABLE, &mp), LKL_EINVAL);
      INIT(mp); mp.pa = ~0ull & ~0xfffull; mp.npages = 2; CHECK_EQ(K(LKL_CTL_HOST_PHYS_MAPPABLE, &mp), LKL_EINVAL);   /* wraps */
      INIT(mp); mp.pa = 0x1000; mp.npages = 1; mp.flags = 1; CHECK_EQ(K(LKL_CTL_HOST_PHYS_MAPPABLE, &mp), LKL_EINVAL);
      { struct lkl_host_backend nook = full; nook.phys_page_ok = NULL; lkl_host_backend_test_set(&nook);
        INIT(mp); mp.pa = 0x1000; mp.npages = 1; CHECK_EQ(K(LKL_CTL_HOST_PHYS_MAPPABLE, &mp), LKL_ENOSYS); lkl_host_backend_test_set(&full); }
      { struct lkl_host_backend none = full; none.phys_read = NULL; lkl_host_backend_test_set(&none);
        INIT(mp); mp.pa = 0x1000; mp.npages = 1; CHECK_EQ(K(LKL_CTL_HOST_PHYS_MAPPABLE, &mp), LKL_ENOSYS); lkl_host_backend_test_set(&full); } }
}

static void test_proc(void)
{
    struct lkl_ctl_host_proc_list_args l; struct lkl_ctl_host_proc_info_args in; struct lkl_ctl_host_proc_maps_args m;
    lkl_u32 pids[8]; struct lkl_host_map_entry ents[64];
    for (int user = 0; user < 2; user++) {
        INIT(l); l.buf = (unsigned long)pids; l.max = 8;
        CHECK_EQ(user ? U(LKL_CTL_HOST_PROC_LIST, &l) : K(LKL_CTL_HOST_PROC_LIST, &l), 0);
        CHECK_EQ(l.count, 3); CHECK_EQ(l.total, 3); CHECK_EQ(pids[0], 1); CHECK_EQ(pids[1], 42); CHECK_EQ(pids[2], 77);
        INIT(l); l.buf = (unsigned long)pids; l.max = 8; l.skip = 1;
        CHECK_EQ(user ? U(LKL_CTL_HOST_PROC_LIST, &l) : K(LKL_CTL_HOST_PROC_LIST, &l), 0);
        CHECK_EQ(l.count, 2); CHECK_EQ(pids[0], 42);
        INIT(l); l.buf = (unsigned long)pids; l.max = 1; l.skip = 2;
        CHECK_EQ(user ? U(LKL_CTL_HOST_PROC_LIST, &l) : K(LKL_CTL_HOST_PROC_LIST, &l), 0);
        CHECK_EQ(l.count, 1); CHECK_EQ(l.total, 3); CHECK_EQ(pids[0], 77);
        INIT(l); l.max = 0;                                      /* the support probe the guest makes: no buffer needed */
        CHECK_EQ(user ? U(LKL_CTL_HOST_PROC_LIST, &l) : K(LKL_CTL_HOST_PROC_LIST, &l), 0); CHECK_EQ(l.count, 0); CHECK_EQ(l.total, 3);
        INIT(l); l.max = 4; l.buf = 0; CHECK_EQ(K(LKL_CTL_HOST_PROC_LIST, &l), LKL_EINVAL);
    }
    /* a window larger than the core's stack chunk (128) */
    { static lkl_u32 many[1000]; INIT(l); l.buf = (unsigned long)many; l.max = 1000; CHECK_EQ(U(LKL_CTL_HOST_PROC_LIST, &l), 0); CHECK_EQ(l.count, 3); }

    INIT(in); in.pid = 42; CHECK_EQ(K(LKL_CTL_HOST_PROC_INFO, &in), 0);
    CHECK(!strcmp(in.info.name, "game")); CHECK_EQ(in.info.nthreads, 17); CHECK_EQ(in.info.state, LKL_HOST_PS_NORMAL);
    CHECK_EQ(in.info.nmem, 2); CHECK_EQ(in.info.mem[1].bytes, 2222); CHECK(!strcmp(in.info.mem[0].name, "flexible"));
    CHECK_EQ(in.info.nextra, 1); CHECK(!strcmp(in.info.extra[0].name, "titleid")); CHECK(!strcmp(in.info.extra[0].value, "CUSA00001"));
    INIT(in); in.pid = 77; CHECK_EQ(U(LKL_CTL_HOST_PROC_INFO, &in), 0); CHECK_EQ(in.info.state, LKL_HOST_PS_ZOMBIE); CHECK_EQ(in.info.nextra, 0);
    INIT(in); in.pid = 999; CHECK_EQ(K(LKL_CTL_HOST_PROC_INFO, &in), LKL_ESRCH);

    for (int user = 0; user < 2; user++) {
        INIT(m); m.pid = 42; m.buf = (unsigned long)ents; m.max = 64; maps_calls = 0;
        CHECK_EQ(user ? U(LKL_CTL_HOST_PROC_MAPS, &m) : K(LKL_CTL_HOST_PROC_MAPS, &m), 0);
        CHECK_EQ(m.count, 20); CHECK_EQ(m.total, 20); CHECK_EQ(m.gen, map_gen);
        CHECK_EQ(ents[19].start, 0x14000); CHECK(!strcmp(ents[3].name, "[m3]")); CHECK_EQ(ents[5].prot, 5);
        CHECK_EQ(maps_calls, user ? 3 : 1);                      /* 8-entry stack chunks for the user flavour */
        INIT(m); m.pid = 42; m.buf = (unsigned long)ents; m.max = 4; m.skip = 18;
        CHECK_EQ(user ? U(LKL_CTL_HOST_PROC_MAPS, &m) : K(LKL_CTL_HOST_PROC_MAPS, &m), 0);
        CHECK_EQ(m.count, 2); CHECK_EQ(m.total, 20); CHECK_EQ(ents[0].offset, 18);
    }
    INIT(m); m.pid = 42; m.buf = (unsigned long)ents; m.max = 64; map_bump_after_call = 2; maps_calls = 0;
    CHECK_EQ(U(LKL_CTL_HOST_PROC_MAPS, &m), LKL_EAGAIN);         /* the map changed between chunks of one call */
    map_bump_after_call = 0;
    INIT(m); m.pid = 999; m.buf = (unsigned long)ents; m.max = 4; CHECK_EQ(K(LKL_CTL_HOST_PROC_MAPS, &m), LKL_ESRCH);
    INIT(m); m.pid = 77; m.buf = (unsigned long)ents; m.max = 4; CHECK_EQ(K(LKL_CTL_HOST_PROC_MAPS, &m), 0); CHECK_EQ(m.count, 0); CHECK_EQ(m.total, 0);
}

static void test_active(void)
{
    struct lkl_ctl_host_active_args a;
    active_pid = 0;
    INIT(a); CHECK_EQ(K(LKL_CTL_HOST_ACTIVE_GET, &a), LKL_ENOENT);
    INIT(a); a.pid = 42; CHECK_EQ(U(LKL_CTL_HOST_ACTIVE_SET, &a), 0);
    INIT(a); CHECK_EQ(U(LKL_CTL_HOST_ACTIVE_GET, &a), 0); CHECK_EQ(a.pid, 42); CHECK(!strcmp(a.name, "game"));
    INIT(a); a.pid = 4242; CHECK_EQ(K(LKL_CTL_HOST_ACTIVE_SET, &a), LKL_ESRCH);
    { struct lkl_host_backend ro = full; ro.active_set = NULL; lkl_host_backend_test_set(&ro);
      INIT(a); a.pid = 1; CHECK_EQ(K(LKL_CTL_HOST_ACTIVE_SET, &a), LKL_ENOSYS);
      INIT(a); CHECK_EQ(K(LKL_CTL_HOST_ACTIVE_GET, &a), 0); lkl_host_backend_test_set(&full); }
}

static void test_dispatch(void)
{
    struct lkl_ctl_host_mem_args a; INIT(a);
    CHECK_EQ(K(0x100 - 1, &a), LKL_ENOSYS);
    CHECK_EQ(K(0x17f, &a), LKL_ENOSYS);                          /* unassigned op inside the range */
    CHECK_EQ(K(0x180, &a), LKL_ENOSYS);                          /* the HostFs range is not this file's */
    CHECK_EQ(lkl_host_ctl(LKL_CTL_HOST_MEM, &a, LKL_CALL_USER, NULL, NULL), LKL_ENXIO);
    /* no backend / wrong interface version / short table: ENOSYS, never a call */
    lkl_host_backend_test_set(NULL); lkl_core_imports.host_backend = NULL;
    CHECK_EQ(K(LKL_CTL_HOST_MEM, &a), LKL_ENOSYS);
    { struct lkl_host_backend bad = full; bad.version = 99; lkl_core_imports.host_backend = &bad; CHECK_EQ(K(LKL_CTL_HOST_MEM, &a), LKL_ENOSYS);
      bad = full; bad.size = 8; CHECK_EQ(K(LKL_CTL_HOST_MEM, &a), LKL_ENOSYS);
      lkl_core_imports.host_backend = &full; INIT(a); CHECK_EQ(K(LKL_CTL_HOST_MEM, &a), 0); lkl_core_imports.host_backend = NULL; }
    lkl_host_backend_test_set(&full);
    { struct lkl_host_backend none; memset(&none, 0, sizeof(none)); none.size = sizeof(none); none.version = LKL_HOST_BACKEND_VERSION; lkl_host_backend_test_set(&none);
      INIT(a); CHECK_EQ(K(LKL_CTL_HOST_MEM, &a), LKL_ENOSYS);
      { struct lkl_ctl_host_proc_list_args l; INIT(l); CHECK_EQ(K(LKL_CTL_HOST_PROC_LIST, &l), LKL_ENOSYS); }
      { struct lkl_ctl_host_phys_info_args p; INIT(p); CHECK_EQ(K(LKL_CTL_HOST_PHYS_INFO, &p), LKL_ENOSYS); }
      { struct lkl_ctl_host_active_args q; INIT(q); CHECK_EQ(K(LKL_CTL_HOST_ACTIVE_GET, &q), LKL_ENOSYS); }
      lkl_host_backend_test_set(&full); }
}

static void test_guest_door(void)
{
    struct lkl_ctl_host_mem_args a; struct lkl_ctl_host_active_args q; INIT(a);
    lkl_host_view_install();
    CHECK(lkl_core_host_ops.host_ctl != NULL);
    CHECK_EQ(lkl_core_host_ops.host_ctl(LKL_CTL_HOST_MEM, &a), 0);           /* kernel pointers, success is 0 */
    CHECK_EQ(a.info.free_pages, 400);
    INIT(q); q.pid = 31337; CHECK_EQ(lkl_core_host_ops.host_ctl(LKL_CTL_HOST_ACTIVE_SET, &q), -LKL_ESRCH);   /* the guest's convention: negative errno */
    /* the projection hook resolves the alias, refuses execute, and refuses outside it */
    { lkl_u64 pa = 0;
      CHECK(lkl_win_phys_hook != NULL);
      CHECK_EQ(lkl_win_phys_hook(LKL_HOST_PHYS_ALIAS_BASE + 0x5000, 3, &pa), 0); CHECK_EQ(pa, 0x5000);
      CHECK(lkl_win_phys_hook(LKL_HOST_PHYS_ALIAS_BASE + 0x5000, 4, &pa) != 0);
      CHECK(lkl_win_phys_hook(0x1000, 1, &pa) != 0);
      CHECK(lkl_win_phys_hook(LKL_HOST_PHYS_ALIAS_BASE + LKL_HOST_PHYS_ALIAS_LEN, 1, &pa) != 0);
      { struct lkl_host_backend none = full; none.phys_read = NULL; lkl_host_backend_test_set(&none); CHECK(lkl_win_phys_hook(LKL_HOST_PHYS_ALIAS_BASE, 1, &pa) != 0); lkl_host_backend_test_set(&full); } }
}

int main(void)
{
    full.phys_page_ok = m_pageok;
    lkl_host_backend_test_set(&full);
    test_mem(); test_phys(); test_proc(); test_active(); test_dispatch(); test_guest_door();
    printf("core_host_ctl_host: %d checks, %d failures\n", checks, fails);
    return fails != 0;
}
