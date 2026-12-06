#ifndef PS5_FW_REFERENCE_H
#define PS5_FW_REFERENCE_H
#include <stddef.h>
#include <stdint.h>

struct fw_ref_value { const char *id, *json; };
struct fw_reference {
    const char *name;
    uint32_t firmware, soc_id;
    const char *build, *masked_text_sha256;
    const struct fw_ref_value *values;
    size_t count;
};
extern const struct fw_reference fw_references[];
extern const size_t fw_reference_count;
#endif
