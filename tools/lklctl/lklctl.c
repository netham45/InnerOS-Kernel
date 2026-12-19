/* Native FreeBSD controller: kernel tables are supplied only by the loader. */
#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/disk.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "lkl_core_abi.h"
#include "iso_boot.h"
#include "hostfs_cmd.h"
#include "lkl_core_test_abi.h"
#include "lkl_bridge_abi.h"
#include "lkl_host_selftest.h"
#include "lkl_net_selftest.h"
#include "lkl_mm_selftest.h"
#include <sys/wait.h>
#include <setjmp.h>
#include "lkl_acct.h"
#include "lkl_profile.h"
#include "lkl_kobs.h"
#include "display_rfb.h"
#include "lkl_console_server.h"
#include "lkl_config.h"

int lklctl_k0(void);
static int ctl_number;
static volatile sig_atomic_t stopping;

static void usage(void)
{
    fprintf(stderr, "usage: lklctl {init|state|status|halt|reset|k0}\n"
        "       lklctl boot [--iso INSTALLER.iso] [--ram-mib N [--ram-min-mib M]] [--ncpus N] [--cmdline TEXT] [--init PATH] [--init-arg A]... [--init-env K=V]... [--mount-root [--early-mounts]] [--root-disk N] [--root-part N] [--root-opts DATA] [--root-fstype T] [--mount DISK:FSTYPE:/DIR[:ro,nosuid,nodev,noexec,mkdir,part=N]]... [--xmount \"FLAGS|SOURCE|FSTYPE|/PATH[|OPTIONS]\"]... [--newroot /DIR] [--disk-ro IMAGE] [--disk-rw IMAGE] [--netdev [--net-address A.B.C.D]] [--gpu DIR NAME [--gpu-contexts N] [--gpu-region-mib N] [--gpu-require-server] [--gpu-virgl] [--gpu-scanout WxH[@HZ] [--gpu-scanout-crc] [--gpu-display DIR NAME]]] [--snd DIR NAME [--snd-require-server]] [--no-oracle] [--perf] [--one-host-cpu[=N]] [--trace] [--alloc-audit] [--fastcall] [--fastfutex] [--fastident] [--lease-watchdog-ms N]\n"
        "       --disk-swap and --disk-grow flag the preceding disk; swap needs a writable dedicated disk, and grow needs a writable ext4 root disk.\n"
        "       --disk-stripe-set SIZE/STRIPE@P0|...|PN appends one host-only stripe set to the preceding --disk-rw disk; P0 must match that disk for the first set.\n"
        "       --no-fastfutex disables the private futex-wake fast path on SMP cores.\n"
        "       lklctl spawn [--console] PATH [ARG ...]\n"
        "       lklctl wait [--nohang] PID\n"
        "       lklctl console {read-out|read-err|write-in TEXT [--hup|--tty]|hup-in|winsize ROWS COLS [XPIXEL YPIXEL]}\n"
        "       lklctl gpu stats | gpu display off | gpu display on [WxH]\n"
        "       lklctl input keyboard|tablet TYPE CODE VALUE [TYPE CODE VALUE]...\n"
        "       lklctl snd stats\n"
        "       lklctl host {mem|proc-list|proc-info PID|proc-maps PID|active [PID]|phys-info|phys-read PA LEN|ram-pa GPA}\n"
        "       lklctl balloon {query|target PAGES|get [OFF]|put OFF EPOCH|lend GROUPS HOLD_MS|wait-actual-ge PAGES MS|wait-actual-le PAGES MS|wait-reclaim MS}\n"
        "       lklctl bridge add --dir DIR --name SOCKNAME --guest PATH [--mode OCTAL] [--uid N] [--gid N] [--max-conn N] [--no-memfd-shm] | remove --id N | stats\n"
        "       lklctl logs [--follow] [--tail] [--poll-us 100..1000000] [--output FILE] (tail starts at current ring head; default reads from zero and polls at 100ms)\n"
        "       lklctl trace [--from SEQ]        (JSONL of the syscall/process trace ring; BOOT needs --trace)\n"
        "       lklctl status                    (read-only lifecycle counters: kthreads, armed callouts/upcalls, threads in the blob, wired memory)\n"
        "       lklctl snapshot {cpu|irq-timer|ext-user|census|core|tasks|net|lease|perf|build} [--threads|--cpus] [FILE]\n"
        "       lklctl test-vfs {read|write} PATH [DATA]\n"
        "       lklctl test-fault {bug|null|gp}\n"
        "       lklctl test-stack\n"
        "       lklctl test-unproject LINUX_TGID        (test blobs: detach that process's native projection: its next fault must END it, not loop)\n"
        "       lklctl test-procfail STEP COUNT (test blobs: force the next COUNT thread/process creations to fail at STEP 1-6; STEP 0 clears; prints per-step hit counters)\n"
        "       lklctl test-prof {start|stop|dump}     (test blobs: the lkl_prof event ring of core/include/lkl_prof.h)\n"
        "       lklctl test-lease HOLD_MS [BUDGET_MS [SPIN_KIND]] (test blobs: sleep holding the CPU lease; set the ctl lease budget; SPIN_KIND 1-4 spins instead: 1 plain 2 irq 3 inhibit 4 critical)\n"
        "       lklctl test-hostops [--no-dead]\n"
        "       lklctl test-net\n"
        "       lklctl test-mm\n"
        "       lklctl rfb --port N [--png FILE] [--wav FILE] [--guest PATH] [--timeout SECONDS]\n");
    exit(2);
}

static unsigned long long number(const char *text)
{
    char *end;
    unsigned long long value;
    errno = 0;
    if (!*text || *text == '-') usage();
    value = strtoull(text, &end, 0);
    if (errno || *end) usage();
    return value;
}

static int append_stripe_set(struct lkl_boot_disk *disk, const char *spec)
{
    char *text = strdup(spec), *at, *slash, *end, *cursor;
    struct lkl_boot_stripe_set *sets;
    lkl_s32 *fds;
    unsigned long long bytes, stripe, expected, count = 1;
    unsigned base = disk->stripe_set_count;

    if (!text)
        return -ENOMEM;
    at = strchr(text, '@');
    slash = strchr(text, '/');
    if (!at || !slash || slash > at || disk->flags & LKL_BOOT_F_DISK_RO)
        goto invalid;
    *at++ = *slash++ = '\0';
    errno = 0;
    bytes = strtoull(text, &end, 10);
    if (errno || *end || !bytes || bytes > INT64_MAX - disk->size)
        goto invalid;
    errno = 0;
    stripe = strtoull(slash, &end, 10);
    if (errno || *end || (stripe != 65536 && stripe != 262144 && stripe != 1048576) ||
        bytes % stripe)
        goto invalid;
    expected = (bytes - 1) / LKL_BOOT_STRIPE_MAX_PART_BYTES + 1;
    if (expected < LKL_BOOT_STRIPE_MIN_PARTS)
        expected = LKL_BOOT_STRIPE_MIN_PARTS;
    for (const char *p = at; *p; p++)
        count += *p == '|';
    if (count != expected || bytes / stripe < count ||
        ((bytes / stripe + count - 1) / count) * stripe > LKL_BOOT_STRIPE_MAX_PART_BYTES ||
        base == UINT32_MAX)
        goto invalid;
    fds = malloc(count * sizeof(*fds));
    if (!fds) {
        free(text);
        return -ENOMEM;
    }
    for (unsigned i = 0; i < count; i++)
        fds[i] = -1;
    sets = realloc((void *)disk->stripe_sets, (base + 1) * sizeof(*sets));
    if (!sets) {
        free(fds);
        free(text);
        return -ENOMEM;
    }
    disk->stripe_sets = sets;
    sets[base] = (struct lkl_boot_stripe_set){
        .size = bytes, .part_count = count, .stripe_bytes = stripe, .fds = fds,
    };
    disk->stripe_set_count++;
    cursor = at;
    for (unsigned i = 0; i < count; i++) {
        char *next = strchr(cursor, '|');
        struct stat st, previous;
        const unsigned long long nstripes = bytes / stripe;
        const off_t part_bytes = (off_t)((nstripes / count + (i < nstripes % count)) * stripe);
        int fd;

        if (next)
            *next++ = '\0';
        if (*cursor != '/' || (i + 1 < count ? next == NULL : next != NULL))
            goto invalid;
        fd = base == 0 && i == 0 ? disk->fd : open(cursor, O_RDWR);
        if (fd < 0) {
            perror(cursor);
            goto invalid;
        }
        fds[i] = fd;
        if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size != part_bytes) {
            fprintf(stderr, "striped file has wrong size: %s (expected %lld)\n",
                    cursor, (long long)part_bytes);
            goto invalid;
        }
        if (base == 0 && i == 0 && (stat(cursor, &previous) ||
            previous.st_dev != st.st_dev || previous.st_ino != st.st_ino))
            goto invalid;
        cursor = next;
    }
    if (base == 0)
        disk->size = bytes;
    else
        disk->size += bytes;
    disk->flags |= LKL_BOOT_F_DISK_STRIPED;
    free(text);
    return 0;
invalid:
    free(text);
    return -EINVAL;
}

static int control(unsigned int op, void *arg, const char *name)
{
    struct lkl_profile_scope scope = lkl_profile_push(LKL_P_CONTROL, 0);
    int result = (int)syscall(ctl_number, op, arg);
    int saved_errno = errno;
    lkl_profile_pop(&scope);
    errno = saved_errno;
    if (result == -1)
        fprintf(stderr, "{\"operation\":\"%s\",\"errno\":%d,\"error\":\"%s\"}\n", name, errno, strerror(errno));
    errno = saved_errno;
    return result == -1 ? 1 : 0;
}

static int attach(void)
{
    size_t size = sizeof(ctl_number);
    if (sysctlbyname("kern.lkl_loader.bootstrap", &ctl_number, &size, NULL, 0) == -1) {
        perror("kern.lkl_loader.bootstrap");
        return 1;
    }
    /* The native bootstrap validates kernel-owned tables, INITs if necessary,
     * and ATTACHes this process. Later calls to the number are ctl(op,arg). */
    long result = syscall(ctl_number, 0);
    if (result == -1) { perror("loader INIT/ATTACH"); return 1; }
    if (result != ctl_number) { fprintf(stderr, "bootstrap returned unexpected control number\n"); return 1; }
    return 0;
}

static int state(void)
{
    struct lkl_ctl_state_args a = { .size = sizeof(a) };
    if (control(LKL_CTL_STATE, &a, "state")) return 1;
    printf("{\"operation\":\"state\",\"state\":%u,\"dead_reason\":%u,\"boot_generation\":%llu}\n", a.state, a.dead_reason, a.boot_generation);
    return 0;
}

/*
 * RAM preflight.  LKL RAM is wired host memory taken page by page at BOOT; asking for more than the host can ever supply fails deep inside
 * BOOT (after the core's own RAM reserve has already tried and released everything).  Compare the request with what the host can supply
 * and say so in plain words.  "Can supply" is the free pages PLUS the pages the page allocator reclaims on demand (inactive, laundry,
 * 11.x cache): right after a large file copy nearly all memory is buffer cache, and counting only free pages would refuse every big guest.
 * The check is a hint, never a promise: BOOT itself still fails cleanly (ENOMEM) when reclaim cannot deliver.
 * Headroom: the core's own tables, kernel stacks and the host's reserve (max of 32 MiB and 1/32 of the request).
 * Returns the supply in bytes (0 when the sysctls are unavailable: no preflight is possible then and BOOT decides).
 */
static int counter(const char *name, unsigned *out)
{
    size_t size = sizeof(*out);

    *out = 0;
    return sysctlbyname(name, out, &size, NULL, 0);
}

static unsigned long long host_free_bytes(void)
{
    unsigned supply, part;
    unsigned long long pages;
    int page_size = 0;
    size_t psize = sizeof(page_size);

    if (counter("vm.stats.vm.v_free_count", &supply) == -1 ||
        sysctlbyname("hw.pagesize", &page_size, &psize, NULL, 0) == -1 || page_size <= 0)
        return 0;
    pages = supply;
    if (counter("vm.stats.vm.v_inactive_count", &part) == 0) pages += part;
    if (counter("vm.stats.vm.v_laundry_count", &part) == 0) pages += part;     /* 11.2+ */
    if (counter("vm.stats.vm.v_cache_count", &part) == 0) pages += part;       /* 11.x (0 or absent on 14) */
    return pages * (unsigned long long)page_size;
}

static unsigned long long ram_headroom(unsigned long long request)
{
    unsigned long long h = request / 32;

    return h > (32ULL << 20) ? h : (32ULL << 20);
}

/* 0 = go on (maybe with *ram reduced to what fits, never below min), 1 = refuse (message printed) */
static int ram_preflight(unsigned long long *ram, unsigned long long min)
{
    unsigned long long free_bytes = host_free_bytes(), want = *ram;

    if (free_bytes == 0 || free_bytes >= want + ram_headroom(want))
        return 0;
    if (min != 0 && min < want) {
        unsigned long long fit = free_bytes / (1ULL << 20) * (1ULL << 20);

        while (fit >= (1ULL << 20) && fit + ram_headroom(fit) > free_bytes)
            fit -= 1ULL << 20;
        if (fit >= min) {
            fprintf(stderr, "lklctl: requested %llu MiB, free+reclaimable %llu MiB: booting with %llu MiB (--ram-min-mib %llu)\n",
                want >> 20, free_bytes >> 20, fit >> 20, min >> 20);
            *ram = fit;
            return 0;
        }
    }
    fprintf(stderr, "lklctl: not enough free memory: requested %llu MiB (+%llu MiB headroom), free+reclaimable %llu MiB; lower --ram-mib or free host memory\n",
        want >> 20, ram_headroom(want) >> 20, free_bytes >> 20);
    return 1;
}

