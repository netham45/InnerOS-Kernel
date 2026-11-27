/*
 * dev_errno.c - FreeBSD -> Linux errno translation (positive values).
 * FreeBSD numbers: sys/sys/errno.h (identical 11.4/14.4 for these entries).
 * Linux numbers: asm-generic/errno-base.h and errno.h.
 */
#include "dev_internal.h"

int
lkl_dev_errno_bsd_to_linux(int e)
{
    if (e < 0)
        return DEV_L_EINTR;             /* ERESTART (-1), EJUSTRETURN (-2) */
    if (e <= 34)                        /* EPERM..ERANGE: same numbers */
        return e == 11 ? 35 : e;        /* EDEADLK (11 BSD) -> Linux EDEADLK 35 */
    switch (e) {
    case 35: return DEV_L_EAGAIN;       /* EAGAIN */
    case 36: return 115;                /* EINPROGRESS */
    case 37: return 114;                /* EALREADY */
    case 38: return 88;                 /* ENOTSOCK */
    case 40: return 90;                 /* EMSGSIZE */
    case 45: return DEV_L_EOPNOTSUPP;   /* EOPNOTSUPP */
    case 55: return 105;                /* ENOBUFS */
    case 60: return 110;                /* ETIMEDOUT */
    case 62: return 40;                 /* ELOOP */
    case 63: return 36;                 /* ENAMETOOLONG */
    case 66: return 39;                 /* ENOTEMPTY */
    case 69: return 122;                /* EDQUOT */
    case 70: return 116;                /* ESTALE */
    case 77: return 37;                 /* ENOLCK */
    case 78: return DEV_L_ENOSYS;       /* ENOSYS */
    case 84: return 75;                 /* EOVERFLOW */
    case 85: return 125;                /* ECANCELED */
    case 86: return 84;                 /* EILSEQ */
    case 89: return 74;                 /* EBADMSG */
    case 93: return DEV_L_EPERM;        /* ENOTCAPABLE */
    case 94: return DEV_L_EPERM;        /* ECAPMODE */
    default: return DEV_L_EIO;
    }
}
