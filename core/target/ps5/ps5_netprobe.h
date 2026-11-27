/*
 * ps5_netprobe.h - the console probe of the bridge/device adapter packages (docs/ps5_ad/netprobe.md): the five questions the core's relay, window and GPU/sound paths stand on,
 * answered through the INSTALLED `struct lkl_kimports` table only (the adapters exactly as the core calls them; no raw Sony entry is called):
 *
 *   1  shm.*      shm_create / fget / shm_file_info / kern_ftruncate / shm_map (two mappings of one object: coherence) / EBUSY shrink / shm_unmap exactness
 *   2  pair.*     kern_socketpair(SOCK_STREAM|SOCK_NONBLOCK|SOCK_CLOEXEC): the descriptor table's flag byte of both ends (the live table of the calling thread's process), kern_writev /
 *                 kern_readv, EOF after the peer is closed, EPIPE with SO_NOSIGPIPE and no SIGPIPE pending afterwards
 *   3  rights.*   SCM_RIGHTS through m_get2 + kern_sendit + soreceive, exactly as core/bridge/bridge.c does it: the received descriptor is a DTYPE_SHM file and the SAME struct file
 *   4  kq.*       kq_op CREATE / ADD_READ_ONESHOT / WAIT (0 timeout, data, EVFILT_USER wake) / DEL / close
 *   5  upcall.*   soupcall_set on one end of a socketpair: one byte from the other end runs the handler exactly once (waitflag 1, arg == cookie); soupcall_clear; a second byte does not
 *
 * Runs on the stage's own thread (td = curthread: kq_op sleeps on it, the descriptors land in its process's table) after INIT + PREPARE, as rung 100 of stage 6.  Every check logs ONE ring
 * line `ps5: netprobe <n> <name> ok|FAIL <detail>` (n = the step 1..5, 0 = imports); the EXPECTED lines are ps5/expected/netprobe.ring (docs/ps5_ad/netprobe.md has the table).  The first
 * failure ends the probe; every descriptor, file reference, mapping, control mbuf and the upcall registration is released on EVERY exit path of its step (the last line of each step,
 * `<n> <step>.release`), no wait is longer than 1 s.  Position independent, no libc, small stack (state lives in bss).
 *
 * Result word: low byte PS5_NETPROBE_* (0 = every step passed; one code per step), bits 8..15 = the ordinal of the failing check within its step (the order of the ring lines of
 * that step, 1 based; the release line is the last), bits 16..31 = detail (errno / observed value, 16 bits).
 */
#ifndef PS5_NETPROBE_H
#define PS5_NETPROBE_H

#include "ps5_abi.h"

#define PS5_NETPROBE_OK      0
#define PS5_NETPROBE_IMPORTS 1   /* step 0: an import or kabi field the probe needs is missing (the line names it) */
#define PS5_NETPROBE_SHM     2   /* step 1 */
#define PS5_NETPROBE_PAIR    3   /* step 2 */
#define PS5_NETPROBE_RIGHTS  4   /* step 3 */
#define PS5_NETPROBE_KQ      5   /* step 4 */
#define PS5_NETPROBE_UPCALL  6   /* step 5 */

/* The stage-6 rung number of the probe (loader config core:6:rung=100); its stage error code is PS5_E_NETPROBE (30): the hunk for ps5_abi.h / ps5_stage.c is in docs/ps5_ad/netprobe.md. */
#define PS5_NETPROBE_RUNG    100

/* The probe: `td` is the stage's thread (curthread).  Returns the result word described above. */
ps5_u32 ps5_netprobe(void *td);

#endif