static int boot(int argc, char **argv)
{
    struct lkl_ctl_boot_args a = { .size = sizeof(a), .ram_bytes = 256ULL << 20 };
    unsigned i;
    int status = 1;
    unsigned long long ram_min = 0;
    int no_oracle = 0;                  /* desktop profile: boot without the in-LKL oracle devices (VKMS, snd-aloop) */
    const char *iso = NULL;
    void *initrd = NULL;
    char iso_cmdline[768];
    static char abuf[4096], ebuf[4096];
    unsigned alen = 0, elen = 0;
#ifdef LKL_BOOT_F_MOUNT_ROOT
    static struct lkl_boot_mount mounts[LKL_BOOT_MAX_MOUNTS];
    static char mount_text[LKL_BOOT_MAX_MOUNTS][160];
#endif
#ifdef LKL_BOOT_XMOUNTS
    static struct lkl_boot_xmount xmounts[LKL_BOOT_MAX_XMOUNTS];
    static char xmount_text[LKL_BOOT_MAX_XMOUNTS][512];
#endif
    for (int n = 0; n < argc; n++) {
        const char *option = argv[n];
#ifndef LKL_BOOT_F_MOUNT_ROOT
        if (!strcmp(option, "--mount-root") || !strcmp(option, "--root-disk") ||
            !strcmp(option, "--root-fstype") || !strcmp(option, "--root-part") || !strcmp(option, "--root-opts") || !strcmp(option, "--mount") || !strcmp(option, "--xmount") || !strcmp(option, "--newroot")) {
            fprintf(stderr, "root-mount BOOT options unavailable in this frozen ABI bundle\n");
            goto out;
        }
#endif
        if (!strcmp(option, "--netdev")) { a.netdev = 1; continue; }
        if (!strcmp(option, "--no-oracle")) { no_oracle = 1; continue; }
        if (!strcmp(option, "--gpu-require-server")) { a.gpu_flags |= LKL_BOOT_GPU_F_REQUIRE_SERVER; continue; }
        if (!strcmp(option, "--gpu-scanout-crc")) { a.gpu_flags |= LKL_BOOT_GPU_F_SCANOUT_CRC; continue; }
        if (!strcmp(option, "--gpu-virgl")) { a.gpu_flags |= LKL_BOOT_GPU_F_VIRGL; continue; }
        if (!strcmp(option, "--snd-require-server")) { a.snd_flags |= LKL_BOOT_SND_F_REQUIRE_SERVER; continue; }
        if (!strcmp(option, "--snd")) {         /* --snd DIR NAME: virtio-snd over the PulseAudio server socket DIR/NAME (FreeBSD side) */
            if (n + 2 >= argc || strlen(argv[n + 2]) >= sizeof(a.snd_name)) usage();
            a.snd_dirfd = open(argv[n + 1], O_RDONLY | O_DIRECTORY);
            if (a.snd_dirfd < 0) { perror("snd dir"); goto out; }
            strcpy(a.snd_name, argv[n + 2]);
            n += 2;
            continue;
        }
        if (!strcmp(option, "--gpu-display")) {  /* --gpu-display DIR NAME: show the scanout as a fullscreen window of the Wayland compositor at DIR/NAME (FreeBSD side) */
            if (n + 2 >= argc || strlen(argv[n + 2]) >= sizeof(a.gpu_wl_name)) usage();
            a.gpu_wl_dirfd = open(argv[n + 1], O_RDONLY | O_DIRECTORY);
            if (a.gpu_wl_dirfd < 0) { perror("gpu-display dir"); goto out; }
            strcpy(a.gpu_wl_name, argv[n + 2]);
            n += 2;
            continue;
        }
        if (!strcmp(option, "--gpu")) {         /* --gpu DIR NAME: virtio-gpu over the vtest server socket DIR/NAME (FreeBSD side) */
            if (n + 2 >= argc || strlen(argv[n + 2]) >= sizeof(a.gpu_name)) usage();
            a.gpu_dirfd = open(argv[n + 1], O_RDONLY | O_DIRECTORY);
            if (a.gpu_dirfd < 0) { perror("gpu dir"); goto out; }
            strcpy(a.gpu_name, argv[n + 2]);
            n += 2;
            continue;
        }
#ifdef LKL_SNAP_PERF_VERSION
        if (!strcmp(option, "--fastcall")) { a.flags |= LKL_BOOT_F_FASTCALL; continue; }     /* raw time syscalls answered by the core (opt-in until qualified) */
        if (!strcmp(option, "--early-mounts")) { a.flags |= LKL_BOOT_F_EARLY_MOUNTS; continue; }          /* with --mount-root: proc/sys/dev/devpts/cgroup2 mounted in the new root */
        if (!strcmp(option, "--fastident")) { a.flags |= LKL_BOOT_F_FASTIDENT; continue; }   /* raw identity syscalls (getpid/gettid/getppid/get[e]uid/get[e]gid) answered by the core (opt-in until qualified) */
        if (!strcmp(option, "--fastfutex")) { a.flags |= LKL_BOOT_F_FASTFUTEX; continue; }
#ifdef LKL_BOOT_F_NO_FASTFUTEX
        if (!strcmp(option, "--no-fastfutex")) { a.flags |= LKL_BOOT_F_NO_FASTFUTEX; continue; }
#endif
        if (!strcmp(option, "--alloc-audit")) { a.flags |= LKL_BOOT_F_ALLOC_AUDIT; continue; }     /* log leaked M_LKL allocations at HALT (default off) */
        if (!strcmp(option, "--perf")) { a.flags |= LKL_BOOT_F_PERF; continue; }
#ifdef LKL_BOOT_F_ONE_HOST_CPU
        /* opt-in mitigation for the stock-Wine XSAVEC dispatcher hazard: every LKL kthread (and so every endpoint process and thread, which inherit) on ONE host CPU */
        if (!strcmp(option, "--one-host-cpu")) { a.flags |= LKL_BOOT_F_ONE_HOST_CPU; a.one_host_cpu = 0; continue; }
        if (!strncmp(option, "--one-host-cpu=", 15)) {
            char *end;
            unsigned long c = strtoul(option + 15, &end, 10);
            if (option[15] == 0 || *end || c > 1023) usage();
            a.flags |= LKL_BOOT_F_ONE_HOST_CPU; a.one_host_cpu = (lkl_u32)c; continue;
        }
#endif
        if (!strcmp(option, "--trace")) { a.flags |= LKL_BOOT_F_TRACE; continue; }       /* syscall/process trace ring (default off) */      /* per-phase entry TSC counters (default off) */
#endif
#ifdef LKL_BOOT_F_MOUNT_ROOT
        if (!strcmp(option, "--mount-root")) { a.flags |= LKL_BOOT_F_MOUNT_ROOT; continue; }
#endif
#ifdef LKL_BOOT_F_DISK_SWAP
        if (!strcmp(option, "--disk-swap")) {
            if (!a.ndisks) usage();
            a.disks[a.ndisks - 1].flags |= LKL_BOOT_F_DISK_SWAP;
            continue;
        }
#endif
#ifdef LKL_BOOT_F_DISK_GROW
        if (!strcmp(option, "--disk-grow")) {
            if (!a.ndisks) usage();
            a.disks[a.ndisks - 1].flags |= LKL_BOOT_F_DISK_GROW;
            continue;
        }
#endif
        if (!strcmp(option, "--disk-stripe-set")) {
            if (!a.ndisks || n + 1 >= argc || (a.disks[a.ndisks - 1].flags & LKL_BOOT_F_DISK_RO))
                usage();
            int error = append_stripe_set(&a.disks[a.ndisks - 1], argv[++n]);
            if (error) {
                fprintf(stderr, "striped disk set invalid: %d\n", error);
                goto out;
            }
            continue;
        }
        if (++n >= argc) usage();
        if (!strcmp(option, "--ram-mib")) {
            unsigned long long mb = number(argv[n]);
            if (!mb || mb > UINT64_MAX / (1ULL << 20)) usage();
            a.ram_bytes = mb << 20;
        } else if (!strcmp(option, "--ram-min-mib")) {      /* boot with less than --ram-mib when the host cannot spare it, but never below this */
            unsigned long long mb = number(argv[n]);
            if (!mb || mb > UINT64_MAX / (1ULL << 20)) usage();
            ram_min = mb << 20;
        } else if (!strcmp(option, "--cmdline")) a.cmdline = argv[n];
        else if (!strcmp(option, "--iso")) iso = argv[n];
#ifdef LKL_BOOT_MAX_CPUS
        else if (!strcmp(option, "--ncpus")) {
            unsigned long long ncpus = number(argv[n]);
            if (ncpus < 1 || ncpus > LKL_BOOT_MAX_CPUS) usage();
            a.ncpus = (lkl_u32)ncpus;
        }
#endif
#ifdef LKL_BOOT_NETDEV_IPV4
        else if (!strcmp(option, "--net-address")) {         /* the guest's eth0 IPv4 address (IP_PKTINFO of wildcard sockets) */
            unsigned o0, o1, o2, o3; char tail;
            if (sscanf(argv[n], "%u.%u.%u.%u%c", &o0, &o1, &o2, &o3, &tail) != 4 || o0 > 255 || o1 > 255 || o2 > 255 || o3 > 255) usage();
            a.netdev_ipv4[0] = (unsigned char)o0; a.netdev_ipv4[1] = (unsigned char)o1;
            a.netdev_ipv4[2] = (unsigned char)o2; a.netdev_ipv4[3] = (unsigned char)o3;
        }
#endif
        else if (!strcmp(option, "--init")) a.init_path = argv[n];
        else if (!strcmp(option, "--gpu-scanout")) {        /* WxH[@HZ]: one KMS scanout with this mode (plan 3.20) */
            unsigned w, h, hz = 0; char tail; int got = sscanf(argv[n], "%ux%u@%u%c", &w, &h, &hz, &tail);
            if (got != 3 && (got = sscanf(argv[n], "%ux%u%c", &w, &h, &tail)) != 2) usage();
            a.gpu_scanout_w = w; a.gpu_scanout_h = h; a.gpu_scanout_hz = hz;
        }
        else if (!strcmp(option, "--gpu-contexts")) a.gpu_max_contexts = (unsigned)number(argv[n]);
        else if (!strcmp(option, "--gpu-region-mib")) a.gpu_region_mib = (unsigned)number(argv[n]);
#ifdef LKL_SNAP_LEASE_VERSION
        else if (!strcmp(option, "--lease-watchdog-ms")) a.lease_watchdog_ms = (unsigned)number(argv[n]);   /* 0 = off */
#endif
#ifdef LKL_BOOT_F_MOUNT_ROOT
        else if (!strcmp(option, "--root-disk")) { a.root_disk = (unsigned)number(argv[n]); a.flags |= LKL_BOOT_F_MOUNT_ROOT; }
        else if (!strcmp(option, "--root-fstype")) a.root_fstype = argv[n];
#ifdef LKL_BOOT_ROOT_OPTS_MAX
        else if (!strcmp(option, "--root-part")) { unsigned long part = number(argv[n]); if (part < 1 || part > 255) usage(); a.root_part = (unsigned)part; a.flags |= LKL_BOOT_F_MOUNT_ROOT; }   /* partition N of the root disk (/dev/vdXN) */
        else if (!strcmp(option, "--root-opts")) { if (strlen(argv[n]) >= LKL_BOOT_ROOT_OPTS_MAX) usage(); a.root_opts = argv[n]; a.flags |= LKL_BOOT_F_MOUNT_ROOT; }   /* mount data of the root, e.g. subvol=root */
#endif
        else if (!strcmp(option, "--mount")) {
            /* DISK:FSTYPE:PATH[:FLAG,...] - FLAG = ro|nosuid|nodev|noexec|mkdir|part=N; the directory must exist unless mkdir; part=N mounts partition N of the disk */
            char *disk, *fstype, *path, *flags, *save = NULL;
            struct lkl_boot_mount *m;
            if (a.nmounts == LKL_BOOT_MAX_MOUNTS || strlen(argv[n]) >= sizeof(mount_text[0])) usage();
            m = &mounts[a.nmounts];
            strcpy(mount_text[a.nmounts], argv[n]);
            disk = strtok_r(mount_text[a.nmounts], ":", &save); fstype = strtok_r(NULL, ":", &save);
            path = strtok_r(NULL, ":", &save); flags = strtok_r(NULL, ":", &save);
            if (!disk || !fstype || !path || path[0] != '/') usage();
            m->disk = (unsigned)number(disk); m->fstype = fstype; m->path = path;
            m->flags = 0;
            for (char *fs = NULL, *tok = flags ? strtok_r(flags, ",", &fs) : NULL; tok; tok = strtok_r(NULL, ",", &fs)) {
                if (!strcmp(tok, "ro")) m->flags |= LKL_BOOT_MOUNT_F_RO;
                else if (!strcmp(tok, "nosuid")) m->flags |= LKL_BOOT_MOUNT_F_NOSUID;
                else if (!strcmp(tok, "nodev")) m->flags |= LKL_BOOT_MOUNT_F_NODEV;
                else if (!strcmp(tok, "noexec")) m->flags |= LKL_BOOT_MOUNT_F_NOEXEC;
                else if (!strcmp(tok, "mkdir")) m->flags |= LKL_BOOT_MOUNT_F_MKDIR;
#ifdef LKL_BOOT_MOUNT_PART_MASK
                else if (!strncmp(tok, "part=", 5)) { unsigned long part = number(tok + 5); if (part < 1 || part > 255) usage(); m->flags |= LKL_BOOT_MOUNT_PART(part); }
#endif
                else usage();
            }
            a.mounts = mounts; a.nmounts++; a.flags |= LKL_BOOT_F_MOUNT_ROOT;
        }
#ifdef LKL_BOOT_XMOUNTS
        else if (!strcmp(option, "--xmount")) {
            /* FLAGS|SOURCE|FSTYPE|PATH[|OPTIONS] (fields may be empty; '|' separates because options contain ':' and ','): a mount by source string, run in order after --mount, before the root switch.
             * FLAGS = comma list of ro nosuid nodev noexec bind rbind mkdir private disk=N part=N; PATH absolute in the pre-switch namespace (the root disk is at /root).
             * Examples: bind|/root/ostree/deploy/os/deploy/C.0||/newroot  mkdir,bind;  disk=0,part=7|||/root/var  (disk partition)  ;  |overlay|overlay|/newroot/etc|lowerdir=/root/etc,upperdir=...  */
            char *f[5] = { 0 }, *p, *fl, *fs = NULL;
            struct lkl_boot_xmount *m;
            unsigned k;
            if (a.nxmounts == LKL_BOOT_MAX_XMOUNTS || strlen(argv[n]) >= sizeof(xmount_text[0])) usage();
            m = &xmounts[a.nxmounts];
            strcpy(xmount_text[a.nxmounts], argv[n]);
            for (p = xmount_text[a.nxmounts], k = 0; k < 5; k++) {
                f[k] = p;
                p = strchr(p, '|');
                if (!p) { if (k < 3) usage(); break; }
                *p++ = 0;
            }
            if (!f[3] || f[3][0] != '/') usage();
            m->flags = 0; m->disk = 0;
            m->source = f[1][0] ? f[1] : NULL; m->fstype = f[2][0] ? f[2] : NULL; m->path = f[3]; m->options = (f[4] && f[4][0]) ? f[4] : NULL;
            fl = f[0];
            for (char *tok = fl[0] ? strtok_r(fl, ",", &fs) : NULL; tok; tok = strtok_r(NULL, ",", &fs)) {
                if (!strcmp(tok, "ro")) m->flags |= LKL_BOOT_XMOUNT_F_RO;
                else if (!strcmp(tok, "nosuid")) m->flags |= LKL_BOOT_XMOUNT_F_NOSUID;
                else if (!strcmp(tok, "nodev")) m->flags |= LKL_BOOT_XMOUNT_F_NODEV;
                else if (!strcmp(tok, "noexec")) m->flags |= LKL_BOOT_XMOUNT_F_NOEXEC;
                else if (!strcmp(tok, "bind")) m->flags |= LKL_BOOT_XMOUNT_F_BIND;
                else if (!strcmp(tok, "rbind")) m->flags |= LKL_BOOT_XMOUNT_F_BIND | LKL_BOOT_XMOUNT_F_REC;
                else if (!strcmp(tok, "mkdir")) m->flags |= LKL_BOOT_XMOUNT_F_MKDIR;
                else if (!strcmp(tok, "private")) m->flags |= LKL_BOOT_XMOUNT_F_PRIVATE;
                else if (!strncmp(tok, "disk=", 5)) { m->flags |= LKL_BOOT_XMOUNT_F_DISK; m->disk = (unsigned)number(tok + 5); }
                else if (!strncmp(tok, "part=", 5)) { unsigned long part = number(tok + 5); if (part < 1 || part > 255) usage(); m->flags |= LKL_BOOT_XMOUNT_PART(part); }
                else usage();
            }
            a.xmounts = xmounts; a.nxmounts++; a.flags |= LKL_BOOT_F_MOUNT_ROOT;
        }
        else if (!strcmp(option, "--newroot")) { if (argv[n][0] != '/') usage(); a.newroot = argv[n]; a.flags |= LKL_BOOT_F_MOUNT_ROOT; }   /* the directory moved onto / (default /root); must be a mount point */
#endif
#endif
        else if (!strcmp(option, "--init-arg") || !strcmp(option, "--init-env")) {
            int is_arg = !strcmp(option, "--init-arg");
            char *buf = is_arg ? abuf : ebuf;
            unsigned *len = is_arg ? &alen : &elen;
            size_t l = strlen(argv[n]) + 1;
            if (*len + l > 4096) usage();
            memcpy(buf + *len, argv[n], l);
            *len += (unsigned)l;
            if (is_arg) { a.argv_buf = abuf; a.argv_len = alen; a.argc++; }
            else { a.envp_buf = ebuf; a.envp_len = elen; a.envc++; }
        }
        else if (!strcmp(option, "--disk-ro") || !strcmp(option, "--disk-rw")) {
            struct stat st;
            off_t capacity;
            int ro = !strcmp(option, "--disk-ro");
            if (a.ndisks == LKL_BOOT_MAX_DISKS) usage();
            int fd = open(argv[n], ro ? O_RDONLY : O_RDWR);
            if (fd == -1) { perror(argv[n]); goto out; }
            if (fstat(fd, &st) == -1) { perror("fstat image"); close(fd); goto out; }
            capacity = st.st_size;
            if (S_ISCHR(st.st_mode) && ioctl(fd, DIOCGMEDIASIZE, &capacity) == -1) {
                perror("disk media size"); close(fd); goto out;
            }
            if (capacity <= 0 || (capacity % 512)) {
                fprintf(stderr, "image capacity must be nonzero and sector aligned\n");
                close(fd); goto out;
            }
            a.disks[a.ndisks].fd = fd;
            a.disks[a.ndisks].size = (lkl_u64)capacity;
            a.disks[a.ndisks++].flags = ro ? LKL_BOOT_F_DISK_RO : 0;
        } else usage();
    }
    if (iso && iso_boot_prepare(iso, &a, &initrd, iso_cmdline, sizeof(iso_cmdline))) goto out;
    if (no_oracle) {                    /* L5: VKMS gets vkms.disable=1 (kernel patch), snd-aloop its stock enable=0: only the virtio-gpu card and the virtio-snd card remain */
        static char oracle[512];
        const char *user = a.cmdline ? a.cmdline : "";

        if ((size_t)snprintf(oracle, sizeof(oracle), "%s%svkms.disable=1 snd_aloop.enable=0", user, *user ? " " : "") >= sizeof(oracle)) { fprintf(stderr, "--cmdline too long\n"); goto out; }
        a.cmdline = oracle;
    } else if (!a.cmdline || !strstr(a.cmdline, "drm_kms_helper.fbdev_emulation=")) {
        /* the oracle profile: VKMS is the scanout the K5 frame reader samples; the kernel's fbdev emulation (plan 3.20 config) must not take its CRTC */
        static char fbdev[512];
        const char *user = a.cmdline ? a.cmdline : "";

        if ((size_t)snprintf(fbdev, sizeof(fbdev), "%s%sdrm_kms_helper.fbdev_emulation=0", user, *user ? " " : "") >= sizeof(fbdev)) { fprintf(stderr, "--cmdline too long\n"); goto out; }
        a.cmdline = fbdev;
    }
    if (ram_min > a.ram_bytes) { fprintf(stderr, "--ram-min-mib is above --ram-mib\n"); goto out; }
    {   /* The per-thread-group cap of the guest follows FreeBSD's per-process thread limit (read-only): the native thread of a Linux thread belongs to the FreeBSD process of its group.
         * kern.threads.max_threads_per_proc - 64 (1436 at the default 1500); the guest's own default (450, the PS5's 510 minus fixed threads) applies when this sysctl is absent or the caller set it. */
        static char cmdline[512];
        int per_proc = 0;
        size_t size = sizeof(per_proc);
        const char *user = a.cmdline ? a.cmdline : "";

        if (!strstr(user, "lkl_thread_group_cap=") && sysctlbyname("kern.threads.max_threads_per_proc", &per_proc, &size, NULL, 0) == 0 && per_proc > 128) {
            int cap = per_proc - 64;

            if ((size_t)snprintf(cmdline, sizeof(cmdline), "%s%slkl_thread_group_cap=%d", user, *user ? " " : "", cap) < sizeof(cmdline))
                a.cmdline = cmdline;
        }
    }
    if (ram_preflight(&a.ram_bytes, ram_min)) goto out;
    status = control(LKL_CTL_BOOT, &a, "boot");
    if (!status) printf("{\"operation\":\"boot\",\"ram_bytes\":%llu,\"ndisks\":%u}\n", a.ram_bytes, a.ndisks);
out:
    for (i = 0; i < a.ndisks; i++) {
        for (unsigned s = 0; s < a.disks[i].stripe_set_count; s++) {
            const struct lkl_boot_stripe_set *set = &a.disks[i].stripe_sets[s];

            for (unsigned p = 0; p < set->part_count; p++)
                if (set->fds[p] >= 0 && set->fds[p] != a.disks[i].fd)
                    close(set->fds[p]);
            free((void *)set->fds);
        }
        free((void *)a.disks[i].stripe_sets);
        close(a.disks[i].fd);
    }
    free(initrd);
    return status;
}

