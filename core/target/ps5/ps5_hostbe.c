/*
 * ps5_hostbe.c - the PS5 host backend: the guest's view of the console (docs/HOST_VIEW.md).  Position independent, no libc, 10.60 kernel.
 *
 * Locking, the rule of ps5_gpuhang.c: Sony's locks are taken the way Sony's own code takes them (allproc_lock through Sony's allproc_try_slock and the imported
 * sx_sunlock_; the process's vm_map through the imported vm_map_lock_/vm_map_unlock_), never blocked on while another is held (the allproc lock is TRY-locked), and
 * every datum is copied into a core buffer under the lock; formatting and the copy to the caller happen after the unlock (host_ctl.c).
 *
 *   process list / info   allproc under the shared lock: pid, p_comm, p_numthreads copied inside; the vmspace reference (vmspace_acquire_ref, the sysctl kern.proc
 *                         pattern) is taken inside it so the map outlives the list lock.
 *   maps / memory         the vm_map under vm_map_lock_, entries copied to the caller's snapshot buffer, unlock, vmspace_free.
 *   memory counters       Sony's per-domain page counters (the stage's dump_vm_counters) and the direct-memory "available" function per dmem unit (the stage's run_dmem_available).
 *   physical memory       the DMAP the core maps guest RAM through (ps5_mm_raw_get()->dmap): no range check, by design.
 *
 * Layouts used (10.60, docs/PS5_RESEARCH_ANSWERS.md 2): vm_map_entry 0x170 bytes: next +0, start +0x20, end +0x28, object +0x50, offset +0x58, eflags +0x60,
 * prot +0x64 (u16); the header entry is the map's first member, so the walk ends back at the map address.  Entry classification by the backing object's type
 * (ps5.off.vm_object.type) follows FreeBSD's OBJT_ numbers and is an inference for Sony's direct-memory objects (device-like): see the docs.
 *
 * Not provided (reported ENOSYS or absent, see docs/HOST_VIEW.md): the GPU-mapped byte count, titleid and the other app-info extras (the app-info table is unlocated),
 * active_set (no safe kernel call exists: the foreground switch is shellcore's).
 */
#include "ps5_hostbe.h"
#include "ps5_fw.h"
#include "ps5_exit.h"
#include "ps5_hostview.h"
#include "ps5_mm_adapt.h"
#include "dev_blk_maps.h"
#include "lkl_keep.h"
#include "lkl_kimports.h"
#include "lkl_host.h"
#include "ps5_kmap.h"

#define PAGE16 ps5_fw(PS5_FW_PS5_CONST_VM_PAGE_SIZE)     /* the native page: Sony's direct-memory alignment and the unit of the per-domain free counters */
#define KPTR(p) ((p) >= 0xffff800000000000ull)
#define WALK_MAX 65536u
#define ENT_MAX 65536u

static ps5_u64 hb_text;

static void hv_bind(void);

void ps5_hostbe_bind(const struct ps5_bases *b)
{
    hb_text = b->text;
    hv_bind();
}

static ps5_u64 rd64(ps5_u64 a) { return *(const volatile ps5_u64 *)(unsigned long)a; }
static ps5_u32 rd32(ps5_u64 a) { return *(const volatile ps5_u32 *)(unsigned long)a; }
static ps5_u32 rd16(ps5_u64 a) { return *(const volatile unsigned short *)(unsigned long)a; }
static ps5_u32 rd8(ps5_u64 a) { return *(const volatile unsigned char *)(unsigned long)a; }

#define KI (&lkl_core_imports)

/* ---- allproc under the shared lock ---------------------------------------------------------------------------------------------------------------------- */

typedef int (*try_slock_fn)(void *sx, const char *file, int line);

static int allproc_lock(void)
{
    const try_slock_fn f = (try_slock_fn)(unsigned long)(hb_text + ps5_fw(PS5_FW_HELPERS_ALLPROC_TRY_SLOCK));
    unsigned tries;

    if (hb_text == 0)
        return 0;
    for (tries = 0; tries < 64; tries++)                 /* try-lock only: never sleep on Sony's list lock */
        if (f((void *)(unsigned long)(hb_text + ps5_fw(PS5_FW_SYMBOL_ALLPROC_LOCK)), "lkl", 0) == 1)
            return 1;
    return 0;
}

static void allproc_unlock(void)
{
    KI->sx_sunlock_((void *)(unsigned long)(hb_text + ps5_fw(PS5_FW_SYMBOL_ALLPROC_LOCK)), "lkl", 0);
}

