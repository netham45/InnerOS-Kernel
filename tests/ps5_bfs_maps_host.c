/* The core's way to a BFS file's block map (lkl_target_bfs_* in core/target/ps5/ps5_hostbe.c) on Sony's own code: the kernel image is mapped into this process, and what its map
 * lookup, store and drop call (locks, malloc, the SSD) is replaced.  Built and run by ps5_bfs_maps_host.py. */
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

typedef unsigned long long u64;
typedef unsigned int u32;

enum { LOOKUP, FIND, STORE, DROP, LOCK, UNLOCK, MTX_LOCK, MTX_UNLOCK, MALLOC, FREE, MEMCPY, SSD_READ, SSD_WRITE, TMP_GET, TMP_PUT, FIRST_BLOCK, PRINTF, FUNCS };
static u64 fn[FUNCS], list_head, slots, alloctype, direct;     /* offsets in the image / in the inode */
static unsigned char *img;

/* what the borrowed code in ps5_hostbe.c needs */
enum { PS5_FW_PS5_FUNC_BFS_MAP_FIND, PS5_FW_PS5_FUNC_BFS_MAP_STORE, PS5_FW_PS5_OFF_FILE_F_VNODE };
static u64 hb_text;
static u64 ps5_fw(int id) { return id == PS5_FW_PS5_FUNC_BFS_MAP_FIND ? fn[FIND] : id == PS5_FW_PS5_FUNC_BFS_MAP_STORE ? fn[STORE] : 0x18; }
static int ps5_fw_has(int id) { (void)id; return 1; }
#include "bfs_maps.inc"

static int locked, mtx, allocs, reads, writes, prints;
static void k_lock(void *l) { assert(l != NULL); locked++; }
static void k_unlock(void *l) { (void)l; locked--; assert(locked >= 0); }
static void k_mtx_lock(void *l) { (void)l; assert(mtx++ == 0); }
static void k_mtx_unlock(void *l) { (void)l; assert(--mtx == 0); }
static void *k_malloc(u64 n, void *type, int flags) { (void)type; assert(n == 65536 && flags == 2); allocs++; return malloc(n); }
static void k_free(void *p, void *type) { (void)type; allocs--; free(p); }
static void *k_memcpy(void *d, const void *s, u64 n) { return memcpy(d, s, n); }
static u32 number(u64 b) { return (u32)(b * 3 % 1000003 + 5); }
static int k_ssd_read(int at, void *buf) { reads++; for (u32 i = 0; i < 16384; i++) ((u32 *)buf)[i] = number((u64)(at - 1000) * 16384 + i); return 0; }
static int k_ssd_write(int at, void *buf) { (void)at; (void)buf; writes++; return 0; }
static u32 tmp[16384];
static void *k_tmp_get(void *mount, const char *why) { (void)mount; (void)why; return tmp; }
static void k_tmp_put(void *mount, void *p) { (void)mount; assert(p == tmp); }
static int k_first_block(void *mount) { (void)mount; return 0; }
static int k_printf(const char *f) { prints++; printf("BFS: %s\n", f); return 0; }

static void hook(int id, void *to)
{
    unsigned char code[12] = { 0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xe0 };    /* mov $to, %rax; jmp *%rax */

    memcpy(code + 2, &to, 8);
    memcpy(img + fn[id], code, sizeof(code));
}

