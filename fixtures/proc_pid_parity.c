/* procfs per-process parity fixture: every per-process handler that depends on the
 * mm (maps, smaps, smaps_rollup, pagemap, clear_refs, numa_maps, task tid views, mem, and the
 * cross-checked stat/statm/status/cmdline/environ/auxv) is exercised against a process
 * whose VMA layout and page residency this program constructs itself, and compared with the
 * semantics real Linux 6.x provides.  The expectations were validated on a real Linux kernel
 * (tests/proc_pid_parity_native.py runs this same binary there); the LKL guest must agree.
 *
 * Build: cc -O1 -static -Wall -Wextra -pthread fixtures/proc_pid_parity.c -o proc_pid_parity
 * Run:   PROC_PARITY_MARK=1 ./proc_pid_parity   (no arguments; any user; root also checks PFNs)
 * Output: GUESTCHK <name> PASS|FAIL <detail> ... GUESTCHK_DONE total=N fail=M
 *
 * Nothing is allocated or mapped while a measurement burst is being read: buffers are static
 * and touched up front so Rss/maps cannot move between the files that are compared.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <linux/capability.h>

#ifndef PR_SET_VMA
#define PR_SET_VMA 0x53564d41
#define PR_SET_VMA_ANON_NAME 0
#endif
#define PG 4096UL
#define MAXV 512

static int g_total, g_fail;
static char outbuf[1 << 16];

static void check(const char *name, int ok, const char *fmt, ...)
{
    g_total++;
    if (ok) {
        printf("GUESTCHK %s PASS\n", name);
        return;
    }
    g_fail++;
    printf("GUESTCHK %s FAIL ", name);
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
}

/* ---- static measurement buffers (touched up front) ---- */
static char mapsb[1 << 18], mapsb2[1 << 18], smapsb[1 << 21], rollb[1 << 13], statb[1 << 12],
    statmb[256], statusb[1 << 13], cmdb[1 << 12], envb[1 << 16], auxb[1 << 10], numab[1 << 18],
    scratch[1 << 14];

static long read_all(const char *path, char *buf, size_t cap)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -errno;
    size_t n = 0;
    for (;;) {
        ssize_t r = read(fd, buf + n, cap - 1 - n);
        if (r < 0) { int e = errno; close(fd); return -e; }
        if (!r) break;
        n += (size_t)r;
        if (n >= cap - 1) break;
    }
    close(fd);
    buf[n] = 0;
    return (long)n;
}

struct vma {
    unsigned long start, end, off, ino;
    unsigned dmaj, dmin;
    char perms[5];
    char *line;      /* NUL-terminated copy start inside the buffer (modified in place) */
    char *name;      /* NULL for anonymous */
    int namecol;
};

/* Splits buf into lines in place. Returns number of vmas parsed, -1 on a malformed line. */
static int parse_maps(char *buf, struct vma *v, int max, char *err, size_t errsz)
{
    int n = 0;
    char *p = buf;
    while (*p) {
        char *eol = strchr(p, '\n');
        if (!eol) { snprintf(err, errsz, "missing final newline"); return -1; }
        *eol = 0;
        if (n >= max) { snprintf(err, errsz, "too many vmas"); return -1; }
        struct vma *m = &v[n];
        int used = 0;
        char perms[8];
        if (sscanf(p, "%lx-%lx %7s %lx %x:%x %lu%n", &m->start, &m->end, perms, &m->off,
                   &m->dmaj, &m->dmin, &m->ino, &used) != 7 || strlen(perms) != 4 ||
            !strchr("r-", perms[0]) || !strchr("w-", perms[1]) || !strchr("x-", perms[2]) ||
            !strchr("sp", perms[3])) {
            snprintf(err, errsz, "bad maps line: %.120s", p);
            *eol = '\n';
            return -1;
        }
        memcpy(m->perms, perms, 5);
        m->line = p;
        char *q = p + used;
        m->name = NULL; m->namecol = 0;
        if (*q) {
            while (*q == ' ') q++;
            /* Linux ends an anonymous line with the one separator blank after the inode. */
            if (*q) {
                m->name = q;
                m->namecol = (int)(q - p);
            } else if (q - (p + used) != 1) {
                snprintf(err, errsz, "bad trailing blanks: %.120s", p);
                return -1;
            }
        }
        p = eol + 1;
        n++;
    }
    return n;
}

static struct vma *vma_at(struct vma *v, int n, unsigned long a)
{
    for (int i = 0; i < n; i++)
        if (a >= v[i].start && a < v[i].end) return &v[i];
    return NULL;
}

/* ---- smaps ---- */
static const char *const SKEYS[] = {
    "Size", "KernelPageSize", "MMUPageSize", "Rss", "Pss", "Pss_Dirty", "Pss_Anon", "Pss_File",
    "Pss_Shmem", "Shared_Clean", "Shared_Dirty", "Private_Clean", "Private_Dirty", "Referenced",
    "Anonymous", "KSM", "LazyFree", "AnonHugePages", "ShmemPmdMapped", "FilePmdMapped",
    "Shared_Hugetlb", "Private_Hugetlb", "Swap", "SwapPss", "Locked", "THPeligible",
    "ProtectionKey", "VmFlags", NULL };
/* Always present in every Linux 4.x-6.x smaps block. */
static const char *const SREQ[] = {
    "Size", "KernelPageSize", "MMUPageSize", "Rss", "Pss", "Shared_Clean", "Shared_Dirty",
    "Private_Clean", "Private_Dirty", "Referenced", "Anonymous", "AnonHugePages", "Swap",
    "SwapPss", "Locked", "THPeligible", "VmFlags", NULL };
static const char *const RKEYS[] = {
    "Rss", "Pss", "Pss_Dirty", "Pss_Anon", "Pss_File", "Pss_Shmem", "Shared_Clean",
    "Shared_Dirty", "Private_Clean", "Private_Dirty", "Referenced", "Anonymous", "KSM",
    "LazyFree", "AnonHugePages", "ShmemPmdMapped", "FilePmdMapped", "Shared_Hugetlb",
    "Private_Hugetlb", "Swap", "SwapPss", "Locked", NULL };
static const char *const RREQ[] = {
    "Rss", "Pss", "Shared_Clean", "Shared_Dirty", "Private_Clean", "Private_Dirty",
    "Referenced", "Anonymous", "AnonHugePages", "Swap", "SwapPss", "Locked", NULL };

struct sblock {
    char *header;
    long val[32];          /* indexed by position in SKEYS; -1 = absent */
    char *vmflags;
    int order_ok;
    char bad[160];
};
#define MAXS 600
static struct sblock sb[MAXS];

static int key_index(const char *const *keys, const char *k)
{
    for (int i = 0; keys[i]; i++) if (!strcmp(keys[i], k)) return i;
    return -1;
}
static long bval(struct sblock *b, const char *k) { int i = key_index(SKEYS, k); return i < 0 ? -1 : b->val[i]; }

