/*
 * host_obj_layout.h - the private header of a registered host-op allocation (host_obj.c), shared
 * with the native interface test module (kmod/lkl_ifacetest/iface_hostvec_layouts.c) so that both
 * compile the one definition.  Not a contract; not exported.  Requires u32/u64 typedefs
 * (lkl_u32/lkl_u64) to be visible before inclusion (host_internal.h provides them).
 */
#ifndef LKL_HOST_OBJ_LAYOUT_H
#define LKL_HOST_OBJ_LAYOUT_H

struct host_obj {
    struct host_obj *next, *prev;
    u32 kind, pad;
    u64 pad2;
};
_Static_assert(sizeof(struct host_obj) == 32, "header keeps 16-byte payload alignment");

#endif