static ps5_u64 proc_first(void) { return rd64(hb_text + ps5_fw(PS5_FW_SYMBOL_ALLPROC)); }
static ps5_u64 proc_next(ps5_u64 p) { return rd64(p + ps5_fw(PS5_FW_INLINE_STRUCT_PROC_P_LIST)); }
static ps5_u32 proc_pid(ps5_u64 p) { return rd32(p + ps5_fw(PS5_FW_KABI_OFFSET_PROC_P_PID)); }

static void proc_comm(ps5_u64 p, char *out)
{
    unsigned i;

    for (i = 0; i + 1 < LKL_HOST_NAME_MAX; i++) {
        out[i] = (char)rd8(p + ps5_fw(PS5_FW_KABI_OFFSET_PROC_P_COMM) + i);
        if (out[i] == 0)
            return;
    }
    out[i] = 0;
}

static int hb_proc_list(lkl_u32 skip, lkl_u32 *pids, lkl_u32 max, lkl_u32 *total)
{
    ps5_u64 p;
    lkl_u32 n = 0, steps = 0;

    if (!allproc_lock())
        return LKL_EAGAIN;
    for (p = proc_first(); KPTR(p) && steps < WALK_MAX; p = proc_next(p), steps++) {
        if (n >= skip && n - skip < max)
            pids[n - skip] = proc_pid(p);
        n++;
    }
    allproc_unlock();
    *total = n;
    return 0;
}

/* The proc with `pid` (allproc locked by the caller). */
static ps5_u64 proc_find(lkl_u32 pid)
{
    ps5_u64 p;
    lkl_u32 steps = 0;

    for (p = proc_first(); KPTR(p) && steps < WALK_MAX; p = proc_next(p), steps++)
        if (proc_pid(p) == pid)
            return p;
    return 0;
}

/* ---- address space snapshot ------------------------------------------------------------------------------------------------------------------------------ */

static const char *entry_label(ps5_u64 object, ps5_u32 *shared, const char **memtype)
{
    ps5_u32 t;

    *shared = 0;
    if (!KPTR(object)) {
        *memtype = "flexible";                           /* an object-less entry has no backing: anonymous */
        return "";
    }
    t = rd8(object + ps5_fw(PS5_FW_PS5_OFF_VM_OBJECT_TYPE));
    switch (t) {
    case 0: case 1: *memtype = "flexible"; return "";         /* OBJT_DEFAULT / OBJT_SWAP */
    case 2:         *memtype = "file";     return "[file]";   /* OBJT_VNODE (the vnode's path is not resolved) */
    case 3: case 4: case 6: case 7:
                    *memtype = "direct";   return "[direct]"; /* OBJT_DEVICE / PHYS / SG / MGTDEVICE: how direct memory is backed (inference) */
    default:        *memtype = "other";    return "[other]";
    }
}

/* Walk the map of `proc` under its map lock.  Either fills ents[skip..skip+max) (ents != NULL), or adds bytes per memory type into acc[] (names: flexible, direct, file, other).
 * Returns 0, ESRCH (gone / no address space), EAGAIN (the list lock is busy). */
struct acc { ps5_u64 flexible, direct, file, other, mapped; };

