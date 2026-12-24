/* net_xlate.c - see net_xlate.h. */
#include "net_xlate.h"

int
lkl_net_errno_to_linux(int e)
{
    switch (e) {
    case 0: return 0;
    case 1: return LX_EPERM;
    case 4: return LX_EINTR;
    case 9: return LX_EBADF;
    case 12: return LX_ENOMEM;
    case 13: return LX_EACCES;
    case 14: return LX_EFAULT;
    case 22: return LX_EINVAL;
    case 23: return LX_ENFILE;
    case 24: return LX_EMFILE;
    case 25: return LX_ENOTTY;
    case 32: return LX_EPIPE;
    case 35: return LX_EAGAIN;
    case 36: return LX_EINPROGRESS;
    case 37: return LX_EALREADY;
    case 38: return LX_ENOTSOCK;
    case 39: return LX_EDESTADDRREQ;
    case 40: return LX_EMSGSIZE;
    case 41: return LX_EPROTOTYPE;
    case 42: return LX_ENOPROTOOPT;
    case 43: return LX_EPROTONOSUPPORT;
    case 45: return LX_EOPNOTSUPP;
    case 47: return LX_EAFNOSUPPORT;
    case 48: return LX_EADDRINUSE;
    case 49: return LX_EADDRNOTAVAIL;
    case 50: return LX_ENETDOWN;
    case 51: return LX_ENETUNREACH;
    case 53: return LX_ECONNABORTED;
    case 54: return LX_ECONNRESET;
    case 55: return LX_ENOBUFS;
    case 56: return LX_EISCONN;
    case 57: return LX_ENOTCONN;
    case 58: return LX_ESHUTDOWN;
    case 60: return LX_ETIMEDOUT;
    case 61: return LX_ECONNREFUSED;
    case 64: return LX_EHOSTDOWN;
    case 65: return LX_EHOSTUNREACH;
    default: return LX_EIO;
    }
}
