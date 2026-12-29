/* The core's copies of block maps (core/dev/dev_blk_maps.inc, and lkl_target_bfs_* in core/target/ps5/ps5_hostbe.c) on Sony's own file system code.  The kernel image is mapped
 * into this process; BFS's lookup, insertion, release, batch allocation, store and drop run as they are, and what they call (locks, malloc, the SSD, the block allocator, the
 * inode's write) is replaced.  Every block of the SSD is 64 KiB of real bytes and has one owner: a block that the file gives up goes to somebody else at once.  Built and run by
 * ps5_bfs_maps_host.py. */
#include <assert.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

typedef unsigned long long u64;
typedef unsigned int u32;
typedef unsigned char u8;

/* FUNCTIONS: the order of the arguments, as in ps5_bfs_maps_host.py */
enum { LOOKUP, STORE, DROP, FLUSH, INSERT, RELEASE, BATCH, XLOCK, XUNLOCK, MTX_LOCK, MTX_UNLOCK, MALLOC, FREE, MEMCPY, BZERO, SSD_READ, SSD_WRITE, TMP_GET, TMP_PUT, FIRST_BLOCK, PRINTF,
       ALLOC, GIVE, INODE_WRITE, BITMAP_WRITE, NOTE, FORGET_BUFFERS, STAMP, ALLOWED, ALLOC_SMALL, CPU, COUNTERS, CPU_1, CPU_2, VN_LOCK, VOP_UNLOCK, GUARD, FUNCS };
static u64 fn[FUNCS], list_head, place, kind, direct;          /* offsets in the image / in the inode */
static u8 *img;

/* what the borrowed code needs */
enum { PS5_FW_PS5_FUNC_BFS_BLOCK_LOOKUP, PS5_FW_PS5_FUNC_BFS_MAP_STORE, PS5_FW_PS5_FUNC_VN_LOCK, PS5_FW_HELPERS_VOP_UNLOCK, PS5_FW_HELPERS_VOP_UNLOCK_DESC, PS5_FW_KIMPORTS_SX_XLOCK_,
       PS5_FW_KIMPORTS_SX_XUNLOCK_, PS5_FW_PS5_OFF_FILE_F_VNODE, PS5_FW_PS5_OFF_BFS_INODE_MAP, PS5_FW_LOADER_PROFILE_FIRMWARE };
static u64 hb_text, firmware;
static u64 ps5_fw(int id)
{
    const u64 v[] = { fn[LOOKUP], fn[STORE], fn[VN_LOCK], fn[VOP_UNLOCK], 0, fn[XLOCK], fn[XUNLOCK], 0x18, place, firmware };

    return v[id];
}
static int ps5_fw_has(int id) { (void)id; return 1; }
#include "dev_blk_maps.h"
#include "bfs_maps.inc"

static int waits;
static void lkl_host_hlock_lock(void *l) { assert((*(int *)l)++ == 0); }
static void lkl_host_hlock_unlock(void *l) { assert(--*(int *)l == 0); }
static int lkl_host_wait_ms_teardown(const u32 *w, u32 seen, u32 ms) { (void)w; (void)seen; (void)ms; waits++; return 0; }
static void lkl_host_wake(const void *w) { (void)w; }
static unsigned long lkl_host_devbuf_left(void) { return 4u << 20; }
static void *dev_blk_alloc(unsigned long n) { return calloc(1, n); }
#define file_maps_lock lkl_target_bfs_lock
#define file_maps_unlock lkl_target_bfs_unlock
#define file_maps_load lkl_target_bfs_load
#define file_maps_store lkl_target_bfs_store
#include "dev_blk_maps.inc"

/* ---- the SSD and what BFS calls ------------------------------------------------------------------------------------------------------------------------------- */

#define DISK 3000
#define BLOCK 65536u
#define WINDOWS 6u
#define USED 48u                                                /* blocks of a GiB the test uses: the first ones */
enum { NOBODY, DATA, MAP, OTHERS };
static u8 *ssd, owner[DISK];
static u32 stamp_of[DISK], next_block = 100, freed[DISK], nfreed, given;       /* given: of freed[], those the file gave up just now */
static u64 inode[0x100], bfs_vp[0x40], null_vp[0x40], null_node[4], file[8], mount[64];
static int vlocked, evicted, maplocked, gone, mtx, allocs, reads, prints;
static u8 tmp[BLOCK];
static int tmp_used;