static void stop_handler(int signo) { (void)signo; stopping = 1; }

static int spawn_process(int argc, char **argv)
{
    static const char environment[] = "PATH=/sbin:/bin:/usr/sbin:/usr/bin\0HOME=/root";
    struct lkl_ctl_spawn_args a = { .size = sizeof(a), .envp_buf = environment,
        .envp_len = sizeof(environment), .envc = 2 };
    size_t bytes = 0, offset = 0;
    char *packed;
    int status;

    if (argc > 0 && !strcmp(argv[0], "--console")) {
#ifdef LKL_SPAWN_F_CONSOLE
        a.flags |= LKL_SPAWN_F_CONSOLE;
        argc--; argv++;
#else
        fprintf(stderr, "spawn console unavailable in this frozen ABI bundle\n");
        return 1;
#endif
    }
    if (argc < 1) usage();
    for (int n = 0; n < argc; n++) {
        size_t length = strlen(argv[n]) + 1;
        if (length > UINT32_MAX - bytes) usage();
        bytes += length;
    }
    packed = malloc(bytes);
    if (!packed) { perror("spawn argv"); return 1; }
    for (int n = 0; n < argc; n++) {
        size_t length = strlen(argv[n]) + 1;
        memcpy(packed + offset, argv[n], length);
        offset += length;
    }
    a.path = argv[0];
    a.argv_buf = packed;
    a.argv_len = (lkl_u32)bytes;
    a.argc = (lkl_u32)argc;
    status = control(LKL_CTL_SPAWN, &a, "spawn");
    free(packed);
    if (status) return status;
    printf("{\"operation\":\"spawn\",\"pid\":%d,\"linux_errno\":%d}\n",
        a.out_pid, a.out_linux_errno);
    return a.out_linux_errno != 0;
}

static int wait_process(int argc, char **argv)
{
    struct lkl_ctl_wait_args a = { .size = sizeof(a) };
    char *end;
    long pid;

    if (argc > 0 && !strcmp(argv[0], "--nohang")) {
        a.options = 1;                  /* Linux WNOHANG, not a native wait flag. */
        argc--; argv++;
    }
    if (argc != 1) usage();
    errno = 0;
    pid = strtol(argv[0], &end, 10);
    if (errno || !*argv[0] || *end || (pid != -1 && (pid <= 0 || pid > INT32_MAX)))
        usage();
    a.pid = (lkl_s32)pid;
    if (control(LKL_CTL_WAIT, &a, "wait")) return 1;
    printf("{\"operation\":\"wait\",\"pid\":%d,\"linux_errno\":%d,\"status\":%d}\n",
        a.out_pid, a.out_linux_errno, a.out_status);
    return a.out_linux_errno != 0;
}

static int console_transfer(int argc, char **argv)
{
#ifdef LKL_CONSOLE_READ_OUT
    unsigned char buffer[16384];
    struct lkl_ctl_console_args a = { .size = sizeof(a), .buf = buffer, .buf_len = sizeof(buffer) };
    int reading = 1, writing = 0, hup = 0, status = 0, error = 0;
    lkl_u32 accepted = 0, requested = 0;

    if (argc < 1) usage();
    if (!strcmp(argv[0], "read-out") && argc == 1) a.flags = LKL_CONSOLE_READ_OUT;
    else if (!strcmp(argv[0], "read-err") && argc == 1) a.flags = LKL_CONSOLE_READ_ERR;
    else if (!strcmp(argv[0], "write-in") && (argc == 2 || argc == 3)) {
        size_t length = strlen(argv[1]);
        if (length > UINT32_MAX) usage();
        a.flags = LKL_CONSOLE_WRITE_IN;
        a.buf = argv[1]; a.buf_len = requested = (lkl_u32)length;
        reading = 0; writing = 1;
        if (argc == 3) {
            if (!strcmp(argv[2], "--hup")) hup = 1;
#ifdef LKL_CONSOLE_TTY
            else if (!strcmp(argv[2], "--tty")) a.flags |= LKL_CONSOLE_TTY;
#endif
            else usage();
        }
    } else if (!strcmp(argv[0], "hup-in") && argc == 1) {
        a.flags = LKL_CONSOLE_HUP_IN;
        a.buf = NULL; a.buf_len = 0;
        reading = 0;
#ifdef LKL_CONSOLE_WINSIZE
    } else if (!strcmp(argv[0], "winsize") && (argc == 3 || argc == 5)) {
        unsigned long v[4] = { 0, 0, 0, 0 };
        for (int i = 0; i < argc - 1; i++) {
            char *end;
            v[i] = strtoul(argv[i + 1], &end, 10);
            if (*argv[i + 1] == 0 || *end != 0 || v[i] > 65535) usage();
        }
        a.flags = LKL_CONSOLE_WINSIZE;
        a.buf = NULL; a.buf_len = 0;
        a.ws_rows = (lkl_u16)v[0]; a.ws_cols = (lkl_u16)v[1]; a.ws_xpixel = (lkl_u16)v[2]; a.ws_ypixel = (lkl_u16)v[3];
        if (control(LKL_CTL_CONSOLE, &a, "console")) return 1;
        printf("{\"operation\":\"console\",\"action\":\"winsize\",\"rows\":%lu,\"cols\":%lu,\"xpixel\":%lu,\"ypixel\":%lu,\"errno\":0}\n",
            v[0], v[1], v[2], v[3]);
        return 0;
#endif
    } else usage();
    if (writing) {
        /* Poll each remainder separately: never close a partially accepted stream,
         * and never retry bytes already accepted by the native console. */
        do {
            a.buf = argv[1] + accepted;
            a.buf_len = requested - accepted;
            a.out_len = 0;
            if (control(LKL_CTL_CONSOLE, &a, "console")) {
                error = errno; status = 1; break;
            }
            if (a.out_len > a.buf_len) {
                error = EPROTO; status = 1; break;
            }
            accepted += a.out_len;
            if (a.out_len == 0 && accepted < requested) {
                error = EAGAIN; status = 1; break;
            }
        } while (accepted < requested);
        if (!status && hup) {
            a.flags = LKL_CONSOLE_HUP_IN;
            a.buf = NULL; a.buf_len = a.out_len = 0;
            if (control(LKL_CTL_CONSOLE, &a, "console")) {
                error = errno; status = 1;
            }
        }
        if (status)
            fprintf(stderr, "console write-in failed: accepted %u of %u bytes (%s)\n",
                accepted, requested, strerror(error));
    } else {
        if (control(LKL_CTL_CONSOLE, &a, "console")) return 1;
        if (a.out_len > a.buf_len) { fprintf(stderr, "invalid console transfer length\n"); return 1; }
        accepted = a.out_len;
    }
    printf("{\"operation\":\"console\",\"action\":\"%s\",\"out_len\":%u,\"errno\":%d,\"data_hex\":\"",
        argv[0], accepted, error);
    if (reading)
        for (lkl_u32 n = 0; n < a.out_len; n++) printf("%02x", buffer[n]);
    puts("\"}");
    return status;
#else
    (void)argc; (void)argv;
    fprintf(stderr, "console unavailable in this frozen ABI bundle\n");
    return 1;
#endif
}

static int logs(int argc, char **argv)
{
    unsigned char buffer[16384];
    struct lkl_kobs observer = { .ctl_number = ctl_number };
    uint32_t out_len, lost_bytes;
    int follow = 0, status = 0;
    unsigned poll_us = 100000;
    FILE *out = stdout;
    for (int n = 0; n < argc; n++) {
        if (!strcmp(argv[n], "--follow")) follow = 1;
        else if (!strcmp(argv[n], "--tail")) observer.cursor = UINT64_MAX;
        else if (!strcmp(argv[n], "--poll-us") && ++n < argc) {
            unsigned long long value = number(argv[n]);
            if (value < 100 || value > 1000000) usage();
            poll_us = (unsigned)value;
        } else if (!strcmp(argv[n], "--output") && ++n < argc) {
            if (out != stdout) usage();
            out = fopen(argv[n], "ab");
            if (!out) { perror(argv[n]); return 1; }
        } else usage();
    }
    struct lkl_console_server *browser = NULL;
    const char *port = lkl_config_get("LKL_CONSOLE_PORT");
    if (port != NULL) {
        unsigned long long value = number(port);
        struct lkl_console_server_config config = {
            .bind_policy = lkl_config_get("LKL_CONSOLE_BIND"),
            .token = lkl_config_get("LKL_CONSOLE_TOKEN"),
            .boot_id = lkl_config_get("LKL_CONSOLE_BOOT_ID"), .trace = stderr,
            .external_logs = true
        };
        if (!follow || value == 0 || value > UINT16_MAX) {
            fprintf(stderr, "browser console requires --follow and a valid port\n");
            if (out != stdout) fclose(out);
            return 1;
        }
        config.port = (uint16_t)value;
        int error = lkl_console_server_start_native(&config, ctl_number, &browser);
        if (error != 0) {
            fprintf(stderr, "browser console: %s\n", strerror(error));
            if (out != stdout) fclose(out);
            return 1;
        }
    }
    signal(SIGINT, stop_handler);
    signal(SIGTERM, stop_handler);
    do {
        int error = lkl_kobs_read(&observer, buffer, sizeof(buffer), &out_len, &lost_bytes);
        if (error != 0) {
            fprintf(stderr, "{\"operation\":\"log-read\",\"errno\":%d,\"error\":\"%s\"}\n",
                error, strerror(error));
            status = 1; break;
        }
        if (lost_bytes) fprintf(stderr, "{\"log_lost_bytes\":%u}\n", lost_bytes);
        if (browser != NULL)
            lkl_console_server_append_log(browser, buffer, out_len);
        if (fwrite(buffer, 1, out_len, out) != out_len || fflush(out)) { perror("log output"); status = 1; break; }
        if (!out_len) {
            if (!follow) break;
            usleep(poll_us);
        }
    } while (!stopping);
    if (browser != NULL) {
        struct lkl_console_server_stats stats;
        lkl_console_server_stop(browser, &stats);
        if (stats.error != 0)
            status = 1;
    }
    if (out != stdout && fclose(out)) status = 1;
    return status;
}

/* `snapshot core --threads`: the core wrote "thr-dump begin" and one thr/ept line per host thread into the log ring; print the lines of the LAST dump
 * (column 0, plain text after the snapshot JSON).  The ring is read from its oldest entry; a dump that was overwritten is reported. */
