/*
 * The release module loader, whole, against a simulated PS5 kernel: tests/ps5_loader_launch_host.py builds the staged loader sources with their `syscall` instructions calling
 * sim_syscall_entry below, and this file is everything around them.  Kernel memory is real page tables over a shared mapping, so a loader process that is killed leaves behind exactly
 * what it wrote, and the next one finds it.  The loader's own small kernel routines (malloc, free, page-table writes, TLB flushes, the 500/504 routers) are recognised by their machine code
 * and carried out; everything else the kernel would not survive ends the test: int3 landings, a jump to a page that is not executable, a write to a read-only page, an image that is
 * overwritten while its core still runs, freed memory that is still code.
 */
#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>
#include <sys/cpuset.h>
#include <ps5/kernel.h>
#include "firmware_profile1060.h"
#include "kdlsym.h"
#include "paging.h"
#include "phase2_router1060.h"
#include "phase3_module1060.h"
#include "util.h"

#define TEXT UINT64_C(0xffffffff9bc50000)
#define DATA (TEXT + 0xcc0000)
const intptr_t KERNEL_ADDRESS_TEXT_BASE = (intptr_t)TEXT, KERNEL_ADDRESS_DATA_BASE = (intptr_t)DATA;
#define ALLPROC (TEXT + 0x3425d70)
const intptr_t KERNEL_ADDRESS_ALLPROC = (intptr_t)ALLPROC;
#define DMAP UINT64_C(0xffffaa6500000000)
#define HEAP UINT64_C(0xffffff8010000000)
#define PHYS_BYTES (768UL << 20)
#define P FW1060_PAGE_PRESENT
#define W FW1060_PAGE_WRITABLE
#define NX FW1060_PAGE_NX
#define STUCK 0x7fffffffu
#define FINI 3u
#define FINI_RESULT UINT64_C(0x0301060a1f)
#define MODULE_OFFSET 0x600ULL

/* The simulated core's image (tests/ps5_loader_launch_host.py builds the blobs). */
#define CORE_ID 0x1000ULL        /* the ID set it was built with */
#define CORE_STYLE 0x1020ULL     /* 0 = up to v0.1.72-pf210: FINI wants a table of its own ID set; 1 = later cores */
#define CORE_DATA 0x1028ULL      /* where its writable data starts */
#define D_BOOTED 0ULL
#define D_STEP 4ULL
#define D_SEALED 8ULL
#define D_TABLE 0x2008ULL

typedef struct { uint64_t rax, rdi, rsi, rdx, r10, r8, r9, cf; } regs_t;
typedef struct { uint64_t va, size, owner; int live; } alloc_t;
static struct sim {
  uint64_t phys_next, heap_next, pml4, pmap, proc0, clock;
  struct { int pid; uint64_t proc; } procs[64];
  alloc_t allocs[512];
  unsigned nallocs;
  uint64_t live[8];              /* images whose core has started and not been stopped */
  unsigned busy, vector_stuck;   /* FINI answers EBUSY this many times */
  int core_error;                /* the next stage calls fail */
  char panic[256];
} *S;
static uint8_t *phys;
static const uint8_t *golden;
static size_t golden_size;
static uint64_t cur_proc;
int sim_pid;

__attribute__((noreturn, format(printf, 1, 2))) static void die(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  if (!S->panic[0])
    vsnprintf(S->panic, sizeof(S->panic), fmt, ap);
  va_end(ap);
  _exit(99);
}

#define F(id) ps5_fw_table_scalar(golden, PS5_FW_##id)

