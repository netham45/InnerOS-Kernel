#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static int
write_all(int descriptor, const char *buffer, size_t length)
{
    size_t written = 0;

    while (written < length) {
        ssize_t result = write(descriptor, buffer + written, length - written);
        if (result < 0 && errno == EINTR)
            continue;
        if (result <= 0) {
            if (result == 0)
                errno = EIO;
            return -1;
        }
        written += (size_t)result;
    }
    return (int)length;
}

int
vdprintf(int descriptor, const char *restrict format, va_list arguments)
{
    char local[256];
    char *buffer = local;
    va_list copy;
    int required;
    int result;

    va_copy(copy, arguments);
    required = vsnprintf(local, sizeof(local), format, copy);
    va_end(copy);
    if (required < 0)
        return -1;
    if ((size_t)required >= sizeof(local)) {
        buffer = malloc((size_t)required + 1);
        if (buffer == NULL)
            return -1;
        va_copy(copy, arguments);
        result = vsnprintf(buffer, (size_t)required + 1, format, copy);
        va_end(copy);
        if (result != required) {
            free(buffer);
            errno = EIO;
            return -1;
        }
    }
    result = write_all(descriptor, buffer, (size_t)required);
    if (buffer != local)
        free(buffer);
    return result;
}

int
dprintf(int descriptor, const char *restrict format, ...)
{
    va_list arguments;
    int result;

    va_start(arguments, format);
    result = vdprintf(descriptor, format, arguments);
    va_end(arguments);
    return result;
}
