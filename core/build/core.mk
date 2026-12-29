# Freestanding blob only: never link tools/lkl/liblkl-in.o or POSIX backends.
CORE_VERSION ?=
# Build target (core/include/lkl_target.h is the one selection point): freebsd (default, unchanged) or ps5.
LKL_TARGET ?= freebsd
# PS5 only: 1 = staged bring-up through INIT, 2 = release build through BOOT/HALT.
PS5_CORE_STAGES ?= 2
# PS5 only, host verification build ONLY (tests/ps5_blob_exec_host.py): -DPS5_HOST_TEST=1 accepts user-space pointers.  Never set for a console blob.
PS5_EXTRA_CFLAGS ?=
ifneq ($(filter $(LKL_TARGET),freebsd ps5),$(LKL_TARGET))
$(error LKL_TARGET must be freebsd or ps5)
endif
# profiled: recorders, traces and counters compiled in. release: none of them, in the core or the guest kernel (docs/BUILD_PROFILES.md).
INNEROS_PROFILE ?= profiled
ifeq ($(filter $(INNEROS_PROFILE),profiled release),)
$(error INNEROS_PROFILE must be profiled or release)
endif
PROFILING := $(filter profiled,$(INNEROS_PROFILE))
CORE_BUILD ?= $(if $(strip $(CORE_VERSION)),build/core-$(CORE_VERSION)$(if $(filter 1,$(LKL_CORE_TEST)),-test),$(if $(filter 1,$(LKL_CORE_TEST)),build/core-test,build/core))$(if $(filter ps5,$(LKL_TARGET)),-ps5)$(if $(filter 1,$(CORE_SMP)),-smp)
CORE_KERNEL_BUILD ?= $(if $(strip $(CORE_VERSION)),build/core-kernel-$(CORE_VERSION),build/core)$(if $(filter ps5,$(LKL_TARGET)),-ps5)$(if $(filter 1,$(CORE_THP)),-thp)$(if $(filter 1,$(CORE_SMP)),-smp)
CORE_CONTAINER_IMAGE ?= localhost/lklfb-ps5-build:latest
CORE_CC ?= gcc
CORE_LD ?= ld
CORE_OBJCOPY ?= objcopy
CORE_OBJDUMP ?= objdump
CORE_LKL_SOURCE ?= vendor/lkl
CORE_JOBS ?= 2
CORE_KERNEL_CACHE ?= $(HOME)/.cache/lkl-core/kernel-v1
CORE_KERNEL_CACHE_GB ?= 12
# The console's kernel fragment (config/lkl-ps5.config: 576 MiB vmalloc window, /proc counters, scanout contiguity), also the FreeBSD test build's: the kernel is stock 4 KiB either way.
CORE_PS5_KERNEL ?= 1
# Opt-in PS5 guest THP (docs/PS5_PT_CAPACITY_DESIGN.md L1): the kernel gets config/lkl-ps5-thp.config AND the core defines LKL_PS5_MAP2M (2 MiB leaf capability); both or neither (pack.py enforces it). Default OFF.
CORE_THP ?= 0
ifeq ($(CORE_THP),1)
ifneq ($(CORE_PS5_KERNEL),1)
$(error CORE_THP=1 needs the PS5 kernel (LKL_TARGET=ps5))
endif
endif
# The release recipe (ps5/release/core.env) has both; the FreeBSD build is its test build and has them too.
# 1: kernel gets config/lkl-containers.fragment (container runtimes, guest firewalls, VPNs).
CORE_CONTAINERS ?= $(if $(filter freebsd,$(LKL_TARGET)),1,0)
# 1: host USB devices over USB/IP: the guest kernel gets config/lkl-usb.fragment (vhci_hcd and the class drivers).
CORE_USBIP ?= $(if $(filter freebsd,$(LKL_TARGET)),1,0)
# 1: SMP kernel fragment and core-side multi-token support (default off).
CORE_SMP ?= 0
# Opt-in release diagnostic kernel: hung-task reports, paired with LKL_SLEEP_DIAG in ps5/release/core.env.
CORE_DIAG ?= 0
# The PS5 profiler requests and drains stack samples for each CPU;
# keep FreeBSD's SMP polling path and unused diagnostic ABI unchanged.
# What the release recipe's KCFLAGS adds to the console's kernel.
CONSOLE_KCFLAGS = $(if $(PROFILING),-DLKL_FAULT_SPLIT=1 -DLKL_FUTEX_WORD_PROBE=1)
CORE_KCFLAGS = $(KCFLAGS)$(if $(filter freebsd,$(LKL_TARGET)), $(CONSOLE_KCFLAGS))$(if $(and $(PROFILING),$(filter ps5,$(LKL_TARGET)),$(filter 1,$(CORE_SMP))), -DLKL_PS5_TOKEN_SAMPLER=1)$(if $(and $(filter 1,$(CORE_SMP)),$(filter 1,$(CORE_DIAG))), -DLKL_CURRENT_DIAG=1)
LKL_CORE_TEST ?= 0
# Keep debug symbols and assertions in test/diagnostic builds only.
CORE_DEBUG_CFLAGS = $(if $(filter 1,$(LKL_CORE_TEST) $(CORE_DIAG)),-g,-g0 -DNDEBUG)
CORE_CFLAGS = -O2 $(CORE_DEBUG_CFLAGS) -std=gnu11 -ffreestanding -fno-builtin \
	-fno-tree-loop-distribute-patterns -fno-stack-protector -fvisibility=hidden \
	-fPIC -mno-red-zone -mno-mmx -mno-sse -mno-sse2 -mno-avx \
	-msoft-float -fno-asynchronous-unwind-tables -fno-unwind-tables \
	-DLKL_CORE_TEST=$(LKL_CORE_TEST) -Icore/include -Icore/host -Icore/dev -Icore/vec -Icore/mm -Icore/proc -Icore/net -Icore/frame -Icore/console -Icore/bridge \
	-Ikernel/arch/lkl/include -I$(CORE_KERNEL_BUILD)/kernel -MMD -MP
