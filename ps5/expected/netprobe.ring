# ps5/expected/netprobe.ring - the ring lines of a CLEAN console run of the netprobe module (stage 6, rung 100; docs/ps5_ad/netprobe.md has the table).
# Format: ps5/ring_expect.py (one regex per line, matched IN ORDER; `#` comments; `!regex` = forbidden anywhere).  tests/ps5_netprobe_host.py also requires the clean host run to
# produce EXACTLY these lines (one pattern per ring line, no extra netprobe line) and every faulty run to be rejected by the forbidden pattern at the bottom.
# Variable parts: descriptor numbers (fds=3,4), the kqueue descriptor, the wake wait in milliseconds (ms=, well below its 500 ms limit).
# step 0: the imports the probe needs are present
^ps5: netprobe 0 imports ok n=20$
# step 1: shared-memory objects (shm_create, fget, shm_file_info, kern_ftruncate, shm_map x2, shm_unmap exactness)
^ps5: netprobe 1 shm\.create ok fd=\d+$
^ps5: netprobe 1 shm\.fget ok$
^ps5: netprobe 1 shm\.info0 ok size=0 flags=1$
^ps5: netprobe 1 shm\.truncate ok len=262144$
^ps5: netprobe 1 shm\.info ok size=262144$
^ps5: netprobe 1 shm\.map ok len=262144$
^ps5: netprobe 1 shm\.map2 ok distinct=1$
^ps5: netprobe 1 shm\.pattern ok pages=16$
^ps5: netprobe 1 shm\.coherent ok pages=16$
^ps5: netprobe 1 shm\.shrink_busy ok rc=16$
^ps5: netprobe 1 shm\.unmap_part ok rc=22$
^ps5: netprobe 1 shm\.unmap ok rc=0$
^ps5: netprobe 1 shm\.unmap_twice ok rc=22$
^ps5: netprobe 1 shm\.shrink_busy2 ok rc=16$
^ps5: netprobe 1 shm\.unmap2 ok rc=0$
^ps5: netprobe 1 shm\.shrink ok size=131072$
^ps5: netprobe 1 shm\.release ok$
# step 2: socketpair (close-on-exec flag byte of the descriptor table, SO_NOSIGPIPE, writev/readv, EOF, EPIPE without SIGPIPE)
^ps5: netprobe 2 pair\.socketpair ok fds=\d+,\d+$
^ps5: netprobe 2 pair\.cloexec ok cloexec=1,1$
^ps5: netprobe 2 pair\.nosigpipe ok both$
^ps5: netprobe 2 pair\.write ok n=4$
^ps5: netprobe 2 pair\.read ok n=4$
^ps5: netprobe 2 pair\.eof ok n=0$
^ps5: netprobe 2 pair\.epipe ok rc=32 sigpipe=0$
^ps5: netprobe 2 pair\.release ok$
# step 3: SCM_RIGHTS (m_get2 + kern_sendit + soreceive; the received descriptor is the sent DTYPE_SHM file)
^ps5: netprobe 3 rights\.socketpair ok fds=\d+,\d+$
^ps5: netprobe 3 rights\.object ok fd=\d+ shm=1$
^ps5: netprobe 3 rights\.control ok len=24$
^ps5: netprobe 3 rights\.send ok n=1$
^ps5: netprobe 3 rights\.recv ok n=1 control=1$
^ps5: netprobe 3 rights\.chain ok cmsgs=1 rights=1 fds=1$
^ps5: netprobe 3 rights\.file ok shm=1 same=1$
^ps5: netprobe 3 rights\.release ok$
# step 4: kq_op (CREATE, ADD_READ_ONESHOT, 0-timeout poll, data event, EVFILT_USER wake, DEL, close)
^ps5: netprobe 4 kq\.socketpair ok fds=\d+,\d+$
^ps5: netprobe 4 kq\.create ok kq=\d+$
^ps5: netprobe 4 kq\.add ok cookie=0x5a17$
^ps5: netprobe 4 kq\.poll0 ok n=0$
^ps5: netprobe 4 kq\.write ok n=1$
^ps5: netprobe 4 kq\.event ok n=1 cookie=0x5a17 data=1 flags=0$
^ps5: netprobe 4 kq\.wake ok n=0 ms=\d+$
^ps5: netprobe 4 kq\.del ok rc=0$
^ps5: netprobe 4 kq\.release ok$
# step 5: socket upcall (arm, one byte runs the handler once with waitflag 1, clear, a second byte does not)
^ps5: netprobe 5 upcall\.socketpair ok fds=\d+,\d+$
^ps5: netprobe 5 upcall\.arm ok calls=0$
^ps5: netprobe 5 upcall\.fire ok calls=1 waitflag=1 arg_ok=1 so_ok=1$
^ps5: netprobe 5 upcall\.clear ok calls=1$
^ps5: netprobe 5 upcall\.release ok$
^ps5: netprobe done ok$
# no failing line anywhere (every failure line is `netprobe <n> <name> FAIL ...`, the last line of a failed run `netprobe done FAIL ...`)
!netprobe .* FAIL
