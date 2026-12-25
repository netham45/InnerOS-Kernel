#!/bin/sh
# Slot-6 stock Kubuntu probe: a sealed private core plus host vrend/Zink/lavapipe.
# Usage: LKL_BLOB=build/.../lkl-core.bin sh scripts/core-virgl-kubuntu.sh up
#        sh scripts/core-virgl-kubuntu.sh down
# The guest image is never changed in place; slot down/reset discards its overlay.
# Build the blob with CORE_CFLAGS_EXTRA='-DLKL_GPU_STAGING=1 -DLKL_GPU_ZC_PRESENT=0': this host server maps no guest pages and has no presenter, so
# the console's values (core/include/lkl_target.h) refuse virgl here.
set -eu
cd /home/netham45/lkl-kernel
export KVM_KMOD_KEY=/home/netham45/lkl-freebsd/vm/id_ed25519
export SLOT_OWNER_RECORD=/home/netham45/lkl-kernel/artifacts/slot-owners.json
export SLOT_OWNER_NAME=WaylandBridge
export GFX_HOST_IMAGE=/root/klkl/gfx/kvmops-stock-kubuntu-12288m.img
python3 scripts/slot_owner_guard.py 6 WaylandBridge
case "${1:-}" in
    down)
        python3 scripts/kvm-kmod.py down --slot 6
        python3 scripts/kvm-kmod.py reset --slot 6
        rm -rf -- build/wb-virgl-frozen
        ;;
    up)
        : "${LKL_BLOB:?provide a sealed private dual-capset blob}"
        python3 scripts/kvm-kmod.py down --slot 6
        python3 scripts/kvm-kmod.py reset --slot 6
        LKL_SOURCE_TREE=${LKL_SOURCE_TREE:-build/wb-virgl-frozen}
        if [ ! -d "$LKL_SOURCE_TREE/kmod/lkl_loader" ]; then
            mkdir -p "$LKL_SOURCE_TREE"
            cp -a "$(dirname "$LKL_BLOB")/bundle/." "$LKL_SOURCE_TREE/"
            cp -a kmod "$LKL_SOURCE_TREE/"
        fi
        export LKL_BLOB LKL_SOURCE_TREE
        python3 - "$LKL_BLOB" "$LKL_SOURCE_TREE" <<'PY'
import importlib.util
import sys
from pathlib import Path
root = Path('/home/netham45/lkl-kernel')
spec = importlib.util.spec_from_file_location('wb_gfx', root / 'scripts/gfx/lkl-up.py')
gfx = importlib.util.module_from_spec(spec)
spec.loader.exec_module(gfx)
blob, source_tree = sys.argv[1:3]
blob_path = root / blob
if not blob_path.is_file() or not (blob_path.parent / 'bundle/manifest.json').is_file():
    raise SystemExit('missing sealed blob/bundle: ' + blob)
make_args = gfx.ci.make_args
def frozen_args(opts):
    args = make_args(opts)
    args.source_tree = source_tree
    return args
gfx.ci.make_args = frozen_args
boot_command = gfx.ci.k6.boot_command
def gpu_boot(*args, **kwargs):
    return boot_command(*args, **kwargs) + ' --no-oracle --gpu /var/run/lkl-desktop gpu-0 --gpu-virgl --gpu-scanout 1280x720@60'
gfx.ci.k6.boot_command = gpu_boot
harness = gfx.ci.harness
def stage_renderer(slot, host, argv, timeout=None):
    if argv[0] == 'sync':
        argv = [*argv, 'fixtures/venus_server_build.sh',
                *('fixtures/venus_standin/' + n for n in
                  ('0001-in-process-host-memory.patch', '0002-safe-teardown.patch',
                   '0007-dmabuf-over-shm.patch', '0008-vtest-resource-import.patch',
                   '0009-standin-gpu-device-type.patch', 'gpud_limits.h',
                   'gpud_host_memory.h', 'memory_mask.h')),
                *('tools/virgl-host/' + n for n in
                  ('server.sh', '0001-allow-gbm-free-surfaceless-egl.patch',
                   '0003-freebsd-venus-virgl-global.patch',
                   '0004-vtest-backing-and-transfer-errors.patch',
                   '0005-vtest-backing-mirror.patch',
                   '0006-vrend-skip-context-fence-export.patch',
                   '0011-vrend-restore-current-context-on-create-destroy.patch',
                   '0017-vrend-preserve-framebuffer-during-capset-query.patch',
                   '0024-vtest-failed-submit-closes-client.patch',
                   '0020-vrend-recognize-zink-buffer-storage.patch',
                   '0021-vtest-optional-internal-vrend-blob.patch',
                   '0022-vtest-virgl-coherent-host3d.patch',
                   '0023-vrend-persistent-buffer-transfer.patch',
                   '0024-vtest-big-staging-release.patch',
                   '0026-vrend-venus-shm-texture.patch',
                   '0027-vrend-wayland-r10g10b10x2-soft-layout.patch',
                   '0029-vrend-memory-lean-soft-import.patch',
                   '0030-vrend-retain-untyped-on-soft-fail.patch',
                   '0028-standin-venus-shm-import.patch'))]
    return harness(slot, host, argv, timeout)
gfx.ci.harness = stage_renderer
follower_command = gfx.ci.follower_command
def start_renderer(args, names):
    return (r'''cd /home/builder/lkl-kernel
sh tools/virgl-host/server.sh build >/tmp/wb-virgl-build.log 2>&1 || { cat /tmp/wb-virgl-build.log; exit 3; }
sh tools/virgl-host/server.sh start || exit 4
daemon -f -p /tmp/wb-first-frame.pid -o /tmp/wb-first-frame.log /bin/sh -c '
  while :; do
    status=$(/home/builder/lkl-kernel/build/wb-virgl-frozen/tools/lklctl/lklctl gpu stats 2>/dev/null)
    frames=${status#*sc_frames}
    frames=${frames#*:}
    frames=${frames%%,*}
    frames=${frames%\}}
    case "$frames" in
      ""|*[!0-9]*|0) ;;
      *) echo "$(date +%s) $status"; exit 0 ;;
    esac
    sleep 0.2
  done
' || exit 5
''' + follower_command(args, names))
gfx.ci.follower_command = start_renderer
boot_script = gfx.ci.boot_script
def measured_boot(args, names):
    return 'date +%s > /tmp/wb-virgl-boot-epoch; ' + boot_script(args, names)
gfx.ci.boot_script = measured_boot
management = gfx.ci.management
def renderer_management(slot, host, remote, timeout):
    result = management(slot, host, remote, 1200 if 'server.sh build' in remote else timeout)
    if 'server.sh build' in remote and result.returncode:
        raise SystemExit('renderer build/start failed: ' + (result.stdout + result.stderr)[-3000:])
    return result
gfx.ci.management = renderer_management
sys.argv = ['scripts/gfx/lkl-up.py', 'up', '--slot', '6', '--tier', '14',
            '--blob', blob, '--exploratory-test-blob',
            '--ssh-port', '2362']
raise SystemExit(gfx.main())
PY
        ;;
    *) echo 'usage: LKL_BLOB=... sh core-virgl-kubuntu.sh up|down' >&2; exit 2 ;;
esac
