/* Host test of loader patch 60 (re-init without reboot): drives the REAL reinit_run() from loader_reinit1060.h and the
 * REAL phase3_module_transition() against a fake kernel with failure injection. No PS5 contact.
 * Invariants checked after every scenario and every kill point:
 *   - the code block is written only while the module is FINALIZED, landings restored, counters zero, leaves writable;
 *   - a refused / failed FINI never touches the image; ambiguity quarantines and never overwrites;
 *   - FINALIZED/PREPARED are resumable; a killed run followed by a healthy run ends in a consistent state.
 * build: cc -DPHASE3_REINIT ... phase2_router1060.c phase3_module1060.c firmware_profile1060.c */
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

enum fini_mode { FINI_OK, FINI_BUSY, FINI_OTHER_ERRNO, FINI_ZERO_BUT_WRONG_RAX, FINI_NOT_ISSUED };

typedef struct {
  uint8_t mem[KMEM_SIZE];
  enum fini_mode fini;
  int landings_restored, leaves_writable;
  unsigned ops, kill_at, fail_landings_restore, fail_leaves, drain_clears_after, pauses, violations;
  unsigned fini_calls, image_writes;
  int inflight_after_fini;        /* module "thread still inside" after FINI */
  int stuck_inflight;             /* never clears */
  char events[64][40];
  unsigned event_count;
} fake_t;

static uint8_t file_bytes[0x600];
static phase3_blob_view_t view;

static int dead(fake_t *f) { return f->kill_at && ++f->ops >= f->kill_at; }
static int in_code(uint64_t a, size_t n) { return a + n > KBASE + CODE_OFF && a < KBASE + CODE_OFF + CODE_SIZE; }
static void ev(fake_t *f, const char *name)
{
  if (f->event_count < 64)
    snprintf(f->events[f->event_count++], 40, "%s", name);
}
static phase3_module_state_t *M(fake_t *f) { return (phase3_module_state_t *)(f->mem + MODULE_OFF); }
static phase2_router_global_t *G(fake_t *f) { return (phase2_router_global_t *)(f->mem + GLOBAL_OFF); }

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
  if (in_code(a, n)) {
    ++f->image_writes;
    if (M(f)->state != PHASE3_MODULE_FINALIZED || !f->landings_restored || !f->leaves_writable ||
        M(f)->inflight || G(f)->inflight)
      ++f->violations;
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
  switch (f->fini) {
  case FINI_OK: r->rax = PHASE3_FINI_RESULT; r->rdx = 0x5a5a; break;
  case FINI_BUSY: r->carry = 1; r->rax = PHASE3_EBUSY; break;
  case FINI_OTHER_ERRNO: r->carry = 1; r->rax = 22; break;
  case FINI_ZERO_BUT_WRONG_RAX: r->rax = 0; break;
  default: break;
  }
  if (f->fini == FINI_OK && (f->inflight_after_fini || f->stuck_inflight))
    M(f)->inflight = 1;
  return 0;
}

static int f_landings(void *c, int install)
{
  fake_t *f = c;
  ev(f, install ? "landings1" : "landings0");
  if (dead(f) || (!install && f->fail_landings_restore))
    return -1;
  f->landings_restored = !install;
  return 0;
}

static int f_leaves(void *c, int final)
{
  fake_t *f = c;
  ev(f, final ? "leaves1" : "leaves0");
  if (dead(f) || (f->fail_leaves && (final ? 2 : 1) == (int)f->fail_leaves))
    return -1;
  f->leaves_writable = !final;
  return 0;
}

static void f_pause(void *c, unsigned ms)
{
  fake_t *f = c;
  (void)ms;
  ev(f, "pause");
  if (++f->pauses >= f->drain_clears_after && !f->stuck_inflight)
    M(f)->inflight = 0;
}

static void f_mark(void *c, const char *n, uint64_t a, uint64_t b)
{
  (void)c; (void)n; (void)a; (void)b;
}

