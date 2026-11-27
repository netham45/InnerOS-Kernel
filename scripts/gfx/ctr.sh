#!/bin/bash
# ctr.sh NAME[,NAME...] [OUTDIR]   (run as ROOT; NAME: podman-root | podman-net | podman-pub | podman-rootless | nspawn | kbuild | cargo | qemu-tcg | all-ctr)
# Containers and heavy builds, identical natively (pivot_root into the gfx image in the Linux control VM) and on LKL.  Offline data lives in /opt/ctr (scripts/gfx/install-ctr.sh).
# Every workload writes OUTDIR/NAME/{*.log,result.txt}; the last line of result.txt is `NAME: ok` or `NAME: FAIL <reason>`.  Tunables from /tmp/gfx-env: KB_TARGET, KB_JOBS, CARGO_JOBS.
set -u
[ -f /tmp/gfx-env ] && . /tmp/gfx-env
export PATH=$PATH:/usr/sbin:/sbin
OUT=${2:-/tmp/gfx-out}
finish() { local name=$1; shift; if [ "$#" -eq 0 ]; then echo "$name: ok" | tee -a "$D/result.txt"; return 0; fi; echo "$name: FAIL $*" | tee -a "$D/result.txt"; return 1; }
until_ok() { local end=$((SECONDS + $1)); shift; while ! "$@" >/dev/null 2>&1; do [ $SECONDS -ge $end ] && return 1; sleep 0.5; done; return 0; }
CM="--cgroup-manager=cgroupfs --events-backend=file"

ctr_prepare() {   # import the offline root file systems as images
  podman $CM rm -af >/dev/null 2>&1
  podman $CM image exists localhost/alpine:t || podman $CM import /opt/ctr/alpine.tar.gz localhost/alpine:t >"$D/import-alpine.log" 2>&1 || return 1
  podman $CM image exists localhost/debian:t || podman $CM import /opt/ctr/debian.tar localhost/debian:t >"$D/import-debian.log" 2>&1 || return 1
}

