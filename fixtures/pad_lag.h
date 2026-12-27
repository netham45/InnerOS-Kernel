/* What pad_lag.c (guest) and pad_lag_host.c (FreeBSD) agree on. */
#ifndef PAD_LAG_H
#define PAD_LAG_H

#define PAD_LAG_PAD   "Pad Lag Controller"
#define PAD_LAG_MOUSE "Pad Lag Mouse"
/* A report's time: 31 bits of the time stamp counter, about 0.3 us a step, over 10 minutes until it starts again.  Never 0, which a mouse does not report. */
#define PAD_LAG_PERIOD_US 4000                  /* between two reports of a device: the compositor's rhythm */
#define PAD_LAG_SHIFT 10
#define PAD_LAG_STAMP(tsc) ((int32_t)((tsc) >> PAD_LAG_SHIFT & 0x7fffffff) | 1)

#endif
