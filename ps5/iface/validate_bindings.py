#!/usr/bin/env python3
"""Validate the offline, static PS5 binding ledger; never connect to a console.

A proven record proves its stated raw binding, not native-ABI compatibility,
CFI admission, fixture success, or a live kernel value. adapter_required must
be honored before passing a raw entry to a native-shaped import slot.
"""
import argparse
from collections import Counter
import hashlib
import json
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[2]
DEFAULT_TABLE = ROOT / 'ps5/iface/ps5_bindings.json'
DEFAULT_CATALOG = ROOT / 'artifacts/bsd-interface-inventory.json'
IMAGE_SHA256 = 'fc93309f12ec9c271ee9284d69761514aa4790fea48ad6913a924543185eee01'
# Research scan envelope / immutable raw image extent, NOT CFI admission ranges.
RANGES = {'text': (0, 0xcc0000), 'data': (0xcc0000, 0x3c8c000)}
KINDS = {'function', 'kabi_offset', 'constant', 'size', 'symbol', 'loader', 'inline', 'hook'}
COMMON = {'id', 'catalog_index', 'runnable_index', 'kind', 'status', 'address',
          'address_space', 'offset', 'value', 'prototype', 'function', 'evidence',
          'reason', 'adapter_required', 'survey_verdict'}
OPTIONAL = {'notes', 'c_type', 'resolution', 'value_semantics', 'alignment_bytes',
            'exec_forbidden', 'exec_forbidden_reason', 'disassembly_signature',
            'required_data', 'callback_phase'}
# Added by the v16.3 source inventory, without a legacy PS5 survey verdict.
# Keep these bindings NI until target research proves each new ID independently.
CHECKPOINT_SOURCE_ONLY_IDS = frozenset((
    'inline.core.entry.snap_kernel_internal.h.layout_assert.7bc048972dea '
    'inline.sizeof.fsync_args inline.sizeof.listen_args '
    'inline.sizeof.shutdown_args inline.sizeof.socket_args '
    'inline.struct.fsync_args.fd inline.struct.listen_args.backlog '
    'inline.struct.listen_args.s inline.struct.shutdown_args.how '
    'inline.struct.shutdown_args.s inline.struct.socket_args.domain '
    'inline.struct.socket_args.protocol inline.struct.socket_args.type '
    'loader.__inline loader.int64_t loader.sbintime_t loader.sys_fsync '
    'loader.sys_listen loader.sys_shutdown loader.sys_socket loader.uint64_t '
    'loader.wait symbol.sysent').split())
CPUSET_UNSURVEYED_IDS = frozenset({'kimports.cpuset_setthread',
                                   'loader.cpuset_setthread'})
# The optional i386 TLS-base imports (lkl_kimports.h update_gdt_fsbase / update_gdt_gsbase), and their native loader providers:
# the PS5 survey has no record of them, so they stay unproven and the PS5 slots stay NULL.
GDT_UNSURVEYED_IDS = frozenset({'kimports.update_gdt_fsbase', 'kimports.update_gdt_gsbase',
                                'loader.update_gdt_fsbase', 'loader.update_gdt_gsbase'})
# The page-daemon cooperation of the native page_block_alloc patience phase (kmod/lkl_loader/lkl_tables.c page_try_wait / page_try_progress): the page daemon wakeup, the free page
# count and (14.x) the domain count.  The PS5 never reaches the phase (it refuses single 4 KiB pages), the survey has no record of these symbols: unproven.
PAGEDAEMON_UNSURVEYED_IDS = frozenset({'loader.pagedaemon_wakeup', 'loader.vm_free_count', 'symbol.vm_cnt', 'symbol.vm_ndomains'})
# The socket bridge's (core/bridge/bridge.c) private copies of the FreeBSD amd64 msghdr / iovec / sockaddr_un are checked by compile-local assertions.  The PS5 survey has no
# record of these catalog IDs and no PS5 socket-ABI survey of the layouts exists: unproven placeholders (a native sizeof is not PS5 proof).
BRIDGE_UNSURVEYED_IDS = frozenset({'inline.core.bridge.bridge.c.layout_assert.996fc4a33390',
                                   'inline.core.bridge.bridge.c.layout_assert.c4285c8d11c0'})
# The shared-memory window imports of the socket bridge (lkl_kimports.h shm_map / shm_unmap / pmap_kextract / m_get2 / shm_file_info, kmod/lkl_loader/lkl_tables.c), their
# loader providers and constants, and the struct file fields the shm_file_info thunk reads.  The PS5 survey has no
# record of any of these catalog IDs, so they stay unproven placeholders (P0 data needed; ps5_catalog.py forbids a proven record for a survey-absent ID) and the PS5 slots stay
# NULL.  The PS5 helpers pmap_kextract / file.f_type / file.f_flag are proven building blocks, cited in the notes, not reviewed routes for these IDs.
SHM_UNSURVEYED_IDS = frozenset({'kimports.shm_map', 'kimports.shm_unmap', 'kimports.m_get2', 'kimports.shm_file_info', 'kimports.pmap_kextract',
                                'loader.shm_map', 'loader.shm_unmap', 'loader.m_get2', 'loader.DTYPE_SHM', 'loader.pmap_kextract', 'loader.FWRITE',
                                'inline.struct.file.f_type', 'inline.struct.file.f_flag'})
# The optional smp_rendezvous import (lkl_kimports.h; CoreSkeleton's membarrier(2) IPI barrier), its native loader provider and the setup-callback hook entry the extractor
# derives from the BIND.  The PS5 survey has no record of them: unproven placeholders (P0 data needed), the PS5 slot stays NULL and membarrier then reports no command.
SMP_UNSURVEYED_IDS = frozenset({'kimports.smp_rendezvous', 'loader.smp_rendezvous', 'hook.kimports.smp_rendezvous.setup'})
# The memfd object imports (lkl_kimports.h shm_create THUNK over kern_shm_open2 / kern_shm_open, kern_ftruncate RAW) with their loader providers/constants: the PS5 survey has no
# record of them (nor of SHM_ANON, O_RDWR as used there), so they stay unproven placeholders (P0 data needed); the PS5 slots stay NULL and a Linux memfd stays an ordinary Linux file.
B4_UNSURVEYED_IDS = frozenset({'kimports.shm_create', 'kimports.kern_ftruncate', 'loader.kern_ftruncate', 'loader.kern_shm_open', 'loader.kern_shm_open2',
                               'loader.SHM_ANON', 'loader.O_RDWR'})
