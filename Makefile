.DEFAULT_GOAL := core-blobs

.PHONY: all lklctl fetch sources vm bootstrap sync sync-lkl environment kvmhost-sync kvmhost-artifacts

all: core-blobs

.PHONY: probe-console-sessions-host
probe-console-sessions-host:
	python3 tests/native_console_sessions_host.py

lklctl:
	$(MAKE) -C tools/lklctl

VM_ACCELERATOR ?= tcg
VM_CPU ?=
VM_MEMORY ?= 4096
VM_CPUS ?= 4
VM_PORT ?= 2222
VM_RUNTIME_SSH_PORT ?= 2223
VM_RFB_PORT ?= 5902
VM_DISCARD ?= 1
LKL_HOST_SOCKET_SSH_PORT ?= $(VM_RUNTIME_SSH_PORT)
LKL_HOST_SOCKET_VNC_PORT ?= 5901
LKL_DESKTOP_VM_PORT ?= 2252
LKL_SSH_CLIENT_ORIGIN ?= freebsd
KVMHOST_RUNTIME_SSH_PORT ?= 2223
KVMHOST_VM_PORT ?= $(VM_PORT)
KVMHOST ?= kvmhost
KVMHOST_ROOT ?= /root/lkl-freebsd
LINUX_GLIBC_CC ?= x86_64-linux-gnu-gcc
LKL_TEST_IMAGE ?= build/ubuntu-rootfs.ext4


PS5_ROOT := $(abspath $(dir $(firstword $(MAKEFILE_LIST))))/ps5

.PHONY: ps5-env ps5-sdk ps5-compat ps5-rootfs ps5-storage-stage
ps5-env:
	@'$(PS5_ROOT)/env/run' --build

ps5-sdk:
	@if [ "$${LKLFB_PS5_BUILD_ENV:-0}" != 1 ]; then \
		'$(PS5_ROOT)/env/run' $(MAKE) -C '$(CURDIR)' ps5-sdk; \
	else \
		'$(PS5_ROOT)/install-sdk.sh'; \
	fi

ps5-compat:
	@if [ "$${LKLFB_PS5_BUILD_ENV:-0}" != 1 ]; then \
		'$(PS5_ROOT)/env/run' $(MAKE) -C '$(CURDIR)' ps5-compat; \
	else \
		'$(PS5_ROOT)/install-sdk.sh'; \
		'$(PS5_ROOT)/cross/bootstrap-compat.sh'; \
		'$(PS5_ROOT)/cross/test-fd-compat.sh'; \
	fi

ps5-rootfs:
	@'$(PS5_ROOT)/storage/build-rootfs.sh'

ps5-storage-stage: ps5-sdk ps5-rootfs
	@'$(PS5_ROOT)/env/run' $(MAKE) -C '$(PS5_ROOT)/probes' storage

fetch:
	python3 scripts/vm-fetch.py

sources:
	python3 scripts/source-fetch.py

freebsd-sources:
	python3 scripts/source-fetch.py --freebsd

vm:
	python3 scripts/vm-run.py --accelerator '$(VM_ACCELERATOR)' --memory '$(VM_MEMORY)' --cpus '$(VM_CPUS)' --port '$(VM_PORT)' --runtime-ssh-port '$(VM_RUNTIME_SSH_PORT)' $(if $(filter 1 yes true on,$(VM_DISCARD)),--discard,--no-discard) $(if $(VM_CPU),--cpu '$(VM_CPU)')

bootstrap:
	python3 scripts/vm-bootstrap.py

sync:
	python3 scripts/vm-sync.py

kvmhost-sync:
	sh scripts/kvmhost-sync.sh '$(KVMHOST)' '$(KVMHOST_ROOT)' '$(KVMHOST_RUNTIME_SSH_PORT)' '$(KVMHOST_VM_PORT)'

kvmhost-artifacts:
	sh scripts/kvmhost-artifacts.sh '$(KVMHOST)' '$(KVMHOST_ROOT)'

sync-lkl:
	python3 scripts/vm-sync.py --lkl

sync-freebsd:
	python3 scripts/vm-sync.py --freebsd

environment:
	python3 scripts/record-environment.py

.PHONY: ubuntu-image
ubuntu-image:
	python3 scripts/ubuntu-image.py

build/ps5-syscall-bench/bench: fixtures/ps5-syscall-bench/bench.c
	mkdir -p $(dir $@)
	$(LINUX_GLIBC_CC) -std=gnu11 -O2 -g -Wall -Wextra -Werror \
		-static -pthread -fno-pie -no-pie $< -o $@

build/ps5-syscall-sweep/syscalls.tar.xz: build/ps5-syscall-bench/bench \
		fixtures/ps5-syscall-sweep/build.py fixtures/ps5-syscall-sweep/sweep.c \
		kernel/.upstream
	python3 fixtures/ps5-syscall-sweep/build.py