/* ---- memory ---- */
static uint64_t frame(void)
{
  const uint64_t pa = S->phys_next;
  S->phys_next += 0x1000;
  assert(S->phys_next <= PHYS_BYTES);
  return pa;
}
static uint64_t *entry(uint64_t table, unsigned shift, uint64_t va) { return (uint64_t *)(phys + table) + ((va >> shift) & 0x1ff); }
static uint64_t *pte(uint64_t va, int make)
{
  uint64_t table = S->pml4;
  for (unsigned shift = 39; shift > 12; shift -= 9) {
    uint64_t *e = entry(table, shift, va);
    if (!(*e & P)) {
      if (!make)
        return NULL;
      *e = frame() | P | W;
    }
    table = *e & 0x000ffffffffff000ULL;
  }
  return entry(table, 12, va);
}
static void map(uint64_t va, uint64_t bytes, uint64_t flags)
{
  for (uint64_t at = 0; at < bytes; at += 0x1000)
    *pte(va + at, 1) = frame() | P | flags;
}
static uint8_t *access_va(uint64_t va, int write)
{
  uint64_t *e;
  if (va >= DMAP && va < DMAP + PHYS_BYTES)
    return phys + (va - DMAP);
  e = va >= UINT64_C(0xffff800000000000) ? pte(va, 0) : NULL;
  if (!e || !(*e & P))
    return NULL;
  if (write && !(*e & W))
    die("write to read-only kernel page %llx", (unsigned long long)va);
  return phys + (*e & 0x000ffffffffff000ULL) + (va & 0xfff);
}
static int copy(uint64_t va, void *buffer, size_t n, int write)
{
  uint8_t *b = buffer;
  while (n) {
    size_t part = 0x1000 - (va & 0xfff);
    uint8_t *at = access_va(va, write);
    if (part > n)
      part = n;
    if (!at)
      return -1;
    if (write)
      memcpy(at, b, part);
    else
      memcpy(b, at, part);
    va += part; b += part; n -= part;
  }
  return 0;
}
static uint64_t rd(uint64_t va) { uint64_t v = 0; if (copy(va, &v, 8, 0)) die("read of unmapped %llx", (unsigned long long)va); return v; }
static uint32_t rd32(uint64_t va) { uint32_t v = 0; if (copy(va, &v, 4, 0)) die("read of unmapped %llx", (unsigned long long)va); return v; }
static void wr(uint64_t va, uint64_t v) { if (copy(va, &v, 8, 1)) die("write to unmapped %llx", (unsigned long long)va); }
static void wr32(uint64_t va, uint32_t v) { if (copy(va, &v, 4, 1)) die("write to unmapped %llx", (unsigned long long)va); }
int32_t kernel_copyout(intptr_t source, void *destination, size_t count) { return copy((uint64_t)source, destination, count, 0); }
int32_t kernel_copyin(const void *source, intptr_t destination, size_t count)
{
  const uint64_t to = (uint64_t)destination;
  for (unsigned i = 0; i < 8; ++i)
    if (S->live[i] && to + count > S->live[i] && to < S->live[i] + SIM_IMAGE)
      die("image %llx is overwritten while its core runs", (unsigned long long)S->live[i]);
  return copy(to, (void *)(uintptr_t)source, count, 1);
}
static uint64_t kalloc(uint64_t size, uint64_t owner)
{
  const uint64_t va = S->heap_next, bytes = (size + 0xfff) & ~0xfffULL;
  assert(S->nallocs < 512);
  map(va, bytes, W | NX);
  S->heap_next += bytes + 0x1000;
  S->allocs[S->nallocs++] = (alloc_t){va, bytes, owner, 1};
  return va;
}
static void kfree(uint64_t va)
{
  for (unsigned i = 0; i < S->nallocs; ++i)
    if (S->allocs[i].va == va && S->allocs[i].live) {
      for (uint64_t at = 0; at < S->allocs[i].size; at += 0x1000) {
        uint64_t *e = pte(va + at, 0);
        if (!S->allocs[i].owner && (!(*e & W) || !(*e & NX)))
          die("freed page %llx still has code permissions", (unsigned long long)(va + at));
        *e = 0;
      }
      S->allocs[i].live = 0;
      for (unsigned k = 0; k < 8; ++k)
        if (S->live[k] >= va && S->live[k] < va + S->allocs[i].size)
          die("the memory of a running core is freed");
      return;
    }
  die("free of %llx", (unsigned long long)va);
}

/* ---- processes ---- */
static uint64_t proc_new(int pid)
{
  const uint64_t proc = kalloc(0x2000, 1);
  unsigned i = 0;
  while (S->procs[i].proc) ++i;
  assert(i < 64);
  S->procs[i].pid = pid;
  S->procs[i].proc = proc;
  wr(proc, rd(ALLPROC));
  wr(proc + F(KABI_OFFSET_PROC_P_SYSENT), TEXT + F(LOADER_PROFILE_SYSENTVEC_OFFSET));
  wr(ALLPROC, proc);
  return proc;
}
static void proc_gone(int pid)
{
  for (unsigned i = 0; i < 64; ++i)
    if (S->procs[i].proc && S->procs[i].pid == pid) {
      const uint64_t proc = S->procs[i].proc;
      uint64_t at = ALLPROC;
      while (rd(at) != proc) at = rd(at);
      wr(at, rd(proc));
      S->procs[i].proc = 0;
    }
  for (unsigned i = 0; i < S->nallocs; ++i)             /* its pipes */
    if (S->allocs[i].live && S->allocs[i].owner == (uint64_t)pid)
      kfree(S->allocs[i].va);
}
intptr_t kernel_get_proc(pid_t pid)
{
  for (unsigned i = 0; i < 64; ++i)
    if (S->procs[i].proc && S->procs[i].pid == pid)
      return (intptr_t)S->procs[i].proc;
  return 0;
}
intptr_t kernel_get_proc_file(pid_t pid, int fd)
{
  const uint64_t file = kalloc(0x1000, (uint64_t)getpid());
  (void)pid; (void)fd;
  wr(file + F(LOADER_PROFILE_PIPE_FILE_BUFFER), kalloc(0x10000, (uint64_t)getpid()));
  wr32(file + F(LOADER_PROFILE_PIPE_BUFFER_CAPACITY), 0x10000);
  return (intptr_t)file;
}

