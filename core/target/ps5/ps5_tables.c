/*
 * ps5_tables.c - the PS5 import and ABI tables (docs/PS5_PORT_PLAN.md 2.3, 4.2).
 *
 * The verified firmware table supplies every bound address and layout by ID.
 * Required imports are either raw (survey-proven call ABI), adapted, or
 * refused; optional imports stay NULL unless their adapters bind them.
 *   ADAPTED  an in-blob thunk over the raw entry, because the Sony call shape differs (kmem_malloc, free_soname).
 *   REFUSED  required by INIT's validation but not yet adapted: a thunk that logs `ps5: UNADAPTED import <name>` into the
 *            core's log ring and returns ENOSYS.  Stages <= 2 never call an import (tests/ps5_shim_host.c proves it);
 *            stage 3 (BOOT) is refused while ps5_tables_refused() is not empty for the names BOOT needs.
 *   NULL     optional imports without a proven address (the core degrades, the plan keeps them NULL on the PS5).
 */
#include "ps5_hostbe.h"
#include "ps5_bthid.h"
#include "ps5_ds4.h"
#include <stddef.h>
#include "lkl_host.h"
#include "ps5_tables.h"
#include "ps5_fw.h"
#include "ps5_adapt.h"
#include "ps5_ad_wait.h"
#include "ps5_ad_fdnet.h"
#include "ps5_ad_bridgenet.h"
#include "ps5_ad_shmkq.h"
#include "ps5_hostfs.h"
#include "ps5_ad_shmmap.h"
void ps5_sig_scratch_install(void);
#include "ps5_pri.h"
#include "ps5_ad_signal.h"
#include "ps5_ad_fpu.h"
#include "ps5_ad_gdt.h"
#include "ps5_ad_ldt.h"

/* i386 guests (docs/ps5_p3/i386.md): binds update_gdt_fsbase/gsbase and ldt_set (blob-side pointers only, no kernel text written or read) and reads max_ldt_segment live.  Default OFF: a blob built
 * without it is the sealed behaviour (every ELF32 exec fails -ENOSYS, no i386 code of the core can run); the i386 blob (-DLKL_PS5_I386=1) is a separate sealed build for the short i386 console session. */
#ifndef LKL_PS5_I386
#define LKL_PS5_I386 0
#endif
#include "ps5_ad_thread2.h"
#include "ps5_ad_thread1.h"
#include "ps5_mm_adapt.h"
#include "ps5_pasid.h"
#include "ps5_ram.h"

typedef ps5_u64 __attribute__((may_alias)) ps5_u64a;
#define U64(p) (*(ps5_u64a *)&(p))
/* The same sopoll instruction signatures used by the firmware discovery
 * recipes (ps5/fw/recipes/layout_other.json).  A scanned table value is
 * trusted by the upcall fast path only when its live instruction displacement
 * still agrees at BIND.  Any mismatch disables the whole readiness layout. */
#define SOPOLL_ERROR "66 41 83 7c 24 [u8:field] 00 74 03 41 89 c6"
#define SOPOLL_RECEIVE "41 8b 8c 24 [u32:acc] 41 3b 8c 24 [u32:lowat] 73 11"
#define SOPOLL_SEND "41 8b 8c 24 [u32:hiwat] 41 8b 94 24 [u32:mbmax] 41 2b 8c 24 [u32:ccc] 41 2b 94 24 [u32:mbcnt] 39 d1"
#define SOPOLL_LOWAT "49 63 94 24 [u32:lowat] 48 39 d1 7d 16"
#define SOPOLL_OOB "49 83 bc 24 [u32:field] 00 75 0b 41 f6 84 24 [u32:state] 40"

struct ready_sig {
    ps5_u8 bytes[64], exact[64];
    unsigned at[8], width[8], length, fields;
};

