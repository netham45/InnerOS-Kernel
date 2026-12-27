# SPDX-License-Identifier: GPL-2.0

KBUILD_CFLAGS += -fno-builtin

# External-user tasks execute the Linux x86-64 syscall and ELF ABI.  Expose
# that ABI architecture through uname(2), rather than the embedding arch name.
UTS_MACHINE := x86_64

exec_format = $(firstword $(subst -, ,$(CONFIG_OUTPUT_FORMAT)))

ifneq (,$(filter elf64 elf32,$(exec_format)))
KBUILD_CFLAGS += -fPIC
else ifneq (,$(filter pe,$(exec_format)))
ifneq ($(CONFIG_OUTPUT_FORMAT),pe-x86-64)
prefix=_
KBUILD_CFLAGS += -fno-leading-underscore
endif
# workaround for #include_next<stdarg.h> errors
LINUXINCLUDE := -isystem arch/lkl/include/system $(LINUXINCLUDE)
# workaround for https://gcc.gnu.org/bugzilla/show_bug.cgi?id=52991
KBUILD_CFLAGS += -mno-ms-bitfields -D__DISABLE_EXPORTS
else ifneq (,$(CONFIG_OUTPUT_FORMAT))
$(error Unrecognized platform: $(CONFIG_OUTPUT_FORMAT))
endif

ifeq ($(CONFIG_LKL_HOST_FREEBSD_KERNEL),y)
KBUILD_CFLAGS += -fPIC -mno-red-zone -mno-mmx -mno-sse -mno-sse2 \
	-mno-avx -msoft-float -fno-asynchronous-unwind-tables
KBUILD_AFLAGS += -mno-red-zone -mno-mmx -mno-sse -mno-sse2 -mno-avx
endif

ifeq ($(shell uname -s), Linux)
NPROC=$(shell nproc)
else ifneq ($(shell uname -s | grep MSYS),)
NPROC=${NUMBER_OF_PROCESSORS}
else # e.g., FreeBSD
NPROC=$(shell sysctl -n hw.ncpu)
endif