# The action-callback hook the extractor derives from the core's membarrier use of smp_rendezvous (core/proc/proc_xstate.c passes membarrier_ipi_action): unproven on the PS5 like its import.
SMPA_UNSURVEYED_IDS = frozenset({'hook.kimports.smp_rendezvous.action'})
# The GPU doorbell's kqueue thunk (lkl_kimports.h kq_op over kern_kqueue / kern_kevent with kernel-space copyops), its loader constants and calls, the struct kevent / kevent_copyops / timespec
# fields it fills and the copy-callback hooks the extractor derives: the PS5 survey has no record of them, so they stay unproven placeholders (P0 data needed) and the PS5 slot stays NULL.
KQ_UNSURVEYED_IDS = frozenset({'hook.kevent_copyops.k_copyin',
                              'hook.kevent_copyops.k_copyout',
                              'inline.sizeof.kevent',
                              'inline.sizeof.kevent_copyops',
                              'inline.sizeof.timespec',
                              'inline.struct.kevent.fflags',
                              'inline.struct.kevent.filter',
                              'inline.struct.kevent.flags',
                              'inline.struct.kevent.ident',
                              'inline.struct.kevent.udata',
                              'inline.struct.kevent_copyops.kevent_size',
                              'inline.struct.timespec.tv_nsec',
                              'inline.struct.timespec.tv_sec',
                              'kimports.kq_op',
                              'loader.ENOENT',
                              'loader.ERESTART',
                              'loader.EVFILT_READ',
                              'loader.EVFILT_USER',
                              'loader.EV_ADD',
                              'loader.EV_CLEAR',
                              'loader.EV_DELETE',
                              'loader.EV_EOF',
                              'loader.EV_ERROR',
                              'loader.EV_ONESHOT',
                              'loader.NOTE_TRIGGER',
                              'loader.kern_kevent',
                              'loader.kern_kqueue',
                              'loader.u_short'})
# The GPU device's (core/dev/dev_gpu_vtest.c, dev_gpu.h) compile-local layout assertions: the vtest client's private copies of the FreeBSD amd64 msghdr / iovec / sockaddr_un (the same asserts as the
# socket bridge's, per file) and the virtio-gpu wire structure sizes.  The PS5 survey has no record of these catalog IDs: unproven placeholders (a native sizeof is not PS5 proof).
B3_UNSURVEYED_IDS = frozenset({'inline.core.dev.dev_gpu_vtest.c.layout_assert.c4285c8d11c0', 'inline.core.dev.dev_gpu_vtest.c.layout_assert.996fc4a33390',
                               'inline.core.dev.dev_gpu.h.layout_assert.6af1c6ead2d4'})
# The fault-profile EXTENSION mirror (core/entry/snap_kernel_internal.h struct k_fault_profile_ext: the sealed 36-word k_fault_profile prefix plus the appended split counters, 68 words):
# a core<->kernel mirror size.  The PS5 survey has no record of it (its sealed ID, with the 36-word assertion, is unchanged): an unproven placeholder.
FPEXT_UNSURVEYED_IDS = frozenset({'inline.core.entry.snap_kernel_internal.h.layout_assert.b37216b8ad58'})
# The audio device's (core/dev/dev_snd_pa.c, dev_snd.h) compile-local layout assertions: the PulseAudio client's private copies of the FreeBSD amd64 msghdr / iovec / sockaddr_un and the virtio-snd
# wire structure sizes.  The PS5 survey has no record of these catalog IDs: unproven placeholders (a native sizeof is not PS5 proof).
B6_UNSURVEYED_IDS = frozenset({'inline.core.dev.dev_snd_pa.c.layout_assert.c4285c8d11c0', 'inline.core.dev.dev_snd_pa.c.layout_assert.996fc4a33390',
                               'inline.core.dev.dev_snd.h.layout_assert.d723f4ecc0e0'})
# The socket-lock uses of the native soupcall_set / soupcall_clear / solisten_upcall_set thunks (kmod/lkl_loader/lkl_tables.c: the KPI functions need their CALLER to hold the sockbuf / listener lock, the core
# never does, so the thunk takes it): the lock macros (SOCK_RECVBUF_LOCK ..., SOCKBUF_LOCK, SOLISTEN_LOCK), the sb_which type and the struct socket / sockbuf members they touch.  The PS5 survey has no
# record of them (the PS5 adapter must write the documented fields under the matching sockbuf lock, see kimports.soupcall_set): unproven placeholders.
SOCKLOCK_UNSURVEYED_IDS = frozenset({
    'inline.struct.sockbuf.sb_mtx', 
    'inline.struct.socket.so_lock', 
    'inline.struct.socket.so_options', 
    'inline.struct.socket.so_rcv', 
    'inline.struct.socket.so_rcv_mtx', 
    'inline.struct.socket.so_snd', 
    'inline.struct.socket.so_snd_mtx', 
    'loader.SOCKBUF_LOCK', 
    'loader.SOCKBUF_UNLOCK', 
    'loader.SOCK_RECVBUF_LOCK', 
    'loader.SOCK_RECVBUF_UNLOCK', 
    'loader.SOCK_SENDBUF_LOCK', 
    'loader.SOCK_SENDBUF_UNLOCK', 
    'loader.SOLISTEN_LOCK', 
    'loader.SOLISTEN_UNLOCK', 
    'loader.sb_which'})
# The relay's FreeBSD kernel imports (lkl_kimports.h v5 kern_socketpair, kern_writev, kern_readv, all OPTIONAL RAW) and their loader providers: the PS5 survey has no record of them (no candidate
# address, no reviewed compatibility verdict); the slots stay NULL on the PS5 (the relay is then disabled).
B9B_UNSURVEYED_IDS = frozenset({'kimports.kern_socketpair', 'kimports.kern_writev', 'kimports.kern_readv', 'loader.kern_socketpair', 'loader.kern_writev', 'loader.kern_readv'})
HEX = re.compile(r'0x[0-9a-f]+\Z')
IDENTIFIER = re.compile(r'[A-Za-z_][A-Za-z_0-9]*\Z')
# Socket sys_shutdown is deliberately not a machine-shutdown entry.
FORBIDDEN_FUNCTIONS = {'panic', 'vpanic', 'kassert', 'kassert_panic', 'reboot',
                       'kern_reboot', 'cpu_reset', 'cpu_halt', 'shutdown',
                       'kern_shutdown', 'halt', 'spinlock_panic'}
FORBIDDEN_ADDRESSES = {0x7fd7c0, 0x7fd810, 0x7fd250, 0xc951a0, 0x4efa80}
FORBIDDEN_IDS = {
    'loader.panic',
    'loader._sx_assert',
    'loader.sx_assert',
    'inline.core.entry.fault.c.assembly.cff9572afccb',
    'inline.core.entry.test_k1.c.assembly.5bc7efcc5760',
}
CALLBACK_FUNCTIONS = {'kproc_create', 'kproc_kthread_add', 'kthread_add',
                      'thread_create', 'cpu_copy_thread', 'cpu_fork_kthread_handler',
                      'callout_init', 'callout_reset_sbt_on', '_callout_stop_safe',
                      'wakeup', 'wakeup_one', 'thread_lock_flags_',
                      'eventhandler_register', 'module_register_init',
                      'soupcall_clear', 'sched_add', 'kproc_exit',
                      'kthread_exit', 'm_freem'}
