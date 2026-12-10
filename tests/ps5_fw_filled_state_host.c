/* Reproduce the current 10.60 ps5_tables_build fill on the host, without modifying core code. */
#define _GNU_SOURCE
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "ps5_tables.h"
#ifdef PS5_FW_BASELINE
#include "ps5_bound_table.h"
#define FW_STATHZ PS5_BOUND_STATHZ
#else
#include "ps5_fw_golden.h"
#define FW_STATHZ ps5_fw(PS5_FW_SYMBOL_STATHZ)
#endif
#include "ps5_cfi_route.h"
#include "ps5_adapt.h"
#include "ps5_ad_wait.h"
#include "ps5_ad_fdnet.h"
#include "ps5_ad_bridgenet.h"
#include "ps5_ad_shmkq.h"
#include "ps5_ad_shmmap.h"
#include "ps5_ad_fpu.h"
#include "ps5_ad_gdt.h"
#include "ps5_ad_ldt.h"
#include "ps5_ad_thread1.h"
#include "ps5_ad_thread2.h"
#include "ps5_mm_adapt.h"
/* Inclusion exposes ps5_tables.c's three private raw bindings to this fixture
 * without changing a core source or production export. The build omits its .o. */
#include "../core/target/ps5/ps5_tables.c"
/* ps5_adapt.c has no getter; include its single translation unit to observe
 * the seven actually bound entries, without changing production sources. */
#include "../core/target/ps5/ps5_adapt.c"
#define raw signal_raw
#define stats signal_stats
#define curthread signal_curthread
#include "../core/target/ps5/ps5_ad_signal.c"
#undef curthread
#undef stats
#undef raw

#define BASELINE_COMMIT "62bc541a997d7ccd7a31bf27dc291d261209c683"
#define TEXT_BASE UINT64_C(0xffffffff9bc50000)
/* Linux userspace cannot map 0xffffffff9bc50000. Run at the existing shim's
 * mappable base and translate only kernel-address imports into canonical 10.60 VAs. */
#define HOST_TEXT_BASE UINT64_C(0x10000000)
/* The runner supplies nm's symbol map for THIS executable; unlike absolute
 * blob addresses, symbol identity survives recompilation and code movement. */
struct host_symbol { uint64_t address, size; char name[128]; };
static struct host_symbol host_symbols[4096];
static size_t host_symbol_count;
static void read_symbols(void)
{
    const char *path = getenv("PS5_FW_SYMBOL_MAP");
    FILE *f;
    char line[256], type;
    unsigned long long address, size;
    if (!path || !(f = fopen(path, "r"))) { fputs("missing host symbol map\n", stderr); exit(1); }
    while (fgets(line, sizeof(line), f)) {
        struct host_symbol *s;
        if (host_symbol_count == sizeof(host_symbols)/sizeof(host_symbols[0])) { fputs("symbol map full\n", stderr); exit(1); }
        s = &host_symbols[host_symbol_count];
        if (sscanf(line, "%llx %llx %c %127s", &address, &size, &type, s->name) != 4 || !size)
            continue;
        if (type != 't' && type != 'T' && type != 'd' && type != 'D' &&
            type != 'b' && type != 'B' && type != 'r' && type != 'R')
            continue;
        s->address = address;
        s->size = size;
        host_symbol_count++;
    }
    fclose(f);
}
static const struct host_symbol *host_symbol_for(uint64_t n)
{
    const struct host_symbol *found = NULL;
    for (size_t i = 0; i < host_symbol_count; i++) {
        const struct host_symbol *s = &host_symbols[i];
        if (n >= s->address && n - s->address < s->size &&
            (!found || s->address > found->address))
            found = s;
    }
    return found;
}
static unsigned emitted;
static void item(const char *name, uint64_t n)
{
    printf("%s\"%s\":\"0x%" PRIx64 "\"", emitted++ ? "," : "", name, n);
}
static void import_item(const char *name, uint64_t n)
{
    const struct host_symbol *s;
    if (n >= HOST_TEXT_BASE && n < HOST_TEXT_BASE + UINT64_C(0x4000000))
        n = TEXT_BASE + (n - HOST_TEXT_BASE);
    s = host_symbol_for(n);
    if (s) {
        printf("%s\"%s\":\"sym:%s+0x%" PRIx64 "\"",
               emitted++ ? "," : "", name, s->name, n - s->address);
    } else {
        if (n >= UINT64_C(0x400000) && n < HOST_TEXT_BASE) {
            fprintf(stderr, "unmapped in-blob pointer %s=%#" PRIx64 "\n", name, n);
            exit(1);
        }
        item(name, n);
    }
}
static void raw_item(const char *group, const char *field, uint64_t n)
{
    char key[96];
    snprintf(key, sizeof(key), "%s.%s", group, field);
    import_item(key, n);
}
#ifndef PS5_FW_BASELINE
/* Build a live sopoll body from the same instruction-byte grammar as the
 * discovery recipes.  Flip each captured displacement independently: any
 * one disagreement must disable both upcall directions without touching a
 * native socket at the wrong offset. */