/* ---- code ---- */
static uint64_t executable(uint64_t va, const char *what)
{
  uint64_t *e = pte(va, 0);
  if (!e || !(*e & P))
    die("%s jumps to unmapped %llx", what, (unsigned long long)va);
  if (*e & NX)
    die("%s jumps to %llx, which is not executable", what, (unsigned long long)va);
  return va;
}
static uint64_t landing(uint64_t offset, const char *what)
{
  uint8_t b[32];
  uint64_t target;
  if (copy(TEXT + offset, b, sizeof(b), 0))
    die("landing unreadable");
  if (b[0] != 0x48 || b[1] != 0xb8 || b[10] != 0xff || b[11] != 0xe0)
    die("%s runs into a landing without a stub (%02x)", what, b[0]);
  memcpy(&target, b + 2, 8);
  return executable(target, what);
}

/* The core behind 504.  0, or the errno it answers. */
static int own_table(uint64_t image, uint64_t table)
{
  uint8_t id[32], seen[32];
  return table >= UINT64_C(0xffff800000000000) && !copy(table + 16, seen, 32, 0) && !copy(image + CORE_ID, id, 32, 0) && !memcmp(id, seen, 32);
}
static int core_dispatch(uint64_t image, unsigned op, regs_t *r, uint64_t retval[2])
{
  const uint64_t data = image + rd(image + CORE_DATA);
  uint8_t table[0x4000];
  if (rd(data + D_SEALED))
    return 6;
  if (op == 2) {
    const uint64_t stage = r->rdx & 0xff;
    uint32_t size;
    unsigned free_slot = 8;
    if (r->r9 != UINT64_C(0x3145524f434c4b4c))
      return 22;
    if (!own_table(image, r->r10))
      return 32;
    size = rd32(r->r10 + 12);
    assert(size <= sizeof(table) && !copy(r->r10, table, size, 0));
    if (copy(data + D_TABLE, table, size, 1))
      die("core data is not writable");
    for (unsigned i = 0; i < 8; ++i)
      if (!S->live[i]) free_slot = i;
    assert(free_slot < 8);
    S->live[free_slot] = image;
    retval[0] = PHASE3_HELLO_RESULT;
    retval[1] = (UINT64_C(0x5035) << 48) | (stage << 32) | (stage << 24) | (S->core_error ? 9u : 0u);
    return 0;
  }
  if (rd32(image + CORE_STYLE) == 0 && !own_table(image, r->r10))
    return 32;
  if (S->busy) {
    if (S->busy != STUCK) --S->busy;
    return 16;
  }
  wr32(data + D_STEP, 17);
  wr(data + D_SEALED, 1);
  for (unsigned i = 0; i < 8; ++i)
    if (S->live[i] == image) S->live[i] = 0;
  retval[0] = FINI_RESULT;
  retval[1] = 0;
  return 0;
}

static void router(uint64_t target, regs_t *r, int init)
{
  uint8_t code[16];
  uint64_t ma, proc = cur_proc, retval[2] = {0, r->rdx};
  phase3_module_state_t m;
  const uint32_t op = (uint32_t)r->rdi;
  int error;
  if (copy(target, code, 15, 0) || memcmp(code, "\x53\x41\x54\x41\x55\x48\xbb", 7))
    die("no router at %llx", (unsigned long long)target);
  memcpy(&ma, code + 7, 8);
  if (copy(ma, &m, sizeof(m), 0))
    die("router reads unmapped module state");
  r->cf = 1;
  r->rax = PHASE3_ENOSYS;
  if (m.attached_proc != proc || (init ? m.state != PHASE3_MODULE_REGISTERED || op != 1 : !((op == 2 && m.state == PHASE3_MODULE_ACTIVE) || (op == FINI && m.state == 9))))
    return;
  if (init) {
    (void)landing(ps5_fw_table_scalar(golden, PS5_FW_LOADER_PROFILE_CFI_PAIR_2_LANDING), "the init router");
    m.state = PHASE3_MODULE_INITIALIZED;
    m.reserved = 0;
    ++m.init_calls;
    if (copy(ma, &m, sizeof(m), 1)) die("module state");
    r->rax = 0; r->cf = 0;
    return;
  }
  if (landing(ps5_fw_table_scalar(golden, PS5_FW_LOADER_PROFILE_CFI_PAIR_3_LANDING), "the 504 router") != m.dispatch_address)
    die("the 504 landing leads into another core");
  error = core_dispatch(m.image_address, op, r, retval);
  if (error) {
    r->rax = (uint64_t)error;
    return;
  }
  if (op == 2) {
    ++m.hello_calls;
    if (copy(ma, &m, sizeof(m), 1)) die("module state");
  }
  r->rax = retval[0]; r->rdx = retval[1]; r->cf = 0;
}

