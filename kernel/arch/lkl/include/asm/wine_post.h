/* SPDX-License-Identifier: GPL-2.0 */
/*
 * wine_post.h - a file read of a Windows program does not wait for wineserver.
 *
 * Wine reads a file opened for overlapped I/O with one pread() and then reports it to wineserver, in case the file belongs to a completion port
 * (dlls/ntdll/unix/file.c NtReadFile, add_completion: request add_fd_completion).  The answer is always empty and Wine does not look at it, but the
 * thread sleeps until wineserver has run and has woken it: for a game that reads its level in 256 KiB pieces with one thread that is two wakes a piece.
 *
 * The request goes to wineserver as ever.  Only the thread does not wait: the read() of its answer returns the empty answer at once, and wineserver's
 * own, 64 zero bytes or an error Wine ignores, is dropped when it is written.  A thread's requests and answers have a pipe each and wineserver serves
 * them in order, so the next answer on the pipe belongs to the next request; a completion reaches its port before anything the thread asks afterwards.
 *
 * Request numbers differ between Wine versions, so the request is recognized by what it says.  All of this must hold (lock_file has the same fields):
 *   the thread's last pread() returned N bytes from file offset P; the request is one 64-byte write to a pipe with no data behind it and none expected,
 *   says N bytes, status 0 and that the caller was told "pending", and is otherwise empty; it names an OVERLAPPED that says N bytes, status 0, offset P;
 *   the next read from a pipe is of 64 bytes, into the very buffer the request was written from, and the pipe is empty.
 * Anything else, a 32-bit program's OVERLAPPED too, takes the ordinary way.  lkl_wine_patch=0 turns it off.
 */
#ifndef _ASM_LKL_WINE_POST_H
#define _ASM_LKL_WINE_POST_H

#include <linux/types.h>

#define LKL_WINE_MSG		64u	/* sizeof(union generic_request) == sizeof(union generic_reply) */

struct lkl_wine_request {		/* server/protocol.def add_fd_completion, protocol versions of Wine 9 to 11 */
	__u32 req, request_size, reply_size;
	__u32 handle;
	__u64 cvalue;			/* the OVERLAPPED */
	__u64 information;
	__u32 status;
	__u32 async;
	__u32 rest[6];
};

struct lkl_wine_overlapped {		/* a 64-bit program's OVERLAPPED without its event */
	__u64 status, information, offset;
};

static inline bool lkl_wine_request_matches(const struct lkl_wine_request *r, __u32 len)
{
	return r->req && !r->request_size && !r->reply_size && r->handle && r->cvalue && r->information == len && !r->status && r->async == 1 &&
	       !(r->rest[0] | r->rest[1] | r->rest[2] | r->rest[3] | r->rest[4] | r->rest[5]);
}

static inline bool lkl_wine_overlapped_matches(const struct lkl_wine_overlapped *o, __u32 len, __u64 pos)
{
	return !(__u32)o->status && o->information == len && o->offset == pos;
}

#endif
