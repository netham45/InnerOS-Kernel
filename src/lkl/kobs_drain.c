#include "lkl_kobs.h"
#include "lkl_core_abi.h"
#include "lkl_profile.h"
#include <errno.h>
#include <unistd.h>

int
lkl_kobs_read(struct lkl_kobs *observer, void *buffer, size_t capacity,
    uint32_t *length, uint32_t *lost_bytes)
{
    if (observer == NULL || length == NULL || lost_bytes == NULL ||
        capacity > UINT32_MAX || (capacity != 0 && buffer == NULL))
        return EINVAL;
    struct lkl_ctl_log_read_args a = { .size = sizeof(a), .buf = buffer,
        .buf_len = (lkl_u32)capacity, .cursor = observer->cursor };
    struct lkl_profile_scope scope = lkl_profile_push(LKL_P_CONTROL, 0);
    int result = (int)syscall(observer->ctl_number, LKL_CTL_LOG_READ, &a);
    int error = result == -1 ? errno : 0;
    lkl_profile_pop(&scope);
    if (error != 0)
        return error;
    if (a.out_len > capacity)
        return EPROTO;
    observer->cursor = a.cursor;
    observer->lost_bytes += a.out_lost_bytes;
    observer->read_bytes += a.out_len;
    *length = a.out_len;
    *lost_bytes = a.out_lost_bytes;
    return 0;
}