static void handler(uint64_t target, regs_t *r)
{
  uint8_t c[192];
  uint64_t a, b, f;
  if (copy(target, c, sizeof(c), 0))
    die("handler unreadable");
  r->cf = 0;
  if (!memcmp(c, "\x53\x48\x89\xfb\x65\x8b\x04\x25", 8)) {
    r->rax = c[12] == 0x3d ? 0 : 3;                           /* the flush of this CPU, or which CPU it is */
    return;
  }
  if (!memcmp(c, "\x53\x48\xbb", 3) && !memcmp(c + 21, "\x48\x8b\x03\x48\x8b\x53", 6)) {
    memcpy(&a, c + 3, 8); memcpy(&b, c + 13, 8);
    for (uint64_t i = 0; i < b; ++i, a += 24)
      wr(rd(a), rd(a + c[27]));
    r->rax = 0;
    return;
  }
  if (!memcmp(c, "\x53\x48\x89\xfb\x41\x54", 6)) { r->rax = 0; return; }        /* pmap_invalidate_4k over a range */
  if (!memcmp(c, "\x53\x48\x89\xfb\x48\xbf", 6)) {
    memcpy(&a, c + 6, 8); memcpy(&b, c + 16, 8);
    if (b != TEXT + F(PS5_DATA_M_TEMP)) die("malloc type");
    if (c[24] == 0xba) {
      memcpy(&f, c + 31, 8);
      if (f != TEXT + F(KIMPORTS_MALLOC)) die("not malloc");
      r->rax = kalloc(a, 0);
    } else {
      memcpy(&f, c + 26, 8);
      if (f != TEXT + F(KIMPORTS_FREE)) die("not free");
      kfree(a);
      r->rax = 0;
    }
    return;
  }
  die("unknown handler code %02x %02x %02x %02x %02x", c[0], c[1], c[2], c[3], c[4]);
}

void sim_syscall(regs_t *r)
{
  const uint64_t table = rd(rd(cur_proc + F(KABI_OFFSET_PROC_P_SYSENT)) + F(KABI_OFFSET_SYSENTVEC_SV_TABLE));
  const uint64_t call = rd(table + r->rax * F(KABI_SIZE_SYSENT) + F(KABI_OFFSET_SYSENT_SY_CALL));
  if (call == TEXT + 0x1000) { r->rax = 78; r->cf = 1; return; }
  if (call == TEXT + 0x2000) { r->rax = (uint64_t)getpid(); r->cf = 0; return; }
  if (call == TEXT + F(LOADER_PROFILE_TEMPORARY_THUNK_OFFSET)) {
    uint8_t b[32];
    if (copy(TEXT + F(LOADER_PROFILE_TEMPORARY_LANDING_OFFSET), b, 32, 0)) die("temporary landing");
    if (b[0] == 0x65) { r->rax = 3; r->cf = 1; return; }                        /* mov eax, gs:0x34 ; ret */
    if (b[0] == 0x0f && b[1] == 0x20) { r->rax = 0; r->cf = 0; return; }        /* the CR4 flush */
    handler(landing(F(LOADER_PROFILE_TEMPORARY_LANDING_OFFSET), "the temporary route"), r);
    return;
  }
  if (call == TEXT + F(LOADER_PROFILE_CFI_PAIR_0_THUNK)) { router(landing(F(LOADER_PROFILE_CFI_PAIR_0_LANDING), "syscall 500"), r, 1); return; }
  if (call == TEXT + F(LOADER_PROFILE_CFI_PAIR_1_THUNK)) { router(landing(F(LOADER_PROFILE_CFI_PAIR_1_LANDING), "syscall 504"), r, 0); return; }
  die("syscall %llu goes to %llx", (unsigned long long)r->rax, (unsigned long long)call);
}
__asm__(".globl sim_syscall_entry\nsim_syscall_entry:\n"
        "push %rbp\n mov %rsp,%rbp\n sub $640,%rsp\n and $-64,%rsp\n fxsave 64(%rsp)\n"
        "mov %rax,(%rsp)\n mov %rdi,8(%rsp)\n mov %rsi,16(%rsp)\n mov %rdx,24(%rsp)\n mov %r10,32(%rsp)\n mov %r8,40(%rsp)\n mov %r9,48(%rsp)\n"
        "mov %rsp,%rdi\n call sim_syscall\n fxrstor 64(%rsp)\n"
        "mov (%rsp),%rax\n mov 8(%rsp),%rdi\n mov 16(%rsp),%rsi\n mov 24(%rsp),%rdx\n mov 32(%rsp),%r10\n mov 40(%rsp),%r8\n mov 48(%rsp),%r9\n"
        "btq $0,56(%rsp)\n leave\n ret\n");

/* ---- the rest of the SDK ---- */
uint32_t kernel_get_fw_version(void) { return (uint32_t)F(LOADER_PROFILE_FIRMWARE); }
int sceKernelGetMainSocId(void) { return 0x840f80; }
int sceKernelGetCurrentCpu(void) { return 3; }
int sceKernelSendNotificationRequest(int a, notify_request_t *b, size_t c, int d) { (void)a; (void)b; (void)c; (void)d; return 0; }
int sceKernelDebugOutText(int a, const char *b) { (void)a; (void)b; return 0; }
int cpuset(cpusetid_t *id) { *id = 1; return 0; }
int cpuset_getaffinity(int l, int w, id_t i, size_t n, cpuset_t *m) { (void)l; (void)w; (void)i; memset(m, 0, n); *(uint16_t *)m = 0xffff; return 0; }
int cpuset_setaffinity(int l, int w, id_t i, size_t n, const cpuset_t *m) { (void)l; (void)w; (void)i; (void)n; (void)m; return 0; }
int sysctlbyname(const char *name, void *old, size_t *n, const void *new, size_t m)
{
  (void)new; (void)m;
  if (strcmp(name, "kern.boottime") || S->clock == ~0ULL) { errno = EIO; return -1; }
  *(struct timeval *)old = (struct timeval){.tv_sec = 1798000000, .tv_usec = 5};
  *n = sizeof(struct timeval);
  return 0;
}
void loader_preblob_flight(const char *name, uint64_t value) { (void)name; (void)value; }
int loader_fw_table_open(uint32_t fw, uint32_t soc, uint8_t **table, size_t *size)
{
  (void)fw; (void)soc;
  *table = malloc(golden_size);
  memcpy(*table, golden, golden_size);
  *size = golden_size;
  g_loader_fw_table = *table;
  kdset_dmap_1060(DMAP);
  return fw1060_profile_bind(*table, TEXT, DATA);
}