LDFLAGS_vmlinux += -r
LKL_ENTRY_POINTS := lkl_start_kernel lkl_select_ostree_boot lkl_set_initrd lkl_sys_halt lkl_syscall lkl_trigger_irq lkl_irq_resteer_cpu \
	lkl_get_free_irq lkl_put_irq lkl_is_running lkl_va_layout_plan lkl_bug lkl_printf \
	lkl_init lkl_cleanup lkl_sched_profile_snapshot lkl_cpu_lease_snapshot \
	lkl_cpu_fatal_snapshot lkl_cpu_lease_profile_snapshot \
	lkl_ext_user_cpu_acct_snapshot lkl_external_task_acct_stamps \
	lkl_thread_cap_snapshot \
	lkl_cpu_acct_ext_other_sites lkl_cpu_acct_syscall_steps \
	lkl_cpu_acct_switch_steps lkl_cpu_acct_clock_snapshot \
	lkl_cpu_acct_runs_snapshot lkl_cpu_acct_holdhist_snapshot \
	lkl_guest_clock_origin_ns lkl_guest_monotonic_ns lkl_futex_acct_enable lkl_futex_acct_snapshot lkl_wq_acct_enable lkl_wq_acct_snapshot lkl_sclat_enable lkl_bind_prof_enable lkl_bind_why_snapshot lkl_swtrace_snapshot lkl_external_task_phase lkl_external_task_sclat_get lkl_cpu_prof_configure lkl_cpu_acct_keystat_snapshot lkl_cpu_sample_configure \
	lkl_cpu_acct_phases_snapshot lkl_cpu_acct_ext_runs \
	lkl_cpu_acct_idle_snapshot lkl_cpu_acct_longholds_snapshot \
	lkl_cpu_acct_irqs_snapshot lkl_cpu_acct_mn_snapshot lkl_external_task_mn_exec_signal_tsc lkl_cpu_acct_preempt_snapshot lkl_cpu_acct_slices_snapshot lkl_cpu_acct_stalls_snapshot lkl_cpu_acct_stall_enable lkl_external_stuck_snapshot lkl_wake_audit_kernel_snapshot lkl_external_guest_census_snapshot lkl_cpu_lease_peek lkl_cpu_lease_peek_cpu \
	lkl_cpu_acct_cputime_enable lkl_ext_user_clear_frontiers \
	lkl_external_task_claim_init lkl_external_task_note_user_ns lkl_external_task_vcpu \
	lkl_irq_lease_check_enable lkl_irq_lease_check_get lkl_cpu_dead_mark lkl_cpu_dead_clear arch_local_save_flags arch_local_irq_restore lkl_external_task_set_kthread \
	lkl_sched_stale_check_enable lkl_sched_stale_new_get lkl_cpu_quiesce_try lkl_cpu_quiesce_confirm lkl_cpu_quiesce_arm lkl_cpu_ctl_arm lkl_cpu_lease_owner lkl_cpu_held_by_self lkl_ncpus lkl_cpu_owner \
	lkl_external_task_fast_bind lkl_external_task_fast_recheck lkl_external_task_fast_ident lkl_external_task_fast_futex_wake lkl_external_task_fast_futex_wait lkl_external_task_fast_yield lkl_external_futex_fast_enable lkl_external_ident_enable lkl_ext_user_register_ldt_ops lkl_ext_user_register_cputime_ops lkl_ext_user_register_membarrier_ops lkl_ext_user_register_cpu_ops lkl_ext_user_segemu lkl_ext_user_ldt_snapshot lkl_ext_user_register_umh_ops lkl_umh_exec lkl_umh_done \
	lkl_ext_user_wine_patch_snapshot \
	lkl_external_futex_fast_supported lkl_ext_user_fault_split_snapshot \
	lkl_wait_track_snapshot $(if $(CONFIG_LKL_PROFILING),lkl_sysprof_snapshot) \
	lkl_external_task_bind lkl_external_task_bind_diagnostic \
	lkl_external_task_try_bind lkl_external_task_unbind \
	lkl_external_task_get_identity lkl_external_task_clone \
	lkl_external_task_seccomp \
	lkl_external_task_commit lkl_external_task_rollback \
	lkl_external_task_exit_commit \
	lkl_external_task_group_exit_commit lkl_external_task_wait \
	lkl_external_task_release lkl_external_task_set_signal_notifier \
	lkl_external_task_queue_signal lkl_external_task_force_fault \
	lkl_external_task_sigaltstack lkl_external_task_signal_enter \
	lkl_external_task_select_signal lkl_external_task_signal_complete \
	lkl_external_task_release_mm lkl_external_task_prepare_halt \
	lkl_external_console_install \
	lkl_external_file_pin lkl_external_file_open \
	lkl_external_file_retain lkl_external_file_pread \
	lkl_external_file_read lkl_external_file_pread_fd \
	lkl_external_file_release lkl_external_file_release_halt lkl_external_file_chdir \
	lkl_external_mapping_create lkl_external_mapping_create_sysv_shm \
	lkl_external_drm_mapping_create lkl_external_mapping_retain \
	lkl_external_mapping_split \
	lkl_external_mapping_clone lkl_external_mapping_protect \
	lkl_external_mapping_sync lkl_external_mapping_close \
	lkl_external_mapping_set_revoke_handler \
	lkl_external_mapping_pin lkl_external_mapping_unpin \
	lkl_external_mapping_begin lkl_external_mapping_end \
	lkl_external_task_futex lkl_external_task_exec \
	lkl_external_task_clone_tid lkl_external_task_set_tid_address \
	lkl_external_task_set_robust_list lkl_external_task_get_robust_list \
	lkl_external_task_exit_prepare lkl_external_task_exit_group \
	lkl_external_task_wait4 lkl_external_task_waitid \
	lkl_external_task_cancel_wait \
	lkl_external_task_alarm lkl_external_task_vfork_wait \
	lkl_external_task_vfork_cancel lkl_external_task_exec_detach

ifeq ($(CONFIG_LKL_HOST_FREEBSD_KERNEL),y)
# Sleepable entry boundaries and per-endpoint registration for the core.
LKL_ENTRY_POINTS += lkl_cpu_get lkl_cpu_put \
	lkl_ext_user_register_xstate_ops lkl_ext_user_detach_vmspace \
	lkl_external_task_set_reap_notifier lkl_external_task_get_comm lkl_external_task_get_exe_path \
	lkl_external_task_get_ids lkl_external_task_take_stack \
	lkl_external_task_adopt_orphan lkl_external_count_user_tasks \
	lkl_ext_user_lifecycle_abort lkl_tty_bridge_attach lkl_external_console_input_wake \
	lkl_ext_user_vfork_wait lkl_bridge_register_ops \
	lkl_storage_want lkl_storage_kick lkl_storage_answer