static void test_sopoll_layout(const struct lkl_kabi *abi)
{
    const struct {
        const char *pattern;
        ps5_u32 value[4];
        unsigned n;
    } cases[] = {
        { SOPOLL_ERROR, { abi->socket_so_error }, 1 },
        { SOPOLL_RECEIVE, { abi->socket_so_rcv + abi->sockbuf_sb_acc,
                            abi->socket_so_rcv + abi->sockbuf_sb_lowat }, 2 },
        { SOPOLL_SEND, { abi->socket_so_snd + abi->sockbuf_sb_hiwat,
                         abi->socket_so_snd + abi->sockbuf_sb_mbmax,
                         abi->socket_so_snd + abi->sockbuf_sb_ccc,
                         abi->socket_so_snd + abi->sockbuf_sb_mbcnt }, 4 },
        { SOPOLL_LOWAT, { abi->socket_so_snd + abi->sockbuf_sb_lowat }, 1 },
        { SOPOLL_OOB, { abi->socket_so_oobmark,
                        abi->socket_so_rcv + abi->sockbuf_sb_state }, 2 }
    };
    ps5_u8 code[512] = { 0 };
    struct ready_sig sig[sizeof(cases) / sizeof(cases[0])];
    struct lkl_kabi verify;

    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        unsigned at = 16 + 64 * i;

        if (!ready_sig_compile(cases[i].pattern, &sig[i]) ||
            sig[i].fields != cases[i].n || sig[i].length > 64) {
            fputs("sopoll fixture pattern invalid\n", stderr);
            exit(1);
        }
        for (unsigned byte = 0; byte < sig[i].length; byte++)
            code[at + byte] = sig[i].bytes[byte];
        for (unsigned field = 0; field < cases[i].n; field++) {
            unsigned cap = at + sig[i].at[field];
            ps5_u32 value = cases[i].value[field];

            for (unsigned byte = 0; byte < sig[i].width[field]; byte++)
                code[cap + byte] = (ps5_u8)(value >> (byte * 8));
        }
    }
    verify = *abi;
    if (!ps5_tables_verify_ready_layout(&verify, code, sizeof(code)) ||
        verify.sockbuf_sb_lowat != abi->sockbuf_sb_lowat) {
        fputs("matching sopoll layout rejected\n", stderr);
        exit(1);
    }
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
        for (unsigned field = 0; field < cases[i].n; field++) {
            unsigned cap = 16 + 64 * i + sig[i].at[field];

            code[cap] ^= 1;
            verify = *abi;
            if (ps5_tables_verify_ready_layout(&verify, code, sizeof(code)) ||
                verify.sockbuf_sb_lowat != LKL_KABI_ABSENT) {
                fprintf(stderr, "mismatched sopoll field %u/%u accepted\n", i, field);
                exit(1);
            }
            code[cap] ^= 1;
        }
    verify = *abi;
    code[16] ^= 1;  /* a missing signature must also disable fast readiness */
    if (ps5_tables_verify_ready_layout(&verify, code, sizeof(code)) ||
        verify.sockbuf_sb_lowat != LKL_KABI_ABSENT) {
        fputs("missing sopoll signature accepted\n", stderr);
        exit(1);
    }
    verify = *abi;
    if (ps5_tables_verify_ready_layout(&verify, (const ps5_u8 *)1, 0) ||
        verify.sockbuf_sb_lowat != LKL_KABI_ABSENT) {
        fputs("unmapped sopoll body was read\n", stderr);
        exit(1);
    }
}
#endif