ifeq ($(CORE_DIAG),1)
CORE_CFLAGS += -DLKL_PROF_DETAIL=1
endif
ifeq ($(PROFILING),)
CORE_CFLAGS += -DLKL_PROFILING=0
endif
# Audit extends the in-image Linux/core callback table: both sides must agree.
ifneq ($(findstring -DLKL_PROJ_AUDIT=1,$(CORE_KCFLAGS)),)
CORE_CFLAGS += -DLKL_PROJ_AUDIT=1
endif
ifeq ($(CORE_THP),1)
CORE_CFLAGS += -DLKL_PS5_MAP2M=1
endif
ifeq ($(CORE_USBIP),1)
CORE_CFLAGS += -DLKL_TARGET_USBIP=1
endif
ifeq ($(CORE_SMP),1)
CORE_CFLAGS += -DLKL_SMP=1
ifeq ($(CORE_DIAG),1)
CORE_CFLAGS += -DLKL_CURRENT_DIAG=1
endif
endif
CORE_SOURCES = core/entry/entry.S core/entry/blob_header.c core/entry/keep.c \
	core/entry/ctl.c core/entry/vec.c core/entry/reset.c \
	core/host/host_wait.c core/host/host_sem.c core/host/host_mutex.c \
	core/host/host_thread.c core/host/host_tls.c core/host/host_timer.c \
	core/host/host.c core/host/host_mem.c core/host/host_log.c \
	core/host/host_dead.c core/host/host_ops.c core/host/host_str.c core/host/host_jmp.S
CORE_SOURCES += core/host/host_selftest.c
CORE_SOURCES += core/host/host_ft.c
CORE_SOURCES += core/host/fd_acct.c
CORE_SOURCES += core/host/host_mw.c core/entry/host_ctl.c core/host/host_fs.c
CORE_SOURCES += core/dev/dev_env.c core/dev/dev_errno.c core/dev/dev_iomem.c \
	core/dev/dev_virtio.c core/dev/dev_vpci.c core/dev/dev_blk.c core/dev/dev_blk_file.c core/dev/dev_net.c core/dev/dev_net_nic.c core/dev/dev_gpu.c core/dev/dev_gpu_scanout.c core/dev/dev_gpu_wl.c core/dev/dev_gpu_vtest.c core/dev/dev_input.c core/dev/dev_rawhid.c core/dev/dev_snd.c core/dev/dev_snd_pa.c
