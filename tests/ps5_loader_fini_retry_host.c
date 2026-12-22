/* Host test of loader patch 99zsr (FINI called again while the core answers EBUSY): drives the REAL reinit_run() and reinit_run_soft() of the patched
 * loader_reinit1060.h and the REAL phase3_module_transition() against a fake kernel whose FINI answers EBUSY a scripted number of times.
 *   - EBUSY N times, then the result word: the run completes; every call found the module FINALIZING, every wait found it ACTIVE (a loader killed while
 *     it waits leaves what the next run expects); the image is written only after the accepted FINI;
 *   - EBUSY on every call: exactly REINIT_FINI_TRIES calls, status 61 (REINIT_FINI_REFUSED), image untouched, module ACTIVE and unquarantined;
 *   - a call that could not be issued: 61 at once, no wait; any other result after an EBUSY: quarantined (62), no further call;
 *   - each refusal names the FINI step the core last entered (header fini_step_off), ~0 when the header does not hold a usable offset.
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
#define STEP_OFF 0x1800ULL            /* lkl_keep.fini_step inside the image (the header names it) */

enum fini_mode { FINI_OK, FINI_BUSY, FINI_OTHER_ERRNO, FINI_NOT_ISSUED };

typedef struct {
  uint8_t mem[KMEM_SIZE];
  unsigned busy_calls;                /* the first busy_calls calls answer EBUSY, then `after` */
  enum fini_mode after;
  unsigned fini_calls, retry_waits, drain_pauses, image_writes, violations, landing_ops, busy_marks, gave_up;
  uint64_t busy_step[16];
} fake_t;

static uint8_t file_bytes[0x6000];
static phase3_blob_view_t view;

static phase3_module_state_t *M(fake_t *f) { return (phase3_module_state_t *)(f->mem + MODULE_OFF); }
static phase2_router_global_t *G(fake_t *f) { return (phase2_router_global_t *)(f->mem + GLOBAL_OFF); }
static uint64_t IMG(void) { return KBASE + CODE_OFF + PHASE3_BLOB_IMAGE_OFFSET; }
static uint8_t *img(fake_t *f) { return f->mem + CODE_OFF + PHASE3_BLOB_IMAGE_OFFSET; }

static int f_read(void *c, uint64_t a, void *d, size_t n)
{
  fake_t *f = c;
  if (a < KBASE || a - KBASE + n > KMEM_SIZE)
    return -1;
  memcpy(d, f->mem + (a - KBASE), n);
  return 0;
}

static int f_write(void *c, uint64_t a, const void *s, size_t n)
{
  fake_t *f = c;
  if (a < KBASE || a - KBASE + n > KMEM_SIZE)
    return -1;
  if (a + n > KBASE + CODE_OFF && a < KBASE + CODE_OFF + CODE_SIZE) {
    ++f->image_writes;
    if (M(f)->state != PHASE3_MODULE_FINALIZED)
      ++f->violations;
  }
  memcpy(f->mem + (a - KBASE), s, n);
  return 0;
}

static int f_call_fini(void *c, reinit_fini_result_t *r)
{
  fake_t *f = c;
  enum fini_mode mode = f->fini_calls < f->busy_calls ? FINI_BUSY : f->after;
  ++f->fini_calls;
  if (M(f)->state != PHASE3_MODULE_FINALIZING)          /* the router admits op 3 only in FINALIZING */
    ++f->violations;
  if (mode == FINI_NOT_ISSUED)
    return -1;
  r->entered = 1;
  if (mode == FINI_OK) { r->rax = PHASE3_FINI_RESULT; r->rdx = 0x5a5a; }
  else if (mode == FINI_BUSY) { r->carry = 1; r->rax = PHASE3_EBUSY; r->rdx = 0; }   /* the kernel's error return leaves rdx as the caller passed it */
  else { r->carry = 1; r->rax = 22; }
  return 0;
}

static int f_landings(void *c, int install) { fake_t *f = c; (void)install; ++f->landing_ops; return 0; }
static int f_leaves(void *c, int final) { fake_t *f = c; (void)final; ++f->landing_ops; return 0; }
static void f_pause(void *c, unsigned ms)
{
  fake_t *f = c;
  if (ms == REINIT_FINI_RETRY_PAUSE_MS) {
    ++f->retry_waits;
    if (M(f)->state != PHASE3_MODULE_ACTIVE || M(f)->quarantined)   /* a loader killed now must leave a resumable module */
      ++f->violations;
  } else {
    ++f->drain_pauses;
  }
}
static void f_mark(void *c, const char *n, uint64_t a, uint64_t b)
{
  fake_t *f = c;
  if (!strcmp(n, "reinit-fini-busy")) {
    assert(a == f->busy_marks + 1 && a < 16);
    f->busy_step[f->busy_marks++] = b;
  } else if (!strcmp(n, "reinit-fini-wait")) {
    assert(a == f->busy_marks && b == REINIT_FINI_TRIES);           /* the wait follows the refusal it waits for */
  } else if (!strcmp(n, "reinit-fini-gave-up")) {
    assert(a == REINIT_FINI_TRIES);
    ++f->gave_up;
  }
}
static int f_page_rw(void *c, uint64_t va) { (void)c; (void)va; return 1; }

static reinit_ops_t OPS = {NULL, f_read, f_write, f_call_fini, f_landings, f_leaves, f_pause, f_mark};
static reinit_ops_t SOFT_OPS = {NULL, f_read, f_write, f_call_fini, NULL, NULL, f_pause, f_mark};
static reinit_env_t env;