static int ready_hex(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Only exact bytes and u8/u32 displacement captures are used by these
 * five recipes.  This bounded parser follows fwscan's pattern syntax without
 * bringing its heap-allocated JSON/discovery engine into the core blob. */
static int ready_sig_compile(const char *text, struct ready_sig *sig)
{
    lkl_zero(sig, sizeof(*sig));
    while (*text) {
        unsigned width;
        int hi, lo;

        if (*text == ' ') { text++; continue; }
        if (sig->length >= sizeof(sig->bytes))
            return 0;
        if (*text == '[') {
            if (text[1] == 'u' && text[2] == '8' && text[3] == ':')
                width = 1, text += 4;
            else if (text[1] == 'u' && text[2] == '3' &&
                     text[3] == '2' && text[4] == ':')
                width = 4, text += 5;
            else
                return 0;
            if (sig->fields == 8 || sig->length + width > sizeof(sig->bytes) ||
                *text == ']')
                return 0;
            sig->at[sig->fields] = sig->length;
            sig->width[sig->fields++] = width;
            while (*text && *text != ']')
                text++;
            if (*text++ != ']')
                return 0;
            sig->length += width;
        } else {
            hi = ready_hex(text[0]);
            if (hi < 0 || !text[1] || (lo = ready_hex(text[1])) < 0)
                return 0;
            sig->bytes[sig->length] = (ps5_u8)(hi * 16 + lo);
            sig->exact[sig->length++] = 1;
            text += 2;
        }
        if (*text && *text != ' ')
            return 0;
    }
    return sig->length != 0;
}

static int ready_sig_matches(const ps5_u8 *code, ps5_u64 mapped_length,
                             const char *pattern, const ps5_u32 *expected,
                             unsigned nvalues)
{
    struct ready_sig sig;
    unsigned matches = 0;

    if (mapped_length < 512 || !ready_sig_compile(pattern, &sig) ||
        sig.fields != nvalues || sig.length > 512)
        return 0;
    for (unsigned at = 0; at <= 512 - sig.length; at++) {
        unsigned j;

        for (j = 0; j < sig.length; j++)
            if (sig.exact[j] && code[at + j] != sig.bytes[j])
                break;
        if (j != sig.length)
            continue;
        if (++matches > 1)
            return 0;
        for (j = 0; j < nvalues; j++) {
            ps5_u32 value = 0;

            for (unsigned byte = 0; byte < sig.width[j]; byte++)
                value |= (ps5_u32)code[at + sig.at[j] + byte] << (byte * 8);
            if (value != expected[j])
                return 0;
        }
    }
    return matches == 1;
}

int ps5_tables_verify_ready_layout(struct lkl_kabi *abi, const ps5_u8 *sopoll,
                                    ps5_u64 mapped_length)
{
    ps5_u32 snd = abi->socket_so_snd, rcv = abi->socket_so_rcv;
    int valid = abi->sockbuf_sb_lowat != LKL_KABI_ABSENT &&
        snd < 0x1000 && rcv < 0x1000 &&
        abi->sockbuf_sb_state < 0x1000 && abi->sockbuf_sb_acc < 0x1000 &&
        abi->sockbuf_sb_lowat < 0x1000 && abi->sockbuf_sb_hiwat < 0x1000 &&
        abi->sockbuf_sb_mbmax < 0x1000 && abi->sockbuf_sb_ccc < 0x1000 &&
        abi->sockbuf_sb_mbcnt < 0x1000 && abi->socket_so_error < 0x100 &&
        abi->socket_so_oobmark < 0x100 && sopoll != NULL && mapped_length >= 512;

    if (valid) {
        const ps5_u32 error[] = { abi->socket_so_error };
        const ps5_u32 receive[] = { rcv + abi->sockbuf_sb_acc,
                                     rcv + abi->sockbuf_sb_lowat };
        const ps5_u32 send[] = { snd + abi->sockbuf_sb_hiwat,
                                  snd + abi->sockbuf_sb_mbmax,
                                  snd + abi->sockbuf_sb_ccc,
                                  snd + abi->sockbuf_sb_mbcnt };
        const ps5_u32 lowat[] = { snd + abi->sockbuf_sb_lowat };
        const ps5_u32 oob[] = { abi->socket_so_oobmark,
                                rcv + abi->sockbuf_sb_state };

        valid = ready_sig_matches(sopoll, mapped_length, SOPOLL_ERROR, error, 1) &&
                ready_sig_matches(sopoll, mapped_length, SOPOLL_RECEIVE, receive, 2) &&
                ready_sig_matches(sopoll, mapped_length, SOPOLL_SEND, send, 4) &&
                ready_sig_matches(sopoll, mapped_length, SOPOLL_LOWAT, lowat, 1) &&
                ready_sig_matches(sopoll, mapped_length, SOPOLL_OOB, oob, 2);
    }
    if (!valid)
        abi->sockbuf_sb_lowat = LKL_KABI_ABSENT;
    return valid;
}



/* ---------------------------------------------------------------- adapters */

static ps5_u64 raw_kmem_malloc;
static ps5_u64 raw_free;
static ps5_u64 addr_m_soname;       /* &M_SONAME */

/* The first 0x76 bytes of Sony's bfs_fbc_sync (an instruction boundary): the same bytes on 10.60 (raw 0x8aeb20) and 13.60 (0x8a8040) except rel32/rel8 operands, which are masked
 * (0 in the mask).  tests/ps5_fw_filled_state_host.c checks this table against both kernel images when they are present. */
static const ps5_u8 bfs_sync_sig[0x76] = {
    0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x18, 0x48, 0x8d, 0x05, 0, 0, 0, 0, 0x49, 0x89, 0xfe, 0x48, 0x8d, 0x3d, 0, 0, 0, 0,
    0x31, 0xf6, 0x31, 0xd2, 0x31, 0xc9, 0x48, 0x8b, 0x00, 0x48, 0x89, 0x45, 0xd0, 0xe8, 0, 0, 0, 0, 0xbb, 0xa4, 0x00, 0x00, 0x00, 0x45, 0x31, 0xe4, 0xc7, 0x45, 0xc8, 0x00, 0x00, 0x00,
    0x00, 0x4c, 0x89, 0x75, 0xc0, 0xeb, 0, 0x0f, 0x1f, 0x80, 0x00, 0x00, 0x00, 0x00, 0x48, 0x8d, 0x3d, 0, 0, 0, 0, 0x31, 0xc0, 0xe8, 0, 0, 0, 0, 0x4c, 0x8b, 0x75, 0xc0, 0x48, 0x83,
    0xc3, 0x58, 0x41, 0xff, 0xc4, 0x48, 0x81, 0xfb, 0xa4, 0x84, 0x00, 0x00, 0x0f, 0x84, 0, 0, 0, 0
};
static const ps5_u8 bfs_sync_sig_mask[0x76] = {
    1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,0,0,0,0,1,1,1,1,1,1,
    0,0,0,0,1,1,1,1,1,1,1,1,1,1,1,1,1,1,0,0,0,0,1,1,1,1,1,1,1,1,
    1,1,1,1,1,1,1,1,1,1,1,1,0,1,1,1,1,1,1,1,1,1,1,0,0,0,0,1,1,1,
    0,0,0,0,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,0,0,0,0
};

int ps5_tables_verify_bfs_sync(struct lkl_kimports *imp, const ps5_u8 *code, ps5_u64 mapped_length)
{
    unsigned i;

    if (imp->bfs_fbc_sync == NULL)
        return 0;
    if (code == NULL || mapped_length < sizeof(bfs_sync_sig))
        goto bad;
    for (i = 0; i < sizeof(bfs_sync_sig); i++)
        if (bfs_sync_sig_mask[i] && code[i] != bfs_sync_sig[i])
            goto bad;
    return 1;
bad:
    imp->bfs_fbc_sync = NULL;
    return 0;
}

/* The core's kmem_malloc is the FreeBSD 11 three-argument form. Sony's allocator takes the arena first and three more
 * arguments (physical bounds and memory attribute). */
static ps5_u64 ps5_ki_kmem_malloc(void *vmem, ps5_u64 size, int flags)
{
    return ((ps5_u64 (*)(void *, ps5_u64, int, ps5_u64, ps5_u64, long))raw_kmem_malloc)(
        vmem, size, flags, 0, ~0ull, (long)ps5_fw(PS5_FW_PS5_CONST_MEMATTR_WB));
}

/* free_soname(sa) is a loader thunk on every tier: free(sa, M_SONAME). */
static void ps5_ki_free_soname(void *sa)
{
    ((void (*)(void *, void *))raw_free)(sa, (void *)addr_m_soname);
}

/* ---------------------------------------------------------------- refusal thunks */

extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;
static volatile ps5_u32 refusal_calls;

static long ps5_refused(const char *name)
{
    __atomic_add_fetch(&refusal_calls, 1, __ATOMIC_RELAXED);
    lkl_printf("ps5: UNADAPTED import %s called\n", name);
    return LKL_ENOSYS;
}

#define X(f) static long ps5_refuse_##f(void) { return ps5_refused(#f); }
LKL_KIMPORTS_REQUIRED(X)
#undef X

ps5_u32 ps5_tables_refusal_calls(void)
{
    return __atomic_load_n(&refusal_calls, __ATOMIC_RELAXED);
}

static const char *const refused_names[] = {
#define X(f) #f,
    LKL_KIMPORTS_REQUIRED(X)
#undef X
};
static ps5_u64 const refuse_thunks[] = {
#define X(f) (ps5_u64)ps5_refuse_##f,
    LKL_KIMPORTS_REQUIRED(X)
#undef X
};

ps5_u32 ps5_tables_refused(const struct lkl_kimports *imp, const char **names, ps5_u32 max)
{
    ps5_u32 n = 0, i = 0;

#define X(f) if (U64(imp->f) == refuse_thunks[i++]) { if (names && n < max) names[n] = refused_names[i - 1]; n++; }
    LKL_KIMPORTS_REQUIRED(X)
#undef X
    return n;
}

/* ---------------------------------------------------------------- build */


static int is_adapter(ps5_u64 v)
{
    return v == (ps5_u64)ps5_ki_kmem_malloc || v == (ps5_u64)ps5_ki_free_soname || v == (ps5_u64)ps5_ki_page_block_alloc ||
           v == (ps5_u64)ps5_ki_page_block_free || v == (ps5_u64)ps5_ki_pmap_qenter || v == (ps5_u64)ps5_ki_pmap_qremove ||
           v == (ps5_u64)ps5_ki_pause_sbt || v == (ps5_u64)ps5_ki_kern_wait6 || v == (ps5_u64)ps5_ki_vm_map_remove ||
           v == (ps5_u64)ps5_ki_thread_alloc ||
           v == (ps5_u64)ps5_ki_thread_free ||
           v == (ps5_u64)ps5_ki_thread_link ||
           v == (ps5_u64)ps5_ki_kern_thr_alloc ||
           v == (ps5_u64)ps5_ki_thread_lock_flags_ ||
           v == (ps5_u64)ps5_ki_thread_cow_get ||
           v == (ps5_u64)ps5_ki_cpu_copy_thread ||
           v == (ps5_u64)ps5_ki_thread_single ||
           v == (ps5_u64)ps5_ki_endpoint_cred_set ||
           v == (ps5_u64)ps5_ki_fpugetregs ||
           v == (ps5_u64)ps5_ki_fpusetregs ||
           v == (ps5_u64)ps5_ki_tdsignal ||
           v == (ps5_u64)ps5_ki_kern_sigaction ||
           v == (ps5_u64)ps5_ki_fget ||
           v == (ps5_u64)ps5_ki_kern_openat ||
           v == (ps5_u64)ps5_ki_kern_fsync ||
           v == (ps5_u64)ps5_ki_kern_socket ||
           v == (ps5_u64)ps5_ki_kern_listen ||
           v == (ps5_u64)ps5_ki_kern_accept ||
           v == (ps5_u64)ps5_ki_kern_sendit ||
           v == (ps5_u64)ps5_ki_kern_recvit ||
           v == (ps5_u64)ps5_ki_sosend ||
           v == (ps5_u64)ps5_ki_kern_setsockopt ||
           v == (ps5_u64)ps5_ki_kern_getsockopt ||
           v == (ps5_u64)ps5_ki_kern_shutdown ||
           v == (ps5_u64)ps5_ki_so_setsockopt ||
           v == (ps5_u64)ps5_ki_so_getsockopt ||
           v == (ps5_u64)ps5_ki_so_shutdown ||
           v == (ps5_u64)ps5_ki_so_sockaddr ||
           v == (ps5_u64)ps5_ki_soupcall_set ||
           v == (ps5_u64)ps5_ki_soupcall_clear ||
           v == (ps5_u64)ps5_ki_solisten_upcall_set;
}


void ps5_tables_build(const struct ps5_bases *b, struct lkl_kimports *imp, struct lkl_kabi *abi,
                      struct ps5_table_stats *st)
{
    ps5_u32 i;
    int stathz;

    lkl_zero(imp, sizeof(*imp));
    lkl_zero(st, sizeof(*st));
    imp->magic = LKL_KIMPORTS_MAGIC;
    imp->version = LKL_KIMPORTS_VERSION;
    imp->size = sizeof(*imp);
    imp->target_major = 11;

    /* Only survey-proven one-to-one entries and the explicitly reviewed
     * present-different call ABIs below are exposed without adapters. */
#define RAW(f, id) U64(imp->f) = ps5_fw_text(PS5_FW_KIMPORTS_##id, b);
    RAW(PHYS_TO_VM_PAGE, PHYS_TO_VM_PAGE)
    RAW(_sleep, _SLEEP)
    RAW(arc4rand, ARC4RAND)
    RAW(callout_init, CALLOUT_INIT)
    RAW(callout_reset_sbt_on, CALLOUT_RESET_SBT_ON)
    RAW(callout_stop_safe, CALLOUT_STOP_SAFE)
    RAW(cap_rights_init_, CAP_RIGHTS_INIT_)
    RAW(copyin, COPYIN)
    RAW(copyinstr, COPYINSTR)
    RAW(copyout, COPYOUT)
    RAW(cpu_fork_kthread_handler, CPU_FORK_KTHREAD_HANDLER)
    RAW(crfree, CRFREE)
    RAW(crhold, CRHOLD)
    RAW(critical_enter, CRITICAL_ENTER)
    RAW(critical_exit, CRITICAL_EXIT)
    RAW(exit1, EXIT1)
    RAW(fdrop, FDROP)
    RAW(finstall, FINSTALL)
    RAW(fork1, FORK1)
    RAW(free, FREE)
    RAW(hz, HZ)
    RAW(kern_bindat, KERN_BINDAT)
    RAW(kern_clock_gettime, KERN_CLOCK_GETTIME)
    RAW(kern_close, KERN_CLOSE)
    RAW(kern_connectat, KERN_CONNECTAT)
    RAW(kern_getpeername, KERN_GETPEERNAME)
    RAW(kern_getsockname, KERN_GETSOCKNAME)
    RAW(kern_ioctl, KERN_IOCTL)
    RAW(kern_preadv, KERN_PREADV)
    RAW(kern_pwritev, KERN_PWRITEV)
    RAW(kern_thr_exit, KERN_THR_EXIT)
    RAW(kern_yield, KERN_YIELD)
    RAW(kernel_arena, KERNEL_ARENA)
    RAW(kmem_free, KMEM_FREE)
    RAW(kproc_create, KPROC_CREATE)
    RAW(kproc_exit, KPROC_EXIT)
    RAW(kproc_kthread_add, KPROC_KTHREAD_ADD)
    RAW(kthread_exit, KTHREAD_EXIT)
    RAW(kva_alloc, KVA_ALLOC)
    RAW(kva_free, KVA_FREE)
    RAW(m_freem, M_FREEM)
    RAW(malloc, MALLOC)
    RAW(mp_ncpus, MP_NCPUS)
    RAW(mtx_destroy_, MTX_DESTROY_)
    RAW(mtx_init, MTX_INIT)
    RAW(mtx_lock_flags_, MTX_LOCK_FLAGS_)
    RAW(mtx_unlock_flags_, MTX_UNLOCK_FLAGS_)
    RAW(mtx_unlock_spin_flags_, MTX_UNLOCK_SPIN_FLAGS_)
    RAW(nanotime, NANOTIME)
    RAW(nanouptime, NANOUPTIME)
    RAW(pmap_enter, PMAP_ENTER)
    RAW(pmap_qenter, PMAP_QENTER)
    RAW(pmap_qremove, PMAP_QREMOVE)
    RAW(printf, PRINTF)
    RAW(sched_add, SCHED_ADD)
    RAW(sched_fork_thread, SCHED_FORK_THREAD)
    RAW(sopoll, SOPOLL)
    RAW(soreceive, SORECEIVE)
    RAW(sx_destroy, SX_DESTROY)
    RAW(sx_init_flags, SX_INIT_FLAGS)
    RAW(sx_slock_, SX_SLOCK_)
    RAW(sx_sunlock_, SX_SUNLOCK_)
    RAW(sx_xlock_, SX_XLOCK_)
    RAW(sx_xunlock_, SX_XUNLOCK_)
    RAW(thread_cow_free, THREAD_COW_FREE)
    RAW(thread_exit, THREAD_EXIT)
    RAW(ticks, TICKS)
    RAW(tidhash_add, TIDHASH_ADD)
    RAW(vm_map_insert, VM_MAP_INSERT)
    RAW(vm_map_lock_, VM_MAP_LOCK_)
    RAW(vm_map_unlock_, VM_MAP_UNLOCK_)
    RAW(vmspace_acquire_ref, VMSPACE_ACQUIRE_REF)
    RAW(vmspace_exec, VMSPACE_EXEC)
    RAW(vmspace_free, VMSPACE_FREE)
    RAW(wakeup, WAKEUP)
    RAW(wakeup_one, WAKEUP_ONE)
#undef RAW
    U64(imp->m_lkl) = ps5_fw_text(PS5_FW_PS5_DATA_M_TEMP, b);
    /* Sony tdfind returns with the matching process's mutex held (see the tidhash_add survey). */
    U64(imp->tdfind) = ps5_fw_text(PS5_FW_PS5_FUNC_TDFIND, b);
    /* Sony BFS bitmap sync: bound here, verified against the live bytes by ps5_tables_verify_bfs_sync before INIT. */
    U64(imp->bfs_fbc_sync) = ps5_fw_text(PS5_FW_PS5_FUNC_BFS_FBC_SYNC, b);
    /* ADAPTED: the raw entries the thunks wrap, then the thunks themselves. */
    raw_kmem_malloc = ps5_fw_text(PS5_FW_KIMPORTS_KMEM_MALLOC, b);
    raw_free = ps5_fw_text(PS5_FW_KIMPORTS_FREE, b);
    addr_m_soname = ps5_fw_text(PS5_FW_SYMBOL_M_SONAME, b);
    U64(imp->kmem_malloc) = (ps5_u64)ps5_ki_kmem_malloc;
    U64(imp->free_soname) = (ps5_u64)ps5_ki_free_soname;
    {   /* ps5_adapt.c: page blocks, pmap_qenter/qremove, pause_sbt, thread_unwind_safe (BOOT answers Q1-Q6, Q14) */
        struct ps5_raw r;

        r.alloc_contig = (void *(*)(void *, ps5_u64, int, ps5_u64, ps5_u64, ps5_u64, ps5_u64, ps5_u64, int))ps5_fw_text(PS5_FW_PS5_FUNC_VM_PAGE_ALLOC_CONTIG, b);
        r.unwire = (int (*)(void *, ps5_u32))ps5_fw_text(PS5_FW_PS5_FUNC_SHMMAP_PAGE_UNWIRE, b);
        r.page_free = (void (*)(void *))ps5_fw_text(PS5_FW_PS5_FUNC_SHMMAP_PAGE_FREE, b);
        r.page_zero = (void (*)(void *))ps5_fw_text(PS5_FW_PS5_FUNC_PAGE_ZERO, b);
        r.qenter = (void (*)(ps5_u64, void **, int))ps5_fw_text(PS5_FW_KIMPORTS_PMAP_QENTER, b);
        r.qremove = (void (*)(ps5_u64, int))ps5_fw_text(PS5_FW_KIMPORTS_PMAP_QREMOVE, b);
        r.sleep_ = (int (*)(const void *, void *, int, const char *, long long, long long, int))ps5_fw_text(PS5_FW_KIMPORTS__SLEEP, b);
        ps5_adapt_bind(&r);
    }
    U64(imp->page_block_alloc) = (ps5_u64)ps5_ki_page_block_alloc;
    U64(imp->page_block_free) = (ps5_u64)ps5_ki_page_block_free;
    U64(imp->pmap_qenter) = (ps5_u64)ps5_ki_pmap_qenter;
    U64(imp->pmap_qremove) = (ps5_u64)ps5_ki_pmap_qremove;
    U64(imp->pause_sbt) = (ps5_u64)ps5_ki_pause_sbt;
    U64(imp->thread_unwind_safe) = (ps5_u64)ps5_ki_thread_unwind_safe;
    ps5_ad_wait_bind(b);                    /* ps5_ad_wait.c: kern_wait6, vm_map_remove (docs/ps5_ad/wait.md) */
    ps5_ad_wait_install(imp);
    ps5_ad_fdnet_bind(b);
    ps5_ad_fdnet_install(imp);
    ps5_ad_bridgenet_bind(b);               /* ps5_ad_bridgenet.c: kern_socketpair, kern_writev, kern_readv, m_get2 (OPTIONAL imports; docs/ps5_ad/bridgenet.md) */
    ps5_ad_bridgenet_install(imp);
    ps5_ad_shmkq_bind(b);                   /* ps5_ad_shmkq.c: kern_ftruncate, shm_create, shm_file_info, kq_op (OPTIONAL; shm_map/shm_unmap come from ps5_ad_shmmap below) */
    ps5_ad_shmkq_install(imp);
    ps5_hostfs_bind(b);                     /* ps5_hostfs.c: the host file tree's Sony entries (kern_statat, kern_getdirentries, kern_mkdirat, ..., VOP_READLINK_APV) */
    ps5_ad_shmmap_bind(b);                  /* ps5_ad_shmmap.c: shm_map, shm_unmap (OPTIONAL; object-page route: docs/ps5_ad/shmmap.md) */
    ps5_ad_shmmap_install(imp);
    ps5_ad_signal_bind(b, 0);
    ps5_sig_scratch_install();            /* ps5_sig_scratch.c: the kern_sigaction scratch page (endpoint readiness audit F1: without it every endpoint start fails ENOSYS) */
    ps5_ad_signal_install(imp);
    ps5_ad_fpu_bind(b);
    ps5_ad_fpu_install(imp);
#if LKL_PS5_I386
    ps5_ad_gdt_bind(b);                     /* ps5_ad_gdt.c: update_gdt_fsbase / update_gdt_gsbase (OPTIONAL; installed only over the entries' prologue bytes: docs/ps5_ad/gdt.md) */
    ps5_ad_gdt_install(imp);
    ps5_ad_ldt_bind(b);                     /* ps5_ad_ldt.c: ldt_set (OPTIONAL; allocate + validated store under dt_lock: docs/ps5_ad/ldt.md) */
    ps5_ad_ldt_install(imp);
#endif
    ps5_ad_thread2_bind(b);
    ps5_ad_thread2_install(imp);
    ps5_ad_thread1_bind(b);
    ps5_ad_thread1_install(imp);
    ps5_mm_bind(b, imp);
    ps5_pri_bind(b->text, imp);   /* LKL_PRI_ELEVATE != 0: sched_prio under the thread lock for the kthreads and the endpoint entries (ps5_pri.c); otherwise nothing */
    lkl_host_ram_exports_live = ps5_ram_exports_live;       /* the gpu device holds in-place DETACH/UNREF while a window of a lost server lives */
    ps5_bthid_bind(b);             /* the dropped-controller poller (ps5_bthid.c) */
    ps5_ds4_bind(b);               /* DualShock 4 for this app (ps5_ds4.c) */
    ps5_hostbe_bind(b);           /* the host view backend (ps5_hostbe.c): kernel bases for the process list, maps and counters */
    imp->host_backend = &lkl_ps5_host_backend;
    ps5_ram_bind(b->text);        /* ps5_mm_adapt.c: the user-pmap entries of the projector (mm_proj_target.inc, mm_pte.c); needs the raw mtx_lock_flags_/mtx_unlock_flags_ bound above */
    ps5_pasid_bind(b);            /* ps5_pasid.c: sie_iommu_unbind_pasid and the PASID table the core's process creation reads / gives back to (docs/ps5_p3/endpoint_readiness.md 5.1) */

    /* Optional imports: counted before the refusal pass (which only touches required ones). */
#define X(f) if (U64(imp->f)) st->optional_bound++; else st->optional_null++;
    LKL_KIMPORTS_OPTIONAL(X)
#undef X
    /* The core's `printf` diagnostic import must stay NULL in production (survey note), even though the raw entry is known. */
    if (U64(imp->printf)) {
        U64(imp->printf) = 0;
        st->optional_bound--;
        st->optional_null++;
    }

    /* REFUSED: every required import still unbound (or bound only as an unreviewed present_different raw entry). */
    i = 0;
#define X(f) \
    if (!U64(imp->f)) { U64(imp->f) = refuse_thunks[i]; st->refused++; } \
    else if (is_adapter(U64(imp->f))) st->adapted++; \
    else st->raw++; \
    i++;
    LKL_KIMPORTS_REQUIRED(X)
#undef X

    /* ---- kabi ---- */
    lkl_zero(abi, sizeof(*abi));
    abi->magic = LKL_KABI_MAGIC;
    abi->version = LKL_KABI_VERSION;
    abi->size = sizeof(*abi);
    abi->target_major = 11;
    abi->target_flags = LKL_KABI_T_PS5;
    /* Every offset starts ABSENT; INIT refuses a required one that nothing below bound. */
#define X(s, f) abi->s##_##f = LKL_KABI_ABSENT;
    LKL_KABI_OFFSETS(X)
    LKL_KABI_OPTIONAL_OFFSETS(X)
#undef X
#define X(s, f, id) abi->s##_##f = ps5_fw(id);
    PS5_FW_KABI_OFFSET_FIELDS(X)
#undef X
    /* Firmware-table fields are provisional until BIND cross-checks the
     * live native sopoll displacements.  Any disagreement disables the
     * readiness cache's direct native-field reads. */
    abi->socket_so_rcv = ps5_fw(PS5_FW_PS5_OFF_SB_RCV_OFF);
    abi->socket_so_snd = ps5_fw(PS5_FW_PS5_OFF_SB_SND_OFF);
    abi->socket_so_state = ps5_fw(PS5_FW_PS5_OFF_SOCKET_FLAGS10);
    abi->socket_so_error = ps5_fw(PS5_FW_PS5_OFF_SOCKET_SO_ERROR);
    abi->socket_so_oobmark = ps5_fw(PS5_FW_PS5_OFF_SOCKET_SO_OOBMARK);
    abi->sockbuf_sb_state = ps5_fw(PS5_FW_HELPERS_SOCKET_SO_SND_STATE) - abi->socket_so_snd;
    abi->sockbuf_sb_flags = ps5_fw(PS5_FW_PS5_OFF_SOCKBUF_FLAGS);
    abi->sockbuf_sb_acc = ps5_fw(PS5_FW_HELPERS_SOCKET_SO_RCV_CC) - abi->socket_so_rcv;
    abi->sockbuf_sb_ccc = ps5_fw(PS5_FW_PS5_OFF_SOCKET_SO_SND_CCC) - abi->socket_so_snd;
    abi->sockbuf_sb_mbcnt = ps5_fw(PS5_FW_PS5_OFF_SOCKET_SO_SND_MBCNT) - abi->socket_so_snd;
    abi->sockbuf_sb_hiwat = ps5_fw(PS5_FW_PS5_OFF_SOCKET_SO_SND_HIWAT) - abi->socket_so_snd;
    abi->sockbuf_sb_lowat = ps5_fw(PS5_FW_PS5_OFF_SOCKET_SO_SND_LOWAT) - abi->socket_so_snd;
    abi->sockbuf_sb_mbmax = ps5_fw(PS5_FW_PS5_OFF_SOCKET_SO_SND_MBMAX) - abi->socket_so_snd;
    if (ps5_fw(PS5_FW_PS5_OFF_SOCKET_SO_RCV_LOWAT) - abi->socket_so_rcv !=
        abi->sockbuf_sb_lowat)
        abi->sockbuf_sb_lowat = LKL_KABI_ABSENT;
    abi->socket_so_rerror = LKL_KABI_ABSENT;
    abi->sysentvec_sv_thread_detach = ps5_fw(PS5_FW_KABI_OFFSET_SYSENTVEC_SV_THREAD_DETACH);
    abi->syscall_args_narg = ps5_fw(PS5_FW_KABI_OFFSET_SYSCALL_ARGS_NARG);
    abi->thread_td_rb_list = ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_RB_LIST);
    abi->thread_td_rbp_list = ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_RBP_LIST);
    abi->thread_td_rb_inact = ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_RB_INACT);
    abi->thread_td_uticks = ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_UTICKS);
    abi->mbuf_m_next = ps5_fw(PS5_FW_KABI_OFFSET_MBUF_M_NEXT);
    abi->mbuf_m_data = ps5_fw(PS5_FW_KABI_OFFSET_MBUF_M_DATA);
    abi->mbuf_m_len = ps5_fw(PS5_FW_KABI_OFFSET_MBUF_M_LEN);
