/*
 * host_log_layout.h - the private layout of the core log ring (host_log.c), shared with the
 * native interface test module (kmod/lkl_ifacetest/iface_hostvec_layouts.c) so that both compile
 * the one definition.  Not a contract; not exported.  Requires u16/u64 typedefs (lkl_u16/lkl_u64)
 * to be visible before inclusion (host_internal.h provides them).
 */
#ifndef LKL_HOST_LOG_LAYOUT_H
#define LKL_HOST_LOG_LAYOUT_H

#define LKL_LOG_ENTRIES 2048u
#define LKL_LOG_PAYLOAD 118u
#define LKL_PF_LOG_ENTRIES 2048u

struct lkl_log_entry {
    u64 seq;
    u16 len;
    char data[LKL_LOG_PAYLOAD];
};
_Static_assert(sizeof(struct lkl_log_entry) == 128, "log entry is 128 bytes");

struct lkl_log_ring {
    u64 head;                           /* next entry index to reserve */
    u64 reserved[15];
    struct lkl_log_entry e[LKL_LOG_ENTRIES];
};

/* PF data streams to the controller over its dedicated TCP relay. This
 * bounded 256 KiB ring reports lapped entries through LOG_READ. */
struct lkl_pf_log_ring {
    u64 head;
    struct lkl_log_entry e[LKL_PF_LOG_ENTRIES];
};
_Static_assert(sizeof(struct lkl_pf_log_ring) <= 256u * 1024u + 8u,
               "PF transport must stay bounded");

#endif
