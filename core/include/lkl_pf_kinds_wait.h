/* Wait spans join on (tid,t,d). Deltas are unsigned and saturating:
 * all ones = missing, all ones minus one = overflow; the tail uses 16 ns units.
 * WAIT_OUT object is raw arg0 except ioctl (request high32, fd low32) and
 * legacy futex (raw op high16, uaddr low48); full arguments join SYS_ARGS.
 */
PF_KIND(WAIT_OUT, 0x200, "t=block; d=block to continuation; a=state[31:0], class[39:32] (0 block,1 direct,2 runnable,3 bind), CPU[47:40], ia32[48], syscall nr[63:49] (32767 missing); b=caller PC; c=wait object")
PF_KIND(SEM_GRANT, 0x20b, "a=native semaphore; b=dispatching BSD TID; c=0; tid=recipient BSD TID")
PF_KIND(FUTEX_KEY, 0x20d, "a=actual uaddr including waitv member; b=internal futex flags; c=access (0 read,1 write)")
PF_KIND(HOST_MUTEX_WAIT, 0x210, "a=LKL host mutex; b=waiter BSD TID high32, result low32 (0 acquired,1 DEAD); c=owner native thread pointer at first sleep (0 unknown)")
PF_KIND(HOST_WORD_WAIT, 0x211, "a=wait word; b=waiter BSD TID high32, result low32 (0 changed,1 DEAD,2 timeout,3 signal); c=expected word value")
PF_KIND(HOST_SLEEP, 0x212, "a=BSD sleep channel; b=waiter BSD TID high32, native _sleep result low32; c=BSD sleep interlock")
PF_KIND(HOST_BSD_MUTEX, 0x213, "a=BSD mutex lock word; b=waiter BSD TID high32; c=observed owner native thread pointer; span is contended acquire, not necessarily sleep")
PF_KIND(HOST_WAIT_WAKE, 0x214, "a=native wait channel; b=waker BSD TID; c=wake mode (0 one,1 all,2 DEAD) low32, guest identity valid high32")
PF_KIND(WAIT_PATH, 0x215, "a=block to wake ns low32, waker guest TID high32; b=post to sem return ns low32, sem return to token ns high32; c=sem low24, wake flags[35:24], wake path[39:36] (0 dequeue,1 direct,2 delayed,3 selected,15 missing), token to continuation in 16ns units[63:40]")
PF_KIND(WAKE_STUCK, 0x216, "a=kind high32 (1 word_lost,2 timer_late,3 mutex_lost,4 sem_owed,5 sem_granted), ladder level low32; b=object; c=age of the last wake addressed to the sleep in us high32 (0 = none), wakes addressed low32; tid=waiter guest-or-BSD TID; span = the sleep so far")
