# FreeBSD 11.4 / 14.4 native user-space controller (plain cc and native make).
CC ?= cc
CFLAGS ?= -O2 -g
INCLUDES = -I../../core/include -I../../core/host -I../../core/net -I../../core/mm \
	-I../../include -I../../host/freebsd -I../../src/lkl
CPPFLAGS += $(INCLUDES)
CFLAGS += -std=gnu11 -Wall -Wextra -Werror -pthread

SOURCES = lklctl.c balloon_gpu_e2e.c hostfs_cmd.c iso_boot.c k0.c ../../host/freebsd/display_rfb.c \
	../../host/freebsd/display_presenter.c ../../host/freebsd/console_server.c \
	../../host/freebsd/config.c ../../src/lkl/acct.c ../../src/lkl/kobs_drain.c \
	../../src/lkl/profile_ledger.c ../../src/lkl/profile_stdio.c ../../ps5/storage/sha256.c
HEADERS = iso_boot.h gpu_e2e/ps5_balloon_gpud.h gpu_e2e/ps5_balloon_heap.h gpu_e2e/ps5_balloon_policy.h gpu_e2e/radv_ps5_placement.h ../../core/include/lkl_core_abi.h ../../core/include/lkl_core_test_abi.h \
	../../core/host/lkl_host_selftest.h ../../core/net/lkl_net_selftest.h \
	../../core/mm/lkl_mm_selftest.h ../../include/lkl_acct.h ../../include/lkl_kobs.h \
	../../include/lkl_profile.h ../../include/lkl_profile_stdio.h \
	../../include/lkl_console_server.h ../../include/lkl_config.h \
	../../host/freebsd/display_rfb.h ../../host/freebsd/display_presenter.h \
	../../src/lkl/display.h ../../ps5/storage/sha256.h

ASSETS = ../../host/freebsd/xterm_assets.S ../../vendor/xterm/xterm.js \
	../../vendor/xterm/xterm.css ../../vendor/xterm/addon-fit.js

all: lklctl hostexecd
hostexecd: hostexecd.c ../../core/include/lkl_hostexec_proto.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) hostexecd.c $(LDLIBS) -o $@
lklctl: $(SOURCES) $(HEADERS) xterm_assets.o
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) $(SOURCES) xterm_assets.o -lpthread $(LDLIBS) -o $@
xterm_assets.o: $(ASSETS)
	$(CC) -Wa,-I../.. -c ../../host/freebsd/xterm_assets.S -o $@
clean:
	rm -f lklctl hostexecd xterm_assets.o
.PHONY: all clean
