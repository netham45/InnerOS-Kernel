# PS5 storage results — 2026-10-19

These stages executed on firmware 10.60 with a 16 KiB native page size. They did
not execute a Linux userspace ELF.

## Rootfs transfer

`artifacts/ps5/20261019T212818Z-rootfs-transfer/` records a complete 64 MiB
transfer from offset zero. The receiver fsynced each 4 MiB interval, verified
SHA-256
`36103d1ab822da22ecba9c032cad07a70227cd3618808d7eb4be1a512d204147`,
renamed the part file into `/data/lklfb-p5-rootfs.ext4`, flushed `/data`, and
exited zero. Receiver payload SHA-256 was
`41c1ec72b6868638150bbab8747d505d5e275727d469d6213cdf54347fd5d0af`.

## Initial boot and write

`artifacts/ps5/20261019T213001Z-rootfs-initial-fixed/` passed with payload exit
zero. LKL 6.12 booted with `mem=512M`, discovered the image as a 131072-sector
virtio block device, and mounted ext4 read/write as `/dev/vda`. The stage:

- changed its LKL root to the ext4 filesystem;
- listed 14 root entries, including `bin`, `etc`, `sbin`, `usr`, and `var`;
- read the exact 25 bytes from `/etc/lklfb-release`;
- created `/var/lklfb-storage-persist`, wrote 30 bytes, and fsynced it;
- escaped the image chroot, unmounted ext4, halted LKL, detached the disk, and
  performed the final native-file fsync/close.

The clean process started at `ru_maxrss=19856` KiB, reached 39648 KiB after
kernel start, and peaked at 44800 KiB after filesystem work plus 184 bounded
worker-pair mappings. Thus this run observed a 24944 KiB high-water increase
from native baseline, of which 5152 KiB appeared while the mapping/touch probe
was live. The probe touched 5888 KiB total (two 16 KiB pages per pair); `ru_maxrss`
is a high-water measurement, not an instantaneous RSS counter.

## Reboot persistence and capacity

`artifacts/ps5/20261019T213043Z-rootfs-persistence/` passed with payload exit
zero and payload SHA-256
`bd4d90a3455eea7dd5f9f9bf80b965246f8e260c3f43a4ae8860d6ee2d02b532`.
The next LKL boot read the exact persisted 30 bytes, then repeated clean
unmount, halt, detach, and final fsync/close.

With the live 512 MiB LKL reservation, 185 complete 32 MiB worker code-store
pairs succeeded before the next pair failed; that is 5920 MiB of worker alias
reservations. Each pair is one 16 MiB supervisor alias plus one 16 MiB runner
alias. The payload touched one native page in each alias, bounding the probe's
resident worker contribution to 5920 KiB. The 6 GiB planning formula that also
reserves 512 MiB for LKL gives 176 workers:

```text
floor((6144 - 512) / 32) = 176
```

Use 176 as the reservation-only upper bound, not a deployment target: actual
workers also need stacks, control mappings, libc/runner pages, and translated
code becomes resident. The console directly qualified the planned 60-worker
target. Actual translated-worker resident overhead remains unmeasured because
this storage stage intentionally created no worker and executed no Linux ELF.

The persistence run reported `ru_maxrss=211920` KiB at entry and unchanged
through halt. The loader's fork route can inherit a prior high-water value, so
that absolute number is not an instantaneous memory measurement; the clean
initial run above is the usable resident delta.

## Ubuntu PID1 image provisioning and transfer — 2026-10-21

`build/ps5/ubuntu/provision-manifest.json` records the immutable Canonical
source before and after provisioning at SHA-256
`4d43fde7f74e31cddcf1203d850d004d7792cfe603b6de1270eae731712c76c6`.
The mode-0600 disposable 4,294,967,296-byte copy has the same digest. The
2,097,152-byte FAT12 `CIDATA` image was built with the pinned FreeBSD 14.4
`makefs` and has SHA-256
`5e012e7561855aa9256691dd22b8d40aa0f19a8f4bd4d0e4ca5e4de3660f7f07`.
Its dedicated ED25519 key fingerprint is
`SHA256:ZobtWTbZWKIlzhj5dS98D2Hz4wE2SO49uvGZz/wfK1c`.

`artifacts/ps5/20261021T102914Z-ubuntu-transfer/` records both transfers from
offset zero with real `PASS` status:

- `/data/lklfb-ubuntu-rootfs.ext4`: 4,294,967,296 bytes sent; `/data` reported
  540,149,022,720 bytes available against 4,362,076,160 required including the
  64 MiB reserve; the receiver verified the canonical digest, renamed the part
  file, and exited zero.
- `/data/lklfb-ubuntu-cidata.img`: 2,097,152 bytes sent; `/data` reported
  534,796,500,992 bytes available against 69,206,016 required; the receiver
  verified the CIDATA digest, renamed the part file, and exited zero.

The final `_exit()` receiver build hashes are
`23bb79b6fff27d3513e858681df645129c430098851305d1a6e98e80bf94d377`
for rootfs and
`aea92ec2bae7812eb6d2210edf62556172c640bbed0ae21a6091105362cbba6c`
for CIDATA. `artifacts/ps5/20261021T103959Z-ubuntu-transfer/` records those
exact payloads independently reopening and hashing both installed targets,
reporting their complete logical lengths and compiled-in digests, and exiting
zero without retransmission. Both locked sessions recorded clean pre/post
process lists with no repository payload left running.
