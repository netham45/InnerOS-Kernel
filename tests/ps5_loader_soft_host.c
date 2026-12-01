/* Host test of loader patch 99zs (PHASE3_REINIT_SOFT): drives the REAL reinit_run_soft() from the patched loader_reinit1060.h and the REAL phase3_module_transition() against a fake kernel.
 * Invariants checked in every scenario and at every kill point:
 *   - o->landings and o->leaves are NEVER called (tripwires): no landing write, no leaf write, no sync;
 *   - only the writable segments are written, only while the module is FINALIZED, counters zero; the executable segment and the router page are bit-for-bit untouched;
 *   - a different digest, a page that is not present+writable+NX, a refused or ambiguous FINI and a stuck drain write nothing;
 *   - FINALIZED is resumable: a killed run followed by a healthy run ends PREPARED with data equal to the blob's initial data.
 * build: cc -DPHASE3_REINIT -DPHASE3_REINIT_SOFT ... phase2_router1060.c phase3_module1060.c firmware_profile1060.c */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "loader_reinit1060.h"

#define KBASE 0xffffffffa0000000ULL
#define GLOBAL_OFF 0x0000ULL
#define MODULE_OFF 0x1000ULL
#define CODE_OFF 0x10000ULL
#define IMAGE_SIZE 0x8000ULL
#define CODE_SIZE 0x9000ULL
#define KMEM_SIZE 0x20000ULL
/* image layout: [0,0x2000) RW (header + keep), [0x2000,0x5000) RX code, [0x5000,0x7000) RW data (0x1000 file bytes + zero tail), [0x7000,0x8000) RW bss */

enum fini_mode { FINI_OK, FINI_BUSY, FINI_OTHER_ERRNO, FINI_NOT_ISSUED };

typedef struct {
  uint8_t mem[KMEM_SIZE];
  enum fini_mode fini;
  unsigned ops, kill_at, pauses, drain_clears_after, fini_calls, tripwires, violations, rw_writes, ro_writes, bad_page;
  int stuck_inflight;
  char events[64][40];
  unsigned event_count;
} fake_t;

static uint8_t file_bytes[0x6000];
static phase3_blob_view_t view;

static int dead(fake_t *f) { return f->kill_at && ++f->ops >= f->kill_at; }
static void ev(fake_t *f, const char *name) { if (f->event_count < 64) snprintf(f->events[f->event_count++], 40, "%s", name); }
static phase3_module_state_t *M(fake_t *f) { return (phase3_module_state_t *)(f->mem + MODULE_OFF); }
static phase2_router_global_t *G(fake_t *f) { return (phase2_router_global_t *)(f->mem + GLOBAL_OFF); }
static uint64_t IMG(void) { return KBASE + CODE_OFF + PHASE3_BLOB_IMAGE_OFFSET; }
static int in_rw(uint64_t off) { return off < 0x2000 || (off >= 0x5000 && off < 0x8000); }

static int f_read(void *c, uint64_t a, void *d, size_t n)
{
  fake_t *f = c;
  if (dead(f) || a < KBASE || a - KBASE + n > KMEM_SIZE)
    return -1;
  memcpy(d, f->mem + (a - KBASE), n);
  return 0;
}

static int f_write(void *c, uint64_t a, const void *s, size_t n)
{
  fake_t *f = c;
  if (dead(f) || a < KBASE || a - KBASE + n > KMEM_SIZE)
    return -1;
  if (a + n > KBASE + CODE_OFF && a < KBASE + CODE_OFF + CODE_SIZE) {             /* a write into the code block */
    uint64_t off = a - IMG();
    if (a < IMG() || off + n > IMAGE_SIZE || !in_rw(off) || !in_rw(off + n - 1)) {
      ++f->ro_writes;                                                              /* router page or the executable segment: never */
      ++f->violations;
    } else {
      ++f->rw_writes;
      if (M(f)->state != PHASE3_MODULE_FINALIZED || M(f)->inflight || G(f)->inflight)
        ++f->violations;
    }
  }
  memcpy(f->mem + (a - KBASE), s, n);
  return 0;
}

