#ifndef LKL_HOST_TIMER_LAYOUT_H
#define LKL_HOST_TIMER_LAYOUT_H

/* Freestanding (no includes): shared by host_internal.h, host_timer.c and the native layout test, which builds under -nostdinc. */
#define HOST_MAX_TIMERS 32u                       /* timer registry slots; the stall-dump shadows tm_due/tm_pending are sized the same */

#endif
