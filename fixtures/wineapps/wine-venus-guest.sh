#!/bin/sh
# Guest side of scripts/core-wine-venus.py: STOCK Wine 11 (upstream WoW64 tarball, /opt/wine-wow64) on the Wayland driver, presenting to the bridge's ps5wl socket through Venus.
# No Mesa / Vulkan / DXVK / vkd3d environment variable and no configuration file: the DXVK / vkd3d-proton DLLs are native overrides recorded in the prefix registry (what winecfg does).
# Usage: wine-venus-guest.sh tools | install | env | capture OUT.ppm | click X Y | wine-run CMD... | down
OUTER=${OUTER:-/run/lkl-bridge/ps5wl-0}
export XDG_RUNTIME_DIR=/tmp/wvrt
mkdir -p "$XDG_RUNTIME_DIR"; chmod 700 "$XDG_RUNTIME_DIR"
W=${WINE_BIN:-/opt/wine-stable/bin}
HV=$HOME/.wine/drive_c/Heaven/bin
case "$1" in
tools)
    mkdir -p /tmp/wlt && cd /tmp/wlt || exit 1
    cp /tmp/wlc-src.c wl_capture.c; cp /tmp/wl_click.c wl_click.c
    cp /tmp/wlr-screencopy-unstable-v1.xml /tmp/wlr-virtual-pointer-unstable-v1.xml .
    for x in wlr-screencopy-unstable-v1 wlr-virtual-pointer-unstable-v1; do
        wayland-scanner client-header $x.xml $x-client-protocol.h && wayland-scanner private-code $x.xml $x-protocol.c || exit 1
    done
    gcc -O2 -Wall wl_capture.c wlr-screencopy-unstable-v1-protocol.c -o /tmp/wl_capture -lwayland-client &&
    gcc -O2 -Wall wl_click.c wlr-virtual-pointer-unstable-v1-protocol.c -o /tmp/wl_click -lwayland-client && echo tools-built
    ;;
install)
    if [ "$WINE_FLAVOR" = distro ]; then
        :   # the distribution's own wine package (installed by the gate), only the DXVK pin below is fetched
    elif [ "$WINE_FLAVOR" = dev ]; then
        # DEV AID, not the acceptance Wine: the upstream-source vanilla Wine 11.0 WoW64 build of Kron4ek/Wine-Builds (a 64-bit loader only: it does not need the second TLS slot of the WineHQ package)
        f=wine-11.0-amd64-wow64.tar.xz
        [ -d /opt/wine-11.0-amd64-wow64 ] || { curl -fsSL -o /tmp/$f https://github.com/Kron4ek/Wine-Builds/releases/download/11.0/$f && [ "$(sha256sum /tmp/$f | cut -c1-64)" = 39574efa1132c3ca0d5c77dd2eddbe4a49cca0d6cc2c290ff4924493a1c40314 ] && sudo tar xf /tmp/$f -C /opt || { echo "dev wine fetch failed"; exit 1; }; }
    elif [ ! -x /opt/wine-stable/bin/wine64 ] && [ ! -x /opt/wine-stable/bin/wine ] || ! dpkg -s winehq-stable >/dev/null 2>&1; then
        sudo dpkg --add-architecture i386
        sudo mkdir -pm755 /etc/apt/keyrings
        sudo curl -fsSL -o /etc/apt/keyrings/winehq-archive.key https://dl.winehq.org/wine-builds/winehq.key || { echo "winehq key failed"; exit 1; }
        sudo curl -fsSL -o /etc/apt/sources.list.d/winehq-noble.sources https://dl.winehq.org/wine-builds/ubuntu/dists/noble/winehq-noble.sources || { echo "winehq sources failed"; exit 1; }
        ok=0; for i in 1 2 3; do sudo apt-get -o APT::Update::Error-Mode=any update > /tmp/winehq-update.log 2>&1 && { ok=1; break; }; sleep 20; done; [ $ok = 1 ] || { echo "winehq apt update failed"; exit 1; }
        sudo env DEBIAN_FRONTEND=noninteractive apt-get install -y --install-recommends winehq-stable mesa-vulkan-drivers:i386 libvulkan1:i386 > /tmp/winehq-install.log 2>&1 || { echo "winehq install failed"; tail -5 /tmp/winehq-install.log; exit 1; }
    fi
    command -v dpkg > /dev/null && dpkg -s winehq-stable | grep -E "^(Package|Version)"
    fetch() { # url sha256 file
        [ -s "$3" ] && [ "$(sha256sum "$3" | cut -c1-64)" = "$2" ] && return 0
        curl -fsSL -A 'Mozilla/5.0' -o "$3" "$1" && [ "$(sha256sum "$3" | cut -c1-64)" = "$2" ]
    }
    # DXVK 2.5.3 for the Heaven rows (the same build as the llvmpipe numbers of artifacts/wineapps/HEAVEN-RESULTS.md); vkd3d-proton from sources.lock.json
    fetch https://github.com/doitsujin/dxvk/releases/download/v2.5.3/dxvk-2.5.3.tar.gz d8e6ef7d1168095165e1f8a98c7d5a4485b080467bb573d2a9ef3e3d79ea1eb8 /tmp/dxvk-2.5.3.tgz || { echo "dxvk fetch failed"; exit 1; }
    sudo tar xzf /tmp/dxvk-2.5.3.tgz -C /opt
    fetch "$VKD3D_URL" "$VKD3D_SHA256" /tmp/vkd3d-proton.tar.zst || { echo "vkd3d fetch failed"; exit 1; }
    sudo tar --zstd -xf /tmp/vkd3d-proton.tar.zst -C /opt
    ls /opt | tr '\n' ' '; echo
    echo wine-installed
    ;;
env)
    # the prefix is created by the first Wine run on the Wayland driver (no DISPLAY): nothing else is set
    WAYLAND_DISPLAY=$OUTER WINEDEBUG=-all,+err $W/wine --version
    ;;