static int map_walk(lkl_u32 pid, lkl_u32 skip, struct lkl_host_map_entry *ents, lkl_u32 max, lkl_u32 *n_out, lkl_u32 *total, lkl_u64 *gen, struct acc *acc)
{
    ps5_u64 p, vm, map, e;
    lkl_u32 n = 0, stored = 0, steps = 0;
    lkl_u64 stamp = 1469598103934665603ull;
    void *vmv;

    if (!allproc_lock())
        return LKL_EAGAIN;
    p = proc_find(pid);
    vmv = p ? KI->vmspace_acquire_ref((void *)(unsigned long)p) : (void *)0;     /* the kern.proc vmmap pattern: the reference outlives the list lock */
    allproc_unlock();
    if (vmv == (void *)0)
        return LKL_ESRCH;
    vm = (ps5_u64)(unsigned long)vmv;
    map = vm + ps5_fw(PS5_FW_KABI_OFFSET_VMSPACE_VM_MAP);
    KI->vm_map_lock_((void *)(unsigned long)map, "lkl", 0);
    for (e = rd64(map); KPTR(e) && e != map && steps < ENT_MAX; e = rd64(e), steps++) {
        const ps5_u64 start = rd64(e + ps5_fw(PS5_FW_PS5_OFF_VM_MAP_ENTRY_START)), end = rd64(e + ps5_fw(PS5_FW_PS5_OFF_VM_MAP_ENTRY_END)), obj = rd64(e + ps5_fw(PS5_FW_PS5_OFF_VM_MAP_ENTRY_OBJECT));
        const ps5_u32 eflags = rd32(e + ps5_fw(PS5_FW_PS5_OFF_VM_MAP_ENTRY_EFLAGS)), prot = rd16(e + ps5_fw(PS5_FW_PS5_OFF_VM_MAP_ENTRY_PROT));
        const char *mt;
        ps5_u32 shared;
        const char *label;

        if (eflags & ps5_fw(PS5_FW_PS5_CONST_MAP_ENTRY_SUBMAP))
            continue;
        label = entry_label(obj, &shared, &mt);
        stamp = (stamp ^ start ^ (end << 7) ^ ((ps5_u64)prot << 53)) * 1099511628211ull;
        if (acc != (struct acc *)0) {
            const ps5_u64 len = end - start;

            acc->mapped += len;
            if (mt[0] == 'f' && mt[1] == 'l')
                acc->flexible += len;
            else if (mt[0] == 'd')
                acc->direct += len;
            else if (mt[0] == 'f')
                acc->file += len;
            else
                acc->other += len;
        }
        if (ents != (struct lkl_host_map_entry *)0 && n >= skip && stored < max) {
            struct lkl_host_map_entry *o = &ents[stored++];
            unsigned i;

            o->start = start;
            o->end = end;
            o->offset = rd64(e + ps5_fw(PS5_FW_PS5_OFF_VM_MAP_ENTRY_OFFSET));
            o->inode = 0;
            o->prot = (prot & 1u ? LKL_HOST_MAP_R : 0u) | (prot & 2u ? LKL_HOST_MAP_W : 0u) | (prot & 4u ? LKL_HOST_MAP_X : 0u);
            o->flags = (obj != 0 && !(eflags & ps5_fw(PS5_FW_PS5_CONST_MAP_ENTRY_COW)) && mt[0] != 'f') ? LKL_HOST_MAP_F_SHARED : 0u;
            for (i = 0; i + 1 < LKL_HOST_MAP_NAME_MAX && label[i]; i++)
                o->name[i] = label[i];
            o->name[i] = 0;
        }
        n++;
    }
    KI->vm_map_unlock_((void *)(unsigned long)map, "lkl", 0);
    KI->vmspace_free(vmv);
    if (n_out != (lkl_u32 *)0)
        *n_out = stored;
    if (total != (lkl_u32 *)0)
        *total = n;
    if (gen != (lkl_u64 *)0)
        *gen = stamp;
    return 0;
}

static int hb_proc_maps(lkl_u32 pid, lkl_u32 skip, struct lkl_host_map_entry *ents, lkl_u32 max, lkl_u32 *n, lkl_u32 *total, lkl_u64 *gen)
{
    return map_walk(pid, skip, ents, max, n, total, gen, (struct acc *)0);
}

static void set_name(char *dst, unsigned cap, const char *src)
{
    unsigned i;

    for (i = 0; i + 1 < cap && src[i]; i++)
        dst[i] = src[i];
    dst[i] = 0;
}

static void add_mem(struct lkl_host_proc_info *out, const char *name, ps5_u64 bytes)
{
    struct lkl_host_proc_memt *m = &out->mem[out->nmem++];

    set_name(m->name, sizeof(m->name), name);
    m->bytes = bytes;
}

static int hb_proc_info(lkl_u32 pid, struct lkl_host_proc_info *out)
{
    ps5_u64 p;
    lkl_u32 nthreads;
    struct acc acc = { 0, 0, 0, 0, 0 };
    int e;

    if (!allproc_lock())
        return LKL_EAGAIN;
    p = proc_find(pid);
    if (p == 0) {
        allproc_unlock();
        return LKL_ESRCH;
    }
    out->pid = pid;
    nthreads = rd32(p + ps5_fw(PS5_FW_KABI_OFFSET_PROC_P_NUMTHREADS));
    out->nthreads = nthreads;
    out->state = nthreads != 0 ? LKL_HOST_PS_NORMAL : LKL_HOST_PS_ZOMBIE;    /* an exited process keeps its entry with no threads until reaped */
    proc_comm(p, out->name);
    allproc_unlock();
    e = map_walk(pid, 0, (struct lkl_host_map_entry *)0, 0, (lkl_u32 *)0, (lkl_u32 *)0, (lkl_u64 *)0, &acc);
    if (e == 0) {
        add_mem(out, "flexible", acc.flexible);
        add_mem(out, "direct", acc.direct);
        add_mem(out, "file", acc.file);
        add_mem(out, "mapped", acc.mapped);
    } else if (e != LKL_ESRCH) {
        return e;                                        /* kernel process without an address space: no memory rows */
    }
    return 0;
}

/* ---- foreground ------------------------------------------------------------------------------------------------------------------------------------------ */

