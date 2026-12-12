/* Read-only A53MM layout regression: fake process, GPU VM, device slot,
 * and A53 per-PID context. Compile with -DPS5_HOST_TEST=1. */
#include <stdio.h>
#include <string.h>
#include "ps5_ampr_diag_layout.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "AMPR layout failed: %s:%d: %s\n", __FILE__, __LINE__, #x); return 1; } } while (0)

static void put32(void *p, unsigned off, ps5_u32 v)
{
    memcpy((ps5_u8 *)p + off, &v, sizeof(v));
}

static void put64(void *p, unsigned off, ps5_u64 v)
{
    memcpy((ps5_u8 *)p + off, &v, sizeof(v));
}

int main(void)
{
    ps5_u8 proc[0x600] = { 0 }, vm[0x200] = { 0 };
    ps5_u8 slot[0x40] = { 0 }, ctx[0x3600] = { 0 };
    struct ps5_ampr_proc_snapshot p;
    struct ps5_ampr_context_snapshot c;
    unsigned i;

    put32(proc, 0xbc, 118);
    put32(proc, 0x464, 1);
    put64(proc, 0x570, (ps5_u64)(unsigned long)vm);
    put32(vm, 0x118, 0x10300);
    put64(vm, 0x148 + 2 * 8, (ps5_u64)(unsigned long)slot);
    put64(slot, 0, 0x123000);
    put64(slot, 8, 0x456000);
    put64(slot, 0x10, 0x789000);
    ps5_ampr_proc_snapshot(proc, 0xbc, 3, &p);
    CHECK(p.pid == 118 && p.gate == 1 && p.vm_state == 0x10300);
    CHECK(p.vm == (ps5_u64)(unsigned long)vm);
    CHECK(p.gpu_slot_index == 3 && p.gpu_slot == (ps5_u64)(unsigned long)slot);
    CHECK(p.slot_words[0] == 0x123000 && p.slot_words[1] == 0x456000 && p.slot_words[2] == 0x789000);

    for (i = 0; i < 6; i++)
        put64(ctx, 0x10 + i * 8, 0x100000 + 0x10000 * i);
    put64(ctx, 0x38, 0x456000); /* 0x82bcf6: config root = current GPU slot+8 */
    put64(ctx, 0x3158, 0x12345678);
    put64(ctx, 0x3158 + 0x3f8, 0x87654321);
    ps5_ampr_context_snapshot(ctx, &c);
    for (i = 0; i < 6; i++)
        CHECK(c.config[i] == (i == 5 ? 0x456000 : 0x100000 + 0x10000 * i));
    CHECK(c.config[5] == p.slot_words[1] && c.pending_first == 0x12345678 && c.pending_free == 0x87654321);

    put64(proc, 0x570, 0);
    ps5_ampr_proc_snapshot(proc, 0xbc, 3, &p);
    CHECK(p.gate == 1 && p.vm_state == 0 && p.gpu_slot == 0 && p.slot_words[0] == 0);
    put64(proc, 0x570, (ps5_u64)(unsigned long)vm);
    ps5_ampr_proc_snapshot(proc, 0xbc, 0, &p);
    CHECK(p.vm_state == 0x10300 && p.gpu_slot == 0);
    put64(vm, 0x148 + 2 * 8, 0);
    ps5_ampr_proc_snapshot(proc, 0xbc, 3, &p);
    CHECK(p.vm_state == 0x10300 && p.gpu_slot == 0 && p.slot_words[0] == 0);
    puts("AMPR layout host: OK");
    return 0;
}