prefix)
    # the prefix of the user (default location), created on the Wayland driver; Gecko/Mono prompts off by registry (what winecfg's DLL tab does)
    export WAYLAND_DISPLAY=$OUTER WINEDEBUG=-all,+err
    [ -d "$HOME/.wine/drive_c/windows" ] || timeout 900 $W/wine wineboot --init > /tmp/wineboot.log 2>&1 < /dev/null
    $W/wineserver -w
    for d in mscoree mshtml; do $W/wine reg add 'HKCU\Software\Wine\DllOverrides' /v $d /d '' /f > /dev/null 2>&1; done
    $W/wine reg query 'HKCU\Software\Wine\Drivers' 2>&1 | head -3
    $W/wine --version; echo prefix-ready
    ;;
overrides)
    # overrides FAMILY (dxvk|vkd3d|none): DLL overrides in the prefix registry, DLLs copied next to the application or into system32
    export WAYLAND_DISPLAY=$OUTER WINEDEBUG=-all,+err
    case "$2" in
    dxvk) for d in d3d11 dxgi d3d10core; do $W/wine reg add 'HKCU\Software\Wine\DllOverrides' /v $d /d native,builtin /f > /dev/null 2>&1; done ;;
    vkd3d) for d in d3d12 d3d12core dxgi; do $W/wine reg add 'HKCU\Software\Wine\DllOverrides' /v $d /d native,builtin /f > /dev/null 2>&1; done ;;
    none) for d in d3d11 dxgi d3d10core d3d12 d3d12core; do $W/wine reg delete 'HKCU\Software\Wine\DllOverrides' /v $d /f > /dev/null 2>&1; done ;;
    esac
    $W/wineserver -w; echo "overrides $2"
    ;;
heaven-install)
    export WAYLAND_DISPLAY=$OUTER WINEDEBUG=-all,+err
    cd /tmp || exit 1
    [ -s heaven-setup.exe ] || curl -fsSL -A 'Mozilla/5.0' -o heaven-setup.exe https://assets.unigine.com/d/Unigine_Heaven-4.0.exe || { echo "heaven download failed"; exit 3; }
    echo "heaven installer bytes=$(stat -c %s heaven-setup.exe) sha256=$(sha256sum heaven-setup.exe | cut -c1-64)"
    [ -f "$HV/Heaven.exe" ] || { timeout 900 $W/wine heaven-setup.exe /VERYSILENT /SP- /SUPPRESSMSGBOXES /NORESTART '/DIR=C:\Heaven' > /tmp/heaven-install.log 2>&1 < /dev/null; $W/wineserver -w; }
    [ -f "$HV/Heaven.exe" ] && echo heaven-installed || echo "heaven-install-FAILED"
    ;;
