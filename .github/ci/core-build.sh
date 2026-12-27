#!/usr/bin/env bash
set -euo pipefail

mode=$1
image=$(python3 -c 'import json; print("localhost/" + json.load(open("ps5/env/env.lock.json"))["image"] + ":latest")')
image_id=$(podman image inspect --format '{{.Id}}' "$image")
source="$RUNNER_TEMP/lkl-upstream"
cache="$HOME/.cache/lkl-core"
ccache_dir="$HOME/.cache/inneros-ccache/kernel-ps5"
mkdir -p "$cache" "$ccache_dir"
extra=(--env "INNEROS_PROFILE=${INNEROS_PROFILE:-profiled}")
[[ ${MM_DIAG:-0} != 1 ]] || extra+=(--env LKL_MM_DIAG=1)
[[ ${CORE_DIAG:-0} != 1 ]] || extra+=(--env CORE_DIAG=1)
[[ ${G0_PROBE:-0} != 1 ]] || extra+=(--env PS5_G0_PROBE=1)
if [[ ${CACHE_COMPILE:-0} == 1 ]]; then
    # Every LKL entry builds under entries/<key>/: CCACHE_BASEDIR/NOHASHDIR make objects reusable across keys,
    # so an overlay edit recompiles only the files it changes (without them the seed hit 9%).
    extra+=(--env CORE_COMPILER_CACHE=ccache --env "CCACHE_DIR=$ccache_dir" --env CCACHE_COMPILERCHECK=content
            --env "CCACHE_BASEDIR=$HOME" --env CCACHE_NOHASHDIR=true
            --env CCACHE_MAXSIZE=1500M --volume "$ccache_dir:$ccache_dir")
fi
run() {
    podman run --rm --userns=keep-id \
        --volume "$GITHUB_WORKSPACE:$GITHUB_WORKSPACE" \
        --volume "$source:$source:ro" --volume "$cache:$cache" \
        --workdir "$GITHUB_WORKSPACE" \
        --env "LKL_SOURCE=$source" --env "CORE_KERNEL_CACHE=$cache/kernel-v1" \
        --env "CORE_BUILD_IMAGE_ID=$image_id" --env "CORE_BUILD_IMAGE_NAME=$image" \
        --env GIT_OPTIONAL_LOCKS=0 "${extra[@]}" "$image_id" "$@"
}
case "$mode" in
    identity)
        key=$(run ps5/release/build-core.sh "$CORE_BUILD_NAME" core-kernel-identity)
        [[ $key =~ ^[a-f0-9]{64}$ ]]
        entry="$cache/kernel-v1/entries/$key"
        {
            printf 'key=%s\npaths<<CI_KERNEL_OUTPUTS\n%s/complete.json\n' "$key" "$entry"
            PYTHONPATH=core/build python3 -c 'import sys; from kernel_cache import OUTPUTS; print(*(sys.argv[1] + "/kernel/" + name for name in OUTPUTS), sep="\n")' "$entry"
            printf 'CI_KERNEL_OUTPUTS\n'
        } >> "$GITHUB_OUTPUT"
        printf 'INNEROS_KERNEL_IMAGE id=%s kernel=%s\n' "$image_id" "$key"
        printf 'toolchain=%s\n' "$( { printf '%s\n' "$image_id"; run ccache --version; } | sha256sum | cut -d' ' -f1)" >> "$GITHUB_OUTPUT"
        ;;
    build)
        run bash -ec 'if [[ -n ${CCACHE_DIR:-} ]]; then ccache --zero-stats; fi; exec ps5/release/build-core.sh "$1"' -- "$CORE_BUILD_NAME"
        if [[ ${CACHE_COMPILE:-0} == 1 ]]; then
            run ccache --show-stats > "$RUNNER_TEMP/kernel-ps5-ccache.stats"
        fi
        ;;
    *) exit 2 ;;
esac