static void setup(fake_t *f, unsigned busy_calls, enum fini_mode after, uint32_t step)
{
  phase2_router_global_t *g = G(f);
  phase3_module_state_t *m = M(f);
  uint64_t code, st, pages, total = 0x6000, step_off = STEP_OFF;
  size_t journal;
  memset(f, 0, sizeof(*f));
  f->busy_calls = busy_calls;
  f->after = after;
  memset(f->mem + CODE_OFF, 0xee, CODE_SIZE);
  memcpy(img(f) + 40, &total, 8);                     /* lkl_blob_header.total_size */
  memcpy(img(f) + 248, &step_off, 8);                 /* lkl_blob_header.fini_step_off */
  memcpy(img(f) + STEP_OFF, &step, 4);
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
  m->state = PHASE3_MODULE_ACTIVE;
  m->init_calls = 1;
  m->hello_calls = 3;
  memcpy(m->digest, view.header.digest, 32);
}

typedef int (*run_fn)(fake_t *f);
static int run_full(fake_t *f) { OPS.ctx = f; return reinit_run(&OPS, &env); }
static int run_soft(fake_t *f) { SOFT_OPS.ctx = f; return reinit_run_soft(&SOFT_OPS, &env, f_page_rw); }

static void scenarios(run_fn run, int soft)
{
  static fake_t f;
  uint8_t before[CODE_SIZE];

  /* the previous session is still stopping: EBUSY three times (the core's HALT step, 5), then the result word */
  setup(&f, 3, FINI_OK, 5);
  assert(run(&f) == REINIT_OK);
  assert(f.fini_calls == 4 && f.retry_waits == 3 && f.busy_marks == 3 && !f.gave_up && !f.violations);
  for (unsigned i = 0; i < 3; ++i)
    assert(f.busy_step[i] == 5);
  assert(M(&f)->state == PHASE3_MODULE_PREPARED && !M(&f)->quarantined && f.image_writes);
  assert(soft ? !f.landing_ops : f.landing_ops != 0);

  /* it never stops: bounded, then the old refusal; nothing written, the module still runs and a later run may try again */
  setup(&f, ~0u, FINI_OK, 12);
  memcpy(before, f.mem + CODE_OFF, CODE_SIZE);
  assert(run(&f) == REINIT_FINI_REFUSED);
  assert(f.fini_calls == REINIT_FINI_TRIES && f.retry_waits == REINIT_FINI_TRIES - 1 && f.busy_marks == REINIT_FINI_TRIES && f.gave_up == 1);
  assert(f.busy_step[REINIT_FINI_TRIES - 1] == 12 && !f.violations && !f.image_writes && !f.landing_ops && !f.drain_pauses);
  assert(!memcmp(before, f.mem + CODE_OFF, CODE_SIZE));
  assert(M(&f)->state == PHASE3_MODULE_ACTIVE && !M(&f)->quarantined && !G(&f)->quarantined);
  f.busy_calls = 0;
  f.fini_calls = 0;
  assert(run(&f) == REINIT_OK && f.fini_calls == 1 && !f.violations);

  /* the call could not be issued: refused at once, no wait */
  setup(&f, 0, FINI_NOT_ISSUED, 0);
  assert(run(&f) == REINIT_FINI_REFUSED);
  assert(f.fini_calls == 1 && !f.retry_waits && !f.busy_marks && M(&f)->state == PHASE3_MODULE_ACTIVE && !M(&f)->quarantined);

  /* EBUSY, then an answer that is neither EBUSY nor the result word: quarantined, no further call, nothing written */
  setup(&f, 1, FINI_OTHER_ERRNO, 8);
  assert(run(&f) == REINIT_FINI_AMBIGUOUS);
  assert(f.fini_calls == 2 && f.retry_waits == 1 && M(&f)->quarantined && G(&f)->quarantined && !f.image_writes && !f.violations);

  /* the header does not hold a usable fini_step offset (an offset inside the header, unaligned, past total_size): the step reads as unknown */
  static const uint64_t bad_offsets[] = {0x100, STEP_OFF + 2, 0x6000};
  for (unsigned i = 0; i < sizeof(bad_offsets) / sizeof(bad_offsets[0]); ++i) {
    setup(&f, 1, FINI_OK, 5);
    memcpy(img(&f) + 248, &bad_offsets[i], 8);
    assert(run(&f) == REINIT_OK && f.busy_marks == 1 && f.busy_step[0] == ~0ULL);
  }
}

int main(void)
{
  for (unsigned i = 0; i < sizeof(file_bytes); ++i) file_bytes[i] = (uint8_t)(i * 7 + 1);
  memset(&view, 0, sizeof(view));
  view.bytes = file_bytes;
  view.size = sizeof(file_bytes);
  view.header.image_size = IMAGE_SIZE;
  view.header.init_offset = 0x2010;
  view.header.dispatch_offset = 0x2040;
  view.header.segment_count = 3;
  view.header.digest[0] = 0xd1; view.header.digest[31] = 0x9e;
  view.segments[0] = (blob_segment_v1){0x0000, 0x0000, 0x2000, 0x2000, 0x1000, PHASE3_SEG_R | PHASE3_SEG_W};
  view.segments[1] = (blob_segment_v1){0x2000, 0x2000, 0x2000, 0x3000, 0x1000, PHASE3_SEG_R | PHASE3_SEG_X};
  view.segments[2] = (blob_segment_v1){0x4000, 0x5000, 0x2000, 0x3000, 0x1000, PHASE3_SEG_R | PHASE3_SEG_W};
  env.blob = &view;
  env.global_address = KBASE + GLOBAL_OFF;
  env.module_address = KBASE + MODULE_OFF;
  env.drain_pause_ms = 1;
  env.drain_tries = 8;
  scenarios(run_full, 0);
  scenarios(run_soft, 1);
  printf("fini-retry-host: PASS\n");
  return 0;
}