/* The foreground app is the one the core is bound to (BOOT's caller: ps5_exit.c), confirmed to be on the allproc list.  There is no kernel-side foreground query and no safe
 * switch (docs/HOST_VIEW.md "active"). */
static int hb_active_get(lkl_u32 *pid, char name[LKL_HOST_NAME_MAX])
{
    void *c = ps5_exit_controller();
    ps5_u64 p;
    lkl_u32 steps = 0;
    int found = 0;

    if (c == (void *)0)
        return LKL_ENOENT;
    if (!allproc_lock())
        return LKL_EAGAIN;
    for (p = proc_first(); KPTR(p) && steps < WALK_MAX; p = proc_next(p), steps++)
        if (p == (ps5_u64)(unsigned long)c) {
            *pid = proc_pid(p);
            proc_comm(p, name);
            found = 1;
            break;
        }
    allproc_unlock();
    return found ? 0 : LKL_ENOENT;
}

/* ---- memory counters --------------------------------------------------------------------------------------------------------------------------------------- */

/* Free pages of every valid VM domain (16 KiB each): the counters the stage's dump_vm_counters reads. */
static ps5_u64 hb_free_pages(void)
{
    ps5_u64 free_pages = 0;
    unsigned d;

    if (hb_text == 0)
        return 0;
    for (d = 0; d < 12; d++) {
        const ps5_u64 b = hb_text + ps5_fw(PS5_FW_PS5_DATA_VM_COUNTERS) + (ps5_u64)d * ps5_fw(PS5_FW_PS5_OFF_VM_COUNTERS_STRIDE);
        const ps5_u64 dom = hb_text + ps5_fw(PS5_FW_PS5_DATA_VM_DOMAINS) + (ps5_u64)d * ps5_fw(PS5_FW_PS5_OFF_VM_DOMAINS_STRIDE);

        if (rd32(dom + ps5_fw(PS5_FW_PS5_OFF_VM_DOMAINS_VALID)) != 1)
            continue;
        free_pages += rd32(b + ps5_fw(PS5_FW_PS5_OFF_VM_COUNTERS_FREE));
    }
    return free_pages;
}

/* VM domain 0's counters for the core's own pressure policy (host.c host_op_dirty_cap): the pool the core's host calls and Sony's buffer cache draw on, and the one vm_wait sleeps for.  A normal
 * allocation of it succeeds while free + cached > reserve (vm_page_alloc, dis 10.60 0xb82226-0xb8223b).  Plain loads: no lock, never sleeps.  0 = unknown. */
int lkl_target_host_d0(unsigned int v[4])
{
    ps5_u64 b;

    if (hb_text == 0)
        return 0;
    b = hb_text + ps5_fw(PS5_FW_PS5_DATA_VM_COUNTERS);
    v[0] = rd32(b + ps5_fw(PS5_FW_PS5_OFF_VM_COUNTERS_FREE));
    v[1] = rd32(b + ps5_fw(PS5_FW_PS5_OFF_VM_COUNTERS_PLUS94));
    v[2] = rd32(b + ps5_fw(PS5_FW_PS5_OFF_VM_COUNTERS_RESERVE));
    v[3] = rd32(b + ps5_fw(PS5_FW_PS5_OFF_VM_COUNTERS_THRESH));
    return 1;
}

/* Sony puts a thread to sleep for a domain-0 page at free + cached <= reserve (206 pages) and wakes it only when a page is freed with free + cached >= the minimum (+0x7c, 899 pages):
 * vm_wait sleeps on the address of the free counter (10.60 0xb83f90, 13.60 0xb8bff0; wake test 10.60 0xb810ad / 0xb83f15, 13.60 0xb8912c / 0xb8bf65, the same rule).  Between the two
 * lines new allocations succeed while the sleepers stay asleep, 48 s in one freeze.  The lease sampler calls this every tick: once the pool is clearly above the reserve, wake the channel.
 * The sleeper retries its allocation and sleeps again if it still fails; nothing in Sony's memory is written, and a wakeup with no sleepers does nothing. */
#define D0_WAKE_MARGIN 64u                               /* pages above the reserve, so that a woken thread does not find the pool back at the line */

void lkl_target_host_d0_wake(void)
{
    unsigned int v[4];

    if (lkl_target_host_d0(v) && v[0] + v[1] > v[2] + D0_WAKE_MARGIN)
        ((void (*)(const void *))(unsigned long)(hb_text + ps5_fw(PS5_FW_KIMPORTS_WAKEUP)))(
            (const void *)(unsigned long)(hb_text + ps5_fw(PS5_FW_PS5_DATA_VM_COUNTERS) + ps5_fw(PS5_FW_PS5_OFF_VM_COUNTERS_FREE)));
}