w_podman_root() {
  D=$OUT/podman-root; mkdir -p "$D"; : > "$D/result.txt"
  ctr_prepare || { finish podman-root "image import failed (import-*.log)"; return; }
  podman $CM info --format '{{.Store.GraphDriverName}}' > "$D/driver.txt" 2>&1; grep -q '^overlay$' "$D/driver.txt" || { finish podman-root "graph driver is not overlay: $(cat "$D/driver.txt")"; return; }
  podman $CM run --rm --network none localhost/alpine:t sh -c 'echo alpine-ok; head -1 /etc/os-release' > "$D/alpine.txt" 2>&1; grep -q alpine-ok "$D/alpine.txt" || { finish podman-root "alpine container did not run (alpine.txt)"; return; }
  podman $CM run --rm --network none localhost/debian:t sh -c 'echo debian-ok; head -1 /etc/os-release' > "$D/debian.txt" 2>&1; grep -q debian-ok "$D/debian.txt" || { finish podman-root "debian container did not run (debian.txt)"; return; }
  # overlayfs: a write in the container's upper layer shows in `podman diff` and the lower layer stays untouched
  podman $CM run --name ovl --network none localhost/alpine:t sh -c 'echo changed > /etc/ovl-marker; rm /etc/hostname' >/dev/null 2>&1
  podman $CM diff ovl > "$D/diff.txt" 2>&1; grep -q 'ovl-marker' "$D/diff.txt" || { finish podman-root "overlay diff lacks the written file (diff.txt)"; return; }
  # cgroup v2 limits: memory.max / cpu.max visible inside, OOM kill enforced, cpu throttling enforced
  podman $CM run --rm --network none --memory 64m --cpus 0.5 localhost/alpine:t sh -c 'cat /sys/fs/cgroup/memory.max /sys/fs/cgroup/cpu.max' > "$D/limits.txt" 2>&1
  grep -q '^67108864$' "$D/limits.txt" && grep -q '^50000 100000$' "$D/limits.txt" || { finish podman-root "cgroup v2 limits not applied (limits.txt)"; return; }
  podman $CM run --name oom --network none --memory 32m --memory-swap 32m localhost/alpine:t sh -c 'x=$(head -c 120000000 /dev/zero | tr "\0" a); echo survived' > "$D/oom.txt" 2>&1; local rc=$?
  podman $CM inspect --format '{{.State.OOMKilled}} {{.State.ExitCode}}' oom > "$D/oom-state.txt" 2>&1
  { [ "$rc" -eq 137 ] || grep -q true "$D/oom-state.txt"; } && ! grep -q survived "$D/oom.txt" || { finish podman-root "memory.max did not OOM-kill (rc=$rc, $(cat "$D/oom-state.txt"))"; return; }
  podman $CM run --rm --network none --cpus 0.25 localhost/alpine:t sh -c 'end=$(( $(date +%s) + 4 )); while [ $(date +%s) -lt $end ]; do :; done; cat /sys/fs/cgroup/cpu.stat' > "$D/cpu-stat.txt" 2>&1
  local thr usage; thr=$(awk '/^nr_throttled/{print $2}' "$D/cpu-stat.txt"); usage=$(awk '/^usage_usec/{print $2}' "$D/cpu-stat.txt")
  echo "cpu.max 0.25: nr_throttled=$thr usage_usec=$usage over ~4 s" >> "$D/result.txt"
  { [ "${thr:-0}" -gt 0 ] && [ "${usage:-9999999}" -lt 2000000 ]; } || { finish podman-root "cpu.max not enforced (cpu-stat.txt)"; return; }
  # podman build (buildah in-process: overlay mounts, RUN in a container)
  mkdir -p "$D/build" && printf 'hello-file\n' > "$D/build/hello.txt"
  printf 'FROM localhost/alpine:t\nCOPY hello.txt /hello.txt\nRUN echo built-in-run > /built.txt && cat /hello.txt >> /built.txt\nCMD ["cat","/built.txt"]\n' > "$D/build/Containerfile"
  podman $CM build --network none -t localhost/built:t "$D/build" > "$D/build.log" 2>&1 || { finish podman-root "podman build failed (build.log)"; return; }
  podman $CM run --rm --network none localhost/built:t > "$D/built-run.txt" 2>&1; grep -q built-in-run "$D/built-run.txt" && grep -q hello-file "$D/built-run.txt" || { finish podman-root "built image output wrong (built-run.txt)"; return; }
  podman $CM rm -af >/dev/null 2>&1
  finish podman-root
}

w_podman_net() {   # rootful netavark bridge + veth between containers: TCP by IP, UDP by IP, nftables/iptables objects loaded
  D=$OUT/podman-net; mkdir -p "$D"; : > "$D/result.txt"
  ctr_prepare || { finish podman-net "image import failed"; return; }
  podman $CM rm -af >/dev/null 2>&1; podman $CM network rm -f t-net >/dev/null 2>&1; podman $CM network create t-net >"$D/net-create.txt" 2>&1 || { finish podman-net "network create failed (net-create.txt)"; return; }
  podman $CM run -d --name web --network t-net localhost/alpine:t sh -c 'while true; do printf "HTTP/1.0 200 OK\r\n\r\nhello-from-container\n" | nc -l -p 80; done' >"$D/web-start.txt" 2>&1 || { finish podman-net "web container start failed (web-start.txt)"; return; }
  podman $CM run -d --name udp --network t-net localhost/alpine:t sh -c 'echo udp-pong | nc -u -l -p 5353' >>"$D/web-start.txt" 2>&1
  sleep 3
  ip=$(podman $CM inspect --format '{{(index .NetworkSettings.Networks "t-net").IPAddress}}' web); uip=$(podman $CM inspect --format '{{(index .NetworkSettings.Networks "t-net").IPAddress}}' udp)
  echo "web=$ip udp=$uip" >> "$D/result.txt"
  podman $CM run --rm --network t-net localhost/alpine:t sh -c "wget -q -O - -T 8 http://$ip:80 && echo c2c-tcp-ok" > "$D/c2c.txt" 2>&1; grep -q c2c-tcp-ok "$D/c2c.txt" && grep -q hello-from-container "$D/c2c.txt" || { podman $CM logs web > "$D/web.log" 2>&1; finish podman-net "container-to-container TCP by IP over bridge failed (c2c.txt)"; return; }
  podman $CM run --rm --network t-net localhost/alpine:t sh -c "echo ping | nc -u -w 3 $uip 5353" > "$D/udp.txt" 2>&1; grep -q udp-pong "$D/udp.txt" || { finish podman-net "container-to-container UDP by IP failed (udp.txt)"; return; }
  nft list ruleset > "$D/nft.txt" 2>&1; iptables-save > "$D/iptables.txt" 2>&1; grep -q NETAVARK "$D/nft.txt" || { finish podman-net "netavark nft rules absent (nft.txt)"; return; }
  podman $CM rm -af >/dev/null 2>&1; podman $CM network rm -f t-net >/dev/null 2>&1
  finish podman-net
}

