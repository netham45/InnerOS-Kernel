# P3 console ladder: the first Linux user program on the PS5

Owner: Ps5Core. One resident loader process per boot (Ps5Loader), a rung only when what it covers changed; stop at the first unexpected value. Evidence behind each rung:
`docs/ps5_p3/blk_readiness.md` (root disk), `docs/ps5_p3/endpoint_readiness.md` (endpoint chain), `docs/ps5_ad/e27.md` (traps/signals), `docs/ps5_p3/rootfs.md` (the image).

| step | what | flag / recipe | needs | expected | covers |
|---|---|---|---|---|---|
| P3-0 | quartet kernel BOOT+HALT | `core:3:mib=64` (done, m3s) | m3s | Linux boot lines, HALT clean | the Linux-side quartet kernel inside the blob |
| P3-1 | kproc descriptor/credential look + one /dev/null fd | `core:2:blkprobe` (stage 2 flag 0x400) | m3t | ring `blkprobe L0-a/L0-b ...`: `cr_authid`, `p_flag & 4`, table slots in use, `kern_close rc 0` | R2 (close gate for fd 0..2), fget/finstall/fdrop counts |
| P3-2..4 | endpoint kernel probes without Linux | stage 6 rungs 1,2,3,4,41,5,7 (`core:6:rung=N`, `docs/ps5_p3/epladder.md`) | m3v | per rung ring lines | vmspace_exec/free, vm_map_*, pmap on an exec'd pmap, kern_sigaction scratch (F1), fpu |
| P3-5 | disk read-only, no mount | app `ps5wl_probe_boot_root(path, 64, PS5WL_ROOT_DISK_ONLY)` after payload `core:2:prepare` + app stage 5 ATTACH | root.img on /data | `virtio_blk ... [vda]`, no I/O error | first real file read through kern_preadv with a kernel uio |
| P3-6 | read-only ext4 root | `PS5WL_ROOT_MOUNT_RO` | same | `EXT4-fs (vda): mounted ... ro` | sustained reads |
| P3-7 | read-write root (scratch copy) | `PS5WL_ROOT_MOUNT_RW` | scratch copy | `mounted ... r/w`, `blk_write_ops>0 blk_flush_ops>0` | kern_pwritev, first kern_fsync |
| P3-8 | PID 1 = static ELF | `PS5WL_ROOT_INIT` + `ps5wl_probe_log` | F1/F2 fixes, stage-6 rungs green | `P3: ... ok` lines, `P3: DONE`, PID 1 power-off = orderly halt | the first Linux user process: exec, first user #PF -> sv_trap -> Linux -> projector (quartet), syscalls, exit |
| P3-9 | fault delivery (E27) | root-faults.img (`fixtures/ps5/p3_faults.c`) | P3-8 | `P3F: ... signo/code/addr/trapno/err/cr2` per case (`docs/ps5_ad/e27.md` section 8) | sv_trap + sv_sendsig routes |

Prepare/attach order for every app step: payload `core:2:prepare` (kproc, seven CFI routes: the six vector/ctl routes and the socket-upcall route) -> the app: ml_attach, stage 5 ATTACH|BIND, the recipe call, optional HALT/DETACH, exit (a BIND-ed app that exits with the guest running is stopped by the process_exit handler; console-proven) -> payload `core:2` FINI.
