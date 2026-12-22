/* tests/ps5_sched_yield_cpu.c: the model CPU under the real PS5 priority policy, as the dispatcher side of the test sees it. */
#ifndef PS5_SCHED_YIELD_CPU_H
#define PS5_SCHED_YIELD_CPU_H
#define CPU_SLICE_CALLS 1000u                   /* a 4 ms slice at about 4 us a call */
void cpu_boot(void);                            /* bind ps5_pri.c and put its policy hook in front of the model thread */
void cpu_reset(void);                           /* the spinner alone at 740 */
void cpu_queue(unsigned pri);                   /* one thread of this priority queued for the CPU */
void cpu_call(unsigned long long n);            /* the spinner's n-th system call begins */
void cpu_token(void);                           /* inside it: Linux took the CPU token and released it */
void cpu_return(void);                          /* it returns to user mode */
unsigned long long cpu_ran_at(void);            /* the call during which the queued thread got the CPU, 0 = not yet */
unsigned long long cpu_kern_yields(void);
#endif
