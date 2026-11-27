#define _GNU_SOURCE
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

/* A real static Linux child of the blocking fixture PID 1. No helper process
 * runs inside the measurement window. The controller takes a CORE snapshot
 * while the first stdin read sleeps, sends G, then waits for the NEXT read.
 * That final sentinel contributes exactly one dispatcher/read counter entry;
 * the million libc calls between the reads must contribute zero. */
#define CALLS 1000000U
#define FLOOR_CALLS 10000U
static uint64_t samples[CALLS];
static uint64_t floor_samples[FLOOR_CALLS];
static char maps_text[65536];
static char stdout_buffer[4096];

_Static_assert(sizeof(time_t) == 8, "Linux x86-64 time_t required");
_Static_assert(sizeof(struct timespec) == 16, "Linux x86-64 timespec required");
_Static_assert(sizeof(struct timeval) == 16, "Linux x86-64 timeval required");

static uint64_t counter(void)
{
    unsigned low, high;
    __asm__ volatile("lfence; rdtsc" : "=a"(low), "=d"(high) :: "memory");
    return ((uint64_t)high << 32) | low;
}

static uint64_t median(uint64_t *values, size_t count)
{
    size_t low = 0, high = count - 1, middle = count / 2;
    while (low < high) {
        uint64_t pivot = values[low + (high - low) / 2];
        size_t left = low, right = high;
        for (;;) {
            while (values[left] < pivot) ++left;
            while (values[right] > pivot) --right;
            if (left > right) break;
            uint64_t value = values[left];
            values[left] = values[right];
            values[right] = value;
            ++left;
            if (right == 0) break;
            --right;
        }
        if (middle <= right) high = right;
        else if (middle >= left) low = left;
        else break;
    }
    return values[middle];
}

static uint64_t nanoseconds(uint64_t ticks, uint64_t frequency)
{
    return (uint64_t)(((__uint128_t)ticks * UINT64_C(1000000000)) / frequency);
}

static int compare_time(int64_t a_sec, int64_t a_frac,
                        int64_t b_sec, int64_t b_frac)
{
    if (a_sec != b_sec) return a_sec < b_sec ? -1 : 1;
    return a_frac < b_frac ? -1 : a_frac > b_frac;
}

static int fail(const char *step, int error)
{
    printf("{\"fixture\":\"core_vdso_probe\",\"event\":\"failure\","
           "\"step\":\"%s\",\"errno\":%d,\"ok\":false,\"exit_status\":1,\"timed_out\":false}\n",
           step, error);
    fflush(stdout);
    return 1;
}

static int mappings(void)
{
    unsigned long address = getauxval(AT_SYSINFO_EHDR);
    unsigned long vdso_start = 0, vdso_end = 0, vvar_start = 0, vvar_end = 0;
    char vdso_permissions[5] = {0}, vvar_permissions[5] = {0};
    size_t used = 0;
    int descriptor = open("/proc/self/maps", O_RDONLY);
    if (descriptor < 0) return fail("open-maps", errno);
    for (;;) {
        ssize_t bytes = read(descriptor, maps_text + used, sizeof(maps_text) - 1 - used);
        if (bytes < 0 && errno == EINTR) continue;
        if (bytes < 0) { int error = errno; close(descriptor); return fail("read-maps", error); }
        if (bytes == 0) break;
        used += (size_t)bytes;
        if (used == sizeof(maps_text) - 1) { close(descriptor); return fail("maps-truncated", EOVERFLOW); }
    }
    close(descriptor);
    maps_text[used] = 0;
    for (char *line = maps_text; *line;) {
        char *end = strchr(line, '\n');
        if (end != NULL) *end = 0;
        unsigned long start, finish;
        char permissions[5];
        if (sscanf(line, "%lx-%lx %4s", &start, &finish, permissions) == 3) {
            if (strstr(line, "[vdso]") != NULL) {
                vdso_start = start; vdso_end = finish;
                memcpy(vdso_permissions, permissions, sizeof(permissions));
            }
            if (strstr(line, "[vvar]") != NULL) {
                vvar_start = start; vvar_end = finish;
                memcpy(vvar_permissions, permissions, sizeof(permissions));
            }
        }
        if (end == NULL) break;
        line = end + 1;
    }
    if (address == 0 || address < vdso_start || address >= vdso_end ||
        vdso_permissions[0] != 'r' || vdso_permissions[1] != '-' || vdso_permissions[2] != 'x' ||
        vvar_start == 0 || vvar_end <= vvar_start ||
        vvar_permissions[0] != 'r' || vvar_permissions[1] != '-')
        return fail("auxv-and-vmas", EPROTO);
    const Elf64_Ehdr *header = (const void *)(uintptr_t)address;
    if (memcmp(header->e_ident, ELFMAG, SELFMAG) != 0 ||
        header->e_ident[EI_CLASS] != ELFCLASS64 || header->e_ident[EI_DATA] != ELFDATA2LSB ||
        header->e_type != ET_DYN || header->e_machine != EM_X86_64)
        return fail("vdso-elf", ENOEXEC);
    printf("{\"fixture\":\"core_vdso_probe\",\"event\":\"mappings\",\"ok\":true,"
           "\"at_sysinfo_ehdr\":%lu,\"vdso_start\":%lu,\"vdso_end\":%lu,"
           "\"vvar_start\":%lu,\"vvar_end\":%lu,\"vdso_permissions\":\"%s\","
           "\"vvar_permissions\":\"%s\"}\n",
           address, vdso_start, vdso_end, vvar_start, vvar_end,
           vdso_permissions, vvar_permissions);
    return 0;
}

