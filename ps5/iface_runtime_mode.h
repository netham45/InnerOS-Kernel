/* Included only by an explicitly enabled PHASE3_IFACE_MODE loader patch. */
#ifndef LKL_PS5_IFACE_RUNTIME_MODE_H
#define LKL_PS5_IFACE_RUNTIME_MODE_H
#include <fcntl.h>
#include <pthread.h>
#include <pthread_np.h>
#include <stdio.h>
#include <setjmp.h>
#include <signal.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <ucontext.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>
#include "iface/runtime_register_witness.h"
#include "iface/runtime_witness_user.h"
#include "iface/runtime/clone_extension.h"

/* Sentinel the module stores in td_retval[1] when a case reports no observed value. */
#define IFACE_DETAIL_NONE 0xdead0de7a110deadULL

static _Thread_local sigjmp_buf iface_jmp;
static _Thread_local volatile sig_atomic_t iface_jump_active;
static _Thread_local volatile sig_atomic_t iface_signal;
static _Thread_local volatile sig_atomic_t iface_code;
static _Thread_local volatile uintptr_t iface_address;
static _Thread_local volatile uint64_t iface_r11;
static _Thread_local volatile int iface_trapno, iface_err;

static void iface_signal_handler(int sig, siginfo_t *info, void *frame)
{
  ucontext_t *uc = (ucontext_t *)frame;
  if (!iface_jump_active) {
    /* A fault in another user thread cannot jump into the sibling's frame. */
    struct sigaction fatal = {.sa_handler = SIG_DFL};
    sigaction(sig, &fatal, NULL);
    raise(sig);
    return;
  }
  iface_signal = sig;
  iface_code = info->si_code;
  iface_address = (uintptr_t)info->si_addr;
#if defined(__FreeBSD__)
  iface_trapno = uc->uc_mcontext.mc_trapno;
  iface_err = uc->uc_mcontext.mc_err;
  iface_r11 = uc->uc_mcontext.mc_r11;
#else
  iface_trapno = uc->uc_mcontext.gregs[REG_TRAPNO];
  iface_err = uc->uc_mcontext.gregs[REG_ERR];
  iface_r11 = (uint64_t)uc->uc_mcontext.gregs[REG_R11];
#endif
  siglongjmp(iface_jmp, 1);
}

static uint64_t iface_now(void)
{
  struct timespec t;
  return clock_gettime(CLOCK_MONOTONIC, &t) ? 0 :
      (uint64_t)t.tv_sec * 1000000000ULL + (uint64_t)t.tv_nsec;
}

static int iface_send_ack(int client, const char *line)
{
  unsigned char ack;
  size_t size = strlen(line), at = 0;
  while (at < size) {
    ssize_t sent = send(client, line + at, size - at, 0);
    if (sent <= 0) return -1;
    at += (size_t)sent;
  }
  return recv(client, &ack, 1, 0) == 1 && ack == 'K' ? 0 : -1;
}

/* The gateway fsyncs each step before replying K. If it disappears, stop
 * before the named operation; an index of UINT_MAX denotes startup. */
static int iface_step(int client, unsigned index, const char *stage,
                      uint64_t a, uint64_t b)
{
  char line[160];
  int n = snprintf(line, sizeof(line),
      "IFACE_STEP %u %s a=%016llx b=%016llx\n", index, stage,
      (unsigned long long)a, (unsigned long long)b);
  return n <= 0 || n >= (int)sizeof(line) || iface_send_ack(client, line);
}


static int iface_recv_line(int client, char *line, size_t cap)
{
  size_t at = 0;
  while (at + 1 < cap) {
    if (recv(client, line + at, 1, 0) != 1) return -1;
    if (line[at++] == '\n') { line[at] = '\0'; return 0; }
  }
  return -1;
}

