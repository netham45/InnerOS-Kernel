#ifndef LKL_IFACETEST_VFS_CASE_H
#define LKL_IFACETEST_VFS_CASE_H

struct iface_context;
int iface_vfs_case_handles(const char *);
int iface_run_vfs_case(const char *, struct iface_context *);

#endif