/* ---- a PS5 that has just started ---- */
static void boot(void)
{
  const uint64_t stock = TEXT + F(LOADER_PROFILE_SYSENT_OFFSET), vec = TEXT + F(LOADER_PROFILE_SYSENTVEC_OFFSET), hv = TEXT + 0x2ae3000;
  memset(S, 0, sizeof(*S));
  assert(!madvise(phys, PHYS_BYTES, MADV_REMOVE));
  S->phys_next = 0x1000;
  S->heap_next = HEAP;
  S->pml4 = frame();
  map(TEXT, F(PS5_CONST_KERNEL_TEXT_BYTES), W);            /* filled below, then read-only */
  map(TEXT + F(PS5_CONST_KERNEL_TEXT_BYTES), F(PS5_CONST_KERNEL_IMAGE_BYTES) - F(PS5_CONST_KERNEL_TEXT_BYTES), W | NX);
#define BYTES(offset, id) do { size_t n; const uint8_t *b = ps5_fw_table_bytes(golden, PS5_FW_LOADER_PROFILE_##id, &n); assert(!copy(TEXT + F(LOADER_PROFILE_##offset), (void *)(uintptr_t)b, n, 1)); } while (0)
  BYTES(CFI_PAIR_0_THUNK, CFI_PAIR_0_THUNK_BYTES); BYTES(CFI_PAIR_0_LANDING, CFI_PAIR_0_LANDING_BYTES);
  BYTES(CFI_PAIR_1_THUNK, CFI_PAIR_1_THUNK_BYTES); BYTES(CFI_PAIR_1_LANDING, CFI_PAIR_1_LANDING_BYTES);
  BYTES(CFI_PAIR_2_THUNK, CFI_PAIR_2_THUNK_BYTES); BYTES(CFI_PAIR_2_LANDING, CFI_PAIR_2_LANDING_BYTES);
  BYTES(CFI_PAIR_3_THUNK, CFI_PAIR_3_THUNK_BYTES); BYTES(CFI_PAIR_3_LANDING, CFI_PAIR_3_LANDING_BYTES);
  BYTES(TEMPORARY_THUNK_OFFSET, TEMPORARY_THUNK_BYTES); BYTES(TEMPORARY_LANDING_OFFSET, TEMPORARY_LANDING_BYTES);
  for (uint64_t at = 0; at < F(PS5_CONST_KERNEL_TEXT_BYTES); at += 0x1000)
    *pte(TEXT + at, 0) &= ~W;
  for (unsigned i = 0; i < F(LOADER_PROFILE_SYSCALL_COUNT); ++i)
    wr(stock + i * F(KABI_SIZE_SYSENT) + F(KABI_OFFSET_SYSENT_SY_CALL), TEXT + (i == 20 ? 0x2000 : 0x1000));
  wr(vec, F(LOADER_PROFILE_SYSCALL_COUNT));
  wr(vec + F(KABI_OFFSET_SYSENTVEC_SV_TABLE), stock);
  wr32(TEXT + F(KIMPORTS_MP_NCPUS), (uint32_t)F(LOADER_PROFILE_CPU_COUNT));
  wr(hv + 0x440, 0x454e544552454431ULL); wr(hv + 0x448, 0x31454b4952545356ULL); wr(hv + 0x458, 0x444f4e452d415031ULL);
  wr(hv + 0x470, 16); wr(hv + 0x478, 16);
  wr(hv + 0x3410, 1); wr(hv + 0x3418, 16); wr(hv + 0x3428, 16); wr(hv + 0x3430, 16);
  S->pmap = kalloc(0x1000, 1);
  wr(S->pmap + F(PS5_OFF_PMAP_PM_PML4), DMAP + S->pml4);
  wr(S->pmap + F(PS5_OFF_PMAP_PM_CR3), S->pml4);
  S->proc0 = proc_new(0);
  {
    const uint64_t vm = kalloc(0x1000, 1);
    wr(S->proc0 + F(KABI_OFFSET_PROC_P_VMSPACE), vm);
    wr(vm + F(HELPERS_VM_MAP_PMAP), S->pmap);
  }
  (void)unlink(PHASE3_FW_LOCATOR_PATH);
}

