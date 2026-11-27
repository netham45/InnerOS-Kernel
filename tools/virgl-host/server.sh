#!/bin/sh
# Run inside the FreeBSD 14 VM. Before build: sync fixtures/venus_server_build.sh,
# fixtures/venus_standin and tools/virgl-host from the workstation.
# Launch start/stop through management SSH, not kvm-kmod.py run: its command
# timeout waits for daemon descendants and kills this persistent server.
set -eu
BASE=/home/builder/lkl-kernel
PATCH=$BASE/tools/virgl-host/0001-allow-gbm-free-surfaceless-egl.patch
GLOBAL_PATCH=$BASE/tools/virgl-host/0003-freebsd-venus-virgl-global.patch
BACKING_PATCH=$BASE/tools/virgl-host/0004-vtest-backing-and-transfer-errors.patch
MIRROR_PATCH=$BASE/tools/virgl-host/0005-vtest-backing-mirror.patch
FENCE_PATCH=$BASE/tools/virgl-host/0006-vrend-skip-context-fence-export.patch
CONTEXT_RESTORE_PATCH=$BASE/tools/virgl-host/0011-vrend-restore-current-context-on-create-destroy.patch
CAPSET_FBO_PATCH=$BASE/tools/virgl-host/0017-vrend-preserve-framebuffer-during-capset-query.patch
FAILED_SUBMIT_PATCH=$BASE/tools/virgl-host/0024-vtest-failed-submit-closes-client.patch
WB_0020_VREND_RECOGNIZE_ZINK_BUFFER_STORAGE_PATCH=$BASE/tools/virgl-host/0020-vrend-recognize-zink-buffer-storage.patch
WB_0021_VTEST_OPTIONAL_INTERNAL_VREND_BLOB_PATCH=$BASE/tools/virgl-host/0021-vtest-optional-internal-vrend-blob.patch
WB_0022_VTEST_VIRGL_COHERENT_HOST3D_PATCH=$BASE/tools/virgl-host/0022-vtest-virgl-coherent-host3d.patch
WB_0023_VREND_PERSISTENT_BUFFER_TRANSFER_PATCH=$BASE/tools/virgl-host/0023-vrend-persistent-buffer-transfer.patch
WB_0024_VTEST_BIG_STAGING_RELEASE_PATCH=$BASE/tools/virgl-host/0024-vtest-big-staging-release.patch
WB_0026_VREND_VENUS_SHM_TEXTURE_PATCH=$BASE/tools/virgl-host/0026-vrend-venus-shm-texture.patch
WB_0027_VREND_WAYLAND_R10G10B10X2_SOFT_LAYOUT_PATCH=$BASE/tools/virgl-host/0027-vrend-wayland-r10g10b10x2-soft-layout.patch
WB_0029_VREND_MEMORY_LEAN_SOFT_IMPORT_PATCH=$BASE/tools/virgl-host/0029-vrend-memory-lean-soft-import.patch
WB_0030_VREND_RETAIN_UNTYPED_ON_SOFT_FAIL_PATCH=$BASE/tools/virgl-host/0030-vrend-retain-untyped-on-soft-fail.patch
WB_0028_STANDIN_VENUS_SHM_IMPORT_PATCH=$BASE/tools/virgl-host/0028-standin-venus-shm-import.patch
SOCKET=/var/run/lkl-desktop/gpu-0
PIDFILE=/tmp/virgl_test_server.pid
LOG=/tmp/virgl_test_server.log
case "${1:-}" in
build)
    sh "$BASE/fixtures/venus_server_build.sh"
    cd /tmp/vgl/virglrenderer-1.2.0
    if ! test -f .wb-surfaceless; then
        patch -p1 < "$PATCH"
        touch .wb-surfaceless
    fi
    if ! test -f .wb-global-virgl; then
        patch -p1 < "$GLOBAL_PATCH"
        touch .wb-global-virgl
    fi
    if ! test -f .wb-backing; then
        patch -p1 < "$BACKING_PATCH"
        touch .wb-backing
    fi
    if ! test -f .wb-backing-mirror; then
        patch -p1 < "$MIRROR_PATCH"
        touch .wb-backing-mirror
    fi
    if ! test -f .wb-context-fence; then
        patch -p1 < "$FENCE_PATCH"
        touch .wb-context-fence
    fi
    if ! test -f .wb-context-restore; then
        patch -p1 < "$CONTEXT_RESTORE_PATCH"
        touch .wb-context-restore
    fi
    if ! test -f .wb-capset-fbo; then
        patch -p1 < "$CAPSET_FBO_PATCH"
        touch .wb-capset-fbo
    fi
    if ! test -f .wb-0020-vrend-recognize-zink-buffer-storage; then
        patch -p1 < "$WB_0020_VREND_RECOGNIZE_ZINK_BUFFER_STORAGE_PATCH"
        touch .wb-0020-vrend-recognize-zink-buffer-storage
    fi
    if ! test -f .wb-0021-vtest-optional-internal-vrend-blob; then
        patch -p1 < "$WB_0021_VTEST_OPTIONAL_INTERNAL_VREND_BLOB_PATCH"
        touch .wb-0021-vtest-optional-internal-vrend-blob
    fi
    if ! test -f .wb-0022-vtest-virgl-coherent-host3d; then
        patch -p1 < "$WB_0022_VTEST_VIRGL_COHERENT_HOST3D_PATCH"
        touch .wb-0022-vtest-virgl-coherent-host3d
    fi
    if ! test -f .wb-0023-vrend-persistent-buffer-transfer; then
        patch -p1 < "$WB_0023_VREND_PERSISTENT_BUFFER_TRANSFER_PATCH"
        touch .wb-0023-vrend-persistent-buffer-transfer
    fi
    if ! test -f .wb-failed-submit-closes-client; then
        patch -p1 < "$FAILED_SUBMIT_PATCH"
        touch .wb-failed-submit-closes-client
    fi
    if ! test -f .wb-0024-vtest-big-staging-release; then
        patch -p1 < "$WB_0024_VTEST_BIG_STAGING_RELEASE_PATCH"
        touch .wb-0024-vtest-big-staging-release
    fi
    if ! test -f .wb-0026-vrend-venus-shm-texture; then
        patch -p1 < "$WB_0026_VREND_VENUS_SHM_TEXTURE_PATCH"
        touch .wb-0026-vrend-venus-shm-texture
    fi
    if ! test -f .wb-0027-vrend-wayland-r10g10b10x2-soft-layout; then
        patch -p1 < "$WB_0027_VREND_WAYLAND_R10G10B10X2_SOFT_LAYOUT_PATCH"
        touch .wb-0027-vrend-wayland-r10g10b10x2-soft-layout
    fi
    if ! test -f .wb-0029-vrend-memory-lean-soft-import; then
        patch -p1 < "$WB_0029_VREND_MEMORY_LEAN_SOFT_IMPORT_PATCH"
        touch .wb-0029-vrend-memory-lean-soft-import
    fi
    if ! test -f .wb-0030-vrend-retain-untyped-on-soft-fail; then
        patch -p1 < "$WB_0030_VREND_RETAIN_UNTYPED_ON_SOFT_FAIL_PATCH"
        touch .wb-0030-vrend-retain-untyped-on-soft-fail
    fi
    if ! test -f .wb-0028-standin-venus-shm-import; then
        patch -p1 < "$WB_0028_STANDIN_VENUS_SHM_IMPORT_PATCH"
        touch .wb-0028-standin-venus-shm-import
    fi
    meson setup build --reconfigure -Dplatforms=egl
    ninja -C build
    ninja -C build install
    ;;