endif

ifeq ($(CONFIG_LKL_OBSERVABILITY),y)
LKL_ENTRY_POINTS += lkl_observability_snapshot
endif

LKL_ENTRY_POINTS += \
	lkl_ext_user_syscall lkl_ext_user_resume lkl_ext_user_fault \
	lkl_ext_user_ia32_task lkl_ext_user_umip_ldt lkl_ext_user_vdso32_entry \
	lkl_ext_user_syscall_fused lkl_ext_user_stop \
	lkl_ext_user_set_xstate lkl_ext_user_get_xstate \
	lkl_ext_user_take_signal_events lkl_ext_user_register_projection_ops \
	lkl_ext_user_attach_vmspace lkl_ext_user_attach_vmspace_unbound \
	lkl_ext_user_flush_projection lkl_ext_user_projection_pending \
	lkl_ext_user_project_page lkl_ext_user_page_fault \
	lkl_ext_user_copy_from_task lkl_ext_user_page_backing \
	lkl_ext_user_uaccess_profile_snapshot lkl_ext_user_lockless_profile_snapshot lkl_ext_user_fault_log_snapshot lkl_ext_user_entry_diag_snapshot lkl_ext_user_mm_profile_snapshot lkl_ext_user_uaccess_guard_rejections \
	lkl_ext_user_fault_profile_snapshot lkl_ext_user_native_ready_snapshot \
	lkl_ext_user_inval_profile_snapshot lkl_ext_user_page_state \
	lkl_ext_user_vma_snapshot lkl_ext_user_take_lifecycle \
	lkl_ext_user_lifecycle_started lkl_ext_user_exec lkl_ext_user_vfork_complete

ifeq ($(CONFIG_OUTPUT_FORMAT),elf32-i386)
LKL_ENTRY_POINTS += \
	__x86.get_pc_thunk.bx __x86.get_pc_thunk.dx __x86.get_pc_thunk.ax \
	__x86.get_pc_thunk.cx __x86.get_pc_thunk.si __x86.get_pc_thunk.di
endif

ifeq ($(CONFIG_LKL_SMP),y)
LKL_ENTRY_POINTS += lkl_cpu_dead_release lkl_thread_borrowed_schedule_refusals \
	lkl_thread_borrowed_schedule_site lkl_register_smp_host_ops
LKL_ENTRY_POINTS += lkl_cpu_token_acct_snapshot lkl_cpu_wait_kind_snapshot
LKL_ENTRY_POINTS += lkl_cpu_acct_bind_snapshot
LKL_ENTRY_POINTS += lkl_host_control_acct_snapshot lkl_sched_load_snapshot
LKL_ENTRY_POINTS += lkl_cpu_carrier_passes
endif
ifneq ($(findstring -DLKL_PS5_TOKEN_SAMPLER=1,$(KCFLAGS)),)
LKL_ENTRY_POINTS += lkl_cpu_sample_request_cpu lkl_cpu_sample_missed_cpu lkl_cpu_samples_snapshot_cpu
else
LKL_ENTRY_POINTS += lkl_cpu_sample_request lkl_cpu_sample_missed lkl_cpu_samples_snapshot
endif
ifneq ($(findstring -DLKL_PF=1,$(KCFLAGS)),)
LKL_ENTRY_POINTS += lkl_pf_guest_clocks lkl_pf_guest_tsc_mult \
	lkl_pf_mem_window lkl_pf_blk_gtid lkl_pf_resolve_user_pc lkl_pf_kpc_request \
	lkl_pf_host_gtid
LKL_ENTRY_POINTS += lkl_ext_user_syscall_pf
LKL_ENTRY_POINTS += lkl_ext_user_page_fault_pf
LKL_ENTRY_POINTS += lkl_pf_group_target
endif

ifeq ($(CONFIG_LKL_SMP),y)
LKL_ENTRY_POINTS += lkl_external_task_handle_generation \
	lkl_external_task_get_identity_checked lkl_external_task_get_ids_checked
LKL_ENTRY_POINTS += lkl_external_task_queue_signal_checked
endif