/* Sony's store of the external network clock (clock ids 16 and 19): what its clock_settime(16) calls after the privilege check.  It takes the network clock's lock and
 * writes the offset from the RTC to the registry; it sends no event and starts no synchronisation. */
int lkl_target_network_clock_set(const long long ts[2])
{
    if (hb_text == 0 || !ps5_fw_has(PS5_FW_PS5_FUNC_NETWORK_CLOCK_SET))
        return -1;
    return ((int (*)(int, const long long *))(unsigned long)(hb_text + ps5_fw(PS5_FW_PS5_FUNC_NETWORK_CLOCK_SET)))(0 /* external network */, ts);
}

/* BFS's list of files holding block maps: how many there are, and in the word behind it the most there may be (dev_blk_file.c raises that while a disk exists).  The code
 * that adds a file counts it and compares the two (10.60 0xb392b4, 13.60 0xb40e43; tests/ps5_bfs_map_limit_host.py). */
volatile int *lkl_target_bfs_map_list(void)
{
    return hb_text == 0 ? 0 : (volatile int *)(unsigned long)(hb_text + ps5_fw(PS5_FW_PS5_DATA_BFS_MAP_LIMIT)) - 1;
}

/* The block maps of BFS files (dev_blk_maps.h; dev_blk_maps.inc keeps copies of them), through BFS's own lookup and store.  A map covers 16,384 blocks.  A file has two places
 * for maps, but the second is for type 2, the upper level of files over 32 GiB (the inode loader sets the types: 10.60 0xb34aa6, 13.60 0xb3c502), so it holds one of these at
 * a time.  The file is locked the way a read of it does it (vn_lock, shared), which also tells one that is gone; everything in BFS that changes a file's layout locks it for
 * itself alone.  A disk file is reached through nullfs (/data), whose vnode names the one below it and shares its lock.  struct vnode: v_tag, v_op, v_data; struct null_node:
 * the hash link, then the vnode below; the BFS inode: its vnode at 8, the lock of its maps (an sx lock that may be taken again) at 0x18. */
#define BFS_MAP_BLOCKS 0x4000u
#define BFS_MAP_TYPE 1
#define BFS_INODE_VNODE 1               /* in words */
#define BFS_INODE_MAP_LOCK 3
#define LK_SHARED 0x200000
struct bfs_vnode { const char *tag; void *op; void **data; };

static int tag_is(const char *tag, const char *name)
{
    while (*tag == *name && *name != 0)
        tag++, name++;
    return *tag == *name;
}

/* The BFS inode behind a vnode, or NULL. */
static void **bfs_inode(const struct bfs_vnode *vp)
{
    while (vp != 0 && tag_is(vp->tag, "null"))
        vp = vp->data[2];
    return vp != 0 && tag_is(vp->tag, "bfs") ? vp->data : 0;
}

static struct bfs_map *bfs_place(void **inode) { return (struct bfs_map *)(void *)((char *)inode + ps5_fw(PS5_FW_PS5_OFF_BFS_INODE_MAP)); }
static void **bfs_place_inode(struct bfs_map *held) { return (void **)(void *)((char *)held - ps5_fw(PS5_FW_PS5_OFF_BFS_INODE_MAP)); }

static void bfs_vnode_unlock(struct bfs_vnode *vp)
{
    struct { const void *desc; void *vp; int flags; } a = { (const void *)(unsigned long)(hb_text + ps5_fw(PS5_FW_HELPERS_VOP_UNLOCK_DESC)), vp, 0 };

    (void)((int (*)(void *, void *))(unsigned long)(hb_text + ps5_fw(PS5_FW_HELPERS_VOP_UNLOCK)))(vp->op, &a);
}

/* A copy is only as safe as what dev_blk_maps.inc says about BFS, so it takes a firmware where that was read and where tests/ps5_bfs_maps_host.py ran. */
static int bfs_maps_known(void)
{
    const unsigned int release = ps5_fw_has(PS5_FW_LOADER_PROFILE_FIRMWARE) ? (unsigned int)ps5_fw(PS5_FW_LOADER_PROFILE_FIRMWARE) >> 16 : 0;

    return (release == 0x1060 || release == 0x1360) && ps5_fw_has(PS5_FW_PS5_FUNC_BFS_BLOCK_LOOKUP) && ps5_fw_has(PS5_FW_PS5_FUNC_BFS_MAP_STORE) &&
           ps5_fw_has(PS5_FW_PS5_FUNC_VN_LOCK) && ps5_fw_has(PS5_FW_PS5_OFF_BFS_INODE_MAP);
}

