/*
 * ps5_core_ring_host.c - compiles ps5/core_ring_layout.h against the REAL core headers (every constant asserted), and with
 * `dump FILE N` writes N numbered lines through the real ring writer (core/host/host_log.c) then dumps the ring bytes so
 * tests/ps5_core_ring_host.py can decode them with ps5/core_ring.py.
 */
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lkl_core_abi.h"
#include "host_internal.h"
#include "host_log_layout.h"
#include "core_ring_layout.h"
#include "ps5_abi.h"

_Static_assert(PS5_RING_HEADER_BYTES == sizeof(struct lkl_blob_header), "header bytes");
_Static_assert(PS5_RING_HDR_MAGIC == LKL_BLOB_MAGIC, "magic");
_Static_assert(PS5_RING_HDR_MAGIC_OFF == offsetof(struct lkl_blob_header, magic), "magic off");
_Static_assert(PS5_RING_HDR_VERSION_OFF == offsetof(struct lkl_blob_header, version), "version off");
_Static_assert(PS5_RING_HDR_IMAGE_SIZE_OFF == offsetof(struct lkl_blob_header, image_size), "image_size off");
_Static_assert(PS5_RING_HDR_TOTAL_SIZE_OFF == offsetof(struct lkl_blob_header, total_size), "total_size off");
_Static_assert(PS5_RING_HDR_LOG_OFF == offsetof(struct lkl_blob_header, log_off), "log_off");
_Static_assert(PS5_RING_HDR_LOG_SIZE == offsetof(struct lkl_blob_header, log_size), "log_size");
_Static_assert(PS5_RING_HEAD_OFF == offsetof(struct lkl_log_ring, head), "head");
_Static_assert(PS5_RING_ENTRIES_OFF == offsetof(struct lkl_log_ring, e), "entries");
_Static_assert(PS5_RING_ENTRIES == LKL_LOG_ENTRIES, "entry count");
_Static_assert(PS5_RING_ENTRY_BYTES == sizeof(struct lkl_log_entry), "entry bytes");
_Static_assert(PS5_RING_ENTRY_SEQ == offsetof(struct lkl_log_entry, seq), "seq");
_Static_assert(PS5_RING_ENTRY_LEN == offsetof(struct lkl_log_entry, len), "len");
_Static_assert(PS5_RING_ENTRY_DATA == offsetof(struct lkl_log_entry, data), "data");
_Static_assert(PS5_RING_PAYLOAD == LKL_LOG_PAYLOAD, "payload");
_Static_assert(PS5_RING_BYTES == sizeof(struct lkl_log_ring), "ring bytes");
_Static_assert(PS5_RING_MAX_READ >= PS5_RING_BYTES, "loader cap holds the ring");

extern struct lkl_log_ring lkl_core_log;
void lkl_host_dead(unsigned r) { (void)r; abort(); }

int main(int argc, char **argv)
{
    if (argc == 4 && !strcmp(argv[1], "dump")) {
        FILE *f = fopen(argv[2], "wb");
        int n = atoi(argv[3]);

        for (int i = 0; i < n; i++)
            lkl_printf("ring line %d: %s\n", i, i % 7 == 0 ? "a payload long enough to span consecutive reservations in the ring, more than 118 bytes of text so it splits" : "x");
        fwrite(&lkl_core_log, 1, sizeof(lkl_core_log), f);
        fclose(f);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "status")) {
        printf("%llu %llu %llu\n", (unsigned long long)PS5_STATUS(2, 2, 2, PS5_E_OK),
               (unsigned long long)PS5_STATUS(2, 0, 1, PS5_E_DETAIL(PS5_E_RELOC, 5)),
               (unsigned long long)PS5_STATUS(2, 1, 2, PS5_E_DETAIL(PS5_E_INIT, 22)));
        return 0;
    }
    printf("layout ok\n");
    return 0;
}
