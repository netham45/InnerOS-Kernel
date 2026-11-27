/*
 * host_str.c - memcpy/memset/memmove host ops (rep movsb/stosb: no SSE, no
 * libc, works with -mno-sse and on any x86-64 with ERMS or without).
 * Named lkl_host_* so they cannot collide with the Linux object's own mem*.
 *
 * LKL_TARGET_MEM_FAST (PS5 only): the size-dispatched versions of core/target/ps5/ps5_mem.{h,c} replace the code below; every other target runs exactly this code.
 */
#include "host_internal.h"
#include "lkl_mem.h"
#include "lkl_target.h"

void *
lkl_host_memcpy(void *dest, const void *src, unsigned long n)
{
    void *ret = dest;

    if (LKL_TARGET_MEM_FAST)
        return lkl_target_mem_cpy(dest, src, n);

    __asm__ volatile("rep movsb" : "+D"(dest), "+S"(src), "+c"(n) : : "memory");
    return ret;
}

void *
lkl_host_memset(void *s, int c, unsigned long n)
{
    void *ret = s;

    if (LKL_TARGET_MEM_FAST)
        return lkl_target_mem_set(s, c, n);

    __asm__ volatile("rep stosb" : "+D"(s), "+c"(n) : "a"(c) : "memory");
    return ret;
}

void *
lkl_host_memmove(void *dest, const void *src, unsigned long n)
{
    void *ret = dest;

    if (LKL_TARGET_MEM_FAST)
        return lkl_target_mem_move(dest, src, n);

    if ((unsigned long)dest - (unsigned long)src >= n) {
        __asm__ volatile("rep movsb" : "+D"(dest), "+S"(src), "+c"(n) : : "memory");
    } else {
        /* overlapping with dest above src: copy backwards */
        dest = (char *)dest + n - 1;
        src = (const char *)src + n - 1;
        __asm__ volatile("std\n\trep movsb\n\tcld" : "+D"(dest), "+S"(src), "+c"(n) : : "memory", "cc");
    }
    return ret;
}

void
lkl_host_stack_paint(void *lo, unsigned long size)
{
    lkl_host_memset(lo, 0xA5, size);
}

unsigned long
lkl_host_stack_untouched(const void *lo, unsigned long size)
{
    const unsigned char *p = lo;
    unsigned long i;

    for (i = 0; i < size && p[i] == 0xA5; i++)
        ;
    return i;
}

/*
 * host_vsnprintf - the small formatter behind lkl_printf/lkl_bug and the log.
 *
 * Deliberately NOT the Linux vsnprintf: lkl_bug()/lkl_printf() run before the
 * LKL kernel has set up `current` (early init, BUG during boot), and the Linux
 * formatter reads current-relative state (observed: kernel page fault at
 * vsnprintf+0x43c with `current` NULL).  This one touches nothing but its
 * arguments.  Supported: flags - 0 + space #, width, .precision (digits or *),
 * length hh h l ll z t j, conversions d i u x X o c s p %.  %p prints 0x<hex>;
 * Linux %p<ext> (e.g. %pS, %pK) prints the pointer and swallows the extension
 * letters.  Always NUL-terminates when size != 0; returns the untruncated length.
 */
struct fmt_out {
    char *buf;
    unsigned long size;
    unsigned long len;
};

static void
fo_put(struct fmt_out *o, char c)
{
    if (o->len + 1 < o->size)
        o->buf[o->len] = c;
    o->len++;
}

static void
fo_pad(struct fmt_out *o, char c, long n)
{
    while (n-- > 0)
        fo_put(o, c);
}

