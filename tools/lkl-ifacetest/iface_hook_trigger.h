#ifndef LKL_IFACETEST_HOOK_TRIGGER_H
#define LKL_IFACETEST_HOOK_TRIGGER_H

struct iface_result;

/* Call only from the disposable single-thread native case child. Exactly six
 * private-vector hook IDs use ARM/user trigger/COLLECT. Every other ID,
 * including callback hooks, is a single RUN ioctl. After the detach case do
 * not call pthread APIs: the native SINGLE_EXIT path intentionally retired
 * the parked sibling without libthr voluntary thread teardown. The caller
 * must report the result, immediately _exit, and be reaped before unload.
 */
int iface_cli_hook_run(int fd, struct iface_result *);

#endif
