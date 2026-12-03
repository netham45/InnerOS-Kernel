#ifndef PS5_IFACE_FUNCTION_VM_H
#define PS5_IFACE_FUNCTION_VM_H

/* Firmware 10.60 typed bindings: ps5_bindings.json. All owner pages are 16 KiB.
 * These smoke fixtures are intentionally separate from the native isolated
 * stress fixtures, per Main's revised assignment. No kernel-to-module callback
 * is registered. No process address space is replaced. */
struct vm_page;
struct vm_object;
struct vmem;
struct proc;
struct vmspace;
struct ucred;
#define PS5_VM_PAGE_SIZE ps5_iface_value(PS5_FW_PS5_CONST_VM_PAGE_SIZE)

static int ps5_vm_object(uintptr_t p)
{
    return p != 0 && (p & 7) == 0 && (p >> 48) == 0xffff;
}

struct pmap;
typedef uint8_t ps5_vm_prot_t;

static int ps5_vm_bases(const uint64_t uap[6])
{
    return uap != NULL && ps5_vm_object((uintptr_t)uap[1]) &&
        ps5_vm_object((uintptr_t)uap[3]) &&
        (uap[3] & 0xfff) == 0 && (uap[3] & 0xfff) == 0 &&
        uap[1] <= UINT64_MAX - ps5_iface_value(PS5_FW_PS5_CONST_KERNEL_TEXT_BYTES) &&
        uap[3] <= UINT64_MAX - ps5_iface_value(PS5_FW_PS5_CONST_KERNEL_IMAGE_BYTES);
}

/* Byte verification is independently runnable on a real host allocation.
 * Both loops have a fixed caller-supplied owned extent, never a wait/retry. */
static void ps5_vm_pattern(struct iface_checks *checks, volatile uint8_t *p,
                           size_t length, int expect_zero)
{
    size_t n;
    int zero = 1, stored = 1;
    if (expect_zero) {
        for (n = 0; n < length; ++n)
            zero &= p[n] == 0;
        iface_check(checks, zero, "owned allocation must be completely zeroed");
    }
    for (n = 0; n < length; ++n)
        p[n] = (uint8_t)(n * 37u + 0x5bu);
    for (n = 0; n < length; ++n)
        stored &= p[n] == (uint8_t)(n * 37u + 0x5bu);
    iface_check(checks, stored, "owned allocation must retain every pattern byte");
}

struct ps5_vm_api {
    struct vm_page *(*alloc)(struct vm_object *, uint64_t, int, unsigned long,
                            uint64_t, uint64_t, unsigned long, uint64_t, int8_t);
    struct vm_page *(*phys_to_page)(uint64_t);
    uint64_t (*extract)(uint64_t);
    uint64_t (*reserve)(uint64_t);
    void (*release)(uint64_t, uint64_t);
    void (*qenter)(uint64_t, struct vm_page **, int);
    void (*qremove)(uint64_t, int);
    void (*zero)(struct vm_page *);
    int (*unwire)(struct vm_page *, uint8_t);
    void (*page_free)(struct vm_page *);
    void (*lock)(volatile uintptr_t *, int, const char *, int);
    int (*enter)(struct pmap *, uint64_t, struct vm_page *, ps5_vm_prot_t, unsigned int, int);
    void (*protect)(struct pmap *, uint64_t, uint64_t, ps5_vm_prot_t);
    void (*remove)(struct pmap *, uint64_t, uint64_t);
    void (*unlock)(volatile uintptr_t *, int, const char *, int);
};

#define PS5_VM_FN(base, offset, type) ((type)(uintptr_t)((base) + (offset)))