/* ---- the manager's side ---- */
extern int loader_main(void);                 /* the loader of the last release, and the one under test */
extern int old_loader_main(void);
static char marks[20000][48];
static unsigned nmarks;
static int resident, quiet;
static int saw(const char *name)
{
  for (unsigned i = 0; i < nmarks; ++i)
    if (!strncmp(marks[i], name, strlen(name)) && marks[i][strlen(name)] == ' ') return 1;
  return 0;
}
static void end_loader(void)
{
  int st;
  if (!resident) return;
  kill(resident, SIGKILL);
  waitpid(resident, &st, 0);
  proc_gone(resident);
  resident = 0;
}
/* One launch step: the status the loader reports, -1 when it was killed after `kill_at` markers.  A kernel the loader broke ends the test. */
static int step(int (*start)(void), unsigned kill_at)
{
  struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons(LOADER_ACK_PORT), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  static char line[20000];
  size_t used = 0;
  int fd = -1, status = -2, st;
  nmarks = 0;
  if (!resident) {
    int ready[2];
    assert(!pipe(ready));
    resident = fork();
    if (!resident) {
      char c;
      close(ready[1]);
      if (quiet) { int n = open("/dev/null", O_WRONLY); dup2(n, 1); dup2(n, 2); }
      assert(read(ready[0], &c, 1) == 1);
      sim_pid = getpid();
      cur_proc = (uint64_t)kernel_get_proc(sim_pid);
      _exit(start());
    }
    (void)proc_new(resident);
    assert(write(ready[1], "x", 1) == 1);
    close(ready[0]); close(ready[1]);
  }
  for (unsigned tries = 0; tries < 5000; ++tries) {
    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (!connect(fd, (struct sockaddr *)&to, sizeof(to))) break;
    close(fd); fd = -1;
    usleep(1000);
  }
  assert(fd >= 0);
  while (status == -2) {
    ssize_t n = read(fd, line + used, sizeof(line) - 1 - used);
    char *start_of = line, *end;
    if (n <= 0) break;
    used += (size_t)n;
    line[used] = 0;
    while ((end = strchr(start_of, '\n'))) {
      *end = 0;
      if (sscanf(start_of, "PHASE3_RESULT status=%d", &status) == 1) break;
      if (!strncmp(start_of, "PHASE3_ACK ", 11)) {
        if (nmarks < 20000) snprintf(marks[nmarks++], sizeof(marks[0]), "%.46s", start_of + 11);
        if (nmarks == kill_at) { end_loader(); close(fd); return -1; }
        assert(write(fd, "K", 1) == 1);
      }
      start_of = end + 1;
    }
    used -= (size_t)(start_of - line);
    memmove(line, start_of, used);
  }
  close(fd);
  if (status) {
    waitpid(resident, &st, 0);
    proc_gone(resident);
    resident = 0;
  }
  if (S->panic[0]) {
    printf("PANIC after %s: %s\n", nmarks ? marks[nmarks - 1] : "nothing", S->panic);
    exit(1);
  }
  return status;
}
static void blob(const char *name)
{
  static uint8_t bytes[SIM_BLOB];
  char path[512], text[160] = "mode=core stage=2 prepare=1 digest=";
  int fd;
  snprintf(path, sizeof(path), "%s/%s.blob", SIM_DIR, name);
  fd = open(path, O_RDONLY);
  assert(fd >= 0 && read(fd, bytes, sizeof(bytes)) == (ssize_t)sizeof(bytes));
  close(fd);
  for (unsigned i = 0; i < 32; ++i) sprintf(text + strlen(text), "%02x", bytes[96 + i]);
  strcat(text, "\n");
  fd = open(PHASE3_BLOB_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0600);
  assert(write(fd, bytes, sizeof(bytes)) == (ssize_t)sizeof(bytes));
  close(fd);
  fd = open(PHASE3_SESSION_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0600);
  assert(write(fd, text, strlen(text)) == (ssize_t)strlen(text));
  close(fd);
}