static int f_call_fini(void *c, reinit_fini_result_t *r)
{
  fake_t *f = c;
  ev(f, "fini");
  ++f->fini_calls;
  if (dead(f) || f->fini == FINI_NOT_ISSUED)
    return -1;
  r->entered = 1;
  if (f->fini == FINI_OK) { r->rax = PHASE3_FINI_RESULT; r->rdx = 0x5a5a; M(f)->inflight = 1; }
  else if (f->fini == FINI_BUSY) { r->carry = 1; r->rax = PHASE3_EBUSY; }
  else { r->carry = 1; r->rax = 22; }
  return 0;
}

static int f_tripwire_landings(void *c, int install) { fake_t *f = c; (void)install; ++f->tripwires; ev(f, "LANDINGS"); return -1; }
static int f_tripwire_leaves(void *c, int final) { fake_t *f = c; (void)final; ++f->tripwires; ev(f, "LEAVES"); return -1; }
static void f_pause(void *c, unsigned ms) { fake_t *f = c; (void)ms; ev(f, "pause"); if (++f->pauses >= f->drain_clears_after && !f->stuck_inflight) M(f)->inflight = 0; }
static void f_mark(void *c, const char *n, uint64_t a, uint64_t b) { fake_t *f = c; (void)a; (void)b; ev(f, n); }
static int f_page_rw(void *c, uint64_t va)
{
  fake_t *f = c;
  uint64_t off = va - IMG();
  if (f->bad_page && off == f->bad_page)
    return 0;
  return in_rw(off);
}

static reinit_ops_t OPS = {NULL, f_read, f_write, f_call_fini, f_tripwire_landings, f_tripwire_leaves, f_pause, f_mark};
static reinit_env_t env;

static void setup(fake_t *f, uint32_t state)
{
  phase2_router_global_t *g = G(f);
  phase3_module_state_t *m = M(f);
  uint64_t code, st, pages;
  size_t journal;
  memset(f, 0, sizeof(*f));
  memset(f->mem + CODE_OFF, 0xee, CODE_SIZE);          /* the old image: router page and RX segment must survive, data must be replaced */
  g->magic = PHASE2_GLOBAL_MAGIC;
  g->generation = PHASE2_GENERATION;
  g->code_address = KBASE + CODE_OFF;
  g->code_size = CODE_SIZE;
  g->state_address = KBASE + 0x4000;
  g->clone_address = KBASE + 0x8000;
  g->clone_size = PHASE2_CLONE_SIZE;
  assert(!phase3_prealloc_layout(IMAGE_SIZE, &code, &st, &pages, &journal) && code == CODE_SIZE);
  g->state_size = st;
  g->owner_magic = PHASE2_OWNER_MAGIC;
  g->state = PHASE2_ROUTER_LIVE;
  for (unsigned i = 0; i < FW1060_CFI_PAIR_COUNT; ++i) {
    g->cfi[i].thunk = KBASE + 0x100000 + i * 0x100;
    g->cfi[i].landing = KBASE + 0x200000 + i * 0x100;
    memset(g->cfi[i].saved_landing, 0xcc, FW1060_LANDING_BYTES);
    memset(g->cfi[i].installed_landing, 0x11, FW1060_LANDING_BYTES);
    g->cfi[i].owned = 1;
  }
  g->immutable_checksum = phase2_global_immutable_checksum(g);
  assert(!phase2_global_validate(g));
  m->magic = REINIT_MODULE_MAGIC;
  m->generation = PHASE3_GENERATION;
  m->image_address = IMG();
  m->image_size = IMAGE_SIZE;
  m->state = state;
  m->init_calls = 1;
  m->hello_calls = 3;
  memcpy(m->digest, view.header.digest, 32);
  f->drain_clears_after = 2;
}

static unsigned ev_idx(fake_t *f, const char *name)
{
  for (unsigned i = 0; i < f->event_count; ++i)
    if (!strcmp(f->events[i], name)) return i;
  return ~0u;
}

