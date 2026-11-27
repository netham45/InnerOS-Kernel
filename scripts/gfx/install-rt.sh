#!/bin/bash
# install-rt.sh MNT   (root, in the native VM; MNT = the mounted gfx image): stage 4 for the language-runtime / test-suite bug hunt.  Stock noble packages for Go, Python (+ its regrtest suite),
# Node.js, OpenJDK and the PostgreSQL build dependencies; OFFLINE data under /opt/rt so the guest needs no network: the PostgreSQL 16.4 source tree built in place (make check + pgbench),
# the Node.js 18.19.1 source tarball's test/ and tools/ (the version of Ubuntu's nodejs), and (java) a Minecraft server jar plus a bot.
set -eu
mnt=$1
for m in dev dev/pts proc sys; do mountpoint -q "$mnt/$m" || mount --bind "/$m" "$mnt/$m"; done
rm -f "$mnt/etc/resolv.conf"; cp /etc/resolv.conf "$mnt/etc/resolv.conf"
printf '#!/bin/sh\nexit 101\n' > "$mnt/usr/sbin/policy-rc.d"; chmod +x "$mnt/usr/sbin/policy-rc.d"
chroot "$mnt" env DEBIAN_FRONTEND=noninteractive apt-get update -qq
chroot "$mnt" env DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
  golang-go golang-src libpython3.12-testsuite python3-dev nodejs npm openjdk-21-jdk-headless \
  build-essential bison flex libreadline-dev zlib1g-dev libicu-dev libssl-dev libxml2-dev pkg-config perl git curl ca-certificates bzip2 xz-utils
d="$mnt/opt/rt"; mkdir -p "$d"
PGV=16.4
if [ ! -d "$d/postgresql-$PGV" ]; then
  chroot "$mnt" sh -c "curl -fsSL https://ftp.postgresql.org/pub/source/v$PGV/postgresql-$PGV.tar.bz2 | tar -C /opt/rt -xj"
  chroot "$mnt" sh -c "cd /opt/rt/postgresql-$PGV && ./configure --prefix=/opt/rt/pg-inst >/tmp/pg-configure.log 2>&1 && make -j2 >/tmp/pg-make.log 2>&1 && make -C src/bin/pgbench >/dev/null 2>&1 && make -C contrib/pgbench >/dev/null 2>&1 || true"
  # prebuild what `make check` needs so the timed run is the tests, not the compile
  chroot "$mnt" sh -c "cd /opt/rt/postgresql-$PGV && make -C src/test/regress all >/dev/null 2>&1; make -C src/bin/pgbench >/dev/null 2>&1; make install >/tmp/pg-install.log 2>&1"
  chroot "$mnt" chown -R 1000:1000 "/opt/rt/postgresql-$PGV" /opt/rt/pg-inst
fi
NV=18.19.1
if [ ! -d "$d/node-v$NV" ]; then
  chroot "$mnt" sh -c "curl -fsSL https://nodejs.org/dist/v$NV/node-v$NV.tar.xz | tar -C /opt/rt -xJ"
  rm -rf "$d/node-v$NV/deps" "$d/node-v$NV/doc" "$d/node-v$NV/benchmark"       # tests need test/ and tools/ only
fi
if [ ! -s "$d/server.jar" ]; then
  M=$(curl -fsSL https://piston-meta.mojang.com/mc/game/version_manifest_v2.json | python3 -c 'import json,sys; m=json.load(sys.stdin); print([v["url"] for v in m["versions"] if v["id"]=="1.20.4"][0])')
  U=$(curl -fsSL "$M" | python3 -c 'import json,sys; print(json.load(sys.stdin)["downloads"]["server"]["url"])')
  curl -fsSL -o "$d/server.jar" "$U"
fi
mkdir -p "$d/bot"; chroot "$mnt" sh -c 'cd /opt/rt/bot && [ -d node_modules/mineflayer ] || npm install --no-audit --no-fund mineflayer@4.20.1 >/tmp/npm-bot.log 2>&1' || true
chroot "$mnt" chown -R 1000:1000 /opt/rt
rm -f "$mnt/usr/sbin/policy-rc.d" "$mnt/etc/resolv.conf"; ln -s ../run/systemd/resolve/stub-resolv.conf "$mnt/etc/resolv.conf"
chroot "$mnt" env DEBIAN_FRONTEND=noninteractive apt-get clean; rm -rf "$mnt/var/lib/apt/lists"/*
du -sh "$d"; df -h "$mnt" | tail -1