int
host_vsnprintf(char *buf, unsigned long size, const char *fmt, va_list ap)
{
    struct fmt_out o = { buf, size, 0 };

    for (; *fmt != '\0'; fmt++) {
        int left = 0, zero = 0, plus = 0, space = 0, alt = 0, have_prec = 0, lng = 0, neg = 0, isp = 0;
        long width = 0, prec = 0;
        char conv, tmp[72], *digits;
        const char *prefix = "";
        unsigned long long v;
        long n = 0, plen, total;

        if (*fmt != '%') {
            fo_put(&o, *fmt);
            continue;
        }
        fmt++;
        for (;; fmt++) {
            if (*fmt == '-') left = 1;
            else if (*fmt == '0') zero = 1;
            else if (*fmt == '+') plus = 1;
            else if (*fmt == ' ') space = 1;
            else if (*fmt == '#') alt = 1;
            else break;
        }
        if (*fmt == '*') {
            width = va_arg(ap, int);
            if (width < 0) { left = 1; width = -width; }
            fmt++;
        } else {
            while (*fmt >= '0' && *fmt <= '9')
                width = width * 10 + (*fmt++ - '0');
        }
        if (*fmt == '.') {
            have_prec = 1;
            fmt++;
            if (*fmt == '*') {
                prec = va_arg(ap, int);
                if (prec < 0) have_prec = 0;
                fmt++;
            } else {
                while (*fmt >= '0' && *fmt <= '9')
                    prec = prec * 10 + (*fmt++ - '0');
            }
        }
        for (;; fmt++) {                     /* length: 0 int, -1 h, -2 hh, 1 l, 2 ll/z/t/j (all 64-bit) */
            if (*fmt == 'h') lng = lng == -1 ? -2 : -1;
            else if (*fmt == 'l') lng = lng == 1 ? 2 : 1;
            else if (*fmt == 'z' || *fmt == 't' || *fmt == 'j' || *fmt == 'L') lng = 2;
            else break;
        }
        conv = *fmt;
        if (conv == '\0')
            break;
        switch (conv) {
        case '%':
            fo_put(&o, '%');
            continue;
        case 'c':
            fo_pad(&o, ' ', left ? 0 : width - 1);
            fo_put(&o, (char)va_arg(ap, int));
            fo_pad(&o, ' ', left ? width - 1 : 0);
            continue;
        case 's': {
            const char *s = va_arg(ap, const char *);
            long l = 0;

            if (s == NULL)
                s = "(null)";
            while ((!have_prec || l < prec) && s[l] != '\0')   /* precision first: never read past it */
                l++;
            fo_pad(&o, ' ', left ? 0 : width - l);
            for (n = 0; n < l; n++)
                fo_put(&o, s[n]);
            fo_pad(&o, ' ', left ? width - l : 0);
            continue;
        }
        case 'p':
            v = (unsigned long long)(unsigned long)va_arg(ap, void *);
            conv = 'x';
            isp = 1;
            lng = 2;
            have_prec = 0;
            while ((fmt[1] >= 'a' && fmt[1] <= 'z') || (fmt[1] >= 'A' && fmt[1] <= 'Z'))
                fmt++;                       /* %pS, %pK, ...: pointer, extension swallowed */
            goto unsigned_conv;
        case 'd': case 'i': {
            long long sv = lng == 2 || lng == 1 ? (lng == 1 ? va_arg(ap, long) : va_arg(ap, long long))
                         : lng == -1 ? (short)va_arg(ap, int) : lng == -2 ? (signed char)va_arg(ap, int)
                         : va_arg(ap, int);

            neg = sv < 0;
            v = neg ? 0ull - (unsigned long long)sv : (unsigned long long)sv;
            prefix = neg ? "-" : plus ? "+" : space ? " " : "";
            conv = 'd';
            break;
        }
        case 'u': case 'x': case 'X': case 'o':
            v = lng == 2 ? va_arg(ap, unsigned long long) : lng == 1 ? va_arg(ap, unsigned long)
              : lng == -1 ? (unsigned short)va_arg(ap, unsigned int)
              : lng == -2 ? (unsigned char)va_arg(ap, unsigned int) : va_arg(ap, unsigned int);
        unsigned_conv:
            if (isp)
                prefix = "0x";
            else if (alt && v != 0)
                prefix = conv == 'x' ? "0x" : conv == 'X' ? "0X" : "";      /* octal: the precision below forces the leading 0 */
            break;
        default:
            fo_put(&o, '%');                 /* unknown conversion: print it verbatim */
            fo_put(&o, conv);
            continue;
        }
        digits = tmp + sizeof(tmp);
        {
            unsigned base = conv == 'o' ? 8 : (conv == 'x' || conv == 'X') ? 16 : 10;
            const char *alpha = conv == 'X' ? "0123456789ABCDEF" : "0123456789abcdef";

            if (v == 0 && !(have_prec && prec == 0))
                *--digits = '0';
            while (v != 0) {
                *--digits = alpha[v % base];
                v /= base;
            }
        }
        n = tmp + sizeof(tmp) - digits;
        if (conv == 'o' && alt && (n == 0 || digits[0] != '0') && (!have_prec || prec <= n)) {
            have_prec = 1;                   /* '#' on octal: raise the precision so the first digit is 0 */
            prec = n + 1;
        }
        plen = 0;
        while (prefix[plen] != '\0')
            plen++;
        if (have_prec && prec > n)
            n = prec, zero = 0;              /* zero padding is replaced by the precision */
        else if (have_prec)
            zero = 0;
        total = n + plen;
        if (!left && !zero)
            fo_pad(&o, ' ', width - total);
        for (long i = 0; i < plen; i++)
            fo_put(&o, prefix[i]);
        if (!left && zero)
            fo_pad(&o, '0', width - total);
        fo_pad(&o, '0', n - (tmp + sizeof(tmp) - digits));
        for (char *d = digits; d < tmp + sizeof(tmp); d++)
            fo_put(&o, *d);
        if (left)
            fo_pad(&o, ' ', width - total);
    }
    if (o.size != 0)
        o.buf[o.len < o.size ? o.len : o.size - 1] = '\0';
    return (int)o.len;
}

int
host_snprintf(char *buf, unsigned long size, const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = host_vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return n;
}