CORE_SOURCES += core/entry/boot.c core/entry/module_meta.c core/entry/fault.c core/entry/test_k1.c core/entry/rootfs.c
CORE_SOURCES += core/entry/shutdown.c core/entry/storage.c
CORE_SOURCES += core/entry/lease.c core/entry/snap_kernel.c core/entry/guard.c
CORE_SOURCES += core/entry/wakewd.c core/entry/trail.c core/entry/eptwatch.c $(if $(PROFILING),core/entry/wrec.c)
CORE_SOURCES += core/host/host_stack.c core/host/host_obj.c
CORE_SOURCES += core/vec/vec_regs.c core/vec/vec_syscall.c core/vec/vec_build.c \
	core/vec/vec_dispatch.c core/vec/vec_trap.c core/vec/vec_sig.c core/vec/vec_fast.c core/vec/vec_trace.c core/vec/vec_segemu.c core/vec/vec_umip.c
CORE_SOURCES += core/mm/mm_proj.c core/mm/mm_selftest.c core/mm/pgown.c
CORE_SOURCES += core/proc/proc_core.c core/proc/proc_start.c core/proc/proc_exit.c \
	core/proc/proc_spawn.c core/proc/proc_umh.c core/proc/proc_xstate.c core/proc/proc_thread.c \
	core/proc/proc_fork.c core/proc/proc_exec.c
