#!/bin/sh
# Runtime test of the guest virtio-gpu driver's lazy backing (kernel/drivers/gpu/drm/virtio/virtgpu_object.c) in a REAL kernel against QEMU's virtio-gpu.
#
#   tests/virtgpu_lazy_qemu.sh WORKDIR        (kvmhost: gcc, make, flex, bison, libelf-dev, libssl-dev, libdrm-dev, curl, qemu-system-x86_64, /dev/kvm; WORKDIR on a big RAM disk)
#
# The overlay is written against Linux 6.12 (the LKL tree's base), so the driver directory is dropped into the stock v6.12 tree and built for x86_64 with lockdep, atomic-sleep checks and page poisoning.
# QEMU's non-GL virtio-gpu cannot create virgl resources and the host has no GPU for the GL one, so lazy-2d.patch (the only change, test build only) makes the 2D resources the ioctl can create lazy as
# well: they go through the same driver code (create without pages, the ensure/backing helpers, the GEM pin / vmap / mmap hooks, the transfer ioctl, free).  QEMU is the oracle: it refuses a transfer
# for a resource without backing and a second ATTACH_BACKING for one that has it, and the guest logs each refusal as "response 0x12xx".  init.c is PID 1: it checks the guest's pinned memory
# (Unevictable) at each step, races the first use of a resource from 8 threads, and fails on any DRM response error, WARNING, BUG, lockdep or poison report in /dev/kmsg.
set -eu
W=${1:?usage: virtgpu_lazy_qemu.sh WORKDIR}
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/.." && pwd)
mkdir -p "$W"
cd "$W"
if [ ! -f linux/Makefile ]; then
	mkdir -p linux
	curl -sSL https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-6.12.tar.xz | tar -xJ -C linux --strip-components=1
fi
rsync -a --exclude='*.o' "$ROOT/kernel/drivers/gpu/drm/virtio/" linux/drivers/gpu/drm/virtio/
cp "$ROOT/kernel/arch/lkl/include/asm/virtgpu_export.h" linux/arch/x86/include/asm/    # the one LKL header the overlay's virtgpu_vram.c includes
(cd linux && patch -p1 -N < "$HERE/virtgpu_lazy_qemu/lazy-2d.patch" || true)
cd linux
[ -f ../build/.config ] || {
	mkdir -p ../build
	make O=../build ARCH=x86_64 defconfig
	scripts/config --file ../build/.config -e DEBUG_KERNEL -e PROVE_LOCKING -e LOCKDEP -e DEBUG_ATOMIC_SLEEP -e DEBUG_MUTEXES -e DEBUG_SPINLOCK -e DEBUG_WW_MUTEX_SLOWPATH \
		-e DEBUG_LOCK_ALLOC -e DRM -e DRM_VIRTIO_GPU -e DRM_KMS_HELPER -e VIRTIO_PCI -e BLK_DEV_INITRD -e DEVTMPFS -e DEVTMPFS_MOUNT -e SERIAL_8250 -e SERIAL_8250_CONSOLE \
		-e DEBUG_PAGEALLOC -e PAGE_POISONING -e UDMABUF -d RUST -d MODULES -d DEBUG_INFO_BTF -d DEBUG_INFO_DWARF5 -e DEBUG_INFO_NONE -d WERROR
	make O=../build ARCH=x86_64 olddefconfig
}
make O=../build ARCH=x86_64 -j"$(nproc)" bzImage
cd ..
mkdir -p initroot
gcc -O1 -static -pthread -Wall -Wextra -I/usr/include/libdrm "$HERE/virtgpu_lazy_qemu/init.c" -o initroot/init
(cd initroot && find . | cpio -o -H newc 2>/dev/null | gzip) > initrd.gz
timeout 300 qemu-system-x86_64 -enable-kvm -cpu host -m 1G -smp 4 -kernel build/arch/x86/boot/bzImage -initrd initrd.gz \
	-append "console=ttyS0 panic=-1 loglevel=4 init=/init" -nographic -no-reboot -device virtio-gpu-pci -d guest_errors -D qemu.log | tee run.log
grep -q '^RESULT pass' run.log
