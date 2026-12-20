/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The host view ABI of the LKL core (core/include/lkl_core_abi.h, LKL_CTL_HOST_*): operation numbers and argument structures of the `host_ctl` host op
 * (asm/host_ops.h).  A byte-for-byte mirror of the core's definitions (tests/core_host_ctl_host.py compares every size and offset).  Arguments carry
 * KERNEL pointers here (the host op is the guest kernel's own door).
 */
#ifndef _ASM_LKL_HOST_VIEW_H
#define _ASM_LKL_HOST_VIEW_H

#include <linux/types.h>

#define LKL_CTL_HOST_BASE        0x100u
#define LKL_CTL_HOST_PROC_LAST   0x17fu   /* HostProc range end (inclusive) */
#define LKL_CTL_HOST_FS_BASE     0x180u   /* HostFs range */
#define LKL_CTL_HOST_LIMIT       0x200u

enum lkl_ctl_host_op {
    LKL_CTL_HOST_MEM        = 0x100,  /* struct lkl_ctl_host_mem_args: the host's memory counters */
    LKL_CTL_HOST_PHYS_INFO  = 0x101,  /* struct lkl_ctl_host_phys_info_args: physical view geometry, capabilities, the mmap alias */
    LKL_CTL_HOST_PHYS_READ  = 0x102,  /* struct lkl_ctl_host_phys_args: copy len (<= 4096) bytes from host physical address pa to buf */
    LKL_CTL_HOST_PHYS_WRITE = 0x103,  /* struct lkl_ctl_host_phys_args: copy len (<= 4096) bytes from buf to host physical address pa */
    LKL_CTL_HOST_PHYS_MAPPABLE = 0x104, /* struct lkl_ctl_host_phys_map_args: can the mmap alias enter every page of [pa, pa + npages * 4096)?  0, or ENXIO when a page has no host vm_page */
    LKL_CTL_HOST_PROC_LIST  = 0x110,  /* struct lkl_ctl_host_proc_list_args: the host's pids, fresh on every call */
    LKL_CTL_HOST_PROC_INFO  = 0x111,  /* struct lkl_ctl_host_proc_info_args: one process: name, state, threads, memory by type, backend extras */
    LKL_CTL_HOST_PROC_MAPS  = 0x112,  /* struct lkl_ctl_host_proc_maps_args: a window of one process's address space map */
    LKL_CTL_HOST_ACTIVE_GET = 0x120,  /* struct lkl_ctl_host_active_args: the foreground process */
    LKL_CTL_HOST_ACTIVE_SET = 0x121   /* struct lkl_ctl_host_active_args: make pid the foreground process (optional backend operation) */
};

#define LKL_HOST_NAME_MAX        32u      /* process / active name buffers */
#define LKL_HOST_PROC_MEMT_MAX   8u
#define LKL_HOST_PROC_EXTRA_MAX  4u
#define LKL_HOST_MAP_NAME_MAX    48u
#define LKL_HOST_POOL_MAX        4u

/* Memory counters.  `valid` bit per counter: a backend reports only what it can read. */
#define LKL_HOST_MEM_V_TOTAL     0x1u
#define LKL_HOST_MEM_V_FREE      0x2u
#define LKL_HOST_MEM_V_WIRED     0x4u
#define LKL_HOST_POOL_V_TOTAL    0x1u
#define LKL_HOST_POOL_V_FREE     0x2u
#define LKL_HOST_POOL_V_LARGEST  0x4u
struct lkl_host_pool {            /* a platform pool (PS5: "direct", "flexible"), sizes in bytes */
    char     name[16];
    __u32  valid;               /* LKL_HOST_POOL_V_* */
    __u32  pad;
    __u64  total, free, largest;
};
struct lkl_host_mem_info {
    __u32  valid;               /* LKL_HOST_MEM_V_* */
    __u32  npools;              /* entries of pool[] filled */
    __u64  page_size;           /* the host's page size: the unit of the three counts below */
    __u64  total_pages, free_pages, wired_pages;
    struct lkl_host_pool pool[LKL_HOST_POOL_MAX];
};

/* Process state (struct lkl_host_proc_info.state). */
#define LKL_HOST_PS_NEW          0u
#define LKL_HOST_PS_NORMAL       1u
#define LKL_HOST_PS_ZOMBIE       2u
struct lkl_host_proc_memt {       /* one memory type of a process (PS5: "flexible", "direct", ...), bytes */
    char     name[16];
    __u64  bytes;
};
struct lkl_host_proc_extra {      /* one extra field a backend supports (PS5: "titleid") */
    char     name[16];
    char     value[48];
};
struct lkl_host_proc_info {
    __u32  pid;
    __u32  state;               /* LKL_HOST_PS_* */
    __u32  nthreads;
    __u32  nmem;                /* entries of mem[] filled */
    __u32  nextra;              /* entries of extra[] filled */
    __u32  pad;
    char     name[LKL_HOST_NAME_MAX];
    struct lkl_host_proc_memt  mem[LKL_HOST_PROC_MEMT_MAX];
    struct lkl_host_proc_extra extra[LKL_HOST_PROC_EXTRA_MAX];
};

/* One mapping.  prot: r 1, w 2, x 4. */
#define LKL_HOST_MAP_R           0x1u
#define LKL_HOST_MAP_W           0x2u
#define LKL_HOST_MAP_X           0x4u
#define LKL_HOST_MAP_F_SHARED    0x1u
struct lkl_host_map_entry {
    __u64  start, end, offset;
    __u64  inode;
    __u32  prot;
    __u32  flags;               /* LKL_HOST_MAP_F_* */
    char     name[LKL_HOST_MAP_NAME_MAX];   /* a path, or a label such as "[direct]"; empty = anonymous */
};

struct lkl_ctl_host_mem_args {
    __u32 size;
    __u32 flags;
    struct lkl_host_mem_info info;          /* out */
};

/* PHYS_INFO.caps */
#define LKL_HOST_PHYS_C_READ     0x1u       /* PHYS_READ and the mmap alias exist */
#define LKL_HOST_PHYS_C_WRITE    0x2u       /* PHYS_WRITE exists (the guest still demands host.phys_rw=1) */
/* The guest-physical alias of host physical memory (what a /proc/host/phys mmap maps): Linux address alias_base + pa resolves to host physical pa.  Chosen above every
 * Linux RAM address and below every host kernel address (the shared-memory windows), 2^46 bytes long. */
#define LKL_HOST_PHYS_ALIAS_BASE 0xffff400000000000ull
#define LKL_HOST_PHYS_ALIAS_LEN  0x400000000000ull
struct lkl_ctl_host_phys_info_args {
    __u32 size;
    __u32 flags;
    __u64 phys_max;                       /* out: first physical address past the host's addressable range (the view's size) */
    __u64 dmap_base;                      /* out: the host kernel's direct-map base (informational) */
    __u64 alias_base;                     /* out: LKL_HOST_PHYS_ALIAS_BASE */
    __u64 alias_len;                      /* out: LKL_HOST_PHYS_ALIAS_LEN */
    __u32 caps;                           /* out: LKL_HOST_PHYS_C_* */
    __u32 pad;
};
#define LKL_HOST_PHYS_CHUNK      4096u
struct lkl_ctl_host_phys_args {
    __u32 size;
    __u32 flags;
    __u64 pa;                             /* in: host physical address; a page the host's direct map does not cover is EFAULT (never a host fault) */
    __u64 buf;                            /* in: pointer of the call's flavour */
    __u32 len;                            /* in: 1..LKL_HOST_PHYS_CHUNK */
    __u32 pad;
};
#define LKL_HOST_PHYS_MAP_PAGES  4096u
struct lkl_ctl_host_phys_map_args {
    __u32 size;
    __u32 flags;
    __u64 pa;                             /* in: 4 KiB aligned host physical address of the first page */
    __u32 npages;                         /* in: 1..LKL_HOST_PHYS_MAP_PAGES 4 KiB pages */
    __u32 pad;
};

struct lkl_ctl_host_proc_list_args {
    __u32 size;
    __u32 flags;
    __u64 buf;                            /* in: __u32 pids[max] */
    __u32 max;                            /* in */
    __u32 skip;                           /* in: pids to skip first (a window into the list) */
    __u32 count;                          /* out: pids stored */
    __u32 total;                          /* out: processes the host had */
};
struct lkl_ctl_host_proc_info_args {
    __u32 size;
    __u32 flags;
    __u32 pid;                            /* in */
    __u32 pad;
    struct lkl_host_proc_info info;         /* out */
};
struct lkl_ctl_host_proc_maps_args {
    __u32 size;
    __u32 flags;
    __u32 pid;                            /* in */
    __u32 max;                            /* in: entries buf holds */
    __u64 buf;                            /* in: struct lkl_host_map_entry[max] */
    __u32 skip;                           /* in: entries to skip first */
    __u32 count;                          /* out: entries stored */
    __u32 total;                          /* out: entries the map has */
    __u32 pad;
    __u64 gen;                            /* out: the map's change stamp; equal across calls = the same map */
};
struct lkl_ctl_host_active_args {
    __u32 size;
    __u32 flags;
    __u32 pid;                            /* GET out; SET in */
    __u32 pad;
    char    name[LKL_HOST_NAME_MAX];        /* GET out */
};

#endif /* _ASM_LKL_HOST_VIEW_H */
