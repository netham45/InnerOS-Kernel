/* Shared, freestanding PS5 firmware-table wire format. Multi-byte fields are little-endian. */
#ifndef PS5_FW_TABLE_H
#define PS5_FW_TABLE_H
#include <stddef.h>
#include <stdint.h>
#include "../../../core/target/ps5/ps5_fw_ids.h"

#define PS5_FW_TABLE_VERSION 1u
#define PS5_FW_TABLE_HEADER_BYTES 96u
#define PS5_FW_TABLE_MAGIC UINT64_C(0x3142545746355350) /* PS5FWTB1 */
#define PS5_FW_TABLE_MAX_POOL_ITEM 65535u

struct ps5_fw_table {
    uint64_t magic;
    uint32_t version, size;
    uint8_t id_set_sha256[32];
    uint32_t firmware, soc_id;
    uint8_t key_sha256[32];
    uint32_t count, pool_bytes;
    uint64_t values[];
};
struct ps5_fw_route { uint64_t table, entries, thunk, landing; };

#define PS5_FW_KIND_ROW(id, kind) (uint8_t)(kind),
static const uint8_t ps5_fw_kinds[PS5_FW_COUNT] = { PS5_FW_IDS(PS5_FW_KIND_ROW) };
#undef PS5_FW_KIND_ROW
#define PS5_FW_POOL_LIMIT_ROW(id, bytes) (uint16_t)(bytes),
static const uint16_t ps5_fw_pool_limits[PS5_FW_COUNT] = { PS5_FW_POOL_LIMITS(PS5_FW_POOL_LIMIT_ROW) };
#undef PS5_FW_POOL_LIMIT_ROW

static inline uint32_t ps5_fw_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static inline uint64_t ps5_fw_le64(const uint8_t *p)
{
    return (uint64_t)ps5_fw_le32(p) | (uint64_t)ps5_fw_le32(p + 4) << 32;
}
static inline void ps5_fw_put32(uint8_t *p, uint32_t n)
{
    for (unsigned i = 0; i < 4; i++) p[i] = (uint8_t)(n >> (8 * i));
}
static inline void ps5_fw_put64(uint8_t *p, uint64_t n)
{
    for (unsigned i = 0; i < 8; i++) p[i] = (uint8_t)(n >> (8 * i));
}
/* Accept unaligned input; no libc or host-endian dependencies. The caller retains the bytes. */
static inline int ps5_fw_table_validate(const void *bytes, size_t length)
{
    const uint8_t *p = (const uint8_t *)bytes;
    static const uint8_t digest[32] = PS5_FW_ID_SET_SHA256_BYTES;
    size_t pool_start;
    if (!p || length < PS5_FW_TABLE_HEADER_BYTES || length > PS5_FW_TABLE_BYTES_MAX ||
        ps5_fw_le64(p) != PS5_FW_TABLE_MAGIC ||
        ps5_fw_le32(p + 8) != PS5_FW_TABLE_VERSION ||
        ps5_fw_le32(p + 12) != length || ps5_fw_le32(p + 88) != PS5_FW_COUNT)
        return -1;
    for (unsigned i = 0; i < 32; i++) if (p[16 + i] != digest[i]) return -1;
    pool_start = PS5_FW_TABLE_HEADER_BYTES + 8u * (size_t)PS5_FW_COUNT;
    if (pool_start > length || ps5_fw_le32(p + 92) != length - pool_start) return -1;
    for (unsigned i = 0; i < PS5_FW_COUNT; i++) {
        uint8_t kind = ps5_fw_kinds[i];
        uint64_t v = ps5_fw_le64(p + PS5_FW_TABLE_HEADER_BYTES + 8u * i);
        if (kind == PS5_FW_KIND_BYTES || kind == PS5_FW_KIND_CFI_ROUTE) {
            uint64_t off = v & UINT64_C(0x0000ffffffffffff);
            uint64_t n = v >> 48;
            if ((kind == PS5_FW_KIND_CFI_ROUTE && n != 32) ||
                n > ps5_fw_pool_limits[i] ||
                off > length - pool_start || n > length - pool_start - off)
                return -1;
        }
    }
    return 0;
}
/* Accessors require a previously validated table and an id of the matching kind. */
static inline uint64_t ps5_fw_table_scalar(const void *table, enum ps5_fw_id id)
{
    if ((unsigned)id >= PS5_FW_COUNT || ps5_fw_kinds[id] == PS5_FW_KIND_BYTES ||
        ps5_fw_kinds[id] == PS5_FW_KIND_CFI_ROUTE) return 0;
    return ps5_fw_le64((const uint8_t *)table + PS5_FW_TABLE_HEADER_BYTES + 8u * (unsigned)id);
}
static inline const uint8_t *ps5_fw_table_bytes(const void *table, enum ps5_fw_id id, size_t *length)
{
    uint64_t v;
    if (length) *length = 0;
    if ((unsigned)id >= PS5_FW_COUNT || ps5_fw_kinds[id] != PS5_FW_KIND_BYTES) return NULL;
    v = ps5_fw_le64((const uint8_t *)table + PS5_FW_TABLE_HEADER_BYTES + 8u * (unsigned)id);
    if (length) *length = (size_t)(v >> 48);
    return (const uint8_t *)table + PS5_FW_TABLE_HEADER_BYTES + 8u * PS5_FW_COUNT + (size_t)(v & UINT64_C(0x0000ffffffffffff));
}
static inline int ps5_fw_table_route(const void *table, enum ps5_fw_id id, struct ps5_fw_route *out)
{
    const uint8_t *p;
    uint64_t v;
    if (!out || (unsigned)id >= PS5_FW_COUNT || ps5_fw_kinds[id] != PS5_FW_KIND_CFI_ROUTE) return -1;
    v = ps5_fw_le64((const uint8_t *)table + PS5_FW_TABLE_HEADER_BYTES + 8u * (unsigned)id);
    p = (const uint8_t *)table + PS5_FW_TABLE_HEADER_BYTES + 8u * PS5_FW_COUNT + (size_t)(v & UINT64_C(0x0000ffffffffffff));
    out->table = ps5_fw_le64(p); out->entries = ps5_fw_le64(p + 8);
    out->thunk = ps5_fw_le64(p + 16); out->landing = ps5_fw_le64(p + 24);
    return 0;
}
/* Loader-only builder: owns the returned allocation, caller frees it. Accepts
 * verified cache entries after checking the identity digest, schema and ABI
 * versions; the caller must compare firmware/soc/build with the live kernel.
 * Also accepts engine resolved.json + a key object for offline host tests.
 * The freestanding core uses only the validator and accessors above. */
int ps5_fw_table_build(const char *json, size_t json_bytes, uint8_t **out, size_t *out_bytes);
#endif
