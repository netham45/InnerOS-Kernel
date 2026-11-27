#!/bin/sh
# From the repository root: tools/kubuntu-image/build-bench.sh --variant micro|load-x11|load-wayland
# Optional: --stock-image build/kubuntu-image/stock/root-kubuntu-stock-essential-12288m.img
#           --out build/kubuntu-image/bench
# Requires cc, debugfs, dpkg-deb, dpkg-scanpackages; load-wayland also requires
# Podman and the stock builder's localhost/ps5-kubuntu-stock-userland:20260926.
# All intermediate files and images stay under build/. The stock image is read only.
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd -P)
assets=$root/tools/kubuntu-image/bench
stock=$root/build/kubuntu-image/stock/root-kubuntu-stock-essential-12288m.img
out=$root/build/kubuntu-image/bench
variant=
usage() {
    echo 'usage: build-bench.sh --variant micro|load-x11|load-wayland [--stock-image PATH] [--out DIR]' >&2
    exit 2
}
while [ "$#" -gt 0 ]; do
    case "$1" in
        --variant|--stock-image|--out)
            option=$1
            [ "$#" -ge 2 ] || usage
            case "$option" in
                --variant) [ -z "$variant" ] || usage; variant=$2 ;;
                --stock-image) stock=$2 ;;
                --out) out=$2 ;;
            esac
            shift 2 ;;
        *) usage ;;
    esac
