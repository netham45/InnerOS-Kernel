#include "ps5_fw.h"
#include "ps5_cfi_route.h"
#include "../../../ps5/fw/table/ps5_fw_table.h"

#ifdef PS5_HOST_TEST
#include <assert.h>
#define FW_ASSERT(x) assert(x)
#else
#define FW_ASSERT(x) ((void)0)
#endif

static ps5_u8 fw_storage[PS5_FW_TABLE_MAX] __attribute__((aligned(8)));
static int fw_bound;

int ps5_fw_validate(const void *table, ps5_u64 size)
{
    if (!table || size < PS5_FW_TABLE_HEADER_BYTES || size > PS5_FW_TABLE_MAX ||
        ps5_fw_table_validate(table, (size_t)size))
        return PS5_E_FWTABLE;
    return 0;
}

int ps5_fw_bind(const void *table, ps5_u64 size)
{
    const ps5_u8 *src = table;
    int err = ps5_fw_validate(table, size);
    if (err)
        return err;
    fw_bound = 0;
    for (ps5_u64 i = 0; i < size; i++)
        fw_storage[i] = src[i];
    fw_bound = 1;
    return 0;
}

ps5_u64 ps5_fw(enum ps5_fw_id id)
{
    FW_ASSERT(fw_bound);
    FW_ASSERT((unsigned)id < PS5_FW_COUNT && ps5_fw_kinds[id] != PS5_FW_KIND_BYTES &&
              ps5_fw_kinds[id] != PS5_FW_KIND_CFI_ROUTE);
    return ps5_fw_table_scalar(fw_storage, id);
}

ps5_u64 ps5_fw_text(enum ps5_fw_id id, const struct ps5_bases *bases)
{
    FW_ASSERT(bases);
    return bases->text + ps5_fw(id);
}

const ps5_u8 *ps5_fw_bytes(enum ps5_fw_id id, ps5_u32 *len)
{
    size_t length = 0;
    const ps5_u8 *p;
    FW_ASSERT(fw_bound);
    FW_ASSERT((unsigned)id < PS5_FW_COUNT && ps5_fw_kinds[id] == PS5_FW_KIND_BYTES);
    p = ps5_fw_table_bytes(fw_storage, id, &length);
    if (len) *len = (ps5_u32)length;
    return p;
}
void ps5_fw_route(enum ps5_fw_id id, struct ps5_cfi_route_spec *out)
{
    struct ps5_fw_route route = {0};
    int err;
    FW_ASSERT(fw_bound);
    FW_ASSERT(out);
    err = ps5_fw_table_route(fw_storage, id, &route);
    if (err)
        __builtin_trap();
    out->table_base = route.table;
    out->table_entries = route.entries;
    out->thunk_offset = route.thunk;
    out->landing_offset = route.landing;
}