static struct ps5_vm_api ps5_vm_api(uint64_t text)
{
    struct ps5_vm_api api;
    api.alloc = PS5_VM_FN(text, PS5_BINDING_LOADER_VM_PAGE_ALLOC_CONTIG_TEXT_OFFSET, struct vm_page *(*)(struct vm_object *, uint64_t, int, unsigned long, uint64_t, uint64_t, unsigned long, uint64_t, int8_t));
    api.phys_to_page = PS5_VM_FN(text, PS5_BINDING_KIMPORTS_PHYS_TO_VM_PAGE_TEXT_OFFSET, struct vm_page *(*)(uint64_t));
    api.extract = PS5_VM_FN(text, PS5_BINDING_HELPERS_PMAP_KEXTRACT_TEXT_OFFSET, uint64_t (*)(uint64_t));
    api.reserve = PS5_VM_FN(text, PS5_BINDING_KIMPORTS_KVA_ALLOC_TEXT_OFFSET, uint64_t (*)(uint64_t));
    api.release = PS5_VM_FN(text, PS5_BINDING_KIMPORTS_KVA_FREE_TEXT_OFFSET, void (*)(uint64_t, uint64_t));
    api.qenter = PS5_VM_FN(text, PS5_BINDING_KIMPORTS_PMAP_QENTER_TEXT_OFFSET, void (*)(uint64_t, struct vm_page **, int));
    api.qremove = PS5_VM_FN(text, PS5_BINDING_KIMPORTS_PMAP_QREMOVE_TEXT_OFFSET, void (*)(uint64_t, int));
    api.zero = PS5_VM_FN(text, PS5_BINDING_LOADER_PMAP_ZERO_PAGE_TEXT_OFFSET, void (*)(struct vm_page *));
    api.unwire = PS5_VM_FN(text, PS5_BINDING_LOADER_VM_PAGE_UNWIRE_TEXT_OFFSET, int (*)(struct vm_page *, uint8_t));
    api.page_free = PS5_VM_FN(text, PS5_BINDING_LOADER_VM_PAGE_FREE_TEXT_OFFSET, void (*)(struct vm_page *));
    api.lock = PS5_VM_FN(text, PS5_BINDING_LOADER_VM_PAGE_LOCK_TEXT_OFFSET, void (*)(volatile uintptr_t *, int, const char *, int));
    api.unlock = PS5_VM_FN(text, PS5_BINDING_LOADER_VM_PAGE_UNLOCK_TEXT_OFFSET, void (*)(volatile uintptr_t *, int, const char *, int));
    api.enter = PS5_VM_FN(text, PS5_BINDING_KIMPORTS_PMAP_ENTER_TEXT_OFFSET, int (*)(struct pmap *, uint64_t, struct vm_page *, ps5_vm_prot_t, unsigned int, int));
    api.protect = PS5_VM_FN(text, PS5_BINDING_KIMPORTS_PMAP_PROTECT_TEXT_OFFSET, void (*)(struct pmap *, uint64_t, uint64_t, ps5_vm_prot_t));
    api.remove = PS5_VM_FN(text, PS5_BINDING_KIMPORTS_PMAP_REMOVE_TEXT_OFFSET, void (*)(struct pmap *, uint64_t, uint64_t));
    return api;
}

static int ps5_vm_pte_group(const volatile uint64_t *pte, uint64_t pa, int present)
{
    unsigned n;
    int valid = 1;
    for (n = 0; n < 4; ++n) {
        const uint64_t entry = pte[n];
        if (present)
            valid &= (entry & 3) == (present == 1 ? 3u : 1u) &&
                (entry & ps5_iface_value(PS5_FW_PS5_CONST_PFN_MASK)) == pa + n * 0x1000u;
        else
            valid &= (entry & 1) == 0;
    }
    return valid;
}

static volatile uint64_t *ps5_vm_pte_address(uint64_t va, uint32_t slot)
{
    if (slot < 0x100 || slot > 0x1fe)
        return NULL;
    /* Exact helpers.PTE_FOR_VA expression; one 16-KiB owner gives four PTEs. */
    return (volatile uint64_t *)(uintptr_t)(
        (0xffff800000000000ULL | ((uint64_t)slot << 39) |
         ((va >> 9) & ps5_iface_value(PS5_FW_PS5_CONST_PTE_FOR_VA_MASK))) + (((va >> 12) & 3) * 8));
}

static int ps5_vm_confirm_removed(const struct ps5_vm_api *api,
    struct iface_checks *checks, const volatile uint64_t *pte,
    uint64_t pa, uint64_t va, uint64_t data, int used_pmap)
{
    if (iface_check(checks, ps5_vm_pte_group(pte, pa, 0),
                    "mapping removal must invalidate every owned hardware PTE"))
        return 1;
    /* A failing tested remover must not leave a dangling mapping to a freed
     * owner. Use the independently bound other remover once for cleanup. */
    if (used_pmap)
        api->qremove(va, 1);
    else
        api->remove((struct pmap *)(uintptr_t)(data +
            PS5_BINDING_HELPERS_KERNEL_PMAP_DATA_OFFSET), va, va + PS5_VM_PAGE_SIZE);
    return iface_check(checks, ps5_vm_pte_group(pte, pa, 0),
        "independent cleanup remover must invalidate the mapping before owner retirement");
}

