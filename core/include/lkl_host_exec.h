/*
 * lkl_host_exec.h - the host program member of the host backend (lkl_host_backend.h `exec`): what binfmt_host (the guest's built-in binfmt handler for programs of the
 * host's own kind) asks of the platform.
 *
 *   probe  decides from the first bytes of a file whether it is a host program (the platform's own executable format) and not a Linux one.
 *   start  runs the program on the host: the PS5 hands the file to its ELF loader (elfldr), FreeBSD spawns it through the spawn helper (tools/lklctl/hostexecd.c).
 *          It never waits for a loader that is not taking the program: it returns EINPROGRESS with *handle set and *progress = the bytes handed over so far, and
 *          the caller calls again with the same request and that handle (or closes it).  Any other error leaves no handle.
 *   poll   waits (bounded) for the program's output and exit; the guest's stand-in process loops on it, relays the output to its own stdout/stderr and exits with
 *          the status.  A backend that cannot relay output (LKL_HEXEC_CAP_OUTPUT clear) only ever reports the end; one that cannot learn the status reports 0.
 *   close  kills the program if it is still running and frees the handle (the stand-in was killed, or the program ended and its end was read).
 *
 * Calling convention as lkl_host_fs.h: `td` is the calling thread, results are 0 or a positive host errno.  The handle is an opaque nonzero 64-bit value; it
 * may be used from any thread (no descriptor of the caller's process is behind it).
 */
#ifndef LKL_HOST_EXEC_H
#define LKL_HOST_EXEC_H

#include "lkl_core_abi.h"

#define LKL_HEXEC_CAP_OUTPUT  0x1u   /* stdout and stderr are relayed by poll */
#define LKL_HEXEC_CAP_STATUS  0x2u   /* the real exit status is reported (clear: always exit 0 once the program is gone) */
#define LKL_HEXEC_CAP_IMAGE   0x4u   /* start accepts the program's bytes (a file that is not on the host's tree): argv[1..] and the environment are then not forwarded */

/* Loader families.  A platform loads host programs through exactly one family per boot (the PS5: a second family would install a second set of kernel hooks); the
 * first start of a boot claims the family, a start of another family is refused (LKL_EBUSY, reaching the guest's execve as EBUSY). */
#define LKL_HEXEC_FAMILY_NONE    0u
#define LKL_HEXEC_FAMILY_SPAWN   1u  /* FreeBSD: plain spawn through the helper */
#define LKL_HEXEC_FAMILY_ELFLDR  2u  /* PS5: elfldr */
#define LKL_HEXEC_FAMILY_OTHER   3u  /* some other PS5 loader (declared by the controller: LKL_HOST_EXEC_SET_LOADER) */

struct lkl_hexec_start {
    const char *path;                /* absolute host path of the program (NULL: the program is `image`) */
    const char *args;                /* argv: `argc` strings, each NUL terminated, back to back */
    lkl_u32 args_len, argc;
    const char *env;                 /* envp likewise */
    lkl_u32 env_len, envc;
    lkl_u32 flags;                   /* reserved, 0 */
    lkl_u32 pad;
    const void *image;               /* LKL_HEXEC_CAP_IMAGE backends: path == NULL and these are the program's bytes (a file of the guest's own disk) */
    lkl_u64 image_len;
};

#define LKL_HEXEC_ST_RUNNING  0u
#define LKL_HEXEC_ST_EXITED   1u
#define LKL_HEXEC_STREAM_OUT  1u
#define LKL_HEXEC_STREAM_ERR  2u
struct lkl_hexec_poll {
    lkl_u32 timeout_ms;              /* in: wait at most this long for something to report (0 = look and return) */
    lkl_u32 cap;                     /* in: bytes `out` holds */
    void   *out;                     /* in: kernel buffer for output */
    lkl_u32 out_len;                 /* out: bytes stored (output is reported before the end) */
    lkl_u32 stream;                  /* out: LKL_HEXEC_STREAM_* of those bytes */
    lkl_u32 state;                   /* out: LKL_HEXEC_ST_* (EXITED only when no output is left) */
    lkl_s32 status;                  /* out, EXITED: Linux wait status (exit code << 8, or the terminating signal) */
};

struct lkl_host_exec_ops {
    lkl_u32 caps;                    /* LKL_HEXEC_CAP_* */
    lkl_u32 family;                  /* LKL_HEXEC_FAMILY_* this backend loads through */
    int (*probe)(const lkl_u8 *hdr, lkl_u32 len);       /* 1 = a host program, 0 = not; len bytes of the file's start (>= 64 when the file is that long) */
    /* An ELF the guest holds itself (not on the host's tree) that has no PT_INTERP: hdr = its first bytes, needed = its DT_NEEDED names (NUL separated).  Optional
     * (NULL: such files are never host programs); only meaningful with LKL_HEXEC_CAP_IMAGE. */
    int (*probe_dyn)(const lkl_u8 *hdr, lkl_u32 len, const char *needed, lkl_u32 needed_len);
    int (*start)(void *td, const struct lkl_hexec_start *s, lkl_u64 *handle, lkl_u64 *progress);   /* *handle: 0 = a new start */
    int (*poll)(void *td, lkl_u64 handle, struct lkl_hexec_poll *p);
    int (*close)(void *td, lkl_u64 handle);
};

/* The ELF header facts both platforms' probes use (the host tests feed sample headers through the real probe functions). */
#define LKL_HEXEC_ELFOSABI_FREEBSD 9u
#define LKL_HEXEC_ET_SCE_FIRST     0xfe00u
#define LKL_HEXEC_ET_SCE_LAST      0xfeffu

#endif /* LKL_HOST_EXEC_H */
