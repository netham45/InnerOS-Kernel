/* SPDX-License-Identifier: MIT */
/*
 * Where a buffer goes when the direct pool cannot place it in one piece, and how long a buffer that the guest's balloon should back waits for the balloon.
 * Pure functions of their inputs (no console call, no Mesa include) so deps/mesa/tests/radv-balloon-place.c runs the real order and the real wait against a
 * model of the pool, the guest, the core's balloon and gpud's policy.
 *
 * Order (radv_ps5_memory_alloc_bo): the direct pool; then, for a buffer the GPU reaches page by page, scattered direct pieces; then the guest's balloon (a chain of
 * 16 KiB lent groups, or ONE run for a buffer the renderer may export); then the flexible spill (VRAM -> GTT, amdgpu's overflow).  The balloon is a standing reserve
 * that gpud's policy keeps inflated (ps5_balloon_policy.h); an allocation used to take what was ready at that moment and nothing else, and the buffer that found the
 * reserve empty (the guest had held nothing for minutes: a pool that ran dry with a thrashing guest, BL4's first frame) died with the game.  It now waits for the
 * balloon, bounded: the demand is recorded the moment the reserve is short (the policy raises the target on its next tick, 250 ms), and the allocation keeps asking
 * while the core has agreed to a target that covers it and the guest keeps inflating, and gives up as soon as the core's kept target is below what is needed (the guest
 * is under pressure and wins: waiting would not help) or the guest stops making progress, and never waits longer than RADV_PS5_BALLOON_WAIT_MAX_MS.
 */
#ifndef RADV_PS5_PLACEMENT_H
#define RADV_PS5_PLACEMENT_H

#include <stdbool.h>
#include <stdint.h>

/* ---- the order ---- */

enum radv_ps5_placed { RADV_PS5_PLACED_NONE = 0, RADV_PS5_PLACED_SCATTER, RADV_PS5_PLACED_BALLOON, RADV_PS5_PLACED_SPILL };

struct radv_ps5_fallback_ops {
   void *ctx;
   bool (*scatter)(void *ctx);
   bool (*balloon)(void *ctx);
   bool (*spill)(void *ctx);
};

static inline enum radv_ps5_placed
radv_ps5_place_fallbacks(const struct radv_ps5_fallback_ops *ops, bool try_scatter, bool try_balloon)
{
   if (try_scatter && ops->scatter(ops->ctx))
      return RADV_PS5_PLACED_SCATTER;
   if (try_balloon && ops->balloon(ops->ctx))
      return RADV_PS5_PLACED_BALLOON;
   return ops->spill(ops->ctx) ? RADV_PS5_PLACED_SPILL : RADV_PS5_PLACED_NONE;
}

/* ---- the flexible spill ---- */

/* The flexible spill (VRAM -> GTT): bounded per buffer, in total, and by a floor of flexible memory it leaves free (the 4K swapchain images' room).  The per-buffer
 * bound was 16 MiB until BL4's 64 MiB vkd3d heaps died on a dry pool with 325 MB of flexible memory free; the total and the floor are unchanged. */
#define RADV_PS5_SPILL_MAX_BYTES (UINT64_C(64) << 20)
#define RADV_PS5_SPILL_MAX_LIVE (UINT64_C(128) << 20)
#define RADV_PS5_SPILL_FLEX_FLOOR (UINT64_C(256) << 20)

static inline bool
radv_ps5_spill_fits(uint64_t bytes, uint64_t flexible_available)
{
   return bytes <= RADV_PS5_SPILL_MAX_BYTES && flexible_available >= RADV_PS5_SPILL_FLEX_FLOOR + bytes;
}

/* ---- the wait ---- */

#define RADV_PS5_BALLOON_WAIT_MAX_MS 12000u  /* never longer than this; PS5WL_BALLOON_WAIT_MS overrides it (0 = do not wait).  A buffer that waits for a swap-bound guest to inflate lives; one that fails kills the game */
#define RADV_PS5_BALLOON_WAIT_ASK_MS 600u    /* the policy's tick is 250 ms: until the core has had a tick or two to answer, a short reserve is not a refusal */
#define RADV_PS5_BALLOON_WAIT_STALL_MS 4000u /* the guest held no more than before for this long: it is not inflating (a guest that reclaims to inflate moves in bursts) */
#define RADV_PS5_BALLOON_WAIT_POLL_US 10000u

enum radv_ps5_balloon_wait_verdict { RADV_PS5_BALLOON_WAIT_GO = 0, RADV_PS5_BALLOON_WAIT_SLEEP, RADV_PS5_BALLOON_WAIT_GIVE_UP };

struct radv_ps5_balloon_wait_state {
   bool started;
   uint64_t start_ms, progress_ms, best_have;
};

struct radv_ps5_balloon_wait_in {
   uint64_t now_ms;
   uint64_t max_ms;        /* RADV_PS5_BALLOON_WAIT_MAX_MS unless overridden; 0 = no wait */
   uint64_t have_bytes;    /* what the balloon can lend this buffer now: the groups the guest holds and has not lent; for a run, the longest ready stretch (RUNS) */
   uint64_t target_bytes;  /* the core's target (QUERY): what it has agreed to inflate to */
   uint64_t lent_bytes;    /* on loan to buffers already */
   uint64_t need_bytes;
};