int main(int argc, char **argv)
{
    static u64 inode[0x100], bfs_vp[8], null_vp[8], null_node[4], file[8], mount[64];
    static u32 map[16384];
    char *in = (char *)inode;
    u32 block;
    int at = 0, size, fd = open(argv[1], O_RDONLY);
    void *bfs;

    assert(argc == 2 + FUNCS + 4 && fd >= 0);
    size = (int)lseek(fd, 0, SEEK_END);
    img = mmap(NULL, (size_t)size + (64u << 20), PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(img != MAP_FAILED && pread(fd, img, (size_t)size, 0) == size);
    for (int i = 0; i < FUNCS; i++) fn[i] = strtoull(argv[2 + i], NULL, 16);
    list_head = strtoull(argv[2 + FUNCS], NULL, 16);
    slots = strtoull(argv[3 + FUNCS], NULL, 16);
    alloctype = strtoull(argv[4 + FUNCS], NULL, 16);
    direct = strtoull(argv[5 + FUNCS], NULL, 16);
    hook(LOCK, k_lock); hook(UNLOCK, k_unlock); hook(MTX_LOCK, k_mtx_lock); hook(MTX_UNLOCK, k_mtx_unlock); hook(MALLOC, k_malloc); hook(FREE, k_free); hook(MEMCPY, k_memcpy);
    hook(SSD_READ, k_ssd_read); hook(SSD_WRITE, k_ssd_write); hook(TMP_GET, k_tmp_get); hook(TMP_PUT, k_tmp_put); hook(FIRST_BLOCK, k_first_block); hook(PRINTF, k_printf);
    hb_text = (u64)(unsigned long)img;

    /* a file of 8 GiB through nullfs, as BFS's inode loader leaves it: one map block per GiB, two places, for a map of type 1 and one of type 2 */
    bfs_vp[0] = (u64)(unsigned long)"bfs"; bfs_vp[2] = (u64)(unsigned long)inode;
    null_vp[0] = (u64)(unsigned long)"null"; null_vp[2] = (u64)(unsigned long)null_node; null_node[2] = (u64)(unsigned long)bfs_vp;
    file[3] = (u64)(unsigned long)null_vp;
    *(u64 *)(in + 8) = (u64)(unsigned long)bfs_vp;
    *(u64 *)(in + 0x10) = (u64)(unsigned long)mount;
    *(u64 *)(in + slots - 0xf8) = 8ull << 30;               /* its length */
    *(int *)(in + slots - 0x118) = 1;                       /* it is in use */
    *(u32 *)(in + alloctype) = 2;
    for (int i = 0; i < 8; i++) *(int *)(in + direct + 4 * (u64)i) = 1000 + i;
    *(int *)(in + slots + 0x1c) = 1;
    *(int *)(in + slots + 0x28 + 0x1c) = 2;
    *(u64 *)(img + list_head) = 0;
    *(u64 *)(img + list_head + 8) = (u64)(unsigned long)(img + list_head);
    const int files = *(int *)(img + list_head - 0x28);

    int (*lookup)(void *, u64, u32 *, void *, void *) = (void *)(img + fn[LOOKUP]);
    void (*drop)(void *, u64, int) = (void *)(img + fn[DROP]);
#define LOOK(b) (assert(lookup(inode, b, &block, NULL, NULL) == 0), assert(block == number(b)))

    bfs = lkl_target_bfs_file(file);
    assert(bfs == bfs_vp);
    assert(lkl_target_bfs_map_get(bfs, 0, map, &at) == 0);
    LOOK(5); LOOK(16383);
    assert(reads == 1);
    assert(lkl_target_bfs_map_get(bfs, 0, map, &at) == 1 && at == 1000);
    for (u32 i = 0; i < 16384; i++) assert(map[i] == number(i));

    /* why the core keeps copies: with a second GiB in use every change reads a map */
    LOOK(3 * 16384 + 7); LOOK(6); LOOK(3 * 16384 + 8);
    assert(reads == 4);
    assert(lkl_target_bfs_map_get(bfs, 0, NULL, &at) == 0);

    lkl_target_bfs_map_put(bfs, 0, map, 1000);
    at = 0;
    assert(lkl_target_bfs_map_get(bfs, 0, NULL, &at) == 1 && at == 1000);
    assert(lkl_target_bfs_map_get(bfs, 3 * 16384, NULL, &at) == 0);
    for (u32 i = 0; i < 16384; i += 13) LOOK(i);
    assert(reads == 4 && writes == 0);
    assert(*(int *)(img + list_head - 0x28) == files + 1);  /* one file on the list, however often its map changes */
    assert(allocs == 1);                                    /* and one map in memory */
    memset(map, 0xee, sizeof(map));                         /* BFS has its own copy */
    LOOK(77);
    LOOK(5 * 16384);
    assert(reads == 5 && allocs == 1);

    drop(bfs_vp, ~0ull, 1);
    drop(bfs_vp, ~0ull, 2);
    assert(allocs == 0 && locked == 0 && mtx == 0 && prints == 0);

    bfs_vp[0] = (u64)(unsigned long)"ufs";
    assert(lkl_target_bfs_file(file) == NULL);
    puts("ok");
    return 0;
}