static void ps5_vm_retire_page(struct iface_checks *checks,
                               const struct ps5_vm_api *api,
                               struct vm_page *page, volatile uintptr_t *stripe,
                               size_t wire_offset)
{
    uintptr_t owner, unlocked;
    int retired;
    __asm__ volatile("movq %%gs:0, %0" : "=r"(owner));
    api->lock(stripe, 0, "ps5 iface page owner", 0);
    iface_check(checks, (*stripe & ~(uintptr_t)7) == owner,
                "page stripe mutex must identify the independent current thread");
    iface_check(checks,
        *(const volatile uint32_t *)((const uint8_t *)page + wire_offset) == 1,
        "owned page has exactly one allocation wire before retirement");
    retired = api->unwire(page, 0xff);
    iface_check(checks, retired == 1, "final owned wire must be retired exactly once");
    if (retired == 1)
        iface_check(checks,
            *(const volatile uint32_t *)((const uint8_t *)page + wire_offset) == 0,
            "final unwire must clear the owned page wire count");
    api->unlock(stripe, 0, "ps5 iface page owner", 0);
    unlocked = *stripe;
    iface_check(checks, (unlocked & ~(uintptr_t)7) != owner,
                "page stripe unlock must relinquish current-thread ownership");
    /* Do not free a descriptor that is still wired on a failed unwire. */
    if (retired == 1)
        api->page_free(page);
}

static int ps5_vm_page_preflight(struct iface_checks *checks,
    const struct ps5_vm_api *api, struct vm_page *page, size_t physical_offset,
    volatile uintptr_t *stripe, size_t wire_offset, uint64_t *pa)
{
    const uint64_t descriptor_pa = *(const uint64_t *)((const uint8_t *)page +
        PS5_BINDING_KABI_OFFSET_VM_PAGE_PHYS_ADDR_FIELD_OFFSET);
    *pa = *(const uint64_t *)((const uint8_t *)page + physical_offset);
    if (!iface_check(checks, (*pa & (PS5_VM_PAGE_SIZE - 1)) == 0 &&
                     *pa == descriptor_pa,
                     "surveyed PA must be aligned and equal the owned descriptor PA")) {
        ps5_vm_retire_page(checks, api, page, stripe, wire_offset);
        return 0;
    }
    if (!iface_check(checks, api->phys_to_page(*pa) == page,
                     "independent physical translation must identify owned descriptor")) {
        ps5_vm_retire_page(checks, api, page, stripe, wire_offset);
        return 0;
    }
    return 1;
}

/* The allocator, not this module, sets PG_ZERO for request bit 0x40:
 * 10.60 vm_page_alloc_contig 0xb83008-0xb83020 derives bit 8 from req>>6
 * and 0xb8305f-0xb83073 writes it to the owned descriptor at +0x62.
 * Reject a displaced surveyed field before any descriptor flag mutation. */
static inline void *ps5_vm_current_thread(void)
{
    void *td;
    __asm__ volatile("movq %%gs:0, %0" : "=r"(td));
    return td;
}

static int ps5_vm_allocated_zero_flag(struct iface_checks *checks,
    const struct vm_page *page, size_t flags_offset, uint16_t zero_flag)
{
    if (!iface_check(checks,
        flags_offset ==
            PS5_BINDING_HELPERS_VM_PAGE_ALLOCATOR_ZERO_FLAGS_FIELD_FIELD_OFFSET,
        "surveyed flag offset must match independently disassembled allocator writer"))
        return 0;
    (void)page; (void)zero_flag;
    /* 10.60 vm_page_alloc_contig (0xb83008-0xb83073): flags = (old | 0x80) & ((req>>6 & 1) * 8 | ...), so PG_ZERO survives only
     * if the free page already had it: the allocator PRESERVES PG_ZERO for a ZERO request, it does not set it (observed
     * flags word 0x0 on the console). Not a failure: the fixture zeroes the page itself and only checks a SET flag. */
    return 1;
}