static int is_header(const char *l)
{
    unsigned long a, b;
    char perms[8];
    return sscanf(l, "%lx-%lx %7s", &a, &b, perms) == 3 && strlen(perms) == 4 && strchr(l, ':') != NULL &&
           isxdigit((unsigned char)l[0]);
}

static int parse_smaps(char *buf, struct sblock *b, int max)
{
    int n = -1;
    char *p = buf;
    int lastkey = -1;
    while (*p) {
        char *eol = strchr(p, '\n');
        if (!eol) return -2;
        *eol = 0;
        if (is_header(p)) {
            if (++n >= max) return -3;
            memset(&b[n], 0, sizeof(b[n]));
            for (int i = 0; i < 32; i++) b[n].val[i] = -1;
            b[n].header = p; b[n].order_ok = 1; lastkey = -1;
        } else if (n >= 0) {
            char *c = strchr(p, ':');
            if (!c) return -4;
            *c = 0;
            int ki = key_index(SKEYS, p);
            if (ki < 0) { snprintf(b[n].bad, sizeof(b[n].bad), "unknown key %s", p); b[n].order_ok = 0; }
            else {
                if (ki <= lastkey && b[n].order_ok) { snprintf(b[n].bad, sizeof(b[n].bad), "key order at %s", p); b[n].order_ok = 0; }
                lastkey = ki;
                char *v = c + 1;
                while (*v == ' ') v++;
                if (!strcmp(p, "VmFlags")) b[n].vmflags = v;
                else if (!strcmp(p, "THPeligible")) b[n].val[ki] = strtol(v, NULL, 10);
                else {
                    char *end;
                    long x = strtol(v, &end, 10);
                    if (end == v || strcmp(end, " kB")) { snprintf(b[n].bad, sizeof(b[n].bad), "bad value %s: %s", p, v); b[n].order_ok = 0; }
                    b[n].val[ki] = x;
                }
            }
        }
        p = eol + 1;
    }
    return n + 1;
}

static long rkv(const char *buf, const char *key)
{
    size_t kl = strlen(key);
    for (const char *p = buf; *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : p + strlen(p))
        if (!strncmp(p, key, kl) && p[kl] == ':') return strtol(p + kl + 1, NULL, 10);
    return -1;
}

