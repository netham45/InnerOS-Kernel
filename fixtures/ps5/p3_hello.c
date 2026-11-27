/* Freestanding static x86-64 program spawned by LKL_CTL_SPAWN. */
typedef long s64;
typedef unsigned long u64;

#define AT_FDCWD (-100)
#define O_CREAT 0100
#define O_TRUNC 01000
#define O_RDWR 2

static s64 sc(s64 n, s64 a, s64 b, s64 c, s64 d)
{
    register s64 r10 __asm__("r10") = d;
    s64 ret;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10) : "rcx", "r11", "memory");
    return ret;
}


static u64 number(char *p, u64 value)
{
    char digits[21];
    u64 n = 0, i = 0;
    do {
        digits[n++] = (char)('0' + value % 10);
        value /= 10;
    } while (value);
    while (n)
        p[i++] = digits[--n];
    return i;
}

static u64 append(char *dst, const char *src, u64 cap)
{
    u64 i = 0;
    while (i < cap && src[i]) {
        dst[i] = src[i];
        i++;
    }
    return i;
}

/* Linux initial stack: argc, argv[argc], NULL, envp[], NULL. */
__attribute__((used)) void hello_main(u64 *stack)
{
    const u64 argc = stack[0];
    const char *const *argv = (const char *const *)(stack + 1);
    const char *const *envp = argv + argc + 1;
    const char *tmp = "/tmp";
    static const char data[] = "p3 spawn readback\n";
    char line[256], path[256], got[sizeof(data)];
    u64 n = 0, t, i, j;
    s64 fd, status = 7;

    for (i = 0; envp[i]; i++) {
        const char *p = envp[i];
        static const char key[] = "P3_TMPDIR=";
        for (j = 0; j < sizeof(key) - 1 && p[j] == key[j]; j++) {}
        if (j == sizeof(key) - 1)
            tmp = p + j;
    }
    n += append(line + n, "P3S: hello argc=", sizeof(line) - n);
    n += number(line + n, argc);
    n += append(line + n, " argv1=", sizeof(line) - n);
    n += append(line + n, argc > 1 ? argv[1] : "(none)", sizeof(line) - n - 40);
    n += append(line + n, " uid=", sizeof(line) - n);
    n += number(line + n, (u64)sc(102, 0, 0, 0, 0));
    line[n++] = '\n';
    sc(1, 1, (s64)line, n, 0);
    sc(1, 2, (s64)line, n, 0);

    /* Deliberately exercise arithmetic and a guest Linux file, not the host's libc. */
    t = 0;
    for (i = 0; i < 32; i++)
        t += i * i;
    if (t != 10416)
        status = 23;
    n = append(path, tmp, sizeof(path) - 32);
    if (tmp[n] != '\0')
        status = 23;
    n += append(path + n, "/p3_hello.txt", sizeof(path) - n - 1);
    path[n] = '\0';
    if (status == 7) {
        fd = sc(257, AT_FDCWD, (s64)path, O_CREAT | O_TRUNC | O_RDWR, 0600);
        if (fd < 0) {
            status = 23;
        } else {
            if (sc(1, fd, (s64)data, sizeof(data) - 1, 0) != (s64)(sizeof(data) - 1) ||
                sc(8, fd, 0, 0, 0) != 0 ||
                sc(0, fd, (s64)got, sizeof(data) - 1, 0) != (s64)(sizeof(data) - 1)) {
                status = 23;
            } else {
                for (i = 0; i < sizeof(data) - 1; i++)
                    if (got[i] != data[i])
                        status = 23;
            }
            sc(3, fd, 0, 0, 0);
            sc(263, AT_FDCWD, (s64)path, 0, 0);
        }
    }
    if (status != 7) {
        static const char fail[] = "P3S: file/compute FAIL\n";
        sc(1, 2, (s64)fail, sizeof(fail) - 1, 0);
    }
    sc(231, status, 0, 0, 0);
    for (;;)
        sc(35, (s64)&(struct { s64 sec, nsec; }){60, 0}, 0, 0, 0);
}

__attribute__((naked, noreturn)) void _start(void)
{
    __asm__ volatile("mov %rsp, %rdi\n\tand $-16, %rsp\n\tcall hello_main");
}