static inline enum radv_ps5_balloon_wait_verdict
radv_ps5_balloon_wait_step(struct radv_ps5_balloon_wait_state *st, const struct radv_ps5_balloon_wait_in *in)
{
   if (in->have_bytes >= in->need_bytes)
      return RADV_PS5_BALLOON_WAIT_GO;
   if (!st->started) {
      st->started = true;
      st->start_ms = st->progress_ms = in->now_ms;
      st->best_have = in->have_bytes;
   }
   if (in->have_bytes > st->best_have) {
      st->best_have = in->have_bytes;
      st->progress_ms = in->now_ms;
   }
   const uint64_t elapsed = in->now_ms - st->start_ms;
   if (in->max_ms == 0 || elapsed >= in->max_ms)
      return RADV_PS5_BALLOON_WAIT_GIVE_UP;
   if (elapsed < RADV_PS5_BALLOON_WAIT_ASK_MS)
      return RADV_PS5_BALLOON_WAIT_SLEEP;
   if (in->target_bytes < in->lent_bytes + in->need_bytes)   /* the core kept less than this buffer needs: the guest is under pressure and wins */
      return RADV_PS5_BALLOON_WAIT_GIVE_UP;
   if (in->now_ms - st->progress_ms >= RADV_PS5_BALLOON_WAIT_STALL_MS)
      return RADV_PS5_BALLOON_WAIT_GIVE_UP;
   return RADV_PS5_BALLOON_WAIT_SLEEP;
}

/* The loop around the stepper, over the things it reads, so the model test runs the same loop the winsys does.  Returns true when the balloon can be asked
 * now (take the groups, or the run), false when it gave up; either way the demand has been recorded the first time the reserve was short. */
struct radv_ps5_balloon_wait_ops {
   void *ctx;
   bool (*query)(void *ctx, uint64_t *held_bytes, uint64_t *target_bytes);   /* the core's QUERY: the pages the guest holds and the target; false: no answer */
   bool (*runs)(void *ctx, uint64_t *stretch_bytes);                         /* the core's RUNS: the longest ready stretch; false: a core without runs (EINVAL) */
   uint64_t (*lent)(void *ctx);
   uint64_t (*now_ms)(void *ctx);
   void (*sleep_us)(void *ctx, unsigned microseconds);
   void (*demand)(void *ctx, uint64_t bytes);                                 /* ps5wl_radv_balloon_take_starved's counter */
   /* Around the sleeping part of the wait (from the first sleep until the loop ends): the embedder may let go of a lock this thread holds, so that a client waiting for memory
    * does not hold up the others (gpud's renderer lock, Mesa 0136).  pause returns a token (NULL: nothing was released), resume gets it back.  Both optional. */
   void *(*pause)(void *ctx);
   void (*resume)(void *ctx, void *token);
   void (*note)(void *ctx, bool gave_up, uint64_t waited_ms, uint64_t have, uint64_t target, uint64_t lent);
};

static inline bool
radv_ps5_balloon_wait_for(const struct radv_ps5_balloon_wait_ops *ops, uint64_t need_bytes, bool run, uint64_t max_ms)
{
   struct radv_ps5_balloon_wait_state st = {0};
   const uint64_t begun_ms = ops->now_ms(ops->ctx);
   bool demanded = false;
   void *paused = NULL;
   bool is_paused = false;
   for (;;) {
      uint64_t held = 0, target = 0, stretch = 0;
      const uint64_t lent = ops->lent(ops->ctx);
      if (!ops->query(ops->ctx, &held, &target))
         held = target = 0;
      struct radv_ps5_balloon_wait_in in = {.now_ms = ops->now_ms(ops->ctx), .max_ms = max_ms, .have_bytes = held > lent ? held - lent : 0,
                                            .target_bytes = target, .lent_bytes = lent, .need_bytes = need_bytes};
      if (run && in.have_bytes >= need_bytes) {
         if (!ops->runs(ops->ctx, &stretch))
            break;   /* a core without runs: GET_RUN fails the same way, and that is not demand (Mesa 0127) */
         in.have_bytes = stretch;
      }
      const enum radv_ps5_balloon_wait_verdict verdict = radv_ps5_balloon_wait_step(&st, &in);
      if (verdict == RADV_PS5_BALLOON_WAIT_GO)
         break;
      if (!demanded) {
         demanded = true;
         ops->demand(ops->ctx, need_bytes);
      }
      if (verdict == RADV_PS5_BALLOON_WAIT_GIVE_UP) {
         if (is_paused && ops->resume)
            ops->resume(ops->ctx, paused);
         ops->note(ops->ctx, true, in.now_ms - begun_ms, in.have_bytes, in.target_bytes, lent);
         return false;
      }
      if (!is_paused) {
         is_paused = true;
         paused = ops->pause ? ops->pause(ops->ctx) : NULL;
      }
      ops->sleep_us(ops->ctx, RADV_PS5_BALLOON_WAIT_POLL_US);
   }
   if (is_paused && ops->resume)
      ops->resume(ops->ctx, paused);
   if (demanded)
      ops->note(ops->ctx, false, ops->now_ms(ops->ctx) - begun_ms, 0, 0, 0);
   return true;
}

#endif