heaven)
    # heaven API [SECONDS]: start Heaven 4.0 windowed 1280x720 (API direct3d11|direct3d9), leave it running; the driver clicks Benchmark and reads the panel
    export WAYLAND_DISPLAY=$OUTER WINEDEBUG=-all,+err
    cd "$HV" || exit 1
    case "$2" in direct3d11) cp /opt/dxvk-2.5.3/x32/d3d11.dll /opt/dxvk-2.5.3/x32/dxgi.dll /opt/dxvk-2.5.3/x32/d3d10core.dll "$HV/" ;; esac
    ( timeout 3000 $W/wine Heaven.exe -video_app "$2" -project_name Heaven -data_path ../ -engine_config ../data/heaven_4.0.cfg -system_script heaven/unigine.cpp -sound_app null \
        -extern_define ,RELEASE,LANGUAGE_EN,QUALITY_HIGH,TESSELLATION_DISABLED -extern_plugin ,GPUMonitor -video_mode -1 -video_width 1280 -video_height 720 -video_fullscreen 0 -video_multisample 0 \
        > /tmp/heaven-run.out 2>&1 < /dev/null & )
    echo heaven-started
    ;;
vkd3d-build)
    # vkd3d-proton's own test suite (tests/d3d12.c) from the pinned tag, cross-built with mingw-w64 (the tag's submodules are fetched with it); widl comes from the installed Wine
    sudo env DEBIAN_FRONTEND=noninteractive apt-get install -y git meson ninja-build glslang-tools gcc-mingw-w64-x86-64-posix g++-mingw-w64-x86-64-posix > /tmp/vkd3d-apt.log 2>&1 || { echo "vkd3d build deps failed"; tail -3 /tmp/vkd3d-apt.log; exit 1; }
    sudo update-alternatives --set x86_64-w64-mingw32-gcc /usr/bin/x86_64-w64-mingw32-gcc-posix > /dev/null 2>&1
    sudo update-alternatives --set x86_64-w64-mingw32-g++ /usr/bin/x86_64-w64-mingw32-g++-posix > /dev/null 2>&1
    rm -rf /tmp/vkd3d-src && git clone --depth 1 --branch "v$VKD3D_VERSION" --recurse-submodules --shallow-submodules https://github.com/HansKristian-Work/vkd3d-proton.git /tmp/vkd3d-src > /tmp/vkd3d-clone.log 2>&1 || { echo "vkd3d clone failed"; tail -3 /tmp/vkd3d-clone.log; exit 1; }
    # Ubuntu 24.04's mingw-w64 (11.0.1) predates PATHCCH_NONE (used once in libs/vkd3d-common/platform.c): its value (0) is defined on the command line, no source change
    cd /tmp/vkd3d-src && PATH=/opt/wine-stable/bin:$PATH meson setup --cross-file build-win64.txt --buildtype release -Denable_tests=true '-Dc_args=-DPATHCCH_NONE=0' /tmp/vkd3d-build > /tmp/vkd3d-meson.log 2>&1 || { echo "meson failed"; tail -8 /tmp/vkd3d-meson.log; exit 1; }
    PATH=/opt/wine-stable/bin:$PATH ninja -j2 -C /tmp/vkd3d-build tests/d3d12.exe tests/d3d12.exe > /tmp/vkd3d-ninja.log 2>&1 || { echo "ninja failed"; tail -8 /tmp/vkd3d-ninja.log; exit 1; }
    ls -l /tmp/vkd3d-build/tests/d3d12.exe && echo vkd3d-tests-built
    ;;
stock-check)
    # stock WineHQ 11.0, nothing set: it starts (no "Cannot allocate TLS block"), prefix creation answers the Mono/Gecko dialog by registry (a harness step), a 32-bit command runs
    unset WAYLAND_DISPLAY DISPLAY
    $W/wine --version
    WINEDLLOVERRIDES="mscoree,mshtml=" timeout 900 $W/wine wineboot --init > /tmp/wineboot.log 2>&1 < /dev/null; echo "wineboot rc=$?"
    $W/wineserver -w
    timeout 300 $W/wine cmd /c ver 2>&1 | tr -d '\r' | grep -i "version"
    ;;