static int bracket_clock(clockid_t clock)
{
    struct timespec before, value, after;
    if (syscall(SYS_clock_gettime, clock, &before) != 0 ||
        clock_gettime(clock, &value) != 0 ||
        syscall(SYS_clock_gettime, clock, &after) != 0)
        return fail("clock-gettime", errno);
    int ok = value.tv_nsec >= 0 && value.tv_nsec < 1000000000 &&
        compare_time(before.tv_sec, before.tv_nsec, value.tv_sec, value.tv_nsec) <= 0 &&
        compare_time(value.tv_sec, value.tv_nsec, after.tv_sec, after.tv_nsec) <= 0;
    printf("{\"fixture\":\"core_vdso_probe\",\"event\":\"clock-bracket\","
           "\"clock_id\":%d,\"ok\":%s,\"before_sec\":%lld,\"before_nsec\":%ld,"
           "\"libc_sec\":%lld,\"libc_nsec\":%ld,\"after_sec\":%lld,\"after_nsec\":%ld}\n",
           clock, ok ? "true" : "false", (long long)before.tv_sec, before.tv_nsec,
           (long long)value.tv_sec, value.tv_nsec, (long long)after.tv_sec, after.tv_nsec);
    return ok ? 0 : fail("clock-bracket", EPROTO);
}

static int bracket_other(void)
{
    struct timeval before, value, after;
    if (syscall(SYS_gettimeofday, &before, NULL) != 0 || gettimeofday(&value, NULL) != 0 ||
        syscall(SYS_gettimeofday, &after, NULL) != 0)
        return fail("gettimeofday", errno);
    if (value.tv_usec < 0 || value.tv_usec >= 1000000 ||
        compare_time(before.tv_sec, before.tv_usec, value.tv_sec, value.tv_usec) > 0 ||
        compare_time(value.tv_sec, value.tv_usec, after.tv_sec, after.tv_usec) > 0)
        return fail("gettimeofday-bracket", EPROTO);
    printf("{\"fixture\":\"core_vdso_probe\",\"event\":\"gettimeofday-bracket\",\"ok\":true,"
           "\"libc_sec\":%lld,\"libc_usec\":%ld}\n", (long long)value.tv_sec, value.tv_usec);

    time_t raw_before, raw_after, stored = 0;
    long first = syscall(SYS_time, &raw_before);
    time_t now = time(&stored);
    long last = syscall(SYS_time, &raw_after);
    if (first == -1 || now == (time_t)-1 || last == -1 || first != raw_before || last != raw_after ||
        now != stored || now < raw_before || now > raw_after)
        return fail("time-bracket", EPROTO);
    printf("{\"fixture\":\"core_vdso_probe\",\"event\":\"time-bracket\",\"ok\":true,\"libc_sec\":%lld}\n",
           (long long)now);

    unsigned cpu_before, node_before, cpu, node, cpu_after, node_after;
    unsigned long pin_mask;
    /* getcpu names the host CPU the thread runs on (since fbe2bcdb; it used to be 0, the one Linux CPU): confine the thread to the CPU it is on so the three
     * answers must agree, and require a CPU the guest reports. */
    if (syscall(SYS_getcpu, &cpu_before, &node_before, NULL) != 0 || cpu_before >= 64 ||
        (pin_mask = 1UL << cpu_before, syscall(SYS_sched_setaffinity, 0, sizeof pin_mask, &pin_mask) != 0))
        return fail("getcpu-pin", errno);
    if (getcpu(&cpu, &node) != 0 || syscall(SYS_getcpu, &cpu_after, &node_after, NULL) != 0)
        return fail("getcpu", errno);
    if (cpu != cpu_before || cpu_after != cpu ||
        node_before != 0 || node != node_before || node_after != node)
        return fail("getcpu-linux-topology", EPROTO);
    printf("{\"fixture\":\"core_vdso_probe\",\"event\":\"getcpu-bracket\",\"ok\":true,\"cpu\":%u,\"node\":%u}\n",
           cpu, node);
    return 0;
}