TERMINAL_FUNCTIONS = {'exit1', 'thread_exit', 'kern_thr_exit'}
CALLBACK_OFFSET_IDS = {
    'kabi.offset.ksiginfo.ksi_addr', 'kabi.offset.ksiginfo.ksi_code',
    'kabi.offset.ksiginfo.ksi_signo', 'kabi.offset.ksiginfo.ksi_trapno',
    'kabi.offset.mbuf.m_data', 'kabi.offset.mbuf.m_len',
    'kabi.offset.mbuf.m_next',
    'kabi.offset.sysentvec.sv_sendsig',
    'kabi.offset.sysentvec.sv_thread_detach',
    'kabi.offset.sysentvec.sv_trap',
    'kabi.offset.trapframe.tf_addr', 'kabi.offset.trapframe.tf_r11',
    'kabi.offset.trapframe.tf_trapno',
}
CALLBACK_HELPERS = {
    'bounded_worker_stop_join', 'callout_init', 'callout_reset_sbt_on',
    'callout_stop_safe', 'eventhandler_register', 'eventhandler_deregister',
    'kproc_create', 'kproc_exit', 'kproc_kthread_add', 'kthread_add',
    'kthread_exit', 'm_extadd', 'm_freem', 'mbuf_external_init',
    'owned_process_lifecycle', 'owned_thread_lifecycle',
    'owned_thread_allocation_unwind', 'owned_scheduler_fork_context',
    'owned_thread_link_unwind', 'owned_single_exit_lifecycle',
    'thread_exit_precursor', 'socket_mbuf_release_nocallback', 'sysctl_req_layout',
    'thread_reap_barrier', 'uma_zalloc_arg', 'uma_zcreate', 'uma_zfree_arg',
    'module_register_init_unregister', 'sysentvec.sendsig_callback',
    'sysentvec.sibling_detach_callback', 'sysentvec.user_pagefault_callback',
    'sysentvec.stock_sendsig_entry', 'private_vector_callback_owner',
    'private_vector_callback_active', 'private_vector_stock_sendsig_original',
    'private_vector_original_syscall', 'private_vector_original_fetch',
    'private_vector_original_set', 'private_vector_original_trap',
    'owned_sibling_detach_trigger', 'owned_thread_signal_delivery',
    'taskqueue_dispatch', 'wakeup', 'wakeup_one', 'thread_lock_flags_', 'sched_add',
}
HELPER_COMMON = {'name', 'kind', 'status', 'address', 'address_space', 'offset',
                 'value', 'prototype', 'function', 'evidence', 'reason',
                 'adapter_required', 'required_data', 'notes'}
HELPER_KINDS = {'function', 'data', 'field', 'constant', 'expression', 'contract', 'user_syscall'}
REQUIRED_HELPERS = {
    'pmap_kextract', 'vtophys', 'DMAP_BASE', 'PHYS_TO_DMAP', 'PHYS_TO_VM_PAGE',
    'dmap_pml4_slot', 'dmap_pdpt_slot', 'vmspace_alloc', 'vmspace_free',
    'vmspace_acquire_ref', 'pmap_pinit', 'uma_zcreate', 'uma_zalloc_arg',
    'uma_zfree_arg', 'uma_zdestroy', 'm_get', 'm_free', 'm_extadd',
    'malloc', 'free', 'M_TEMP', 'fork1', 'kproc_create', 'kthread_add',
    'sosend',
    'thread.td_plist_next', 'thread.td_plist_prev', 'pcpu.pc_curpcb',
    'lock_object.lo_name', 'socket_mbuf_release_nocallback',
    'file.f_type', 'file.f_flag', 'socket.so_rcv_lock', 'socket.so_rcv_cc',
    'socket.so_snd_lock', 'socket.so_snd_state', 'socket.so_rcv_state',
    'socket.snd_shutdown_mask', 'socket.rcv_shutdown_mask',
    'nameidata.path', 'nameidata.segment', 'nameidata.dirfd',
    'nameidata.thread', 'nameidata.rights', 'nameidata.flags',
    'exit1', 'kproc_exit', 'kthread_exit', 'owned_process_lifecycle',
    'owned_thread_lifecycle', 'runtime_owned_thread_504',
    'private_vm_map_init_destroy', 'runtime_thr_self_tid',
    'vm_page_zero_flag_producer',
    'vm_page_allocator_zero_flags_field',
    'kernel_arena_identity_oracle', 'namei_zone_identity_oracle',
    'proctree_lock_identity_oracle', 'pa_lock_identity_oracle',
    'soname_type_identity_oracle', 'sysctl_kern_oid_identity_oracle',
    'malloc_type.ks_shortdesc', 'sysctl_oid.oid_name', 'sysctl_oid.oid_number',
    'vmem.vm_name', 'uma_zone.uz_name',
    'pa_lock_array_count', 'pa_lock_array_stride', 'sys_getpid_sy_flags_734',
    'sys_getpid_sy_flags_677', 'sysent_vector_size_734', 'sysent_vector_size_677',
    'sysent_677_flags_probe_index', 'sysent_677_flags_probe_narg',
}
REQUIRED_HELPERS.update(CALLBACK_HELPERS)
REQUIRED_HELPERS.update({
    'socket.so_rcv_upcall_state_field', 'socket.so_rcv_upcall_function_field',
    'socket.so_rcv_upcall_argument_field', 'socket.upcall_mask',
    'mbuf_zone', 'mbuf_external_init', 'mbuf_next', 'mbuf_ext_refcnt',
    'mbuf_ext_type_flags', 'mbuf_ext_free', 'mbuf_ext_arg1',
    'mbuf_ext_arg2', 'mbuf.ext_mod_type', 'mbuf.alloc_args_size',
    'mbuf.alloc_args_flags', 'mbuf.alloc_args_type', 'mbuf.mt_data',
    'mbuf.m_nowait', 'mbuf.m_len', 'mbuf.m_data', 'mbuf.m_flags',
    'mbuf.ext_flag', 'mbuf.ext_supported_size', 'M_WAITOK',
    'module_register_init_unregister', 'taskqueue_dispatch',
    'sysentvec.user_pagefault_callback', 'sysentvec.sibling_detach_callback',
    'sysentvec.sendsig_callback', 'sysentvec.stock_sendsig_entry',
    'iface_clone_owner_magic', 'iface_clone_owner_magic_offset',
    'private_vector_stock_sendsig_original',
    'sysentvec.stock_677', 'sysentvec.stock_734', 'sysentvec.stock_734_alt',
    'owned_thread_allocation_unwind', 'owned_scheduler_fork_context',
    'owned_thread_link_unwind', 'owned_single_exit_lifecycle',
    'thread_exit_precursor',
    'runtime_fsbase_get', 'runtime_gsbase_get', 'runtime_monotonic_clock_gettime',
    'runtime_robust_list_register',
    'runtime_robust_list_preserve_restore', 'runtime_thread_name_set_query',
    'runtime_process_comm_set_query', 'runtime_user_pending_signal_query',
    'runtime_user_cpu_ticks_getrusage',
    'private_vector_original_syscall', 'private_vector_original_fetch',
    'private_vector_original_set', 'private_vector_original_trap',
})
STOCK_VECTOR_ADDRESSES = {
    'sysentvec.stock_677': '0x1a7a850',
    'sysentvec.stock_734': '0x1a7a6d8',
    'sysentvec.stock_734_alt': '0x27ae240',
}
OWNED_CLONE_FIELDS = {
    'iface_clone_owner_magic': ('constant', None, 0x3145584543494649, 'uint64_t'),
    'iface_clone_owner_magic_offset': ('field', 0x200, None, 'uint64_t'),
    'private_vector_callback_owner': ('field', 0x208, None, 'uint64_t'),
    'private_vector_callback_active': ('field', 0x210, None, 'uint32_t'),
    'private_vector_stock_sendsig_original': ('field', 0x218, None, 'uint64_t'),
    'private_vector_original_syscall': ('field', 0x220, None, 'uint64_t'),
    'private_vector_original_fetch': ('field', 0x228, None, 'uint64_t'),
    'private_vector_original_set': ('field', 0x230, None, 'uint64_t'),
    'private_vector_original_trap': ('field', 0x238, None, 'uint64_t'),
}
EXPRESSION_RECIPES = {
    'DMAP_BASE': {'operation': 'dmap_base', 'pml4_slot': 'dmap_pml4_slot',
                  'pdpt_slot': 'dmap_pdpt_slot', 'slot_width_bits': 32,
                  'prefix': '0xffff800000000000', 'pml4_shift': 39, 'pdpt_shift': 30},
    'PHYS_TO_DMAP': {'operation': 'phys_to_dmap', 'base': 'DMAP_BASE'},
    'PTE_FOR_VA': {'operation': 'kernel_pte_address', 'ptslot': 'ptslot',
                   'prefix': '0xffff800000000000', 'slot_shift': 39,
                   'va_shift': 9, 'group_mask': '0x7fffffffe0', 'leaf_shift': 12,
                   'leaf_mask': 3, 'leaf_bytes': 8},
}
USER_TID_RECIPE = {'operation': 'user_syscall', 'number': 432, 'output_bytes': 8,
                   'kernel_handler': '0x477ed0', 'kernel_thunk': '0x2b59a8',
                   'thread_tid_offset': 0x9c}
