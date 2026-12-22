/*
 * net_xlate.h - guest (Linux) <-> native (FreeBSD) translation tables for host
 * sockets.  Pure functions, no imports; unit-tested in tests/core_net_host.c.
 * Values were taken from the 14.4 headers and are identical on 11.4.
 * Return convention: >= 0 value / 0 ok, negative = -(Linux errno).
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

/* guest constants */
#define LX_AF_INET 2
#define LX_AF_INET6 10
#define LX_SOCK_STREAM 1
#define LX_SOCK_DGRAM 2
#define LX_SOL_SOCKET 1
#define LX_IPPROTO_IP 0
#define LX_IPPROTO_TCP 6
#define LX_IPPROTO_IPV6 41
#define LX_SIOCINQ 0x541b
#define LX_MSG_OOB 0x01
#define LX_MSG_PEEK 0x02
#define LX_MSG_ERRQUEUE 0x2000
#define LX_MSG_DONTROUTE 0x04
#define LX_MSG_TRUNC 0x20
#define LX_MSG_CTRUNC 0x08
#define LX_MSG_DONTWAIT 0x40
#define LX_MSG_WAITALL 0x100
#define LX_MSG_NOSIGNAL 0x4000

/* native (FreeBSD amd64) constants used by core/net */
#define FB_AF_INET 2
#define FB_AF_INET6 28
#define FB_SOCK_STREAM 1
#define FB_SOCK_DGRAM 2
#define FB_SOCK_NONBLOCK 0x20000000
#define FB_MSG_OOB 0x00000001
#define FB_MSG_PEEK 0x00000002
#define FB_MSG_DONTROUTE 0x00000004
#define FB_MSG_TRUNC 0x00000010
#define FB_MSG_CTRUNC 0x00000020
#define FB_MSG_WAITALL 0x00000040
#define FB_MSG_DONTWAIT 0x00000080
#define FB_MSG_NOSIGNAL 0x00020000
#define FB_SOL_SOCKET 0xffff
#define FB_IPPROTO_IP 0
#define FB_IPPROTO_TCP 6
#define FB_IPPROTO_IPV6 41
#define FB_SO_ERROR 0x1007
#define FB_SO_LINGER 0x80
#define FB_FIONREAD 0x4004667fUL
#define FB_FIONWRITE 0x40046677UL
#define FB_FIONSPACE 0x40046676UL
#define FB_EINTR 4
#define FB_EPIPE 32
#define FB_ERESTART (-1)
#define FB_EWOULDBLOCK 35
#define FB_ENOTCONN 57
#define FB_AT_FDCWD (-100)

/* native errno -> Linux errno (positive); unknown -> EIO.  0 -> 0. */
int lkl_net_errno_to_linux(int fb_errno);

/* sockaddr: both sides share offsets (family/len bytes at 0/1, port at 2,
 * v4 addr at 4, v6 flowinfo 4 / addr 8 / scope 24).  to_native: needs
 * len >= 16 (v4) / 28 (v6); writes sa_len/sa_family; *out_len = 16/28.
 * to_linux: *lx_len in = capacity, out = required size (copied only if it fits;
 * dest NULL only reports the size). */
int lkl_net_sockaddr_to_native(const void *lx, unsigned lx_len, void *fb, unsigned *fb_len);
int lkl_net_sockaddr_to_linux(const void *fb, unsigned fb_len, void *lx, unsigned *lx_len);

int lkl_net_family_to_native(int lx_family);           /* -1 unsupported */
int lkl_net_type_to_native(int lx_type);               /* -1 unsupported */
int lkl_net_msgflags_to_native(int lx_flags);
int lkl_net_msgflags_to_linux(int fb_flags);           /* only TRUNC / CTRUNC survive */

/* Linux (level,name) -> native.  Returns 0 or -LX_ENOPROTOOPT.  *ignored:
 *   NET_OPT_NATIVE (0)  forward to nlevel and nname;
 *   NET_OPT_IGNORE (1)  accept and drop (reads as 0): the host cannot do it and the guest cannot notice;
 *   NET_OPT_KEEP   (2)  accept and drop, but the last value set is read back (what Linux does): the host truly lacks the feature
 *                       (IP_RECVERR's error queue, IP_RECVFRAGSIZE);
 *   NET_OPT_DST    (4)  IP_PKTINFO / IP_RECVORIGDSTADDR / IPV6_RECVPKTINFO / IPV6_RECVORIGDSTADDR: all ask for the destination address of a datagram, which
 *                       the host delivers through ONE control message (*nname: IP_RECVDSTADDR / IPV6_RECVPKTINFO) switched on while any of the two is
 *                       on; the core remembers each Linux option's own value (read back, and one switched off must not stop the other);
 *   NET_OPT_MTU    (3)  IP_MTU_DISCOVER / IPV6_MTU_DISCOVER: DO and PROBE (2, 3) set the host's don't-fragment bit (*nname is
 *                       IP_DONTFRAG / IPV6_DONTFRAG), DONT and WANT (0, 1) clear it; the value set is read back. */
#define NET_OPT_NATIVE 0
#define NET_OPT_IGNORE 1
#define NET_OPT_KEEP   2
#define NET_OPT_MTU    3
#define NET_OPT_DST    4
int lkl_net_sockopt_to_native(int level, int name, int *nlevel, int *nname, int *ignored);

#endif