/* what is in a block, all 64 KiB of it */
static void fill(u8 *b, u32 stamp) { for (u32 i = 0; i < BLOCK / 4; i++) ((u32 *)(void *)b)[i] = stamp * 2654435761u + i; }
static int filled(const u8 *b, u32 stamp) { for (u32 i = 0; i < BLOCK / 4; i++) if (((const u32 *)(const void *)b)[i] != stamp * 2654435761u + i) return 0; return 1; }

static u32 take_block(int who)
{
    u32 b = 0;

    /* the blocks given up last go first, so that a map that is too old points into somebody's data */
    if (nfreed > 0) {
        b = freed[--nfreed];
        given -= given > 0;
    } else {
        b = next_block++;
        assert(b < DISK);
    }
    assert(owner[b] == NOBODY);
    owner[b] = (u8)who;
    return b;
}
static void give_block(u32 b)
{
    assert(b > 0 && b < DISK && (owner[b] == DATA || owner[b] == MAP));
    owner[b] = NOBODY;
    freed[nfreed++] = b;
    given++;
}
/* Another file takes what was given up. */
static void others_take(void)
{
    while (given > 0) {
        const u32 b = take_block(OTHERS);

        fill(ssd + (size_t)b * BLOCK, stamp_of[b] = 0x40000000u + b);
    }
}
static void others_whole(void)
{
    for (u32 b = 0; b < DISK; b++)
        if (owner[b] == OTHERS) assert(filled(ssd + (size_t)b * BLOCK, stamp_of[b]));
}
static void others_go(void)                                     /* when the disk is nearly full */
{
    others_whole();
    for (u32 b = 0; b < DISK; b++)
        if (owner[b] == OTHERS) { owner[b] = NOBODY; freed[nfreed++] = b; }
}

static int k_xlock(void *l, int o, const char *f, int n) { (void)o; (void)f; (void)n; assert(l == (u8 *)inode + 0x18 && (vlocked || evicted)); maplocked++; return 0; }
static void k_xunlock(void *l, const char *f, int n) { (void)l; (void)f; (void)n; assert(--maplocked >= 0); }
static void k_mtx_lock(void *l) { (void)l; assert(mtx++ == 0); }
static void k_mtx_unlock(void *l) { (void)l; assert(--mtx == 0); }
static void *k_malloc(u64 n, void *type, int flags) { (void)type; allocs++; return flags & 0x100 ? calloc(1, n) : malloc(n); }
static void k_free(void *p, void *type) { (void)type; allocs -= p != NULL; free(p); }
static void *k_memcpy(void *d, const void *s, u64 n) { return memcpy(d, s, n); }
static void k_bzero(void *d, u64 n) { memset(d, 0, n); }
static int k_ssd_read(int at, void *buf) { reads++; assert(at > 0 && at < DISK && owner[at] == MAP); memcpy(buf, ssd + (size_t)at * BLOCK, BLOCK); return 0; }
static int k_ssd_write(int at, const void *buf) { assert(at > 0 && at < DISK && owner[at] == MAP); memcpy(ssd + (size_t)at * BLOCK, buf, BLOCK); return 0; }
static void *k_tmp_get(void *m, const char *why) { (void)m; (void)why; assert(!tmp_used); tmp_used = 1; return tmp; }
static void k_tmp_put(void *m, void *p) { (void)m; assert(p == tmp && tmp_used); tmp_used = 0; }
static int k_zero(void) { return 0; }
static int k_printf(const char *f, u64 a, u64 b, u64 c) { prints++; printf("BFS: "); printf(f, a, b, c); return 0; }
static int k_alloc(void *ip, int want, int most, int flags, u32 *out, int *got)
{
    /* one map block at a time from the insertion; many from the batch: maps first (flag 1), then data into the map (flag 2) */
    const int n = got != NULL && (flags & 2) != 0 && want > 1 ? 1 + rand() % want : want;

    assert(ip == inode && want > 0 && most >= want);
    for (int i = 0; i < n; i++) {
        out[i] = take_block((flags & 2) != 0 ? DATA : MAP);
        if ((flags & 2) != 0) fill(ssd + (size_t)out[i] * BLOCK, stamp_of[out[i]] = 0);
    }
    if (got != NULL) *got = n;
    return 0;
}
static int k_give(void *ip, int n, const u32 *b, int why, int *given)
{
    int k = 0;

    assert(ip == inode && why == 3);
    for (int i = 0; i < n; i++) if ((int)b[i] > 0) { give_block(b[i]); k++; }
    if (given != NULL) *given = k;
    return 0;
}
static int (*flush)(void *, int);
static int k_inode_write(void *ip) { assert(ip == inode); assert(flush(bfs_vp, 1) == 0 && flush(bfs_vp, 2) == 0); return 0; }
static u32 counters[64];
static void *k_counters(void) { return counters; }
static int k_vn_lock(void *vp, int flags, const char *f, int n) { (void)f; (void)n; assert(vp == null_vp && flags == 0x200000 && !vlocked); if (gone == 1) return 2; vlocked = 1; return 0; }
static int k_vop_unlock(void *op, void **a) { assert(op == null_vp + 40 && a[1] == null_vp && vlocked && maplocked == 0); vlocked = 0; return 0; }
static void k_never(void) { assert(!"BFS called something it must not"); }