/* ---- what a session leaves ---- */
static uint64_t global_address(void)
{
  uint64_t record[7] = {0};
  const int fd = open(PHASE3_FW_LOCATOR_PATH, O_RDONLY);
  assert(fd >= 0 && read(fd, record, sizeof(record)) == (ssize_t)sizeof(record));
  close(fd);
  return record[6];
}
static phase2_router_global_t G(void) { phase2_router_global_t g; assert(!copy(global_address(), &g, sizeof(g), 0)); return g; }
static phase3_module_state_t M(void) { phase3_module_state_t m; assert(!copy(G().state_address + MODULE_OFFSET, &m, sizeof(m), 0)); return m; }
static uint64_t core_data(void) { const uint64_t image = M().image_address; return image + rd(image + CORE_DATA); }
/* The app attached, booted Linux and was killed: its attachment stays, its process is gone. */
static void session_killed(void)
{
  phase2_router_global_t g = G();
  phase3_module_state_t m = M();
  phase2_attachment_t a = {.magic = PHASE2_ATTACHMENT_MAGIC, .generation = g.generation, .state = PHASE2_ATTACHMENT_LIVE};
  a.process_identity = proc_new(9999);
  a.original_vector = TEXT + F(LOADER_PROFILE_SYSENTVEC_OFFSET);
  a.clone_vector = g.clone_address + 0x1000;
  g.attached_proc = m.attached_proc = a.process_identity;
  g.attachment_count = 1;
  assert(!copy(g.clone_address, &a, sizeof(a), 1) && !copy(g.state_address, &g, sizeof(g), 1) && !copy(g.state_address + MODULE_OFFSET, &m, sizeof(m), 1));
  wr32(core_data() + D_BOOTED, 1);
  proc_gone(9999);
}
/* The core in memory was built with another ID set, as after an update that changed it. */
static void core_of_older_release(void)
{
  const uint64_t image = M().image_address, table = core_data() + D_TABLE;
  uint64_t *leaf = pte(image + CORE_ID, 0), other = 0x1122334455667788ULL;
  *leaf |= W;
  wr(image + CORE_ID, other);
  wr(table + 16, other);
  *leaf &= ~W;
}
static void ready_for_app(const char *what)
{
  const phase2_router_global_t g = G();
  const phase3_module_state_t m = M();
  if (g.state != PHASE2_ROUTER_LIVE || g.quarantined || g.attachment_count || g.inflight || m.state != PHASE3_MODULE_ACTIVE || m.quarantined || m.attached_proc || m.inflight ||
      m.init_calls != 1 || m.hello_calls != 1 || rd32(core_data() + D_BOOTED)) {
    printf("FAIL %s: router=%u module=%u quarantined=%u attachments=%u\n", what, g.state, m.state, g.quarantined | m.quarantined, g.attachment_count);
    exit(1);
  }
}
static unsigned kept_blocks(void)
{
  unsigned n = 0;
  for (unsigned i = 0; i < S->nallocs; ++i)
    n += S->allocs[i].live && S->allocs[i].size == SIM_IMAGE + 0x1000;
  return n;
}
static void expect(const char *what, int got, int want)
{
  if (got != want) {
    for (unsigned i = nmarks > 30 ? nmarks - 30 : 0; i < nmarks; ++i) printf("  %s\n", marks[i]);
    printf("FAIL %s: status %d, expected %d\n", what, got, want);
    exit(1);
  }
}
static void launch(const char *what) { expect(what, step(loader_main, 0), 0); ready_for_app(what); }

static void scenario(const char *name) { end_loader(); boot(); if (!quiet) printf("== %s\n", name); }
/* A session of the last release, killed; then its launcher is updated. */
static void old_session(void)
{
  blob("old");
  expect("first launch", step(old_loader_main, 0), 0);
  session_killed();
  core_of_older_release();
  end_loader();
  blob("new");
}

/* The kernel process of the old core and its open files: a socket, a disk opened to read, two disks opened to write. */
static uint64_t disk_files;
static void disks_open(void)
{
  static const struct { uint16_t type; uint32_t flag; } f[4] = {{2, 2}, {1, 1}, {1, 3}, {1, 0x40003}};
  const uint64_t proc = proc_new(4242), fdp = kalloc(0x1000, 1), table = kalloc(0x1000, 1);
  disk_files = kalloc(0x1000, 1);
  assert(!copy(proc + F(KABI_OFFSET_PROC_P_COMM), "lkl", 4, 1));
  wr32(proc + F(KABI_OFFSET_PROC_P_FLAG), 0x204);
  wr(proc + F(PS5_OFF_NP_PROC_P_FD), fdp);
  wr(fdp, table);
  wr32(table, 6);
  for (unsigned i = 0; i < 4; ++i) {
    const uint64_t file = disk_files + 0x100 * i;
    uint16_t type = f[i].type;
    wr(table + 8 + (i + 1) * F(PS5_SIZE_NP_FDT_STRIDE), file);
    assert(!copy(file + F(PS5_OFF_FILE_F_TYPE), &type, 2, 1));
    wr32(file + F(PS5_OFF_FILE_F_FLAG), f[i].flag);
    wr32(file + F(PS5_OFF_FILE_F_COUNT), 1);
  }
}
static uint32_t disk_flag(unsigned i) { return rd32(disk_files + 0x100 * i + F(PS5_OFF_FILE_F_FLAG)); }