static const reinit_ops_t OPS = {NULL, f_read, f_write, f_call_fini, f_landings, f_leaves, f_pause, f_mark};
static reinit_env_t env;

static void setup(fake_t *f, uint32_t state)
{
  phase2_router_global_t *g = G(f);
  phase3_module_state_t *m = M(f);
  uint64_t code, st, pages;
  size_t journal;
  memset(f, 0, sizeof(*f));
  memset(f->mem + CODE_OFF, 0xee, CODE_SIZE);          /* the old image: must be wiped */
  f->landings_restored = state == PHASE3_MODULE_ACTIVE ? 0 : 0;
  f->leaves_writable = 0;                              /* installed: RX */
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
  m->image_address = KBASE + CODE_OFF + PHASE3_BLOB_IMAGE_OFFSET;
  m->image_size = IMAGE_SIZE;
  m->state = state;
  m->init_calls = state == PHASE3_MODULE_ACTIVE ? 1 : 0;
  m->hello_calls = state == PHASE3_MODULE_ACTIVE ? 3 : 0;
  f->drain_clears_after = 2;
}

static void snapshot_code(fake_t *f, uint8_t *copy) { memcpy(copy, f->mem + CODE_OFF, CODE_SIZE); }

static void expect_new_image(fake_t *f)
{
  const uint8_t *code = f->mem + CODE_OFF;
  const uint8_t *image = code + PHASE3_BLOB_IMAGE_OFFSET;
  assert(!memcmp(image, file_bytes + 0x200, 0x300));                  /* segment copied */
  for (uint64_t i = 0x300; i < IMAGE_SIZE; ++i)
    assert(image[i] == 0);                                            /* everything else zero: old image gone */
  assert(code[0] == 0x53 && code[0x200] == 0x53);                     /* both routers rebuilt (push rbx) */
  assert(M(f)->state == PHASE3_MODULE_PREPARED && !M(f)->init_calls && !M(f)->hello_calls && !M(f)->inflight);
  assert(M(f)->init_address == KBASE + CODE_OFF + 0x1000 + 0x10);
  assert(M(f)->dispatch_address == KBASE + CODE_OFF + 0x1000 + 0x40);
  assert(!memcmp(M(f)->digest, view.header.digest, 32));
  assert(M(f)->context.allowed_operations == ((1ULL << PHASE3_OPERATION_HELLO) | (1ULL << PHASE3_OPERATION_FINI)));
  assert(G(f)->cfi[2].installed_landing[0] == 0x48 && G(f)->cfi[3].installed_landing[1] == 0xb8);
  assert(!G(f)->quarantined && G(f)->state == PHASE2_ROUTER_LIVE);
}

static unsigned order_of(fake_t *f, const char *name, unsigned from)
{
  for (unsigned i = from; i < f->event_count; ++i)
    if (!strcmp(f->events[i], name)) return i;
  return ~0u;
}

