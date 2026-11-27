#ifndef LKL_IFACETEST_NATIVE_COVERAGE_H
#define LKL_IFACETEST_NATIVE_COVERAGE_H

struct iface_context;

/* Native layout/access fixtures for extracted loader dependencies. Unknown IDs
 * return ENOENT without touching ctx or acquiring resources. Blocking KPIs run
 * only under isolation's owned lifetime, never on the ioctl thread.
 *
 * VFS owns nameidata/ni_vp, vattr/va_size and vnode/v_type. Tier-only names
 * describe the real active adapter contract on the other tier, explicitly in
 * result.detail; they never claim that an absent native symbol executed.
 */
int iface_run_native_coverage(const char *, struct iface_context *);

#endif