USER_SYSARCH_RECIPES = {
    'runtime_fsbase_get': {'operation': 'user_syscall', 'number': 165,
                           'suboperation': 0x80, 'output_bytes': 8,
                           'kernel_handler': '0x4b8d60', 'kernel_thunk': '0x2b6c88',
                           'pcb_offset': 0x40},
    'runtime_gsbase_get': {'operation': 'user_syscall', 'number': 165,
                           'suboperation': 0x82, 'output_bytes': 8,
                           'kernel_handler': '0x4b8d60', 'kernel_thunk': '0x2b6c88',
                           'pcb_offset': 0x48},
}
USER_CLOCK_RECIPE = {'operation': 'user_syscall', 'number': 232, 'clock_id': 4,
                     'output_bytes': 16, 'kernel_handler': '0x6d5df0',
                     'kernel_thunk': '0x2b5ec8', 'kernel_producer': '0x6d5e60'}
USER_ROBUST_RECIPE = {
    'operation': 'user_syscall', 'number': 454, 'suboperation': 27,
    'input_bytes_max': 24, 'kernel_handler': '0x3c0020',
    'kernel_thunk': '0x2b6640', 'operation_thunk': '0x2b72e8',
    'operation_handler': '0x3c4c40', 'thread_offsets': [0x3d8, 0x3e0, 0x3e8],
}

NAME_IDENTITY_FIELDS = {
    'lock_object.lo_name': (0, 'const char *'),
    'malloc_type.ks_shortdesc': (16, 'const char *'),
    'sysctl_oid.oid_name': (48, 'const char *'),
    'sysctl_oid.oid_number': (24, 'int32_t'),
    'sysctl_oid.oid_kind': (28, 'uint32_t'),
    'vmem.vm_name': (80, 'char[17]'),
    'uma_zone.uz_name': (72, 'const char *'),
}
# A recipe's DATA address is its canonical immutable string, not an object
# address. Pointer-valued names must match it BEFORE any name dereference.
NAME_IDENTITY_SPECS = {
    'kernel_arena_identity_oracle': ('vmem.vm_name', 'inline', 1, 0x1127431, 'kernel arena'),
    'namei_zone_identity_oracle': ('uma_zone.uz_name', 'pointer', 1, 0x1138dcf, 'NAMEI'),
    'pa_lock_identity_oracle': ('lock_object.lo_name', 'pointer', 0, 0x1051915, 'vm page'),
    'proctree_lock_identity_oracle': ('lock_object.lo_name', 'pointer', 0, 0x1111552, 'proctree'),
    'soname_type_identity_oracle': ('malloc_type.ks_shortdesc', 'pointer', 0, 0x10df0b9, 'soname'),
    'sysctl_kern_oid_identity_oracle': ('sysctl_oid.oid_name', 'pointer', 0, 0x11360cb, 'kern'),
}
NAME_IDENTITY_RECIPES = {
    name: {
        'operation': 'constant_name_identity', 'name_field': field,
        'name_storage': storage, 'object_indirection': indirection,
        'canonical_name_hex': (label + '\0').encode().hex(),
        'pointer_must_equal_canonical': storage == 'pointer',
        'read_only': True, 'callback_free': True, 'checks': [],
    }
    for name, (field, storage, indirection, _, label) in NAME_IDENTITY_SPECS.items()
}
NAME_IDENTITY_RECIPES['pa_lock_identity_oracle'].update(
    object_count='pa_lock_array_count', object_stride='pa_lock_array_stride')
NAME_IDENTITY_RECIPES['sysctl_kern_oid_identity_oracle']['checks'] = [
    {'field': 'sysctl_oid.oid_number', 'mask': 0xffffffff, 'equals': 1},
    {'field': 'sysctl_oid.oid_kind', 'mask': 0xf, 'equals': 1},
]


def kind_for(entry):
    category = entry['category']
    if category == 'kimports':
        return 'function' if entry.get('interface_kind') == 'function' else 'symbol'
    return {'kabi_constant': 'constant', 'kabi_size': 'size'}.get(category, category)


def id_digest(entries):
    return hashlib.sha256(('\n'.join(e['id'] for e in entries) + '\n').encode()).hexdigest()


