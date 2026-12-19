/* SPDX-License-Identifier: GPL-2.0 */
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint64_t u64;
#define NR_CPUS 2
#define READ_ONCE(x) __atomic_load_n(&(x), __ATOMIC_RELAXED)
#define ____cacheline_aligned_in_smp
#if SMP
#define CONFIG_LKL_SMP 1
#endif
#define LKL_FAULT_SPLIT SPLIT

#include "fault_split_defs.h"                       /* the LKL_FSPLIT_* constants of asm/ext_user.h */

static unsigned int slot_now;
static unsigned int lkl_mm_stats_slot(void) { return slot_now; }
static inline u64 lkl_mm_profile_read(const u64 *counter) { return *counter; }
static inline void lkl_mm_profile_add(u64 *counter, u64 delta) { *counter += delta; }

#if SMP
static struct lkl_fault_cpu_stats {
	u64 fsplit[LKL_FSPLIT_N];
} lkl_fault_cpu[NR_CPUS + 1];
#else
static u64 lkl_kernel_fsplit[LKL_FSPLIT_N];
#endif

#include "fault_split_extract.h"                    /* the LKL_FSP_* macros and lkl_ext_user_fault_split_snapshot of mm_fault.inc */

static void snap(u64 *out) { memset(out, 0xee, LKL_FSPLIT_N * sizeof(*out)); assert(lkl_ext_user_fault_split_snapshot(out, LKL_FSPLIT_N) == LKL_FSPLIT_N); }

int main(void)
{
	u64 s[LKL_FSPLIT_N], part[3];
	unsigned int g;

	assert(LKL_FSPLIT_N == 23 && LKL_FSPLIT_VMA == 20 && LKL_FSPLIT_SLOW_CYCLES == 65536);
	assert(lkl_ext_user_fault_split_snapshot(NULL, 4) == -EINVAL);
	snap(s);
	for (g = 0; g < LKL_FSPLIT_N; g++)
		assert(s[g] == 0);
#if SPLIT
	{
		static const unsigned int base[5] = { LKL_FSPLIT_MINOR, LKL_FSPLIT_RETRY, LKL_FSPLIT_MAJOR, LKL_FSPLIT_MMAP, LKL_FSPLIT_FAULT };
		LKL_FSP_COUNT(LKL_FSPLIT_VMA);                                  /* the three plain VMA-lock counters, one each, no cycles */
		LKL_FSP_COUNT(LKL_FSPLIT_VMA + 1);
		LKL_FSP_COUNT(LKL_FSPLIT_VMA + 1);
		LKL_FSP_COUNT(LKL_FSPLIT_VMA + 2);
		snap(s);
		assert(s[LKL_FSPLIT_VMA] == 1 && s[LKL_FSPLIT_VMA + 1] == 2 && s[LKL_FSPLIT_VMA + 2] == 1);
		unsigned int i;

		for (i = 0; i < 5; i++) {
			LKL_FSP_NOTE(base[i], 100);                             /* fast */
			LKL_FSP_NOTE(base[i], 65535);                           /* the last fast value */
			LKL_FSP_NOTE(base[i], 65536);                           /* the first slow value */
			LKL_FSP_NOTE(base[i], 1000000);
		}
		snap(s);
		for (i = 0; i < 5; i++) {
			assert(s[base[i]] == 2 && s[base[i] + 1] == 100 + 65535);
			assert(s[base[i] + 2] == 2 && s[base[i] + 3] == 65536 + 1000000);
		}
		LKL_FSP_NOTE(base[1], 0);                                   /* zero cycles are a fast call */
		snap(s);
		assert(s[base[1]] == 3 && s[base[1] + 1] == 100 + 65535 && s[base[0]] == 2);
		{                                                           /* the base expression is evaluated once per note and may be a conditional */
			int major = 1, retry = 0;
			LKL_FSP_NOTE(major ? LKL_FSPLIT_MAJOR : retry ? LKL_FSPLIT_RETRY : LKL_FSPLIT_MINOR, 7);
			snap(s);
			assert(s[LKL_FSPLIT_MAJOR] == 3 && s[LKL_FSPLIT_MAJOR + 1] == 100 + 65535 + 7 && s[LKL_FSPLIT_RETRY] == 3);
		}
	}
#if SMP
	{                                                               /* counters of every slot (including the overflow slot) are summed */
		unsigned int c;

		memset(lkl_fault_cpu, 0, sizeof(lkl_fault_cpu));
		for (c = 0; c <= NR_CPUS; c++) {
			slot_now = c;
			LKL_FSP_NOTE(LKL_FSPLIT_MMAP, 10 * (c + 1));
			LKL_FSP_NOTE(LKL_FSPLIT_MMAP, 100000 * (c + 1));
		}
		slot_now = 0;
		snap(s);
		assert(s[LKL_FSPLIT_MMAP] == 3 && s[LKL_FSPLIT_MMAP + 1] == 60 && s[LKL_FSPLIT_MMAP + 2] == 3 && s[LKL_FSPLIT_MMAP + 3] == 600000);
		assert(lkl_fault_cpu[NR_CPUS].fsplit[LKL_FSPLIT_MMAP] == 1);   /* the overflow slot took its own */
	}
#endif
	memset(part, 0xee, sizeof(part));                               /* a short buffer gets a prefix, the full count is returned */
	assert(lkl_ext_user_fault_split_snapshot(part, 3) == LKL_FSPLIT_N && part[0] != 0xeeeeeeeeeeeeeeeeULL && part[2] != 0xeeeeeeeeeeeeeeeeULL);
#else
	LKL_FSP_NOTE(LKL_FSPLIT_MINOR, 100);                            /* compiled out without -DLKL_FAULT_SPLIT=1 */
	LKL_FSP_NOTE(LKL_FSPLIT_FAULT, 1000000);
	snap(s);
	for (g = 0; g < LKL_FSPLIT_N; g++)
		assert(s[g] == 0);
	(void)part;
#endif
	puts("fault split counters: PASS");
	return 0;
}
