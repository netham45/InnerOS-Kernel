/*
 * host_log.c - the log ring, lkl_printf, lkl_bug and the print/panic ops.
 *
 * Kernel paths never print (plan 2.4, KNOWN_FACTS STAGEJ3): everything LKL or
 * the core says goes into the persistent ring `lkl_core_log` and is drained by
 * LKL_CTL_LOG_READ.  The ring is wait-free for producers and usable from any
 * context (callout, fault pad, DEAD unwind): no lock, no allocation, no
 * sleeping.
 *
 * Layout: LKL_LOG_ENTRIES fixed 128-byte entries, entry i of lap L holds
 * seq = L*ENTRIES + i + 1 once complete.  A producer reserves idx with one
 * fetch_add, invalidates the slot's seq, writes len+data, then publishes seq
 * (release).  The reader (a single control thread) validates seq before and
 * after copying; an entry that was lapped is counted as lost, and so is a slot whose producer never published it (still unpublished LKL_LOG_STUCK_WINDOW
 * reservations later: the reader skips it instead of waiting for it forever).  Long messages
 * span consecutive reservations; interleaving between concurrent producers
 * is possible and tolerated (LOG_READ users split lines themselves).
 *
 * The cursor handed through LOG_READ is the next entry index.
 */
#include "host_internal.h"

#include "host_log_layout.h"

#define LKL_LOG_STUCK_WINDOW 256u        /* far more than the producers that can be in flight at once (one per thread) */

/* ELF symbol read by the packer (header.log_off/log_size); lives in .bss. */
struct lkl_log_ring lkl_core_log;

void
lkl_host_log_write(const char *s, int len)
{
#if LKL_TARGET_PF
    /* A PF line can span entries; reserve the whole line before publishing
     * the first fragment so an ordinary log writer cannot split it. */
    u64 idx;

    if (len <= 0)
        return;
    idx = __atomic_fetch_add(&lkl_core_log.head,
                             ((u32)len + LKL_LOG_PAYLOAD - 1) / LKL_LOG_PAYLOAD,
                             __ATOMIC_RELAXED);
#endif
    while (len > 0) {
        u32 n = (u32)len > LKL_LOG_PAYLOAD ? LKL_LOG_PAYLOAD : (u32)len;
#if !LKL_TARGET_PF
        u64 idx = __atomic_fetch_add(&lkl_core_log.head, 1, __ATOMIC_RELAXED);
#endif
        struct lkl_log_entry *e = &lkl_core_log.e[idx % LKL_LOG_ENTRIES];
        u32 i;

        __atomic_store_n(&e->seq, 0, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        __atomic_store_n(&e->len, (u16)n, __ATOMIC_RELAXED);
        for (i = 0; i < n; i++)
            __atomic_store_n(&e->data[i], s[i], __ATOMIC_RELAXED);
        __atomic_store_n(&e->seq, idx + 1, __ATOMIC_RELEASE);
        s += n;
        len -= (int)n;
#if LKL_TARGET_PF
        idx++;
#endif
    }
}

#ifdef LKL_HOST_TEST
void
host_test_log_lose_slot(void)           /* tests: a producer that reserved a slot and never publishes it */
{
    (void)__atomic_fetch_add(&lkl_core_log.head, 1, __ATOMIC_RELAXED);
}
#endif

lkl_u32
lkl_host_log_read(lkl_u64 *cursor, void *buf, lkl_u32 buf_len, lkl_u32 *lost_bytes)
{
    u64 head = __atomic_load_n(&lkl_core_log.head, __ATOMIC_ACQUIRE);
    u64 cur = *cursor;
    u64 lost = 0;
    u32 out = 0;
    char *dst = buf;

    if (cur > head)
        cur = head;
    if (head - cur > LKL_LOG_ENTRIES) {
        lost += head - LKL_LOG_ENTRIES - cur;
        cur = head - LKL_LOG_ENTRIES;
    }
    while (cur < head) {
        struct lkl_log_entry *e = &lkl_core_log.e[cur % LKL_LOG_ENTRIES];
        u64 s1 = __atomic_load_n(&e->seq, __ATOMIC_ACQUIRE);
        char tmp[LKL_LOG_PAYLOAD];
        u32 len, i;

        if (s1 < cur + 1) {
            /* Producer between reserve and publish: retry later.  But a slot that is still unpublished after LKL_LOG_STUCK_WINDOW more reservations has a
             * lost producer (a writer descheduled for a whole lap lets the next lap's producer and then its own stale publish cross; found in the host test
             * under load: one reserved-but-never-published slot wedged every reader - the DEAD ring dump included - for a full lap): count it lost and move on. */
            if (head - cur > LKL_LOG_STUCK_WINDOW) {
                lost++;
                cur++;
                continue;
            }
            break;
        }
        if (s1 > cur + 1) {             /* lapped */
            lost++;
            cur++;
            continue;
        }
        len = __atomic_load_n(&e->len, __ATOMIC_RELAXED);
        if (len > LKL_LOG_PAYLOAD)
            len = LKL_LOG_PAYLOAD;
        for (i = 0; i < len; i++)
            tmp[i] = __atomic_load_n(&e->data[i], __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&e->seq, __ATOMIC_RELAXED) != s1) {
            lost++;
            cur++;
            continue;
        }
        if (out + len > buf_len)
            break;
        for (i = 0; i < len; i++)
            dst[out + i] = tmp[i];
        out += len;
        cur++;
    }
    *cursor = cur;
    if (lost_bytes != NULL)
        *lost_bytes = (u32)(lost * LKL_LOG_PAYLOAD);
    return out;
}

u64
host_log_dropped(void)
{
    u64 head = __atomic_load_n(&lkl_core_log.head, __ATOMIC_RELAXED);

    return head > LKL_LOG_ENTRIES ? head - LKL_LOG_ENTRIES : 0;
}

int
host_log_vprintf(const char *fmt, va_list ap)
{
    char buf[200];
    int n = host_vsnprintf(buf, sizeof(buf), fmt, ap);

    if (n < 0)
        return n;
    if (n >= (int)sizeof(buf))
        n = (int)sizeof(buf) - 1;
    lkl_host_log_write(buf, n);
    return n;
}

int
host_log_printf(const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = host_log_vprintf(fmt, ap);
    va_end(ap);
    return n;
}

int
lkl_printf(const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = host_log_vprintf(fmt, ap);
    va_end(ap);
    return n;
}

void
lkl_bug(const char *fmt, ...)
{
    va_list ap;

    lkl_host_log_write("lkl_bug: ", 9);
    va_start(ap, fmt);
    (void)host_log_vprintf(fmt, ap);
    va_end(ap);
    lkl_host_dead(LKL_HOST_DEAD_BUG);
}

void
host_op_print(const char *str, int len)
{
    lkl_host_log_write(str, len);
}

void
host_op_panic(void)
{
    lkl_host_log_write("lkl: panic\n", 11);
    lkl_host_dead(LKL_HOST_DEAD_PANIC);
}
