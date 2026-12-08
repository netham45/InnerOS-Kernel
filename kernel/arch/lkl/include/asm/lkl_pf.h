/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_PF_H
#define _ASM_LKL_PF_H

#include <linux/types.h>

struct task_struct;

#if defined(LKL_PF) && LKL_PF
#include <asm/host_ops.h>
#include <lkl_pf.h>

static inline u64 lkl_pf_now_ns(void)
{
	return lkl_ops && lkl_ops->pf_now_ns ? lkl_ops->pf_now_ns() : 0;
}

static inline u64 lkl_pf_tsc_ns(u64 tsc)
{
	return lkl_ops && lkl_ops->pf_tsc_ns ? lkl_ops->pf_tsc_ns(tsc) : 0;
}

static inline int lkl_pf_active(void)
{
	return lkl_ops && lkl_ops->pf_active && lkl_ops->pf_active();
}

static inline int lkl_pf_on(u64 t)
{
	return t && lkl_ops && lkl_ops->pf_on && lkl_ops->pf_on(t);
}

static inline u64 lkl_pf_window(u64 t)
{
	return t && lkl_ops && lkl_ops->pf_window ? lkl_ops->pf_window(t) : 0;
}

static inline u32 lkl_pf_btid(void)
{
	return lkl_ops && lkl_ops->pf_btid ? lkl_ops->pf_btid() : 0;
}

static inline u32 lkl_pf_td_tid(unsigned long td)
{
	return lkl_ops && lkl_ops->pf_td_tid ? lkl_ops->pf_td_tid(td) : 0;
}

void lkl_pf_guest_rec(u32 kind, u32 tid, u64 t0, u64 t1, u64 a, u64 b, u64 c);

static inline void lkl_pf_rec(u32 kind, u32 tid, u64 t0, u64 t1,
			      u64 a, u64 b, u64 c)
{
	lkl_pf_guest_rec(kind, tid, t0, t1, a, b, c);
}

static inline u64 lkl_pf_path(u64 t, const char *path)
{
	return lkl_ops && lkl_ops->pf_path ? lkl_ops->pf_path(t, path) : 0;
}

u32 lkl_pf_gtid(void);
int lkl_pf_target(void);
int lkl_pf_target_task(struct task_struct *task);
void lkl_pf_target_comm_changed(struct task_struct *task);
#else
static inline u64 lkl_pf_now_ns(void) { return 0; }
static inline u64 lkl_pf_tsc_ns(u64 tsc) { return 0; }
static inline int lkl_pf_active(void) { return 0; }
static inline int lkl_pf_on(u64 t) { return 0; }
static inline u64 lkl_pf_window(u64 t) { return 0; }
static inline u32 lkl_pf_btid(void) { return 0; }
static inline void lkl_pf_rec(u32 kind, u32 tid, u64 t0, u64 t1,
			      u64 a, u64 b, u64 c) {}
static inline u64 lkl_pf_path(u64 t, const char *path) { return 0; }
static inline u32 lkl_pf_gtid(void) { return 0; }
static inline u32 lkl_pf_td_tid(unsigned long td) { return 0; }
static inline int lkl_pf_target(void) { return 0; }
static inline int lkl_pf_target_task(struct task_struct *task) { return 0; }
static inline void lkl_pf_target_comm_changed(struct task_struct *task) {}
#endif

#endif /* _ASM_LKL_PF_H */