done
case "$variant" in micro|load-x11|load-wayland) ;; *) usage ;; esac
stock=$(realpath -e -- "$stock")
out=$(realpath -m -- "$out")
case "$out" in "$root/build"|"$root/build/"*) ;; *) echo '--out must be inside the project build/ directory' >&2; exit 2 ;; esac
image=$out/root-kubuntu-bench-$variant.img
[ "$stock" != "$image" ] || { echo 'stock and benchmark image must differ' >&2; exit 2; }
[ -f "$stock" ] || { echo "stock image missing: $stock" >&2; exit 1; }
# debugfs command files do not reliably quote whitespace in host paths.
case "$assets:$out:$stock" in *[[:space:]]*) echo 'benchmark paths must not contain whitespace' >&2; exit 2 ;; esac
mkdir -p -- "$out"
work=$(mktemp -d "$out/.build-$variant.XXXXXXXX")
container=
baseline=
image_created=0
cleanup() {
    rc=$?
    trap - EXIT
    if [ -n "$baseline" ]; then podman rm -f "$baseline" >/dev/null 2>&1 || :; fi
    if [ -n "$container" ]; then podman rm -f "$container" >/dev/null 2>&1 || :; fi
    rm -rf -- "$work"
    if [ "$rc" -ne 0 ] && [ "$image_created" -eq 1 ]; then rm -f -- "$image"; fi
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
commands=$work/debugfs.commands
: > "$commands"
cc -std=c11 -O2 -Wall -Wextra -pthread -o "$work/ps5wl-bench" "$assets/ps5wl-bench.c"
cc -std=c11 -O2 -Wall -Wextra -Werror -o "$work/ps5wl-syslat" "$assets/ps5wl-syslat.c"
cc -std=c11 -O2 -Wall -Wextra -Werror -o "$work/ps5wl-softrender-scan" "$assets/ps5wl-softrender-scan.c"
cat >> "$commands" <<EOF
write $work/ps5wl-bench /usr/local/bin/ps5wl-bench
set_inode_field /usr/local/bin/ps5wl-bench mode 0100755
write $work/ps5wl-syslat /usr/local/bin/ps5wl-syslat
set_inode_field /usr/local/bin/ps5wl-syslat mode 0100755
write $work/ps5wl-softrender-scan /usr/local/bin/ps5wl-softrender-scan
set_inode_field /usr/local/bin/ps5wl-softrender-scan mode 0100755
write $assets/ps5wl-softrender-scan.service /etc/systemd/system/ps5wl-softrender-scan.service
write $assets/ps5wl-softrender-scan.timer /etc/systemd/system/ps5wl-softrender-scan.timer
symlink /etc/systemd/system/timers.target.wants/ps5wl-softrender-scan.timer ../ps5wl-softrender-scan.timer
write $assets/ps5wl-syslat-idle.service /etc/systemd/system/ps5wl-syslat-idle.service
symlink /etc/systemd/system/graphical.target.wants/ps5wl-syslat-idle.service ../ps5wl-syslat-idle.service
write $assets/ps5wl-trace-capture.sh /usr/local/bin/ps5wl-trace
set_inode_field /usr/local/bin/ps5wl-trace mode 0100755
write $assets/ps5wl-bench@.service /etc/systemd/system/ps5wl-bench@.service
write $assets/ps5wl-bench-5min.timer /etc/systemd/system/ps5wl-bench-5min.timer
write $assets/ps5wl-bench-60min.timer /etc/systemd/system/ps5wl-bench-60min.timer
symlink /etc/systemd/system/timers.target.wants/ps5wl-bench-5min.timer ../ps5wl-bench-5min.timer
symlink /etc/systemd/system/timers.target.wants/ps5wl-bench-60min.timer ../ps5wl-bench-60min.timer
write $assets/ps5wl-trace@.service /etc/systemd/system/ps5wl-trace@.service
write $assets/ps5wl-trace-5min.timer /etc/systemd/system/ps5wl-trace-5min.timer
write $assets/ps5wl-trace-60min.timer /etc/systemd/system/ps5wl-trace-60min.timer
symlink /etc/systemd/system/timers.target.wants/ps5wl-trace-5min.timer ../ps5wl-trace-5min.timer
symlink /etc/systemd/system/timers.target.wants/ps5wl-trace-60min.timer ../ps5wl-trace-60min.timer
EOF
if [ "$variant" != micro ]; then
    repo=$work/repo
    mkdir "$repo"
    dpkg-deb --build "$assets/bench-local-pkg" "$repo/ps5wl-bench-load_1.0_all.deb"
    (cd "$repo" && dpkg-scanpackages . /dev/null > Packages)
    autologin=$assets/ps5wl-bench-autologin.conf
    [ "$variant" != load-wayland ] || autologin=$assets/ps5wl-bench-autologin-wayland.conf
    cc -std=c11 -O2 -Wall -Wextra -Werror -fPIC -shared \
        -o "$work/libps5wl-wsi-trace.so" "$assets/ps5wl-wsi-trace.c"
    cat >> "$commands" <<EOF
mkdir /opt/ps5wl-benchmark
write $work/libps5wl-wsi-trace.so /opt/ps5wl-benchmark/libps5wl-wsi-trace.so
set_inode_field /opt/ps5wl-benchmark/libps5wl-wsi-trace.so mode 0100644
write $assets/ps5wl-wsi-trace.json /usr/share/vulkan/explicit_layer.d/ps5wl-wsi-trace.json
mkdir /opt/ps5wl-benchmark/repo
mkdir /opt/ps5wl-benchmark/pages
write $assets/apt.sources /opt/ps5wl-benchmark/apt.sources
write $repo/Packages /opt/ps5wl-benchmark/repo/Packages
write $repo/ps5wl-bench-load_1.0_all.deb /opt/ps5wl-benchmark/repo/ps5wl-bench-load_1.0_all.deb
write $assets/ps5wl-bench-index.html /opt/ps5wl-benchmark/pages/index.html
write $assets/ps5wl-bench-tiles.html /opt/ps5wl-benchmark/pages/tiles.html
write $assets/ps5wl-bench-graphics.desktop /opt/ps5wl-benchmark/ps5wl-bench-graphics.desktop
mkdir /home/ps5bench
set_inode_field /home/ps5bench mode 040755
set_inode_field /home/ps5bench uid 2000
set_inode_field /home/ps5bench gid 2000
mkdir /home/ps5bench/.config
set_inode_field /home/ps5bench/.config mode 040700
set_inode_field /home/ps5bench/.config uid 2000
set_inode_field /home/ps5bench/.config gid 2000
mkdir /home/ps5bench/.config/autostart
set_inode_field /home/ps5bench/.config/autostart mode 040700
set_inode_field /home/ps5bench/.config/autostart uid 2000
set_inode_field /home/ps5bench/.config/autostart gid 2000
write $assets/ps5wl-bench-graphics.desktop /home/ps5bench/.config/autostart/ps5wl-bench-graphics.desktop
set_inode_field /home/ps5bench/.config/autostart/ps5wl-bench-graphics.desktop mode 0100644
set_inode_field /home/ps5bench/.config/autostart/ps5wl-bench-graphics.desktop uid 2000
set_inode_field /home/ps5bench/.config/autostart/ps5wl-bench-graphics.desktop gid 2000
write $assets/ps5wl-bench-setup.sh /usr/local/bin/ps5wl-bench-setup
set_inode_field /usr/local/bin/ps5wl-bench-setup mode 0100755
write $assets/ps5wl-bench-load.sh /usr/local/bin/ps5wl-bench-load
set_inode_field /usr/local/bin/ps5wl-bench-load mode 0100755
write $assets/ps5wl-bench-graphics.sh /usr/local/bin/ps5wl-bench-graphics
set_inode_field /usr/local/bin/ps5wl-bench-graphics mode 0100755
write $assets/ps5wl-bench-setup.service /etc/systemd/system/ps5wl-bench-setup.service
write $assets/ps5wl-bench-load.service /etc/systemd/system/ps5wl-bench-load.service
symlink /etc/systemd/system/graphical.target.wants/ps5wl-bench-setup.service ../ps5wl-bench-setup.service
symlink /etc/systemd/system/graphical.target.wants/ps5wl-bench-load.service ../ps5wl-bench-load.service
write $assets/ps5wl-syslat-load.service /etc/systemd/system/ps5wl-syslat-load.service
write $assets/ps5wl-syslat-load.timer /etc/systemd/system/ps5wl-syslat-load.timer
symlink /etc/systemd/system/timers.target.wants/ps5wl-syslat-load.timer ../ps5wl-syslat-load.timer
write $autologin /etc/sddm.conf.d/ps5wl-bench-autologin.conf
EOF
fi
if [ "$variant" = load-wayland ]; then
    stock_container_image=localhost/ps5-kubuntu-stock-userland:20260926
    podman image exists "$stock_container_image" || {
        echo "stock builder must publish $stock_container_image before building load-wayland" >&2
        exit 1
    }
    wayland_container=ps5wl-bench-wayland-$$
    mkdir -p "$work/before/info" "$work/after/info" "$work/package-root"
    podman create --name "$wayland_container" --network host "$stock_container_image" sleep infinity >/dev/null
    container=$wayland_container
    podman start "$container" >/dev/null
    podman cp "$container:/var/lib/dpkg/status" "$work/before/status"
    podman cp "$container:/var/lib/dpkg/info/." "$work/before/info/"
    # A genuine Ubuntu APT/dpkg transaction provides the installed files and
    # dpkg database; never reconstruct a package status entry from .deb control.
    podman exec "$container" /bin/sh -ec '
        export DEBIAN_FRONTEND=noninteractive
        apt-get -o APT::Update::Error-Mode=any update
        apt-get install -y --no-install-recommends plasma-workspace-wayland
        dpkg-query -W -f="\${Status}\n" plasma-workspace-wayland | grep -qx "install ok installed"
        apt-get clean
    '
    podman cp "$container:/var/lib/dpkg/status" "$work/after/status"
    podman cp "$container:/var/lib/dpkg/info/." "$work/after/info/"
    dpkg-query --admindir="$work/before" -W -f='${binary:Package} ${Version}\n' | sort > "$work/before/packages"
    dpkg-query --admindir="$work/after" -W -f='${binary:Package} ${Version}\n' | sort > "$work/after/packages"
    comm -13 "$work/before/packages" "$work/after/packages" | cut -d ' ' -f 1 > "$work/changed-packages"
    [ -s "$work/changed-packages" ] || { echo 'APT installed no new Wayland packages' >&2; exit 1; }
    : > "$work/dirs"
    : > "$work/files"
    : > "$work/old-paths"
    while IFS= read -r package; do
        [ -f "$work/after/info/$package.list" ] || { echo "missing installed file list: $package" >&2; exit 1; }
        if [ -f "$work/before/info/$package.list" ]; then
            while IFS= read -r guest; do
                case "$guest" in /|/.) continue ;; /*) ;; *) echo "invalid installed package path: $guest" >&2; exit 1 ;; esac
                case "$guest" in *[[:space:]]*) echo "unsupported whitespace in package path: $guest" >&2; exit 1 ;; esac
                printf '%s\n' "$guest" >> "$work/old-paths"
            done < "$work/before/info/$package.list"
        fi
        for old in "$work/before/info/$package".*; do
            [ -e "$old" ] || continue
            printf 'rm /var/lib/dpkg/info/%s\n' "${old##*/}" >> "$commands"
        done
        while IFS= read -r guest; do
            case "$guest" in /|/.) continue ;; /*) ;; *) echo "invalid installed package path: $guest" >&2; exit 1 ;; esac
            case "$guest" in *[[:space:]]*) echo "unsupported whitespace in package path: $guest" >&2; exit 1 ;; esac
            if podman exec "$container" test -d "$guest" && ! podman exec "$container" test -L "$guest"; then
                mkdir -p "$work/package-root$guest"
                printf '%s\n' "$guest" >> "$work/dirs"
            else
                mkdir -p "$(dirname "$work/package-root$guest")"
                podman cp "$container:$guest" "$work/package-root$guest"
                printf '%s\n' "$work/package-root$guest" >> "$work/files"
            fi
        done < "$work/after/info/$package.list"
        for info in "$work/after/info/$package".*; do
            [ -f "$info" ] || continue
            printf '%s\n' "$info" >> "$work/files"
        done
    done < "$work/changed-packages"
    if [ -s "$work/old-paths" ]; then
        baseline_container=ps5wl-bench-base-$$
        podman create --name "$baseline_container" "$stock_container_image" sleep infinity >/dev/null
        baseline=$baseline_container
        podman start "$baseline" >/dev/null
        podman exec -i "$baseline" /bin/sh -ec '
            while IFS= read -r guest; do
                if [ ! -d "$guest" ] || [ -L "$guest" ]; then
                    printf "rm %s\n" "$guest"
                fi
            done
        ' < "$work/old-paths" >> "$commands"
        podman rm -f "$baseline" >/dev/null
        baseline=
    fi
    sort -u "$work/dirs" | while IFS= read -r guest; do
        set -- $(podman exec "$container" stat -c '%a %u %g' "$guest")
        printf 'mkdir %s\n' "$guest" >> "$commands"
        printf 'set_inode_field %s mode 04%04o\n' "$guest" "$((0$1))" >> "$commands"
        printf 'set_inode_field %s uid %s\nset_inode_field %s gid %s\n' \
            "$guest" "$2" "$guest" "$3" >> "$commands"
    done
    sort -u "$work/files" | while IFS= read -r path; do
        case "$path" in "$work/after/info/"*) guest=/var/lib/dpkg/info/${path##*/} ;; *) guest=${path#"$work/package-root"} ;; esac
        set -- $(podman exec "$container" stat -c '%a %u %g' "$guest")
        if [ -L "$path" ]; then
            printf 'symlink %s %s\n' "$guest" "$(readlink -- "$path")" >> "$commands"
        else
            printf 'write %s %s\n' "$path" "$guest" >> "$commands"
            printf 'set_inode_field %s mode 010%04o\n' "$guest" "$((0$1))" >> "$commands"
        fi
        printf 'set_inode_field %s uid %s\nset_inode_field %s gid %s\n' \
            "$guest" "$2" "$guest" "$3" >> "$commands"
    done
    printf 'rm /var/lib/dpkg/status\nwrite %s /var/lib/dpkg/status\n' "$work/after/status" >> "$commands"
fi
# Exclusive creation makes an existing benchmark image untouchable, including
# with concurrent invocations. The only writable ext4 image is this new copy.
(set -C; : > "$image")
image_created=1
cp --sparse=always --reflink=auto -- "$stock" "$image"
debugfs -w -f "$commands" "$image"
debugfs -R 'stat /etc/systemd/system/timers.target.wants/ps5wl-trace-60min.timer' "$image" |
    grep -q 'Type: symlink'
if [ "$variant" != micro ]; then
    debugfs -R 'stat /home/ps5bench/.config/autostart/ps5wl-bench-graphics.desktop' "$image" |
        grep -q 'Type: regular'
fi
if [ "$variant" = load-wayland ]; then
    debugfs -R 'stat /usr/share/wayland-sessions/plasmawayland.desktop' "$image" |
        grep -q 'Type: regular'
    debugfs -R 'stat /usr/bin/startplasma-wayland' "$image" |
        grep -q 'Mode:  0755'
    debugfs -R 'dump /var/lib/dpkg/status /dev/stdout' "$image" |
        grep -q 'Package: plasma-workspace-wayland'
fi
sha256sum "$image"
set -- $(stat -c '%s %b %B' "$image")
printf 'logical_bytes=%s allocated_bytes=%s image=%s\n' "$1" "$(($2 * $3))" "$image"