static void hook(int id, void *to)
{
    u8 code[12] = { 0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xe0 };    /* mov $to, %rax; jmp *%rax */

    memcpy(code + 2, &to, 8);
    memcpy(img + fn[id], code, sizeof(code));
}

/* ---- the file ------------------------------------------------------------------------------------------------------------------------------------------------- */

static int (*lookup)(void *, u64, u32 *, void *, void *);
static void (*drop)(void *, u64, int);
static int (*insert)(void *, u64, u32, u32 *, int);
static int (*release)(void *, u64, u64, int, int *, int);
static int (*batch)(void *, u64, u64, int, int);
static u32 truth[WINDOWS][USED], stamps;                        /* 0: a hole */
static int gate, win = -1;                                      /* the map the core believes BFS holds */
static struct blkc_map copies[WINDOWS];
static struct blkc_maps maps = { .lock = &gate, .map = copies, .nmap = WINDOWS };
static struct blkc_filemaps fmaps = { .map = copies, .n = WINDOWS };
static struct bfs_map *held;

static void core_opens(void)
{
    fmaps.bfs = lkl_target_bfs_file(file);
    assert(fmaps.bfs == null_vp);
    memset(copies, 0, sizeof(copies));
    free(maps.chunk);
    maps = (struct blkc_maps){ .lock = &gate, .map = copies, .nmap = WINDOWS, .scratch = maps.scratch };
    win = -1;
}

/* What the core does before a host call, then what BFS does in the call. */
static u32 core_call(u32 w, u32 k)
{
    u32 b;

    if (win != (int)w) {
        (void)blkc_map_switch(&maps, &fmaps, w);
        win = (int)w;
    }
    assert(!vlocked && !maplocked && !gate && !tmp_used && !maps.busy);
    vlocked = 1;
    assert(lookup(inode, (u64)w * 16384 + k, &b, NULL, NULL) == 0);
    vlocked = 0;
    return b;
}
static void core_read(u32 w, u32 k)
{
    const u32 b = core_call(w, k);

    if (truth[w][k] == 0) { assert((int)b <= 0); return; }
    assert(b < DISK && owner[b] == DATA);
    assert(filled(ssd + (size_t)b * BLOCK, truth[w][k]));       /* every byte */
}
static void allocate(u32 w, u32 k)
{
    u32 b;

    vlocked = 1;
    b = take_block(DATA);
    assert(insert(inode, (u64)w * 16384 + k, b, NULL, rand() & 1) == 0);      /* BFS writes the changed map now or with the inode, later */
    vlocked = 0;
    fill(ssd + (size_t)b * BLOCK, stamp_of[b] = 0);
}
static void core_write(u32 w, u32 k)
{
    u32 b = core_call(w, k);

    if ((int)b <= 0) {
        assert(truth[w][k] == 0);
        allocate(w, k);
        vlocked = 1;
        assert(lookup(inode, (u64)w * 16384 + k, &b, NULL, NULL) == 0);
        vlocked = 0;
    } else
        assert(truth[w][k] != 0);
    assert(b < DISK && owner[b] == DATA);
    fill(ssd + (size_t)b * BLOCK, truth[w][k] = ++stamps);
}