CORE_SOURCES += core/net/net_xlate.c core/net/net_nat.c
CORE_SOURCES += core/frame/frame.c core/console/console.c
CORE_SOURCES += core/bridge/bridge.c core/bridge/window.c
CORE_SOURCES += core/dev/dev_usbip.c
ifeq ($(LKL_TARGET),ps5)
ifeq ($(filter $(PS5_CORE_STAGES),1 2),)
$(error PS5_CORE_STAGES must be 1 or 2; the firmware-independent blob cannot build the old stage-0 shim)
endif
CORE_CFLAGS += -DLKL_TARGET_PS5=1 -DPS5_CORE_STAGES=$(PS5_CORE_STAGES) -Icore/target/ps5 -Icore/entry $(PS5_EXTRA_CFLAGS)
CORE_SOURCES += core/target/ps5/entry_ps5.S core/target/ps5/ps5_fw.c
# user-memory projection (WP-M2/M3, Ps5Mem): mm_proj.c includes core/target/ps5/mm_proj_target.inc (4 KiB PTEs in tables the core owns: ps5_ownpt.c); ps5_mm_adapt.c / mm_pte.c remain Sony's pmap adapter for the kernel arenas and the console self-tests
CORE_SOURCES += core/target/ps5/ps5_mm_adapt.c core/target/ps5/mm_pte.c core/target/ps5/ps5_mm_selftest.c core/target/ps5/ps5_ram.c core/target/ps5/ps5_ptpool.c core/target/ps5/ps5_lease_stats.c core/target/ps5/ps5_ram_selftest.c core/target/ps5/ps5_cfi.c core/target/ps5/ps5_exit.c core/target/ps5/ps5_blkprobe.c core/target/ps5/ps5_sig_scratch.c core/target/ps5/ps5_proctest.c core/target/ps5/ps5_ad_wait.c core/target/ps5/ps5_ad_thread2.c core/target/ps5/ps5_ad_thread1.c core/target/ps5/ps5_ad_fpu.c core/target/ps5/ps5_ad_signal.c core/target/ps5/ps5_ad_fdnet.c core/target/ps5/ps5_ad_bridgenet.c core/target/ps5/ps5_ad_shmkq.c
CORE_SOURCES += core/target/ps5/ps5_ad_shmmap.c core/target/ps5/ps5_pasid.c core/target/ps5/ps5_risk.c
CORE_SOURCES += core/target/ps5/ps5_s6_lines.c core/target/ps5/ps5_trail.c
CORE_SOURCES += core/target/ps5/ps5_ownpt.c                                                   # page tables the core owns under a user pmap (the endpoint projector, RAMMAP windows, the signal scratch): docs/PS5_OWNED_PAGE_TABLES.md
CORE_SOURCES += core/target/ps5/ps5_kmap.c                                                    # the core's own 4 KiB kernel-pmap mappings of guest frames (hosted vmalloc, the donated arena): docs/PS5_OWNED_PAGE_TABLES.md
CORE_SOURCES += core/target/ps5/ps5_ad_gdt.c core/target/ps5/ps5_ad_ldt.c                 # i386 guests: update_gdt_fsbase/gsbase (TLS bases) and ldt_set (the ELF32 code alias, modify_ldt): docs/ps5_p3/i386.md
CORE_SOURCES += core/target/ps5/ps5_epladder.c
CORE_SOURCES += core/target/ps5/ps5_netprobe.c
CORE_SOURCES += core/target/ps5/ps5_ft_stats.c
CORE_SOURCES += core/target/ps5/ps5_mw_stats.c core/target/ps5/ps5_mem.c
CORE_SOURCES += core/target/ps5/ps5_pri.c $(if $(PROFILING),core/target/ps5/ps5_prof.c core/target/ps5/ps5_gtl.c core/target/ps5/ps5_ledger.c)
ifneq ($(findstring -DLKL_PF=1,$(PS5_EXTRA_CFLAGS)),)
CORE_SOURCES += core/target/ps5/ps5_pf.c core/target/ps5/ps5_hostwait.c
endif
CORE_SOURCES += core/target/ps5/ps5_vitals.c core/target/ps5/ps5_vitals_fmt.c     # the panic record has a section of them (ps5_panicdump.c), so every profile does
CORE_SOURCES += core/target/ps5_diag/ps5_panicdiag.c core/target/ps5_diag/ps5_gpuhang.c core/target/ps5_diag/ps5_panicdump.c
CORE_SOURCES += core/target/ps5/ps5_ds4.c
CORE_SOURCES += core/target/ps5/ps5_bthid.c core/target/ps5/ps5_hostbe.c core/target/ps5/ps5_hostview.c core/target/ps5/ps5_hostfs.c core/target/ps5/ps5_stage.c core/target/ps5/ps5_tables.c core/target/ps5/ps5_adapt.c core/target/ps5/ps5_ampr_diag.c
CORE_SOURCES += core/target/ps5/ps5_hwdiag.c core/target/ps5/ps5_hwdiag_fmt.c       # boot-time MCA/PAT/MTRR report + memory-type event log (docs/PS5_FIRST_CORE_RUN.md "Memory-type audit")
CORE_SOURCES += core/target/ps5/ps5_hwdecomp.c core/target/ps5_hwdecomp/ps5_hwdecomp_lib.c   # opt-in hardware decompression experiment (ps5_hwdecomp=1; docs/PS5_HWDECOMP.md); the library has no firmware fact in it, so it lives outside the literal-lint tree core/target/ps5
CORE_PS5_PACK = --ps5-container $(CORE_BUILD)/lkl-core-ps5.blob
CORE_LDS = core/build/blob-ps5.lds
else
# The console's size-dispatched memcpy/memset/memmove (nothing of Sony's in it); the rest of the console's options are in core/include/lkl_target.h.
CORE_CFLAGS += -DLKL_TARGET_MEM_FAST=1
CORE_SOURCES += core/target/ps5/ps5_mem.c
endif
# A test's own -D for an option whose console value it cannot run (say why where it is passed).
CORE_CFLAGS_EXTRA ?=
CORE_CFLAGS += $(CORE_CFLAGS_EXTRA)
CORE_LDS ?= core/build/blob.lds
CORE_OBJECTS = $(addprefix $(CORE_BUILD)/obj/,$(addsuffix .o,$(basename $(CORE_SOURCES))))