/* Transport failure is also retained locally; no next case starts. */
static void iface_local_failure(unsigned index, const char *stage)
{
  char path[180], record[180];
  const char *directory = "/data/module-loader";
  int fd, dir;
  int n = snprintf(path, sizeof(path),
      "%s/iface-failure-%d-%u-%s.json", directory, getpid(), index, stage);
  if (n <= 0 || n >= (int)sizeof(path)) return;
  n = snprintf(record, sizeof(record),
      "{\"target\":\"ps5\",\"firmware\":\"10.60\",\"index\":%u,\"stage\":\"%s\",\"status\":\"transport_failure\"}\n",
      index, stage);
  if (n <= 0 || n >= (int)sizeof(record)) return;
  fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
  if (fd < 0) return;
  if (write(fd, record, (size_t)n) == n) fsync(fd);
  close(fd);
  dir = open(directory, O_RDONLY | O_DIRECTORY);
  if (dir >= 0) { fsync(dir); close(dir); }
}

struct iface_dispatch_work {
  unsigned index;
  const char *mode;
  struct iface_runtime_callback_v2 *callback;
  uint64_t clone_vector;
  uint64_t result;
  uint64_t detail;   /* td_retval[1] (rdx after the syscall): the module's observed value, or IFACE_DETAIL_NONE */
  int error;
};

/* Entire witness lifetime is confined to the exact user thread that enters
 * syscall 504; the parent retains the Phase 3 vector until join completes. */
