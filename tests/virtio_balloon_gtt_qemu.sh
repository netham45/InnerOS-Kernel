#!/bin/sh
# Runtime test of the guest virtio-balloon driver's GTT mode (kernel/drivers/virtio/virtio_balloon.c, VIRTIO_BALLOON_F_LKL_GTT) in a REAL kernel against QEMU's virtio-balloon.
#
#   tests/virtio_balloon_gtt_qemu.sh WORKDIR     (kvmhost: gcc, make, flex, bison, libelf-dev, libssl-dev, curl, python3, qemu-system-x86_64, /dev/kvm; WORKDIR on a big RAM disk)
#
# The overlay driver is dropped into the stock v6.12 tree (the LKL tree's base) and built for x86_64 with lockdep, atomic-sleep checks and page poisoning.  QEMU's balloon does not offer the vendor
# feature, so gtt-test.patch (test build only) adds a module parameter that turns the mode on: virtio_balloon.gtt=1 is the host offering F_LKL_GTT, virtio_balloon.gtt=0 is the stock behaviour.  The same kernel
# runs both.  The guest (init.c) has 2 GiB of RAM, 640 MiB of it a patterned anonymous hog and a 256 MiB swap disk, and the host (drive.py) asks QEMU's balloon to leave the guest 1536 MiB, then 200 MiB (more than the guest can give).
# GTT mode must reach the first target, keep MemTotal (the pages are used RAM, not missing RAM), hurt nothing (hog data, no OOM kill, no warning), and give everything back.  In the over-ask a churn thread keeps the guest's free memory in
# scattered single pages while the balloon inflates; the inflation must stop at the guest's headroom (MemAvailable stays above 80 % of max(10 % of RAM, 384 MiB)) and the guest's own 4096 order-3 GFP_KERNEL allocations (the fork
# that got Steam OOM-killed in a SotTR run; the test build's o3 parameter, gtt-test.patch) must all succeed.  GTT_MUTANT_SED edits the driver first (the mutation tests), GTT_MODES=1 skips the stock run.
# The stock mode's numbers are printed beside it, and its MemTotal accounting is checked too.
# Measured (2 GiB guest, 4096 and 6000 order-3 pages): with the headroom guard removed the guest dies ("Kernel panic - System is deadlocked on memory", the OOM kill of its only task); with only the unmovable-GFP and no-single-page
# changes removed (guard kept) it still passes, so this workload proves the guard and does NOT show the benefit of those two changes (a guest this size keeps its free memory in large blocks above the guard).
set -eu
W=${1:?usage: virtio_balloon_gtt_qemu.sh WORKDIR}
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/.." && pwd)
mkdir -p "$W"
cd "$W"
if [ ! -f linux/Makefile ]; then
	mkdir -p linux
	curl -sSL https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-6.12.tar.xz | tar -xJ -C linux --strip-components=1
fi
cp "$ROOT/kernel/drivers/virtio/virtio_balloon.c" linux/drivers/virtio/virtio_balloon.c
[ -n "${GTT_MUTANT_SED:-}" ] && sed -i "$GTT_MUTANT_SED" linux/drivers/virtio/virtio_balloon.c
# The overlay's mm/page_io.c counts the swap disk's reads for the driver's vendor statistic; the stock tree gets the bare counter.
grep -q lkl_disk_swapin_pages linux/mm/page_io.c || printf 'atomic_long_t lkl_disk_swapin_pages;\n' >> linux/mm/page_io.c
(cd linux && patch -p1 -N < "$HERE/virtio_balloon_gtt_qemu/gtt-test.patch")
cd linux
[ -f ../build-gtt/.config ] || {
	mkdir -p ../build-gtt
	make O=../build-gtt ARCH=x86_64 defconfig
	scripts/config --file ../build-gtt/.config -e DEBUG_KERNEL -e PROVE_LOCKING -e LOCKDEP -e DEBUG_ATOMIC_SLEEP -e DEBUG_MUTEXES -e DEBUG_SPINLOCK -e DEBUG_LOCK_ALLOC \
		-e MEMCG -e VIRTIO_PCI -e VIRTIO_BALLOON -e VIRTIO_BLK -e BLOCK -e SWAP -e BLK_DEV_INITRD -e DEVTMPFS -e DEVTMPFS_MOUNT -e SERIAL_8250 -e SERIAL_8250_CONSOLE \
		-e DEBUG_PAGEALLOC -e PAGE_POISONING -d BALLOON_COMPACTION -d RUST -d MODULES -d DEBUG_INFO_BTF -d DEBUG_INFO_DWARF5 -e DEBUG_INFO_NONE -d WERROR
	make O=../build-gtt ARCH=x86_64 olddefconfig
}
make O=../build-gtt ARCH=x86_64 -j"$(nproc)" bzImage
cd ..
mkdir -p initroot-gtt
gcc -O1 -static -pthread -Wall -Wextra "$HERE/virtio_balloon_gtt_qemu/init.c" -o initroot-gtt/init
(cd initroot-gtt && find . | cpio -o -H newc 2>/dev/null | gzip) > initrd-gtt.gz
rc=0
for mode in ${GTT_MODES:-1 0}; do
	rm -f swap.img
	truncate -s 256M swap.img
	echo "=== gtt=$mode"
	python3 "$HERE/virtio_balloon_gtt_qemu/drive.py" "$mode" build-gtt/arch/x86/boot/bzImage initrd-gtt.gz "$PWD/swap.img" --target-mib 1536 --ram-mib 2048 > "run-gtt$mode.log" 2>&1 || rc=1
	cat "run-gtt$mode.log"
done
exit $rc
