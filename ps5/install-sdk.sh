#!/usr/bin/env bash
set -euo pipefail
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
if [[ ${LKLFB_PS5_BUILD_ENV:-} != 1 ]]; then
    exec "$root/ps5/env/run" "$0" "$@"
fi

readarray -t pin < <(python3 - "$root/ps5/sdk.lock.json" <<'PY'
import json
import sys

with open(sys.argv[1], encoding='utf-8') as stream:
    lock = json.load(stream)
for key in ('name', 'tag', 'url', 'sha256'):
    print(lock[key])
PY
)
[[ ${#pin[@]} == 4 ]] || exit 1
name=${pin[0]}
tag=${pin[1]}
url=${pin[2]}
checksum=${pin[3]}
sdk=$root/.sdk
work=$root/build/ps5/sdk-install
mkdir -p "$work"
exec 9>"$work/install.lock"
flock 9

required=(
    bin/prospero-clang
    bin/prospero-clang++
    bin/prospero-ar
    toolchain/prospero.ini
    toolchain/prospero.cmake
    target/lib/libc++.a
    target/lib/libc++abi.a
    target/lib/libunwind.a
    target/include/c++/v1/vector
)
if [[ -f $sdk/.ps5-sdk-sha256 && $(<"$sdk/.ps5-sdk-sha256") == "$checksum" ]]; then
    for file in "${required[@]}"; do
        [[ -e $sdk/$file ]] || {
            echo "Incomplete SDK: $sdk/$file" >&2
            exit 1
        }
    done
    printf 'PS5_SDK_READY tag=%s sha256=%s path=%s\n' "$tag" "$checksum" "$sdk"
    exit 0
fi
if [[ -e $sdk ]]; then
    echo "Refusing to overwrite an unrecognized SDK at $sdk" >&2
    exit 1
fi
case "$url" in
    https://github.com/ps5-payload-dev/sdk/releases/download/*) ;;
    *) echo "SDK URL is not the official ps5-payload-dev release host: $url" >&2; exit 1 ;;
esac

archive=$work/$name-$tag.zip
stage=$(mktemp -d "$work/stage.XXXXXX")
trap 'rm -rf -- "$stage" "$archive.part"' EXIT
curl --fail --location --retry 3 "$url" --output "$archive.part"
printf '%s  %s\n' "$checksum" "$archive.part" | sha256sum --check --status || {
    echo "SDK checksum mismatch: $archive.part" >&2
    exit 1
}
printf 'PS5_SDK_VERIFIED tag=%s sha256=%s\n' "$tag" "$checksum"
mv -- "$archive.part" "$archive"
unzip -q "$archive" -d "$stage"
for file in "${required[@]}"; do
    [[ -e $stage/$name/$file ]] || {
        echo "SDK archive is missing $file" >&2
        exit 1
    }
done
printf '%s\n' "$checksum" > "$stage/$name/.ps5-sdk-sha256"
mv -- "$stage/$name" "$sdk"
rm -f -- "$archive"
printf 'PS5_SDK_INSTALLED tag=%s sha256=%s path=%s\n' "$tag" "$checksum" "$sdk"
"$sdk/bin/prospero-clang" --version