static int iface_dispatch_user(struct iface_dispatch_work *work)
{
  const unsigned index = work->index;
  sigset_t original;
  struct iface_runtime_witness_v1 witness = {
      .magic = IFACE_WITNESS_MAGIC, .version = IFACE_WITNESS_VERSION,
      .size = sizeof(witness), .index = index,
      .token = (uint64_t)index ^ 0x1face10a5eULL
  };
  struct iface_runtime_extra_v1 extra = {
      .magic = IFACE_EXTRA_MAGIC, .version = IFACE_EXTRA_VERSION,
      .size = sizeof(extra), .index = index,
      .clone_vector = work->clone_vector
  };
  const int signal_witness = strstr(work->mode, "+SIGMASK") != NULL;
  const int tid_witness = strstr(work->mode, "+TID") != NULL;
  const int clone_witness = strstr(work->mode, "+CLONE") != NULL;
  const int selector_witness = strstr(work->mode, "+SELECTORS") != NULL;
  const int vector_witness = strstr(work->mode, "+VECTOR") != NULL;
  const int fsbase_witness = strstr(work->mode, "+FSBASE") != NULL;
  const int gsbase_witness = strstr(work->mode, "+GSBASE") != NULL;
  if (clone_witness) {
    if (!work->callback) return -1;
    witness.flags |= IFACE_WITNESS_CLONE;
    witness.reserved = (uintptr_t)work->callback;
    if (strstr(work->mode, "+FAULT")) witness.flags |= IFACE_WITNESS_FAULT_SIBLING;
    if (strstr(work->mode, "+REENTER")) witness.flags |= IFACE_WITNESS_REENTER;
  }
  if (selector_witness || vector_witness || fsbase_witness || gsbase_witness) {
    if (clone_witness) return -1;
    witness.reserved = (uintptr_t)&extra;
    if (selector_witness) {
      witness.flags |= IFACE_WITNESS_SELECTORS;
      __asm__ volatile("movw %%ds, %0" : "=r"(extra.ds));
      __asm__ volatile("movw %%es, %0" : "=r"(extra.es));
      __asm__ volatile("movw %%fs, %0" : "=r"(extra.fs));
      __asm__ volatile("movw %%gs, %0" : "=r"(extra.gs));
    }
    if (vector_witness) witness.flags |= IFACE_WITNESS_VECTOR;
  }
  if ((fsbase_witness || gsbase_witness) &&
      iface_prepare_base_witness(&witness, &extra,
          (fsbase_witness ? IFACE_WITNESS_FSBASE : 0u) |
          (gsbase_witness ? IFACE_WITNESS_GSBASE : 0u))) {
    iface_local_failure(index, "SYSARCH_BASE_SETUP");
    return -1;
  }
  if (signal_witness &&
      iface_prepare_sigmask_witness(&witness, &original)) {
    iface_local_failure(index, "SIGMASK_SETUP"); return -1;
  }
  if (tid_witness && iface_prepare_tid_witness(&witness)) {
    if (signal_witness) iface_restore_sigmask_witness(&original);
    iface_local_failure(index, "TID_SETUP"); return -1;
  }
  register uint64_t rax __asm__("rax") = PHASE3_HELLO_SYSCALL;
  register uint64_t rdi __asm__("rdi") = PHASE3_OPERATION_HELLO;
  register uint64_t rsi __asm__("rsi") = KERNEL_ADDRESS_TEXT_BASE;
  register uint64_t rdx __asm__("rdx") = index;
  /* The survey's raw offsets, DATA symbols included, are relative to the kernel image base = TEXT_BASE, not to the SDK's
   * KERNEL_ADDRESS_DATA_BASE (console 2026-11-19: allproc == TEXT_BASE + 0x3425d70, and hz/mp_ncpus/tick_sbt read 0 at
   * DATA_BASE + survey offset). uap[3] is "the base survey data offsets are added to": pass TEXT_BASE. */
  register uint64_t r10 __asm__("r10") = KERNEL_ADDRESS_TEXT_BASE;
  register uint64_t r8 __asm__("r8") = (uint32_t)getpid();
  register uint64_t r9 __asm__("r9") =
      (signal_witness || tid_witness || clone_witness ||
       selector_witness || vector_witness ||
       fsbase_witness || gsbase_witness) ?
      (uintptr_t)&witness : witness.token;
  /* The user-origin 504 entry captures independently seeded callee-saved
   * registers; user ABI callee-saved registers are restored before return. */
  __asm__ volatile(
      "pushq %%rbx\n\tpushq %%rbp\n\tpushq %%r12\n\t"
      "pushq %%r13\n\tpushq %%r14\n\tpushq %%r15\n\t"
      "movq %%r9, %%rbx\n\txorq $" IFACE_WITNESS_STRINGIFY(IFACE_WITNESS_RBX_XOR) ", %%rbx\n\t"
      "movq %%r9, %%rbp\n\txorq $" IFACE_WITNESS_STRINGIFY(IFACE_WITNESS_RBP_XOR) ", %%rbp\n\t"
      "movq %%r9, %%r12\n\txorq $" IFACE_WITNESS_STRINGIFY(IFACE_WITNESS_R12_XOR) ", %%r12\n\t"
      "movq %%r9, %%r13\n\txorq $" IFACE_WITNESS_STRINGIFY(IFACE_WITNESS_R13_XOR) ", %%r13\n\t"
      "movq %%r9, %%r14\n\txorq $" IFACE_WITNESS_STRINGIFY(IFACE_WITNESS_R14_XOR) ", %%r14\n\t"
      "movq %%r9, %%r15\n\txorq $" IFACE_WITNESS_STRINGIFY(IFACE_WITNESS_R15_XOR) ", %%r15\n\t"
      "syscall\n\tsetc %%r10b\n\t"
      "popq %%r15\n\tpopq %%r14\n\tpopq %%r13\n\t"
      "popq %%r12\n\tpopq %%rbp\n\tpopq %%rbx"
      : "+a"(rax), "+D"(rdi), "+S"(rsi), "+d"(rdx),
        "+r"(r10), "+r"(r8), "+r"(r9)
      : : "rcx", "r11", "memory", "cc");
  if (signal_witness && iface_restore_sigmask_witness(&original)) {
    iface_local_failure(index, "SIGMASK_RESTORE"); return -1;
  }
  if ((uint8_t)r10) return -1;
  work->result = rax;
  work->detail = rdx;
  return 0;
}

static void *iface_dispatch_thread(void *opaque)
{
  struct iface_dispatch_work *work = opaque;
  work->error = iface_dispatch_user(work);
  return NULL;
}

