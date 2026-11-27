#ifndef LKL_PROFILE_STDIO_H
#define LKL_PROFILE_STDIO_H
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <limits.h>
/* The SDK declares PIPE_BUF=512, below the forwarder's 900-byte budget. */
#define LKL_PROFILE_RECORD_MAX ((PIPE_BUF) < 900 ? (PIPE_BUF) : 900)
struct lkl_profile_stdio_stats {
    uint64_t calls, bytes, errors, elapsed_ns;
    uint64_t flush_calls, flush_ns, unknown_bytes_calls;
};
/* Selection does not reset process-lifetime counters. bytes counts successful
 * stdio return values plus bytes reported by structured-record write(2);
 * failed string/formatted stdio calls can have unknown partial output. */
void lkl_profile_stdio_select(FILE *stream);
void lkl_profile_stdio_snapshot(struct lkl_profile_stdio_stats *stats);
/* Complete newline-terminated records only. Return byte count, or -1/errno.
 * One write(2), never libc fwrite; positive short writes are errors and are
 * not completed with another write. These calls also contribute to stats.
 * Callers must propagate failure: a raw write cannot portably set ferror(). */
int lkl_profile_record_write(FILE *, const char *, size_t);
int lkl_profile_record_vprintf(FILE *, const char *, va_list) __attribute__((format(printf, 2, 0)));
int lkl_profile_record_printf(FILE *, const char *, ...) __attribute__((format(printf, 2, 3)));
int lkl_profile_fprintf(FILE *, const char *, ...) __attribute__((format(printf, 2, 3)));
int lkl_profile_vfprintf(FILE *, const char *, va_list) __attribute__((format(printf, 2, 0)));
int lkl_profile_fputs(const char *, FILE *);
size_t lkl_profile_fwrite(const void *, size_t, size_t, FILE *);
int lkl_profile_fputc(int, FILE *);
int lkl_profile_fflush(FILE *);
#ifndef LKL_PROFILE_STDIO_IMPLEMENTATION
#define fprintf lkl_profile_fprintf
#define vfprintf lkl_profile_vfprintf
#define fputs lkl_profile_fputs
#define fwrite lkl_profile_fwrite
#define fputc lkl_profile_fputc
#define fflush lkl_profile_fflush
#endif
#endif