/* The whole file by the maps on the SSD, without any code of the core or of BFS. */
static void file_whole(void)
{
    u32 data = 0, have = 0;

    vlocked = 1;
    assert(flush(bfs_vp, 1) == 0);
    vlocked = 0;
    for (u32 w = 0; w < WINDOWS; w++) {
        const int at = *(int *)(void *)((u8 *)inode + direct + 4 * w);

        assert(at <= 0 || (at < DISK && owner[at] == MAP));
        for (u32 k = 0; k < USED; k++) {
            const int b = at > 0 ? ((int *)(void *)(ssd + (size_t)at * BLOCK))[k] : 0;

            assert((b > 0) == (truth[w][k] != 0));
            if (b > 0) { assert(owner[b] == DATA && filled(ssd + (size_t)b * BLOCK, truth[w][k])); data++; }
        }
    }
    for (u32 b = 0; b < DISK; b++) have += owner[b] == DATA;
    assert(have == data);
    others_whole();
}

/* ---- what can happen to the file behind the core's back -------------------------------------------------------------------------------------------------------- */

enum { NOTHING, SHRUNK, SHRUNK_AND_GROWN, HOLE_PUNCHED, HOLE_FILLED, PREALLOCATED, BLOCK_MOVED, MAP_MOVED, READ_ELSEWHERE, MAPS_EVICTED, INODE_WRITTEN, OPENED_AGAIN, EVENTS };
static const char *const event_name[] = { "nothing", "shrunk", "shrunk and grown again", "a hole punched", "a hole filled by a write", "blocks allocated in a batch", "a block moved",
    "all blocks and the map moved", "read elsewhere by somebody else", "its maps dropped for another file's", "its inode written", "closed and opened again" };

static void released(u32 w, u32 from, u32 to)
{
    int n = 0;

    vlocked = 1;
    assert(release(inode, (u64)w * 16384 + from, (u64)w * 16384 + to, 1, &n, 0) == 0);
    vlocked = 0;
    for (u32 k = from; k < to && k < USED; k++) truth[w][k] = 0;
}
static void put_there(u32 w, u32 k, u32 stamp)
{
    u32 b;

    vlocked = 1;
    assert(lookup(inode, (u64)w * 16384 + k, &b, NULL, NULL) == 0);
    vlocked = 0;
    assert((int)b > 0 && owner[b] == DATA);
    fill(ssd + (size_t)b * BLOCK, truth[w][k] = stamp);
}
static void written_by_somebody(u32 w, u32 k)
{
    if (truth[w][k] == 0) allocate(w, k);
    put_there(w, k, ++stamps);
}
static void batched(u32 w, u32 from, u32 n)
{
    vlocked = 1;
    assert(batch(bfs_vp, (u64)n << 16, ((u64)w * 16384 + from) << 16, 0, 0) == 0);
    vlocked = 0;
    for (u32 k = from; k < from + n; k++)
        if (truth[w][k] == 0) put_there(w, k, ++stamps);
}
static void event(int e, u32 w, u32 k)
{
    u32 b;

    switch (e) {
    case SHRUNK:
        for (u32 v = w; v < WINDOWS; v++) released(v, v == w ? k : 0, 16384);
        break;
    case SHRUNK_AND_GROWN:
        for (u32 v = w; v < WINDOWS; v++) released(v, v == w ? k : 0, 16384);
        others_take();
        for (u32 v = w; v < WINDOWS; v++) for (u32 i = v == w ? k : 0; i < USED; i += 3) written_by_somebody(v, i);
        break;
    case HOLE_PUNCHED: released(w, k, k + 5); break;
    case HOLE_FILLED: for (u32 i = 0; i < USED; i++) if (truth[w][i] == 0) { written_by_somebody(w, i); break; } break;
    case PREALLOCATED:                                          /* BFS's batch refuses a range that ends in the first 2 MiB of a file with maps */
        if (w == 0 && k < 32) k = 32;
        batched(w, k, USED - k < 9 ? USED - k : 9);
        break;
    case BLOCK_MOVED:                                           /* to where nothing was, its old place to somebody else */
        if (truth[w][k] != 0) {
            const u32 was = truth[w][k];

            released(w, k, k + 1);
            others_take();
            allocate(w, k);
            put_there(w, k, was);
        }
        break;
    case MAP_MOVED:
        released(w, 0, 16384); others_take();
        for (u32 i = 0; i < USED; i += 2) written_by_somebody(w, i);
        break;
    case READ_ELSEWHERE: vlocked = 1; assert(lookup(inode, (u64)((w + 1) % WINDOWS) * 16384 + k, &b, NULL, NULL) == 0); vlocked = 0; break;
    case MAPS_EVICTED: evicted = 1; drop(bfs_vp, ~0ull, 1); drop(bfs_vp, ~0ull, 2); evicted = 0; break;     /* without the lock of the file */
    case INODE_WRITTEN: vlocked = 1; k_inode_write(inode); vlocked = 0; break;
    case OPENED_AGAIN: core_opens(); break;
    }
    others_take();
    if (next_block > DISK - 700)
        others_go();
}