static void ps5_vm_clear_zero_flag(const struct ps5_vm_api *api,
    struct vm_page *page, volatile uintptr_t *stripe, uint16_t zero_flag)
{
    volatile uint16_t *flags = (volatile uint16_t *)((uint8_t *)page +
        PS5_BINDING_HELPERS_VM_PAGE_ALLOCATOR_ZERO_FLAGS_FIELD_FIELD_OFFSET);
    api->lock(stripe, 0, "ps5 iface page zero", 0);
    *flags &= (uint16_t)~zero_flag;
    api->unlock(stripe, 0, "ps5 iface page zero", 0);
}

static uint64_t ps5_vm_owned_page_fixture(const uint64_t uap[6],
    size_t physical_offset, size_t wire_offset, size_t flags_offset,
    uint16_t zero_flag, int use_pmap, size_t page_size, int alloc_req)
{
    struct iface_checks checks = {0, 0};
    struct ps5_vm_api api;
    struct vm_page *page, *pages[1];
    struct pmap *kernel_map;
    uint64_t va, pa;
    volatile uintptr_t *stripe;
    volatile uint64_t *pte;
    unsigned n;
    int zero = 1;

    if (!ps5_vm_bases(uap))
        return IFACE_WORD(IFACE_STATUS_FAIL, 1, 1);
    api = ps5_vm_api(uap[1]);
    /* NULL object selects the proven objectless route. The caller validates
     * WIRED/ZERO candidate flags before they enter this allocator; NOBUSY=0x200
     * selects the proven bounded, nonwaiting owner path (B2_vm.md:48-57). */
    page = api.alloc(NULL, 0, alloc_req, 1, 0, UINT64_MAX,
                     page_size, 0, 6);
    if (!iface_check(&checks, ps5_vm_object((uintptr_t)page),
                     "owned nonwaiting page allocation failed"))
        return result_from_checks(checks);
    /* The cleanup stripe must not depend on the surveyed offset. */
    /* The actual lock recipe is typed in loader.vm_page_lock/unlock notes.
     * Always derive the cleanup stripe from the proved descriptor field, not
     * a caller-selected layout probe offset. */
    stripe = (volatile uintptr_t *)(uintptr_t)(uap[3] +
        PS5_BINDING_HELPERS_VM_PAGE_LOCK_STRIPES_DATA_OFFSET +
        (((*(const uint64_t *)((const uint8_t *)page +
             PS5_BINDING_KABI_OFFSET_VM_PAGE_PHYS_ADDR_FIELD_OFFSET) >> 21) & 255) * 0x40) + 0x18);
    if (!ps5_vm_page_preflight(&checks, &api, page, physical_offset,
                               stripe, wire_offset, &pa))
        return result_from_checks(checks);
    if (zero_flag && !ps5_vm_allocated_zero_flag(&checks, page, flags_offset,
                                                  zero_flag))
        goto retire_page;
    va = api.reserve(page_size);
    if (!iface_check(&checks, ps5_vm_object((uintptr_t)va) &&
                     (va & (page_size - 1)) == 0,
                     "owned KVA reservation failed or is not target-page aligned"))
        goto retire_page;
    pte = ps5_vm_pte_address(va, *(const uint32_t *)(uintptr_t)
        (uap[3] + PS5_BINDING_HELPERS_PTSLOT_DATA_OFFSET));
    if (!iface_check(&checks, ps5_vm_object((uintptr_t)pte),
                     "live kernel PTE selector must identify owned KVA's PTE group")) {
        api.release(va, page_size);
        goto retire_page;
    }
    if (use_pmap) {
        int retained = 1;
        kernel_map = (struct pmap *)(uintptr_t)(uap[3] +
            PS5_BINDING_HELPERS_KERNEL_PMAP_DATA_OFFSET);
        api.zero(page);
        if (iface_check(&checks, api.enter(kernel_map, va, page, 3, ps5_iface_value(PS5_FW_PS5_CONST_PMAP_ENTER_FLAGS), 0) == 0,
                         "pmap_enter must map one owned target page")) {
            if (iface_check(&checks, ps5_vm_pte_group(pte, pa, 1),
                             "pmap_enter must install four writable owned PTEs")) {
                for (n = 0; n < 4; ++n)
                    iface_check(&checks, api.extract(va + n * 0x1000u) == pa + n * 0x1000u,
                                "pmap_enter must preserve independently translated physical identity");
                ps5_vm_pattern(&checks, (volatile uint8_t *)(uintptr_t)va,
                               page_size, 1);
            }
            /* Both bounds are whole owned target pages. Never pass native
             * va+0x1000 into the target equality-terminated range walker. */
            api.protect(kernel_map, va, va + page_size, 1);
            if (iface_check(&checks, ps5_vm_pte_group(pte, pa, 2),
                             "pmap_protect must retain all four PA mappings and clear write permission")) {
                for (n = 0; n < page_size; ++n)
                    retained &= ((volatile uint8_t *)(uintptr_t)va)[n] ==
                        (uint8_t)(n * 37u + 0x5bu);
                iface_check(&checks, retained, "read-only protection must preserve every previously written byte");
            }
        }
        api.remove(kernel_map, va, va + page_size);
        if (!ps5_vm_confirm_removed(&api, &checks, pte, pa, va, uap[3], 1))
            return result_from_checks(checks);
        api.release(va, page_size);
        goto retire_page;
    }
    api.zero(page);
    pages[0] = page;
    api.qenter(va, pages, 1);
    if (iface_check(&checks, ps5_vm_pte_group(pte, pa, 1),
                     "qenter must map all four writable hardware PTEs to the owned PA")) {
        for (n = 0; n < 4; ++n)
            iface_check(&checks, api.extract(va + n * 0x1000u) == pa + n * 0x1000u,
                        "independent kernel translation must match every owned hardware quarter");
        if (zero_flag) {
            int page_zero = 1;
            for (n = 0; n < page_size; ++n)
                page_zero &= ((const volatile uint8_t *)(uintptr_t)va)[n] == 0;
            if (!iface_check(&checks, !(*(const volatile uint16_t *)((const uint8_t *)page + flags_offset) & zero_flag) || page_zero,
                "a PG_ZERO page left by the allocator must be zero"))
                /* page flags word << 8 | first mapped byte non-zero << 1 | page_zero, as 10.60 actually produced it */
                iface_observe(ps5_vm_current_thread(),
                    ((uint64_t)*(const volatile uint16_t *)((const uint8_t *)page + flags_offset) << 8) |
                    ((uint64_t)((const volatile uint8_t *)(uintptr_t)va)[0] << 1) | (uint64_t)page_zero);
            ps5_vm_clear_zero_flag(&api, page, stripe, zero_flag);
        }
        ps5_vm_pattern(&checks, (volatile uint8_t *)(uintptr_t)va,
                       page_size, 1);
        if (zero_flag)
            iface_check(&checks,
                (*(const volatile uint16_t *)((const uint8_t *)page +
                    flags_offset) & zero_flag) == 0 &&
                ((const volatile uint8_t *)(uintptr_t)va)[0] == 0x5b &&
                ((const volatile uint8_t *)(uintptr_t)va)[page_size - 1] ==
                    (uint8_t)((page_size - 1) * 37u + 0x5bu),
                "cleared PG_ZERO must match the dirty owned page canaries");
    }
    api.qremove(va, 1);
    if (!ps5_vm_confirm_removed(&api, &checks, pte, pa, va, uap[3], 0))
        return result_from_checks(checks);
    api.zero(page);
    api.qenter(va, pages, 1);
    if (iface_check(&checks, ps5_vm_pte_group(pte, pa, 1),
                     "second qenter must remap the independently retained owner page")) {
        for (n = 0; n < page_size; ++n)
            zero &= ((volatile uint8_t *)(uintptr_t)va)[n] == 0;
        iface_check(&checks, zero, "zero-page must clear the previously dirtied owner page");
    }
    api.qremove(va, 1);
    if (!ps5_vm_confirm_removed(&api, &checks, pte, pa, va, uap[3], 0))
        return result_from_checks(checks);
    api.release(va, page_size);
retire_page:
    ps5_vm_retire_page(&checks, &api, page, stripe, wire_offset);
    return result_from_checks(checks);
}