#define X(s, id) abi->sizeof_##s = ps5_fw(id);
    PS5_FW_KABI_SIZE_FIELDS(X)
#undef X
#define CONST(c) abi->k_##c = ps5_fw(PS5_FW_KABI_CONSTANT_##c);
    CONST(LKL_KICK_SIG)
    CONST(MAXCOMLEN)
    CONST(PCATCH)
    CONST(PCB_FULL_IRET)
    CONST(PS_NOCLDWAIT)
    CONST(P_HADTHREADS)
    CONST(SA_NODEFER)
    CONST(SO_RCV)
    CONST(SO_SND)
    CONST(SRQ_HOLDTD)
    CONST(SYSENT_NARG_SIZE)
    CONST(SY_THR_STATIC)
    CONST(TDP_EXECVMSPC)
    CONST(TDS_CAN_RUN)
    CONST(TF_HASSEGS)
    CONST(T_PAGEFLT)
    CONST(UCODESEL)
    CONST(UDATASEL)
    CONST(UFSSEL)
    CONST(UGSSEL)
    CONST(UIO_SYSSPACE)
#undef CONST
    abi->k_SYSENT_FLAGS_SIZE = ps5_fw(PS5_FW_PS5_CONST_SYSENT_FLAGS_SIZE);
    abi->k_M_EXEC = ps5_fw(PS5_FW_PS5_CONST_M_EXEC);
    abi->k_PCB_DBREGS = 0x2u;
    abi->k_PCB_DBREGS_WORD = ps5_fw(PS5_FW_PS5_OFF_THREAD_PCB_DBREGS);
#if LKL_PS5_I386
    abi->k_LDT_MAX = (ps5_u32)*(const volatile int *)(b->data + ps5_fw(PS5_FW_PS5_DATA_LDT_MAX_LDT));
#else
    abi->k_LDT_MAX = 0;                     /* unknown until read from max_ldt_segment (the i386 build reads it live) */
#endif
    /* Retail statclock increments td_uticks only on its user-mode branch.
     * Read its live frequency; TSC time between entries includes preemption.
     */
    stathz = *(const volatile int *)(b->data + ps5_fw(PS5_FW_SYMBOL_STATHZ));
    abi->k_UTICK_NS = stathz > 0 ? 1000000000u / (unsigned int)stathz : 0;
    abi->capabilities = LKL_KABI_CAP_STACK_SYSCALL_ARGS;    /* [3] fetch is (td, sa) with a stack record; no td_sa */
    /* ABSENT by survey: sv_onexit/ontdexit/onexec, p_handler, original_code, fr_flags2, td_sa stay LKL_KABI_ABSENT. */
}
