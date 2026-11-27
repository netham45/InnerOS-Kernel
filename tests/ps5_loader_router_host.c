/* Host EXECUTION test of the loader's 504 routers: the machine code of phase3_build_hello_router (stock, op 2 only) and
 * phase3_build_hello_router_v2 (patch 60: op 2 and op 3) is copied into RWX memory and called with fake kernel
 * structures; the thunk it calls is a C function. Checks gating, counters, the op handed to the module, errno
 * propagation and in-flight balance on every path. No PS5 contact. build: -DPHASE3_REINIT */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "phase2_router1060.h"
#include "phase3_module1060.h"

typedef int (*router_fn)(void *td, void *uap);

static struct { unsigned calls; uint64_t ctx, op, td, uap; int result; } thunk_log;
static int fake_thunk(uint64_t ctx, uint32_t op, void *td, void *uap)
{
  ++thunk_log.calls;
  thunk_log.ctx = ctx; thunk_log.op = op; thunk_log.td = (uint64_t)(uintptr_t)td; thunk_log.uap = (uint64_t)(uintptr_t)uap;
  return thunk_log.result;
}

static router_fn load(const uint8_t *code, size_t size)
{
  uint8_t *page = mmap(NULL, 0x1000, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(page != MAP_FAILED);
  memcpy(page, code, size);
  return (router_fn)(void *)page;
}

static phase3_module_state_t mod;
static uint64_t td_words[8];

static void reset(uint32_t state)
{
  memset(&mod, 0, sizeof(mod));
  mod.generation = PHASE3_GENERATION;
  mod.state = state;
  mod.attached_proc = 0xffffffff91234000ULL;
  memset(td_words, 0, sizeof(td_words));
  td_words[PHASE2_TD_PROC_OFFSET / 8] = mod.attached_proc;
  memset(&thunk_log, 0, sizeof(thunk_log));
}

static int call(router_fn r, uint32_t op)
{
  uint32_t uap[8] = {op, 0, 0, 0, 0, 0, 0, 0};
  return r(td_words, uap);
}

int main(void)
{
  uint8_t code[0x200];
  size_t size;
  router_fn v1, v2;
  /* stock router: unchanged behaviour (op 2 needs ACTIVE; op 3 is ENOSYS) */
  memset(code, 0, sizeof(code));
  size = phase3_build_hello_router(code, sizeof(code), (uint64_t)(uintptr_t)&mod, (uint64_t)(uintptr_t)fake_thunk,
                                   PHASE2_TD_PROC_OFFSET);
  assert(size && size <= 0x200);
  v1 = load(code, size);
  reset(PHASE3_MODULE_ACTIVE);
  assert(call(v1, 2) == 0 && mod.hello_calls == 1 && mod.inflight == 0 && thunk_log.op == 2);
  reset(PHASE3_MODULE_ACTIVE);
  assert(call(v1, 3) == PHASE3_ENOSYS && thunk_log.calls == 0 && mod.inflight == 0);

  memset(code, 0, sizeof(code));
  size = phase3_build_hello_router_v2(code, sizeof(code), (uint64_t)(uintptr_t)&mod, (uint64_t)(uintptr_t)fake_thunk,
                                      PHASE2_TD_PROC_OFFSET);
  assert(size && size <= 0x200);
  v2 = load(code, size);
  /* op 2 exactly as before */
  reset(PHASE3_MODULE_ACTIVE);
  assert(call(v2, 2) == 0 && mod.hello_calls == 1 && mod.inflight == 0);
  assert(thunk_log.calls == 1 && thunk_log.op == 2 && thunk_log.ctx == (uint64_t)(uintptr_t)&mod.context &&
         thunk_log.td == (uint64_t)(uintptr_t)td_words);
  reset(PHASE3_MODULE_ACTIVE);
  thunk_log.result = 22;                                               /* module errno: returned, not counted */
  assert(call(v2, 2) == 22 && mod.hello_calls == 0 && mod.inflight == 0);
  for (uint32_t state = 0; state <= 10; ++state) {                     /* op 2 only in ACTIVE */
    if (state == PHASE3_MODULE_ACTIVE) continue;
    reset(state);
    assert(call(v2, 2) == PHASE3_ENOSYS && thunk_log.calls == 0 && mod.inflight == 0 && mod.hello_calls == 0);
  }
  /* op 3 only in FINALIZING, passes op 3, never counted as a hello call */
  reset(PHASE3_MODULE_FINALIZING);
  assert(call(v2, 3) == 0 && thunk_log.calls == 1 && thunk_log.op == 3 && mod.hello_calls == 0 && mod.inflight == 0);
  reset(PHASE3_MODULE_FINALIZING);
  thunk_log.result = 16;                                               /* EBUSY comes back unchanged */
  assert(call(v2, 3) == 16 && mod.inflight == 0);
  for (uint32_t state = 0; state <= 10; ++state) {
    if (state == PHASE3_MODULE_FINALIZING) continue;
    reset(state);
    assert(call(v2, 3) == PHASE3_ENOSYS && thunk_log.calls == 0 && mod.inflight == 0);
  }
  /* other ops, wrong generation, wrong process */
  for (uint32_t op = 0; op < 8; ++op) {
    if (op == 2 || op == 3) continue;
    reset(PHASE3_MODULE_ACTIVE);
    assert(call(v2, op) == PHASE3_ENOSYS && thunk_log.calls == 0 && mod.inflight == 0);
    reset(PHASE3_MODULE_FINALIZING);
    assert(call(v2, op) == PHASE3_ENOSYS && thunk_log.calls == 0 && mod.inflight == 0);
  }
  reset(PHASE3_MODULE_ACTIVE); mod.generation ^= 1;
  assert(call(v2, 2) == PHASE3_ENOSYS && thunk_log.calls == 0);
  reset(PHASE3_MODULE_FINALIZING); td_words[PHASE2_TD_PROC_OFFSET / 8] ^= 0x1000;
  assert(call(v2, 3) == PHASE3_ENOSYS && thunk_log.calls == 0 && mod.inflight == 0);
  /* the router must not corrupt callee-saved registers or the stack across many calls */
  reset(PHASE3_MODULE_ACTIVE);
  for (unsigned i = 0; i < 1000; ++i)
    assert(call(v2, 2) == 0);
  assert(mod.hello_calls == 1000 && mod.inflight == 0);
  printf("router-host: PASS\n");
  return 0;
}
