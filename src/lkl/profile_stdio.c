#include "lkl_profile_stdio.h"
/* A forced include may have installed these before this translation unit. */
#undef fprintf
#undef vfprintf
#undef fputs
#undef fwrite
#undef fputc
#undef fflush
#include "lkl_profile.h"
#include <errno.h>
#include <stdatomic.h>
#include <string.h>
#include <unistd.h>

static _Atomic(FILE *) selected;
static _Atomic uint64_t calls, bytes, errors, elapsed_ns;
static _Atomic uint64_t flush_calls, flush_ns, unknown_bytes_calls;

void
lkl_profile_stdio_select(FILE *stream)
{
    atomic_store_explicit(&selected, stream, memory_order_release);
}

void
lkl_profile_stdio_snapshot(struct lkl_profile_stdio_stats *stats)
{
#define COPY(name) stats->name = atomic_load_explicit(&name, memory_order_relaxed)
    COPY(calls); COPY(bytes); COPY(errors); COPY(elapsed_ns);
    COPY(flush_calls); COPY(flush_ns); COPY(unknown_bytes_calls);
#undef COPY
}

static int
tracked(FILE *stream)
{
    return stream != NULL && stream == atomic_load_explicit(&selected, memory_order_acquire);
}

static void
record(uint64_t begin, uint64_t count, int failed, int unknown, int flushing)
{
    uint64_t elapsed = lkl_profile_now() - begin;
    atomic_fetch_add_explicit(flushing ? &flush_calls : &calls, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(flushing ? &flush_ns : &elapsed_ns, elapsed, memory_order_relaxed);
    atomic_fetch_add_explicit(&bytes, count, memory_order_relaxed);
    if (failed)
        atomic_fetch_add_explicit(&errors, 1, memory_order_relaxed);
    if (unknown)
        atomic_fetch_add_explicit(&unknown_bytes_calls, 1, memory_order_relaxed);
}

static int
record_failure(int error)
{
    atomic_fetch_add_explicit(&calls, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&errors, 1, memory_order_relaxed);
    errno = error;
    return -1;
}

int
lkl_profile_record_write(FILE *stream, const char *text, size_t length)
{
    if (length > LKL_PROFILE_RECORD_MAX)
        return record_failure(EMSGSIZE);
    if (!stream || !text || !length || text[length - 1] != '\n' ||
        memchr(text, '\n', length - 1) || memchr(text, '\0', length))
        return record_failure(EINVAL);
    int incoming = errno;
    struct lkl_profile_scope scope = lkl_profile_push(LKL_P_LOG, 0);
    uint64_t begin = lkl_profile_now();
    ssize_t written = -1;
    int saved = incoming;
    flockfile(stream);
    /* Bypass the SDK's FILE-layout fileno macro just as the stdio wrappers
     * bypass fake FILE objects. Flush older buffered output before raw I/O. */
    int fd = (fileno)(stream);
    if (fd < 0 || fflush(stream) == EOF) {
        saved = errno ? errno : EIO;
    } else {
        errno = incoming;
        written = write(fd, text, length);
        saved = written < 0 ? errno : (size_t)written == length ? incoming : EIO;
    }
    funlockfile(stream);
    int failed = written < 0 || (size_t)written != length;
    record(begin, written > 0 ? (uint64_t)written : 0, failed, 0, 0);
    lkl_profile_pop(&scope);
    errno = saved;
    return failed ? -1 : (int)written;
}

int
lkl_profile_record_vprintf(FILE *stream, const char *format, va_list arguments)
{
    char text[LKL_PROFILE_RECORD_MAX + 1];
    int length = vsnprintf(text, sizeof(text), format, arguments);
    if (length < 0)
        return record_failure(errno ? errno : EILSEQ);
    if ((size_t)length >= sizeof(text))
        return record_failure(EMSGSIZE);
    return lkl_profile_record_write(stream, text, (size_t)length);
}

int
lkl_profile_record_printf(FILE *stream, const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    int result = lkl_profile_record_vprintf(stream, format, arguments);
    va_end(arguments);
    return result;
}

int
lkl_profile_vfprintf(FILE *stream, const char *format, va_list arguments)
{
    if (!tracked(stream))
        return vfprintf(stream, format, arguments);
    int incoming = errno;
    struct lkl_profile_scope scope = lkl_profile_push(LKL_P_LOG, 0);
    uint64_t begin = lkl_profile_now();
    errno = incoming;
    int result = vfprintf(stream, format, arguments), saved = errno;
    record(begin, result < 0 ? 0 : (uint64_t)result, result < 0, result < 0, 0);
    lkl_profile_pop(&scope);
    errno = saved;
    return result;
}

int
lkl_profile_fprintf(FILE *stream, const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    int result = lkl_profile_vfprintf(stream, format, arguments);
    va_end(arguments);
    return result;
}

int
lkl_profile_fputs(const char *text, FILE *stream)
{
    if (!tracked(stream))
        return fputs(text, stream);
    int incoming = errno;
    struct lkl_profile_scope scope = lkl_profile_push(LKL_P_LOG, 0);
    uint64_t begin = lkl_profile_now();
    errno = incoming;
    int result = fputs(text, stream), saved = errno;
    record(begin, result == EOF ? 0 : strlen(text), result == EOF, result == EOF, 0);
    lkl_profile_pop(&scope);
    errno = saved;
    return result;
}

size_t
lkl_profile_fwrite(const void *data, size_t size, size_t count, FILE *stream)
{
    if (!tracked(stream))
        return fwrite(data, size, count, stream);
    int incoming = errno;
    struct lkl_profile_scope scope = lkl_profile_push(LKL_P_LOG, 0);
    uint64_t begin = lkl_profile_now();
    errno = incoming;
    size_t result = fwrite(data, size, count, stream);
    int saved = errno;
    record(begin, result * size, size != 0 && result != count,
        size > 1 && result != count, 0);
    lkl_profile_pop(&scope);
    errno = saved;
    return result;
}

int
lkl_profile_fputc(int character, FILE *stream)
{
    if (!tracked(stream))
        return fputc(character, stream);
    int incoming = errno;
    struct lkl_profile_scope scope = lkl_profile_push(LKL_P_LOG, 0);
    uint64_t begin = lkl_profile_now();
    errno = incoming;
    int result = fputc(character, stream), saved = errno;
    record(begin, result == EOF ? 0 : 1, result == EOF, 0, 0);
    lkl_profile_pop(&scope);
    errno = saved;
    return result;
}

int
lkl_profile_fflush(FILE *stream)
{
    if (!tracked(stream))
        return fflush(stream);
    int incoming = errno;
    struct lkl_profile_scope scope = lkl_profile_push(LKL_P_LOG, 0);
    uint64_t begin = lkl_profile_now();
    errno = incoming;
    int result = fflush(stream), saved = errno;
    record(begin, 0, result == EOF, 0, 1);
    lkl_profile_pop(&scope);
    errno = saved;
    return result;
}
