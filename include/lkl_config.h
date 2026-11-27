#ifndef LKL_CONFIG_H
#define LKL_CONFIG_H
#include <stdlib.h>

/*
 * Supervisor configuration is a KEY=VALUE file.  PS5 payloads have neither
 * argv nor an environment, so their default is /data/lkl-supervisor.conf.
 * FreeBSD keeps getenv(3) semantics unless LKL_CONFIG_FILE or --config names
 * a file; this preserves the existing test harnesses.
 */
const char *lkl_config_get(const char *key);
int lkl_config_load(const char *path);
int lkl_config_load_argv(int argc, char *const argv[], int *consumed);
int lkl_config_status(void);
const char *lkl_config_path(void);

#if defined(__PROSPERO__) && !defined(LKL_CONFIG_IMPLEMENTATION)
#define getenv(key) lkl_config_get(key)
#endif

/* Build-mode constants; the M:N build passes none of them. */
#ifndef PS5_UBUNTU_DIAGNOSTIC
#define PS5_UBUNTU_DIAGNOSTIC 0
#endif
#ifndef PS5_UBUNTU_PROFILE
#define PS5_UBUNTU_PROFILE 0
#endif

#endif