def validate(table, catalog):
    errors = []
    def error(where, message):
        errors.append({'where': where, 'message': message})
    if not isinstance(table, dict):
        return [{'where': 'root', 'message': 'expected an object'}]
    top = {'schema_version', 'firmware', 'coordinate_system', 'image', 'address_ranges',
           'catalog', 'sources', 'proof_scope', 'records', 'additional_raw_functions',
           'helpers'}
    if set(table) != top:
        error('root', 'missing or unknown schema fields')
    if table.get('schema_version') != 1 or table.get('firmware') != '10.60':
        error('root', 'expected schema 1 / firmware 10.60')
    if table.get('coordinate_system') != 'raw_image_offset':
        error('coordinate_system', 'absolute VAs and capture offsets are not raw image offsets')
    image = table.get('image', {})
    if not isinstance(image, dict) or image.get('sha256') != IMAGE_SHA256 or image.get('size_bytes') != 63488000 or image.get('linked_base') != '0xffffffff9bc50000':
        error('image', 'wrong immutable research image identity/bounds')
    if table.get('proof_scope') != 'static binding only; not runtime or CFI qualification':
        error('proof_scope', 'static and runtime proof must remain distinct')
    ranges = table.get('address_ranges', {})
    if not isinstance(ranges, dict) or set(ranges) != set(RANGES):
        error('address_ranges', 'expected separate text and data ranges')
        ranges = {}
    for space, (start, end) in RANGES.items():
        item = ranges.get(space, {})
        if not isinstance(item, dict) or item.get('start') != hex(start) or item.get('end_exclusive') != hex(end):
            error('address_ranges.' + space, 'range must match cited research envelope/image extent')
        if not isinstance(item, dict) or not item.get('evidence'):
            error('address_ranges.' + space, 'missing range evidence')
    expected = catalog['entries']
    expected_ids = {e['id']: e for e in expected}
    metadata = table.get('catalog', {})
    if not isinstance(metadata, dict) or metadata.get('retained_count') != len(expected) or metadata.get('id_sha256') != id_digest(expected):
        error('catalog', 'catalog ID set/order digest mismatch')
    if isinstance(metadata, dict) and (
            metadata.get('path') != 'artifacts/bsd-interface-inventory.json' or
            metadata.get('runnable_count') != len(catalog['runnable_ids']) or
            metadata.get('kabi_version') != catalog['versions']['kabi'] or
            metadata.get('kimports_version') != catalog['versions']['kimports']):
        error('catalog', 'catalog path, runnable count or ABI versions mismatch')
    sources = table.get('sources')
    expected_sources = {'~/ps5_kernel/ps5_compat_' + name + '.json'
                        for name in ('import_symbols', 'kabi_inline_hooks', 'other_cases')}
    if not isinstance(sources, list) or len(sources) != 3:
        error('sources', 'expected the three authoritative compatibility inputs')
    else:
        paths = set()
        for source in sources:
            if not isinstance(source, dict) or set(source) != {'path', 'sha256'}:
                error('sources', 'invalid source fingerprint schema')
                continue
            if (not isinstance(source['path'], str) or
                    not isinstance(source['sha256'], str) or
                    not re.fullmatch(r'[0-9a-f]{64}', source['sha256'])):
                error('sources', 'invalid authoritative path or SHA-256')
                continue
            paths.add(source['path'])
        if paths != expected_sources:
            error('sources', 'stale or missing authoritative compatibility input')
    records = table.get('records')
    if not isinstance(records, list):
        return errors + [{'where': 'records', 'message': 'expected a list'}]
    runnable = {id_: i for i, id_ in enumerate(catalog['runnable_ids'])}
    seen_ids, addresses, identities = set(), {}, {}

    def evidence_ok(items, where):
        if not isinstance(items, list) or not items:
            error(where, 'at least one authoritative file-and-line citation is required')
            return
        for cite in items:
            if isinstance(cite, dict) and cite.get('path') == '~/ps5_kernel/kernel_1060.bin':
                if (set(cite) != {'path', 'image_sha256', 'offset', 'bytes'} or
                        cite.get('image_sha256') != IMAGE_SHA256 or
                        not isinstance(cite.get('offset'), str) or
                        HEX.fullmatch(cite['offset']) is None or
                        not isinstance(cite.get('bytes'), str) or
                        re.fullmatch(r'(?:[0-9a-f]{2}){1,256}', cite['bytes']) is None):
                    error(where, 'invalid immutable binary evidence')
                elif int(cite['offset'], 16) + len(cite['bytes']) // 2 > 63488000:
                    error(where, 'binary evidence outside immutable image')
                continue
            if not isinstance(cite, dict) or set(cite) - {'path', 'line', 'json_pointer'} or not {'path', 'line'} <= set(cite):
                error(where, 'invalid evidence schema')
                continue
            path = cite['path']
            if not isinstance(path, str) or not (
                    path.startswith('~/ps5_kernel/') or
                    path == 'docs/PS5_RESEARCH_ANSWERS.md' or
                    (where in {'helpers.' + key for key in OWNED_CLONE_FIELDS} and
                     path in ('ps5/iface/runtime/clone_extension.h',
                              'ps5/loader-patches/interface-test-mode.patch'))) or (
                    '..' in Path(path).parts):
                error(where, 'citation is outside authoritative research or owned loader extension')
            if type(cite['line']) is not int or cite['line'] < 1:
                error(where, 'citation line must be positive')
            if 'json_pointer' in cite and (not isinstance(cite['json_pointer'], str) or not cite['json_pointer'].startswith('/')):
                error(where, 'invalid JSON pointer')

    def callable_ok(record, where):
        prototype, function = record.get('prototype'), record.get('function')
        if function is not None and (not isinstance(function, str) or not IDENTIFIER.fullmatch(function)):
            error(where, 'invalid canonical function identity')
        if prototype is None:
            return
        if not isinstance(prototype, dict) or set(prototype) != {'return_type', 'argument_types', 'variadic', 'c'}:
            error(where, 'invalid typed C prototype schema')
            return
        ret, args, variadic = prototype['return_type'], prototype['argument_types'], prototype['variadic']
        if not isinstance(ret, str) or not ret.strip() or not isinstance(args, list) or any(not isinstance(t, str) or not t.strip() or t in ('...', 'void') for t in args) or type(variadic) is not bool:
            error(where, 'return and argument types must be explicit; void means an empty argument list')
            return
        if variadic and not args:
            error(where, 'variadic C function needs a fixed argument')
        name = function or 'callback'
        parameters = ', '.join(args + (['...'] if variadic else [])) or 'void'
        if prototype['c'] != f'{ret} {name}({parameters});':
            error(where, 'C declaration disagrees with structured types')
        if any('\n' in t or ';' in t or '{' in t or '}' in t for t in [ret] + args):
            error(where, 'invalid C type spelling')

    def address_ok(record, where):
        address, space = record.get('address'), record.get('address_space')
        if address is None:
            if space is not None:
                error(where, 'address space without an address')
            return
        if not isinstance(address, str) or not HEX.fullmatch(address) or space not in RANGES:
            error(where, 'address needs canonical hex and explicit text/data domain')
            return
        lo, hi = RANGES[space]
        number = int(address, 16)
        if not lo <= number < hi:
            error(where, 'address is outside the cited ' + space + ' range')
        function = record.get('function')
        if function is not None:
            if space != 'text':
                error(where, 'function placed in data')
            prototype = record.get('prototype')
            if number in addresses and addresses[number] != (function, prototype):
                error(where, 'same address assigned to different functions or signatures')
            addresses[number] = (function, prototype)
            if function in identities and identities[function] != (number, prototype):
                error(where, 'one canonical function has inconsistent address/signature')
            identities[function] = (number, prototype)
        elif record.get('prototype') is not None:
            error(where, 'addressed callable needs a canonical function identity')
    def execution_ok(record, where):
        address = record.get('address')
        number = int(address, 16) if isinstance(address, str) and HEX.fullmatch(address) else None
        function = record.get('function')
        callback = (function in CALLBACK_FUNCTIONS or record.get('kind') == 'hook' or
                    record.get('id') in CALLBACK_OFFSET_IDS or
                    any(token in record.get('id', '') for token in
                        ('soupcall_set', 'solisten_upcall_set')) or
                    record.get('callback_phase') is True)
        forbidden = (function in FORBIDDEN_FUNCTIONS or function in TERMINAL_FUNCTIONS or
                     function == 'fork1' or number in FORBIDDEN_ADDRESSES or
                     record.get('id') in FORBIDDEN_IDS)
        phase = record.get('callback_phase')
        if phase is not None and phase is not True:
            error(where, 'callback_phase must be true when specified')
        if callback and phase is not True:
            error(where, 'callback site requires callback_phase=true')
        flag = record.get('exec_forbidden', False)
        if type(flag) is not bool:
            error(where, 'exec_forbidden must be boolean')
        if forbidden and flag is not True:
            error(where, 'dangerous entry requires exec_forbidden=true')
        reason = record.get('exec_forbidden_reason')
        signature = record.get('disassembly_signature')
        if flag is True:
            if not forbidden:
                error(where, 'non-dangerous entry must not be exec_forbidden')
            if not isinstance(reason, str) or not reason.strip():
                error(where, 'forbidden execution needs a specific reason')
            if record.get('prototype') is not None and address is not None:
                if (not isinstance(signature, dict) or
                        set(signature) != {'image_sha256', 'start', 'bytes'} or
                        signature.get('image_sha256') != IMAGE_SHA256 or
                        signature.get('start') != address or
                        not isinstance(signature.get('bytes'), str) or
                        re.fullmatch(r'(?:[0-9a-f]{2}){32,128}', signature['bytes']) is None):
                    error(where, 'forbidden callable needs an immutable disassembly signature')
        elif reason is not None or signature is not None:
            error(where, 'execution restriction metadata requires exec_forbidden=true')

    for index, record in enumerate(records):
        where = 'records[%d]' % index
        if not isinstance(record, dict) or not COMMON <= set(record) or set(record) - COMMON - OPTIONAL:
            error(where, 'missing or unknown record schema fields')
            if not isinstance(record, dict):
                continue
        id_ = record.get('id')
        if not isinstance(id_, str) or id_ not in expected_ids:
            error(where, 'unknown catalog ID')
            continue
        if id_ in seen_ids:
            error(id_, 'duplicate catalog ID')
        seen_ids.add(id_)
        if index >= len(expected) or record.get('catalog_index') != index or expected[index]['id'] != id_:
            error(id_, 'catalog order/index mismatch')
        if record.get('runnable_index') != runnable.get(id_):
            error(id_, 'runnable index mismatch; retained and runnable indices differ')
        if record.get('kind') not in KINDS or record.get('kind') != kind_for(expected_ids[id_]):
            error(id_, 'kind does not match catalog')
        if record.get('status') not in ('proven', 'unproven'):
            error(id_, 'status must be proven or unproven')
        if type(record.get('adapter_required')) is not bool:
            error(id_, 'adapter_required must be explicit')
        if record.get('survey_verdict') not in (None, 'one_to_one', 'present_different', 'doesnt_have_with_building_blocks'):
            error(id_, 'unknown survey verdict')
        if id_ in CHECKPOINT_SOURCE_ONLY_IDS and (
                record.get('status') != 'unproven' or record.get('survey_verdict') is not None):
            error(id_, 'source-only checkpoint ID has no reviewed PS5 binding proof')
        if id_ in CPUSET_UNSURVEYED_IDS and (
                record.get('status') != 'unproven' or record.get('survey_verdict') is not None):
            error(id_, 'new cpuset ID has no reviewed PS5 survey proof')
        if id_ in GDT_UNSURVEYED_IDS and (
                record.get('status') != 'unproven' or record.get('survey_verdict') is not None or record.get('address') is not None):
            error(id_, 'new i386 TLS-base ID has no reviewed PS5 survey proof')
        if id_ in PAGEDAEMON_UNSURVEYED_IDS and (
                record.get('status') != 'unproven' or record.get('survey_verdict') is not None or record.get('address') is not None):
            error(id_, 'new page-daemon ID has no reviewed PS5 survey proof')
        if id_ in BRIDGE_UNSURVEYED_IDS and (
                record.get('status') != 'unproven' or record.get('survey_verdict') is not None or record.get('address') is not None or
                record.get('offset') is not None or record.get('value') is not None):
            error(id_, 'new socket bridge layout ID has no reviewed PS5 survey proof')
        if id_ in SHM_UNSURVEYED_IDS and (
                record.get('status') != 'unproven' or record.get('survey_verdict') is not None or record.get('address') is not None or
                record.get('offset') is not None or record.get('value') is not None):
            error(id_, 'new shared-memory window ID has no reviewed PS5 survey proof')
        if id_ in SMP_UNSURVEYED_IDS and (
                record.get('status') != 'unproven' or record.get('survey_verdict') is not None or record.get('address') is not None or
                record.get('offset') is not None or record.get('value') is not None):
            error(id_, 'new smp_rendezvous ID has no reviewed PS5 survey proof')
        if id_ in B4_UNSURVEYED_IDS and (
                record.get('status') != 'unproven' or record.get('survey_verdict') is not None or record.get('address') is not None or
                record.get('offset') is not None or record.get('value') is not None):
            error(id_, 'new memfd object ID has no reviewed PS5 survey proof')
        if id_ in SMPA_UNSURVEYED_IDS and (
                record.get('status') != 'unproven' or record.get('survey_verdict') is not None or record.get('address') is not None or
                record.get('offset') is not None or record.get('value') is not None):
            error(id_, 'new smp_rendezvous action hook has no reviewed PS5 survey proof')
        if id_ in KQ_UNSURVEYED_IDS and (
                record.get('status') != 'unproven' or record.get('survey_verdict') is not None or record.get('address') is not None or
                record.get('offset') is not None or record.get('value') is not None):
            error(id_, 'new kq_op ID has no reviewed PS5 survey proof')
        if id_ in B3_UNSURVEYED_IDS and (
                record.get('status') != 'unproven' or record.get('survey_verdict') is not None or record.get('address') is not None or
                record.get('offset') is not None or record.get('value') is not None):
            error(id_, 'new GPU layout ID has no reviewed PS5 survey proof')
        if id_ in FPEXT_UNSURVEYED_IDS and (
                record.get('status') != 'unproven' or record.get('survey_verdict') is not None or record.get('address') is not None or
                record.get('offset') is not None or record.get('value') is not None):
            error(id_, 'new fault-profile ext mirror ID has no reviewed PS5 survey proof')
        if id_ in SOCKLOCK_UNSURVEYED_IDS and (
                record.get('status') != 'unproven' or record.get('survey_verdict') is not None or record.get('address') is not None or
                record.get('offset') is not None or record.get('value') is not None):
            error(id_, 'new socket-lock ID has no reviewed PS5 survey proof')
        if id_ in B9B_UNSURVEYED_IDS and (
                record.get('status') != 'unproven' or record.get('survey_verdict') is not None or record.get('address') is not None or
                record.get('offset') is not None or record.get('value') is not None):
            error(id_, 'new relay import ID has no reviewed PS5 survey proof')
        if id_ in B6_UNSURVEYED_IDS and (
                record.get('status') != 'unproven' or record.get('survey_verdict') is not None or record.get('address') is not None or
                record.get('offset') is not None or record.get('value') is not None):
            error(id_, 'new audio layout ID has no reviewed PS5 survey proof')
        if record.get('status') == 'unproven' and (not isinstance(record.get('reason'), str) or not record['reason'].strip()):
            error(id_, 'unproven binding needs an explicit reason')
        required = record.get('required_data')
        if record.get('status') == 'unproven' and (
                not isinstance(required, list) or not required or
                any(not isinstance(item, str) or not item.strip() for item in required)):
            error(id_, 'unproven binding needs exact required_data')
        if record.get('status') == 'proven' and required:
            error(id_, 'proven binding must not retain required_data')
        if record.get('status') == 'proven':
            if record.get('reason') is not None:
                error(id_, 'proven binding must not carry an unresolved reason')
            if all(record.get(k) is None for k in ('address', 'offset', 'value')) and not (
                    isinstance(record.get('resolution'), dict) and
                    record['resolution'].get('operation') == 'compile_local_assert'):
                error(id_, 'proven binding needs a numeric operand or compile-local assertion')
            if record.get('kind') == 'function' and (record.get('address') is None or record.get('prototype') is None):
                error(id_, 'proven function needs its raw address and complete prototype')
            if record.get('kind') == 'kabi_offset' and record.get('offset') is None:
                error(id_, 'proven layout offset is missing')
            if record.get('kind') == 'size' and (type(record.get('value')) is not int or record['value'] <= 0):
                error(id_, 'size must be positive')
        for field in ('offset', 'value'):
            value = record.get(field)
            if value is not None and type(value) is not int:
                error(id_, field + ' must be an integer or null')
        if record.get('offset') is not None and type(record['offset']) is int and record['offset'] < 0:
            error(id_, 'negative struct offset')
        if 'c_type' in record and (not isinstance(record['c_type'], str) or not record['c_type'].strip()):
            error(id_, 'c_type must be a nonempty C type')
        if 'resolution' in record:
            resolution = record['resolution']
            if resolution == {'operation': 'load', 'width_bits': 32}:
                if record.get('address_space') != 'data' or record.get('value') is not None:
                    error(id_, 'live resolution needs a DATA address, not a fixed value')
            elif isinstance(resolution, dict) and resolution.get('operation') == 'compile_local_assert':
                declaration = expected_ids[id_].get('declaration', {}).get('text', '')
                if (record.get('kind') != 'inline' or
                        '.layout_assert.' not in id_ or
                        record.get('survey_verdict') != 'one_to_one' or
                        type(resolution.get('expected')) is not bool or
                        resolution != {'operation': 'compile_local_assert',
                                       'abi': 'amd64_lp64',
                                       'declaration': declaration, 'expected': True} or
                        not declaration.startswith('_Static_assert(') or
                        any(record.get(key) is not None for key in
                            ('address', 'offset', 'value', 'prototype', 'function'))):
                    error(id_, 'invalid compile-local assertion resolution')
            else:
                error(id_, 'unknown binding resolution')
        if 'notes' in record and (not isinstance(record['notes'], list) or any(not isinstance(n, str) or not n for n in record['notes'])):
            error(id_, 'notes must be nonempty strings')
        evidence_ok(record.get('evidence'), id_)
        callable_ok(record, id_)
        address_ok(record, id_)
        execution_ok(record, id_)
        if 'alignment_bytes' in record:
            alignment = record['alignment_bytes']
            if type(alignment) is not int or alignment <= 0 or alignment & (alignment - 1):
                error(id_, 'alignment must be a positive power of two')
            elif isinstance(record.get('address'), str) and HEX.fullmatch(record['address']) and int(record['address'], 16) % alignment:
                error(id_, 'address violates its typed alignment')
    for id_ in sorted(set(expected_ids) - seen_ids):
        error(id_, 'missing catalog ID')
    extras = table.get('additional_raw_functions', [])
    if not isinstance(extras, list):
        error('additional_raw_functions', 'expected a list')
    else:
        for index, record in enumerate(extras):
            where = 'additional_raw_functions[%d]' % index
            if not isinstance(record, dict) or set(record) - {'function', 'address', 'address_space', 'prototype', 'evidence', 'notes', 'exec_forbidden', 'exec_forbidden_reason', 'disassembly_signature', 'callback_phase'} or not {'function', 'address', 'address_space', 'prototype', 'evidence'} <= set(record):
                error(where, 'invalid additional function schema')
                continue
            if record['prototype'] is None or record['address'] is None:
                error(where, 'additional functions require complete raw bindings')
            evidence_ok(record['evidence'], where)
            callable_ok(record, where)
            address_ok(record, where)
            execution_ok(record, where)
    helpers = table.get('helpers')
    if not isinstance(helpers, dict):
        error('helpers', 'expected a keyed helper object')
    else:
        for name in sorted(REQUIRED_HELPERS - set(helpers)):
            error('helpers.' + name, 'missing required helper')
        for name, record in helpers.items():
            where = 'helpers.' + name
            if (not isinstance(record, dict) or not HELPER_COMMON <= set(record) or
                    set(record) - HELPER_COMMON - OPTIONAL - {'source_id', 'execution_domain'}):
                error(where, 'missing or unknown helper schema fields')
                continue
            if not isinstance(name, str) or record['name'] != name or not name:
                error(where, 'helper name/key mismatch')
            if record['kind'] not in HELPER_KINDS:
                error(where, 'unknown helper kind')
            if record['status'] not in ('proven', 'unproven'):
                error(where, 'helper status must be proven or unproven')
            if name in CALLBACK_HELPERS and record.get('callback_phase') is not True:
                error(where, 'callback helper requires callback_phase=true')
            if type(record['adapter_required']) is not bool:
                error(where, 'helper adapter_required must be boolean')
            if 'source_id' in record and record['source_id'] not in expected_ids:
                error(where, 'unknown helper catalog evidence source')
            required = record['required_data']
            if (not isinstance(required, list) or
                    any(not isinstance(item, str) or not item.strip() for item in required)):
                error(where, 'helper required_data must contain explicit strings')
            if record['status'] == 'unproven':
                if not isinstance(record['reason'], str) or not record['reason'].strip() or not required:
                    error(where, 'unproven helper needs a reason and exact required_data')
            elif record['status'] == 'proven':
                if record['reason'] is not None or required:
                    error(where, 'proven helper must not retain unresolved requirements')
                if record['kind'] == 'function' and (
                        record['address'] is None or record['prototype'] is None or record['function'] is None):
                    error(where, 'proven function helper needs raw address and complete prototype')
                if record['kind'] == 'data' and (
                        record['address'] is None or record['address_space'] != 'data' or not record.get('c_type')):
                    error(where, 'proven DATA helper needs address and C type')
                if record['kind'] == 'field' and (record['offset'] is None or not record.get('c_type')):
                    error(where, 'proven field helper needs offset and C type')
                if record['kind'] != 'expression' and all(
                        record[k] is None for k in ('address', 'offset', 'value')):
                    error(where, 'proven helper needs a numeric operand')
            if name in STOCK_VECTOR_ADDRESSES and (
                    record['kind'] != 'data' or record['status'] != 'proven' or
                    record['address'] != STOCK_VECTOR_ADDRESSES[name] or
                    record['address_space'] != 'data' or
                    record.get('c_type') != 'struct sysentvec'):
                error(where, 'stock sysentvec requires proven read-only object address')
            if name in OWNED_CLONE_FIELDS:
                kind, offset, value, c_type = OWNED_CLONE_FIELDS[name]
                if (record['kind'] != kind or record['status'] != 'proven' or
                        record['offset'] != offset or record['value'] != value or
                        record.get('c_type') != c_type or
                        record['address'] is not None or
                        record['address_space'] is not None or
                        not any(item.get('path') == 'ps5/iface/runtime/clone_extension.h'
                                for item in record['evidence']) or
                        not any(item.get('path') == 'ps5/loader-patches/interface-test-mode.patch'
                                for item in record['evidence'])):
                    error(where, 'owned interface clone extension contract mismatch')
            if name == 'private_vector_stock_sendsig_original' and (
                    helpers.get('sysentvec.sendsig_callback', {}).get('offset') != 0x30 or
                    not any(item.get('path') == 'ps5/iface/runtime/clone_extension.h'
                            and item.get('line') == 14 for item in record['evidence'])):
                error(where, 'captured stock sendsig source must match native callback offset')
            for field in ('offset', 'value'):
                if record[field] is not None and type(record[field]) is not int:
                    error(where, 'helper ' + field + ' must be an integer or null')
            if type(record['offset']) is int and record['offset'] < 0:
                error(where, 'negative helper field offset')
            if record['kind'] == 'expression':
                if (name not in EXPRESSION_RECIPES or record.get('resolution') != EXPRESSION_RECIPES[name] or
                        record['address'] is not None or record['value'] is not None or
                        record['prototype'] is None):
                    error(where, 'invalid live helper expression recipe')
                for dependency in ('dmap_pml4_slot', 'dmap_pdpt_slot', 'ptslot'):
                    if dependency in record.get('resolution', {}).values() and (
                            not isinstance(helpers.get(dependency), dict) or
                            helpers[dependency].get('status') != 'proven'):
                        error(where, 'live expression dependency is unproven')
                if name == 'PHYS_TO_DMAP' and (
                        not isinstance(helpers.get('DMAP_BASE'), dict) or
                        helpers['DMAP_BASE'].get('status') != 'proven'):
                    error(where, 'live expression dependency is unproven')
            elif record['kind'] == 'user_syscall':
                if name == 'runtime_thr_self_tid':
                    valid = (record.get('resolution') == USER_TID_RECIPE and
                             record['value'] == 432 and record['function'] == 'thr_self' and
                             record['prototype'] == {
                                 'return_type': 'int', 'argument_types': ['long *'],
                                 'variadic': False, 'c': 'int thr_self(long *);'})
                elif name in USER_SYSARCH_RECIPES:
                    valid = (record.get('resolution') == USER_SYSARCH_RECIPES[name] and
                             record['value'] == 165 and record['function'] == 'sysarch' and
                             record['prototype'] == {
                                 'return_type': 'int', 'argument_types': ['int', 'void *'],
                                 'variadic': False, 'c': 'int sysarch(int, void *);'})
                elif name == 'runtime_monotonic_clock_gettime':
                    valid = (record.get('resolution') == USER_CLOCK_RECIPE and
                             record['value'] == 232 and record['function'] == 'clock_gettime' and
                             record['prototype'] == {
                                 'return_type': 'int',
                                 'argument_types': ['int', 'struct timespec *'],
                                 'variadic': False,
                                 'c': 'int clock_gettime(int, struct timespec *);'})
                else:
                    valid = (name == 'runtime_robust_list_register' and
                             record.get('resolution') == USER_ROBUST_RECIPE and
                             record['value'] == 454 and record['function'] == '_umtx_op' and
                             record['prototype'] == {
                                 'return_type': 'int',
                                 'argument_types': ['void *', 'int', 'unsigned long',
                                                    'void *', 'void *'],
                                 'variadic': False,
                                 'c': 'int _umtx_op(void *, int, unsigned long, void *, void *);'})
                if (not valid or type(record['value']) is not int or
                        record['status'] != 'proven' or
                        record.get('execution_domain') != 'user' or
                        record['address'] is not None or record['address_space'] is not None):
                    error(where, 'invalid user thread-ID syscall ABI' if
                          name == 'runtime_thr_self_tid' else
                          'invalid user sysarch syscall ABI' if name in USER_SYSARCH_RECIPES else
                          'invalid user clock syscall ABI' if
                          name == 'runtime_monotonic_clock_gettime' else
                          'invalid user robust-list syscall ABI')
            elif name in NAME_IDENTITY_RECIPES:
                recipe = NAME_IDENTITY_RECIPES[name]
                if (record['kind'] != 'contract' or record['status'] != 'proven' or
                        record.get('resolution') != recipe or
                        record['address'] != hex(NAME_IDENTITY_SPECS[name][3]) or
                        record['address_space'] != 'data' or
                        any(record[k] is not None for k in ('offset', 'value', 'prototype', 'function'))):
                    error(where, 'invalid read-only constant-name identity recipe')
                fields = [recipe['name_field']] + [check['field'] for check in recipe['checks']]
                for field in fields:
                    dependency = helpers.get(field, {})
                    offset, c_type = NAME_IDENTITY_FIELDS[field]
                    if (dependency.get('kind') != 'field' or dependency.get('status') != 'proven' or
                            dependency.get('offset') != offset or dependency.get('c_type') != c_type):
                        error(where, 'unqualified constant-name identity field')
                if name == 'pa_lock_identity_oracle':
                    for key, value in (('pa_lock_array_count', 256), ('pa_lock_array_stride', 64)):
                        dependency = helpers.get(key, {})
                        if (dependency.get('kind') != 'constant' or
                                dependency.get('status') != 'proven' or dependency.get('value') != value):
                            error(where, 'unqualified constant-name identity array geometry')
            elif 'resolution' in record:
                resolution = record['resolution']
                if (not isinstance(resolution, dict) or
                        set(resolution) != {'operation', 'width_bits'} or
                        resolution['operation'] != 'load' or resolution['width_bits'] not in (32, 64) or
                        record['address_space'] != 'data' or record['value'] is not None):
                    error(where, 'invalid live DATA helper resolution')
            if 'execution_domain' in record and record['kind'] != 'user_syscall':
                error(where, 'user execution domain requires a user_syscall helper')
            if not isinstance(record['notes'], list) or any(
                    not isinstance(note, str) or not note for note in record['notes']):
                error(where, 'helper notes must be strings')
            evidence_ok(record['evidence'], where)
            callable_ok(record, where)
            address_ok(record, where)
            execution_ok(record, where)
    return errors


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('table', nargs='?', type=Path, default=DEFAULT_TABLE)
    parser.add_argument('--catalog', type=Path, default=DEFAULT_CATALOG)
    args = parser.parse_args(argv)
    try:
        table = json.loads(args.table.read_text())
        catalog = json.loads(args.catalog.read_text())
        errors = validate(table, catalog)
    except (OSError, ValueError, KeyError, TypeError, IndexError) as exc:
        print(json.dumps({'ok': False, 'errors': [{'where': 'input', 'message': str(exc)}]}))
        return 2
    records = table.get('records', [])
    print(json.dumps({'ok': not errors, 'records': len(records),
                      'by_kind': dict(Counter(r['kind'] for r in records)),
                      'by_status': dict(Counter(r['status'] for r in records)),
                      'helpers': len(table.get('helpers', {})),
                      'helpers_by_status': dict(Counter(h['status'] for h in table.get('helpers', {}).values())),
                      'errors': errors}, sort_keys=True))
    return 1 if errors else 0


if __name__ == '__main__':
    sys.exit(main())
