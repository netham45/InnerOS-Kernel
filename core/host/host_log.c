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
#include "host_log.h"

#define LKL_LOG_STUCK_WINDOW 256u        /* far more than the producers that can be in flight at once (one per thread) */

/* ELF symbol read by the packer (header.log_off/log_size); lives in .bss. */
struct lkl_log_ring lkl_core_log;
#if LKL_TARGET_PF
static struct lkl_pf_log_ring pf_log;
#endif

/* K2: production and loss of the core text ring (cumulative, relaxed; the trail prints them).  `entries` (the ring head) counts what was produced, not what was lost: loss is what the reader found lapped. */
static u64 log_writes, log_bytes, log_printf, log_trunc, log_read_bytes, log_lost_bytes;

static void
log_write(u64 *head, struct lkl_log_entry *entries, u32 capacity,
          const char *s, int len)
{
#if LKL_TARGET_PF
    /* Reserve every fragment together: neither another PF writer nor a
     * text writer can split one long line across reservations. */
    u64 idx;
    if (len <= 0)
        return;
    idx = __atomic_fetch_add(head,
                             ((u32)len + LKL_LOG_PAYLOAD - 1) / LKL_LOG_PAYLOAD,
                             __ATOMIC_RELAXED);
#endif
    while (len > 0) {
        u32 n = (u32)len > LKL_LOG_PAYLOAD ? LKL_LOG_PAYLOAD : (u32)len;
#if !LKL_TARGET_PF
        u64 idx = __atomic_fetch_add(head, 1, __ATOMIC_RELAXED);
#endif
        struct lkl_log_entry *e = &entries[idx % capacity];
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

void
lkl_host_log_write(const char *s, int len)
{
    (void)__atomic_fetch_add(&log_writes, 1, __ATOMIC_RELAXED);
    (void)__atomic_fetch_add(&log_bytes, len > 0 ? (u64)len : 0, __ATOMIC_RELAXED);
    log_write(&lkl_core_log.head, lkl_core_log.e, LKL_LOG_ENTRIES, s, len);
}

#if LKL_TARGET_PF
void
lkl_host_pf_log_write(const char *s, int len)
{
    log_write(&pf_log.head, pf_log.e, LKL_PF_LOG_ENTRIES, s, len);
}
#endif

#ifdef LKL_HOST_TEST
void
host_test_log_lose_slot(void)           /* tests: a producer that reserved a slot and never publishes it */
{
    (void)__atomic_fetch_add(&lkl_core_log.head, 1, __ATOMIC_RELAXED);
}
#if LKL_TARGET_PF
void host_test_pf_log_advance(u64 count)
{
    __atomic_fetch_add(&pf_log.head, count, __ATOMIC_RELAXED);
}
#endif
#endif

static lkl_u32
log_read(u64 *head_ptr, struct lkl_log_entry *entries, u32 capacity,
         lkl_u64 *cursor, void *buf, lkl_u32 buf_len, lkl_u32 *lost_bytes)
{
    u64 head = __atomic_load_n(head_ptr, __ATOMIC_ACQUIRE);
    u64 cur = *cursor;
    u64 lost = 0;
    u32 out = 0;
    char *dst = buf;
    if (cur > head)
        cur = head;
    if (head - cur > capacity) {
        lost += head - capacity - cur;
        cur = head - capacity;
    }
    while (cur < head) {
        struct lkl_log_entry *e = &entries[cur % capacity];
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
        *lost_bytes = lost > 0xffffffffu / LKL_LOG_PAYLOAD ?
            0xffffffffu : (u32)(lost * LKL_LOG_PAYLOAD);
    return out;
}

lkl_u32
lkl_host_log_read(lkl_u64 *cursor, void *buf, lkl_u32 buf_len, lkl_u32 *lost_bytes)
{
    lkl_u32 lost = 0, out;

    out = log_read(&lkl_core_log.head, lkl_core_log.e, LKL_LOG_ENTRIES, cursor, buf, buf_len, &lost);
    if (out != 0)
        (void)__atomic_fetch_add(&log_read_bytes, out, __ATOMIC_RELAXED);
    if (lost != 0)
        (void)__atomic_fetch_add(&log_lost_bytes, lost, __ATOMIC_RELAXED);
    if (lost_bytes != NULL)
        *lost_bytes = lost;
    return out;
}

#if LKL_TARGET_PF
lkl_u32
lkl_host_pf_log_read(lkl_u64 *cursor, void *buf, lkl_u32 buf_len, lkl_u32 *lost_bytes)
{
    return log_read(&pf_log.head, pf_log.e, LKL_PF_LOG_ENTRIES,
                    cursor, buf, buf_len, lost_bytes);
}
#endif

u64
host_log_dropped(void)
{
    u64 head = __atomic_load_n(&lkl_core_log.head, __ATOMIC_RELAXED);

    return head > LKL_LOG_ENTRIES ? head - LKL_LOG_ENTRIES : 0;
}

void
lkl_host_log_counts(struct lkl_host_log_counts *out)
{
    out->entries = __atomic_load_n(&lkl_core_log.head, __ATOMIC_RELAXED);
    out->writes = __atomic_load_n(&log_writes, __ATOMIC_RELAXED);
    out->bytes = __atomic_load_n(&log_bytes, __ATOMIC_RELAXED);
    out->printfs = __atomic_load_n(&log_printf, __ATOMIC_RELAXED);
    out->trunc = __atomic_load_n(&log_trunc, __ATOMIC_RELAXED);
    out->read_bytes = __atomic_load_n(&log_read_bytes, __ATOMIC_RELAXED);
    out->lost_bytes = __atomic_load_n(&log_lost_bytes, __ATOMIC_RELAXED);
}

int
host_log_vprintf(const char *fmt, va_list ap)
{
    char buf[200];
    int n = host_vsnprintf(buf, sizeof(buf), fmt, ap);

    if (n < 0)
        return n;
    (void)__atomic_fetch_add(&log_printf, 1, __ATOMIC_RELAXED);
    if (n >= (int)sizeof(buf)) {
        (void)__atomic_fetch_add(&log_trunc, 1, __ATOMIC_RELAXED);       /* a line of 200+ characters lost its tail */
        n = (int)sizeof(buf) - 1;
    }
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
