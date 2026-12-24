/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_NET_PORTS_H
#define _ASM_LKL_NET_PORTS_H

#include <linux/types.h>

struct sock;
struct socket;
struct sockaddr_storage;

/* A socket has started listening on @port (TCP) or has been bound to it by number (UDP), and has let go of it again: any context. */
void lkl_port_changed(const struct sock *sk, u16 port);
void lkl_port_released(const struct sock *sk, u16 port);

/* connect(2) is about to use @address: see net_ports.c. */
void lkl_loopback_connect(struct socket *sock, struct sockaddr_storage *address, int length);

#endif
