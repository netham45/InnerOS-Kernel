#define _GNU_SOURCE
#include <sys/types.h>
#include <sys/param.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/procctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <link.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define PS5_PAGE_SIZE 16384UL
#define PS5_VA_CEILING UINT64_C(0xff00000000)
#define PS5_DECOY_START UINT64_C(0x200000000)
#define PS5_DECOY_END UINT64_C(0xa00000000)
/*
 * FreeBSD places rtld/libc/libthr in the logical native-VMA decoy window.
 * Let those host-runtime callers retain the real 4-KiB ABI; calls from the
 * low-address test/runtime image and the trampoline still see PS5 rules.
 */
#define PS5_THREAD_LIMIT 510U
#define PS5PROFILE_HOST_CALLER() \
    ps5profile_host_caller(__builtin_return_address(0))
#if __FreeBSD_version >= 1400000
typedef void *ps5profile_mprotect_address;
#else
typedef const void *ps5profile_mprotect_address;
#endif


static void *(*real_mmap_fn)(void *, size_t, int, int, int, off_t);
static int (*real_mprotect_fn)(ps5profile_mprotect_address, size_t, int);
static int (*real_munmap_fn)(void *, size_t);
static int (*real_open_fn)(const char *, int, ...);
static int (*real_openat_fn)(int, const char *, int, ...);
static int (*real_socket_fn)(int, int, int);
static int (*real_socketpair_fn)(int, int, int, int [2]);
static int (*real_accept_fn)(int, struct sockaddr *, socklen_t *);
#define STRINGIFY_INNER(value) #value
#define STRINGIFY(value) STRINGIFY_INNER(value)
static int (*real_pipe_fn)(int [2]);
static int (*real_posix_spawn_fn)(pid_t *, const char *,
    const posix_spawn_file_actions_t *, const posix_spawnattr_t *,
    char *const [], char *const []);
static int (*real_execve_fn)(const char *, char *const [], char *const []);
static int (*real_procctl_fn)(idtype_t, id_t, int, void *);
static int (*real_pthread_create_fn)(pthread_t *, const pthread_attr_t *,
    void *(*)(void *), void *);
__attribute__((visibility("hidden"))) void *ps5profile_real_fcntl;
__attribute__((visibility("hidden"))) int ps5profile_fd_kernel_bugs;
static _Atomic unsigned int live_threads;
static _Atomic int page_profile_active;
static _Thread_local int host_runtime_bypass;
static uintptr_t main_image_start = UINTPTR_MAX;
static uintptr_t main_image_end;

static int
record_main_image(struct dl_phdr_info *info, size_t size, void *opaque)
{
    (void)size;
    (void)opaque;
    for (Elf_Half index = 0; index < info->dlpi_phnum; ++index) {
        const Elf_Phdr *header = &info->dlpi_phdr[index];
        uintptr_t base = (uintptr_t)info->dlpi_addr;
        uintptr_t start, end;

        if (header->p_type != PT_LOAD ||
            header->p_vaddr > UINTPTR_MAX - base)
            continue;
        start = base + header->p_vaddr;
        if (header->p_memsz > UINTPTR_MAX - start)
            continue;
        end = start + header->p_memsz;
        if (start < main_image_start)
            main_image_start = start;
        if (end > main_image_end)
            main_image_end = end;
    }
    return (1);
}

static int
ps5profile_host_caller(void *caller)
{
    uintptr_t address = (uintptr_t)caller;

    return (main_image_start == UINTPTR_MAX ||
        address < main_image_start || address >= main_image_end);
}



static void *
next_symbol(const char *name)
{
    void *symbol = dlsym(RTLD_NEXT, name);
    if (symbol == NULL)
        _exit(125);
    return symbol;
}

static int
runner_path(const char *path)
{
    const char *name;

    if (path == NULL)
        return 0;
    name = strrchr(path, '/');
    name = name == NULL ? path : name + 1;
    return strcmp(name, "lkl-translated-runner") == 0 ||
        strcmp(name, "lkl-translated-runner-ps5profile") == 0;
}


static int
aligned_value(uint64_t value)
{
    return (value & (PS5_PAGE_SIZE - 1)) == 0;
}