heaven-install-xvfb)
    # the 32-bit Windows installer of Heaven 4.0 under stock WineHQ on Xvfb (a 32-bit PE: the old-style i386 loader)
    unset WAYLAND_DISPLAY; export DISPLAY=:78
    pgrep -x Xvfb > /dev/null || { rm -f /tmp/.X11-unix/X78 /tmp/.X78-lock; (setsid Xvfb :78 -screen 0 1280x1024x24 -nolisten tcp +extension GLX > /tmp/xvfb.log 2>&1 &); sleep 3; }
    cd /tmp || exit 1
    [ -s heaven-setup.exe ] || curl -fsSL -A 'Mozilla/5.0' -o heaven-setup.exe https://assets.unigine.com/d/Unigine_Heaven-4.0.exe || { echo "heaven download failed"; exit 3; }
    echo "heaven installer bytes=$(stat -c %s heaven-setup.exe) sha256=$(sha256sum heaven-setup.exe | cut -c1-64)"
    [ -f "$HV/Heaven.exe" ] || { timeout 900 $W/wine heaven-setup.exe /VERYSILENT /SP- /SUPPRESSMSGBOXES /NORESTART '/DIR=C:\\Heaven' > /tmp/heaven-install.log 2>&1 < /dev/null; $W/wineserver -w; }
    [ -f "$HV/Heaven.exe" ] && echo heaven-installed || { echo heaven-install-FAILED; tail -3 /tmp/heaven-install.log; }
    ;;
vkd3d-suite)
    # vkd3d-suite OUTDIR [lavapipe]: every test function of vkd3d-proton's tests/d3d12_tests.h in its OWN wine process (VKD3D_TEST_MATCH = exact name; a crash or assert is that test's result alone),
    # 300 s limit each; one line per test in OUTDIR/results.tsv: name <TAB> rc <TAB> seconds <TAB> "executed failures skipped".  Default: the stock adapter choice (no environment: the Venus device);
    # "lavapipe" is the CONTROL: the loader restricted to the lavapipe ICD (VK_ICD_FILENAMES), the same suite on the CPU device directly.
    OUT=${2:-/tmp/vk3suite}; mkdir -p "$OUT"; : > "$OUT/results.tsv"
    unset WAYLAND_DISPLAY XDG_RUNTIME_DIR; export DISPLAY=:78
    pgrep -x Xvfb > /dev/null || { rm -f /tmp/.X11-unix/X78 /tmp/.X78-lock; (setsid Xvfb :78 -screen 0 1280x1024x24 -nolisten tcp +extension GLX > /tmp/xvfb.log 2>&1 &); sleep 3; }
    [ "$3" = lavapipe ] || [ "$2" = lavapipe ] && export VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json
    cd /tmp || exit 1
    for t in $(grep -ho "decl_test(test_[a-z0-9_]*)" /tmp/vkd3d-src/tests/d3d12_tests.h | sed 's/decl_test(//; s/)//'); do
        t0=$(date +%s)
        VKD3D_TEST_MATCH=$t timeout 300 $W/wine /tmp/vkd3d-build/tests/d3d12.exe > "$OUT/$t.out" 2>&1; rc=$?
        sum=$(grep -a "tests executed" "$OUT/$t.out" | tail -1 | sed 's/.*: \([0-9]*\) tests executed (\([0-9]*\) failures.*, \([0-9]*\) skipped.*/\1 \2 \3/')
        printf '%s\t%s\t%s\t%s\n' "$t" "$rc" "$(( $(date +%s) - t0 ))" "${sum:-none}" >> "$OUT/results.tsv"
    done
    echo "vkd3d-suite-done $(wc -l < "$OUT/results.tsv") tests"
    ;;