int main(void)
{
  static fake_t fake, replay;
  uint8_t before[CODE_SIZE];
  unsigned total_ops;
  assert(PHASE3_MODULE_FINALIZING == 9 && PHASE3_MODULE_FINALIZED == 10);
  /* state machine additions */
  {
    phase3_module_state_t m = {0};
    m.state = PHASE3_MODULE_ACTIVE;
    assert(!phase3_module_transition(&m, PHASE3_MODULE_ACTIVE, PHASE3_MODULE_FINALIZING));
    assert(!phase3_module_transition(&m, PHASE3_MODULE_FINALIZING, PHASE3_MODULE_ACTIVE));
    assert(!phase3_module_transition(&m, PHASE3_MODULE_ACTIVE, PHASE3_MODULE_FINALIZING));
    assert(!phase3_module_transition(&m, PHASE3_MODULE_FINALIZING, PHASE3_MODULE_FINALIZED));
    assert(!phase3_module_transition(&m, PHASE3_MODULE_FINALIZED, PHASE3_MODULE_LOADED));
    assert(!phase3_module_transition(&m, PHASE3_MODULE_LOADED, PHASE3_MODULE_PREPARED));
    assert(!phase3_module_transition(&m, PHASE3_MODULE_PREPARED, PHASE3_MODULE_FINALIZED));
    /* forbidden shortcuts */
    assert(phase3_module_transition(&m, PHASE3_MODULE_FINALIZED, PHASE3_MODULE_PREPARED));
    assert(phase3_module_transition(&m, PHASE3_MODULE_FINALIZED, PHASE3_MODULE_ACTIVE));
    m.state = PHASE3_MODULE_ACTIVE;
    assert(phase3_module_transition(&m, PHASE3_MODULE_ACTIVE, PHASE3_MODULE_FINALIZED));
    assert(phase3_module_transition(&m, PHASE3_MODULE_ACTIVE, PHASE3_MODULE_LOADED));
    m.state = PHASE3_MODULE_FINALIZING;
    assert(phase3_module_transition(&m, PHASE3_MODULE_FINALIZING, PHASE3_MODULE_PREPARED));
  }
  /* the new blob: image_size 0x8000, one RX segment, init +0x10, dispatch +0x40 */
  memset(&view, 0, sizeof(view));
  for (size_t i = 0; i < sizeof(file_bytes); ++i)
    file_bytes[i] = (uint8_t)(0x40 + i);
  view.bytes = file_bytes;
  view.size = sizeof(file_bytes);
  view.header.image_size = IMAGE_SIZE;
  view.header.segment_count = 1;
  view.header.init_offset = 0x10;
  view.header.dispatch_offset = 0x40;
  memset(view.header.digest, 0x77, 32);
  view.segments[0] = (blob_segment_v1){.file_offset = 0x200, .image_offset = 0, .file_size = 0x300,
                                       .memory_size = IMAGE_SIZE, .alignment = 16, .permissions = PHASE3_SEG_R | PHASE3_SEG_X};
  env = (reinit_env_t){.global_address = KBASE + GLOBAL_OFF, .module_address = KBASE + MODULE_OFF, .blob = &view,
                       .drain_pause_ms = 1, .drain_tries = 8};
  reinit_ops_t ops = OPS;

  /* S1 happy path from ACTIVE */
  setup(&fake, PHASE3_MODULE_ACTIVE);
  ops.ctx = &fake;
  assert(reinit_run(&ops, &env) == REINIT_OK);
  expect_new_image(&fake);
  assert(fake.violations == 0 && fake.fini_calls == 1);
  {
    unsigned fini = order_of(&fake, "fini", 0), l0 = order_of(&fake, "landings0", fini), p = order_of(&fake, "pause", l0),
             v0 = order_of(&fake, "leaves0", p), v1 = order_of(&fake, "leaves1", v0), l1 = order_of(&fake, "landings1", v1);
    assert(fini < l0 && l0 < p && p < v0 && v0 < v1 && v1 < l1);       /* entries removed before any overwrite */
  }
  total_ops = fake.ops;
  (void)total_ops;

  /* S2..S5: FINI refusals never touch the image */
  static const struct { enum fini_mode mode; int status; uint32_t state; int quarantined; } refusals[] = {
    {FINI_BUSY, REINIT_FINI_REFUSED, PHASE3_MODULE_ACTIVE, 0},
    {FINI_NOT_ISSUED, REINIT_FINI_REFUSED, PHASE3_MODULE_ACTIVE, 0},
    {FINI_OTHER_ERRNO, REINIT_FINI_AMBIGUOUS, PHASE3_MODULE_FINALIZING, 1},
    {FINI_ZERO_BUT_WRONG_RAX, REINIT_FINI_AMBIGUOUS, PHASE3_MODULE_FINALIZING, 1},
  };
  for (unsigned i = 0; i < sizeof(refusals) / sizeof(refusals[0]); ++i) {
    setup(&fake, PHASE3_MODULE_ACTIVE);
    fake.fini = refusals[i].mode;
    ops.ctx = &fake;
    snapshot_code(&fake, before);
    assert(reinit_run(&ops, &env) == refusals[i].status);
    assert(!memcmp(before, fake.mem + CODE_OFF, CODE_SIZE) && fake.image_writes == 0);
    assert(M(&fake)->state == refusals[i].state && (M(&fake)->quarantined != 0) == refusals[i].quarantined);
    assert(order_of(&fake, "landings0", 0) == ~0u);                    /* entries untouched: still running */
    /* a later attempt after a quarantine is refused outright; after EBUSY it may be retried and succeed */
    fake.fini = FINI_OK;
    if (refusals[i].quarantined)
      assert(reinit_run(&ops, &env) == REINIT_REFUSED && fake.image_writes == 0);
    else {
      assert(reinit_run(&ops, &env) == REINIT_OK);
      expect_new_image(&fake);
    }
    assert(fake.violations == 0);
  }

  /* S6/S7: counters that never drain quarantine; counters that drain in time proceed */
  setup(&fake, PHASE3_MODULE_ACTIVE);
  fake.stuck_inflight = 1;
  ops.ctx = &fake;
  snapshot_code(&fake, before);
  assert(reinit_run(&ops, &env) == REINIT_DRAIN_FAILED);
  assert(M(&fake)->quarantined && fake.image_writes == 0 && !memcmp(before, fake.mem + CODE_OFF, CODE_SIZE));
  assert(fake.landings_restored);                                      /* module unreachable, pinned forever */
  setup(&fake, PHASE3_MODULE_ACTIVE);
  fake.inflight_after_fini = 1;
  fake.drain_clears_after = 4;
  ops.ctx = &fake;
  assert(reinit_run(&ops, &env) == REINIT_OK);
  expect_new_image(&fake);
  setup(&fake, PHASE3_MODULE_ACTIVE);
  fake.inflight_after_fini = 1;
  fake.drain_clears_after = 100;                                       /* cleared too late: tries exhausted */
  ops.ctx = &fake;
  assert(reinit_run(&ops, &env) == REINIT_DRAIN_FAILED && fake.image_writes == 0);

  /* S8: landings cannot be restored -> quarantine, image untouched */
  setup(&fake, PHASE3_MODULE_ACTIVE);
  fake.fail_landings_restore = 1;
  ops.ctx = &fake;
  snapshot_code(&fake, before);
  assert(reinit_run(&ops, &env) == REINIT_DRAIN_FAILED && M(&fake)->quarantined && fake.image_writes == 0);
  assert(!memcmp(before, fake.mem + CODE_OFF, CODE_SIZE));

  /* S9: PREPARED (never ran): no FINI call, still drained and re-published */
  setup(&fake, PHASE3_MODULE_PREPARED);
  ops.ctx = &fake;
  assert(reinit_run(&ops, &env) == REINIT_OK && fake.fini_calls == 0);
  expect_new_image(&fake);

  /* S10: leaf restore failure keeps FINALIZED and a retry completes; publish failure likewise */
  for (unsigned which = 1; which <= 2; ++which) {
    setup(&fake, PHASE3_MODULE_ACTIVE);
    fake.fail_leaves = which;
    ops.ctx = &fake;
    int st = reinit_run(&ops, &env);
    assert(st == (which == 1 ? REINIT_RESTORE_FAILED : REINIT_PUBLISH_FAILED));
    assert(M(&fake)->state == PHASE3_MODULE_FINALIZED && !M(&fake)->quarantined && fake.violations == 0);
    fake.fail_leaves = 0;
    assert(reinit_run(&ops, &env) == REINIT_OK);
    expect_new_image(&fake);
    assert(fake.fini_calls == 1);                                      /* resume does not call FINI again */
  }

  /* S11: preconditions */
  {
    void (*mut[4])(fake_t *) = {0};
    (void)mut;
    setup(&fake, PHASE3_MODULE_ACTIVE); G(&fake)->attachment_count = 1;
    G(&fake)->immutable_checksum = phase2_global_immutable_checksum(G(&fake));
    ops.ctx = &fake; assert(reinit_run(&ops, &env) == REINIT_REFUSED && fake.fini_calls == 0);
    setup(&fake, PHASE3_MODULE_ACTIVE); M(&fake)->quarantined = 1;
    ops.ctx = &fake; assert(reinit_run(&ops, &env) == REINIT_REFUSED && fake.fini_calls == 0);
    setup(&fake, PHASE3_MODULE_ACTIVE); M(&fake)->inflight = 1;
    ops.ctx = &fake; assert(reinit_run(&ops, &env) == REINIT_REFUSED && fake.fini_calls == 0);
    setup(&fake, PHASE3_MODULE_ACTIVE); M(&fake)->attached_proc = 0x1234;
    ops.ctx = &fake; assert(reinit_run(&ops, &env) == REINIT_REFUSED && fake.fini_calls == 0);
    setup(&fake, PHASE3_MODULE_FAILED);
    ops.ctx = &fake; assert(reinit_run(&ops, &env) == REINIT_REFUSED && fake.fini_calls == 0);
    setup(&fake, PHASE3_MODULE_ACTIVE); M(&fake)->magic = 0;
    ops.ctx = &fake; assert(reinit_run(&ops, &env) == REINIT_REFUSED);
    setup(&fake, PHASE3_MODULE_ACTIVE);
    view.header.image_size = IMAGE_SIZE - 0x1000;                      /* different image size: refused untouched */
    ops.ctx = &fake; snapshot_code(&fake, before);
    assert(reinit_run(&ops, &env) == REINIT_REFUSED && !memcmp(before, fake.mem + CODE_OFF, CODE_SIZE));
    view.header.image_size = IMAGE_SIZE;
  }

  /* S12: kill sweep. A run dies at every kernel operation; the console state must stay consistent, the image is
   * never written outside the FINALIZED window, and a healthy follow-up run either completes or refuses. */
  setup(&replay, PHASE3_MODULE_ACTIVE);
  ops.ctx = &replay;
  assert(reinit_run(&ops, &env) == REINIT_OK);
  total_ops = replay.ops + 50;      /* kill_at counts only when set; measure with a large kill point instead */
  for (unsigned kill = 1; kill < 400; ++kill) {
    setup(&fake, PHASE3_MODULE_ACTIVE);
    fake.kill_at = kill;
    ops.ctx = &fake;
    int st = reinit_run(&ops, &env);
    unsigned reached = fake.ops;
    assert(fake.violations == 0);
    uint32_t state = M(&fake)->state;
    int quarantined = M(&fake)->quarantined;
    fake.kill_at = 0;                                                   /* the console is still there: new loader process */
    fake.fini = FINI_OK;
    int again = reinit_run(&ops, &env);
    assert(fake.violations == 0);
    if (st == REINIT_OK) {
      assert(again == REINIT_REFUSED || again == REINIT_OK);           /* PREPARED can be re-initialised again */
      expect_new_image(&fake);
      if (reached < kill) break;                                        /* the whole run fits below the kill point */
      continue;
    }
    if (state == PHASE3_MODULE_ACTIVE && !quarantined)
      assert(again == REINIT_OK);                                       /* nothing happened or FINI refused: full run */
    else if (quarantined || state == PHASE3_MODULE_FINALIZING)
      assert(again == REINIT_REFUSED);                                  /* ambiguous: never overwritten */
    else
      assert(again == REINIT_OK);                                       /* FINALIZED/PREPARED: resumable */
    if (again == REINIT_OK)
      expect_new_image(&fake);
    if (st == REINIT_OK) break;
  }
  printf("reinit-host: PASS\n");
  return 0;
}