static int
range_overlaps(uint64_t address, uint64_t length, uint64_t start, uint64_t end)
{
    return length > UINT64_MAX - address ||
        (address < end && address + length > start);
}

static int64_t
bootstrap_syscall6(uint64_t number, uint64_t argument1, uint64_t argument2,
    uint64_t argument3, uint64_t argument4, uint64_t argument5,
    uint64_t argument6)
{
    register uint64_t result __asm__("rax") = number;
    register uint64_t rdi_value __asm__("rdi") = argument1;
    register uint64_t rsi_value __asm__("rsi") = argument2;
    register uint64_t second_result __asm__("rdx") = argument3;
    register uint64_t r10 __asm__("r10") = argument4;
    register uint64_t r8 __asm__("r8") = argument5;
    register uint64_t r9 __asm__("r9") = argument6;
    unsigned char failed;
    /* The PS5 kernel does not preserve the argument registers across `syscall` (M247): every argument register is an in/out operand; rcx and r11 are the instruction's own clobbers. */
    __asm__ volatile("syscall; setc %1"
        : "+a"(result), "=qm"(failed), "+D"(rdi_value), "+S"(rsi_value),
          "+d"(second_result), "+r"(r10), "+r"(r8), "+r"(r9)
        :
        : "rcx", "r11", "memory");
    (void)second_result;
    if (failed) {
        errno = (int)result;
        return -1;
    }
    return (int64_t)result;
}

__attribute__((constructor)) static void
ps5profile_initialize(void)
{
    real_mmap_fn = next_symbol("mmap");
    real_mprotect_fn = next_symbol("mprotect");
    real_munmap_fn = next_symbol("munmap");
    real_open_fn = next_symbol("open");
    real_openat_fn = next_symbol("openat");
    real_socket_fn = next_symbol("socket");
    real_socketpair_fn = next_symbol("socketpair");
    real_accept_fn = next_symbol("accept");
    real_pipe_fn = next_symbol("pipe");
    real_posix_spawn_fn = next_symbol("posix_spawn");
    real_execve_fn = next_symbol("execve");
    real_procctl_fn = next_symbol("procctl");
    real_pthread_create_fn = next_symbol("pthread_create");
    if (dl_iterate_phdr(record_main_image, NULL) == 0 ||
        main_image_start == UINTPTR_MAX || main_image_end <= main_image_start)
        _exit(125);
    ps5profile_real_fcntl = next_symbol("fcntl");
    const char *fd_bugs = getenv("PS5PROFILE_RAW_FD_KERNEL_BUGS");
    ps5profile_fd_kernel_bugs = fd_bugs != NULL && strcmp(fd_bugs, "1") == 0;
    atomic_store_explicit(&page_profile_active, 1, memory_order_release);
}

void *
mmap(void *address, size_t length, int protection, int flags, int descriptor,
    off_t offset)
{
    /* dlsym may allocate before the constructor has resolved real mmap. */
    if (atomic_load_explicit(&page_profile_active, memory_order_acquire) == 0 ||
        PS5PROFILE_HOST_CALLER() || host_runtime_bypass) {
        if (real_mmap_fn != NULL)
            return real_mmap_fn(address, length, protection, flags, descriptor,
                offset);
        return (void *)(uintptr_t)bootstrap_syscall6(SYS_mmap,
            (uintptr_t)address, length, protection, flags,
            (uint64_t)(int64_t)descriptor, (uint64_t)offset);
    }
    uint64_t requested = (uint64_t)(uintptr_t)address;

    if (length == 0 || !aligned_value(length) ||
        (address != NULL && !aligned_value(requested)) ||
        !aligned_value((uint64_t)offset)) {
        errno = EINVAL;
        return MAP_FAILED;
    }
    if ((address != NULL && requested >= PS5_VA_CEILING) ||
        (address != NULL && range_overlaps(requested, length,
        PS5_DECOY_START, PS5_DECOY_END))) {
        errno = requested >= PS5_VA_CEILING ? ENOMEM : EEXIST;
        return MAP_FAILED;
    }
#ifdef MAP_ALIGNED
    if ((flags & MAP_FIXED) == 0) {
        flags = (flags & ~MAP_ALIGNMENT_MASK) | MAP_ALIGNED(14);
        /* Stay outside the decoy without imposing a fictitious 2 GiB cap. */
        if (address == NULL && (flags & MAP_32BIT) == 0)
            address = (void *)UINT64_C(0x1000000000);
    }
#endif
    void *result = real_mmap_fn(address, length, protection, flags, descriptor,
        offset);
    if (result != MAP_FAILED && ((uintptr_t)result >= PS5_VA_CEILING ||
        !aligned_value((uintptr_t)result) || range_overlaps((uintptr_t)result,
        length, PS5_DECOY_START, PS5_DECOY_END))) {
        int saved = ENOMEM;
        (void)real_munmap_fn(result, length);
        errno = saved;
        return MAP_FAILED;
    }
    return result;
}