struct iface_fault_work {
  struct iface_runtime_callback_v2 *exchange;
  unsigned cancelled;
};

/* The sibling enters no module syscall: it exercises an actual user #PF
 * through the process-private vector while the caller's 504 remains active. */
static void *iface_fault_sibling(void *opaque)
{
  struct iface_fault_work *work = opaque;
  struct sigaction action, old;
  struct timespec tick = {.tv_sec = 0, .tv_nsec = 1000000};
  void *page = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
  int installed = 0;
  if (page == MAP_FAILED) return NULL;
  memset(&action, 0, sizeof(action));
  action.sa_sigaction = iface_signal_handler;
  action.sa_flags = SA_SIGINFO;
  sigemptyset(&action.sa_mask);
  if (sigaction(SIGSEGV, &action, &old) == 0) installed = 1;
  if (installed) {
    for (unsigned elapsed = 0; elapsed < 30000; ++elapsed) {
      if (__atomic_load_n(&work->cancelled, __ATOMIC_ACQUIRE)) break;
      if (__atomic_load_n(&work->exchange->armed, __ATOMIC_ACQUIRE)) {
        if (sigsetjmp(iface_jmp, 1) == 0) {
          iface_jump_active = 1;
          volatile unsigned char observed = *(volatile unsigned char *)page;
          (void)observed;
        } else {
          work->exchange->signal_number = (uint32_t)iface_signal;
          work->exchange->si_code = (int32_t)iface_code;
          work->exchange->fault_address = (uintptr_t)iface_address;
          work->exchange->trapno = iface_trapno;
          work->exchange->err = iface_err;
          work->exchange->user_r11 = iface_r11;
          __atomic_store_n(&work->exchange->caught, 1u, __ATOMIC_RELEASE);
        }
        iface_jump_active = 0;
        break;
      }
      nanosleep(&tick, NULL);
    }
    sigaction(SIGSEGV, &old, NULL);
  }
  munmap(page, 4096);
  return NULL;
}

/* FreeBSD 11's pthread_timedjoin_np bounds user-trigger retirement; on
 * expiry the caller leaves every possibly reachable witness allocation
 * pinned and must fail-stop the callback phase. */
static int iface_join_bounded(pthread_t thread, unsigned timeout_ms)
{
  struct timespec deadline;
  if (clock_gettime(CLOCK_REALTIME, &deadline)) return -1;
  deadline.tv_sec += timeout_ms / 1000;
  deadline.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
  if (deadline.tv_nsec >= 1000000000L) {
    ++deadline.tv_sec;
    deadline.tv_nsec -= 1000000000L;
  }
  return pthread_timedjoin_np(thread, NULL, &deadline);
}

static int iface_execute_504(int client, struct iface_dispatch_work *work,
                             phase3_module_state_t *module, uint64_t address,
                             uint64_t *calls)
{
  if (iface_step(client, work->index, "syscall504-bases",
                 KERNEL_ADDRESS_TEXT_BASE, KERNEL_ADDRESS_TEXT_BASE) ||
      iface_step(client, work->index, "syscall504-args",
                 ((uint64_t)(uint32_t)getpid() << 32) | work->index,
                 (uintptr_t)work->callback))
    return -1;
  work->error = 0;
  if (!strncmp(work->mode, "THREAD", 6)) {
    pthread_t thread;
    if (pthread_create(&thread, NULL, iface_dispatch_thread, work)) {
      iface_local_failure(work->index, "THREAD_CREATE"); return -1;
    }
    if (pthread_join(thread, NULL)) {
      /* A still-running user worker may use the installed private vector. */
      iface_local_failure(work->index, "THREAD_JOIN");
      for (;;) pause();
    }
  } else {
    work->error = iface_dispatch_user(work);
  }
  if (work->error) return -1;
  ++*calls;
  if (iface_step(client, work->index, "module-state-copyout",
                 address, sizeof(*module)))
    return -1;
  return kernel_copyout(address, module, sizeof(*module)) ||
      module->hello_calls != *calls || module->inflight ? -1 : 0;
}