void *lkl_target_bfs_file(void *fp)
{
    struct bfs_vnode *vp;

    if (hb_text == 0 || !bfs_maps_known())
        return 0;
    vp = *(struct bfs_vnode **)((char *)fp + ps5_fw(PS5_FW_PS5_OFF_FILE_F_VNODE));
    return bfs_inode(vp) != 0 ? vp : 0;
}

struct bfs_map *lkl_target_bfs_lock(void *file)
{
    struct bfs_map *held;
    void **inode;

    if (((int (*)(void *, int, const char *, int))(unsigned long)(hb_text + ps5_fw(PS5_FW_PS5_FUNC_VN_LOCK)))(file, LK_SHARED, "bfsmap", 0) != 0)
        return 0;
    if ((inode = bfs_inode(file)) != 0) {
        (void)((int (*)(void *, int, const char *, int))(unsigned long)(hb_text + ps5_fw(PS5_FW_KIMPORTS_SX_XLOCK_)))(&inode[BFS_INODE_MAP_LOCK], 0, "bfsmap", 0);
        held = bfs_place(inode);
        if (held->type == BFS_MAP_TYPE && (held->number == 0 || held->blocks == BFS_MAP_BLOCKS))
            return held;
        ((void (*)(void *, const char *, int))(unsigned long)(hb_text + ps5_fw(PS5_FW_KIMPORTS_SX_XUNLOCK_)))(&inode[BFS_INODE_MAP_LOCK], "bfsmap", 0);
    }
    bfs_vnode_unlock(file);
    return 0;
}

void lkl_target_bfs_unlock(void *file, struct bfs_map *held)
{
    ((void (*)(void *, const char *, int))(unsigned long)(hb_text + ps5_fw(PS5_FW_KIMPORTS_SX_XUNLOCK_)))(&bfs_place_inode(held)[BFS_INODE_MAP_LOCK], "bfsmap", 0);
    bfs_vnode_unlock(file);
}

void lkl_target_bfs_load(struct bfs_map *held, unsigned long long first)
{
    unsigned int number;

    (void)((int (*)(void *, unsigned long long, unsigned int *, int *, int *))(unsigned long)(hb_text + ps5_fw(PS5_FW_PS5_FUNC_BFS_BLOCK_LOOKUP)))(bfs_place_inode(held), first, &number, 0, 0);
}

void lkl_target_bfs_store(struct bfs_map *held, unsigned long long first, const unsigned int *number, int at)
{
    ((void (*)(void *, unsigned long long, unsigned long long, const void *, int, int, int))(unsigned long)(hb_text + ps5_fw(PS5_FW_PS5_FUNC_BFS_MAP_STORE)))(
        bfs_place_inode(held)[BFS_INODE_VNODE], first, BFS_MAP_BLOCKS, number, at, 0 /* the disk has it */, BFS_MAP_TYPE);
}

/* Domain 0's whole counter record for the trail (core/entry/trail.c), 0x88 bytes from the reserve word at +0x74: FreeBSD's per-domain vmmeter, where the wire, active, inactive and laundry counts sit
 * beside free and reserve.  `d0lo=` shows the pool running out; these say which of them took it.  Two halves, one line each (a producer line holds 188 characters).  Plain loads, no lock, never sleeps. */
static int d0_record_line(char *buf, unsigned long n, unsigned half)
{
    extern int host_snprintf(char *b, unsigned long size, const char *fmt, ...) __attribute__((visibility("hidden")));
    ps5_u64 b;
    unsigned long o;
    unsigned i, first, words;
    int r;

    if (hb_text == 0 || n == 0)
        return 0;
    b = hb_text + ps5_fw(PS5_FW_PS5_DATA_VM_COUNTERS) + ps5_fw(PS5_FW_PS5_OFF_VM_COUNTERS_RESERVE);
    words = (unsigned)(ps5_fw(PS5_FW_PS5_OFF_VM_COUNTERS_STRIDE) / sizeof(ps5_u32) / 2u);     /* one record, two lines */
    first = half * words;
    r = host_snprintf(buf, n, "d0rec+%x", (unsigned)(first * sizeof(ps5_u32)));
    for (i = first, o = r > 0 ? (unsigned long)r : 0; i < first + words && o + 1 < n; i++, o += (unsigned long)r) {
        r = host_snprintf(buf + o, n - o, " %x", rd32(b + i * sizeof(ps5_u32)));
        if (r < 0)
            break;
    }
    return (int)(o < n ? o : n - 1);
}

/* Sony's record of why the console last came up (kern icc_power: the EMC's power-up cause, or the shutdown cause it saved before).  A console that dies takes the log with it and leaves no panic record;
 * after the restart this byte is what still says how it went down.  One plain load of a byte the kernel wrote at boot. */