int
mprotect(ps5profile_mprotect_address address, size_t length, int protection)
{
    if (atomic_load_explicit(&page_profile_active, memory_order_acquire) == 0 ||
        PS5PROFILE_HOST_CALLER() || host_runtime_bypass) {
        if (real_mprotect_fn != NULL)
            return real_mprotect_fn(address, length, protection);
        return (int)bootstrap_syscall6(SYS_mprotect, (uintptr_t)address,
            length, protection, 0, 0, 0);
    }
    uint64_t start = (uint64_t)(uintptr_t)address;
    if (!aligned_value(start) || length == 0 || !aligned_value(length)) {
        errno = EINVAL;
        return -1;
    }
    if (start >= PS5_VA_CEILING) {
        errno = ENOMEM;
        return -1;
    }
    return real_mprotect_fn(address, length, protection);
}

int
munmap(void *address, size_t length)
{
    if (atomic_load_explicit(&page_profile_active, memory_order_acquire) == 0 ||
        PS5PROFILE_HOST_CALLER() || host_runtime_bypass) {
        if (real_munmap_fn != NULL)
            return real_munmap_fn(address, length);
        return (int)bootstrap_syscall6(SYS_munmap, (uintptr_t)address,
            length, 0, 0, 0, 0);
    }
    uint64_t start = (uint64_t)(uintptr_t)address;
    if (!aligned_value(start) || length == 0 || !aligned_value(length)) {
        errno = EINVAL;
        return -1;
    }
    if (start >= PS5_VA_CEILING) {
        errno = ENOMEM;
        return -1;
    }
    return real_munmap_fn(address, length);
}

int
getpagesize(void)
{
    if (atomic_load_explicit(&page_profile_active, memory_order_acquire) == 0 ||
        PS5PROFILE_HOST_CALLER() || host_runtime_bypass)
        return 4096;
    return (int)PS5_PAGE_SIZE;
}

long
sysconf(int name)
{
    static long (*real_sysconf)(int);
    if (name == _SC_PAGESIZE &&
        atomic_load_explicit(&page_profile_active, memory_order_acquire) != 0 &&
        !PS5PROFILE_HOST_CALLER() && !host_runtime_bypass)
        return (long)PS5_PAGE_SIZE;
    if (real_sysconf == NULL)
        real_sysconf = next_symbol("sysconf");
    return real_sysconf(name);
}

int
execve(const char *path, char *const argv[], char *const environment[])
{
    if (runner_path(path)) {
        errno = EACCES;
        return -1;
    }
    return real_execve_fn(path, argv, environment);
}

int
posix_spawn(pid_t *pid, const char *path,
    const posix_spawn_file_actions_t *actions,
    const posix_spawnattr_t *attributes, char *const argv[],
    char *const environment[])
{
    if (runner_path(path))
        return EACCES;
    return real_posix_spawn_fn(pid, path, actions, attributes, argv,
        environment);
}
int
procctl(idtype_t idtype, id_t id, int command, void *argument)
{
    if (command == PROC_PDEATHSIG_CTL) {
        errno = ESRCH;
        return -1;
    }
    return real_procctl_fn(idtype, id, command, argument);
}

int
ptrace(int request, pid_t pid, caddr_t address, int data)
{
    (void)request; (void)pid; (void)address; (void)data;
    errno = EPERM;
    return -1;
}

