#ifndef PS5_IFACE_LAYOUT_SYNC_H
#define PS5_IFACE_LAYOUT_SYNC_H

struct ps5_layout_sync_mutex {
    const char *name;
    uint32_t flags, data;
    void *witness;
    volatile uintptr_t word;
};
struct ps5_layout_sync_ops {
    void (*init)(volatile uintptr_t *, const char *, const char *, int);
    void (*lock)(volatile uintptr_t *, int, const char *, int);
    void (*unlock)(volatile uintptr_t *, int, const char *, int);
    void (*destroy)(volatile uintptr_t *);
};
_Static_assert(sizeof(struct ps5_layout_sync_mutex) == 32, "target private mutex");
_Static_assert(offsetof(struct ps5_layout_sync_mutex, word) == 24, "target API word");

static uint64_t ps5_layout_sync_case(const struct ps5_layout_sync_ops *ops,
                                     uintptr_t owner, unsigned offset, int word)
{
    struct iface_checks checks = {0, 0};
    struct ps5_layout_sync_mutex m = {0};
    const char name[] = "iface layout-owned mutex";
    const uint8_t *bytes = (const uint8_t *)&m;
    if (!iface_check(&checks, offset % 8 == 0 && offset <= (word ? 24u : 8u),
                    "surveyed mutex field exceeds the owned live object"))
        return result_from_checks(checks);
    ops->init(&m.word, name, NULL, 0);
    IFACE_SHARED_MUTEX_INIT(&checks,
        (m.flags & ps5_iface_value(PS5_FW_PS5_CONST_LOCK_INITIALIZED)) && m.word == 4 && m.name == name);
    if ((m.flags & ps5_iface_value(PS5_FW_PS5_CONST_LOCK_INITIALIZED)) && m.word == 4 && m.name == name) {
        if (word) {
            iface_check(&checks, *(const volatile uintptr_t *)(bytes + offset) == 4,
                        "typed mutex word is not independently initialized");
            ops->lock(&m.word, 0, __FILE__, __LINE__);
            IFACE_SHARED_MUTEX_OWNED(&checks,
                (*(const volatile uintptr_t *)(bytes + offset) & ~(uintptr_t)7) == owner);
            /* The real lock returned: release through its API even if the
             * surveyed offset or owner assertion above failed. */
            ops->unlock(&m.word, 0, __FILE__, __LINE__);
            IFACE_SHARED_MUTEX_RELEASED(&checks,
                *(const volatile uintptr_t *)(bytes + offset) == 4);
        } else {
            iface_check(&checks, *(const uintptr_t *)(bytes + offset) == (uintptr_t)name,
                        "live lock_object name differs from caller-owned name");
            iface_check(&checks, (*(const uint32_t *)(bytes + offset + 8) & ps5_iface_value(PS5_FW_PS5_CONST_LOCK_INITIALIZED)) != 0,
                        "live lock_object is not initialized");
        }
    }
    if ((m.flags & ps5_iface_value(PS5_FW_PS5_CONST_LOCK_INITIALIZED)) && m.word == 4) {
        ops->destroy(&m.word);
        IFACE_SHARED_MUTEX_DESTROYED(&checks, !(m.flags & ps5_iface_value(PS5_FW_PS5_CONST_LOCK_INITIALIZED)));
        if (word)
            iface_check(&checks, *(const volatile uintptr_t *)(bytes + offset) == 6,
                        "typed mutex word did not observe real destruction");
        else
            iface_check(&checks, !(*(const uint32_t *)(bytes + offset + 8) & ps5_iface_value(PS5_FW_PS5_CONST_LOCK_INITIALIZED)),
                        "typed lock_object retained initialized flag");
    }
    return result_from_checks(checks);
}

static uint64_t ps5_iface_layout_sync(unsigned index, void *td,
                                     const uint64_t uap[6])
{
    uintptr_t current;
    unsigned offset;
    int word;
    if (index == PS5_CASE_KABI_OFFSET_MTX_LOCK_OBJECT_INDEX) {
        word = 0; offset = PS5_CASE_KABI_OFFSET_MTX_LOCK_OBJECT_FIELD_OFFSET;
    } else if (index == PS5_CASE_KABI_OFFSET_MTX_MTX_LOCK_INDEX) {
        word = 1; offset = PS5_CASE_KABI_OFFSET_MTX_MTX_LOCK_FIELD_OFFSET;
    } else {
        return IFACE_WORD(IFACE_STATUS_NOT_IMPLEMENTED, 0, 1);
    }
    if (!uap || !td || ((uintptr_t)td & 7) || ((uintptr_t)td >> 48) != 0xffff ||
        !uap[1] || (uap[1] & 0xfff) || (uap[1] >> 48) != 0xffff ||
        uap[1] > UINT64_MAX - ps5_iface_value(PS5_FW_PS5_CONST_KERNEL_TEXT_BYTES))
        return IFACE_WORD(IFACE_STATUS_FAIL, 1, 1);
    __asm__ volatile("movq %%gs:0, %0" : "=r"(current));
    if (current != (uintptr_t)td)
        return IFACE_WORD(IFACE_STATUS_FAIL, 1, 1);
    if (*(const volatile uint32_t *)((const uint8_t *)td +
            PS5_BINDING_INLINE_STRUCT_THREAD_TD_CRITNEST_FIELD_OFFSET) != 0)
        return IFACE_WORD(IFACE_STATUS_FAIL, 1, 1);
    /* Supporting typed records kimports.mtx_init/mtx_lock_flags_/
     * mtx_unlock_flags_/mtx_destroy_; no callback or native struct cast. */
    const struct ps5_layout_sync_ops ops = {
        (void (*)(volatile uintptr_t *, const char *, const char *, int))
            (uintptr_t)(uap[1] + PS5_BINDING_KIMPORTS_MTX_INIT_TEXT_OFFSET),
        (void (*)(volatile uintptr_t *, int, const char *, int))
            (uintptr_t)(uap[1] + PS5_BINDING_KIMPORTS_MTX_LOCK_FLAGS_TEXT_OFFSET),
        (void (*)(volatile uintptr_t *, int, const char *, int))
            (uintptr_t)(uap[1] + PS5_BINDING_KIMPORTS_MTX_UNLOCK_FLAGS_TEXT_OFFSET),
        (void (*)(volatile uintptr_t *))(uintptr_t)
            (uap[1] + PS5_BINDING_KIMPORTS_MTX_DESTROY_TEXT_OFFSET)
    };
    return ps5_layout_sync_case(&ops, (uintptr_t)td, offset, word);
}

#endif
