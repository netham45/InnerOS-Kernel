/*
 * net_xlate.h - guest (Linux) and native (FreeBSD) errno and socket numbers of
 * the bridge.  Values were taken from the 14.4 headers and are identical on 11.4.
 */
#ifndef LKL_NET_XLATE_H
#define LKL_NET_XLATE_H

#include "lkl_core_abi.h"

/* Linux errno numbers (guest ABI) */
#define LX_EPERM 1
#define LX_EINTR 4
#define LX_EIO 5
#define LX_EBADF 9
#define LX_EAGAIN 11
#define LX_ENOMEM 12
#define LX_EACCES 13
#define LX_EFAULT 14
#define LX_EINVAL 22
#define LX_ENFILE 23
#define LX_EMFILE 24
#define LX_ENOTTY 25
#define LX_EPIPE 32
#define LX_ENOTSOCK 88
#define LX_EDESTADDRREQ 89
#define LX_EMSGSIZE 90
#define LX_EPROTOTYPE 91
#define LX_ENOPROTOOPT 92
#define LX_EPROTONOSUPPORT 93
#define LX_EOPNOTSUPP 95
#define LX_EAFNOSUPPORT 97
#define LX_EADDRINUSE 98
#define LX_EADDRNOTAVAIL 99
#define LX_ENETDOWN 100
#define LX_ENETUNREACH 101
#define LX_ECONNABORTED 103
#define LX_ECONNRESET 104
#define LX_ENOBUFS 105
#define LX_EISCONN 106
#define LX_ENOTCONN 107
#define LX_ESHUTDOWN 108
#define LX_ETIMEDOUT 110
#define LX_ECONNREFUSED 111
#define LX_EHOSTDOWN 112
#define LX_EHOSTUNREACH 113
#define LX_EALREADY 114
#define LX_EINPROGRESS 115

/* native (FreeBSD amd64) constants */
#define FB_SOCK_STREAM 1
#define FB_SOCK_NONBLOCK 0x20000000
#define FB_MSG_DONTWAIT 0x00000080
#define FB_MSG_NOSIGNAL 0x00020000
#define FB_SOL_SOCKET 0xffff
#define FB_EPIPE 32
#define FB_EWOULDBLOCK 35

/* native errno -> Linux errno (positive); unknown -> EIO.  0 -> 0. */
int lkl_net_errno_to_linux(int fb_errno);

#endif