vkd3d-prefix)
    # the pinned vkd3d-proton 3.1 DLLs as native overrides (x64 into system32, x86 into syswow64) in the prefix of the user: what the vkd3d-proton setup script does
    unset WAYLAND_DISPLAY; export DISPLAY=:78
    pgrep -x Xvfb > /dev/null || { rm -f /tmp/.X11-unix/X78 /tmp/.X78-lock; (setsid Xvfb :78 -screen 0 1280x1024x24 -nolisten tcp +extension GLX > /tmp/xvfb.log 2>&1 &); sleep 3; }
    P=$HOME/.wine
    [ -d $P/drive_c/windows/system32 ] || { WINEDLLOVERRIDES="mscoree,mshtml=" timeout 900 $W/wine wineboot --init > /tmp/wineboot.log 2>&1 < /dev/null; $W/wineserver -w; }
    cp /opt/vkd3d-proton-*/x64/d3d12.dll /opt/vkd3d-proton-*/x64/d3d12core.dll $P/drive_c/windows/system32/ || exit 1
    [ -d $P/drive_c/windows/syswow64 ] && cp /opt/vkd3d-proton-*/x86/d3d12.dll /opt/vkd3d-proton-*/x86/d3d12core.dll $P/drive_c/windows/syswow64/
    for d in d3d12 d3d12core; do $W/wine reg add 'HKCU\Software\Wine\DllOverrides' /v $d /d native /f > /dev/null 2>&1; done
    $W/wineserver -w; echo vkd3d-prefix-ready
    ;;
d3d11-matrix)
    # the DXVK pin in the prefix (x64 -> system32, x32 -> syswow64, native overrides) and the d3d11 smoke test (fixtures/wineapps/d3d11_test.c) built 64- and 32-bit and run on the stock adapter choice
    # (no environment): the 64-bit one through the 64-bit loader and ICD, the 32-bit one through the OLD-STYLE i386 loader and the i386 Venus ICD of the distribution.  The 32-bit run is traced
    # (strace -f -yy ioctl,mmap) and every failing ioctl/mmap on the DRM render node is listed (ia32 virtgpu compat).  Offscreen: Xvfb is only the window system of the harness.
    unset WAYLAND_DISPLAY XDG_RUNTIME_DIR; export DISPLAY=:78
    pgrep -x Xvfb > /dev/null || { rm -f /tmp/.X11-unix/X78 /tmp/.X78-lock; (setsid Xvfb :78 -screen 0 1280x1024x24 -nolisten tcp +extension GLX > /tmp/xvfb.log 2>&1 &); sleep 3; }
    P=$HOME/.wine/drive_c/windows
    [ -d $P/system32 ] || { WINEDLLOVERRIDES="mscoree,mshtml=" timeout 900 $W/wine wineboot --init > /tmp/wineboot.log 2>&1 < /dev/null; $W/wineserver -w; }
    D=$(ls -d /opt/dxvk-2.5.3 | head -1)
    cp $D/x64/d3d11.dll $D/x64/dxgi.dll $D/x64/d3d10core.dll $P/system32/ && cp $D/x32/d3d11.dll $D/x32/dxgi.dll $D/x32/d3d10core.dll $P/syswow64/ || exit 1
    for d in d3d11 dxgi d3d10core; do $W/wine reg add 'HKCU\Software\Wine\DllOverrides' /v $d /d native,builtin /f > /dev/null 2>&1; done; $W/wineserver -w
    cd /tmp || exit 1
    x86_64-w64-mingw32-gcc -O2 d3d11_test.c -o d3d11_64.exe -ld3d11 -ldxgi -ldxguid -ld3dcompiler_47 && i686-w64-mingw32-gcc -O2 d3d11_test.c -o d3d11_32.exe -ld3d11 -ldxgi -ldxguid -ld3dcompiler_47 || { echo "mingw build failed"; exit 1; }
    export DXVK_LOG_LEVEL=info WINEDEBUG=-all,+err
    for b in 64 32; do
        if [ $b = 32 ]; then timeout 600 strace -f -yy -e trace=ioctl,mmap -o /tmp/ia32-ioctl.txt $W/wine d3d11_$b.exe > /tmp/d3d11_$b.out 2>&1; rc=$?
        else timeout 600 $W/wine d3d11_$b.exe > /tmp/d3d11_$b.out 2>&1; rc=$?; fi
        echo "D3D11-$b rc=$rc $(grep -a D3D11_RESULT /tmp/d3d11_$b.out | tail -1)"
        grep -aE "Failed to map|Using|Found device|Skipping" /tmp/d3d11_$b.out | head -3
    done
    echo "ICDS: $(ls /usr/share/vulkan/icd.d | tr '\n' ' ')"
    echo "I386-ICD-LIBS: $(ls /usr/lib/i386-linux-gnu | grep -ciE 'libvulkan_virtio|libvulkan_lvp')"
    echo "RENDERNODE-FAILS: $(grep -a renderD128 /tmp/ia32-ioctl.txt | grep -aE '= -1 ' | grep -av VIRTGPU_GETPARAM | wc -l) of $(grep -ac renderD128 /tmp/ia32-ioctl.txt) calls"
    grep -a renderD128 /tmp/ia32-ioctl.txt | grep -aE '= -1 ' | grep -av VIRTGPU_GETPARAM | head -5 | cut -c1-200
    echo d3d11-matrix-done
    ;;