int lkl_target_power_cause_line(char *buf, unsigned long n)
{
    extern int host_snprintf(char *b, unsigned long size, const char *fmt, ...) __attribute__((visibility("hidden")));
    int r;

    if (hb_text == 0 || n == 0)
        return 0;
    r = host_snprintf(buf, n, "power cause=0x%x", (unsigned)*(const volatile unsigned char *)(unsigned long)(hb_text + ps5_fw(PS5_FW_PS5_DATA_POWERUP_CAUSE)));
    return r < 0 ? 0 : (int)((unsigned long)r < n ? (unsigned long)r : n - 1);
}

int lkl_target_d0_record_lo_line(char *buf, unsigned long n) { return d0_record_line(buf, n, 0); }
int lkl_target_d0_record_hi_line(char *buf, unsigned long n) { return d0_record_line(buf, n, 1); }

static int hb_mem_info(struct lkl_host_mem_info *out)
{
    typedef int (*avail_fn)(int, ps5_u64 *, ps5_u64, ps5_u64, ps5_u64 *);
    const avail_fn avail = (avail_fn)(unsigned long)(hb_text + ps5_fw(PS5_FW_PS5_FUNC_DMEM_AVAILABLE));
    const ps5_u64 end = 0x5000000000ull;
    ps5_u64 free_pages, dtotal = 0, dlargest = 0;
    unsigned n;
    struct lkl_host_pool *pd, *pf;

    free_pages = hb_free_pages();
    out->page_size = PAGE16;
    out->free_pages = free_pages;
    out->valid = LKL_HOST_MEM_V_FREE;

    for (n = 0; n < ps5_fw(PS5_FW_PS5_CONST_DMEM_NUNITS); n++) {       /* the stage's run_dmem_available: every free run of the unit, then the largest */
        ps5_u64 next = 0, size, start;
        unsigned it;

        for (it = 0; it < 64; it++) {
            start = next;
            size = 0;
            if (avail((int)n, &start, end, PAGE16, &size))
                break;
            dtotal += size;
            if (size > dlargest)
                dlargest = size;
            next = start + size;
        }
    }
    pd = &out->pool[0];
    set_name(pd->name, sizeof(pd->name), "direct");
    pd->free = dtotal;
    pd->largest = dlargest;
    pd->valid = LKL_HOST_POOL_V_FREE | LKL_HOST_POOL_V_LARGEST;
    pf = &out->pool[1];
    set_name(pf->name, sizeof(pf->name), "flexible");
    pf->free = free_pages * PAGE16;                      /* the flexible budget is drawn from the same page allocator [inference]: its free bytes are the free pages */
    pf->valid = LKL_HOST_POOL_V_FREE;
    out->npools = 2;
    return 0;
}

/* ---- physical memory ---------------------------------------------------------------------------------------------------------------------------------------- */

static int hb_phys_info(lkl_u64 *phys_max, lkl_u64 *dmap_base)
{
    *phys_max = 1ull << 48;
    *dmap_base = (lkl_u64)(unsigned long)ps5_mm_raw_get()->dmap(0);
    return 0;
}

/* A DMAP address no PTE covers is a kernel page fault: a console panic.  So every page of the range must be translated in the kernel pmap first (ps5_kmap_mapped); a range the
 * walk refuses is EFAULT.  Only the first 512 GiB of physical space is asked about: the console's RAM sits far below it, and a larger address would make the DMAP formula wrap
 * into other kernel regions whose translations are not direct-map translations. */
#define PHYS_DMAP_SPAN (1ull << 39)

static int phys_span_mapped(lkl_u64 pa, lkl_u32 len)
{
    const lkl_u64 end = pa + len;
    lkl_u64 p;

    if (end > PHYS_DMAP_SPAN)
        return 0;
    for (p = pa & ~0xfffull; p < end; p += 0x1000ull)
        if (!ps5_kmap_mapped((lkl_u64)(unsigned long)ps5_mm_raw_get()->dmap(p)))
            return 0;
    return 1;
}

static int hb_phys_read(lkl_u64 pa, void *buf, lkl_u32 len)
{
    if (!phys_span_mapped(pa, len))
        return LKL_EFAULT;
    lkl_copy(buf, ps5_mm_raw_get()->dmap(pa), len);
    return 0;
}

static int hb_phys_write(lkl_u64 pa, const void *buf, lkl_u32 len)
{
    if (!phys_span_mapped(pa, len))
        return LKL_EFAULT;
    lkl_copy(ps5_mm_raw_get()->dmap(pa), buf, len);
    return 0;
}