core-y += arch/lkl/kernel/
core-y += arch/lkl/lib/
core-y += arch/lkl/mm/
core-y += arch/lkl/drivers/

configh-y = printf "/* this header is autogenerated */\n"
configh-$(CONFIG_64BIT) += && printf '\#define LKL_CONFIG_64BIT 1\n'
configh-$(CONFIG_CPU_BIG_ENDIAN) += && printf '\#define LKL_CONFIG_CPU_BIG_ENDIAN 1\n'

quiet_cmd_gen_configh = GEN     $@
      cmd_gen_configh = mkdir -p $(dir $@); ($(configh-y)) > $@

targets += arch/lkl/include/generated/uapi/asm/config.h

arch/lkl/include/generated/uapi/asm/config.h: FORCE
	$(call if_changed,gen_configh)

archprepare: arch/lkl/include/generated/uapi/asm/config.h

# External users make native x86-64 calls, not asm-generic LKL calls.
lkl_x64_syscalls := $(srctree)/arch/x86/entry/syscalls/syscall_64.tbl
quiet_cmd_lkl_x64_unistd = SYSHDR  $@
      cmd_lkl_x64_unistd = mkdir -p $(dir $@); \
	$(CONFIG_SHELL) $(srctree)/scripts/syscallhdr.sh \
		--abis common,64 --emit-nr --prefix lkl_x64_ $< $@

arch/lkl/include/generated/asm/lkl_x64_unistd.h: $(lkl_x64_syscalls) $(srctree)/scripts/syscallhdr.sh FORCE
	$(call if_changed,lkl_x64_unistd)

targets += arch/lkl/include/generated/asm/lkl_x64_unistd.h
archprepare: arch/lkl/include/generated/asm/lkl_x64_unistd.h

all: lkl.o arch/lkl/include/generated/uapi/asm/syscall_defs.h

# The recipe runs on every build because 'vmlinux' is PHONY in the top-level
# Makefile, so we cannot use $(if_changed) (newer-prereqs filters out PHONY,
# making it miss real vmlinux content changes). Instead, write to a tmp file
# and cmp before replacing, so $@'s mtime is preserved on no-op rebuilds and
# downstream consumers (e.g. tools/lkl/liblkl.a) are not relinked needlessly.
# The relocatable vmlinux link aligns the per-CPU VMA, not the ELF input
# section alignment. Keep the template page-aligned when the core relinks it.
ifeq ($(CONFIG_LKL_SMP),y)
LKL_OBJCOPY_FLAGS += --set-section-alignment .data..percpu=4096
endif

quiet_cmd_link_lkl = OBJCOPY $@
      cmd_link_lkl = $(OBJCOPY) $(if $(KEEP_EH_FRAMES),,-R .eh_frame) \
                     -R .syscall_defs \
                     $(LKL_OBJCOPY_FLAGS) \
                     $(foreach sym,$(LKL_ENTRY_POINTS),-G$(prefix)$(sym)) \
                     --prefix-symbols=$(prefix) $< $@.new && \
                     { if cmp -s $@.new $@; then rm -f $@.new; \
                       else mv -f $@.new $@; fi; }

lkl.o: vmlinux
	$(call cmd,link_lkl)

quiet_cmd_gen_syscall_defs = OBJCOPY $@
      cmd_gen_syscall_defs = $(OBJCOPY) -j .syscall_defs -O binary \
                             --set-section-flags .syscall_defs=alloc $< $@.raw && \
                             tr -d '\000' < $@.raw > $@.new && rm -f $@.raw && \
                             { if cmp -s $@.new $@; then rm -f $@.new; \
                               else mv -f $@.new $@; fi; }

arch/lkl/include/generated/uapi/asm/syscall_defs.h: vmlinux
	$(call cmd,gen_syscall_defs)

install: scripts_unifdef
	@echo "  INSTALL	$(INSTALL_PATH)/lib/lkl.o"
	@mkdir -p $(INSTALL_PATH)/lib/
	@cp -p lkl.o $(INSTALL_PATH)/lib/
	@$(srctree)/arch/lkl/scripts/headers_install.py \
		$(subst -j,-j$(NPROC),$(findstring -j,$(MAKEFLAGS))) \
		$(INSTALL_PATH)/include

define archhelp
  echo '  install	- Install library and headers to INSTALL_PATH/{lib,include}'
endef