static void prime(void)                                         /* the file full of data, and a copy of each of its maps */
{
    for (u32 w = 0; w < WINDOWS; w++)
        for (u32 k = 0; k < USED; k++)
            if (truth[w][k] == 0 && k % 7 != 6) core_write(w, k);
    for (int r = 0; r < 2; r++) for (u32 w = 0; w < WINDOWS; w++) core_read(w, 1);
}

int main(int argc, char **argv)
{
    char *in = (char *)inode;
    int size, fd = open(argv[1], O_RDONLY), saved = 0;

    assert(argc == 2 + FUNCS + 5 && fd >= 0);
    firmware = strtoull(argv[6 + FUNCS], NULL, 16);
    size = (int)lseek(fd, 0, SEEK_END);
    img = mmap(NULL, (size_t)size + (64u << 20), PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    ssd = mmap(NULL, (size_t)DISK * BLOCK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(img != MAP_FAILED && ssd != MAP_FAILED && pread(fd, img, (size_t)size, 0) == size);
    for (int i = 0; i < FUNCS; i++) fn[i] = strtoull(argv[2 + i], NULL, 16);
    list_head = strtoull(argv[2 + FUNCS], NULL, 16);
    place = strtoull(argv[3 + FUNCS], NULL, 16);
    kind = strtoull(argv[4 + FUNCS], NULL, 16);
    direct = strtoull(argv[5 + FUNCS], NULL, 16);
    lookup = (void *)(img + fn[LOOKUP]); drop = (void *)(img + fn[DROP]); flush = (void *)(img + fn[FLUSH]);
    insert = (void *)(img + fn[INSERT]); release = (void *)(img + fn[RELEASE]); batch = (void *)(img + fn[BATCH]);
    hook(XLOCK, k_xlock); hook(XUNLOCK, k_xunlock); hook(MTX_LOCK, k_mtx_lock); hook(MTX_UNLOCK, k_mtx_unlock); hook(MALLOC, k_malloc); hook(FREE, k_free); hook(MEMCPY, k_memcpy);
    hook(BZERO, k_bzero); hook(SSD_READ, k_ssd_read); hook(SSD_WRITE, k_ssd_write); hook(TMP_GET, k_tmp_get); hook(TMP_PUT, k_tmp_put); hook(FIRST_BLOCK, k_zero); hook(PRINTF, k_printf);
    hook(ALLOC, k_alloc); hook(GIVE, k_give); hook(INODE_WRITE, k_inode_write); hook(BITMAP_WRITE, k_zero); hook(NOTE, k_zero); hook(FORGET_BUFFERS, k_zero); hook(STAMP, k_zero);
    hook(ALLOWED, k_zero); hook(ALLOC_SMALL, k_never); hook(CPU, k_zero); hook(COUNTERS, k_counters); hook(CPU_1, k_zero); hook(CPU_2, k_zero); hook(VN_LOCK, k_vn_lock);
    hook(VOP_UNLOCK, k_vop_unlock); hook(GUARD, k_never);
    hb_text = (u64)(unsigned long)img;
    srand(1);

    /* a file of 6 GiB through nullfs, as BFS's inode loader leaves it: one map block per GiB, two places, for a map of type 1 and one of type 2 */
    bfs_vp[0] = (u64)(unsigned long)"bfs"; bfs_vp[2] = (u64)(unsigned long)inode;
    null_vp[0] = (u64)(unsigned long)"null"; null_vp[1] = (u64)(unsigned long)(null_vp + 40); null_vp[2] = (u64)(unsigned long)null_node; null_node[2] = (u64)(unsigned long)bfs_vp;
    file[3] = (u64)(unsigned long)null_vp;
    *(u64 *)(void *)(in + 8) = (u64)(unsigned long)bfs_vp;
    *(u64 *)(void *)(in + 0x10) = (u64)(unsigned long)mount;
    *(u64 *)(void *)(in + place - 0xf8) = (u64)WINDOWS << 30;           /* its length */
    *(int *)(void *)(in + place - 0x118) = 1;                           /* it is in use */
    *(u32 *)(void *)(in + kind) = 2;
    *(int *)(void *)(in + place + 0x1c) = 1;
    *(int *)(void *)(in + place + 0x28 + 0x1c) = 2;
    *(u64 *)(void *)(img + list_head) = 0;
    *(u64 *)(void *)(img + list_head + 8) = (u64)(unsigned long)(img + list_head);
    held = (struct bfs_map *)(void *)(in + place);
    maps.scratch = malloc(4 * BLKC_MAP_BLOCKS);

    /* BFS by itself reads a map each time the GiB changes; with the copies each is read once */
    core_opens();
    prime();
    reads = 0;
    vlocked = 1;
    for (u32 i = 0; i < 2 * WINDOWS; i++) { u32 b; assert(lookup(inode, (u64)(i % WINDOWS) * 16384, &b, NULL, NULL) == 0); }
    vlocked = 0;
    assert(reads == 2 * WINDOWS);
    prime();
    reads = 0;
    for (u32 i = 0; i < 10 * WINDOWS; i++) { if (i % 2) core_read(i % WINDOWS, i % USED); else core_write(i % WINDOWS, i % 6); }
    assert(reads == 0);

    /* each event between two reads, two writes, and one of each, in the GiB itself, before and after it, at the first, a middle and the last block of a GiB */
    for (int e = 0; e < EVENTS; e++)
        for (int how = 0; how < 4; how++)
            for (u32 where = 0; where < 9; where++) {
                const u32 w = 2, k = (u32[]){ 0, 20, USED - 2 }[where % 3], hit = w + where / 3 - 1;

                prime();
                if (how & 1) core_write(w, k); else core_read(w, k);
                core_read(4, 3);                                /* the map is a copy now */
                event(e, hit, k);
                reads = 0;
                if (how & 2) core_write(w, k); else core_read(w, k);
                saved += e == NOTHING && reads == 0;
                for (u32 v = 0; v < WINDOWS; v++) { core_read(v, k); core_write(v, (k + 5) % USED); }
                for (u32 v = 0; v < WINDOWS; v++) for (u32 i = 0; i < USED; i++) if (v == hit || i % 16 == k % 16) core_read(v, i);
                file_whole();
            }
    assert(saved == 36);

    /* everything after everything */
    for (int i = 0; i < 30000; i++) {
        const u32 w = (u32)rand() % WINDOWS, k = (u32)rand() % USED;

        if (rand() % 12 == 0) event(1 + rand() % (EVENTS - 1), w, k);
        else if (rand() % 3 == 0) core_write(w, k);
        else core_read(w, k);
        if (i % 500 == 0) file_whole();
    }
    file_whole();

    /* the volume goes away, first the file above, then the one below it: nothing of either is touched */
    prime();
    gone = 1;
    assert(blkc_map_switch(&maps, &fmaps, 1) == 0 && !vlocked && !maplocked);
    gone = 2;
    bfs_vp[0] = (u64)(unsigned long)"none"; bfs_vp[2] = 0;
    assert(blkc_map_switch(&maps, &fmaps, 1) == 0 && !vlocked && !maplocked);
    assert(lkl_target_bfs_file(file) == NULL);
    bfs_vp[0] = (u64)(unsigned long)"bfs"; bfs_vp[2] = (u64)(unsigned long)inode;
    assert(lkl_target_bfs_file(file) != NULL);
    firmware += 0x10000;                                    /* one nobody has read */
    assert(lkl_target_bfs_file(file) == NULL);
    gone = 0;

    vlocked = 1; drop(bfs_vp, ~0ull, 1); drop(bfs_vp, ~0ull, 2); vlocked = 0;
    assert(allocs == 0 && maplocked == 0 && mtx == 0 && waits == 0 && prints == 0);
    assert(held->number == NULL);
    for (int e = 1; e < EVENTS; e++) printf("%s%s", e > 1 ? ", " : "", event_name[e]);
    puts("");
    return 0;
}
