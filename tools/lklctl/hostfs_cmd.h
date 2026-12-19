#ifndef LKLCTL_HOSTFS_CMD_H
#define LKLCTL_HOSTFS_CMD_H

/* `lklctl host-fs ...` / `lklctl host-exec ...` (docs/HOST_FS.md); which = "host-fs" or "host-exec". */
int hostfs_cmd(int ctl_number, const char *which, int argc, char **argv);

#endif