.PHONY: core-blob core-blobs core-blob-native core-kernel core-kernel-native core-blob-closure
# Production and test objects never share an output directory.
CORE_BUILDER = python3 core/build/build.py --build '$(CORE_BUILD)' \
	--kernel-build '$(CORE_KERNEL_BUILD)' --source '$(CORE_LKL_SOURCE)' \
	--jobs '$(CORE_JOBS)' --cc '$(CORE_CC)' --ld '$(CORE_LD)' \
	--objcopy '$(CORE_OBJCOPY)' --objdump '$(CORE_OBJDUMP)' \
	--core-test '$(LKL_CORE_TEST)' --image '$(CORE_CONTAINER_IMAGE)' --kcflags='$(KCFLAGS)' --version='$(CORE_VERSION)' --lkl-target '$(LKL_TARGET)' --ps5-kernel '$(CORE_PS5_KERNEL)' --thp '$(CORE_THP)' --ps5-stages '$(PS5_CORE_STAGES)' --ps5-extra-cflags='$(PS5_EXTRA_CFLAGS)' $(if $(filter 1,$(CORE_CONTAINERS)),--containers) --usbip '$(CORE_USBIP)' \
	--smp '$(CORE_SMP)' --diag '$(CORE_DIAG)' --profile '$(INNEROS_PROFILE)' \
	--cache '$(CORE_KERNEL_CACHE)' --cache-gb '$(CORE_KERNEL_CACHE_GB)'
CORE_PRIVATE_BUILDER = python3 core/build/private.py --name '$(PRIVATE)' \
	--source '$(CORE_LKL_SOURCE)' --jobs '$(CORE_JOBS)' --cc '$(CORE_CC)' \
	--ld '$(CORE_LD)' --objcopy '$(CORE_OBJCOPY)' --objdump '$(CORE_OBJDUMP)' \
	--image '$(CORE_CONTAINER_IMAGE)' --kcflags='$(KCFLAGS)' \
	--smp '$(CORE_SMP)' $(if $(filter 1,$(CORE_CONTAINERS)),--containers) --usbip '$(CORE_USBIP)' --profile '$(INNEROS_PROFILE)' \
	--cache '$(CORE_KERNEL_CACHE)' --cache-gb '$(CORE_KERNEL_CACHE_GB)'
ifneq ($(strip $(PRIVATE)),)
ifneq ($(strip $(CORE_VERSION)),)
$(error CORE_VERSION and PRIVATE cannot be combined; use a new release version or a private experiment)
endif
core-blob:
	$(CORE_PRIVATE_BUILDER) --core-test '$(LKL_CORE_TEST)'
core-blobs:
	$(CORE_PRIVATE_BUILDER) --both
else
core-blob:
	$(CORE_BUILDER) --target core-blob-native

core-blobs:
	$(MAKE) core-blob LKL_CORE_TEST=0
	$(MAKE) core-blob LKL_CORE_TEST=1
endif

core-blob-native: $(CORE_BUILD)/lkl-core.bin


.PHONY: core-force
core-force:

.PHONY: core-build-open
core-build-open:
	python3 core/build/publication.py --check '$(CORE_BUILD)' --version='$(CORE_VERSION)'
	python3 core/build/publication.py --check '$(CORE_KERNEL_BUILD)'

# Resolve the publication guard before any compiler, linker or metadata writer,
# including direct parallel invocations of the internal native target.
$(CORE_BUILD)/source-inputs.json $(CORE_BUILD)/.flags $(CORE_OBJECTS) \
$(CORE_BUILD)/lkl-core.elf $(CORE_BUILD)/lkl-core.bin core-kernel-native: | core-build-open

# Capture before either compiler starts; the packer rejects mid-build changes.
$(CORE_BUILD)/source-inputs.json: core-force
	python3 core/build/provenance.py --capture $@

# Changing the default-off test knob must never reuse production objects.
$(CORE_BUILD)/.flags: core-force $(CORE_BUILD)/source-inputs.json
	@mkdir -p $(dir $@)
	@printf '%s\n' '$(CORE_CC) $(CORE_CFLAGS)' > $@.new; \
		if cmp -s $@.new $@; then rm $@.new; else mv $@.new $@; fi

