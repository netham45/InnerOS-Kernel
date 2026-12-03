#ifndef PS5_FW_GOLDEN_H
#define PS5_FW_GOLDEN_H

#include <stdio.h>
#include <stdlib.h>
#include "ps5_fw.h"

/* Host runners generate the golden wire table with
 * tools/ps5-fw-table-gen.py --check --golden-table <path>, then set
 * PS5_FW_GOLDEN_TABLE=<path> before running the host binary. */
static unsigned char ps5_fw_golden_storage[PS5_FW_TABLE_MAX];
static ps5_u64 ps5_fw_golden_length;

static inline const void *ps5_fw_golden_table(void)
{
    return ps5_fw_golden_storage;
}

static inline ps5_u64 ps5_fw_golden_size(void)
{
    return ps5_fw_golden_length;
}

static inline int ps5_fw_bind_golden(void)
{
    const char *path = getenv("PS5_FW_GOLDEN_TABLE");
    FILE *file;
    long size;
    int error;
    if (!path || !(file = fopen(path, "rb"))) return -1;
    if (fseek(file, 0, SEEK_END) || (size = ftell(file)) < 0 ||
        (unsigned long)size > PS5_FW_TABLE_MAX || fseek(file, 0, SEEK_SET)) {
        fclose(file);
        return -1;
    }
    error = fread(ps5_fw_golden_storage, 1, (size_t)size, file) != (size_t)size;
    if (!error) error = ps5_fw_bind(ps5_fw_golden_storage, (ps5_u64)size);
    ps5_fw_golden_length = error ? 0 : size;
    fclose(file);
    return error;
}

#endif
