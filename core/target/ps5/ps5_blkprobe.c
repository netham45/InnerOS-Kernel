/*
 * ps5_blkprobe.c - see ps5_blkprobe.h.  Position independent, no libc.  Offsets are from docs/ps5_p3/blk_readiness.md (disassembly, AdFdNet): proc+0x48 = p_fd, fdp+0x28 = fd_nfiles (int),
 * [fdp] = the file table base with 0x30-byte entries at +8, td+0x140 = td_ucred, cred+0x58 = cr_authid, proc+0xb0 = p_flag (0x4 = kernel process, 0x200 set by kproc_create), file+0x28 = f_count.
 */
#include "ps5_blkprobe.h"
#include "ps5_fw.h"
#include "lkl_keep.h"
#include "lkl_host.h"
#include <stddef.h>

extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;

#define BP_AT_FDCWD   (-100)
#define BP_O_RDWR ps5_fw(PS5_FW_PS5_CONST_O_RDWR_FLAG)

static struct {
    lkl_u32 done;
    lkl_u32 result;
} bp;

static int kp(const void *p)
{
    const lkl_u64 v = (lkl_u64)(unsigned long)p;

    return v >= 0xffff800000000000ull && v != ~0ull;
}

static lkl_u64 rd64(const void *base, lkl_u64 off)
{
    return *(const volatile lkl_u64 *)((const lkl_u8 *)base + off);
}

static lkl_u32 rd32(const void *base, lkl_u64 off)
{
    return *(const volatile lkl_u32 *)((const lkl_u8 *)base + off);
}

static void *curthread(void)
{
    void *td;

    __asm__ volatile("movq %%gs:0, %0" : "=r"(td));
    return td;
}

static lkl_u32 fail(lkl_u32 code, lkl_u32 step, lkl_u32 detail)
{
    return code | (step << 8) | (detail << 16);
}

static long retval0(void *td)
{
    return *(const volatile long *)((const lkl_u8 *)td + kab->thread_td_retval);
}