static int iface_mode_valid(const char *mode)
{
  const char *suffix;
  unsigned seen = 0;
  static const char *const names[] = {
    "SIGMASK", "TID", "CLONE", "FAULT", "REENTER", "SELECTORS", "VECTOR",
    "FSBASE", "GSBASE"
  };
  if (!strncmp(mode, "SELF", 4)) suffix = mode + 4;
  else if (!strncmp(mode, "THREAD", 6)) suffix = mode + 6;
  else return 0;
  while (*suffix) {
    unsigned item;
    if (*suffix++ != '+') return 0;
    for (item = 0; item < sizeof(names) / sizeof(names[0]); ++item) {
      size_t length = strlen(names[item]);
      if (!strncmp(suffix, names[item], length) &&
          (suffix[length] == '+' || suffix[length] == '\0')) {
        if (seen & (1u << item)) return 0;
        seen |= 1u << item;
        suffix += length;
        break;
      }
    }
    if (item == sizeof(names) / sizeof(names[0])) return 0;
  }
#ifndef PHASE3_IFACE_CALLBACKS
  /* Default (first-run policy, (withdrawn ban): no pthread owner, no private-vector clone, no user fault sibling
   * (mmap PROT_NONE + SIGSEGV), no callback re-entry. The gateway never selects these with the reduced catalog;
   * this refuses them even if it did. */
  if (!strncmp(mode, "THREAD", 6) || (seen & ((1u << 2) | (1u << 3) | (1u << 4)))) return 0;
#endif
  return (!(seen & ((1u << 3) | (1u << 4))) || (seen & (1u << 2))) &&
      !((seen & (1u << 2)) &&
        (seen & ((1u << 5) | (1u << 6) | (1u << 7) | (1u << 8))));
}

/* Host controls ID/index ordering; one connection retains the validated
 * original process vector until all results are durably acknowledged. */