static int snapshot_threads(FILE *out)
{
    unsigned char chunk[16384];
    struct lkl_ctl_log_read_args la = { .size = sizeof(la), .buf = chunk, .buf_len = sizeof(chunk) };
    char *all = NULL;
    size_t len = 0, cap = 0;
    const char *last = NULL, *p;

    for (;;) {
        la.out_len = la.out_lost_bytes = 0;
        if (control(LKL_CTL_LOG_READ, &la, "log-read")) { free(all); return 1; }
        if (!la.out_len || la.out_len > sizeof(chunk)) break;
        if (len + la.out_len + 1 > cap) {
            char *n = realloc(all, cap = (len + la.out_len + 1) * 2);
            if (!n) { perror("threads"); free(all); return 1; }
            all = n;
        }
        memcpy(all + len, chunk, la.out_len);
        len += la.out_len;
    }
    if (!all) { fprintf(stderr, "{\"operation\":\"threads\",\"error\":\"empty log ring\"}\n"); return 1; }
    all[len] = 0;
    for (p = all; (p = strstr(p, "thr-dump begin\n")) != NULL; p += 1) last = p;
    if (!last) { fprintf(stderr, "{\"operation\":\"threads\",\"error\":\"dump not in the log ring\"}\n"); free(all); return 1; }
    for (p = strchr(last, '\n'); p && *++p; ) {
        const char *e = strchr(p, '\n');
        size_t n = e ? (size_t)(e - p) : strlen(p);

        if ((n > 4 && (!strncmp(p, "thr ", 4) || !strncmp(p, "ept ", 4))))
            fwrite(p, 1, n, out), fputc('\n', out);
        else if (n > 14 && !strncmp(p, "thr-dump begin", 14))
            break;
        p = e ? e : p + n;
        if (!e) break;
    }
    fflush(out);
    free(all);
    return 0;
}

/* `lklctl status`: LKL_CTL_LIFECYCLE with no flags (a pure query: never seals).  ncallout = armed callouts (a stalled core with a clock event
 * programmed has one; 0 with every thread idle means nothing will ever wake Linux). */
static int status(void)
{
    struct lkl_ctl_lifecycle_args a = { .size = sizeof(a) };

    if (control(LKL_CTL_LIFECYCLE, &a, "status")) return 1;
    printf("{\"operation\":\"status\",\"state\":%u,\"unload_ok\":%u,\"nproc_vec\":%u,\"nkthread\":%u,\"ncallout\":%u,\"nupcall\":%u,"
           "\"nin_blob\":%u,\"kproc_pid\":%u,\"mem_wired_bytes\":%llu}\n", a.state, a.unload_ok, a.nproc_vec, a.nkthread, a.ncallout, a.nupcall, a.nin_blob,
           a.kproc_pid, (unsigned long long)a.mem_wired_bytes);
    return 0;
}

static int snapshot(int argc, char **argv)
{
    struct lkl_ctl_snapshot_args a = { .size = sizeof(a), .buf_len = 65536 };
    FILE *out = stdout;
    int status = 1, threads = 0, cpus = 0;
    /* --threads (core only) writes a host thread table; --cpus (lease only) requests the per-token ABI. */
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--threads")) threads = 1;
        else if (!strcmp(argv[i], "--cpus")) cpus = 1;
        else continue;
        for (int j = i; j + 1 < argc; j++) argv[j] = argv[j + 1];
        argc--; i--;
    }
    if (argc < 1 || argc > 2) usage();
    if (!strcmp(argv[0], "cpu")) a.kind = LKL_SNAP_CPU_ACCT;
#ifdef LKL_SNAP_IRQ_TIMER_VERSION
    else if (!strcmp(argv[0], "irq-timer")) a.kind = LKL_SNAP_IRQ_TIMER;
#endif
    else if (!strcmp(argv[0], "ext-user")) a.kind = LKL_SNAP_EXT_USER;
    else if (!strcmp(argv[0], "census")) a.kind = LKL_SNAP_CENSUS;
    else if (!strcmp(argv[0], "core") || !strcmp(argv[0], "tasks")) {
#ifdef LKL_SNAP_TASK_F_THREAD
        a.kind = !strcmp(argv[0], "core") ? LKL_SNAP_CORE : LKL_SNAP_TASKS;
#else
        fprintf(stderr, "typed snapshot kind unavailable in this frozen ABI bundle\n");
        return 1;
#endif
    }
#ifdef LKL_SNAP_NET_VERSION
    else if (!strcmp(argv[0], "net")) a.kind = LKL_SNAP_NET;
#endif
#ifdef LKL_SNAP_LEASE_VERSION
    else if (!strcmp(argv[0], "lease")) a.kind = LKL_SNAP_LEASE;
#endif
#ifdef LKL_SNAP_BUILD_VERSION
    else if (!strcmp(argv[0], "build")) a.kind = LKL_SNAP_BUILD;
#endif
#ifdef LKL_SNAP_PERF_VERSION
    else if (!strcmp(argv[0], "perf")) a.kind = LKL_SNAP_PERF;
#endif
    else usage();
#ifdef LKL_SNAPF_THREADS
    if (threads) {
        if (a.kind != LKL_SNAP_CORE) usage();
        a.reserved[0] = LKL_SNAPF_THREADS;
    }
#else
    if (threads) { fprintf(stderr, "--threads unavailable in this frozen ABI bundle\n"); return 1; }
#endif
    if (cpus) {
#ifdef LKL_SNAPF_LEASE_CPUS
        if (a.kind != LKL_SNAP_LEASE) usage();
        a.reserved[0] = LKL_SNAPF_LEASE_CPUS;
#ifdef LKL_SNAPF_LEASE_EXT_CPUS
        a.reserved[0] |= LKL_SNAPF_LEASE_EXT_CPUS;
#endif
#else
        fprintf(stderr, "--cpus unavailable in this frozen ABI bundle\n");
        return 1;
#endif
    }
    a.buf = malloc(a.buf_len);
    if (!a.buf) { perror("snapshot malloc"); return 1; }
    for (;;) {
        if (control(LKL_CTL_SNAPSHOT, &a, "snapshot")) goto out;
        if (a.out_len <= a.buf_len) break;
        /* The core reports its actual required length. Do not write an
         * incomplete snapshot, and do not trust an unbounded kernel length. */
        if (a.out_len > 64U * 1024 * 1024) { fprintf(stderr, "snapshot exceeds 64 MiB\n"); goto out; }
        void *next = realloc(a.buf, a.out_len);
        if (!next) { perror("snapshot realloc"); goto out; }
        a.buf = next; a.buf_len = a.out_len;
    }
#ifdef LKL_SNAPF_LEASE_CPUS
    if (cpus) {
        const struct lkl_snap_lease *lease = a.buf;

        if (a.out_len < offsetof(struct lkl_snap_lease, ncpus) || lease->version != LKL_SNAP_LEASE_VERSION) {
            fprintf(stderr, "the core does not support snapshot lease --cpus\n");
            goto out;
        }
    }
#endif
    if (argc == 2 && !(out = fopen(argv[1], "wb"))) { perror(argv[1]); goto out; }
#ifdef LKL_SNAP_TASK_F_THREAD
    if (a.kind == LKL_SNAP_CORE || a.kind == LKL_SNAP_TASKS
#ifdef LKL_SNAP_NET_VERSION
        || a.kind == LKL_SNAP_NET
#endif
#ifdef LKL_SNAP_LEASE_VERSION
        || a.kind == LKL_SNAP_LEASE
#endif
#ifdef LKL_SNAP_BUILD_VERSION
        || a.kind == LKL_SNAP_BUILD
#endif
#ifdef LKL_SNAP_PERF_VERSION
        || a.kind == LKL_SNAP_PERF
#endif
#ifdef LKL_SNAP_CPU_ACCT_VERSION
        || a.kind == LKL_SNAP_CPU_ACCT
#endif
#ifdef LKL_SNAP_IRQ_TIMER_VERSION
        || a.kind == LKL_SNAP_IRQ_TIMER
#endif
#ifdef LKL_SNAP_EXT_USER_VERSION
        || a.kind == LKL_SNAP_EXT_USER
#endif
#ifdef LKL_SNAP_CENSUS_VERSION
        || a.kind == LKL_SNAP_CENSUS
#endif
        ) {
        if (lkl_acct_snapshot_json(out, &a)) goto out;
    } else
#endif
    if (fwrite(a.buf, 1, a.out_len, out) != a.out_len) { perror("snapshot output"); goto out; }
    if (fflush(out)) { perror("snapshot flush"); goto out; }
    fprintf(stderr, "{\"operation\":\"snapshot\",\"kind\":%u,\"bytes\":%u}\n", a.kind, a.out_len);
    status = 0;
    if (threads && snapshot_threads(out)) status = 1;
out:
    free(a.buf);
    if (out && out != stdout && fclose(out)) status = 1;
    return status;
}

static int test_vfs(int argc, char **argv)
{
    struct lkl_ctl_test_vfs_args a = { .size = sizeof(a) };
    if (argc < 2 || argc > 3 || strlen(argv[1]) >= sizeof(a.path)) usage();
    if (!strcmp(argv[0], "read") && argc == 2) a.mode = LKL_TEST_VFS_STAT_READ;
    else if (!strcmp(argv[0], "write") && argc == 3) {
        a.mode = LKL_TEST_VFS_SCRATCH_WRITE_FSYNC;
        if (strlen(argv[2]) > sizeof(a.buffer)) usage();
        a.in_len = (lkl_u32)strlen(argv[2]);
        memcpy(a.buffer, argv[2], a.in_len);
    } else usage();
    strcpy(a.path, argv[1]);
    if (control(LKL_CTL_TEST_VFS, &a, "test-vfs")) return 1;
    printf("{\"operation\":\"test-vfs\",\"mode\":%u,\"linux_errno\":%d,\"bytes\":%u,\"file_mode\":%u,\"step\":%u,\"file_size\":%llu,\"data_hex\":\"", a.mode, a.out_linux_errno, a.out_bytes, a.out_mode, a.out_step, a.out_size);
    if (a.out_bytes <= sizeof(a.buffer)) for (lkl_u32 i = 0; i < a.out_bytes; i++) printf("%02x", a.buffer[i]);
    printf("\"}\n");
    if (a.out_linux_errno || a.out_step || a.out_bytes > sizeof(a.buffer)) return 1;
    if (a.mode == LKL_TEST_VFS_SCRATCH_WRITE_FSYNC &&
        (a.out_bytes != a.in_len || memcmp(a.buffer, argv[2], a.in_len))) return 1;
    return 0;
}

/* ---- test-mm: native projection into real vmspaces (core/mm/mm_selftest.c) ------------------------------------ */
/* One forked child per role is a scratch address space; it executes the SETUP / VERIFY / RACE / CLEANUP commands in its
 * own context.  The parent drives BEGIN / PROJECT / END and checks what the kernel reports. */
