/* SPDX-License-Identifier: GPL-2.0
 * Build as -static-pie, -fPIE -pie, and -no-pie. The JSON includes real maps
 * and placement classes for comparison with an ordinary x86-64 Linux kernel.
 * Personality and stack-limit cases re-exec: changing either after exec must
 * not be mistaken for changing the current mm's already-selected layout.
 */
#define _GNU_SOURCE
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/personality.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#define GUEST_LIMIT UINT64_C(0x7ffffffff000)
#define FOUR_GIB (UINT64_C(1) << 32)

static void quote(const char *s)
{
    putchar('"');
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') printf("\\%c", c);
        else if (c == '\n') fputs("\\n", stdout);
        else if (c == '\r') fputs("\\r", stdout);
        else if (c == '\t') fputs("\\t", stdout);
        else if (c < 32) printf("\\u%04x", c);
        else putchar(c);
    }
    putchar('"');
}

static int setup_failure(const char *mode)
{
    printf("{\"mode\":\"%s\",\"setup_errno\":%d,\"failures\":1}\n", mode, errno);
    return 77;
}

int main(int argc, char **argv)
{
    const char *mode = "default", *expect = "topdown";
    struct rlimit stack;
    int personality_value, has_interp = 0, failures = 0;
    Elf64_Ehdr header;
    const Elf64_Phdr *phdr;
    uintptr_t image = (uintptr_t)&main, stack_address = (uintptr_t)&stack;
    void *first, *second;
    int fd;
    FILE *maps;
    char line[2048];

    if (argc == 2 && (!strcmp(argv[1], "--compat") || !strcmp(argv[1], "--no-randomize") || !strcmp(argv[1], "--unlimited"))) {
        char *next[] = {argv[0], "--inspect", "topdown", argv[1] + 2, NULL};
        personality_value = personality(0xffffffffUL);
        if (personality_value < 0) return setup_failure(argv[1] + 2);
        if (!strcmp(argv[1], "--unlimited")) {
            if (getrlimit(RLIMIT_STACK, &stack)) return setup_failure("unlimited");
            stack.rlim_cur = RLIM_INFINITY;
            if (setrlimit(RLIMIT_STACK, &stack)) return setup_failure("unlimited");
        } else {
            unsigned long flags = (unsigned int)personality_value & ~(ADDR_COMPAT_LAYOUT | ADDR_NO_RANDOMIZE);
            if (!strcmp(argv[1], "--compat")) {
                flags |= ADDR_COMPAT_LAYOUT;
                next[2] = "legacy";
            } else flags |= ADDR_NO_RANDOMIZE;
            if (personality(flags) < 0) return setup_failure(argv[1] + 2);
        }
        execv("/proc/self/exe", next);
        return setup_failure(argv[1] + 2);
    }
    if (argc == 4 && !strcmp(argv[1], "--inspect")) {
        expect = argv[2];
        mode = argv[3];
    } else if (argc == 2 && !strcmp(argv[1], "--expect-legacy")) {
        expect = "legacy";
        mode = "legacy-sysctl";
    } else if (argc != 1) {
        fputs("usage: mmap_layout [--compat|--no-randomize|--unlimited|--expect-legacy]\n", stderr);
        return 2;
    }
    if (getrlimit(RLIMIT_STACK, &stack)) return setup_failure(mode);
    personality_value = personality(0xffffffffUL);
    if (personality_value < 0) return setup_failure(mode);
    fd = open("/proc/self/exe", O_RDONLY);
    if (fd < 0) return setup_failure(mode);
    if (read(fd, &header, sizeof(header)) != sizeof(header)) {
        close(fd);
        errno = EIO;
        return setup_failure(mode);
    }
    close(fd);
    if (memcmp(header.e_ident, ELFMAG, SELFMAG) || header.e_ident[EI_CLASS] != ELFCLASS64) return 2;
    phdr = (const Elf64_Phdr *)getauxval(AT_PHDR);
    if (!phdr || getauxval(AT_PHNUM) > 256) return 2;
    for (unsigned long i = 0; i < getauxval(AT_PHNUM); i++)
        if (phdr[i].p_type == PT_INTERP) has_interp = 1;

    first = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    second = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (first == MAP_FAILED || second == MAP_FAILED) return setup_failure(mode);
    *(volatile char *)first = 1;
    *(volatile char *)second = 2;
    int topdown = (uintptr_t)second < (uintptr_t)first;
    uintptr_t vdso = getauxval(AT_SYSINFO_EHDR), interpreter = getauxval(AT_BASE);
    uintptr_t brk = (uintptr_t)syscall(SYS_brk, 0);
    if (topdown != !strcmp(expect, "topdown")) failures++;
    if ((uintptr_t)first < FOUR_GIB || (uintptr_t)second < FOUR_GIB || (uintptr_t)first >= GUEST_LIMIT || (uintptr_t)second >= GUEST_LIMIT) failures++;
    if (stack_address < FOUR_GIB || stack_address >= GUEST_LIMIT) failures++;
    if (vdso < FOUR_GIB || vdso >= GUEST_LIMIT) failures++;
    if (has_interp && (interpreter < FOUR_GIB || interpreter >= GUEST_LIMIT)) failures++;
    if (header.e_type == ET_DYN && (image < FOUR_GIB || image >= GUEST_LIMIT || brk < FOUR_GIB || brk >= GUEST_LIMIT)) failures++;
    if (header.e_type == ET_DYN && has_interp && image < GUEST_LIMIT / 3 * 2) failures++;
    if (topdown && (uintptr_t)first >= stack_address) failures++;
    void *map32 = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
    void *lowhint32 = mmap((void *)0x20000, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
    void *highhint32 = mmap((void *)UINT64_C(0x400000000000), 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
    if (map32 == MAP_FAILED || lowhint32 == MAP_FAILED || highhint32 == MAP_FAILED) return setup_failure(mode);
    if ((uintptr_t)map32 < 0x40000000 || (uintptr_t)map32 >= 0x80000000 ||
        (uintptr_t)highhint32 < 0x40000000 || (uintptr_t)highhint32 >= 0x80000000 || lowhint32 != (void *)0x20000) failures++;
    *(volatile char *)map32 = 3;
    *(volatile char *)lowhint32 = 4;
    *(volatile char *)highhint32 = 5;
    void *fixed32 = mmap(first, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_32BIT, -1, 0);
    if (fixed32 != first) failures++;
    void *oversized32 = mmap(NULL, (size_t)UINT64_C(0x80001000), PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT | MAP_NORESERVE, -1, 0);
    int oversized_errno = errno;
    if (oversized32 != MAP_FAILED || oversized_errno != ENOMEM) failures++;
    if (oversized32 != MAP_FAILED) munmap(oversized32, (size_t)UINT64_C(0x80001000));
    maps = fopen("/proc/self/maps", "r");
    if (!maps) return setup_failure(mode);
    printf("{\"mode\":\"%s\",\"elf_type\":%u,\"has_interp\":%d,\"personality\":%u,\"stack_soft\":%" PRIu64 ",",
           mode, header.e_type, has_interp, (unsigned int)personality_value, (uint64_t)stack.rlim_cur);
    printf("\"image\":%" PRIuPTR ",\"anonymous_first\":%" PRIuPTR ",\"anonymous_second\":%" PRIuPTR ",\"stack\":%" PRIuPTR ",\"vdso\":%" PRIuPTR ",\"interpreter\":%" PRIuPTR ",\"brk\":%" PRIuPTR ",",
           image, (uintptr_t)first, (uintptr_t)second, stack_address, vdso, interpreter, brk);
    printf("\"map32\":%" PRIuPTR ",\"lowhint32\":%" PRIuPTR ",\"highhint32\":%" PRIuPTR ",\"fixed32\":%" PRIuPTR ",\"oversized32_errno\":%d,",
           (uintptr_t)map32, (uintptr_t)lowhint32, (uintptr_t)highhint32, (uintptr_t)fixed32, oversized_errno);
    printf("\"classes\":{\"allocation\":\"%s\",\"image\":\"%s\",\"anonymous\":\"high-user\",\"stack\":\"high-user\",\"vdso\":\"high-user\",\"interpreter\":\"%s\",\"heap\":\"%s\",\"map32\":\"below-2g\",\"fixed32\":\"high-fixed\"},\"maps\":[",
           topdown ? "topdown" : "legacy", header.e_type == ET_EXEC ? "fixed-exec" : has_interp ? "pie-two-thirds" : "mmap-loader",
           has_interp ? "high-user" : "absent", header.e_type == ET_DYN ? "high-user" : "fixed-exec");
    int comma = 0;
    while (fgets(line, sizeof(line), maps)) {
        if (comma++) putchar(',');
        quote(line);
    }
    if (ferror(maps)) failures++;
    fclose(maps);
    printf("],\"failures\":%d}\n", failures);
    munmap(first, 4096);
    munmap(second, 4096);
    munmap(map32, 4096);
    munmap(lowhint32, 4096);
    munmap(highhint32, 4096);
    return failures ? 1 : 0;
}