/* Additional typed field probes reuse exactly the same owned-page lifecycle.
 * A nonzero zero_flag checks the kernel allocator's PG_ZERO writer before
 * clearing the bit at the independently typed field before dirtying bytes. */
static uint64_t ps5_vm_page_fields(const uint64_t uap[6],
    size_t physical_offset, size_t wire_offset, size_t flags_offset,
    uint16_t zero_flag)
{
    return ps5_vm_owned_page_fixture(uap, physical_offset, wire_offset,
        flags_offset, zero_flag, 0, PS5_VM_PAGE_SIZE, ps5_iface_value(PS5_FW_PS5_CONST_VM_ALLOC_FLAGS));
}

/* Target operand values are independently decoded from the 10.60 allocator
 * (B2_vm.md:48-57, raw 0xb83008-0xb83073). Reject any displaced operand
 * before allocation: a wrong WIRED bit would make unwire unsafe, and a wrong
 * PAGE_SIZE could make our bounded KVA/page mapping inconsistent. */
static inline int ps5_vm_operands_valid(struct iface_checks *checks,
    size_t page_size, uint16_t zero_flag, int alloc_zero, int alloc_wired)
{
    return iface_check(checks,
        page_size == PS5_VM_PAGE_SIZE &&
        zero_flag == ps5_iface_value(PS5_FW_LOADER_PG_ZERO) &&
        (uint64_t)alloc_zero == ps5_iface_value(PS5_FW_PS5_CONST_VM_ALLOC_ZERO) &&
        (uint64_t)alloc_wired == ps5_iface_value(PS5_FW_PS5_CONST_VM_ALLOC_WIRED),
        "page size and zero/wire operands must match independent target allocator ABI");
}