/* A page the guest may map (see lkl_host_backend.h phys_page_ok): Sony's PHYS_TO_VM_PAGE must answer a descriptor whose own physical-address field (kabi vm_page_phys_addr, +0x30) names this
 * 16 KiB group.  A descriptor of a page the kernel never initialised reads phys_addr 0, so group 0 is refused outright.  [INFERENCE] That Sony's lookup answers such a zeroed or NULL entry
 * for holes (the amd64 FreeBSD behaviour it descends from) is not read from a console; the check is what makes the answer safe either way, and a wrong refusal only costs the mmap (pread still works). */
static int hb_phys_page_ok(lkl_u64 pa)
{
    const lkl_u64 group = pa & ~(PAGE16 - 1);
    lki_ptr m;

    if (KI->PHYS_TO_VM_PAGE == 0 || kab->vm_page_phys_addr == LKL_KABI_ABSENT)
        return LKL_ENOSYS;
    if (group == 0)
        return LKL_ENXIO;
    m = KI->PHYS_TO_VM_PAGE(pa);
    if (m == 0 || rd64((ps5_u64)(unsigned long)m + kab->vm_page_phys_addr) != group)
        return LKL_ENXIO;
    return 0;
}

/* ---- the user's view for the host file tree (ps5_hostview.c) ---------------------------------------------------------------------------------------------------- */

typedef void (*vnode_fn)(void *vp);
typedef void *(*crhold_fn)(void *cred);
typedef void (*crfree_fn)(void *cred);

static int hv_on_list(void *proc)                        /* allproc is held by the caller */
{
    ps5_u64 p;
    lkl_u32 steps = 0;

    for (p = proc_first(); KPTR(p) && steps < WALK_MAX; p = proc_next(p), steps++)
        if (p == (ps5_u64)(unsigned long)proc)
            return 1;
    return 0;
}

static void hv_vref(void *vp) { ((vnode_fn)(unsigned long)(hb_text + ps5_fw(PS5_FW_PS5_FUNC_HOSTFS_VREF)))(vp); }
static void hv_vrele(void *vp) { ((vnode_fn)(unsigned long)(hb_text + ps5_fw(PS5_FW_PS5_FUNC_HOSTFS_VRELE)))(vp); }
static void *hv_crhold(void *cred) { return ((crhold_fn)(unsigned long)(hb_text + ps5_fw(PS5_FW_KIMPORTS_CRHOLD)))(cred); }
static void hv_crfree(void *cred) { ((crfree_fn)(unsigned long)(hb_text + ps5_fw(PS5_FW_KIMPORTS_CRFREE)))(cred); }

static void hv_bind(void)
{
    struct ps5_hv_env e;

    lkl_zero(&e, sizeof(e));
    e.list_lock = allproc_lock;
    e.list_unlock = allproc_unlock;
    e.on_list = hv_on_list;
    e.controller = ps5_exit_controller;
    e.vref = hv_vref;
    e.vrele = hv_vrele;
    e.crhold = hv_crhold;
    e.crfree = hv_crfree;
    e.off_td_proc = (ps5_u32)ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_PROC);
    e.off_td_ucred = (ps5_u32)ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_UCRED);
    e.off_p_fd = (ps5_u32)ps5_fw(PS5_FW_PS5_OFF_NP_PROC_P_FD);
    e.off_p_ucred = (ps5_u32)ps5_fw(PS5_FW_KABI_OFFSET_PROC_P_UCRED);
    e.off_fd_rdir = (ps5_u32)ps5_fw(PS5_FW_PS5_OFF_FILEDESC_FD_RDIR);
    e.off_fd_jdir = (ps5_u32)ps5_fw(PS5_FW_PS5_OFF_FILEDESC_FD_JDIR);
    ps5_hostview_set_env(&e);
}

extern const struct lkl_host_fs_ops lkl_ps5_host_fs_ops;
extern const struct lkl_host_exec_ops lkl_ps5_host_exec_ops;

const struct lkl_host_backend lkl_ps5_host_backend = {
    .size = sizeof(struct lkl_host_backend),
    .version = LKL_HOST_BACKEND_VERSION,
    .name = "ps5",
    .mem_info = hb_mem_info,
    .proc_list = hb_proc_list,
    .proc_info = hb_proc_info,
    .proc_maps = hb_proc_maps,
    .active_get = hb_active_get,
    .active_set = (int (*)(lkl_u32))0,                  /* no safe kernel call (docs/HOST_VIEW.md) */
    .phys_info = hb_phys_info,
    .phys_read = hb_phys_read,
    .phys_write = hb_phys_write,
    .phys_page_ok = hb_phys_page_ok,
    .fs = &lkl_ps5_host_fs_ops,                        /* ps5_hostfs.c: the host file tree on Sony's kern_* entries (no symlink creation) */
    .exec = &lkl_ps5_host_exec_ops,                    /* ps5_hostfs.c: host programs through elfldr */
};