$(CORE_OBJECTS): $(CORE_BUILD)/.flags
# kernel.py fingerprints the overlay and config; Kbuild handles object reuse.
core-kernel:
	$(CORE_BUILDER) --target core-kernel-native

core-kernel-args = --output $(CORE_KERNEL_BUILD) --source $(CORE_LKL_SOURCE) --jobs $(CORE_JOBS) --cc $(CORE_CC) --kcflags='$(CORE_KCFLAGS)' $(if $(filter 1,$(CORE_CONTAINERS)),--containers) $(if $(filter 1,$(CORE_PS5_KERNEL)),--ps5-kernel) $(if $(filter 1,$(CORE_THP)),--thp) $(if $(filter 1,$(CORE_SMP)),--smp) $(if $(filter 1,$(CORE_DIAG)),--diag) $(if $(filter 1,$(CORE_USBIP)),--usb) $(if $(PROFILING),,--release) --cache '$(CORE_KERNEL_CACHE)' --cache-gb '$(CORE_KERNEL_CACHE_GB)'

.PHONY: core-kernel-identity
core-kernel-identity:
	@python3 core/build/kernel.py $(core-kernel-args) --identity

core-kernel-native: $(CORE_BUILD)/source-inputs.json
	python3 core/build/kernel.py $(core-kernel-args)

$(CORE_KERNEL_BUILD)/kernel/lkl.o: core-kernel-native
	@test -s $@

$(CORE_BUILD)/obj/core/entry/module_meta.o: $(CORE_KERNEL_BUILD)/kernel/lkl.o

$(CORE_BUILD)/obj/%.o: %.c
	@mkdir -p $(dir $@)
	$(CORE_COMPILER_CACHE) $(CORE_CC) $(CORE_CFLAGS) -c $< -o $@

$(CORE_BUILD)/obj/%.o: %.S
	@mkdir -p $(dir $@)
	$(CORE_COMPILER_CACHE) $(CORE_CC) $(CORE_CFLAGS) -c $< -o $@

# GNU ld's GOTPCRELX relaxation can turn a function-pointer PUSH in the
# partially linked LKL object into CALL. Preserve the original PIC opcodes.
$(CORE_BUILD)/lkl-core.elf: $(CORE_OBJECTS) $(CORE_KERNEL_BUILD)/kernel/lkl.o $(CORE_LDS)
	$(CORE_LD) -pie -static --no-dynamic-linker --no-undefined --no-relax -Bsymbolic \
		$(if $(filter 1,$(CORE_SMP)),--defsym=__lkl_smp_blob=1) \
		-z notext -z noexecstack -T $(CORE_LDS) -Map $(CORE_BUILD)/lkl-core.map \
		-o $@ $(CORE_OBJECTS) $(CORE_KERNEL_BUILD)/kernel/lkl.o

$(CORE_BUILD)/lkl-core.bin: $(CORE_BUILD)/lkl-core.elf $(CORE_BUILD)/source-inputs.json core/build/pack.py core/build/kallsyms.py core/build/elf.py core/build/layout.py core/build/bundle.py core/build/provenance.py core/build/includes.py core/build/publication.py $(wildcard core/include/*.h)
	CORE_CC=$(CORE_CC) LKL_TARGET=$(LKL_TARGET) python3 core/build/pack.py $< $@ --objcopy $(CORE_OBJCOPY) --ld $(CORE_LD) --core-test $(LKL_CORE_TEST) \
		--source-input $(CORE_BUILD)/source-inputs.json --config $(CORE_KERNEL_BUILD)/kernel/.config --flags $(CORE_BUILD)/.flags --version='$(CORE_VERSION)' $(CORE_PS5_PACK)

core-blob-closure: core-blob
	CORE_CC=$(CORE_CC) python3 tests/core_blob_closure_host.py $(CORE_BUILD)/lkl-core.bin --objdump $(CORE_OBJDUMP)

-include $(CORE_OBJECTS:.o=.d)
