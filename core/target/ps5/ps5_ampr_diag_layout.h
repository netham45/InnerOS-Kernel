#ifndef PS5_AMPR_DIAG_LAYOUT_H
#define PS5_AMPR_DIAG_LAYOUT_H

#include "ps5_abi.h"

/* Sony 10.60: process gate from a53mm_prepare_pid1/2 (0x82b540/0x82b990),
 * GPU VM state from 0x9f8e40, and per-PID context from 0x82a250. The caller
 * holds PROC_LOCK for the first snapshot and the A53MM mutex for the second. */
struct ps5_ampr_proc_snapshot {
    ps5_u32 pid;
    ps5_u32 gate;
    ps5_u32 vm_state;
    ps5_u32 gpu_slot_index;
    ps5_u64 vm;
    ps5_u64 gpu_slot;
    ps5_u64 slot_words[3];
};

struct ps5_ampr_context_snapshot {
    ps5_u64 config[6];
    ps5_u64 pending_first;
    ps5_u64 pending_free;
};

static inline ps5_u32 ps5_ampr_read32(const void *base, ps5_u32 off)
{
    return *(const volatile ps5_u32 *)((const ps5_u8 *)base + off);
}

static inline ps5_u64 ps5_ampr_read64(const void *base, ps5_u32 off)
{
    return *(const volatile ps5_u64 *)((const ps5_u8 *)base + off);
}

static inline int ps5_ampr_kernel_ptr(ps5_u64 ptr)
{
#ifdef PS5_HOST_TEST
    return ptr != 0 && ptr != ~(ps5_u64)0;
#else
    return (ptr >> 48) == 0xffff;
#endif
}

static inline void ps5_ampr_proc_snapshot(const void *proc, ps5_u32 pid_off,
                                          ps5_u32 gpu_slot_index,
                                          struct ps5_ampr_proc_snapshot *out)
{
    ps5_u64 vm;
    ps5_u64 slot;
    out->pid = ps5_ampr_read32(proc, pid_off);
    out->gate = ps5_ampr_read32(proc, 0x464);
    out->vm_state = 0;
    out->gpu_slot_index = gpu_slot_index;
    out->gpu_slot = 0;
    out->slot_words[0] = 0;
    out->slot_words[1] = 0;
    out->slot_words[2] = 0;
    out->vm = ps5_ampr_read64(proc, 0x570);
    vm = out->vm;
    if (!ps5_ampr_kernel_ptr(vm))
        return;
    out->vm_state = ps5_ampr_read32((const void *)(ps5_u64)vm, 0x118);
    if (!gpu_slot_index || gpu_slot_index > 8)
        return;
    out->gpu_slot = ps5_ampr_read64((const void *)(ps5_u64)vm,
                                     0x148 + (gpu_slot_index - 1) * 8);
    slot = out->gpu_slot;
    if (!ps5_ampr_kernel_ptr(slot))
        return;
    out->slot_words[0] = ps5_ampr_read64((const void *)(ps5_u64)slot, 0);
    out->slot_words[1] = ps5_ampr_read64((const void *)(ps5_u64)slot, 8);
    out->slot_words[2] = ps5_ampr_read64((const void *)(ps5_u64)slot, 0x10);
}

static inline void ps5_ampr_context_snapshot(const void *ctx,
                                             struct ps5_ampr_context_snapshot *out)
{
    unsigned i;

    for (i = 0; i < 6; i++)
        out->config[i] = ps5_ampr_read64(ctx, 0x10 + i * 8);
    out->pending_first = ps5_ampr_read64(ctx, 0x3158);
    out->pending_free = ps5_ampr_read64(ctx, 0x3158 + 0x3f8);
}

#endif
