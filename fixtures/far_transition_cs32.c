/*
 * far_transition_cs32.c - a 64-bit Linux process switching to 32-bit compatibility mode and back with far transitions on the Linux user selectors
 * (USER32_CS 0x23, USER_CS 0x33), the way Wine's new WoW64 mode runs 32-bit Windows code inside a 64-bit process (dlls/ntdll/unix/signal_x86_64.c:
 * `cs32_sel = 0x23` on Linux; the 32-bit code returns to 64-bit mode with `ljmp $0x33`).  No 32-bit syscall is made: only the segment machinery.
 *
 * Found by Wine milestone W5: on LKL, rundll32.exe (a 32-bit WoW64 process of Wine 11) loops forever on SIGBUS/BUS_OBJERR; the native endpoint is a FreeBSD
 * process, and FreeBSD's GDT differs: FreeBSD amd64 selectors are GUCODE32 0x33, GUDATA 0x3b, GUCODE 0x43, while selector 0x23 is the KERNEL code descriptor
 * (#GP, which FreeBSD delivers as SIGBUS/BUS_OBJERR); 0x33 is a 32-bit code segment there, so even the way back would run 64-bit code as 32-bit.
 * Expected on Linux: prints "far_transition_cs32: ok" (32-bit code ran, flag 0x12345678) and exits 0.
 *
 *   gcc -O2 -o far_transition_cs32 far_transition_cs32.c && ./far_transition_cs32
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>

static volatile int got_signal, got_code;
static void on_sig(int sig, siginfo_t *si, void *uc)
{
    char b[96];
    int n;
    (void)uc; got_signal = sig; got_code = si->si_code;
    n = snprintf(b, sizeof(b), "far_transition_cs32: FAIL signal %d code %d addr %p\n", sig, si->si_code, si->si_addr);
    if (write(1, b, (size_t)n) < 0) _exit(3);
    _exit(2);
}

int main(void)
{
    /* a block below 4 GiB at a fixed address (what Wine does for its 32-bit address space): 32-bit code, the 64-bit return stub, the saved state and the 32-bit-reachable stack all live here */
    unsigned char *page = mmap((void *)0x20000000, 0x20000, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    struct sigaction sa;

    if (page != (unsigned char *)0x20000000) { puts("far_transition_cs32: FAIL cannot map the low page at 0x20000000"); return 1; }
    memset(&sa, 0, sizeof(sa)); sa.sa_sigaction = on_sig; sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL); sigaction(SIGBUS, &sa, NULL); sigaction(SIGILL, &sa, NULL);

    uint32_t base = (uint32_t)(uintptr_t)page;
    uint32_t saved_rsp = base + 0x100, cont = base + 0x108, flag = base + 0x110;
    uint32_t stub32 = base + 0x200, ret64 = base + 0x300, stack_top = base + 0x1f000;
    unsigned char *p;

    /* 32-bit code (runs with CS=0x23): load DS ; mov eax, 0x12345678 ; mov [flag], eax ; ljmp $0x33, $ret64 */
    p = page + 0x200;
    *p++ = 0x66; *p++ = 0xb8; *(uint16_t *)p = 0x2b; p += 2;       /* mov ax, 0x2b : the 64-bit-mode DS is the null selector, loads in compat mode need a real one */
    *p++ = 0x8e; *p++ = 0xd8;                                       /* mov ds, ax */
    *p++ = 0xb8; *(uint32_t *)p = 0x12345678; p += 4;
    *p++ = 0xa3; *(uint32_t *)p = flag; p += 4;                      /* mov [moffs32], eax */
    *p++ = 0xea; *(uint32_t *)p = ret64; p += 4; *(uint16_t *)p = 0x33; p += 2;
    /* 64-bit stub (CS=0x33): mov rsp, [saved_rsp] ; jmp [cont] */
    p = page + 0x300;
    *p++ = 0x48; *p++ = 0x8b; *p++ = 0x24; *p++ = 0x25; *(uint32_t *)p = saved_rsp; p += 4;
    *p++ = 0xff; *p++ = 0x24; *p++ = 0x25; *(uint32_t *)p = cont; p += 4;

    *(uint32_t *)(page + 0x110) = 0;
    __asm__ volatile(
        "lea 1f(%%rip), %%rax\n\t"
        "mov %%rax, (%[cont])\n\t"          /* continuation */
        "mov %%rsp, (%[sv])\n\t"
        "mov %[stk], %%esp\n\t"             /* a stack the 32-bit code can address */
        "pushq $0x23\n\t"
        "pushq %[stub]\n\t"
        "lretq\n\t"                         /* far return into 32-bit code */
        "1:\n\t"
        :
        : [cont] "r" ((uintptr_t)(page + 0x108)), [sv] "r" ((uintptr_t)(page + 0x100)), [stk] "r" (stack_top), [stub] "r" ((uint64_t)stub32)
        : "rax", "memory");
    (void)saved_rsp; (void)cont;

    if (*(volatile uint32_t *)(page + 0x110) != 0x12345678) { printf("far_transition_cs32: FAIL flag %#x\n", *(volatile uint32_t *)(page + 0x110)); return 1; }
    puts("far_transition_cs32: ok");
    return 0;
}
