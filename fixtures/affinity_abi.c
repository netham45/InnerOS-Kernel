/* sched_{get,set}affinity errno contract on both ABIs (freestanding, raw syscalls: no libc, so the same source builds -m64 and -m32):
 *   badptr  sched_getaffinity(0, 128, bad pointer) returns -EFAULT (the x86-64 native entry once returned 4294967282)
 *   owner   a root process that did seteuid(nobody) (real and saved uid stay 0) must get EPERM setting the affinity of a root-owned task (pid 1): Linux
 *           check_same_owner() compares only the caller's euid with the target's euid/uid
 *   self    the same process may still set its own affinity (same thread group)
 * build: gcc -O2 -static -nostdlib -ffreestanding -fno-stack-protector [-m32] -o affinity_abi affinity_abi.c   (run as root)  prints AFFINITY_ABI PASS|FAIL */
#ifdef __x86_64__
#define N_GETAFF 204
#define N_SETAFF 203
#define N_SETRESUID 117
#define N_FORK 57
#define N_WAIT4 61
#define N_EXIT 60
#define N_WRITE 1
static long sc(long n, long a, long b, long c, long d)
{
    long r;
    register long r10 __asm__("r10") = d;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10) : "rcx", "r11", "memory");
    return r;
}
#else
#define N_GETAFF 242
#define N_SETAFF 241
#define N_SETRESUID 208
#define N_FORK 2
#define N_WAIT4 114
#define N_EXIT 1
#define N_WRITE 4
static long sc(long n, long a, long b, long c, long d)
{
    long r;
    __asm__ volatile("int $0x80" : "=a"(r) : "a"(n), "b"(a), "c"(b), "d"(c), "S"(d) : "memory");
    return r;
}
#endif
#define EPERM 1
#define EFAULT 14

static void out(const char *s)
{
    long n = 0;
    while (s[n]) n++;
    sc(N_WRITE, 1, (long)s, n, 0);
}

static int failures;
static void check(const char *name, int ok, long v)
{
    char b[64];
    int i = 0, neg = v < 0;
    unsigned long u = neg ? -(unsigned long)v : (unsigned long)v;
    char t[24];
    int k = 0;
    do { t[k++] = (char)('0' + u % 10); u /= 10; } while (u);
    if (neg) b[i++] = '-';
    while (k) b[i++] = t[--k];
    b[i] = 0;
    out(name); out(ok ? " ok   " : " FAIL ");  out("value "); out(b); out("\n");
    if (!ok) failures++;
}

void _start_c(void)
{
    unsigned long mask[16];
    long r;
    long pid;

    r = sc(N_GETAFF, 0, 128, 1, 0);                       /* bad pointer (1) */
    check("badptr", r == -EFAULT, r);
    mask[0] = 1;
    r = sc(N_SETAFF, 0, sizeof(unsigned long), (long)mask, 0);
    check("self", r == 0, r);
    pid = sc(N_FORK, 0, 0, 0, 0);
    if (pid == 0) {
        long e;
        if (sc(N_SETRESUID, -1, 65534, -1, 0) != 0) sc(N_EXIT, 2, 0, 0, 0);
        e = sc(N_SETAFF, 1, sizeof(unsigned long), (long)mask, 0);
        sc(N_EXIT, e == -EPERM ? 0 : 1, 0, 0, 0);
    } else {
        int st = 0;
        sc(N_WAIT4, pid, (long)&st, 0, 0);
        check("owner", ((st & 0x7f) == 0) && (((st >> 8) & 0xff) == 0), (st >> 8) & 0xff);
    }
    out(failures ? "AFFINITY_ABI FAIL\n" : "AFFINITY_ABI PASS\n");
    sc(N_EXIT, failures != 0, 0, 0, 0);
}

__asm__(".globl _start\n_start:\n"
#ifdef __x86_64__
        "xor %ebp,%ebp\n and $-16,%rsp\n call _start_c\n");
#else
        "xor %ebp,%ebp\n and $-16,%esp\n call _start_c\n");
#endif