proton-install)
    # Proton-GE (GloriousEggroll's community build, NOT Steam Proton): the x86_64 release tarball, sha512 from the release's own .sha512sum asset
    TAG=${PROTON_TAG:-GE-Proton11-12}; B=https://github.com/GloriousEggroll/proton-ge-custom/releases/download/$TAG
    cd /tmp || exit 1
    curl -fsSL -o $TAG.tar.gz $B/$TAG-x86_64.tar.gz && curl -fsSL -o $TAG.sha512sum $B/$TAG-x86_64.sha512sum || { echo "proton fetch failed"; exit 1; }
    want=$(cut -d' ' -f1 $TAG.sha512sum); have=$(sha512sum $TAG.tar.gz | cut -d' ' -f1)
    [ "$want" = "$have" ] || { echo "proton sha512 MISMATCH $want $have"; exit 1; }
    sudo tar xzf $TAG.tar.gz -C /opt && rm -f $TAG.tar.gz && sudo ln -sfn /opt/$TAG-x86_64 /opt/proton-ge && echo "proton-installed $TAG sha512 $have"
    ;;
proton-valley-install)
    # Unigine Valley 1.0 installed INTO the Proton-GE prefix (`proton run` creates it on first use)
    export XDG_RUNTIME_DIR=/tmp/wvrt WAYLAND_DISPLAY=$OUTER STEAM_COMPAT_DATA_PATH=$HOME/pfx-proton STEAM_COMPAT_CLIENT_INSTALL_PATH=$HOME/.steam/steam PROTON_ENABLE_WAYLAND=1
    unset DISPLAY; mkdir -p "$STEAM_COMPAT_DATA_PATH" "$STEAM_COMPAT_CLIENT_INSTALL_PATH"
    cd /tmp || exit 1
    [ -s valley-setup.exe ] || curl -fsSL -A 'Mozilla/5.0' -o valley-setup.exe https://assets.unigine.com/d/Unigine_Valley-1.0.exe || { echo "valley download failed"; exit 3; }
    echo "valley installer bytes=$(stat -c %s valley-setup.exe) sha256=$(sha256sum valley-setup.exe | cut -c1-64)"
    timeout 1800 /opt/proton-ge/proton run /tmp/valley-setup.exe /VERYSILENT /SP- /SUPPRESSMSGBOXES /NORESTART '/DIR=C:\Valley' > /tmp/proton-valley-install.log 2>&1
    sleep 5; WINEPREFIX=$STEAM_COMPAT_DATA_PATH/pfx /opt/proton-ge/files/bin/wineserver -w
    [ -f "$STEAM_COMPAT_DATA_PATH/pfx/drive_c/Valley/bin/Valley.exe" ] && echo valley-installed || { echo valley-install-FAILED; tail -5 /tmp/proton-valley-install.log; }
    ;;
capture)
    WAYLAND_DISPLAY=$OUTER /tmp/wl_capture "$2"
    ;;
click)
    WAYLAND_DISPLAY=$OUTER /tmp/wl_click "$2" "$3"
    ;;
down)
    WINEPREFIX=$HOME/.wine $W/wineserver -k 2>/dev/null; sleep 1; echo down
    ;;
*) echo "usage: $0 tools|install|env|capture|click|down"; exit 2 ;;
esac