static lkl_u32 body(void *td)
{
    void *proc, *fdp, *ucred, *tbl, *fp = NULL;
    lkl_u32 nfiles = 0, used = 0, i, fdn = 0;
    long fd0 = -1;
    int rc;

    if (lkl_host_kproc() == NULL || !kp(td))
        return fail(PS5_BLKPROBE_NOHOST, 1, 0);
    proc = (void *)(unsigned long)rd64(td, kab->thread_td_proc);
    if (!kp(proc) || proc != lkl_host_kproc())
        return fail(PS5_BLKPROBE_NOHOST, 2, 0);
    /* L0-a: reads only */
    fdp = (void *)(unsigned long)rd64(proc, ps5_fw(PS5_FW_PS5_OFF_NP_PROC_P_FD));
    ucred = (void *)(unsigned long)rd64(td, ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_UCRED));
    lkl_printf("ps5: blkprobe L0-a: proc=%p p_flag=%#x p_fd=%p ucred=%p\n", proc, rd32(proc, ps5_fw(PS5_FW_KABI_OFFSET_PROC_P_FLAG)), fdp, ucred);
    if (kp(ucred))
        lkl_printf("ps5: blkprobe L0-a: cr_authid=%#llx (the fd 0..2 close gate refuses 0x480000000000000f / 0x4800000000000010; a kernel process (p_flag & 4) is let through)\n", rd64(ucred, ps5_fw(PS5_FW_PS5_OFF_UCRED_CR_AUTHID)));
    if (!kp(fdp))
        return fail(PS5_BLKPROBE_PTR, 1, 0);
    /* The fd table field layout is NOT proven (the first console run read fd_nfiles 0xffffffff at +0x28): print raw words and trust nothing. */
    for (i = 0; i < 8; i++)
        lkl_printf("ps5: blkprobe L0-a: fdp+%02x = %016llx\n", i * 8, rd64(fdp, 8ull * i));
    tbl = (void *)(unsigned long)rd64(fdp, 0);
    if (kp(tbl))
        for (i = 0; i < 4; i++)
            lkl_printf("ps5: blkprobe L0-a: table+%02x = %016llx\n", 8 + (unsigned)ps5_fw(PS5_FW_PS5_SIZE_NP_FDT_STRIDE) * i, rd64(tbl, 8 + ps5_fw(PS5_FW_PS5_SIZE_NP_FDT_STRIDE) * i));
    (void)nfiles;
    (void)used;
    /* L0-b: one /dev/null descriptor opened, closed; then the fget/finstall/fdrop reference sequence */
    rc = lki->kern_openat(td, BP_AT_FDCWD, "/dev/null", (int)kab->k_UIO_SYSSPACE, BP_O_RDWR, 0);
    fd0 = retval0(td);
    lkl_printf("ps5: blkprobe L0-b: kern_openat(/dev/null) rc=%d fd=%ld\n", rc, fd0);
    if (rc != 0)
        return fail(PS5_BLKPROBE_OPEN, 1, (lkl_u32)rc);
    {
        static lkl_u64 rights[8];
        void *fpp = NULL;
        int rc2;

        (void)lki->cap_rights_init_(0, rights, 0ull);                /* the empty rights set exactly as dev_blk_file.c builds it */
        rc2 = lki->fget(td, (int)fd0, rights, &fpp);
        fp = fpp;
        lkl_printf("ps5: blkprobe L0-b: fget rc=%d fp=%p f_count=%u\n", rc2, fp, kp(fp) ? rd32(fp, ps5_fw(PS5_FW_PS5_OFF_FILE_F_COUNT)) : 0xffffffffu);
        if (rc2 == 0 && kp(fp)) {
            rc2 = lki->finstall(td, fp, (int *)&fdn, 0, NULL);
            lkl_printf("ps5: blkprobe L0-b: finstall rc=%d fd=%u f_count=%u (expect before+1)\n", rc2, fdn, rd32(fp, ps5_fw(PS5_FW_PS5_OFF_FILE_F_COUNT)));
            if (rc2 == 0) {
                rc2 = lki->kern_close(td, (int)fdn);
                lkl_printf("ps5: blkprobe L0-b: kern_close(second fd %u) rc=%d f_count=%u (expect before)\n", fdn, rc2, rd32(fp, ps5_fw(PS5_FW_PS5_OFF_FILE_F_COUNT)));
            }
            (void)lki->fdrop(fp, td);
        }
        if (rc2 != 0)
            return fail(PS5_BLKPROBE_FINSTALL, 1, (lkl_u32)rc2);
    }
    rc = lki->kern_close(td, (int)fd0);
    lkl_printf("ps5: blkprobe L0-b: kern_close(fd %ld) rc=%d (22 = the fd 0..2 gate refused, R2)\n", fd0, rc);
    if (rc != 0)
        return fail(PS5_BLKPROBE_CLOSE, 1, (lkl_u32)rc);
    return PS5_BLKPROBE_OK;
}

static void runner(void *arg)
{
    (void)arg;
    bp.result = body(curthread());
    __atomic_store_n(&bp.done, 1, __ATOMIC_SEQ_CST);
    lkl_host_wake(&bp.done);
}

ps5_u32 ps5_blkprobe(void *td)
{
    lkl_thread_t t;
    lkl_u32 waited;

    (void)td;
    bp.done = bp.result = 0;
    if (!lkl_ld32(&lkl_keep.host_up) || lkl_core_host_ops.thread_create == NULL)
        return fail(PS5_BLKPROBE_NOHOST, 0, 0);
    t = lkl_core_host_ops.thread_create(runner, NULL);
    if (!t)
        return fail(PS5_BLKPROBE_THREAD, 1, 12);
    for (waited = 0; waited < 8000 && !__atomic_load_n(&bp.done, __ATOMIC_SEQ_CST); waited += 50)
        (void)lkl_host_wait_ms(&bp.done, 0, 50);
    if (!__atomic_load_n(&bp.done, __ATOMIC_SEQ_CST))
        return fail(PS5_BLKPROBE_THREAD, 2, 0);
    (void)lkl_core_host_ops.thread_join(t);
    return bp.result;
}