w_podman_pub() {   # rootful netavark DNAT-published port from the init namespace, DNS by name, outbound MASQUERADE (needs a Linux stack in the init netns)
  D=$OUT/podman-pub; mkdir -p "$D"; : > "$D/result.txt"
  ctr_prepare || { finish podman-pub "image import failed"; return; }
  podman $CM rm -af >/dev/null 2>&1; podman $CM network rm -f t-net >/dev/null 2>&1; podman $CM network create t-net >"$D/net-create.txt" 2>&1 || { finish podman-pub "network create failed (net-create.txt)"; return; }
  podman $CM run -d --name web --network t-net -p 18080:80 localhost/alpine:t sh -c 'while true; do printf "HTTP/1.0 200 OK\r\n\r\nhello-from-container\n" | nc -l -p 80; done' >"$D/web-start.txt" 2>&1 || { finish podman-pub "web container start failed (web-start.txt)"; return; }
  until_ok 30 sh -c "curl -s --max-time 3 http://127.0.0.1:18080 | grep -q hello-from-container" || { podman $CM logs web > "$D/web.log" 2>&1; nft list ruleset > "$D/nft.txt" 2>&1; finish podman-pub "published port 18080 did not answer (web.log, nft.txt)"; return; }
  podman $CM run --rm --network t-net localhost/alpine:t sh -c 'ping -c 2 -W 3 web && echo dns-ok' > "$D/dns.txt" 2>&1; grep -q dns-ok "$D/dns.txt" || { finish podman-pub "container-to-container by name failed (dns.txt)"; return; }
  gw=$(ip route | awk '/default/{print $3; exit}')
  podman $CM run --rm --network t-net localhost/alpine:t sh -c "ping -c 2 -W 3 $gw && echo nat-ok" > "$D/nat.txt" 2>&1; grep -q nat-ok "$D/nat.txt" || { finish podman-pub "outbound NAT to the gateway $gw failed (nat.txt)"; return; }
  podman $CM rm -af >/dev/null 2>&1; podman $CM network rm -f t-net >/dev/null 2>&1
  finish podman-pub
}

