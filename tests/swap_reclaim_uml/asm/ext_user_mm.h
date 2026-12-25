/* The names the mm/ files of kernel/ use from arch/lkl, for a User-Mode Linux build: no process has a native projection there. */
#ifndef _TEST_EXT_USER_MM_H
#define _TEST_EXT_USER_MM_H
struct mm_struct;
#define LKL_EXT_USER_MIGRATION_INVALIDATION	0
#define LKL_EXT_USER_RMAP_CLEAR_INVALIDATION	0
#define LKL_EXT_USER_RELAXED_INVALIDATION	0
#define LKL_EXT_USER_FORK_INVALIDATION		0
static inline bool lkl_ext_user_mm_managed(struct mm_struct *mm) { return false; }
static inline bool lkl_ext_user_projection_near_full(struct mm_struct *mm) { return false; }
static inline int lkl_ext_user_flush_mm(struct mm_struct *mm, bool defer_on_eagain) { return 0; }
#endif
