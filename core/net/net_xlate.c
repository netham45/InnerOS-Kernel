/* net_xlate.c - see net_xlate.h.  Tables follow host/freebsd/socket_passthrough.c. */
#include <stddef.h>
#include "net_xlate.h"
#include "uapi/asm/host_ops.h"

static void
copy(void *d, const void *s, unsigned n)
{
    unsigned char *dd = d;
    const unsigned char *ss = s;

    while (n--)
        *dd++ = *ss++;
}

static void
zero(void *d, unsigned n)
{
    unsigned char *dd = d;

    while (n--)
        *dd++ = 0;
}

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

int
lkl_net_sockaddr_to_native(const void *lx, unsigned lx_len, void *fb, unsigned *fb_len)
{
    const unsigned char *b = lx;
    unsigned char *o = fb;
    unsigned short family;

    if (lx == NULL || lx_len < sizeof(family))
        return -LX_EINVAL;
    copy(&family, b, sizeof(family));
    if (family == LX_AF_INET && lx_len >= 16) {
        zero(o, 16);
        copy(o + 2, b + 2, 14);                 /* port, addr, sin_zero */
        o[0] = 16;
        o[1] = FB_AF_INET;
        *fb_len = 16;
        return 0;
    }
    if (family == LX_AF_INET6 && lx_len >= 28) {
        zero(o, 28);
        copy(o + 2, b + 2, 26);                 /* port, flowinfo, addr, scope */
        o[0] = 28;
        o[1] = FB_AF_INET6;
        *fb_len = 28;
        return 0;
    }
    return -LX_EAFNOSUPPORT;
}

int
lkl_net_sockaddr_to_linux(const void *fb, unsigned fb_len, void *lx, unsigned *lx_len)
{
    const unsigned char *s = fb;
    unsigned char bytes[28];
    unsigned short family;
    unsigned required;

    if (s[1] == FB_AF_INET && fb_len >= 16) {
        family = LX_AF_INET;
        required = 16;
        zero(bytes, sizeof(bytes));
        copy(bytes, &family, 2);
        copy(bytes + 2, s + 2, 14);
    } else if (s[1] == FB_AF_INET6 && fb_len >= 28) {
        family = LX_AF_INET6;
        required = 28;
        copy(bytes, &family, 2);
        copy(bytes + 2, s + 2, 26);
    } else {
        return -LX_EAFNOSUPPORT;
    }
    if (lx == NULL || *lx_len < required) {
        *lx_len = required;
        return lx == NULL ? 0 : -LX_EINVAL;
    }
    copy(lx, bytes, required);
    *lx_len = required;
    return 0;
}

int
lkl_net_family_to_native(int f)
{
    return f == LX_AF_INET ? FB_AF_INET : f == LX_AF_INET6 ? FB_AF_INET6 : -1;
}

int
lkl_net_type_to_native(int t)
{
    return t == LX_SOCK_STREAM ? FB_SOCK_STREAM : t == LX_SOCK_DGRAM ? FB_SOCK_DGRAM : -1;
}

int
lkl_net_msgflags_to_native(int f)
{
    int n = 0;

    if (f & LX_MSG_OOB) n |= FB_MSG_OOB;
    if (f & LX_MSG_PEEK) n |= FB_MSG_PEEK;
    if (f & LX_MSG_DONTROUTE) n |= FB_MSG_DONTROUTE;
    if (f & LX_MSG_TRUNC) n |= FB_MSG_TRUNC;
    if (f & LX_MSG_DONTWAIT) n |= FB_MSG_DONTWAIT;
    if (f & LX_MSG_WAITALL) n |= FB_MSG_WAITALL;
    if (f & LX_MSG_NOSIGNAL) n |= FB_MSG_NOSIGNAL;
    return n;
}

int
lkl_net_msgflags_to_linux(int f)
{
    return ((f & FB_MSG_TRUNC) ? LX_MSG_TRUNC : 0) | ((f & FB_MSG_CTRUNC) ? LX_MSG_CTRUNC : 0);
}


