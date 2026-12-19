/*
 * lkl_hostexec_proto.h - the wire between the FreeBSD host backend (kmod/lkl_loader/lkl_hostfs.c) and the spawn helper (tools/lklctl/hostexecd.c) that does the
 * "plain spawn" of a host program.  One UNIX stream connection per program; closing it (either end) ends the exchange, and the helper kills a program that is still
 * running when the backend closes.
 *
 * backend -> helper, once:   struct lkl_hx_req, then path (path_len bytes incl. NUL), args (args_len), env (env_len): argc / envc NUL terminated strings each.
 * helper -> backend, many:   struct lkl_hx_frame + payload:
 *     LKL_HX_F_OUT / LKL_HX_F_ERR   payload = bytes the program wrote to stdout / stderr
 *     LKL_HX_F_EXIT                 payload = lkl_s32 Linux wait status (exit code << 8, or the terminating signal's LINUX number); the last frame
 *     LKL_HX_F_FAIL                 payload = lkl_s32 FreeBSD errno: the program could not be started (the last frame)
 * The program's stdin is /dev/null.
 */
#ifndef LKL_HOSTEXEC_PROTO_H
#define LKL_HOSTEXEC_PROTO_H

#include "lkl_core_abi.h"

#define LKL_HX_SOCK_PATH "/var/run/lkl-hostexecd.sock"
#define LKL_HX_MAGIC     0x5832484cu          /* "LH2X" little-endian */
#define LKL_HX_VERSION   1u
#define LKL_HX_MAX_BODY  (512u * 1024u)       /* path + args + env */

struct lkl_hx_req {
    lkl_u32 magic, version;
    lkl_u32 path_len;
    lkl_u32 argc, args_len;
    lkl_u32 envc, env_len;
    lkl_u32 flags;                            /* 0 */
};

#define LKL_HX_F_OUT  1u
#define LKL_HX_F_ERR  2u
#define LKL_HX_F_EXIT 3u
#define LKL_HX_F_FAIL 4u
struct lkl_hx_frame {
    lkl_u8  type, pad[3];
    lkl_u32 len;
};

#endif