w_podman_rootless() {   # as the unprivileged user gfx (subuid/subgid ranges, newuidmap, user namespace, rootless overlay or fuse-overlayfs, slirp4netns/pasta)
  D=$OUT/podman-rootless; mkdir -p "$D"; : > "$D/result.txt"; chown gfx "$D"
  grep -q '^gfx:' /etc/subuid || echo 'gfx:100000:65536' >> /etc/subuid; grep -q '^gfx:' /etc/subgid || echo 'gfx:100000:65536' >> /etc/subgid
  cp /opt/ctr/alpine.tar.gz /tmp/alpine-rl.tar.gz; chmod 644 /tmp/alpine-rl.tar.gz
  cat > /tmp/rl.sh <<'E'
set -u
export HOME=/home/gfx XDG_RUNTIME_DIR=/tmp/xdg-rl-$(id -u); rm -rf $XDG_RUNTIME_DIR; mkdir -p -m700 $XDG_RUNTIME_DIR     # a stale libpod pause.pid from an earlier run makes podman try to join a dead user namespace
D=$1; CM="--cgroup-manager=cgroupfs --events-backend=file"
podman $CM rm -af >/dev/null 2>&1; podman $CM rmi -af >/dev/null 2>&1
podman $CM import /tmp/alpine-rl.tar.gz localhost/alpine:t > $D/import.log 2>&1 || { echo FAIL_IMPORT; exit 1; }
podman $CM info --format '{{.Store.GraphDriverName}} {{.Host.Security.Rootless}}' > $D/info.txt 2>&1
podman $CM unshare cat /proc/self/uid_map > $D/uidmap.txt 2>&1
podman $CM run --rm --network none localhost/alpine:t sh -c 'echo rootless-ok; id -u; cat /proc/self/uid_map' > $D/run.txt 2>&1
podman $CM run -d --name rweb --network slirp4netns -p 18081:80 localhost/alpine:t sh -c 'while true; do printf "HTTP/1.0 200 OK\r\n\r\nhello-rootless\n" | nc -l -p 80; done' > $D/web-start.txt 2>&1
for i in $(seq 1 60); do curl -s --max-time 3 http://127.0.0.1:18081 2>/dev/null | grep -q hello-rootless && { echo NET_OK > $D/net.txt; break; }; sleep 1; done
podman $CM logs rweb > $D/web.log 2>&1; podman $CM rm -f rweb >/dev/null 2>&1
E
  chmod 755 /tmp/rl.sh
  runuser -u gfx -- bash /tmp/rl.sh "$D" > "$D/rl.out" 2>&1
  grep -q rootless-ok "$D/run.txt" || { finish podman-rootless "rootless container did not run (run.txt, import.log)"; return; }
  grep -q 'overlay\|vfs' "$D/info.txt" || { finish podman-rootless "no storage driver (info.txt)"; return; }
  [ -s "$D/uidmap.txt" ] && grep -q 65536 "$D/uidmap.txt" || { finish podman-rootless "user namespace uid_map not applied (uidmap.txt)"; return; }
  grep -q NET_OK "$D/net.txt" 2>/dev/null || { finish podman-rootless "rootless published port did not answer (web.log, net.txt)"; return; }
  finish podman-rootless
}

w_nspawn() {
  D=$OUT/nspawn; mkdir -p "$D"; : > "$D/result.txt"
  local m=/var/lib/machines/deb
  rm -rf "$m" "$D/ready"; mkdir -p "$m" "$D/ready"; tar -C "$m" -xf /opt/ctr/debian.tar || { finish nspawn "debian rootfs extraction failed"; return; }
  printf '[Unit]\nDescription=ready marker\nAfter=multi-user.target\n[Service]\nType=simple\nExecStart=/bin/sh -c "systemctl is-system-running --wait > /ready/state 2>&1; date +%%s > /ready/up; poweroff"\n[Install]\nWantedBy=multi-user.target\n' > "$m/etc/systemd/system/ready.service"
  mkdir -p "$m/etc/systemd/system/multi-user.target.wants"; ln -sf ../ready.service "$m/etc/systemd/system/multi-user.target.wants/ready.service"
  echo root: | chpasswd -R "$m" 2>/dev/null; rm -f "$m/etc/machine-id"
  mountpoint -q "$m" || mount --bind "$m" "$m"      # nspawn wants its root directory to be a mount point
  timeout 600 systemd-nspawn -q -D "$m" --register=no --keep-unit --bind="$D/ready:/ready" -b > "$D/nspawn.log" 2>&1; local rc=$?
  echo "systemd-nspawn rc=$rc" >> "$D/result.txt"; cat "$D/ready/state" 2>/dev/null | head -1 >> "$D/result.txt"
  [ -s "$D/ready/up" ] || { finish nspawn "container never reached multi-user.target (nspawn.log)"; return; }
  grep -qE '^(running|degraded)$' "$D/ready/state" || { finish nspawn "system state: $(cat "$D/ready/state")"; return; }
  [ "$rc" -eq 0 ] || { finish nspawn "nspawn exited $rc after a clean poweroff request (nspawn.log)"; return; }
  umount "$m" 2>/dev/null; rm -rf "$m"; finish nspawn
}