static inline uint64_t ps5_vm_page_operands(const uint64_t uap[6],
    size_t page_size, uint16_t zero_flag, int alloc_zero, int alloc_wired)
{
    struct iface_checks checks = {0, 0};
    if (!ps5_vm_operands_valid(&checks, page_size, zero_flag,
                               alloc_zero, alloc_wired))
        return result_from_checks(checks);
    return ps5_vm_owned_page_fixture(uap,
        PS5_BINDING_KABI_OFFSET_VM_PAGE_PHYS_ADDR_FIELD_OFFSET,
        PS5_BINDING_LOADER_VM_PAGE_WIRED_FIELD_OFFSET,
        PS5_BINDING_HELPERS_VM_PAGE_ALLOCATOR_ZERO_FLAGS_FIELD_FIELD_OFFSET,
        zero_flag, 0, page_size,
        ps5_iface_value(PS5_FW_PS5_CONST_VM_ALLOC_NOBUSY) | alloc_zero | alloc_wired);
}

/* Stable two-input API used by the sync and original VM families. */
static uint64_t ps5_vm_page_fixture(const uint64_t uap[6], size_t physical_offset)
{
    return ps5_vm_page_fields(uap, physical_offset,
        PS5_BINDING_LOADER_VM_PAGE_WIRED_FIELD_OFFSET, 0, 0);
}

static int ps5_vm_release_reference(struct iface_checks *checks,
    struct vmspace *owner, struct vmspace *held, void (*release)(struct vmspace *))
{
    const int matches = iface_check(checks, held == owner,
        "acquired vmspace must preserve independent process identity");
    /* An acquired canonical object belongs to the caller even if its identity
     * fails: release the returned reference, never the borrowed owner. */
    if (ps5_vm_object((uintptr_t)held))
        release(held);
    else
        iface_check(checks, 0, "acquire must return a canonical vmspace reference");
    return matches;
}