int main(void)
{
    const struct ps5_bases b = { HOST_TEXT_BASE, HOST_TEXT_BASE };
    read_symbols();
#ifndef PS5_FW_BASELINE
    if (ps5_fw_bind_golden()) { fputs("golden firmware table bind failed\n", stderr); return 1; }
    ps5_cfi_bind_specs();
#endif
    struct lkl_kimports imp;
    struct lkl_kabi abi;
    struct ps5_table_stats stats;
    uint8_t *page = mmap((void *)(uintptr_t)(HOST_TEXT_BASE + (FW_STATHZ & ~0xfffull)), 0x1000,
                         PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    uint8_t *ldt = mmap((void *)(uintptr_t)(HOST_TEXT_BASE + 0x1aa2000), 0x1000,
                        PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (page == MAP_FAILED || ldt == MAP_FAILED) { perror("mmap fake kernel globals"); return 1; }
    *(int *)(page + (FW_STATHZ & 0xfff)) = 1000;
    *(int *)(ldt + 0x18) = 1024;
    ps5_tables_build(&b, &imp, &abi, &stats);
#ifndef PS5_FW_BASELINE
    test_sopoll_layout(&abi);
#endif
    printf("{\"baseline_commit\":\"%s\",\"text_base\":\"0x%" PRIx64 "\",\"data_base\":\"0x%" PRIx64 "\",\"host_text_base\":\"0x%" PRIx64 "\",", BASELINE_COMMIT, TEXT_BASE, TEXT_BASE, HOST_TEXT_BASE);
    printf("\"kimports\":{");emitted=0;
    item("magic", imp.magic);item("version", imp.version);item("size", imp.size);
    item("target_major", imp.target_major);item("reserved0", imp.reserved0);
#define IMP(f) do { uint64_t n; memcpy(&n, &imp.f, sizeof(n)); import_item(#f, n); } while (0);
    LKL_KIMPORTS_REQUIRED(IMP)
    LKL_KIMPORTS_OPTIONAL(IMP)
#undef IMP
    for (unsigned j=0;j<4;j++) { char key[32];snprintf(key,sizeof(key),"reserved[%u]",j);import_item(key,imp.reserved[j]); }
    for (unsigned j=0;j<2;j++) { char key[32];snprintf(key,sizeof(key),"earlier_reserved[%u]",j);item(key,imp.earlier_reserved[j]); }
    printf("},\"kabi\":{");emitted=0;
    item("magic",abi.magic);item("version",abi.version);item("size",abi.size);
    item("target_major",abi.target_major);item("target_flags",abi.target_flags);
#define OFF(s,f) item(#s "_" #f,abi.s##_##f);
    LKL_KABI_OFFSETS(OFF)
    LKL_KABI_OPTIONAL_OFFSETS(OFF)
#undef OFF
#define SZ(s) item("sizeof_" #s,abi.sizeof_##s);
    LKL_KABI_SIZES(SZ)
#undef SZ
#define CN(c) item("k_" #c,abi.k_##c);
    LKL_KABI_CONSTS(CN)
#undef CN
    item("capabilities",abi.capabilities);
    for (unsigned j=0;j<15;j++) { char key[32];snprintf(key,sizeof(key),"reserved[%u]",j);item(key,abi.reserved[j]); }
    printf("},\"stats\":{");emitted=0;
    item("raw",stats.raw);item("adapted",stats.adapted);item("refused",stats.refused);
    item("optional_bound",stats.optional_bound);item("optional_null",stats.optional_null);
    printf("},\"routes\":{");
    for(unsigned i=0;i<PS5_ROUTE_COUNT;i++) {
        const struct ps5_cfi_route_spec *r=&ps5_cfi_route_specs[i];
        printf("%s\"%u\":{\"table\":\"0x%" PRIx64 "\",\"entries\":\"0x%" PRIx64
               "\",\"thunk\":\"0x%" PRIx64 "\",\"landing\":\"0x%" PRIx64 "\"}",
               i ? "," : "",i,r->table_base,r->table_entries,r->thunk_offset,r->landing_offset);
    }
    printf("},\"adapter_raw_observed\":{"); emitted=0;
    raw_item("tables","raw_kmem_malloc",raw_kmem_malloc);
    raw_item("tables","raw_free",raw_free);
    raw_item("tables","addr_m_soname",addr_m_soname);
    raw_item("adapt","alloc_contig",(uint64_t)(uintptr_t)raw.alloc_contig);
    raw_item("adapt","unwire",(uint64_t)(uintptr_t)raw.unwire);
    raw_item("adapt","page_free",(uint64_t)(uintptr_t)raw.page_free);
    raw_item("adapt","page_zero",(uint64_t)(uintptr_t)raw.page_zero);
    raw_item("adapt","qenter",(uint64_t)(uintptr_t)raw.qenter);
    raw_item("adapt","qremove",(uint64_t)(uintptr_t)raw.qremove);
    raw_item("adapt","sleep_",(uint64_t)(uintptr_t)raw.sleep_);
    raw_item("signal","tdsignal",(uint64_t)(uintptr_t)signal_raw.tdsignal);
    raw_item("signal","sigaction",(uint64_t)(uintptr_t)signal_raw.sigaction);
    {
        const struct ps5_ad_wait_raw *r=ps5_ad_wait_raw_get();
#define R(f) raw_item("wait",#f,(uint64_t)(uintptr_t)r->f);
        R(kern_wait6) R(vm_map_remove)
#undef R
    }
    {
        struct ps5_fdnet_raw r; ps5_ad_fdnet_raw_get(&r);
#define R(f) raw_item("fdnet",#f,(uint64_t)(uintptr_t)r.f);
        R(fget) R(fdrop) R(openat) R(fsync) R(socket_body) R(listen_body)
        R(accept4) R(getsock) R(soshutdown) R(sosend) R(sosetopt) R(sogetopt)
        R(m_freem) R(soupcall_clear) R(mtx_lock) R(mtx_unlock) R(tdsignal) R(upcall_lo)
        R(upcall_n) R(uio_sysspace)
#undef R
    }
    {
        struct ps5_bridgenet_raw r; ps5_ad_bridgenet_raw_get(&r);
#define R(f) raw_item("bridgenet",#f,(uint64_t)(uintptr_t)r.f);
        R(fget) R(fdrop_last) R(dofileread) R(dofilewrite) R(socreate)
        R(soclose) R(soconnect2) R(falloc) R(fdclose) R(finit)
        R(unp_peercred) R(kern_ioctl) R(kern_close) R(m_get2) R(socketops)
#undef R
    }
    {
        struct ps5_shmkq_raw r; ps5_ad_shmkq_raw_get(&r);
#define R(f) raw_item("shmkq",#f,(uint64_t)(uintptr_t)r.f);
        R(ftruncate) R(shm_open_body) R(kqueue_body) R(kqueue_register)
        R(kqueue_scan) R(fget) R(fdrop) R(close) R(mtx_lock) R(mtx_unlock)
        R(wakeup) R(kevent_copyout) R(thunk_lo) R(thunk_n) R(pad)
#undef R
    }
    {
        struct ps5_shmmap_raw r; ps5_ad_shmmap_raw_get(&r);
#define R(f) raw_item("shmmap",#f,(uint64_t)(uintptr_t)r.f);
        R(rw_wlock) R(rw_wunlock) R(mtx_lock) R(mtx_unlock) R(page_lookup)
        R(page_grab) R(page_wire) R(page_unwire) R(page_free) R(page_xunbusy)
        R(page_zero_invalid) R(pager_getpages) R(kva_alloc) R(kva_free)
        R(qenter) R(qremove) R(pmap_kextract) R(pager_ops) R(page_locks)
        R(cfi_haspage_lo) R(cfi_unswapped_lo) R(cfi_haspage_n) R(cfi_unswapped_n)
#undef R
    }
    {
        const struct ps5_ad_fpu_raw *r=ps5_ad_fpu_raw_get();
#define R(f) raw_item("fpu",#f,(uint64_t)(uintptr_t)r->f);
        R(fpugetregs) R(fpusetregs) R(user_save_td) R(critical_enter)
        R(critical_exit) R(env_mxcsr) R(xsave_enabled) R(xcr0_mask)
        R(mxcsr_mask) R(save_cap)
#undef R
    }
    {
        const struct ps5_gdt_raw *r=ps5_ad_gdt_raw_get();
#define R(f) raw_item("gdt",#f,(uint64_t)(uintptr_t)r->f);
        R(update_fsbase) R(update_gsbase)
#undef R
    }
    {
        const struct ps5_ldt_raw *r=ps5_ad_ldt_raw_get();
#define R(f) raw_item("ldt",#f,(uint64_t)(uintptr_t)r->f);
        R(alloc) R(store) R(mtx_lock) R(mtx_unlock) R(dt_lock) R(max_ldt)
#undef R
    }
    {
        const struct ps5_thread1_raw *r=ps5_ad_thread1_raw_get();
#define R(f) raw_item("thread1",#f,(uint64_t)(uintptr_t)r->f);
        R(thread_alloc) R(thread_alloc_charged) R(thread_free) R(thread_link)
        R(thread_cow_get) R(thread_lock_flags) R(max_threads_per_proc)
#undef R
    }
    {
        struct ps5_ad_thread2_raw r; ps5_ad_thread2_get_raw(&r);
#define R(f) raw_item("thread2",#f,(uint64_t)(uintptr_t)r.f);
        R(cpu_copy_thread) R(thread_single) R(proc_set_cred)
        R(crhold) R(crfree) R(mtx_lock) R(mtx_unlock) R(ext_state_size)
#undef R
    }
    {
        const struct ps5_mm_raw *r=ps5_mm_raw_get();
#define R(f) raw_item("mm",#f,(uint64_t)(uintptr_t)r->f);
        R(pmap_enter) R(pmap_remove) R(invalidate_4k) R(invalidate_page)
        R(invalidate_range) R(mtx_lock) R(mtx_unlock) R(dmap)
        R(pmap_map_pa) R(kernel_pmap) R(invalidate_cache) R(read_user)
#undef R
    }
    printf("},\"adapter_private_unreachable\":["
           "\"ps5_pri raw bindings\",\"ps5_ram raw bindings\"]}\n");
    return 0;
}