struct mm_child { pid_t pid; int to, from; };
static struct mm_child mm_kids[LKL_TEST_MM_ROLES];
static unsigned mm_dchecks, mm_dfail, mm_first;
#define MMCHECK(c) do { mm_dchecks++; if (!(c)) { mm_dfail++; if (!mm_first) mm_first = __LINE__; \
    fprintf(stderr, "test-mm FAIL line %d: %s\n", __LINE__, #c); } } while (0)

#define MM_CMD_TOUCH 0xfff0u                /* userland-only pseudo command: touch a page of the window in user mode */
static sigjmp_buf mm_jb;
static volatile sig_atomic_t mm_in_touch;
static unsigned long long mm_win_base;

static void mm_on_segv(int sig)
{
    (void)sig;
    if (mm_in_touch)
        siglongjmp(mm_jb, 1);
    _exit(99);
}

static unsigned char mm_pat(unsigned frame, unsigned o)
{
    return (unsigned char)(frame * 37u + o * 13u + 5u);
}

/* Touch byte `off` of window page a->page in USER mode.  a->flags bit0 = also write (writes 0xa5 and restores).
 * out: a->out_err[0] = 1 if SIGSEGV was taken (0 = no fault), a->out_err[1] = value read. */
static void mm_touch(struct lkl_ctl_test_mm_args *a)
{
    volatile unsigned char *p = (volatile unsigned char *)(uintptr_t)(mm_win_base + (unsigned long long)a->page * 4096ull + 100);
    struct sigaction sa;
    unsigned char v = 0;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = mm_on_segv;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_NODEFER;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    a->out_err[0] = 0;
    a->out_err[1] = -1;
    a->out_err[2] = 0;
    mm_in_touch = 1;
    if (sigsetjmp(mm_jb, 1) != 0) {
        mm_in_touch = 0;
        a->out_err[0] = 1;                  /* SIGSEGV: the read (or write) failed cleanly */
        return;
    }
    v = *p;
    a->out_err[1] = v;
    if (a->flags & 1u) {
        *p = (unsigned char)(v ^ 0xa5u);
        if (*p != (unsigned char)(v ^ 0xa5u))
            a->out_err[2] = 1;              /* write did not stick */
        *p = v;
    }
    mm_in_touch = 0;
}

static int mm_child_loop(int in, int out)
{
    struct lkl_ctl_test_mm_args a;
    int rc;

    while (read(in, &a, sizeof(a)) == (ssize_t)sizeof(a)) {
        if (a.cmd == 0)
            break;
        if (a.cmd == MM_CMD_TOUCH) {
            mm_touch(&a);
            rc = 0;
        } else {
            rc = control(LKL_CTL_TEST_MM, &a, "test-mm");
            if (a.cmd == LKL_TEST_MM_SETUP && rc == 0)
                mm_win_base = a.out_base;
        }
        if (write(out, &rc, sizeof(rc)) != sizeof(rc) || write(out, &a, sizeof(a)) != (ssize_t)sizeof(a))
            return 1;
    }
    return 0;
}

static int mm_spawn_children(void)
{
    int r;

    for (r = 0; r < LKL_TEST_MM_ROLES; r++) {
        int p2c[2], c2p[2];
        pid_t pid;

        if (pipe(p2c) || pipe(c2p))
            return 1;
        pid = fork();
        if (pid < 0)
            return 1;
        if (pid == 0) {
            int k;

            close(p2c[1]);
            close(c2p[0]);
            for (k = 0; k < r; k++) { close(mm_kids[k].to); close(mm_kids[k].from); }
            _exit(mm_child_loop(p2c[0], c2p[1]));
        }
        close(p2c[0]);
        close(c2p[1]);
        mm_kids[r] = (struct mm_child){ pid, p2c[1], c2p[0] };
    }
    return 0;
}

/* run `a` as the process of `role`; returns the control() status (0 ok) and updates *a */
static int mm_in_child(int role, struct lkl_ctl_test_mm_args *a)
{
    int rc = 1;

    a->role = (unsigned)role;
    if (write(mm_kids[role].to, a, sizeof(*a)) != (ssize_t)sizeof(*a) ||
        read(mm_kids[role].from, &rc, sizeof(rc)) != (ssize_t)sizeof(rc) ||
        read(mm_kids[role].from, a, sizeof(*a)) != (ssize_t)sizeof(*a))
        return 1;
    return rc;
}

static int mm_here(struct lkl_ctl_test_mm_args *a)
{
    return control(LKL_CTL_TEST_MM, a, "test-mm");
}

static struct lkl_ctl_test_mm_args mm_new(unsigned cmd)
{
    struct lkl_ctl_test_mm_args a;

    memset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    a.cmd = cmd;
    return a;
}

static long mm_sum[LKL_TEST_MM_ROLES];            /* running native resident delta per role */

/* PTE-level effects are checked by VERIFY in the processes; here the pmap resident count (which also counts the page-table
 * pages a mapping needs: up to 3 for the first page of an empty 2 MiB range) must move consistently, and return to the
 * baseline whenever everything is unmapped (mm_zero). */
static void mm_project(unsigned mask, unsigned kind, unsigned prot, unsigned page, unsigned npages, unsigned frame,
                       unsigned flags, const int *want_err)
{
    struct lkl_ctl_test_mm_args a = mm_new(LKL_TEST_MM_PROJECT);
    int r;

    a.role_mask = mask; a.kind = kind; a.prot = prot; a.page = page; a.npages = npages; a.frame = frame; a.flags = flags;
    MMCHECK(mm_here(&a) == 0);
    for (r = 0; r < LKL_TEST_MM_ROLES; r++) {
        long d = (long)a.out_delta[r];

        MMCHECK(a.out_err[r] == (want_err ? want_err[r] : 0));
        mm_sum[r] += d;
        if (!(mask & (1u << r)) || a.out_err[r] != 0)
            MMCHECK(d == 0);
        else if (kind == 1)
            MMCHECK(d >= 0 && d <= (long)npages + 3);          /* a MAP over a live entry adds nothing */
        else if (kind == 3 && (prot & 1))
            MMCHECK(d == 0);                                   /* downgrade: nothing appears or disappears */
        else
            MMCHECK(d <= 0);
        if (d != 0 && getenv("LKLCTL_TEST_MM_VERBOSE"))
            fprintf(stderr, "test-mm: kind=%u page=%u n=%u role=%d delta %ld\n", kind, page, npages, r, d);
    }
}

static void mm_zero(unsigned mask)
{
    int r;

    for (r = 0; r < LKL_TEST_MM_ROLES; r++)
        if (mask & (1u << r))
            MMCHECK(mm_sum[r] == 0);
}

/* user-mode access of `page` in every role of `mask`: expect 0 = SIGSEGV on read AND write, 1 = read ok (value == pattern of
 * `frame`), write -> SIGSEGV, 2 = read ok and write ok */
static void mm_touch_all(unsigned mask, unsigned page, unsigned expect, unsigned frame)
{
    int r;
    unsigned pass;

    for (r = 0; r < LKL_TEST_MM_ROLES; r++) {
        if (!(mask & (1u << r)))
            continue;
        for (pass = 0; pass < 2; pass++) {              /* pass 0: read, pass 1: read + write */
            struct lkl_ctl_test_mm_args a = mm_new(MM_CMD_TOUCH);

            a.page = page;
            a.flags = pass;
            MMCHECK(mm_in_child(r, &a) == 0);
            if (expect == 0) {
                MMCHECK(a.out_err[0] == 1);
            } else if (pass == 0) {
                MMCHECK(a.out_err[0] == 0 && a.out_err[1] == mm_pat(frame, 100));
            } else if (expect == 1) {
                MMCHECK(a.out_err[0] == 1);             /* read-only PTE: the user store takes SIGSEGV */
            } else {
                MMCHECK(a.out_err[0] == 0 && a.out_err[2] == 0 && a.out_err[1] == mm_pat(frame, 100));
            }
        }
    }
}

static void mm_verify(unsigned mask, unsigned page, unsigned expect, unsigned frame)
{
    int r;

    for (r = 0; r < LKL_TEST_MM_ROLES; r++) {
        struct lkl_ctl_test_mm_args a = mm_new(LKL_TEST_MM_VERIFY);

        if (!(mask & (1u << r)))
            continue;
        a.page = page; a.expect = expect; a.verify_frame = frame;
        MMCHECK(mm_in_child(r, &a) == 0);
    }
}

static int test_mm(void)
{
    struct lkl_ctl_test_mm_args a = mm_new(LKL_TEST_MM_BEGIN), last = { .size = 0 };
    enum { RO = 1, RW = 3 };                 /* LKL_MM_PROT_READ / READ|WRITE */
    const unsigned RD = 1, MAP = 1, UNMAP = 2, PROT = 3;
    const int none3[3] = { 0, 0, 0 };
    int r, rc, st, i;
    unsigned fail_kernel = 0, kchecks = 0;

    (void)none3;
    if (mm_here(&a) || a.init_err) { fprintf(stderr, "test-mm: BEGIN failed init_err=%u\n", a.init_err); return 1; }
    if (mm_spawn_children()) return 1;
    for (r = 0; r < LKL_TEST_MM_ROLES; r++) {
        a = mm_new(LKL_TEST_MM_SETUP);
        MMCHECK(mm_in_child(r, &a) == 0 && a.out_base != 0 && a.out_mm_id == 0x7e570000ull + (unsigned)r);
    }
    /* A: MAP read-only / read-write on two projectors; PTEs read back through the real processes */
     { mm_project(3, MAP, RO, 0, 1, 3, 0, NULL);
      mm_project(3, MAP, RW, 1, 2, 4, 0, NULL);
      mm_verify(3, 0, LKL_TEST_MM_RO, 3);
      mm_verify(3, 1, LKL_TEST_MM_RW, 4);
      mm_verify(3, 2, LKL_TEST_MM_RW, 5);
      mm_verify(3, 3, LKL_TEST_MM_ABSENT, 0);
      mm_project(3, MAP, RW, 32, 1, 6, 0, NULL);               /* MAP_NOFAULT placeholder window */
      mm_project(3, MAP, RO, 33, 1, 7, 0, NULL);
      mm_verify(3, 32, LKL_TEST_MM_RW, 6);
      mm_verify(3, 33, LKL_TEST_MM_RO, 7);
      /* user-mode accesses through the real PTEs: unprojected page -> SIGSEGV, RO -> read ok / write SIGSEGV, RW -> both ok */
      mm_touch_all(3, 0, 1, 3);
      mm_touch_all(3, 1, 2, 4);
      mm_touch_all(3, 32, 2, 6);
      mm_touch_all(3, 33, 1, 7);
      mm_touch_all(3, 3, 0, 0);
      mm_touch_all(3, 40, 0, 0);
    }
    /* B: PROTECT downgrade on both projectors */
     { mm_project(3, PROT, RD, 1, 2, 0, 0, NULL);
      mm_verify(3, 1, LKL_TEST_MM_RO, 4);
      mm_verify(3, 2, LKL_TEST_MM_RO, 5);
      mm_verify(3, 0, LKL_TEST_MM_RO, 3);
      mm_project(3, PROT, RD, 32, 1, 0, 0, NULL);
      mm_verify(3, 32, LKL_TEST_MM_RO, 6);
    }
    /* C: UNMAP fan-out: gone in both */
     { mm_project(3, UNMAP, 0, 0, 3, 0, 0, NULL);
      mm_verify(3, 0, LKL_TEST_MM_ABSENT, 0);
      mm_verify(3, 1, LKL_TEST_MM_ABSENT, 0);
      mm_verify(3, 2, LKL_TEST_MM_ABSENT, 0);
      mm_project(3, UNMAP, 0, 32, 2, 0, 0, NULL);
      mm_touch_all(3, 0, 0, 0);
      mm_touch_all(3, 32, 0, 0);
      mm_zero(3);
    }
    /* D: a MAP goes to one projector only; UNMAP of an address that is not mapped is harmless */
     { mm_project(1, MAP, RW, 5, 1, 8, 0, NULL);
      mm_verify(1, 5, LKL_TEST_MM_RW, 8);
      mm_verify(2, 5, LKL_TEST_MM_ABSENT, 0);
      mm_project(3, UNMAP, 0, 5, 1, 0, 0, NULL);
      mm_verify(3, 5, LKL_TEST_MM_ABSENT, 0);
      mm_zero(3);
    }
    /* D2: a MAP over an existing entry (what a write fault after a read fault does): RO -> RW upgrade of the same frame, a
     * RW -> RO MAP must really drop write, and a MAP of another frame replaces the translation */
    {
      mm_project(3, MAP, RO, 8, 1, 11, 0, NULL);
      mm_verify(3, 8, LKL_TEST_MM_RO, 11);
      mm_touch_all(3, 8, 1, 11);
      mm_project(3, MAP, RW, 8, 1, 11, 0, NULL);                        /* upgrade */
      mm_verify(3, 8, LKL_TEST_MM_RW, 11);
      mm_touch_all(3, 8, 2, 11);
      mm_project(3, MAP, RO, 8, 1, 11, 0, NULL);                        /* downgrade through a MAP */
      mm_verify(3, 8, LKL_TEST_MM_RO, 11);
      mm_touch_all(3, 8, 1, 11);
      mm_project(3, MAP, RW, 8, 1, 12, 0, NULL);                        /* another frame, over the live entry */
      mm_verify(3, 8, LKL_TEST_MM_RW, 12);
      mm_touch_all(3, 8, 2, 12);
      mm_project(3, UNMAP, 0, 8, 1, 0, 0, NULL);
      mm_verify(3, 8, LKL_TEST_MM_ABSENT, 0);
      mm_touch_all(3, 8, 0, 0);
      mm_zero(3);
    }
    /* E: PROTECT without READ removes the entry */
     { mm_project(3, MAP, RO, 6, 1, 9, 0, NULL);
      mm_project(3, PROT, 0, 6, 1, 0, 0, NULL);
      mm_verify(3, 6, LKL_TEST_MM_ABSENT, 0);
      mm_zero(3);
    }
    /* F: invalid projections are rejected and map nothing (negative Linux errnos) */
    { const int einval[3] = { -22, -22, 0 }, erange[3] = { -34, -34, 0 };
      mm_project(3, MAP, 2, 7, 1, 10, 0, einval);                      /* write-only: x86 has no such mapping */
      mm_project(3, 4 /* PARK: deleted */, RO, 7, 1, 10, 0, einval);
      mm_project(3, MAP, RW, 7, 1, 10, LKL_TEST_MM_F_BAD_MMID, einval);
      mm_project(3, MAP, RW, 7, 1, 10, LKL_TEST_MM_F_UNALIGNED, einval);
      mm_project(3, MAP, 8, 7, 1, 10, 0, einval);                      /* undefined protection bit */
      mm_project(3, MAP, RW, 7, 1, 5000, 0, erange);                   /* beyond LKL RAM */
      mm_verify(3, 7, LKL_TEST_MM_ABSENT, 0);
    }
    /* G: 32 pages RW through both projectors, then everything away again */
     { mm_project(3, MAP, RW, 0, 32, 10, 0, NULL);
      for (i = 0; i < 32; i += 7) mm_verify(3, (unsigned)i, LKL_TEST_MM_RW, 10 + (unsigned)i);
      mm_verify(3, 31, LKL_TEST_MM_RW, 41);
      mm_project(3, UNMAP, 0, 0, 32, 0, 0, NULL);
      mm_verify(3, 31, LKL_TEST_MM_ABSENT, 0);
      mm_zero(3);
    }
    /* H: release racing revokes (role 2) */
    a = mm_new(LKL_TEST_MM_RACE);
    MMCHECK(mm_in_child(2, &a) == 0);
    MMCHECK(a.race_err == 0 && a.race_ops > 300);
    fprintf(stderr, "test-mm race: ops=%u map_ok=%u stale=%u err=%u\n", a.race_ops, a.race_map_ok, a.race_stale, a.race_err);
    /* I: release every projector: no native entry survives, resident counts back to 0, objects gone */
    for (r = 0; r < LKL_TEST_MM_ROLES; r++) {
        a = mm_new(LKL_TEST_MM_CLEANUP);
        MMCHECK(mm_in_child(r, &a) == 0);
        last = a;
        kchecks = a.checks; fail_kernel = a.failures;
    }
    for (r = 0; r < LKL_TEST_MM_ROLES; r++) {
        struct lkl_ctl_test_mm_args q = mm_new(0);
        (void)q;
        close(mm_kids[r].to);
        close(mm_kids[r].from);
        while (waitpid(mm_kids[r].pid, &st, 0) < 0 && errno == EINTR)
            ;
    }
    a = mm_new(LKL_TEST_MM_END);
    rc = mm_here(&a);
    MMCHECK(rc == 0);
    kchecks = a.checks;
    fail_kernel = a.failures;
    MMCHECK(a.st_vmproj_live == 0 && a.st_attached == 0 && a.st_attaches == 3 && a.st_releases == 3);
    MMCHECK(a.st_map_ro > 0 && a.st_map_rw > 0 && a.st_unmap_pages >= 40 && a.st_protect_calls >= 4 && a.st_errors >= 6);
    (void)last;
    printf("{\"operation\":\"test-mm\",\"checks\":%u,\"failures\":%u,\"first_fail_line\":%u,\"kernel_checks\":%u,\"kernel_failures\":%u,"
           "\"kernel_first_fail_line\":%u,\"init_err\":%u,\"fini_err\":%u,\"map_ro\":%llu,\"map_rw\":%llu,\"unmap_pages\":%llu,"
           "\"protect_calls\":%llu,\"stale_ops\":%llu,\"errors\":%llu,\"attaches\":%llu,\"releases\":%llu,\"vmproj_live\":%llu,\"attached\":%llu}\n",
           mm_dchecks, mm_dfail, mm_first, kchecks, fail_kernel, a.first_fail_line, a.init_err, a.fini_err,
           (unsigned long long)a.st_map_ro, (unsigned long long)a.st_map_rw, (unsigned long long)a.st_unmap_pages,
           (unsigned long long)a.st_protect_calls, (unsigned long long)a.st_stale_ops, (unsigned long long)a.st_errors,
           (unsigned long long)a.st_attaches, (unsigned long long)a.st_releases, (unsigned long long)a.st_vmproj_live,
           (unsigned long long)a.st_attached);
    return mm_dfail || fail_kernel || a.init_err || a.fini_err || rc;
}

/* lklctl trace [--from SEQ]: raw-event JSONL of the trace ring, one object per line at column 0 (the K7 session audit streams it):
 *   trace_meta   schema, enabled, build_id, ring/written/overwritten/first_seq, tsc units  (always first: an empty or disabled ring is
 *                visible, the audit has no completeness gate of its own)
 *   syscall / syscall_error   linux_pid, linux_tid, nr, result (the final signed Linux rax), ts_entry/ts_exit (TSC), fast, noreturn
 *   linux_process_fork        parent, child (+ native_child when known), parent_tid
 *   linux_process_exec        pid, tid, path_hex (+ path_truncated)
 *   linux_process_exit / linux_thread_exit   linux_pid, linux_tid, requested_wait_status
 *   linux_process_fault       linux_pid, linux_tid, signal, address, trapno  (a native fault whose signal then killed the task)
 *   trace_end    from, next_seq, events, lost (overwritten before they were read), not_ready, dropped (events not recorded: slot held a lap behind)
 * Reading never consumes: run again with --from <next_seq> for the following events. */
#ifdef LKL_SNAP_TRACE_VERSION
static void trace_event_json(const struct lkl_trace_event *e)
{
    unsigned i;
    switch (e->type) {
    case LKL_TRACE_SYSCALL: {
        int noret = (e->flags & LKL_TRACE_FLAG_NORETURN) != 0;
        int err = !noret && e->value >= -4095 && e->value < 0;
        printf("{\"event\":\"%s\",\"seq\":%llu,\"linux_pid\":%d,\"linux_tid\":%d,\"nr\":%u,\"result\":%lld,\"ts_entry\":%llu,\"ts_exit\":%llu,"
               "\"fast\":%s,\"noreturn\":%s%s}\n", err ? "syscall_error" : "syscall", (unsigned long long)e->seq, e->pid, e->tid, e->nr,
               (long long)e->value, (unsigned long long)e->ts_entry, (unsigned long long)e->ts_exit,
               (e->flags & LKL_TRACE_FLAG_FAST) ? "true" : "false", noret ? "true" : "false",
               (e->flags & LKL_TRACE_FLAG_IA32) ? ",\"abi\":\"i386\"" : "");
        break;
    }
    case LKL_TRACE_FORK:
        printf("{\"event\":\"linux_process_fork\",\"seq\":%llu,\"parent\":%d,\"parent_tid\":%d,\"child\":%lld", (unsigned long long)e->seq,
               e->pid, e->tid, (long long)e->value);
        if (e->aux != 0) printf(",\"native_child\":%lld", (long long)e->aux);
        printf(",\"ts\":%llu}\n", (unsigned long long)e->ts_entry);
        break;
    case LKL_TRACE_EXEC:
        printf("{\"event\":\"linux_process_exec\",\"seq\":%llu,\"pid\":%d,\"tid\":%d,\"path_hex\":\"", (unsigned long long)e->seq, e->pid, e->tid);
        for (i = 0; i < e->path_len && i < LKL_TRACE_PATH_MAX; i++) printf("%02x", e->path[i]);
        printf("\",\"path_truncated\":%s,\"ts\":%llu}\n", (e->flags & LKL_TRACE_FLAG_PATH_TAIL) ? "true" : "false", (unsigned long long)e->ts_entry);
        break;
    case LKL_TRACE_EXIT:
        printf("{\"event\":\"%s\",\"seq\":%llu,\"linux_pid\":%d,\"linux_tid\":%d,\"requested_wait_status\":%lld,\"ts\":%llu}\n",
               (e->flags & LKL_TRACE_FLAG_THREAD) ? "linux_thread_exit" : "linux_process_exit", (unsigned long long)e->seq, e->pid, e->tid,
               (long long)e->value, (unsigned long long)e->ts_entry);
        break;
    case LKL_TRACE_FAULT:
        printf("{\"event\":\"linux_process_fault\",\"seq\":%llu,\"linux_pid\":%d,\"linux_tid\":%d,\"signal\":%lld,\"address\":%llu,\"trapno\":%u,\"ts\":%llu}\n",
               (unsigned long long)e->seq, e->pid, e->tid, (long long)e->value, (unsigned long long)e->aux, e->nr, (unsigned long long)e->ts_entry);
        break;
    default:
        printf("{\"event\":\"trace_unknown\",\"seq\":%llu,\"type\":%u}\n", (unsigned long long)e->seq, e->type);
    }
}

static int trace_dump(int argc, char **argv)
{
    unsigned long long from = 0, lost = 0, events = 0, cursor, not_ready = 0, dropped = 0;
    struct lkl_ctl_snapshot_args a = { .size = sizeof(a), .kind = LKL_SNAP_TRACE, .buf_len = 1u << 20 };
    char build_hex[65] = "";
    int first = 1, i;

    if (argc == 2 && !strcmp(argv[0], "--from")) from = number(argv[1]);
    else if (argc != 0) usage();
    cursor = from;
#ifdef LKL_SNAP_BUILD_VERSION
    {
        struct lkl_snap_build b;
        struct lkl_ctl_snapshot_args ba = { .size = sizeof(ba), .kind = LKL_SNAP_BUILD, .buf = &b, .buf_len = sizeof(b) };

        memset(&b, 0, sizeof(b));
        if (control(LKL_CTL_SNAPSHOT, &ba, "snapshot") == 0 && ba.out_len >= sizeof(b))
            for (i = 0; i < 4; i++) snprintf(build_hex + 16 * i, 17, "%016llx", (unsigned long long)b.build_id[i]);
    }
#endif
    a.buf = malloc(a.buf_len);
    if (!a.buf) { perror("trace malloc"); return 1; }
    for (;;) {
        const struct lkl_snap_trace *h = a.buf;
        const struct lkl_trace_event *ev = (const void *)(h + 1);
        a.reserved[0] = cursor;
        a.reserved[1] = 0;
        if (control(LKL_CTL_SNAPSHOT, &a, "snapshot")) { free(a.buf); return 1; }
        if (a.out_len < sizeof(*h) || h->size < sizeof(*h) || h->version != LKL_SNAP_TRACE_VERSION ||
            a.out_len != sizeof(*h) + (size_t)h->count * sizeof(*ev) || h->event_size != sizeof(*ev)) {
            fprintf(stderr, "{\"operation\":\"trace\",\"error\":\"malformed trace snapshot\"}\n");
            free(a.buf);
            return 1;
        }
        if (first) {
            printf("{\"event\":\"trace_meta\",\"schema\":1,\"enabled\":%s,\"build_id\":\"%s\",\"event_size\":%u,\"ring_events\":%u,"
                   "\"written\":%llu,\"overwritten\":%llu,\"first_seq\":%llu,\"state\":%u,\"tsc\":\"ticks of rdtsc\"}\n",
                   (h->flags & LKL_TRACE_F_ON) ? "true" : "false", build_hex, h->event_size, h->ring_events,
                   (unsigned long long)h->written, (unsigned long long)h->overwritten, (unsigned long long)h->first_seq, h->state);
            first = 0;
        }
        for (i = 0; i < (int)h->count; i++) trace_event_json(&ev[i]);
        events += h->count;
        lost += a.reserved[1];
        not_ready = h->not_ready;
        dropped = h->dropped;
        cursor = a.reserved[0];
        if (h->count == 0) break;
    }
    printf("{\"event\":\"trace_end\",\"from\":%llu,\"next_seq\":%llu,\"events\":%llu,\"lost\":%llu,\"not_ready\":%llu,\"dropped\":%llu}\n", from, cursor, events,
           lost, not_ready, dropped);
    free(a.buf);
    return 0;
}
#else
static int trace_dump(int argc, char **argv)
{
    (void)argc; (void)argv;
    fprintf(stderr, "trace unavailable in this frozen ABI bundle\n");
    return 1;
}
#endif

static void bridge_print(const char *action, const struct lkl_ctl_bridge_args *a)
{
    const struct lkl_bridge_stats *s = &a->stats;

    printf("{\"operation\":\"bridge\",\"action\":\"%s\",\"id\":%u,\"opened\":%llu,\"closed\":%llu,\"open_failed\":%llu,\"bytes_to_server\":%llu,"
        "\"bytes_from_server\":%llu,\"send_again\":%llu,\"recv_again\":%llu,\"rights_rejected\":%llu,\"rights_in\":%llu,\"rights_out\":%llu,\"rights_inert\":%llu,"
        "\"relays_opened\":%llu,\"relays_closed\":%llu,\"relays_live\":%llu,\"relay_bytes_to_guest\":%llu,\"relay_bytes_to_server\":%llu,\"relays_rejected\":%llu,"
        "\"window_slots\":%u,\"window_objs\":%u,\"window_bytes\":%llu,\"irq_raises\":%llu,\"calls\":%llu,\"errors\":%llu,"
        "\"conns_live\":%u,\"eps_live\":%u,\"upcalls_armed\":%u,\"version\":%u,\"dmabuf_rights_out\":%llu,"
        "\"pool_opened\":%llu,\"pool_released\":%llu,\"pool_live\":%llu,\"pool_refused\":%llu,\"pool_bytes_copied\":%llu,\"pool_syncs\":%llu,\"pool_syncs_skipped\":%llu}\n", action, a->id,
        (unsigned long long)s->opened, (unsigned long long)s->closed, (unsigned long long)s->open_failed, (unsigned long long)s->bytes_to_server,
        (unsigned long long)s->bytes_from_server, (unsigned long long)s->send_again, (unsigned long long)s->recv_again,
        (unsigned long long)s->rights_rejected, (unsigned long long)s->rights_in, (unsigned long long)s->rights_out, (unsigned long long)s->rights_inert,
        (unsigned long long)s->relays_opened, (unsigned long long)s->relays_closed, (unsigned long long)(s->relays_opened - s->relays_closed),
        (unsigned long long)s->relay_bytes_to_guest, (unsigned long long)s->relay_bytes_to_server, (unsigned long long)s->relays_rejected,
        s->window_slots, s->window_objs, (unsigned long long)s->window_bytes,
        (unsigned long long)s->irq_raises, (unsigned long long)s->calls, (unsigned long long)s->errors,
        s->conns_live, s->eps_live, s->upcalls_armed, s->version, (unsigned long long)s->dmabuf_rights_out,
        (unsigned long long)s->pool_opened, (unsigned long long)s->pool_released, (unsigned long long)(s->pool_opened - s->pool_released), (unsigned long long)s->pool_refused,
        (unsigned long long)s->pool_bytes_copied, (unsigned long long)s->pool_syncs, (unsigned long long)s->pool_syncs_skipped);
}

static int gpu_cmd(int argc, char **argv)
{
    struct lkl_ctl_bridge_args a = { .size = sizeof(a), .action = LKL_BRIDGE_A_STATS };
    const struct lkl_gpu_stats *g;

    if (argc >= 1 && !strcmp(argv[0], "display")) {     /* gpu display off | on [WxH]: the headless scanout display's hot-plug */
        unsigned w = 0, h = 0; char tail;
        if (argc < 2 || argc > 3 || (strcmp(argv[1], "on") && strcmp(argv[1], "off")) || (argc == 3 && (strcmp(argv[1], "on") || sscanf(argv[2], "%ux%u%c", &w, &h, &tail) != 2))) usage();
        a.action = LKL_BRIDGE_A_DISPLAY;
        a.display_connected = !strcmp(argv[1], "on");
        a.display_w = w; a.display_h = h;
        if (control(LKL_CTL_BRIDGE, &a, "gpu")) return 1;
        printf("{\"operation\":\"gpu\",\"action\":\"display\",\"connected\":%u}\n", a.display_connected);
        return 0;
    }
    if (argc != 1 || strcmp(argv[0], "stats")) usage();
    if (control(LKL_CTL_BRIDGE, &a, "gpu")) return 1;
    g = &a.stats.gpu;
    printf("{\"operation\":\"gpu\",\"action\":\"stats\",\"requests\":%llu,\"cursor_requests\":%llu,\"resp_ok\":%llu,\"resp_err\":%llu,\"malformed\":%llu,\"ctx_created\":%llu,\"ctx_lost\":%llu,\"ctx_destroyed\":%llu,\"ctx_rejected\":%llu,\"submits\":%llu,\"submit_bytes\":%llu,\"fences_submitted\":%llu,\"fences_completed\":%llu,\"fences_failed\":%llu,\"waits_armed\":%llu,\"doorbells_fired\":%llu,\"doorbell_eof\":%llu,\"socket_eof\":%llu,\"stale_events\":%llu,\"connects\":%llu,\"connect_failures\":%llu,\"capset_mismatch\":%llu,\"io_errors\":%llu,\"io_timeouts\":%llu,\"blobs_created\":%llu,\"blobs_mapped\":%llu,\"blobs_unmapped\":%llu,\"blobs_unref\":%llu,\"blob_errors\":%llu,\"blob_bytes_live\":%llu,\"ctx_live\":%llu,\"ctx_lost_live\":%llu,\"blobs_live\":%llu,\"blobs_mapped_live\":%llu,\"native_fds\":%llu,\"fences_pending\":%llu,\"capset_size\":%llu,\"nthreads\":%llu,\"imports\":%llu,\"import_errors\":%llu,\"import_unrefs\":%llu,\"imports_live\":%llu,\"sc_flushes\":%llu,\"sc_frames\":%llu,\"sc_copy_bytes\":%llu,\"sc_crc\":\"%016llx\",\"sc_cursor_updates\":%llu,\"sc_cursor_hash\":%llu,\"sc_blob_binds\":%llu,\"sc_last_flush\":\"%016llx\",\"sc_last_copy\":\"%016llx\",\"sc_last_xfer\":\"%016llx\",\"handshake_refused\":%llu}\n",
        (unsigned long long)g->requests, (unsigned long long)g->cursor_requests, (unsigned long long)g->resp_ok, (unsigned long long)g->resp_err, (unsigned long long)g->malformed, (unsigned long long)g->ctx_created, (unsigned long long)g->ctx_lost, (unsigned long long)g->ctx_destroyed, (unsigned long long)g->ctx_rejected, (unsigned long long)g->submits, (unsigned long long)g->submit_bytes, (unsigned long long)g->fences_submitted, (unsigned long long)g->fences_completed, (unsigned long long)g->fences_failed, (unsigned long long)g->waits_armed, (unsigned long long)g->doorbells_fired, (unsigned long long)g->doorbell_eof, (unsigned long long)g->socket_eof, (unsigned long long)g->stale_events, (unsigned long long)g->connects, (unsigned long long)g->connect_failures, (unsigned long long)g->capset_mismatch, (unsigned long long)g->io_errors, (unsigned long long)g->io_timeouts, (unsigned long long)g->blobs_created, (unsigned long long)g->blobs_mapped, (unsigned long long)g->blobs_unmapped, (unsigned long long)g->blobs_unref, (unsigned long long)g->blob_errors, (unsigned long long)g->blob_bytes_live, (unsigned long long)g->ctx_live, (unsigned long long)g->ctx_lost_live, (unsigned long long)g->blobs_live, (unsigned long long)g->blobs_mapped_live, (unsigned long long)g->native_fds, (unsigned long long)g->fences_pending, (unsigned long long)g->capset_size, (unsigned long long)g->nthreads, (unsigned long long)g->imports, (unsigned long long)g->import_errors, (unsigned long long)g->import_unrefs, (unsigned long long)g->imports_live, (unsigned long long)g->sc_flushes, (unsigned long long)g->sc_frames, (unsigned long long)g->sc_copy_bytes, (unsigned long long)g->sc_crc, (unsigned long long)g->sc_cursor_updates, (unsigned long long)g->sc_cursor_hash, (unsigned long long)g->sc_blob_binds, (unsigned long long)g->sc_last_flush, (unsigned long long)g->sc_last_copy, (unsigned long long)g->sc_last_xfer, (unsigned long long)a.gpu_handshake_refused);
    return 0;
}

/* input keyboard|tablet TYPE CODE VALUE [TYPE CODE VALUE]...: one batch (the core appends SYN_REPORT) to the virtio-input device */
static int input_cmd(int argc, char **argv)
{
    struct lkl_ctl_bridge_args a = { .size = sizeof(a), .action = LKL_BRIDGE_A_INPUT };
    int n;

    if (argc < 4 || (argc - 1) % 3 != 0 || (argc - 1) / 3 > LKL_INPUT_BATCH_MAX) usage();
    if (!strcmp(argv[0], "keyboard")) a.input_kind = LKL_INPUT_KEYBOARD;
    else if (!strcmp(argv[0], "tablet")) a.input_kind = LKL_INPUT_TABLET;
    else usage();
    a.input_n = (argc - 1) / 3;
    for (n = 0; n < (int)a.input_n; n++) {
        a.input[n].type = (lkl_u16)number(argv[1 + 3 * n]);
        a.input[n].code = (lkl_u16)number(argv[2 + 3 * n]);
        a.input[n].value = (lkl_s32)strtol(argv[3 + 3 * n], NULL, 0);
    }
    if (control(LKL_CTL_BRIDGE, &a, "input")) return 1;
    printf("{\"operation\":\"input\",\"events\":%u}\n", a.input_n);
    return 0;
}


/* ---- host: the controller side of the host view ops (docs/HOST_VIEW.md).  One JSON row per call (errno 0 = ok). ---------------------------------------------------------------- */
static void host_row(const char *action, int err)
{
    printf("{\"operation\":\"host\",\"action\":\"%s\",\"errno\":%d", action, err);
}

static int host_cmd(int argc, char **argv)
{
    unsigned i;
    int r;

    if (argc >= 1 && !strcmp(argv[0], "mem")) {
        struct lkl_ctl_host_mem_args a = { .size = sizeof(a) };
        r = (int)syscall(ctl_number, LKL_CTL_HOST_MEM, &a);
        host_row("mem", r ? errno : 0);
        if (!r) {
            printf(",\"page_size\":%llu,\"total\":%llu,\"free\":%llu,\"wired\":%llu,\"valid\":%u,\"pools\":[", (unsigned long long)a.info.page_size,
                (unsigned long long)a.info.total_pages, (unsigned long long)a.info.free_pages, (unsigned long long)a.info.wired_pages, a.info.valid);
            for (i = 0; i < a.info.npools && i < LKL_HOST_POOL_MAX; i++)
                printf("%s{\"name\":\"%.16s\",\"valid\":%u,\"total\":%llu,\"free\":%llu,\"largest\":%llu}", i ? "," : "", a.info.pool[i].name, a.info.pool[i].valid,
                    (unsigned long long)a.info.pool[i].total, (unsigned long long)a.info.pool[i].free, (unsigned long long)a.info.pool[i].largest);
            printf("]");
        }
    } else if (argc >= 1 && !strcmp(argv[0], "proc-list")) {
        static uint32_t pids[4096];
        struct lkl_ctl_host_proc_list_args a = { .size = sizeof(a), .buf = (uint64_t)(uintptr_t)pids, .max = 4096 };
        r = (int)syscall(ctl_number, LKL_CTL_HOST_PROC_LIST, &a);
        host_row("proc-list", r ? errno : 0);
        if (!r) {
            printf(",\"total\":%u,\"pids\":[", a.total);
            for (i = 0; i < a.count; i++)
                printf("%s%u", i ? "," : "", pids[i]);
            printf("]");
        }
    } else if (argc >= 2 && !strcmp(argv[0], "proc-info")) {
        struct lkl_ctl_host_proc_info_args a = { .size = sizeof(a), .pid = (uint32_t)strtoul(argv[1], NULL, 0) };
        r = (int)syscall(ctl_number, LKL_CTL_HOST_PROC_INFO, &a);
        host_row("proc-info", r ? errno : 0);
        if (!r)
            printf(",\"pid\":%u,\"name\":\"%.32s\",\"state\":%u,\"nthreads\":%u,\"nmem\":%u,\"nextra\":%u", a.info.pid, a.info.name, a.info.state, a.info.nthreads, a.info.nmem, a.info.nextra);
    } else if (argc >= 2 && !strcmp(argv[0], "proc-maps")) {
        static struct lkl_host_map_entry ents[2048];
        struct lkl_ctl_host_proc_maps_args a = { .size = sizeof(a), .pid = (uint32_t)strtoul(argv[1], NULL, 0), .max = 2048, .buf = (uint64_t)(uintptr_t)ents };
        r = (int)syscall(ctl_number, LKL_CTL_HOST_PROC_MAPS, &a);
        host_row("proc-maps", r ? errno : 0);
        if (!r)
            printf(",\"count\":%u,\"total\":%u,\"gen\":%llu", a.count, a.total, (unsigned long long)a.gen);
    } else if (argc >= 1 && !strcmp(argv[0], "active")) {
        struct lkl_ctl_host_active_args a = { .size = sizeof(a) };
        if (argc >= 2) {
            a.pid = (uint32_t)strtoul(argv[1], NULL, 0);
            r = (int)syscall(ctl_number, LKL_CTL_HOST_ACTIVE_SET, &a);
            host_row("active-set", r ? errno : 0);
        } else {
            r = (int)syscall(ctl_number, LKL_CTL_HOST_ACTIVE_GET, &a);
            host_row("active", r ? errno : 0);
            if (!r)
                printf(",\"pid\":%u,\"name\":\"%.32s\"", a.pid, a.name);
        }
    } else if (argc >= 1 && !strcmp(argv[0], "phys-info")) {
        struct lkl_ctl_host_phys_info_args a = { .size = sizeof(a) };
        r = (int)syscall(ctl_number, LKL_CTL_HOST_PHYS_INFO, &a);
        host_row("phys-info", r ? errno : 0);
        if (!r)
            printf(",\"phys_max\":%llu,\"dmap_base\":%llu,\"alias_base\":%llu,\"caps\":%u", (unsigned long long)a.phys_max, (unsigned long long)a.dmap_base, (unsigned long long)a.alias_base, a.caps);
    } else if (argc >= 3 && !strcmp(argv[0], "phys-read")) {       /* phys-read PA LEN: prints the bytes as hex */
        unsigned char buf[LKL_HOST_PHYS_CHUNK];
        struct lkl_ctl_host_phys_args a = { .size = sizeof(a), .pa = strtoull(argv[1], NULL, 0), .buf = (uint64_t)(uintptr_t)buf, .len = (uint32_t)strtoul(argv[2], NULL, 0) };
        r = (int)syscall(ctl_number, LKL_CTL_HOST_PHYS_READ, &a);
        host_row("phys-read", r ? errno : 0);
        if (!r) {
            printf(",\"hex\":\"");
            for (i = 0; i < a.len; i++)
                printf("%02x", buf[i]);
            printf("\"");
        }
    } else if (argc >= 2 && !strcmp(argv[0], "ram-pa")) {          /* test blobs only: the host physical address of a guest-physical RAM byte */
        struct { uint32_t size, which; int64_t value; } a = { sizeof(a), 0, (int64_t)strtoull(argv[1], NULL, 0) };
        r = (int)syscall(ctl_number, 0x1004, &a);
        host_row("ram-pa", r ? errno : 0);
        if (!r)
            printf(",\"pa\":%llu", (unsigned long long)a.value);
    } else {
        usage();
        return 1;
    }
    printf("}\n");
    return r ? 1 : 0;
}

/* ---- balloon: the controller side of the guest's virtio-balloon (docs/PS5_GPU_BALLOON.md).  Every call prints one JSON row with its errno; a refused call is data for the
 * VM test (GET with nothing ready is EBUSY, a shrink below the floor is clamped), not a tool failure. */
static int balloon_do(struct lkl_ctl_balloon_args *a)
{
    int result = (int)syscall(ctl_number, LKL_CTL_BALLOON, a);

    return result == -1 ? errno : 0;
}

/* The GPU side end to end (tools/lklctl/balloon_gpu_e2e.c): gpud's policy and RADV's placement over this ctl and the real guest driver. */
int balloon_gpu_e2e(int argc, char **argv, int (*ctl)(struct lkl_ctl_balloon_args *));

static unsigned long long balloon_elapsed_ms;          /* set by the wait loops: time since the wait began */

static void balloon_row(const char *action, int err, const struct lkl_ctl_balloon_args *a)
{
    printf("{\"operation\":\"balloon\",\"action\":\"%s\",\"errno\":%d,\"target\":%llu,\"actual\":%llu,\"reclaim_off\":%llu,\"guest_off\":%llu,\"epoch\":%llu,\"sdk_offset\":%llu,\"pa\":%llu,\"elapsed_ms\":%llu}\n",
        action, err, (unsigned long long)a->target_pages, (unsigned long long)a->actual_pages, (unsigned long long)a->reclaim_off,
        (unsigned long long)a->guest_off, (unsigned long long)a->epoch, (unsigned long long)a->sdk_offset, (unsigned long long)a->pa, balloon_elapsed_ms);
    fflush(stdout);
}

static unsigned long long balloon_now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000ull + (unsigned long long)ts.tv_nsec / 1000000ull;
}