build/ps5-lmbench/lmbench.tar.xz: fixtures/ps5-lmbench/build.py \
		fixtures/ps5-lmbench/guest-signal-return.c sources.lock.json
	python3 fixtures/ps5-lmbench/build.py

build/ps5log-backpressure-test: probes/ps5log_backpressure_test.c \
		ps5/probes/ps5log.c ps5/probes/ps5log.h
	mkdir -p $(dir $@)
	cc -std=c11 -O2 -Wall -Wextra -Werror -pthread $< -o $@
.PHONY: probe-ps5log-backpressure-host
probe-ps5log-backpressure-host: build/ps5log-backpressure-test
	timeout 20 ./build/ps5log-backpressure-test

build/memory-attribution-host: tests/memory_attribution_host.c \
		host/freebsd/memory_attribution.h
	mkdir -p $(dir $@)
	cc -std=c11 -O2 -Wall -Wextra -Werror -Ihost/freebsd $< -o $@

.PHONY: probe-memory-attribution-host
probe-memory-attribution-host: build/memory-attribution-host
	./build/memory-attribution-host

PS5_PROFILE_DIR = build/ps5profile

$(PS5_PROFILE_DIR)/libps5profile.so: host/freebsd/ps5profile/ps5_profile.c
	mkdir -p $(PS5_PROFILE_DIR)
	cc -std=gnu11 -O2 -g -Wall -Wextra -Werror -fPIC -shared -pthread \
	    $< -o $@

$(PS5_PROFILE_DIR)/test-profile: host/freebsd/ps5profile/test_profile.c
	mkdir -p $(PS5_PROFILE_DIR)
	cc -std=gnu11 -O2 -g -Wall -Wextra -Werror -pthread $< -o $@

$(PS5_PROFILE_DIR)/test-raw-syscall: \
		host/freebsd/ps5profile/test_raw_syscall.c \
		host/freebsd/ps5profile/raw_syscall.c
	mkdir -p $(PS5_PROFILE_DIR)
	cc -std=gnu11 -O2 -g -Wall -Wextra -Werror $^ -o $@

.PHONY: ps5-profile-build ps5-profile-test
ps5-profile-build: $(PS5_PROFILE_DIR)/libps5profile.so \
	$(PS5_PROFILE_DIR)/test-profile $(PS5_PROFILE_DIR)/test-raw-syscall

ps5-profile-test: ps5-profile-build
	env PS5PROFILE_RAW_FD_KERNEL_BUGS=1 \
	    LD_PRELOAD=$(CURDIR)/$(PS5_PROFILE_DIR)/libps5profile.so \
	    $(PS5_PROFILE_DIR)/test-profile
	$(PS5_PROFILE_DIR)/test-raw-syscall


.PHONY: verify-xterm-assets
verify-xterm-assets:
	python3 scripts/verify-xterm-assets.py

build/boundary-fixtures/%-linux: fixtures/%.S include/linux_x86_syscalls.h
	mkdir -p $(dir $@)
	clang --target=x86_64-unknown-linux-gnu $(FIXTURE_CPPFLAGS) -c $< -o $@.o
	ld.lld -m elf_x86_64 -static --build-id=none -e _start -z noexecstack $@.o -o $@


probe-ubuntu-sandbox-units:
	sh scripts/probe-ubuntu-sandbox-units.sh

.PHONY: probe-ubuntu-pid1-two-hop
probe-ubuntu-pid1-two-hop:
	LKL_SSH_SERVER_MODE=pid1 LKL_HOST_SOCKET_SSH_PORT=$(LKL_HOST_SOCKET_SSH_PORT) \
	    LKL_SSH_PROBE_KEY=build/lkl-ssh-pid1 \
	    LKL_SSH_TWO_HOP_COMMAND_TRANSCRIPT=artifacts/ubuntu-pid1-two-hop-command.log \
	    LKL_SSH_TWO_HOP_INTERACTIVE_TRANSCRIPT=artifacts/ubuntu-pid1-two-hop-interactive.log \
	    LKL_SSH_TWO_HOP_STATUS_RECORD=artifacts/ubuntu-pid1-two-hop-status.txt \
	    ./scripts/probe-ubuntu-ssh-two-hop.sh

.PHONY: probe-ubuntu-ssh-two-hop
probe-ubuntu-ssh-two-hop:
	LKL_HOST_SOCKET_SSH_PORT=$(LKL_HOST_SOCKET_SSH_PORT) ./scripts/probe-ubuntu-ssh-two-hop.sh

.PHONY: probe-ubuntu-network-package
probe-ubuntu-network-package:
	LKL_HOST_SOCKET_SSH_PORT=$(LKL_HOST_SOCKET_SSH_PORT) \
	    ./scripts/probe-ubuntu-network-package.sh

# Kernel-resident PIC image; intentionally independent of userspace liblkl.
include core/build/core.mk