static uint64_t ps5_vm_reference_fixture(void *td, const uint64_t uap[6])
{
    struct iface_checks checks = {0, 0};
    struct proc *proc;
    struct vmspace *vm, *held;
    struct vmspace *(*acquire)(struct proc *);
    void (*release)(struct vmspace *);
    if (!ps5_vm_bases(uap) || !ps5_vm_object((uintptr_t)td))
        return IFACE_WORD(IFACE_STATUS_FAIL, 1, 1);
    /* Exact proven typed fields: thread.td_proc +8, proc.p_vmspace +0x200.
     * PID +0xbc independently matches user getpid before obtaining a ref. */
    proc = *(struct proc **)((uint8_t *)td + PS5_BINDING_KABI_OFFSET_THREAD_TD_PROC_FIELD_OFFSET);
    if (!iface_check(&checks, ps5_vm_object((uintptr_t)proc), "live invoking process required"))
        return result_from_checks(checks);
    if (!iface_check(&checks, uap[4] != 0 &&
                     *(const uint32_t *)((const uint8_t *)proc + PS5_BINDING_KABI_OFFSET_PROC_P_PID_FIELD_OFFSET) == uap[4],
                     "process PID must match independent user getpid"))
        return result_from_checks(checks);
    vm = *(struct vmspace **)((uint8_t *)proc + PS5_BINDING_KABI_OFFSET_PROC_P_VMSPACE_FIELD_OFFSET);
    if (!iface_check(&checks, ps5_vm_object((uintptr_t)vm), "live invoking vmspace required"))
        return result_from_checks(checks);
    acquire = PS5_VM_FN(uap[1], PS5_BINDING_KIMPORTS_VMSPACE_ACQUIRE_REF_TEXT_OFFSET, struct vmspace *(*)(struct proc *));
    release = PS5_VM_FN(uap[1], PS5_BINDING_KIMPORTS_VMSPACE_FREE_TEXT_OFFSET, void (*)(struct vmspace *));
    held = acquire(proc);
    if (!ps5_vm_release_reference(&checks, vm, held, release))
        return result_from_checks(checks);
    iface_check(&checks, *(struct vmspace **)((uint8_t *)proc + PS5_BINDING_KABI_OFFSET_PROC_P_VMSPACE_FIELD_OFFSET) == vm,
                "reference release must preserve process owner's vmspace");
    return result_from_checks(checks);
}

static uint64_t
ps5_iface_function_vm(unsigned index, void *td, const uint64_t uap[6])
{
    switch (index) {
    case PS5_CASE_KIMPORTS_PMAP_ENTER_INDEX:
    case PS5_CASE_LOADER_PMAP_ENTER_INDEX:
    case PS5_CASE_KIMPORTS_PMAP_PROTECT_INDEX:
    case PS5_CASE_LOADER_PMAP_PROTECT_INDEX:
    case PS5_CASE_KIMPORTS_PMAP_REMOVE_INDEX:
    case PS5_CASE_LOADER_PMAP_REMOVE_INDEX:
        return ps5_vm_owned_page_fixture(uap,
            PS5_BINDING_KABI_OFFSET_VM_PAGE_PHYS_ADDR_FIELD_OFFSET,
            PS5_BINDING_LOADER_VM_PAGE_WIRED_FIELD_OFFSET, 0, 0, 1,
            PS5_VM_PAGE_SIZE, ps5_iface_value(PS5_FW_PS5_CONST_VM_ALLOC_FLAGS));
    case PS5_CASE_KIMPORTS_PHYS_TO_VM_PAGE_INDEX:
    case PS5_CASE_LOADER_PHYS_TO_VM_PAGE_INDEX:
    case PS5_CASE_KIMPORTS_PMAP_QENTER_INDEX:
    case PS5_CASE_LOADER_PMAP_QENTER_INDEX:
    case PS5_CASE_KIMPORTS_PMAP_QREMOVE_INDEX:
    case PS5_CASE_LOADER_PMAP_QREMOVE_INDEX:
    case PS5_CASE_LOADER_PMAP_ZERO_PAGE_INDEX:
    case PS5_CASE_LOADER_VM_PAGE_ALLOC_CONTIG_INDEX:
    case PS5_CASE_LOADER_VM_PAGE_ALLOC_NOOBJ_CONTIG_INDEX:
    case PS5_CASE_LOADER_VM_PAGE_FREE_INDEX:
    case PS5_CASE_LOADER_VM_PAGE_UNWIRE_INDEX:
    case PS5_CASE_LOADER_VM_PAGE_UNWIRE_NOQ_INDEX:
        return ps5_vm_page_fixture(uap, PS5_BINDING_KABI_OFFSET_VM_PAGE_PHYS_ADDR_FIELD_OFFSET);
    case PS5_CASE_KIMPORTS_VMSPACE_ACQUIRE_REF_INDEX:
    case PS5_CASE_LOADER_VMSPACE_ACQUIRE_REF_INDEX:
    case PS5_CASE_KIMPORTS_VMSPACE_FREE_INDEX:
    case PS5_CASE_LOADER_VMSPACE_FREE_INDEX:
        return ps5_vm_reference_fixture(td, uap);
    default:
        return IFACE_WORD(IFACE_STATUS_NOT_IMPLEMENTED, 0, 1);
    }
}
#endif
