# gamescope for the LKL guest (B17 row `dmabuf-gamescope`)

Ubuntu 24.04 does not package gamescope. The row runs `gamescope --backend headless` from a tarball built from the pinned commit (`GAMESCOPE:` in
`docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md`, `0be04e4e968e`) in an Ubuntu 24.04 container, so its libraries match the guest. Recipe (workstation, podman, network):

    mkdir W && cd W && cp <repo>/fixtures/gamescope/{deps.sh,build.sh} .
    podman run --name gsdeps -v $PWD:/w ubuntu:24.04 bash /w/deps.sh; podman commit gsdeps gsbase     # apt -dev packages + wayland 1.24
    git clone --recurse-submodules https://github.com/ValveSoftware/gamescope
    mkdir -p prefix/lib/pkgconfig && cp xwayland.pc prefix/lib/pkgconfig/                                # see xwayland.pc below
    podman run --rm -v $PWD:/w gsbase bash /w/build.sh        # builds xkbcommon 1.8, pixman 0.46, wayland-protocols 1.47, then gamescope; DESTDIR /w/inst

wlroots (gamescope's subproject) wants Xwayland as a pkg-config package that Ubuntu does not ship: `xwayland.pc` is a stand-in with `xwayland=/usr/bin/Xwayland` and the
feature flags `have_terminate_delay/listenfd/no_touch_pointer_emulation=true`, `have_force_xrandr_emulation=false` (the guest's own Xwayland 23.2 package is what runs).
The bundle `artifacts/gamescope/gamescope-0be04e4e.tgz` (sha256 in the .sha256 file) holds /opt/gamescope/{bin/gamescope,bin/gamescopereaper,lib/*}: gamescope, its WSI layer
and the four libraries newer than Ubuntu's (wayland 1.24, xkbcommon 1.8, pixman 0.46, libdrm 2.4.130). The gate installs the runtime packages (SDL2, X libs, libinput, libegl1,
xwayland, luajit, ...) with apt and runs it with `LD_LIBRARY_PATH=/opt/gamescope/lib`.
