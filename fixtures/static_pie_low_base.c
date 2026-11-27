/*
 * static_pie_low_base.c - the program loader and mmap(NULL) must not hand out the low address space that Wine's preloader reserves.
 * Found by Wine milestone W5 (new WoW64 build, wine-11.0): `wine-preloader` is a static PIE without an interpreter; on LKL it was loaded at 0x100000
 * (CONFIG_LKL_TASK_UNMAPPED_BASE, bottom-up mmap layout), then reserved 0x10000..0x110000 with MAP_FIXED|PROT_NONE ON TOP OF ITSELF and died with SIGSEGV
 * at 0x101108 (strace: arch_prctl(ARCH_SET_FS,0x105080) = 0; mmap(0x10000, 1048576, PROT_NONE, MAP_FIXED...); SIGSEGV).  On native x86-64 Linux the same
 * binary is loaded near 0x7fxxxxxxxxxx (top-down layout).  Expectation (any x86-64 Linux): the image and mmap(NULL, ...) results are above 4 GiB and
 * never inside 0x10000..0x110000 (the first MiB above mmap_min_addr that Wine, DOSBox-like and 32-bit-address-space programs expect to be free).
 *
 *   gcc -O2 -static-pie -o static_pie_low_base static_pie_low_base.c && ./static_pie_low_base
 */
#include <stdio.h>
#include <stdint.h>
#include <sys/mman.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("static_pie_low_base: FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

int main(void)
{
    uintptr_t image = (uintptr_t)&main;
    void *p = mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    uintptr_t m = (uintptr_t)p;

    printf("image %#lx  mmap(NULL) %#lx\n", (unsigned long)image, (unsigned long)m);
    CHECK(p != MAP_FAILED, "mmap failed");
    CHECK(image >= (1ull << 32), "program image %#lx is inside the low 4 GiB", (unsigned long)image);
    CHECK(m >= (1ull << 32), "mmap(NULL) %#lx is inside the low 4 GiB", (unsigned long)m);
    if (fails) {                        /* the reservation below would unmap the running image: report first, never attempt it */
        fflush(stdout);
        return 1;
    }
    /* the Wine preloader's reservation of the low range must not destroy the running image */
    p = mmap((void *)0x10000, 0x100000, PROT_NONE, MAP_PRIVATE | MAP_FIXED | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    CHECK(p == (void *)0x10000, "low reservation at 0x10000 failed");
    if (fails) return 1;
    puts("static_pie_low_base: ok");
    return 0;
}