int main(int argc, char **argv)
{
    char *end;
    if (argc != 2) return 2;
    errno = 0;
    uint64_t frequency = strtoull(argv[1], &end, 10);
    if (errno != 0 || *argv[1] == 0 || *end != 0 || frequency == 0) return 2;
    setvbuf(stdout, stdout_buffer, _IOLBF, sizeof(stdout_buffer));
    if (mappings() != 0) return 1;
    static const clockid_t clocks[] = { CLOCK_REALTIME, CLOCK_MONOTONIC, CLOCK_MONOTONIC_RAW,
        CLOCK_REALTIME_COARSE, CLOCK_MONOTONIC_COARSE, CLOCK_BOOTTIME, CLOCK_TAI };
    for (size_t n = 0; n < sizeof(clocks) / sizeof(clocks[0]); ++n)
        if (bracket_clock(clocks[n]) != 0) return 1;
    if (bracket_other() != 0) return 1;
    for (size_t n = 0; n < FLOOR_CALLS; ++n) {
        uint64_t start = counter();
        floor_samples[n] = counter() - start;
    }
    uint64_t floor = median(floor_samples, FLOOR_CALLS);
    for (size_t n = 0; n < CALLS; n += 4096 / sizeof(samples[0]))
        ((volatile uint64_t *)samples)[n] = 0;
    struct timespec value;
    for (unsigned n = 0; n < 1000; ++n)
        if (clock_gettime(CLOCK_MONOTONIC, &value) != 0) return fail("warmup", errno);
    printf("{\"fixture\":\"core_vdso_probe\",\"event\":\"ready\",\"ok\":true,"
           "\"linux_pid\":%ld,\"iterations\":%u,\"tsc_hz\":%" PRIu64 "}\n", (long)getpid(), CALLS, frequency);
    fflush(stdout);
    char token;
    if (read(0, &token, 1) != 1 || token != 'G') return fail("start-gate", EIO);
    int loop_error = 0;
    for (unsigned n = 0; n < CALLS; ++n) {
        uint64_t start = counter();
        int result = clock_gettime(CLOCK_MONOTONIC, &value);
        uint64_t finish = counter();
        samples[n] = finish - start;
        if (result != 0 && loop_error == 0) loop_error = errno != 0 ? errno : EIO;
    }
    /* No write, clock query, allocation or other libc operation intervenes
     * between the measured loop and this one raw-read sentinel. */
    if (read(0, &token, 1) != 1 || token != 'A') return fail("finish-gate", EIO);
    uint64_t p50 = median(samples, CALLS);
    printf("{\"fixture\":\"core_vdso_probe\",\"event\":\"result\",\"ok\":%s,"
           "\"iterations\":%u,\"clock_id\":%d,\"loop_errno\":%d,\"p50_tsc\":%" PRIu64 ","
           "\"p50_ns\":%" PRIu64 ",\"counter_floor_tsc\":%" PRIu64 ",\"counter_floor_ns\":%" PRIu64 ","
           "\"adjusted_p50_ns\":%" PRIu64 ",\"exit_status\":%d,\"timed_out\":false}\n",
           loop_error == 0 ? "true" : "false", CALLS, CLOCK_MONOTONIC, loop_error, p50,
           nanoseconds(p50, frequency), floor, nanoseconds(floor, frequency),
           nanoseconds(p50 > floor ? p50 - floor : 0, frequency), loop_error != 0);
    fflush(stdout);
    return loop_error != 0;
}
