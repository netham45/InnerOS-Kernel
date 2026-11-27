/* Binary Python-oracle harness. Every input ends immediately at a guard page.
 * ASAN additionally checks the harness and decoder; no libc enters the header. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "vec_segemu_decode.h"

static vsx_u64 step(vsx_u64 *s)
{
    *s ^= *s << 13; *s ^= *s >> 7; *s ^= *s << 17;
    return *s;
}
int main(int argc, char **argv)
{
    unsigned char bytes[16];
    unsigned avail;
    long long expected[10], got[10];
    vsx_u64 extra[3], regs[16], seed;
    unsigned long cases = 0;
    long page = sysconf(_SC_PAGESIZE);
    unsigned char *map = mmap(NULL, (size_t)page * 2, PROT_READ | PROT_WRITE,
                              MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    FILE *f;
    if (argc != 2 || map == MAP_FAILED || mprotect(map + page, (size_t)page, PROT_NONE)) return 2;
    f = fopen(argv[1], "rb");
    if (!f) return 2;
    while (fread(bytes, 1, 16, f) == 16) {
        struct vsx_insn v;
        int rc;
        if (fread(&avail, 4, 1, f) != 1 || fread(expected, 8, 10, f) != 10 ||
            fread(extra, 8, 3, f) != 3 || avail > 16) return 2;
        memcpy(map + page - avail, bytes, avail);
        memset(&v, 0xa5, sizeof(v));
        rc = vsx_decode(map + page - avail, avail, &v);
        got[0] = rc; got[1] = v.kind; got[2] = v.len; got[3] = v.op;
        got[4] = v.reg; got[5] = v.mem.base; got[6] = v.mem.index;
        got[7] = v.mem.scale; got[8] = v.mem.disp; got[9] = v.mem.rip_rel;
        for (unsigned i = 0; i < 10; ++i) {
            if (got[i] != expected[i]) {
                fprintf(stderr, "case %lu bytes", cases);
                for (unsigned j = 0; j < avail; ++j) fprintf(stderr, " %02x", bytes[j]);
                fprintf(stderr, " field %u: got %lld expected %lld\n", i, got[i], expected[i]);
                return 1;
            }
        }
        seed = extra[2];
        for (unsigned i = 0; i < 16; ++i) regs[i] = step(&seed);
        if (!rc && v.op == VSX_OP_MEM && vsx_ea(&v.mem, regs, extra[1], v.len) != extra[0]) {
            fprintf(stderr, "case %lu: effective address mismatch\n", cases); return 1;
        }
        ++cases;
    }
    if (!feof(f) || ferror(f) || !cases) return 2;
    fclose(f); munmap(map, (size_t)page * 2);
    printf("PASS %lu guard-page decoder/EA vectors\n", cases);
    return 0;
}