w_kbuild() {   # Linux 6.6 x86_64 defconfig build (KB_TARGET default vmlinux): a fork/exec/mmap/futex storm
  D=$OUT/kbuild; mkdir -p "$D"; : > "$D/result.txt"
  local w=/root/kb; rm -rf "$w"; mkdir -p "$w"; tar -C "$w" -xf /opt/ctr/linux.tar.xz || { finish kbuild "tar failed"; return; }
  cd "$w/linux-6.6.60" || return 1
  make defconfig > "$D/defconfig.log" 2>&1 || { finish kbuild "defconfig failed"; return; }
  local t0=$SECONDS
  make -j"${KB_JOBS:-$(nproc)}" ${KB_TARGET:-vmlinux} > "$D/make.log" 2>&1; local rc=$?
  echo "make rc=$rc seconds=$((SECONDS - t0)) jobs=${KB_JOBS:-$(nproc)} target=${KB_TARGET:-vmlinux}" >> "$D/result.txt"; tail -3 "$D/make.log" >> "$D/result.txt"
  [ "$rc" -eq 0 ] || { finish kbuild "make failed (make.log)"; return; }
  [ -s vmlinux ] || ls arch/x86/boot/bzImage >/dev/null 2>&1 || { finish kbuild "no vmlinux/bzImage"; return; }
  sha256sum vmlinux 2>/dev/null | cut -c1-16 >> "$D/result.txt"
  cd /; rm -rf "$w"; finish kbuild
}

w_cargo() {   # ripgrep 14.1.0, release build from the vendored crates (offline)
  D=$OUT/cargo; mkdir -p "$D"; : > "$D/result.txt"
  local w=/root/rg; rm -rf "$w"; cp -a /opt/ctr/ripgrep "$w"; cd "$w" || return 1
  local t0=$SECONDS
  CARGO_HOME=/root/.cargo-gfx cargo build --release --offline --locked -j"${CARGO_JOBS:-$(nproc)}" > "$D/cargo.log" 2>&1; local rc=$?
  echo "cargo rc=$rc seconds=$((SECONDS - t0))" >> "$D/result.txt"; tail -2 "$D/cargo.log" >> "$D/result.txt"
  [ "$rc" -eq 0 ] || { finish cargo "cargo build failed (cargo.log)"; return; }
  ./target/release/rg --version > "$D/rg-version.txt" 2>&1; grep -q ripgrep "$D/rg-version.txt" || { finish cargo "rg does not run"; return; }
  ./target/release/rg -c 'fn main' src > "$D/rg-search.txt" 2>&1; [ -s "$D/rg-search.txt" ] || { finish cargo "rg found nothing"; return; }
  cd /; rm -rf "$w"; finish cargo
}

w_qemu_tcg() {
  D=$OUT/qemu-tcg; mkdir -p "$D"; : > "$D/result.txt"
  local t0=$SECONDS
  timeout 900 qemu-system-x86_64 -accel tcg -m 256 -smp 1 -kernel /opt/ctr/vmlinuz -initrd /opt/ctr/initrd.gz -append 'console=ttyS0 panic=-1 quiet' -nographic -no-reboot > "$D/qemu.log" 2>&1; local rc=$?
  echo "qemu rc=$rc seconds=$((SECONDS - t0))" >> "$D/result.txt"; grep -a QEMU_GUEST_BOOTED "$D/qemu.log" >> "$D/result.txt"
  grep -aq QEMU_GUEST_BOOTED "$D/qemu.log" || { finish qemu-tcg "the TCG guest did not boot (qemu.log)"; return; }
  finish qemu-tcg
}

rc=0
list=$1; [ "$list" = all-ctr ] && list=qemu-tcg,podman-root,podman-net,podman-pub,podman-rootless,nspawn,cargo,kbuild
for w in ${list//,/ }; do
  case $w in
    podman-root) w_podman_root ;; podman-net) w_podman_net ;; podman-pub) w_podman_pub ;; podman-rootless) w_podman_rootless ;; nspawn) w_nspawn ;; kbuild) w_kbuild ;; cargo) w_cargo ;; qemu-tcg) w_qemu_tcg ;;
    *) echo "unknown workload $w" >&2; rc=2 ;;
  esac || rc=1
done
exit $rc