static void expect_data_fresh(fake_t *f)
{
  const uint8_t *img = f->mem + CODE_OFF + PHASE3_BLOB_IMAGE_OFFSET;
  assert(!memcmp(img, file_bytes + 0x0000, 0x2000));                          /* seg0 = file bytes */
  assert(!memcmp(img + 0x5000, file_bytes + 0x4000, 0x1000));                 /* seg2 file part */
  for (uint64_t i = 0x6000; i < 0x8000; ++i) assert(img[i] == 0);             /* the zero tail and bss are zero again */
  for (uint64_t i = 0x2000; i < 0x5000; ++i) assert(img[i] == 0xee);          /* the executable segment is bit-for-bit what it was */
  assert(M(f)->state == PHASE3_MODULE_PREPARED && !M(f)->init_calls && !M(f)->hello_calls && !M(f)->inflight && !M(f)->attached_proc);
  assert(!G(f)->quarantined && G(f)->state == PHASE2_ROUTER_LIVE);
  for (uint64_t i = 0; i < 0x1000; ++i) assert(f->mem[CODE_OFF + i] == 0xee); /* the router page too */
}

int main(void)
{
  static fake_t f, replay;
  unsigned total_ops;
  OPS.ctx = &f;
  memset(file_bytes, 0, sizeof(file_bytes));
  for (unsigned i = 0; i < sizeof(file_bytes); ++i) file_bytes[i] = (uint8_t)(i * 7 + 1);
  memset(&view, 0, sizeof(view));
  view.bytes = file_bytes;
  view.size = sizeof(file_bytes);
  view.header.image_size = IMAGE_SIZE;
  view.header.segment_count = 4;
  view.header.digest[0] = 0xd1; view.header.digest[31] = 0x9e;
  view.segments[0] = (blob_segment_v1){0x0000, 0x0000, 0x2000, 0x2000, 0x1000, PHASE3_SEG_R | PHASE3_SEG_W};
  view.segments[1] = (blob_segment_v1){0x2000, 0x2000, 0x2000, 0x3000, 0x1000, PHASE3_SEG_R | PHASE3_SEG_X};
  view.segments[2] = (blob_segment_v1){0x4000, 0x5000, 0x1000, 0x2000, 0x1000, PHASE3_SEG_R | PHASE3_SEG_W};
  view.segments[3] = (blob_segment_v1){0x5000, 0x7000, 0x0000, 0x1000, 0x1000, PHASE3_SEG_R | PHASE3_SEG_W};
  env.blob = &view;
  env.global_address = KBASE + GLOBAL_OFF;
  env.module_address = KBASE + MODULE_OFF;
  env.drain_pause_ms = 1;
  env.drain_tries = 8;

  /* 1. ACTIVE, same blob: FINI -> drain -> fresh data -> PREPARED; tripwires silent */
  OPS.ctx = &f; setup(&f, PHASE3_MODULE_ACTIVE);
  memset(f.mem + CODE_OFF + PHASE3_BLOB_IMAGE_OFFSET + 0x5000, 0xaa, 0x3000);   /* stale data of the finished session */
  assert(reinit_run_soft(&OPS, &env, f_page_rw) == REINIT_OK);
  assert(f.fini_calls == 1 && !f.tripwires && !f.violations && !f.ro_writes && f.rw_writes);
  assert(ev_idx(&f, "fini") < ev_idx(&f, "reinit-finalized") && ev_idx(&f, "reinit-finalized") < ev_idx(&f, "reinit-soft-prepared"));
  expect_data_fresh(&f);

  /* Clean HALT leaves the module ACTIVE; if the next loader is interrupted
   * after it resets data but before attached INIT, PREPARED has zero calls.
   * A subsequent same-blob launch must finish that transition without FINI. */
  OPS.ctx = &f; setup(&f, PHASE3_MODULE_PREPARED);
  M(&f)->init_calls = M(&f)->hello_calls = 0;
  memset(f.mem + CODE_OFF + PHASE3_BLOB_IMAGE_OFFSET + 0x5000, 0xaa, 0x3000);
  assert(reinit_run_soft(&OPS, &env, f_page_rw) == REINIT_OK);
  assert(!f.fini_calls && f.pauses >= 2 && !f.tripwires && !f.violations);
  expect_data_fresh(&f);
  assert(reinit_run_soft(&OPS, &env, f_page_rw) == REINIT_OK);
  assert(!f.fini_calls && !f.tripwires && !f.violations);
  assert(!phase3_module_transition(M(&f), PHASE3_MODULE_PREPARED, PHASE3_MODULE_REGISTERED));
  assert(!phase3_module_transition(M(&f), PHASE3_MODULE_REGISTERED, PHASE3_MODULE_INITIALIZING));
  assert(!phase3_module_transition(M(&f), PHASE3_MODULE_INITIALIZING, PHASE3_MODULE_INITIALIZED));
  M(&f)->init_calls = 1;
  assert(!phase3_module_transition(M(&f), PHASE3_MODULE_INITIALIZED, PHASE3_MODULE_ACTIVE));
  assert(reinit_run_soft(&OPS, &env, f_page_rw) == REINIT_OK);
  assert(f.fini_calls == 1 && !f.tripwires && !f.violations);
  expect_data_fresh(&f);
  total_ops = 0;

  /* 2. a different digest: refused, nothing written, no FINI */
  OPS.ctx = &f; setup(&f, PHASE3_MODULE_ACTIVE); f.mem[MODULE_OFF + offsetof(phase3_module_state_t, digest)] ^= 1;
  assert(reinit_run_soft(&OPS, &env, f_page_rw) == REINIT_REFUSED && !f.fini_calls && !f.rw_writes && !f.tripwires);

  /* 3. a page that is not present+writable+NX anywhere in a writable segment: refused BEFORE FINI, nothing written */
  for (uint64_t bad = 0; bad < IMAGE_SIZE; bad += 0x1000) {
    if (!in_rw(bad)) continue;
    OPS.ctx = &f; setup(&f, PHASE3_MODULE_ACTIVE); f.bad_page = bad ? bad : 0x1;   /* offset 0 cannot be expressed as "set": use a distinct page test below */
    if (bad == 0) { f.bad_page = 0; continue; }
    assert(reinit_run_soft(&OPS, &env, f_page_rw) == REINIT_REFUSED && !f.fini_calls && !f.rw_writes && !f.tripwires);
  }
  OPS.ctx = &f; setup(&f, PHASE3_MODULE_PREPARED);
  M(&f)->init_calls = M(&f)->hello_calls = 0; f.bad_page = 0x5000;
  assert(reinit_run_soft(&OPS, &env, f_page_rw) == REINIT_REFUSED && !f.rw_writes && !f.fini_calls);

  /* 4. FINI busy: ACTIVE restored, data untouched; other errno / not issued: quarantine or refusal, never a write */
  OPS.ctx = &f; setup(&f, PHASE3_MODULE_ACTIVE); f.fini = FINI_BUSY;
  assert(reinit_run_soft(&OPS, &env, f_page_rw) == REINIT_FINI_REFUSED && M(&f)->state == PHASE3_MODULE_ACTIVE && !f.rw_writes && !f.tripwires);
  OPS.ctx = &f; setup(&f, PHASE3_MODULE_ACTIVE); f.fini = FINI_OTHER_ERRNO;
  assert(reinit_run_soft(&OPS, &env, f_page_rw) == REINIT_FINI_AMBIGUOUS && M(&f)->quarantined && G(&f)->quarantined && !f.rw_writes && !f.tripwires);
  OPS.ctx = &f; setup(&f, PHASE3_MODULE_ACTIVE); f.fini = FINI_NOT_ISSUED;
  assert(reinit_run_soft(&OPS, &env, f_page_rw) == REINIT_FINI_REFUSED && M(&f)->state == PHASE3_MODULE_ACTIVE && !f.rw_writes);

  /* 5. the module never drains: quarantined, nothing written */
  OPS.ctx = &f; setup(&f, PHASE3_MODULE_ACTIVE); f.stuck_inflight = 1;
  assert(reinit_run_soft(&OPS, &env, f_page_rw) == REINIT_DRAIN_FAILED && M(&f)->quarantined && !f.rw_writes && !f.tripwires);

  /* 6. A PREPARED module with evidence of an unfinished INIT is unsafe. */
  OPS.ctx = &f; setup(&f, PHASE3_MODULE_PREPARED);
  assert(reinit_run_soft(&OPS, &env, f_page_rw) == REINIT_REFUSED && !f.rw_writes && !f.fini_calls);
  OPS.ctx = &f; setup(&f, PHASE3_MODULE_PREPARED); M(&f)->init_calls = 0;
  assert(reinit_run_soft(&OPS, &env, f_page_rw) == REINIT_REFUSED && !f.rw_writes && !f.fini_calls);
  OPS.ctx = &f; setup(&f, PHASE3_MODULE_PREPARED); M(&f)->hello_calls = 0;
  assert(reinit_run_soft(&OPS, &env, f_page_rw) == REINIT_REFUSED && !f.rw_writes && !f.fini_calls);
  OPS.ctx = &f; setup(&f, PHASE3_MODULE_PREPARED); M(&f)->init_calls = M(&f)->hello_calls = 0; M(&f)->reserved = 1;
  assert(reinit_run_soft(&OPS, &env, f_page_rw) == REINIT_REFUSED && !f.rw_writes && !f.fini_calls);
  OPS.ctx = &f; setup(&f, PHASE3_MODULE_INITIALIZED);
  assert(reinit_run_soft(&OPS, &env, f_page_rw) == REINIT_REFUSED && !f.rw_writes && !f.fini_calls);
  OPS.ctx = &f; setup(&f, PHASE3_MODULE_FINALIZING);
  assert(reinit_run_soft(&OPS, &env, f_page_rw) == REINIT_REFUSED && !f.rw_writes && !f.fini_calls);
  OPS.ctx = &f; setup(&f, PHASE3_MODULE_ACTIVE); M(&f)->quarantined = 1;
  assert(reinit_run_soft(&OPS, &env, f_page_rw) == REINIT_REFUSED && !f.rw_writes && !f.fini_calls);

  /* 7. FINALIZED resumes without a second FINI */
  OPS.ctx = &f; setup(&f, PHASE3_MODULE_FINALIZED);
  assert(reinit_run_soft(&OPS, &env, f_page_rw) == REINIT_OK && !f.fini_calls && !f.tripwires);
  expect_data_fresh(&f);

  /* 8. kill sweep: the process dies at every kernel access; a healthy second run always finishes with fresh data and a consistent module; the violations counter stays 0 throughout */
  OPS.ctx = &replay; setup(&replay, PHASE3_MODULE_ACTIVE);
  assert(reinit_run_soft(&OPS, &env, f_page_rw) == REINIT_OK);
  OPS.ctx = &f;
  for (unsigned kill = 1; kill < 400; ++kill) {
    unsigned st;
    setup(&f, PHASE3_MODULE_ACTIVE);
    memset(f.mem + CODE_OFF + PHASE3_BLOB_IMAGE_OFFSET + 0x5000, 0xaa, 0x3000);
    f.kill_at = kill;
    st = (unsigned)reinit_run_soft(&OPS, &env, f_page_rw);
    f.kill_at = 0; f.ops = 0;
    assert(!f.violations && !f.tripwires);
    if (st == REINIT_OK) { total_ops = kill; expect_data_fresh(&f); break; }
    if (M(&f)->quarantined) continue;                                   /* quarantine is a legal terminal state of an ambiguous kill */
    if (M(&f)->state == PHASE3_MODULE_FINALIZING) {                      /* killed between FINI and the FINALIZED write: refused by the same rule as reinit_run (needs recovery), never written */
      f.fini_calls = 0;
      assert(reinit_run_soft(&OPS, &env, f_page_rw) == REINIT_REFUSED && !f.rw_writes && !f.fini_calls && !f.tripwires);
      continue;
    }
    if (M(&f)->state == PHASE3_MODULE_ACTIVE || M(&f)->state == PHASE3_MODULE_FINALIZED) {
      f.fini = FINI_OK; f.drain_clears_after = 2; f.pauses = 0;
      st = (unsigned)reinit_run_soft(&OPS, &env, f_page_rw);
      assert(st == REINIT_OK && !f.violations && !f.tripwires);
      expect_data_fresh(&f);
    }
  }
  assert(total_ops > 20);
  printf("soft-host: PASS (%u kernel accesses in a full run)\n", total_ops);
  return 0;
}
