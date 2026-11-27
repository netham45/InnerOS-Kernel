#!/bin/bash
# fixtures/steam/run-lkl.sh SLOT TIER BLOB(rel to CK) CK KIND TAG : boot the LKL guest on the blob (core RAM STEAM_MEM, default 2048, 16G disk), run the recipe, leave the guest UP for
# diagnosis (shut it down with core-interactive.py down --slot SLOT --poweroff-guest --reset-slot).   TIER 11|14.
set -u
SLOT=$1; TIER=$2; BL=$3; CK=$4; KIND=$5; TAG=$6; HERE=$(cd "$(dirname "$0")" && pwd)
export KVM_KMOD_KEY=${KVM_KMOD_KEY:-$HOME/lkl-freebsd/vm/id_ed25519}; PORT=$((2300+SLOT*10+2))
cd "$CK" && python3 scripts/core-interactive.py down --slot $SLOT --poweroff-guest --reset-slot > /dev/null 2>&1; sleep 8
python3 scripts/core-interactive.py up --slot $SLOT --tier $TIER --blob "$BL" --memory-mib ${STEAM_MEM:-2048} --disk-size 16G --ssh-port $PORT > /tmp/steam-up-$SLOT.log 2>&1 || { echo "up failed"; exit 3; }
mkdir -p "$HERE/../../artifacts/steam/lkl$TIER-$TAG"; echo "core_ram_mib=${STEAM_MEM:-2048} tier=$TIER blob=$(sha256sum "$BL" | cut -c1-16)" > "$HERE/../../artifacts/steam/lkl$TIER-$TAG/setup.txt"
exec "$HERE/run-guest.sh" $PORT "$KIND" "lkl$TIER-$TAG"
