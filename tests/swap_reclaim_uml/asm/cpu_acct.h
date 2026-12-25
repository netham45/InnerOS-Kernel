/* arch/lkl's time accounting, off. */
#ifndef _TEST_CPU_ACCT_H
#define _TEST_CPU_ACCT_H
#define lkl_cpu_acct_tsc() 0ULL
#define lkl_cpu_acct_ph_add(...) do { } while (0)
#define lkl_cpu_acct_ph_add_aux(...) do { } while (0)
#define lkl_cpu_acct_ph_add_caller(...) do { } while (0)
#endif
