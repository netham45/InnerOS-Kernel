#!/bin/sh
# FreeBSD-side stand-in for the Venus server (test-only): stock virglrenderer 1.2.0 with ONE parity patch: its vtest shared-memory objects use the libc memfd_create
# (the upstream code calls the Linux syscall number, so on FreeBSD the server falls back to protocol 0 and a Venus guest cannot negotiate protocol 4).
# Plan 5.2 stand-in parity: the server code of the PS5 gpud (~/ps5_wayland gpu-server/core/patches 0001 host memory through SHM + VK_EXT_external_memory_host, 0002 safe
# teardown; applied verbatim to the pinned virglrenderer 1.2.0, sha256 in fixtures/venus_standin) so that a host-visible VkDeviceMemory is exported as a SHM fd, as on the
# PS5 (stock vkr needs Vulkan external-memory fds, which the FreeBSD lavapipe does not have).  gpud_limits.h there is an inert stand-in for the gpud's quota hooks.
# Builds /tmp/vgl/inst/bin/virgl_test_server (run it with LD_LIBRARY_PATH=/tmp/vgl/inst/lib).
set -ex
[ -n "$VENUS_REUSE" ] && [ -x /tmp/vgl/inst/bin/virgl_test_server ] && exit 0
env ASSUME_ALWAYS_YES=yes pkg install -y meson ninja pkgconf python3 py312-mako py312-pyyaml vulkan-headers libdrm libepoxy mesa-libs libepoll-shim virglrenderer vulkan-loader mesa-dri 2>&1 | tail -3
mkdir -p /tmp/vgl && cd /tmp/vgl
[ -f v.tar.gz ] || fetch -q -o v.tar.gz https://gitlab.freedesktop.org/virgl/virglrenderer/-/archive/1.2.0/virglrenderer-1.2.0.tar.gz
rm -rf virglrenderer-1.2.0 && tar xzf v.tar.gz
cd virglrenderer-1.2.0
SD="$(cd "$(dirname "$0")" && pwd)/venus_standin"
patch -p1 < "$SD/0001-in-process-host-memory.patch"
patch -p1 < "$SD/0002-safe-teardown.patch"
# S1 (dma-buf over SHM; ps5-wayland gpu-server/core/patches/0007, applied verbatim) and the test-only vtest side of it (0008: RESOURCE_IMPORT, GET_PARAM(RESOURCE_IMPORT)).
# VKR_NO_DMABUF=1 in the server's environment (PS5WL_VKR_NO_DMABUF) switches the emulation off: the stand-in then behaves as before S1.
patch -p1 < "$SD/0007-dmabuf-over-shm.patch"
patch -p1 < "$SD/0008-vtest-resource-import.patch"
# TEST-ONLY: the stand-in reports a GPU device type (lavapipe is a CPU device; the console's RADV is a GPU, and zink / device selection treat the two differently)
patch -p1 < "$SD/0009-standin-gpu-device-type.patch"
cp "$SD/gpud_limits.h" "$SD/gpud_host_memory.h" "$SD/memory_mask.h" src/venus/
# The vtest server's render-server proxy insists that a blob's SHM fd is EXACTLY blob_size long; the gpud's in-process path has no such check and vkr (0001) rounds
# host-pointer memory up to the import alignment, so a 4096-byte memory is a 16384-byte object.  At least blob_size is what every consumer needs (the core checks it too).
python3 - <<'PY'
p='src/proxy/proxy_context.c'
s=open(p).read()
a="   if (size != expected_size) {"
assert a in s
s=s.replace(a,"   if (size < expected_size) {",1)
open(p,'w').write(s)
PY
# FreeBSD stand-in parity patch (test-only, FreeBSD side): libc memfd_create instead of the Linux syscall number
python3 - <<'PY'
p='vtest/vtest_shm.c'
s=open(p).read()
a=s[s.index("static int memfd_create(const char *name, unsigned int flags)"):s.index("int vtest_new_shm")]
s=s.replace(a,"#ifndef __FreeBSD__\n"+a+"#endif\n")
s=s.replace("#include <sys/syscall.h>","#include <sys/syscall.h>\n#ifdef __FreeBSD__\n#include <sys/mman.h>\n#endif")
open(p,'w').write(s)
PY
meson setup build -Dvenus=true -Dtests=false -Dplatforms= -Dvideo=false -Drender-server=false -Dminigbm_allocation=false --prefix=/tmp/vgl/inst 2>&1 | tail -15
ninja -C build 2>&1 | tail -5
ninja -C build install 2>&1 | tail -3
ls /tmp/vgl/inst/bin