__asm__(".text\n"
    ".globl fcntl\n"
    ".type fcntl,@function\n"
    "fcntl:\n"
    "cmpl $" STRINGIFY(F_DUPFD_CLOEXEC) ", %esi\n"
    "je 1f\n"
#ifdef F_DUP2FD_CLOEXEC
    "cmpl $" STRINGIFY(F_DUP2FD_CLOEXEC) ", %esi\n"
    "je 1f\n"
#endif
    "jmp *ps5profile_real_fcntl(%rip)\n"
    "1:\n"
    "cmpb $0, ps5profile_fd_kernel_bugs(%rip)\n"
    "je 2f\n"
    "subq $8, %rsp\n"
    "call __error@PLT\n"
    "addq $8, %rsp\n"
    "movl $" STRINGIFY(EOPNOTSUPP) ", (%rax)\n"
    "movl $-1, %eax\n"
    "ret\n"
    "2:\n"
    "jmp *ps5profile_real_fcntl(%rip)\n"
    ".size fcntl, .-fcntl\n");
static mode_t
open_mode(int flags, va_list arguments)
{
    return (flags & O_CREAT) != 0 ? (mode_t)va_arg(arguments, int) : 0;
}

int
open(const char *path, int flags, ...)
{
    va_list arguments;
    va_start(arguments, flags);
    mode_t mode = open_mode(flags, arguments);
    va_end(arguments);
    return real_open_fn(path, flags & ~O_CLOEXEC, mode);
}

int
openat(int directory, const char *path, int flags, ...)
{
    va_list arguments;
    va_start(arguments, flags);
    mode_t mode = open_mode(flags, arguments);
    va_end(arguments);
    return real_openat_fn(directory, path, flags & ~O_CLOEXEC, mode);
}

int socket(int domain, int type, int protocol) {
    return real_socket_fn(domain, type & ~(SOCK_CLOEXEC | SOCK_NONBLOCK), protocol);
}
int socketpair(int domain, int type, int protocol, int descriptors[2]) {
    return real_socketpair_fn(domain, type & ~(SOCK_CLOEXEC | SOCK_NONBLOCK),
        protocol, descriptors);
}
int accept4(int descriptor, struct sockaddr *address, socklen_t *length, int flags) {
    if ((flags & ~(SOCK_CLOEXEC | SOCK_NONBLOCK)) != 0) {
        errno = EINVAL;
        return -1;
    }
    return real_accept_fn(descriptor, address, length);
}
int pipe2(int descriptors[2], int flags) {
    if ((flags & ~(O_CLOEXEC | O_NONBLOCK)) != 0) {
        errno = EINVAL;
        return -1;
    }
    int result = real_pipe_fn(descriptors);
    if (result == 0 && (flags & O_NONBLOCK) != 0) {
        int (*native_fcntl)(int, int, ...) = ps5profile_real_fcntl;
        for (unsigned int index = 0; index < 2; index++) {
            int current = native_fcntl(descriptors[index], F_GETFL);
            if (current < 0 || native_fcntl(descriptors[index], F_SETFL,
                current | O_NONBLOCK) < 0)
                return -1;
        }
    }
    return result;
}

struct thread_start {
    void *(*entry)(void *);
    void *argument;
};

static void *
thread_entry(void *opaque)
{
    struct thread_start start = *(struct thread_start *)opaque;
    free(opaque);
    void *result = start.entry(start.argument);
    atomic_fetch_sub_explicit(&live_threads, 1, memory_order_relaxed);
    return result;
}

int
pthread_create(pthread_t *thread, const pthread_attr_t *attributes,
    void *(*entry)(void *), void *argument)
{
    unsigned int old = atomic_fetch_add_explicit(&live_threads, 1,
        memory_order_relaxed);
    if (old >= PS5_THREAD_LIMIT) {
        atomic_fetch_sub_explicit(&live_threads, 1, memory_order_relaxed);
        return EAGAIN;
    }
    struct thread_start *start = malloc(sizeof(*start));
    if (start == NULL) {
        atomic_fetch_sub_explicit(&live_threads, 1, memory_order_relaxed);
        return ENOMEM;
    }
    start->entry = entry;
    start->argument = argument;
    host_runtime_bypass = 1;
    int result = real_pthread_create_fn(thread, attributes, thread_entry, start);
    host_runtime_bypass = 0;
    if (result != 0) {
        free(start);
        atomic_fetch_sub_explicit(&live_threads, 1, memory_order_relaxed);
    }
    return result;
}