start)
    if test -f "$PIDFILE"; then
        old=$(cat "$PIDFILE")
        case "$old" in *[!0-9]*|'') exit 1 ;; esac
        case "$(ps -p "$old" -o command 2>/dev/null || :)" in
            *'/tmp/vgl/inst/bin/virgl_test_server'\ *"--socket-path $SOCKET"*) kill "$old"; sleep 1 ;;
        esac
    fi
    mkdir -p /var/run/lkl-desktop
    rm -f "$SOCKET"
    daemon -f -p "$PIDFILE" -o "$LOG" env LD_LIBRARY_PATH=/tmp/vgl/inst/lib \
        MESA_LOADER_DRIVER_OVERRIDE=zink \
        GALLIUM_DRIVER=zink LIBGL_ALWAYS_SOFTWARE=true \
        VK_ICD_FILENAMES=/usr/local/share/vulkan/icd.d/lvp_icd.x86_64.json \
        EGL_PLATFORM=surfaceless \
        /tmp/vgl/inst/bin/virgl_test_server \
        --use-egl-surfaceless --venus --no-fork --multi-clients \
        --socket-path "$SOCKET"
    sleep 2
    if ! kill -0 "$(cat "$PIDFILE")" 2>/dev/null || ! test -S "$SOCKET"; then
        cat "$LOG"
        exit 1
    fi
    printf 'pid=%s socket=%s log=%s\n' "$(cat "$PIDFILE")" "$SOCKET" "$LOG"
    ;;
stop)
    if test -f "$PIDFILE"; then
        old=$(cat "$PIDFILE")
        case "$old" in *[!0-9]*|'') exit 1 ;; esac
        case "$(ps -p "$old" -o command 2>/dev/null || :)" in
            *'/tmp/vgl/inst/bin/virgl_test_server'\ *"--socket-path $SOCKET"*) kill "$old" ;;
        esac
        rm -f "$PIDFILE"
    fi
    ;;
*) echo "usage: sh $0 build|start|stop" >&2; exit 2 ;;
esac