static int iface_run(int client, phase3_module_state_t *m, uint64_t ma,
                     uint64_t clone_vector, uint64_t clone_table,
                     uint64_t vector_bytes, uint64_t table_bytes)
{
  char line[300], count_extra;
  unsigned index = 0, catalog_count = 0;
  unsigned char *seen;
  int pinned = 0;
  uint64_t dispatch_calls = 0;
  if (iface_step(client, ~0u, "entry-before-catalog-ready", ma, clone_vector)) {
    iface_local_failure(index, "STARTUP_ENTRY"); return -1;
  }
  /* The gateway derives this count from its checked native catalog before
   * offering any case; there is no separately compiled loader case count. */
  if (iface_step(client, ~0u, "catalog-ready-send", 12, 0)) {
    iface_local_failure(index, "CATALOG_READY"); return -1;
  }
  if (send(client, "IFACE_READY\n", 12, 0) != 12 ||
      iface_recv_line(client, line, sizeof(line)) ||
      sscanf(line, "IFACE_COUNT %u%c", &catalog_count, &count_extra) != 2 ||
      count_extra != '\n' || !catalog_count || catalog_count > 65536u) {
    iface_local_failure(index, "CATALOG_COUNT"); return -1;
  }
  if (iface_step(client, ~0u, "catalog-count-received", catalog_count, 0) ||
      iface_step(client, ~0u, "catalog-allocate", catalog_count, 1)) {
    iface_local_failure(index, "CATALOG_STEP"); return -1;
  }
  seen = calloc(catalog_count, 1);
  if (!seen) { iface_local_failure(index, "CATALOG_ALLOC"); return -1; }
  if (iface_step(client, ~0u, "catalog-allocated", catalog_count, (uintptr_t)seen)) {
    free(seen); iface_local_failure(index, "CATALOG_ALLOC_ACK"); return -1;
  }
  for (;;) {
    unsigned selected;
    char mode[64], extra;
    uint64_t result, started, elapsed, detail = IFACE_DETAIL_NONE;
    if (iface_step(client, index, "case-ready-send", catalog_count, dispatch_calls)) {
      iface_local_failure(index, "CASE_READY_STEP"); goto fail;
    }
    if (send(client, "IFACE_READY\n", 12, 0) != 12 ||
        iface_recv_line(client, line, sizeof(line))) {
      iface_local_failure(index, "READY"); goto fail;
    }
    if (!strcmp(line, "IFACE_END\n")) break;
    if (sscanf(line, "IFACE_CASE %u %63s%c", &selected, mode, &extra) != 3 ||
        extra != '\n' || selected >= catalog_count || seen[selected] ||
        !iface_mode_valid(mode)) goto fail;
    if (iface_step(client, selected, "case-selected", catalog_count, dispatch_calls)) {
      iface_local_failure(selected, "CASE_SELECTED"); goto fail;
    }
    seen[selected] = 1;
    index = selected; /* Native indices are stable; callbacks run in a final rank phase. */
    if (iface_step(client, index, "begin-send", ma, clone_vector)) {
      iface_local_failure(index, "BEGIN_STEP"); goto fail;
    }
    snprintf(line, sizeof(line), "IFACE_BEGIN %u\n", index);
    if (iface_send_ack(client, line)) {
      iface_local_failure(index, "BEGIN"); goto fail;
    }
    if (iface_step(client, index, "begin-acknowledged", ma, clone_vector)) {
      iface_local_failure(index, "BEGIN_ACK_STEP"); goto fail;
    }
    started = iface_now();
    if (iface_step(client, index, "case-setup", clone_vector, clone_table)) {
      iface_local_failure(index, "CASE_SETUP"); goto fail;
    }
    if (index == catalog_count - 1) {
      const int signals[] = {SIGILL, SIGTRAP, SIGFPE, SIGSEGV};
      struct sigaction action, old[4];
      unsigned installed = 0, checks = 0, failed = 0;
      memset(&action, 0, sizeof(action));
      action.sa_sigaction = iface_signal_handler;
      action.sa_flags = SA_SIGINFO;
      sigemptyset(&action.sa_mask);
      for (; installed < 4; ++installed)
        if (sigaction(signals[installed], &action, &old[installed])) break;
      if (installed == 4) {
        for (unsigned v = 0; v < 4; ++v) {
          if (iface_step(client, index, "e27-vector", v, signals[v])) {
            failed++; break;
          }
          iface_signal = iface_code = iface_trapno = iface_err = 0;
          iface_address = 0;
          if (sigsetjmp(iface_jmp, 1) == 0) {
            iface_jump_active = 1;
            switch (v) {
            case 0: __asm__ volatile("ud2"); break;
            case 1: __asm__ volatile("int3"); break;
            case 2: __asm__ volatile("mov $1, %%eax; xor %%edx, %%edx; xor %%ecx, %%ecx; div %%ecx" ::: "rax", "rcx", "rdx"); break;
            default: __asm__ volatile("mov $-1, %%eax; int $0x80" ::: "rax", "memory"); break;
            }
          }
          iface_jump_active = 0;
          snprintf(line, sizeof(line), "IFACE_E27 %u %u %d %llx %d %d\n",
                   v, (unsigned)iface_signal, (int)iface_code,
                   (unsigned long long)iface_address, iface_trapno, iface_err);
          if (iface_send_ack(client, line)) { failed++; break; }
          if (!iface_signal || (v < 3 && iface_signal != signals[v])) failed++;
          checks++;
        }
      }
      while (installed) {
        installed--;
        sigaction(signals[installed], &old[installed], NULL);
      }
      result = 0x4946410000000000ULL |
               ((uint64_t)(failed || checks != 4 ? 2 : 1) << 32) |
               ((uint64_t)checks << 16) | (failed || checks != 4);
    } else {
      struct iface_runtime_callback_v2 *callback = NULL;
      struct iface_fault_work *fault = NULL;
      pthread_t sibling;
      int sibling_started = 0;
      sigset_t original_mask, parked_mask;
      int mask_installed = 0;
      struct iface_dispatch_work work = {
        .index = index, .mode = mode, .clone_vector = clone_vector
      };
      const int clone = strstr(mode, "+CLONE") != NULL;
      const int reenter = strstr(mode, "+REENTER") != NULL;
      const int sibling_fault = strstr(mode, "+FAULT") != NULL;
      if (iface_step(client, index, "dispatch-setup", ma, work.clone_vector)) {
        iface_local_failure(index, "DISPATCH_SETUP"); goto fail;
      }
      if (clone) {
        if (iface_step(client, index, "clone-allocate",
                       sizeof(*callback), clone_vector)) {
          iface_local_failure(index, "CLONE_STEP"); goto fail;
        }
        callback = calloc(1, sizeof(*callback));
        if (!callback) { iface_local_failure(index, "CLONE_ALLOC"); goto fail; }
        *callback = (struct iface_runtime_callback_v2){
          .magic = IFACE_CALLBACK_MAGIC, .version = IFACE_CALLBACK_VERSION,
          .size = sizeof(*callback), .index = index,
          .clone_vector = clone_vector, .clone_table = clone_table,
          .vector_bytes = vector_bytes, .table_bytes = table_bytes,
          .stage = IFACE_CALLBACK_STAGE_ARM
        };
        work.callback = callback;
      }
      /* BEGIN is already acknowledged. No collector I/O or other runtime
       * worker runs until this owned fault sibling is joined at FINISH. */
      if (sibling_fault && reenter) {
        if (iface_step(client, index, "park-signals", SIGSEGV, SIGBUS)) {
          iface_local_failure(index, "PARK_STEP"); goto fail;
        }
        if (sigfillset(&parked_mask) ||
            sigdelset(&parked_mask, SIGSEGV) ||
            sigdelset(&parked_mask, SIGBUS) ||
            sigdelset(&parked_mask, SIGILL) ||
            sigdelset(&parked_mask, SIGTRAP) ||
            sigdelset(&parked_mask, SIGFPE) ||
            pthread_sigmask(SIG_BLOCK, &parked_mask, &original_mask)) {
          free(callback); iface_local_failure(index, "PARK_SIGNALS"); goto fail;
        }
        mask_installed = 1;
      }
      if (sibling_fault) {
        if (iface_step(client, index, "fault-worker-allocate",
                       sizeof(*fault), (uintptr_t)callback)) {
          iface_local_failure(index, "FAULT_STEP"); goto fail;
        }
        fault = calloc(1, sizeof(*fault));
        if (!fault) {
          free(callback);
          if (mask_installed) pthread_sigmask(SIG_SETMASK, &original_mask, NULL);
          iface_local_failure(index, "FAULT_ALLOC"); goto fail;
        }
        fault->exchange = callback;
        if (iface_step(client, index, "fault-worker-create",
                       (uintptr_t)fault, (uintptr_t)callback)) {
          iface_local_failure(index, "FAULT_CREATE_STEP"); goto fail;
        }
        if (pthread_create(&sibling, NULL, iface_fault_sibling, fault)) {
          free(fault); free(callback);
          if (mask_installed) pthread_sigmask(SIG_SETMASK, &original_mask, NULL);
          iface_local_failure(index, "FAULT_CREATE"); goto fail;
        }
        sibling_started = 1;
      }
      if (reenter) {
        for (unsigned stage = IFACE_CALLBACK_STAGE_ARM;
             stage <= IFACE_CALLBACK_STAGE_FINISH; ++stage) {
          if (stage == IFACE_CALLBACK_STAGE_FINISH && sibling_fault) {
            const struct timespec tick = {.tv_sec = 0, .tv_nsec = 1000000};
            for (unsigned waited = 0; waited < 30000 &&
                 !__atomic_load_n(&callback->caught, __ATOMIC_ACQUIRE);
                 ++waited)
              nanosleep(&tick, NULL);
            if (!__atomic_load_n(&callback->caught, __ATOMIC_ACQUIRE) ||
                iface_join_bounded(sibling, 30000)) {
              result = 0x4946410000000000ULL | ((uint64_t)4 << 32) |
                       ((uint64_t)3 << 16) | 1;
              break; /* Keep the slot, clone and all possibly live state. */
            }
            sibling_started = 0;
            callback->reserved = IFACE_CALLBACK_TRIGGER_JOINED;
          }
          if (iface_step(client, index, "callback-stage", stage,
                         (uintptr_t)callback)) {
            result = 0x4946410000000000ULL | ((uint64_t)4 << 32) |
                     ((uint64_t)4 << 16) | 1;
            break;
          }
          callback->stage = stage;
          if (iface_execute_504(client, &work, m, ma, &dispatch_calls)) {
            result = 0x4946410000000000ULL | ((uint64_t)4 << 32) |
                     ((uint64_t)4 << 16) | 1;
            break;
          }
          result = work.result; detail = work.detail;
          if (((result >> 32) & 0xff) == 4) break;
          if (stage < IFACE_CALLBACK_STAGE_FINISH &&
              result != (0x4946410000000000ULL | ((uint64_t)5 << 32) |
                         ((uint64_t)stage << 16))) {
            result = 0x4946410000000000ULL | ((uint64_t)4 << 32) |
                     ((uint64_t)4 << 16) | 1;
            break;
          }
        }
      } else if (iface_execute_504(client, &work, m, ma, &dispatch_calls)) {
        result = 0x4946410000000000ULL | ((uint64_t)4 << 32) |
                 ((uint64_t)4 << 16) | 1;
      } else {
        result = work.result; detail = work.detail;
      }
      if (clone &&
          ((result & 0xffffff0000000000ULL) != 0x4946410000000000ULL ||
           ((result >> 32) & 0xff) < 1 || ((result >> 32) & 0xff) > 4)) {
        /* An armed but malformed response cannot establish safe teardown. */
        result = 0x4946410000000000ULL | ((uint64_t)4 << 32) |
                 ((uint64_t)4 << 16) | 1;
      }
      if (sibling_started) {
        __atomic_store_n(&fault->cancelled, 1u, __ATOMIC_RELEASE);
        if (((result >> 32) & 0xff) == 4 ||
            !__atomic_load_n(&callback->caught, __ATOMIC_ACQUIRE) ||
            iface_join_bounded(sibling, 30000)) {
          if (((result >> 32) & 0xff) != 4)
            result = 0x4946410000000000ULL | ((uint64_t)4 << 32) |
                     ((uint64_t)3 << 16) | 1;
          pthread_detach(sibling); /* Possible blocked fault retains user heap. */
        }
      }
      if (mask_installed && pthread_sigmask(SIG_SETMASK, &original_mask, NULL))
        result = 0x4946410000000000ULL | ((uint64_t)4 << 32) |
                 ((uint64_t)3 << 16) | 1;
      if (((result >> 32) & 0xff) == 4) pinned = 1;
      else { free(fault); free(callback); }
    }
    elapsed = iface_now() - started;
    if ((result & 0xffffff0000000000ULL) != 0x4946410000000000ULL ||
        ((result >> 32) & 0xff) < 1 || ((result >> 32) & 0xff) > 4) goto fail;
    snprintf(line, sizeof(line), "IFACE_RESULT %u %u %u %u %llu %016llx %016llx\n",
             index, (unsigned)((result >> 32) & 0xff),
             (unsigned)((result >> 16) & 0xffff), (unsigned)(result & 0xffff),
             (unsigned long long)elapsed, (unsigned long long)result,
             (unsigned long long)detail);
    if (iface_send_ack(client, line)) {
      iface_local_failure(index, "RESULT"); goto fail;
    }
  }
  free(seen);
  return pinned ? 1 : 0;
fail:
  free(seen);
  return -1;
}
#endif