static void before_relaunch(void);
static void before_relaunch_resident(void) { blob("new"); launch("first"); session_killed(); }
static void tests(void)
{
  scenario("the console of 2026-12-25: the last release's loader gives the old core the new table, twice");
  old_session();
  expect("the failure", step(old_loader_main, 0), 62);
  assert(M().state == 9 && G().state == PHASE2_ROUTER_QUARANTINED && G().quarantined && M().quarantined);
  expect("the next one", step(old_loader_main, 0), 60);
  launch("with the new loader");
  assert(saw("reinit-fini-core-table") && !saw("old-core-aside") && kept_blocks() == 1);
  session_killed();
  launch("and again in the same loader");
  assert(kept_blocks() == 1);

  scenario("an update straight after a session");
  old_session();
  launch("update");
  assert(saw("reinit-fini-core-table") && kept_blocks() == 1);

  scenario("a normal relaunch");
  blob("new");
  launch("first");
  session_killed();
  launch("second");
  assert(saw("reinit-soft-prepared") && kept_blocks() == 1);

  scenario("a normal relaunch leaves every open file alone");
  before_relaunch();
  disks_open();
  launch("again");
  assert(!saw("old-core-disk-taken") && disk_flag(2) == 3);

  /* The user ordered this stop (his words are at the check, loader_xom_guard1060.inc). */
  scenario("the jailbreak did not finish: the loader stops before it touches anything");
  blob("new");
  {
    const unsigned allocs = S->nallocs;
    wr(TEXT + 0x2AE3000 + 0x458, 0);
    expect("locked", step(loader_main, 0), 75);
    assert(saw("xom-guard-hv-not-defeated") && !saw("stock-preflight-begin") && S->nallocs == allocs + 1);      /* its own process */
    wr(TEXT + 0x2AE3000 + 0x458, 0x444f4e452d415031ULL);
  }
  launch("after the jailbreak");

  scenario("the old core needs a while to stop");
  old_session();
  S->busy = 5;
  launch("waits");
  assert(saw("reinit-fini-wait") && !saw("old-core-aside") && kept_blocks() == 1);

  scenario("the old core never stops: a fresh one beside it, then a normal life");
  old_session();
  disks_open();
  S->busy = STUCK;
  launch("beside it");
  assert(saw("old-core-aside-done") && saw("ring") && kept_blocks() == 2);
  assert(saw("old-core-disk-taken") && disk_flag(0) == 2 && disk_flag(1) == 1 && disk_flag(2) == 1 && disk_flag(3) == 0x40001);
  S->busy = 0;
  session_killed();
  launch("the fresh core is used again");
  assert(kept_blocks() == 2);

  scenario("the old core never stops, and the loader that started it is still there");
  before_relaunch_resident();
  disks_open();
  wr32(disk_files + 0x200 + F(PS5_OFF_FILE_F_COUNT), 2);      /* a write that never ends does not keep the next disk writable */
  S->busy = STUCK;
  launch("beside it");
  assert(saw("old-core-aside-done") && kept_blocks() == 2 && disk_flag(2) == 1 && disk_flag(3) == 0x40001);

  scenario("a thread never leaves the old core");
  old_session();
  { phase3_module_state_t m = M(); m.inflight = 1; assert(!copy(G().state_address + MODULE_OFFSET, &m, sizeof(m), 1)); }
  launch("beside it");
  assert(saw("old-core-aside-done") && kept_blocks() == 2);

  scenario("the record of the old core is damaged");
  old_session();
  { phase2_router_global_t g = G(); g.code_size += 0x1000; assert(!copy(g.state_address, &g, sizeof(g), 1)); }
  launch("a fresh core");
  assert(kept_blocks() == 2);

  scenario("the loader's own record of where the core is, is gone");
  old_session();
  assert(!unlink(PHASE3_FW_LOCATOR_PATH));
  launch("a fresh core");
  assert(kept_blocks() == 2);
}

/* A loader is killed after every marker in turn; the launch after it works, and nothing on the way breaks the kernel. */
static void sweep(const char *name, void (*before)(void), unsigned stride)
{
  unsigned total, aside = 0;
  scenario(name);
  before();
  launch(name);
  total = nmarks;
  quiet = 1;
  for (unsigned at = 1; at < total; at += stride) {
    scenario(name);
    before();
    if (step(loader_main, at) == -1) {
      launch(name);
      aside += kept_blocks() > 1;
    }
  }
  quiet = 0;
  printf("%s: killed at %u markers, every next launch works (%u beside the old core)\n", name, (total + stride - 2) / stride, aside);
}
static void before_first(void) { blob("new"); }
static void before_relaunch(void) { blob("new"); launch("first"); session_killed(); end_loader(); }
static void before_update(void) { old_session(); }
static void before_stuck(void) { old_session(); disks_open(); S->busy = STUCK; }
static void before_stuck_resident(void) { before_relaunch_resident(); disks_open(); S->busy = STUCK; }
static void before_quarantined(void) { old_session(); expect("the failure", step(old_loader_main, 0), 62); }

int main(int argc, char **argv)
{
  int fd;
  signal(SIGPIPE, SIG_IGN);
  setvbuf(stdout, NULL, _IOLBF, 0);
  assert(argc == 3);
  fd = open(argv[1], O_RDONLY);
  golden_size = (size_t)lseek(fd, 0, SEEK_END);
  golden = mmap(NULL, golden_size, PROT_READ, MAP_PRIVATE, fd, 0);
  S = mmap(NULL, sizeof(*S), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  phys = mmap(NULL, PHYS_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  assert(golden != MAP_FAILED && S != MAP_FAILED && phys != MAP_FAILED);
  tests();
  sweep("first launch", before_first, (unsigned)atoi(argv[2]));
  sweep("relaunch", before_relaunch, (unsigned)atoi(argv[2]));
  sweep("update", before_update, (unsigned)atoi(argv[2]));
  sweep("launch after the failure", before_quarantined, (unsigned)atoi(argv[2]));
  sweep("launch beside a core that never stops", before_stuck, (unsigned)atoi(argv[2]));
  sweep("the same, in the loader that started it", before_stuck_resident, (unsigned)atoi(argv[2]));
  end_loader();
  printf("loader-launch-host: PASS\n");
  return 0;
}