static void balloon_sleep_ms(unsigned ms)
{
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };

    nanosleep(&ts, NULL);
}

static int balloon_cmd(int argc, char **argv)
{
    struct lkl_ctl_balloon_args a;
    int err;

    if (argc < 1) usage();
    memset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    if (!strcmp(argv[0], "gpu-e2e"))
        return balloon_gpu_e2e(argc - 1, argv + 1, balloon_do);
    if (!strcmp(argv[0], "query") && argc == 1) {
        a.cmd = LKL_BALLOON_QUERY;
        err = balloon_do(&a);
        balloon_row("query", err, &a);
        return 0;
    }
    if (!strcmp(argv[0], "target") && argc == 2) {
        a.cmd = LKL_BALLOON_TARGET;
        a.target_pages = strtoull(argv[1], NULL, 0);
        err = balloon_do(&a);
        balloon_row("target", err, &a);
        return 0;
    }
    if (!strcmp(argv[0], "get") && argc <= 2) {
        a.cmd = LKL_BALLOON_GET;
        a.guest_off = argc == 2 ? strtoull(argv[1], NULL, 0) : ~0ull;
        err = balloon_do(&a);
        balloon_row("get", err, &a);
        return 0;
    }
    if (!strcmp(argv[0], "put") && argc == 3) {
        a.cmd = LKL_BALLOON_PUT;
        a.guest_off = strtoull(argv[1], NULL, 0);
        a.epoch = strtoull(argv[2], NULL, 0);
        err = balloon_do(&a);
        balloon_row("put", err, &a);
        return 0;
    }
    /* raise PAGES TIMEOUT_MS: TARGET again every 500 ms until the core keeps the whole size (it refuses a raise while a guest-pressure hold runs and clamps it to its ceiling). */
    if (!strcmp(argv[0], "raise") && argc == 3) {
        const unsigned long long want = strtoull(argv[1], NULL, 0), started = balloon_now_ms();
        unsigned left = (unsigned)strtoul(argv[2], NULL, 0);

        for (;;) {
            a.cmd = LKL_BALLOON_TARGET;
            a.target_pages = want;
            err = balloon_do(&a);
            balloon_elapsed_ms = balloon_now_ms() - started;
            if (err == 0 && a.target_pages >= want) {
                balloon_row("raise-ok", 0, &a);
                return 0;
            }
            if (left == 0) {
                balloon_row("raise-timeout", err, &a);
                return 1;
            }
            balloon_sleep_ms(left < 500 ? left : 500);
            left -= left < 500 ? left : 500;
        }
    }
    /* runs: the longest stretch of consecutive ready groups (target) and the ready groups (actual), in 16 KiB groups. */
    if (!strcmp(argv[0], "runs") && argc == 1) {
        a.cmd = LKL_BALLOON_RUNS;
        err = balloon_do(&a);
        balloon_row("runs", err, &a);
        return 0;
    }
    if (!strcmp(argv[0], "get-run") && argc == 2) {
        a.cmd = LKL_BALLOON_GET_RUN;
        a.target_pages = strtoull(argv[1], NULL, 0);
        err = balloon_do(&a);
        balloon_row("get-run", err, &a);
        return 0;
    }
    if (!strcmp(argv[0], "put-run") && argc == 4) {
        a.cmd = LKL_BALLOON_PUT_RUN;
        a.guest_off = strtoull(argv[1], NULL, 0);
        a.target_pages = strtoull(argv[2], NULL, 0);
        a.epoch = strtoull(argv[3], NULL, 0);
        err = balloon_do(&a);
        balloon_row("put-run", err, &a);
        return 0;
    }
    /* lend-run GROUPS HOLD_MS: GET_RUN, hold (the core's test owner wrote the GPU's pattern into the whole run), PUT_RUN. */
    if (!strcmp(argv[0], "lend-run") && argc == 3) {
        const unsigned long long groups = strtoull(argv[1], NULL, 0), t0 = balloon_now_ms();
        unsigned long long off, epoch;

        a.cmd = LKL_BALLOON_GET_RUN;
        a.target_pages = groups;
        err = balloon_do(&a);
        balloon_elapsed_ms = balloon_now_ms() - t0;
        balloon_row("lend-run-get", err, &a);
        if (err != 0)
            return 0;
        off = a.guest_off;
        epoch = a.epoch;
        balloon_sleep_ms((unsigned)strtoul(argv[2], NULL, 0));
        memset(&a, 0, sizeof(a));
        a.size = sizeof(a);
        a.cmd = LKL_BALLOON_PUT_RUN;
        a.guest_off = off;
        a.target_pages = groups;
        a.epoch = epoch;
        err = balloon_do(&a);
        balloon_row("lend-run-put", err, &a);
        return 0;
    }
    /* wait-actual-ge|wait-actual-le PAGES TIMEOUT_MS: poll QUERY until the guest's balloon reaches the size (exit 1 on timeout). */
    if ((!strcmp(argv[0], "wait-actual-ge") || !strcmp(argv[0], "wait-actual-le")) && argc == 3) {
        const int ge = !strcmp(argv[0], "wait-actual-ge");
        const unsigned long long want = strtoull(argv[1], NULL, 0), started = balloon_now_ms();
        unsigned left = (unsigned)strtoul(argv[2], NULL, 0);

        for (;;) {
            a.cmd = LKL_BALLOON_QUERY;
            err = balloon_do(&a);
            balloon_elapsed_ms = balloon_now_ms() - started;
            if (err == 0 && (ge ? a.actual_pages >= want : a.actual_pages <= want)) {
                balloon_row("wait-ok", 0, &a);
                return 0;
            }
            if (left == 0) {
                balloon_row("wait-timeout", err, &a);
                return 1;
            }
            balloon_sleep_ms(left < 100 ? left : 100);
            left -= left < 100 ? left : 100;
        }
    }
    /* wait-reclaim TIMEOUT_MS: until a deflate request is blocked on a lent group (reclaim_off names it). */
    if (!strcmp(argv[0], "wait-reclaim") && argc == 2) {
        unsigned left = (unsigned)strtoul(argv[1], NULL, 0);

        for (;;) {
            a.cmd = LKL_BALLOON_QUERY;
            err = balloon_do(&a);
            if (err == 0 && a.reclaim_off != ~0ull) {
                balloon_row("reclaim-seen", 0, &a);
                return 0;
            }
            if (left == 0) {
                balloon_row("reclaim-timeout", err, &a);
                return 1;
            }
            balloon_sleep_ms(left < 50 ? left : 50);
            left -= left < 50 ? left : 50;
        }
    }
    /* lend GROUPS HOLD_MS: GET up to GROUPS groups (a gpud stand-in: the core's test owner writes the GPU's pattern into each), hold, PUT every one. */
    if (!strcmp(argv[0], "lend") && argc == 3) {
        const unsigned groups = (unsigned)strtoul(argv[1], NULL, 0), hold = (unsigned)strtoul(argv[2], NULL, 0);
        unsigned long long *off = calloc(groups ? groups : 1, sizeof(*off)), *epoch = calloc(groups ? groups : 1, sizeof(*epoch));
        unsigned got = 0, i, put_failed = 0;
        const unsigned long long t0 = balloon_now_ms();
        unsigned long long t1, t2;

        if (off == NULL || epoch == NULL) return 1;
        while (got < groups) {
            memset(&a, 0, sizeof(a));
            a.size = sizeof(a);
            a.cmd = LKL_BALLOON_GET;
            a.guest_off = ~0ull;
            err = balloon_do(&a);
            if (err != 0) {
                balloon_row("lend-stop", err, &a);
                break;
            }
            off[got] = a.guest_off;
            epoch[got++] = a.epoch;
        }
        t1 = balloon_now_ms();
        printf("{\"operation\":\"balloon\",\"action\":\"lend-got\",\"wanted\":%u,\"got\":%u,\"get_ms\":%llu}\n", groups, got, t1 - t0);
        fflush(stdout);
        balloon_sleep_ms(hold);
        t1 = balloon_now_ms();
        for (i = 0; i < got; i++) {
            memset(&a, 0, sizeof(a));
            a.size = sizeof(a);
            a.cmd = LKL_BALLOON_PUT;
            a.guest_off = off[i];
            a.epoch = epoch[i];
            err = balloon_do(&a);
            put_failed += err != 0;
        }
        t2 = balloon_now_ms();
        printf("{\"operation\":\"balloon\",\"action\":\"lend-put\",\"returned\":%u,\"put_failed\":%u,\"put_ms\":%llu}\n", got - put_failed, put_failed, t2 - t1);
        fflush(stdout);
        free(off);
        free(epoch);
        return put_failed != 0;
    }
    usage();
    return 2;
}