int
lkl_net_sockopt_to_native(int level, int name, int *nl, int *nn, int *ign)
{
    *ign = 0;
    if (level == LX_SOL_SOCKET) {
        *nl = FB_SOL_SOCKET;
        switch (name) {
        case 1: *nn = 0x1; return 0;            /* SO_DEBUG */
        case 2: *nn = 0x4; return 0;            /* SO_REUSEADDR */
        case 3: *nn = 0x1008; return 0;         /* SO_TYPE */
        case 4: *nn = 0x1007; return 0;         /* SO_ERROR */
        case 5: *nn = 0x10; return 0;           /* SO_DONTROUTE */
        case 6: *nn = 0x20; return 0;           /* SO_BROADCAST */
        case 7: *nn = 0x1001; return 0;         /* SO_SNDBUF */
        case 8: *nn = 0x1002; return 0;         /* SO_RCVBUF */
        case 9: *nn = 0x8; return 0;            /* SO_KEEPALIVE */
        case 10: *nn = 0x100; return 0;         /* SO_OOBINLINE */
        case 13: *ign = NET_OPT_IGNORE; return 0; /* SO_LINGER: a lingering close can sleep */
        case 15: *nn = 0x200; return 0;         /* SO_REUSEPORT */
        case 20: *nn = 0x1006; return 0;        /* SO_RCVTIMEO */
        case 21: *nn = 0x1005; return 0;        /* SO_SNDTIMEO */
        case 25: case 36: *ign = NET_OPT_IGNORE; return 0;
        case 30: *nn = 0x2; return 0;           /* SO_ACCEPTCONN */
        default: return -LX_ENOPROTOOPT;
        }
    }
    if (level == LX_IPPROTO_TCP) {
        *nl = FB_IPPROTO_TCP;
        switch (name) {
        case 1: *nn = 1; return 0;              /* TCP_NODELAY */
        case 2: *nn = 2; return 0;              /* TCP_MAXSEG */
        case 3: *nn = 4; return 0;              /* TCP_CORK -> TCP_NOPUSH */
        case 4: *nn = 256; return 0;            /* TCP_KEEPIDLE */
        case 5: *nn = 512; return 0;            /* TCP_KEEPINTVL */
        case 6: *nn = 1024; return 0;           /* TCP_KEEPCNT */
        default: return -LX_ENOPROTOOPT;
        }
    }
    if (level == LX_IPPROTO_IP) {
        *nl = FB_IPPROTO_IP;
        switch (name) {
        case 1: *nn = 3; return 0;              /* IP_TOS */
        case 2: *nn = 4; return 0;              /* IP_TTL */
        case 3: *nn = 2; return 0;              /* IP_HDRINCL */
        case 6: *nn = 5; return 0;              /* IP_RECVOPTS */
        case 7: *nn = 8; return 0;              /* IP_RETOPTS */
        case 8: *nn = 7; *ign = NET_OPT_DST; return 0;         /* IP_PKTINFO -> IP_RECVDSTADDR */
        case 20: *nn = 7; *ign = NET_OPT_DST; return 0;        /* IP_RECVORIGDSTADDR -> IP_RECVDSTADDR */
        case 12: *nn = 65; return 0;            /* IP_RECVTTL */
        case 10: *nn = 67; *ign = NET_OPT_MTU; return 0;       /* IP_MTU_DISCOVER -> IP_DONTFRAG (see NET_OPT_MTU) */
        case 11: *ign = NET_OPT_KEEP; return 0;                /* IP_RECVERR: the host has no error queue */
        case 13: *nn = 68; return 0;            /* IP_RECVTOS (FreeBSD 11.0, 11.4 and 14.4 all have it: netinet/in.h) */
        case 15: *nn = 24; return 0;            /* IP_FREEBIND -> IP_BINDANY */
        case 25: *ign = NET_OPT_KEEP; return 0; /* IP_RECVFRAGSIZE: the host has no such control message */
        case 32: *nn = 9; return 0;             /* IP_MULTICAST_IF */
        case 33: *nn = 10; return 0;            /* IP_MULTICAST_TTL */
        case 34: *nn = 11; return 0;            /* IP_MULTICAST_LOOP */
        case 35: *nn = 12; return 0;            /* IP_ADD_MEMBERSHIP */
        case 36: *nn = 13; return 0;            /* IP_DROP_MEMBERSHIP */
        default: return -LX_ENOPROTOOPT;
        }
    }
    if (level == LX_IPPROTO_IPV6) {
        *nl = FB_IPPROTO_IPV6;
        switch (name) {
        case 16: *nn = 4; return 0;             /* IPV6_UNICAST_HOPS */
        case 17: *nn = 9; return 0;             /* IPV6_MULTICAST_IF */
        case 18: *nn = 10; return 0;            /* IPV6_MULTICAST_HOPS */
        case 19: *nn = 11; return 0;            /* IPV6_MULTICAST_LOOP */
        case 20: *nn = 12; return 0;            /* IPV6_JOIN_GROUP */
        case 21: *nn = 13; return 0;            /* IPV6_LEAVE_GROUP */
        case 26: *nn = 27; return 0;            /* IPV6_V6ONLY */
        case 49: *nn = 36; *ign = NET_OPT_DST; return 0;       /* IPV6_RECVPKTINFO */
        case 74: *nn = 36; *ign = NET_OPT_DST; return 0;       /* IPV6_RECVORIGDSTADDR -> IPV6_RECVPKTINFO */
        case 51: *nn = 37; return 0;            /* IPV6_RECVHOPLIMIT */
        case 50: case 52: *ign = NET_OPT_IGNORE; return 0;
        case 23: *nn = 62; *ign = NET_OPT_MTU; return 0;       /* IPV6_MTU_DISCOVER -> IPV6_DONTFRAG (see NET_OPT_MTU) */
        case 25: *ign = NET_OPT_KEEP; return 0; /* IPV6_RECVERR: the host has no error queue */
        case 62: *nn = 62; return 0;            /* IPV6_DONTFRAG */
        case 66: *nn = 57; return 0;            /* IPV6_RECVTCLASS (delivers the traffic class as IPV6_TCLASS control messages) */
        case 67: *nn = 61; return 0;            /* IPV6_TCLASS */
        case 77: *ign = NET_OPT_KEEP; return 0; /* IPV6_RECVFRAGSIZE: the host has no such control message */
        case 78: *nn = 64; return 0;            /* IPV6_FREEBIND -> IPV6_BINDANY */
        default: return -LX_ENOPROTOOPT;
        }
    }
    return -LX_ENOPROTOOPT;
}