/* ---- helpers for the constructed layout ---- */
static void *island(size_t npages, int prot, int flags, int fd, off_t off)
{
    char *r = mmap(NULL, (npages + 2) * PG, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (r == MAP_FAILED) return NULL;
    void *in = mmap(r + PG, npages * PG, prot, flags | MAP_FIXED, fd, off);
    return in == MAP_FAILED ? NULL : in;
}

static pid_t gettid_(void) { return (pid_t)syscall(SYS_gettid); }
static int helper_pipe[2];
static volatile pid_t helper_tid;
static void *helper(void *arg)
{
    (void)arg;
    helper_tid = gettid_();
    char c;
    (void)!read(helper_pipe[0], &c, 1);
    return NULL;
}

static int have_cap_sys_admin(void)
{
    struct __user_cap_header_struct h = { _LINUX_CAPABILITY_VERSION_3, 0 };
    struct __user_cap_data_struct d[2] = {{0}};
    if (syscall(SYS_capget, &h, d)) return 0;
    return !!(d[0].effective & (1U << CAP_SYS_ADMIN));
}

static int config_has(const char *opt, int *known)
{
    static char cfg[1 << 16];
    static int loaded;
    if (!loaded) {
        loaded = 1;
        FILE *f = popen("zcat /proc/config.gz 2>/dev/null", "r");
        size_t n = 0;
        if (f) { n = fread(cfg, 1, sizeof(cfg) - 1, f); pclose(f); }
        cfg[n] = 0;
        if (!n) loaded = -1;
    }
    if (loaded < 0) { *known = 0; return 0; }
    *known = 1;
    char want[96];
    snprintf(want, sizeof(want), "\n%s=y\n", opt);
    char *s = cfg;
    return strstr(s, want + 1) == s || strstr(cfg, want) != NULL;
}

static long long kbof(const char *buf, const char *key) { return rkv(buf, key); }

int main(void)
{
    int rc;
    setvbuf(stdout, outbuf, _IOFBF, sizeof(outbuf));
    static struct vma vm[MAXV], vm2[MAXV], vmc[MAXV];
    char err[200];

    int soft_known, numa_known, softdirty = config_has("CONFIG_MEM_SOFT_DIRTY", &soft_known);
    int numa = config_has("CONFIG_NUMA", &numa_known);
    int admin = geteuid() == 0 && have_cap_sys_admin();

    /* ---- construct the layout ---- */
    char *A = island(8, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);   /* private anon */
    char *N = island(1, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);   /* named anon */
    char *S = island(2, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);    /* shared anon */
    char *C = island(1, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);   /* written before fork */
    char path[] = "/tmp/proc-pid-parity-XXXXXX";
    int tf = mkstemp(path);
    char *FP = NULL, *FS = NULL;
    if (tf >= 0) {
        unlink(path);
        char pagebuf[PG];
        memset(pagebuf, 'f', sizeof(pagebuf));
        for (int i = 0; i < 2; i++) (void)!write(tf, pagebuf, sizeof(pagebuf));
        FP = island(2, PROT_READ, MAP_PRIVATE, tf, 0);                                  /* private file RO */
        FS = island(2, PROT_READ | PROT_WRITE, MAP_SHARED, tf, 0);                      /* shared file RW */
    }
    check("layout", A && N && S && FP && FS, "A=%p N=%p S=%p FP=%p FS=%p", (void *)A, (void *)N, (void *)S, (void *)FP, (void *)FS);
    if (!(A && N && S && FP && FS)) { printf("GUESTCHK_DONE total=%d fail=%d\n", g_total, g_fail); fflush(stdout); return 1; }
    int named = prctl(PR_SET_VMA, PR_SET_VMA_ANON_NAME, (unsigned long)N, PG, (unsigned long)"proc-pid-parity") == 0;
    static char heapmark[1 << 14];
    (void)heapmark;
    void *brk0 = sbrk(0);
    (void)sbrk(4 * PG);
    ((volatile char *)brk0)[0] = 1;       /* [heap] exists and has one touched page */

    if (pipe(helper_pipe)) return 3;
    pthread_t th;
    if (pthread_create(&th, NULL, helper, NULL)) return 3;
    while (!helper_tid) usleep(1000);
    pid_t tid_main = gettid_(), tid_helper = helper_tid, pid = getpid();

    int cpipe[2];
    if (pipe(cpipe)) return 3;
    int rdy[2];
    if (pipe(rdy) || !C) return 3;
    C[0] = (char)0xc7;
    pid_t child = fork();
    if (!child) {
        char c = 'r';
        close(cpipe[1]); close(rdy[0]);
        (void)!write(rdy[1], &c, 1);
        (void)!read(cpipe[0], &c, 1);
        _exit(0);
    }
    close(cpipe[0]); close(rdy[1]);
    {
        /* Wait until the child sleeps in read(): its COW faults must be finished before any page
         * accounting is sampled, or Shared/Private classification races with the child. */
        char c, p[64];
        (void)!read(rdy[0], &c, 1);
        snprintf(p, sizeof(p), "/proc/%d/stat", child);
        for (int i = 0; i < 5000; i++) {
            long l = read_all(p, scratch, sizeof(scratch));
            char *rp = l > 0 ? strrchr(scratch, ')') : NULL;
            if (rp && rp[2] == 'S') break;
            usleep(1000);
        }
    }

    /* Pre-touch the buffers only now: pages dirtied before fork() are shared with the child, and
     * the kernel writing into them during the burst would COW them between two compared reads. */
    memset(mapsb, 1, sizeof(mapsb)); memset(mapsb2, 1, sizeof(mapsb2)); memset(smapsb, 1, sizeof(smapsb));
    memset(rollb, 1, sizeof(rollb)); memset(statb, 1, sizeof(statb)); memset(statmb, 1, sizeof(statmb));
    memset(statusb, 1, sizeof(statusb)); memset(cmdb, 1, sizeof(cmdb)); memset(envb, 1, sizeof(envb));
    memset(auxb, 1, sizeof(auxb)); memset(numab, 1, sizeof(numab)); memset(scratch, 1, sizeof(scratch));
    memset(sb, 0, sizeof(sb));
    memset(vm, 0, sizeof(vm)); memset(vm2, 0, sizeof(vm2)); memset(vmc, 0, sizeof(vmc));

    /* residency plan: A pages 0,2,4 written; S both written; FP page 0 read; FS page 1 written */
    for (int i = 0; i < 8; i += 2) if (i <= 4) A[i * PG] = (char)(0xa0 + i);
    N[0] = 'n';
    S[0] = 's'; S[PG] = 't';
    volatile char sink = FP[0];
    (void)sink;
    FS[PG] = 'w';
    ((volatile char *)A)[0] = (char)0xa0;

    /* ---- one measurement burst, no allocation ---- */
    long ln_maps = read_all("/proc/self/maps", mapsb, sizeof(mapsb));
    long ln_smaps = read_all("/proc/self/smaps", smapsb, sizeof(smapsb));
    long ln_roll = read_all("/proc/self/smaps_rollup", rollb, sizeof(rollb));
    long ln_stat = read_all("/proc/self/stat", statb, sizeof(statb));
    (void)ln_stat;
    long ln_statm = read_all("/proc/self/statm", statmb, sizeof(statmb));
    long ln_status = read_all("/proc/self/status", statusb, sizeof(statusb));
    long ln_cmd = read_all("/proc/self/cmdline", cmdb, sizeof(cmdb));
    long ln_env = read_all("/proc/self/environ", envb, sizeof(envb));
    long ln_aux = read_all("/proc/self/auxv", auxb, sizeof(auxb));

    /* ---- maps ---- */
    check("maps_read", ln_maps > 0, "rc=%ld", ln_maps);
    int nv = ln_maps > 0 ? parse_maps(mapsb, vm, MAXV, err, sizeof(err)) : -1;
    check("maps_format", nv > 0, "%s", nv > 0 ? "" : err);
    if (nv <= 0) goto summary;
    {
        int sorted = 1, aligned = 1, col = 0, colok = 1;
        for (int i = 0; i < nv; i++) {
            if (vm[i].start >= vm[i].end || (i && vm[i].start < vm[i - 1].end)) sorted = 0;
            if ((vm[i].start | vm[i].end) & (PG - 1)) aligned = 0;
            if (vm[i].name) { if (!col) col = vm[i].namecol; else if (col != vm[i].namecol) colok = 0; }
        }
        check("maps_sorted_nonoverlapping", sorted, "vma order broken");
        check("maps_page_aligned", aligned, "unaligned vma");
        check("maps_name_column", colok && (col == 0 || col >= 73), "col=%d", col);
        struct vma *stack = NULL, *heap = NULL, *vdso = NULL;
        for (int i = 0; i < nv; i++) {
            if (vm[i].name && !strcmp(vm[i].name, "[stack]")) stack = &vm[i];
            if (vm[i].name && !strcmp(vm[i].name, "[heap]")) heap = &vm[i];
            if (vm[i].name && !strcmp(vm[i].name, "[vdso]")) vdso = &vm[i];
        }
        int local;
        check("maps_stack", stack && (unsigned long)&local >= stack->start && (unsigned long)&local < stack->end &&
              !strcmp(stack->perms, "rw-p") && !stack->ino, "stack=%s", stack ? stack->line : "missing");
        check("maps_heap", heap && (unsigned long)brk0 >= heap->start && (unsigned long)brk0 < heap->end &&
              !strcmp(heap->perms, "rw-p"), "heap=%s", heap ? heap->line : "missing");
        check("maps_vdso", vdso != NULL, "no [vdso]");
        struct vma *a = vma_at(vm, nv, (unsigned long)A);
        check("maps_private_anon", a && a->start == (unsigned long)A && a->end == (unsigned long)A + 8 * PG &&
              !strcmp(a->perms, "rw-p") && !a->name && !a->ino && !a->dmaj && !a->dmin && !a->off, "%s", a ? a->line : "missing");
        struct vma *s = vma_at(vm, nv, (unsigned long)S);
        /* shared anonymous memory is shmem: perms rw-s, inode != 0 and "/dev/zero (deleted)" on 4.x-6.x */
        check("maps_shared_anon", s && s->start == (unsigned long)S && s->end == (unsigned long)S + 2 * PG &&
              !strcmp(s->perms, "rw-s") && s->name && !strcmp(s->name, "/dev/zero (deleted)"), "%s", s ? s->line : "missing");
        struct vma *nm = vma_at(vm, nv, (unsigned long)N);
        if (named)
            check("maps_anon_name", nm && nm->start == (unsigned long)N && nm->end == (unsigned long)N + PG &&
                  nm->name && !strcmp(nm->name, "[anon:proc-pid-parity]"), "%s", nm ? nm->line : "missing");
        struct vma *fp = vma_at(vm, nv, (unsigned long)FP), *fs = vma_at(vm, nv, (unsigned long)FS);
        check("maps_file_private", fp && fp->start == (unsigned long)FP && fp->end == (unsigned long)FP + 2 * PG &&
              !strcmp(fp->perms, "r--p") && fp->ino && fp->name && strstr(fp->name, "(deleted)") && fp->dmaj + fp->dmin,
              "%s", fp ? fp->line : "missing");
        check("maps_file_shared", fs && fs->start == (unsigned long)FS && fs->end == (unsigned long)FS + 2 * PG &&
              !strcmp(fs->perms, "rw-s") && fs->ino && fp && fs->ino == fp->ino && fs->dmaj == fp->dmaj &&
              fs->dmin == fp->dmin, "%s", fs ? fs->line : "missing");
        /* guards surround each island */
        struct vma *g1 = vma_at(vm, nv, (unsigned long)A - 1), *g2 = vma_at(vm, nv, (unsigned long)A + 8 * PG);
        check("maps_guard_pages", g1 && g2 && !strcmp(g1->perms, "---p") && !strcmp(g2->perms, "---p"), "guards");
        /* the executable's own text is named by path */
        struct vma *text = vma_at(vm, nv, (unsigned long)&main);
        check("maps_text", text && text->name && text->name[0] == '/' && text->perms[2] == 'x', "%s", text ? text->line : "missing");
    }

    /* ---- smaps ---- */
    check("smaps_read", ln_smaps > 0, "rc=%ld", ln_smaps);
    int ns = ln_smaps > 0 ? parse_smaps(smapsb, sb, MAXS) : -1;
    check("smaps_nonempty", ns > 0, "blocks=%d len=%ld", ns, ln_smaps);
    if (ns > 0) {
        check("smaps_block_count_matches_maps", ns == nv, "smaps=%d maps=%d", ns, nv);
        int same = ns == nv, keyok = 1, mand = 1, flagsok = 1, relok = 1, sizeok = 1;
        char why[200] = "";
        for (int i = 0; i < ns && i < nv; i++) {
            /* maps buffer lines were NUL-split in place; header text must match exactly */
            if (strcmp(sb[i].header, vm[i].line)) { same = 0; snprintf(why, sizeof(why), "block %d: [%s] vs [%s]", i, sb[i].header, vm[i].line); }
            if (!sb[i].order_ok) { keyok = 0; snprintf(why, sizeof(why), "block %d %s", i, sb[i].bad); }
            for (int k = 0; SREQ[k]; k++) {
                int ki = key_index(SKEYS, SREQ[k]);
                if (!strcmp(SREQ[k], "VmFlags") ? !sb[i].vmflags : sb[i].val[ki] < 0) { mand = 0; snprintf(why, sizeof(why), "block %d missing %s", i, SREQ[k]); }
            }
            long size = bval(&sb[i], "Size"), rss = bval(&sb[i], "Rss"), pss = bval(&sb[i], "Pss");
            if (size != (long)((vm[i].end - vm[i].start) >> 10)) { sizeok = 0; snprintf(why, sizeof(why), "block %d Size %ld", i, size); }
            if (rss < 0 || rss > size || pss > rss || bval(&sb[i], "Shared_Clean") + bval(&sb[i], "Shared_Dirty") +
                bval(&sb[i], "Private_Clean") + bval(&sb[i], "Private_Dirty") != rss ||
                bval(&sb[i], "Anonymous") > rss || bval(&sb[i], "Referenced") > rss || bval(&sb[i], "Locked") > rss ||
                bval(&sb[i], "KernelPageSize") != 4 || bval(&sb[i], "MMUPageSize") != 4) {
                relok = 0; snprintf(why, sizeof(why), "block %d %s inconsistent (rss=%ld pss=%ld)", i, sb[i].header, rss, pss);
            }
            if (sb[i].vmflags) {
                int rd = !!strstr(sb[i].vmflags, "rd"), wr = !!strstr(sb[i].vmflags, "wr"), ex = !!strstr(sb[i].vmflags, "ex"),
                    sh = !!strstr(sb[i].vmflags, "sh");
                const char *pm = vm[i].perms;
                /* hg/dd/ac etc. never contain these two-letter tokens at the start of a token boundary */
                char tmp[160];
                snprintf(tmp, sizeof(tmp), " %s", sb[i].vmflags);
                #define HAS(t) (strstr(tmp, " " t " ") || strstr(tmp, " " t "\0") || (strlen(tmp) >= 3 && !strcmp(tmp + strlen(tmp) - 3, " " t)))
                rd = HAS("rd") != 0; wr = HAS("wr") != 0; ex = HAS("ex") != 0; sh = HAS("sh") != 0;
                if (rd != (pm[0] == 'r') || wr != (pm[1] == 'w') || ex != (pm[2] == 'x') || sh != (pm[3] == 's')) {
                    flagsok = 0; snprintf(why, sizeof(why), "block %d perms %s vs VmFlags [%s]", i, pm, sb[i].vmflags);
                }
            } else flagsok = 0;
        }
        check("smaps_headers_match_maps", same, "%s", why);
        check("smaps_key_order", keyok, "%s", why);
        check("smaps_required_keys", mand, "%s", why);
        check("smaps_size_matches_range", sizeok, "%s", why);
        check("smaps_relations", relok, "%s", why);
        check("smaps_vmflags_match_perms", flagsok, "%s", why);
        if (same) {
            struct sblock *ba = NULL, *bn = NULL, *bs = NULL, *bfp = NULL, *bfs = NULL;
            for (int i = 0; i < ns; i++) {
                if (vm[i].start == (unsigned long)A) ba = &sb[i];
                if (vm[i].start == (unsigned long)N) bn = &sb[i];
                if (vm[i].start == (unsigned long)S) bs = &sb[i];
                if (vm[i].start == (unsigned long)FP) bfp = &sb[i];
                if (vm[i].start == (unsigned long)FS) bfs = &sb[i];
            }
            check("smaps_private_anon_residency", ba && bval(ba, "Size") == 32 && bval(ba, "Rss") == 12 &&
                  bval(ba, "Private_Dirty") == 12 && bval(ba, "Anonymous") == 12 && bval(ba, "Referenced") == 12 &&
                  bval(ba, "Pss") == 12, "Rss=%ld PD=%ld Anon=%ld Ref=%ld", ba ? bval(ba, "Rss") : -1,
                  ba ? bval(ba, "Private_Dirty") : -1, ba ? bval(ba, "Anonymous") : -1, ba ? bval(ba, "Referenced") : -1);
            if (named)
                check("smaps_named_anon", bn && bval(bn, "Rss") == 4 && bval(bn, "Anonymous") == 4 &&
                      strstr(bn->header, "[anon:proc-pid-parity]"), "%s", bn ? bn->header : "missing");
            check("smaps_shared_anon_residency", bs && bval(bs, "Rss") == 8 && bval(bs, "Anonymous") == 0 &&
                  bval(bs, "Shared_Clean") + bval(bs, "Shared_Dirty") + bval(bs, "Private_Clean") + bval(bs, "Private_Dirty") == 8,
                  "Rss=%ld Anon=%ld", bs ? bval(bs, "Rss") : -1, bs ? bval(bs, "Anonymous") : -1);
            check("smaps_private_file_residency", bfp && bval(bfp, "Size") == 8 && bval(bfp, "Rss") >= 4 && bval(bfp, "Rss") <= 8 &&
                  bval(bfp, "Anonymous") == 0,
                  "Rss=%ld Anon=%ld", bfp ? bval(bfp, "Rss") : -1, bfp ? bval(bfp, "Anonymous") : -1);
            check("smaps_shared_file_residency", bfs && bval(bfs, "Rss") == 4 && bval(bfs, "Anonymous") == 0 &&
                  bval(bfs, "Private_Dirty") + bval(bfs, "Shared_Dirty") == 4,
                  "Rss=%ld Anon=%ld dirty=%ld", bfs ? bval(bfs, "Rss") : -1, bfs ? bval(bfs, "Anonymous") : -1,
                  bfs ? bval(bfs, "Private_Dirty") + bval(bfs, "Shared_Dirty") : -1);
        }
        /* ---- smaps_rollup against the sum of smaps blocks ---- */
        check("smaps_rollup_read", ln_roll > 0, "rc=%ld", ln_roll);
        if (ln_roll > 0) {
            long sum[32] = {0};
            int have[32] = {0};
            for (int i = 0; i < ns; i++)
                for (int k = 0; RKEYS[k]; k++) {
                    int ki = key_index(SKEYS, RKEYS[k]);
                    if (ki >= 0 && sb[i].val[ki] >= 0) { sum[k] += sb[i].val[ki]; have[k] = 1; }
                }
            char hdr[160];
            snprintf(hdr, sizeof(hdr), "%08lx-%08lx ---p 00000000 00:00 0", vm[0].start, vm[nv - 1].end);
            check("smaps_rollup_header", !strncmp(rollb, hdr, strlen(hdr)) && strstr(strchr(rollb, '\n') ? rollb : "", "[rollup]"),
                  "%.100s", rollb);
            int allreq = 1, sums = 1;
            char why2[160] = "";
            for (int k = 0; RREQ[k]; k++) if (rkv(rollb, RREQ[k]) < 0) { allreq = 0; snprintf(why2, sizeof(why2), "missing %s", RREQ[k]); }
            for (int k = 0; RKEYS[k]; k++) {
                long rv = rkv(rollb, RKEYS[k]);
                if (rv < 0 || !have[k]) continue;
                long d = rv - sum[k];
                int tol = !strcmp(RKEYS[k], "Pss") || !strncmp(RKEYS[k], "Pss_", 4) ? nv : 0;
                if (d > tol || d < -tol) { sums = 0; snprintf(why2, sizeof(why2), "%s rollup=%ld sum=%ld", RKEYS[k], rv, sum[k]); }
            }
            check("smaps_rollup_required_keys", allreq, "%s", why2);
            check("smaps_rollup_equals_sum_of_smaps", sums, "%s", why2);
        }
    }

    /* ---- cross checks: statm, status, stat ---- */
    {
        long total = 0;
        for (int i = 0; i < nv; i++) if (strcmp(vm[i].name ? vm[i].name : "", "[vsyscall]")) total += (long)((vm[i].end - vm[i].start) / PG);
        long vsz, res, shr, text, lib, data, dt;
        int f = sscanf(statmb, "%ld %ld %ld %ld %ld %ld %ld", &vsz, &res, &shr, &text, &lib, &data, &dt);
        check("statm_format", ln_statm > 0 && f == 7 && lib == 0 && dt == 0, "rc=%ld f=%d [%.80s]", ln_statm, f, statmb);
        check("statm_size_equals_maps", f == 7 && vsz == total, "statm=%ld maps=%ld", vsz, total);
        long rrss = ln_roll > 0 ? rkv(rollb, "Rss") : -1;
        check("statm_resident_equals_rollup", f == 7 && rrss >= 0 && res * 4 == rrss, "statm=%ld*4 rollup=%ld", res, rrss);
        check("status_vm_matches_statm", ln_status > 0 && f == 7 && kbof(statusb, "VmSize") == vsz * 4 &&
              kbof(statusb, "VmRSS") == res * 4 && kbof(statusb, "VmRSS") ==
              kbof(statusb, "RssAnon") + kbof(statusb, "RssFile") + kbof(statusb, "RssShmem") &&
              kbof(statusb, "VmPeak") >= kbof(statusb, "VmSize") && kbof(statusb, "VmHWM") >= kbof(statusb, "VmRSS"),
              "VmSize=%lld VmRSS=%lld VmHWM=%lld", kbof(statusb, "VmSize"), kbof(statusb, "VmRSS"), kbof(statusb, "VmHWM"));
        check("status_vm_parts", ln_status > 0 && kbof(statusb, "VmExe") > 0 && kbof(statusb, "VmData") > 0 &&
              kbof(statusb, "VmStk") > 0 && kbof(statusb, "VmLib") >= 0, "VmExe=%lld VmData=%lld VmStk=%lld",
              kbof(statusb, "VmExe"), kbof(statusb, "VmData"), kbof(statusb, "VmStk"));
        check("status_rss_equals_rollup", rrss >= 0 && kbof(statusb, "VmRSS") == rrss, "status=%lld rollup=%ld", kbof(statusb, "VmRSS"), rrss);
        long thr = kbof(statusb, "Threads"), tgid = kbof(statusb, "Tgid"), spid = kbof(statusb, "Pid"), ppid = kbof(statusb, "PPid");
        check("status_identity", thr == 2 && tgid == pid && spid == pid && ppid == getppid(), "Threads=%ld Tgid=%ld Pid=%ld PPid=%ld", thr, tgid, spid, ppid);
        /* stat: pid (comm) state ppid ... vsize(23) rss(24) */
        char *rp = strrchr(statb, ')');
        unsigned long long vsize = 0; long rsspages = 0, nthreads = 0;
        char state = 0; int spid2 = 0, sppid = 0;
        unsigned long long startcode = 0, endcode = 0, startstack = 0;
        int okparse = 0;
        if (rp && sscanf(statb, "%d", &spid2) == 1) {
            okparse = sscanf(rp + 2,
                "%c %d %*d %*d %*d %*d %*u %*u %*u %*u %*u %*u %*u %*d %*d %*d %*d %ld %*d %*u %llu %ld %*u %llu %llu %llu",
                &state, &sppid, &nthreads, &vsize, &rsspages, &startcode, &endcode, &startstack) == 8;
        }
        check("stat_format", okparse && spid2 == pid && sppid == getppid() && strchr("RSDZTtIX", state) && nthreads == 2,
              "ok=%d pid=%d ppid=%d state=%c threads=%ld", okparse, spid2, sppid, state, nthreads);
        check("stat_vsize_rss_match_status", okparse && vsize == (unsigned long long)kbof(statusb, "VmSize") * 1024 &&
              /* stat's rss is an approximate percpu counter read; status/statm are exact sums */
              rsspages * 4 <= kbof(statusb, "VmRSS") + 4096 && rsspages * 4 + 4096 >= kbof(statusb, "VmRSS"),
              "vsize=%llu VmSize=%lld stat_rss=%ld pages VmRSS=%lld kB", vsize, kbof(statusb, "VmSize"), rsspages, kbof(statusb, "VmRSS"));
        struct vma *stk = NULL;
        for (int i = 0; i < nv; i++) if (vm[i].name && !strcmp(vm[i].name, "[stack]")) stk = &vm[i];
        struct vma *tx = vma_at(vm, nv, (unsigned long)startcode);
        check("stat_code_stack_addresses", okparse && tx && tx->perms[2] == 'x' && endcode >= startcode && stk &&
              startstack >= stk->start && startstack <= stk->end, "start_code=%llx end_code=%llx start_stack=%llx",
              startcode, endcode, startstack);
    }

    /* ---- cmdline / environ / auxv ---- */
    {
        extern char **environ;
        check("cmdline", ln_cmd > 0 && cmdb[ln_cmd - 1] == 0 && strlen(cmdb) > 0, "len=%ld", ln_cmd);
        int mark = 0;
        for (char *e = envb; ln_env > 0 && e < envb + ln_env; e += strlen(e) + 1)
            if (!strcmp(e, "PROC_PARITY_MARK=1")) mark = 1;
        check("environ_contains_initial_env", ln_env > 0 && mark, "len=%ld", ln_env);
        (void)environ;
        struct { unsigned long t, v; } *a = (void *)auxb;
        size_t na = ln_aux > 0 ? (size_t)ln_aux / 16 : 0;
        int term = 0, pagesz = 0, entry = 0, rnd = 0, phdr = 0, uid = 0, platform = 0;
        for (size_t i = 0; i < na; i++) {
            if (a[i].t == AT_NULL) { term = 1; break; }
            if (a[i].t == AT_PAGESZ) pagesz = a[i].v == getauxval(AT_PAGESZ);
            if (a[i].t == AT_ENTRY) entry = a[i].v == getauxval(AT_ENTRY);
            if (a[i].t == AT_RANDOM) rnd = a[i].v == getauxval(AT_RANDOM);
            if (a[i].t == AT_PHDR) phdr = a[i].v == getauxval(AT_PHDR);
            if (a[i].t == AT_UID) uid = a[i].v == (unsigned long)getuid();
            if (a[i].t == AT_PLATFORM) platform = a[i].v == getauxval(AT_PLATFORM);
        }
        check("auxv_matches_getauxval", ln_aux > 0 && ln_aux % 16 == 0 && term && pagesz && entry && rnd && phdr && uid && platform,
              "len=%ld term=%d pagesz=%d entry=%d random=%d phdr=%d uid=%d platform=%d", ln_aux, term, pagesz, entry, rnd, phdr, uid, platform);
    }

    /* ---- task/<tid>/maps and smaps identical to the process view ---- */
    {
        char p[96];
        int ok = 1;
        long n2 = read_all("/proc/self/maps", mapsb2, sizeof(mapsb2));
        long same_len = n2;
        (void)same_len;
        snprintf(p, sizeof(p), "/proc/self/task/%d/maps", tid_main);
        static char tmaps[1 << 18];
        long t1 = read_all(p, tmaps, sizeof(tmaps));
        char tmsg[160] = "";
        if (t1 < 0 || t1 != n2 || memcmp(tmaps, mapsb2, (size_t)n2)) { ok = 0; snprintf(tmsg, sizeof(tmsg), "main tid maps rc=%ld vs %ld", t1, n2); }
        snprintf(p, sizeof(p), "/proc/self/task/%d/maps", tid_helper);
        t1 = read_all(p, tmaps, sizeof(tmaps));
        if (t1 < 0 || t1 != n2 || memcmp(tmaps, mapsb2, (size_t)n2)) { ok = 0; snprintf(tmsg, sizeof(tmsg), "helper tid maps rc=%ld vs %ld", t1, n2); }
        check("task_tid_maps_equal_process_maps", ok, "%s", tmsg);
        snprintf(p, sizeof(p), "/proc/%d/task/%d/smaps", pid, tid_helper);
        t1 = read_all(p, tmaps, sizeof(tmaps));
        check("task_tid_smaps_nonempty", t1 > 0 && is_header(tmaps), "rc=%ld", t1);
        snprintf(p, sizeof(p), "/proc/%d/task/%d/smaps_rollup", pid, tid_helper);
        t1 = read_all(p, tmaps, sizeof(tmaps));
        check("task_tid_smaps_rollup", t1 > 0 && rkv(tmaps, "Rss") > 0, "rc=%ld", t1);
        DIR *d = opendir("/proc/self/task");
        int seen_main = 0, seen_helper = 0;
        for (struct dirent *e; d && (e = readdir(d));) {
            if (atoi(e->d_name) == tid_main) seen_main = 1;
            if (atoi(e->d_name) == tid_helper) seen_helper = 1;
        }
        if (d) closedir(d);
        check("task_listing", seen_main && seen_helper, "main=%d helper=%d", seen_main, seen_helper);
        /* the main thread's stack is named [stack]; the other thread's stack is an ordinary mapping */
    }

    /* ---- pagemap ---- */
    int pmfd = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
    check("pagemap_open", pmfd >= 0, "errno=%d", errno);
    if (pmfd >= 0) {
        uint64_t e[8], efp[2], efs[2];
        int okread = 1;
        for (int i = 0; i < 8; i++)
            if (pread(pmfd, &e[i], 8, (off_t)(((unsigned long)A / PG + (unsigned)i) * 8)) != 8) okread = 0;
        check("pagemap_read_entries", okread, "errno=%d", errno);
        int present = 1, absent = 1, excl = 1, resv = 1;
        for (int i = 0; i < 8; i++) {
            int want = i == 0 || i == 2 || i == 4;
            if (!!(e[i] >> 63 & 1) != want) { if (want) present = 0; else absent = 0; }
            if (want && !(e[i] >> 56 & 1)) excl = 0;                /* exclusively mapped */
            if (e[i] >> 62 & 1 || e[i] >> 61 & 1) present = 0;      /* not swapped, not file/shared anon */
            if (e[i] >> 57 & 0xf) resv = 0;                         /* reserved bits 57-60 */
        }
        check("pagemap_present_bits", present, "A pagemap = %llx %llx %llx %llx %llx", (unsigned long long)e[0], (unsigned long long)e[1],
              (unsigned long long)e[2], (unsigned long long)e[3], (unsigned long long)e[4]);
        check("pagemap_untouched_absent", absent, "entry=%llx", (unsigned long long)e[1]);
        check("pagemap_exclusive_bit", excl, "entry=%llx", (unsigned long long)e[0]);
        check("pagemap_reserved_bits", resv, "entry=%llx", (unsigned long long)e[0]);
        uint64_t pfn0 = e[0] & ((1ULL << 55) - 1), pfn2 = e[2] & ((1ULL << 55) - 1), pfn4 = e[4] & ((1ULL << 55) - 1);
        if (admin)
            check("pagemap_pfn_privileged", pfn0 && pfn2 && pfn4 && pfn0 != pfn2 && pfn2 != pfn4 && pfn0 != pfn4, "%llx %llx %llx",
                  (unsigned long long)pfn0, (unsigned long long)pfn2, (unsigned long long)pfn4);
        else
            check("pagemap_pfn_hidden_unprivileged", !pfn0 && !pfn2 && !pfn4, "%llx %llx %llx", (unsigned long long)pfn0,
                  (unsigned long long)pfn2, (unsigned long long)pfn4);
        if (pread(pmfd, efp, 16, (off_t)(((unsigned long)FP / PG) * 8)) != 16) efp[0] = efp[1] = 0;
        if (pread(pmfd, efs, 16, (off_t)(((unsigned long)FS / PG) * 8)) != 16) efs[0] = efs[1] = 0;
        check("pagemap_file_pages", (efp[0] >> 63 & 1) && (efp[0] >> 61 & 1) && !(efp[0] >> 62 & 1) &&
              (efs[1] >> 63 & 1) && (efs[1] >> 61 & 1), "FP=%llx,%llx FS=%llx,%llx", (unsigned long long)efp[0],
              (unsigned long long)efp[1], (unsigned long long)efs[0], (unsigned long long)efs[1]);
        uint64_t un;
        ssize_t r = pread(pmfd, &un, 8, 0x1000 / PG * 8);
        check("pagemap_unmapped_is_zero_entry", r == 8 && !un, "r=%zd entry=%llx", r, (unsigned long long)un);
        errno = 0;
        r = pread(pmfd, scratch, 7, (off_t)(((unsigned long)A / PG) * 8));
        check("pagemap_unaligned_count_einval", r < 0 && errno == EINVAL, "r=%zd errno=%d", r, errno);
        errno = 0;
        r = pread(pmfd, scratch, 8, (off_t)(((unsigned long)A / PG) * 8 + 4));
        check("pagemap_unaligned_offset_einval", r < 0 && errno == EINVAL, "r=%zd errno=%d", r, errno);
        close(pmfd);
    }

    /* ---- clear_refs: referenced (1), soft-dirty (4), hiwater (5), invalid ---- */
    {
        int fd = open("/proc/self/clear_refs", O_WRONLY | O_CLOEXEC);
        check("clear_refs_open", fd >= 0, "errno=%d", errno);
        if (fd >= 0) {
            long ref_before = -1, ref_after = -1, ref_touch = -1;
            struct vma *av = vma_at(vm, nv, (unsigned long)A);
            (void)av;
            /* Referenced of A as seen by smaps; re-read the whole smaps (static buffer) each time. */
            #define A_REF(out) do { static struct sblock tb[MAXS]; static char tbuf[1 << 21]; \
                long l = read_all("/proc/self/smaps", tbuf, sizeof(tbuf)); out = -1; \
                int n = l > 0 ? parse_smaps(tbuf, tb, MAXS) : 0; \
                for (int i = 0; i < n; i++) { unsigned long s0 = strtoul(tb[i].header, NULL, 16); \
                    if (s0 == (unsigned long)A) out = bval(&tb[i], "Referenced"); } } while (0)
            A_REF(ref_before);
            errno = 0;
            check("clear_refs_write_referenced", write(fd, "1", 1) == 1, "errno=%d", errno);
            A_REF(ref_after);
            /* x86 clears the Accessed bit without a TLB flush, so whether the next touch re-sets it is
             * not deterministic on real Linux; only "touching never raises Referenced above Rss" holds. */
            ((volatile char *)A)[0]++;
            A_REF(ref_touch);
            check("clear_refs_clears_referenced", ref_before == 12 && ref_after == 0, "before=%ld after=%ld", ref_before, ref_after);
            check("clear_refs_touch_keeps_referenced_bounded", ref_touch >= 0 && ref_touch <= 12, "after_touch=%ld", ref_touch);
            errno = 0;
            check("clear_refs_invalid_value", write(fd, "9", 1) == -1 && errno == EINVAL, "errno=%d", errno);
            errno = 0;
            check("clear_refs_garbage_value", write(fd, "abc", 3) == -1 && errno == EINVAL, "errno=%d", errno);
            /* soft-dirty */
            int pm = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
            uint64_t sd0 = 0, sd1 = 0, sd2 = 0;
            (void)!pread(pm, &sd0, 8, (off_t)(((unsigned long)A / PG + 2) * 8));
            errno = 0;
            int wr4 = write(fd, "4", 1) == 1;
            (void)!pread(pm, &sd1, 8, (off_t)(((unsigned long)A / PG + 2) * 8));
            ((volatile char *)A)[2 * PG]++;
            (void)!pread(pm, &sd2, 8, (off_t)(((unsigned long)A / PG + 2) * 8));
            close(pm);
            if (soft_known && softdirty)
                check("clear_refs_soft_dirty", wr4 && (sd0 >> 55 & 1) && !(sd1 >> 55 & 1) && (sd2 >> 55 & 1),
                      "wr=%d bit55: initial=%llu cleared=%llu rewritten=%llu", wr4, (unsigned long long)(sd0 >> 55 & 1),
                      (unsigned long long)(sd1 >> 55 & 1), (unsigned long long)(sd2 >> 55 & 1));
            else
                check("clear_refs_soft_dirty_disabled", wr4 && !(sd0 >> 55 & 1) && !(sd1 >> 55 & 1) && !(sd2 >> 55 & 1),
                      "wr=%d bits=%llu/%llu/%llu known=%d", wr4, (unsigned long long)(sd0 >> 55 & 1), (unsigned long long)(sd1 >> 55 & 1),
                      (unsigned long long)(sd2 >> 55 & 1), soft_known);
            /* peak RSS reset: allocate 4 MiB, touch it, release it, then reset the high-water mark */
            char *big = mmap(NULL, 4UL << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            for (unsigned long i = 0; big != MAP_FAILED && i < (4UL << 20); i += PG) big[i] = 1;
            if (big != MAP_FAILED) munmap(big, 4UL << 20);
            (void)read_all("/proc/self/status", statusb, sizeof(statusb));
            long long hwm0 = kbof(statusb, "VmHWM"), rss0 = kbof(statusb, "VmRSS");
            int wr5 = write(fd, "5", 1) == 1;
            (void)read_all("/proc/self/status", statusb, sizeof(statusb));
            long long hwm1 = kbof(statusb, "VmHWM"), rss1 = kbof(statusb, "VmRSS");
            check("clear_refs_hiwater_reset", wr5 && hwm0 >= rss0 + 2048 && hwm1 < hwm0 && hwm1 >= rss1 &&
                  hwm1 <= rss1 + 512, "hwm %lld->%lld rss %lld->%lld wr=%d", hwm0, hwm1, rss0, rss1, wr5);
            close(fd);
        }
    }

    /* ---- /proc/<pid>/mem ---- */
    {
        int fd = open("/proc/self/mem", O_RDWR | O_CLOEXEC);
        check("mem_open", fd >= 0, "errno=%d", errno);
        if (fd >= 0) {
            unsigned char b[8];
            A[4 * PG] = (char)0x5c;
            check("mem_read_private_anon", pread(fd, b, 1, (off_t)(unsigned long)(A + 4 * PG)) == 1 && b[0] == 0x5c, "got=%02x", b[0]);
            memset(b, 0xee, sizeof(b));
            check("mem_read_untouched_page_is_zero", pread(fd, b, 8, (off_t)(unsigned long)(A + 5 * PG)) == 8 && !b[0] && !b[7], "got=%02x", b[0]);
            unsigned char w[4] = { 1, 2, 3, 4 };
            check("mem_write_visible_to_process", pwrite(fd, w, 4, (off_t)(unsigned long)(A + 6 * PG + 8)) == 4 &&
                  A[6 * PG + 8] == 1 && A[6 * PG + 11] == 4, "A=%d", A[6 * PG + 8]);
            /* FOLL_FORCE: write through /proc/pid/mem into a read-only private file mapping copies on write */
            unsigned char fwb[1] = { 'X' };
            ssize_t fw = pwrite(fd, fwb, 1, (off_t)(unsigned long)(FP + 3));
            char filebyte = 0;
            (void)!pread(tf, &filebyte, 1, 3);
            check("mem_force_write_cow_private_file", fw == 1 && FP[3] == 'X' && filebyte == 'f', "w=%zd map=%c file=%c", fw, FP[3], filebyte);
            /* a read spanning a mapped page and a hole returns the mapped part, then EIO */
            char *H = mmap(NULL, 3 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            ssize_t rr = -2;
            if (H != MAP_FAILED) {
                H[0] = 1;
                munmap(H + PG, PG);
                rr = pread(fd, scratch, 3 * PG, (off_t)(unsigned long)H);
                munmap(H, PG); munmap(H + 2 * PG, PG);
            }
            check("mem_read_stops_at_hole", rr == (ssize_t)PG, "rr=%zd", rr);
            errno = 0;
            rr = pread(fd, scratch, 16, 0x1000);
            check("mem_read_unmapped_eio", rr == -1 && errno == EIO, "rr=%zd errno=%d", rr, errno);
            /* shared mappings: write is visible in the backing file */
            fw = pwrite(fd, "Z", 1, (off_t)(unsigned long)(FS + 8));
            char zb = 0;
            (void)!pread(tf, &zb, 1, 8);
            check("mem_write_shared_file_hits_file", fw == 1 && FS[8] == 'Z' && zb == 'Z', "fw=%zd file=%c", fw, zb ? zb : '0');
            /* PROT_NONE guard: Linux FOLL_FORCE rules apply; record what real Linux does */
            errno = 0;
            rr = pread(fd, scratch, 8, (off_t)(unsigned long)(A - PG));
            int guard_read_ok = rr == 8 || (rr == -1 && errno == EIO);
            check("mem_read_prot_none_defined", guard_read_ok, "rr=%zd errno=%d", rr, errno);
            close(fd);
        }
    }

    /* ---- another process: read the child's procfs from the parent ---- */
    {
        char p[96];
        snprintf(p, sizeof(p), "/proc/%d/maps", child);
        long l = read_all(p, mapsb2, sizeof(mapsb2));
        int ncv = l > 0 ? parse_maps(mapsb2, vmc, MAXV, err, sizeof(err)) : -1;
        long l2 = read_all("/proc/self/maps", mapsb, sizeof(mapsb));
        int npv = l2 > 0 ? parse_maps(mapsb, vm2, MAXV, err, sizeof(err)) : -1;
        int same = ncv == npv && ncv > 0;
        char msg[200] = "";
        for (int i = 0; same && i < ncv; i++)
            if (strcmp(vmc[i].line, vm2[i].line)) { same = 0; snprintf(msg, sizeof(msg), "[%s] vs [%s]", vmc[i].line, vm2[i].line); }
        check("child_maps_equal_parent_after_fork", same, "ncv=%d npv=%d %s", ncv, npv, msg);
        snprintf(p, sizeof(p), "/proc/%d/smaps", child);
        static char csm[1 << 21];
        static struct sblock cb[MAXS];
        l = read_all(p, csm, sizeof(csm));
        int nc = l > 0 ? parse_smaps(csm, cb, MAXS) : -1;
        int hdr = nc == ncv && nc > 0;
        for (int i = 0; hdr && i < nc; i++) if (strcmp(cb[i].header, vmc[i].line)) hdr = 0;
        check("child_smaps_headers_match_child_maps", hdr, "nc=%d ncv=%d", nc, ncv);
        snprintf(p, sizeof(p), "/proc/%d/smaps_rollup", child);
        l = read_all(p, scratch, sizeof(scratch));
        check("child_smaps_rollup", l > 0 && rkv(scratch, "Rss") > 0, "rc=%ld", l);
        snprintf(p, sizeof(p), "/proc/%d/mem", child);
        int cfd = open(p, O_RDONLY | O_CLOEXEC);
        unsigned char got = 0;
        errno = 0;
        ssize_t cr = cfd >= 0 ? pread(cfd, &got, 1, (off_t)(unsigned long)C) : -1;
        int cm = cr == 1 && got == 0xc7;
        check("child_mem_read_sees_forked_page", cm, "open=%d cr=%zd got=%02x errno=%d", cfd, cr, got, errno);
        if (cfd >= 0) close(cfd);
        /* a write in the parent after the fork must not appear in the child's copy (COW) */
        C[0] = (char)0x77;
        cfd = open(p, O_RDONLY | O_CLOEXEC);
        got = 0;
        cr = cfd >= 0 ? pread(cfd, &got, 1, (off_t)(unsigned long)C) : -1;
        int cm2 = cr == 1 && got == 0xc7;
        check("child_mem_cow_isolated", cm2, "got=%02x", got);
        if (cfd >= 0) close(cfd);
        snprintf(p, sizeof(p), "/proc/%d/stat", child);
        l = read_all(p, statb, sizeof(statb));
        check("child_stat", l > 0 && atoi(statb) == child, "rc=%ld", l);
    }

    /* ---- numa_maps ---- */
    {
        long l = read_all("/proc/self/numa_maps", numab, sizeof(numab));
        if (numa_known && !numa)
            check("numa_maps_absent_without_config_numa", l == -ENOENT, "rc=%ld", l);
        else if (l == -ENOENT)
            check("numa_maps_present_with_numa", !numa_known, "ENOENT with CONFIG_NUMA=y");
        else {
            int lines = 0, bad = 0;
            for (char *p = numab; *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : p + strlen(p)) {
                lines++;
                unsigned long a;
                char pol[64];
                if (sscanf(p, "%lx %63s", &a, pol) != 2) bad++;
            }
            check("numa_maps_format", l > 0 && lines && !bad, "rc=%ld lines=%d bad=%d", l, lines, bad);
        }
    }

summary:
    close(cpipe[1]);
    close(helper_pipe[1]);
    pthread_join(th, NULL);
    waitpid(child, NULL, 0);
    printf("GUESTCHK_DONE total=%d fail=%d\n", g_total, g_fail);
    fflush(stdout);
    rc = g_fail ? 1 : 0;
    return rc;
}