static int snd_cmd(int argc, char **argv)
{
    struct lkl_ctl_bridge_args a = { .size = sizeof(a), .action = LKL_BRIDGE_A_STATS };
    const struct lkl_snd_stats *g;

    if (argc != 1 || strcmp(argv[0], "stats")) usage();
    if (control(LKL_CTL_BRIDGE, &a, "snd")) return 1;
    g = &a.stats.snd;
    printf("{\"operation\":\"snd\",\"action\":\"stats\",\"ctl_requests\":%llu,\"ctl_errors\":%llu,\"malformed\":%llu,\"pcm_info\":%llu,\"set_params\":%llu,\"prepares\":%llu,\"starts\":%llu,\"stops\":%llu,\"releases\":%llu,\"tx_buffers\":%llu,\"tx_bytes\":%llu,\"tx_ok\":%llu,\"tx_io_err\":%llu,\"pa_connects\":%llu,\"pa_connect_failures\":%llu,\"pa_streams_created\":%llu,\"pa_streams_lost\":%llu,\"pa_requests\":%llu,\"pa_bytes_out\":%llu,\"pa_underflows\":%llu,\"io_errors\":%llu,\"io_timeouts\":%llu,\"streams_live\":%llu,\"native_fds\":%llu,\"nthreads\":%llu}\n",
        (unsigned long long)g->ctl_requests,
        (unsigned long long)g->ctl_errors,
        (unsigned long long)g->malformed,
        (unsigned long long)g->pcm_info,
        (unsigned long long)g->set_params,
        (unsigned long long)g->prepares,
        (unsigned long long)g->starts,
        (unsigned long long)g->stops,
        (unsigned long long)g->releases,
        (unsigned long long)g->tx_buffers,
        (unsigned long long)g->tx_bytes,
        (unsigned long long)g->tx_ok,
        (unsigned long long)g->tx_io_err,
        (unsigned long long)g->pa_connects,
        (unsigned long long)g->pa_connect_failures,
        (unsigned long long)g->pa_streams_created,
        (unsigned long long)g->pa_streams_lost,
        (unsigned long long)g->pa_requests,
        (unsigned long long)g->pa_bytes_out,
        (unsigned long long)g->pa_underflows,
        (unsigned long long)g->io_errors,
        (unsigned long long)g->io_timeouts,
        (unsigned long long)g->streams_live,
        (unsigned long long)g->native_fds,
        (unsigned long long)g->nthreads);
    return 0;
}

