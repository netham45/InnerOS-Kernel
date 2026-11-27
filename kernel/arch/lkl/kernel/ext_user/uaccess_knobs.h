/* SPDX-License-Identifier: GPL-2.0 */
/*
 * uaccess_knobs.h - compile-time TEST knobs of the external-user uaccess path (pure: tests/core_uaccess_knobs_host.py compiles this file with and without them).
 *
 * LKL_TEST_NO_UACCESS_CACHE=1 (KCFLAGS, private/test blobs only; every published build leaves it undefined): lkl_uaccess_cache is never HIT, every user access does the
 * full page walk, takes its own page reference and releases it (the cache entry is still installed and reset exactly as before, it is just never reused).  Used to decide
 * whether a stale cached kernel mapping can be involved in a corruption.  LKL_TEST_NO_LOCKLESS (uaccess_fair.h) is the sibling knob for the lockless atomic path.
 */
#ifndef LKL_EXT_USER_UACCESS_KNOBS_H
#define LKL_EXT_USER_UACCESS_KNOBS_H

static inline int lkl_uaccess_cache_enabled(void)
{
#ifdef LKL_TEST_NO_UACCESS_CACHE
	return 0;
#else
	return 1;
#endif
}

#endif
