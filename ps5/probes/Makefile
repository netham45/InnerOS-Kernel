# PS5 payloads that the current loader path still builds: the ps5log logging pipeline and its first console run (hello_log).
# The legacy supervisor-runtime probes, receivers and guest scripts were retired (2026-11-19).
ROOT := $(abspath ../..)
CC := $(ROOT)/ps5/cross/bin/prospero-clang
OUT := $(ROOT)/build/ps5/probes
CFLAGS := -std=gnu11 -O2 -g -Wall -Wextra -Werror -pthread -I.
COMMON := ps5log.c
.DEFAULT_GOAL := all

.PHONY: all test-sha256 host-bfs-probe host-stripe-probe host-wide-stripe-probe
all: $(OUT)/lklfb-hello-log.elf

# The sha256 used by lklctl and the loader tooling.
test-sha256: $(ROOT)/ps5/storage/test_sha256.c \
		$(ROOT)/ps5/storage/sha256.c $(ROOT)/ps5/storage/sha256.h
	mkdir -p $(ROOT)/build/ps5/rootfs/tests
	cc -std=c11 -O2 -g -Wall -Wextra -Werror \
	    -I$(ROOT)/ps5/storage $(ROOT)/ps5/storage/test_sha256.c \
	    $(ROOT)/ps5/storage/sha256.c \
	    -o $(ROOT)/build/ps5/rootfs/tests/test-sha256
	$(ROOT)/build/ps5/rootfs/tests/test-sha256

# First console run of the logging pipeline: ps5log only.
$(OUT)/lklfb-hello-log.elf: hello_log.c ps5log.h $(COMMON)
	@test "$(LKLFB_PS5_BUILD_ENV)" = 1 || (echo 'Use ps5/env/run make -C ps5/probes' >&2; exit 1)
	mkdir -p $(OUT)
	$(CC) $(CFLAGS) hello_log.c $(COMMON) -o $@

host-bfs-probe: $(OUT)/lklfb-host-bfs-probe.elf
$(OUT)/lklfb-host-bfs-probe.elf: host_bfs_probe.c ps5log.h $(COMMON)
	@test "$(LKLFB_PS5_BUILD_ENV)" = 1 || (echo 'Use ps5/env/run make -C ps5/probes host-bfs-probe' >&2; exit 1)
	mkdir -p $(OUT)
	$(CC) $(CFLAGS) host_bfs_probe.c $(COMMON) -o $@

host-stripe-probe: $(OUT)/lklfb-host-stripe-probe.elf
$(OUT)/lklfb-host-stripe-probe.elf: host_stripe_probe.c ps5log.h $(COMMON)
	@test "$(LKLFB_PS5_BUILD_ENV)" = 1 || (echo 'Use ps5/env/run make -C ps5/probes host-stripe-probe' >&2; exit 1)
	mkdir -p $(OUT)
	$(CC) $(CFLAGS) host_stripe_probe.c $(COMMON) -o $@

host-wide-stripe-probe: $(OUT)/lklfb-host-wide-stripe-probe.elf
$(OUT)/lklfb-host-wide-stripe-probe.elf: host_wide_stripe_probe.c ps5log.h $(COMMON)
	@test "$(LKLFB_PS5_BUILD_ENV)" = 1 || (echo 'Use ps5/env/run make -C ps5/probes host-wide-stripe-probe' >&2; exit 1)
	mkdir -p $(OUT)
	$(CC) $(CFLAGS) host_wide_stripe_probe.c $(COMMON) -o $@