static int bridge_cmd(int argc, char **argv)
{
    struct lkl_ctl_bridge_args a;
    const char *dir = NULL, *name = NULL, *guest = NULL;
    int dirfd = -1, i, result;

    memset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    if (argc < 1) usage();
    if (!strcmp(argv[0], "stats") && argc == 1) {
        a.action = LKL_BRIDGE_A_STATS;
        if (control(LKL_CTL_BRIDGE, &a, "bridge")) return 1;
        bridge_print("stats", &a);
        return 0;
    }
    if (!strcmp(argv[0], "remove")) {
        if (argc != 3 || strcmp(argv[1], "--id")) usage();
        a.action = LKL_BRIDGE_A_REMOVE;
        a.id = (lkl_u32)number(argv[2]);
        if (control(LKL_CTL_BRIDGE, &a, "bridge")) return 1;
        bridge_print("remove", &a);
        return 0;
    }
    if (strcmp(argv[0], "add")) usage();
    a.action = LKL_BRIDGE_A_ADD;
    a.kind = LKL_BRIDGE_KIND_STREAM_ABI;
    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--no-memfd-shm")) {
            a.flags |= LKL_BRIDGE_F_NO_MEMFD;
            continue;
        }
        if (i + 1 >= argc) usage();
        if (!strcmp(argv[i], "--dir")) dir = argv[++i];
        else if (!strcmp(argv[i], "--name")) name = argv[++i];
        else if (!strcmp(argv[i], "--guest")) guest = argv[++i];
        else if (!strcmp(argv[i], "--mode")) a.mode = (lkl_u32)strtoul(argv[++i], NULL, 8);
        else if (!strcmp(argv[i], "--uid")) a.uid = (lkl_u32)number(argv[++i]);
        else if (!strcmp(argv[i], "--gid")) a.gid = (lkl_u32)number(argv[++i]);
        else if (!strcmp(argv[i], "--max-conn")) a.max_conn = (lkl_u32)number(argv[++i]);
        else usage();
    }
    if (!dir || !name || !guest || strlen(name) >= sizeof(a.host_name) || strlen(guest) >= sizeof(a.guest_path)) usage();
    strcpy(a.host_name, name);
    strcpy(a.guest_path, guest);
    dirfd = open(dir, O_RDONLY | O_DIRECTORY);
    if (dirfd < 0) { perror(dir); return 1; }
    a.dirfd = dirfd;
    result = control(LKL_CTL_BRIDGE, &a, "bridge");
    close(dirfd);
    if (result) return 1;
    bridge_print("add", &a);
    return 0;
}

static FILE *profile_output;

static int command_main(int argc, char **argv)
{
    if (argc < 2) usage();
    if (!strcmp(argv[1], "k0")) { if (argc != 2) usage(); return lklctl_k0(); }
    /* Reject unknown commands before touching a process's ABI vector. */
    const char *command = argv[1];
    if (strcmp(command,"init") && strcmp(command,"state") && strcmp(command,"status") && strcmp(command,"boot") &&
        strcmp(command,"halt") && strcmp(command,"reset") && strcmp(command,"logs") &&
        strcmp(command,"snapshot") && strcmp(command,"test-vfs") && strcmp(command,"test-fault") &&
        strcmp(command,"test-stack") && strcmp(command,"test-lease") && strcmp(command,"test-procfail") && strcmp(command,"test-unproject") && strcmp(command,"test-prof") && strcmp(command,"test-hostops") && strcmp(command,"test-net") && strcmp(command,"test-mm") &&
        strcmp(command,"spawn") && strcmp(command,"wait") && strcmp(command,"console") && strcmp(command,"bridge") && strcmp(command,"gpu") && strcmp(command,"input") && strcmp(command,"snd") && strcmp(command,"balloon") && strcmp(command,"host") && strcmp(command,"host-fs") && strcmp(command,"host-exec") && strcmp(command,"rfb") && strcmp(command,"trace")) usage();
    if (attach()) return 1;
    if (lkl_config_status() != 0) {
        fprintf(stderr, "invalid controller configuration\n");
        return 1;
    }
    if (lkl_profile_enabled()) {
        const char *path = lkl_config_get("LKL_PROFILE_OUTPUT");
        profile_output = path == NULL ? stderr : fopen(path, "ab");
        if (profile_output == NULL) { perror("profile output"); return 1; }
        int error = lkl_profile_start(ctl_number, profile_output);
        if (error != 0) {
            fprintf(stderr, "native profiling: %s (requires a running core booted with --perf)\n", strerror(error));
            return 1;
        }
    }

    if (!strcmp(command, "state") || !strcmp(command, "init")) { if (argc != 2) usage(); return state(); }
    if (!strcmp(command, "status")) { if (argc != 2) usage(); return status(); }
    if (!strcmp(command, "boot")) return boot(argc - 2, argv + 2);
    if (!strcmp(command, "spawn")) return spawn_process(argc - 2, argv + 2);
    if (!strcmp(command, "wait")) return wait_process(argc - 2, argv + 2);
    if (!strcmp(command, "console")) return console_transfer(argc - 2, argv + 2);
    if (!strcmp(command, "bridge")) return bridge_cmd(argc - 2, argv + 2);
    if (!strcmp(command, "gpu")) return gpu_cmd(argc - 2, argv + 2);
    if (!strcmp(command, "input")) return input_cmd(argc - 2, argv + 2);
    if (!strcmp(command, "snd")) return snd_cmd(argc - 2, argv + 2);
    if (!strcmp(command, "balloon")) return balloon_cmd(argc - 2, argv + 2);
    if (!strcmp(command, "host")) return host_cmd(argc - 2, argv + 2);
    if (!strcmp(command, "host-fs") || !strcmp(command, "host-exec")) return hostfs_cmd(ctl_number, command, argc - 2, argv + 2);
    if (!strcmp(command, "rfb")) return lklctl_rfb(ctl_number, argc - 2, argv + 2);
    if (!strcmp(command, "logs")) return logs(argc - 2, argv + 2);
    if (!strcmp(command, "snapshot")) return snapshot(argc - 2, argv + 2);
    if (!strcmp(command, "trace")) return trace_dump(argc - 2, argv + 2);
    if (!strcmp(command, "test-vfs")) return test_vfs(argc - 2, argv + 2);
    if (!strcmp(command, "test-mm")) {
        if (argc != 2) usage();
        return test_mm();
    }
    if (!strcmp(command, "test-net")) {
        struct lkl_ctl_test_net_args a = { .size = sizeof(a) };
        if (argc != 2) usage();
        if (control(LKL_CTL_TEST_NET, &a, "test-net")) return 1;
        printf("{\"operation\":\"test-net\",\"checks\":%u,\"failures\":%u,\"first_fail_line\":%u,\"phase\":%u,\"init_err\":%u,\"fini_err\":%u,\"elapsed_ns\":%llu,\"bytes_echoed\":%llu,\"irq_raises\":%llu,\"fds_open_after\":%u}\n",
            a.checks, a.failures, a.first_fail_line, a.phase, a.init_err, a.fini_err,
            a.elapsed_ns, a.bytes_echoed, a.irq_raises, a.fds_open_after);
        return a.failures || a.init_err || a.fini_err || a.phase != 4 || a.fds_open_after;
    }
    if (!strcmp(command, "test-hostops")) {
        struct lkl_ctl_test_hostops_args a = { .size = sizeof(a) };
        if (argc == 3 && !strcmp(argv[2], "--no-dead")) a.flags = LKL_HOSTTEST_F_NO_DEAD;
        else if (argc != 2) usage();
        if (control(LKL_CTL_TEST_HOSTOPS, &a, "test-hostops")) return 1;
        printf("{\"operation\":\"test-hostops\",\"checks\":%u,\"failures\":%u,\"first_fail_line\":%u,\"phase\":%u,\"init_err\":%u,\"fini_err\":%u,\"elapsed_ns\":%llu,\"kthread_stack_bytes\":%llu,\"stack_high_water\":%llu,\"log_bytes\":%u}\n",
            a.checks, a.failures, a.first_fail_line, a.phase, a.init_err, a.fini_err,
            a.elapsed_ns, a.kthread_stack_bytes, a.stack_high_water, a.log_bytes);
        return a.failures || a.init_err || a.fini_err || a.phase != 10;
    }
    if (!strcmp(command, "halt")) {
        struct lkl_ctl_halt_args a = { .size = sizeof(a) };
        if (argc != 2) usage();
        return control(LKL_CTL_HALT, &a, "halt");
    }
    if (!strcmp(command, "reset")) {
        struct lkl_ctl_reset_args a = { .size = sizeof(a) };
        if (argc != 2) usage();
        return control(LKL_CTL_RESET, &a, "reset");
    }
    if (!strcmp(command, "test-unproject")) {
        struct lkl_ctl_test_unproject_args a = { .size = sizeof(a) };
        int rc;
        if (argc != 3) usage();
        a.linux_tgid = (lkl_u32)strtoul(argv[2], NULL, 10);
        rc = control(LKL_CTL_TEST_UNPROJECT, &a, "test-unproject");
        if (rc == 0) printf("{\"operation\":\"test-unproject\",\"linux_tgid\":%u,\"detached\":%u}\n", a.linux_tgid, a.out_detached);
        return rc;
    }
    if (!strcmp(command, "test-procfail")) {
        struct lkl_ctl_test_procfail_args a = { .size = sizeof(a) };
        int rc;
        if (argc != 4) usage();
        a.step = (lkl_u32)strtoul(argv[2], NULL, 10);
        a.count = (lkl_u32)strtoul(argv[3], NULL, 10);
        rc = control(LKL_CTL_TEST_PROCFAIL, &a, "test-procfail");
        if (rc == 0) {
            unsigned i;
            printf("{\"operation\":\"test-procfail\",\"step\":%u,\"count\":%u,\"was_left\":%u,\"hits\":[", a.step, a.count, a.out_left);
            for (i = 1; i < LKL_TEST_PROCFAIL_STEPS; i++) printf("%s%llu", i > 1 ? "," : "", (unsigned long long)a.out_hits[i]);
            printf("]}\n");
        }
        return rc;
    }
    if (!strcmp(command, "test-prof")) {            /* test-prof start | stop | dump: the lkl_prof event ring, one "tsc cpu ev who arg" line per record */
        static struct lkl_ctl_test_prof_args a;
        int rc;
        if (argc != 3) usage();
        memset(&a, 0, sizeof(a));
        a.size = sizeof(a);
        if (!strcmp(argv[2], "start") || !strcmp(argv[2], "stop")) {
            a.cmd = !strcmp(argv[2], "start") ? LKL_TEST_PROF_START : LKL_TEST_PROF_STOP;
            rc = control(LKL_CTL_TEST_PROF, &a, "test-prof");
            if (rc == 0) printf("{\"operation\":\"test-prof\",\"cmd\":\"%s\",\"total\":%llu,\"ring\":%u}\n", argv[2], (unsigned long long)a.out_total, a.out_ring);
            return rc;
        }
        if (!strcmp(argv[2], "dump")) {
            lkl_u32 first = 0, total;
            do {
                unsigned i;
                memset(&a, 0, sizeof(a));
                a.size = sizeof(a); a.cmd = LKL_TEST_PROF_READ; a.first = first; a.count = LKL_TEST_PROF_MAXREC;
                rc = control(LKL_CTL_TEST_PROF, &a, "test-prof");
                if (rc) return rc;
                total = a.out_total > a.out_ring ? a.out_ring : (lkl_u32)a.out_total;
                for (i = 0; i < a.out_n; i++)
                    printf("%llu %u %u %llx %llx\n", (unsigned long long)a.rec[i].tsc, a.rec[i].cpu, a.rec[i].ev, (unsigned long long)a.rec[i].who, (unsigned long long)a.rec[i].arg);
                first += a.out_n;
                if (a.out_n == 0) break;
            } while (first < total);
            printf("# total %llu ring %u\n", (unsigned long long)a.out_total, a.out_ring);
            return 0;
        }
        usage();
    }
    if (!strcmp(command, "test-lease")) {
        struct lkl_ctl_test_lease_args a = { .size = sizeof(a) };
        if (argc < 3 || argc > 5) usage();
        a.hold_ms = (lkl_u32)strtoul(argv[2], NULL, 10);
        if (argc >= 4) a.budget_ms = (lkl_u32)strtoul(argv[3], NULL, 10);
        if (argc == 5) a.spin_kind = (lkl_u32)strtoul(argv[4], NULL, 10);
        return control(LKL_CTL_TEST_LEASE, &a, "test-lease");
    }
    if (!strcmp(command, "test-stack")) {
        struct lkl_ctl_test_stack_args a = { .size = sizeof(a) };
        if (argc != 2) usage();
        if (control(LKL_CTL_TEST_STACK, &a, "test-stack")) return 1;
        printf("{\"operation\":\"test-stack\",\"high_water_bytes\":%llu,\"stack_bytes\":%llu,\"entry_high_water_bytes\":%llu,\"entry_stack_bytes\":%llu}\n",
            a.high_water_bytes, a.stack_bytes, a.entry_high_water_bytes, a.entry_stack_bytes);
        return !a.high_water_bytes || a.high_water_bytes > a.stack_bytes ||
            !a.entry_high_water_bytes || a.entry_high_water_bytes > a.entry_stack_bytes;
    }
    if (!strcmp(command, "test-fault")) {
        struct lkl_ctl_test_fault_args a = { .size = sizeof(a) };
        if (argc != 3) usage();
        if (!strcmp(argv[2], "bug")) a.kind = LKL_TEST_FAULT_BUG;
        else if (!strcmp(argv[2], "null")) a.kind = LKL_TEST_FAULT_NULL;
        else if (!strcmp(argv[2], "gp")) a.kind = LKL_TEST_FAULT_GP;
        else usage();
        int status = control(LKL_CTL_TEST_FAULT, &a, "test-fault");
        printf("{\"operation\":\"test-fault\",\"kind\":%u,\"dead_reason\":%llu}\n", a.kind, a.out_dead_reason);
        return status;
    }
    return 2;
}

int main(int argc, char **argv)
{
    int status = command_main(argc, argv);
    int error = lkl_profile_stop();
    if (error != 0) {
        fprintf(stderr, "native profiling: %s\n", strerror(error));
        status = 1;
    }
    if (profile_output != NULL && profile_output != stderr && fclose(profile_output))
        status = 1;
    return status;
}
