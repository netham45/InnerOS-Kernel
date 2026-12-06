#!/usr/bin/env bash
set -euo pipefail

mode=$1
key=$CACHE_KEY
stage=$CACHE_STAGE
registry=ghcr.io/${GITHUB_REPOSITORY,,}-ci-cache
readarray -t paths < <(printf '%s\n' "$CACHE_PATHS" | awk 'NF')
for i in "${!paths[@]}"; do
    paths[i]=${paths[i]/#\~\//$HOME/}
    path=$(realpath -ms -- "${paths[i]}")
    case "$path" in
        "$GITHUB_WORKSPACE/"*|"$RUNNER_TEMP/"*|"$HOME/.cache/"*) ;;
        *) echo "Invalid cache path: $path" >&2; exit 1 ;;
    esac
    paths[i]=${path#/}
done
(( ${#paths[@]} ))
[[ $key =~ ^[a-z0-9][a-z0-9_.-]{0,127}$ && $CACHE_CAP =~ ^[0-9]+$ ]]
mkdir -p "$stage"

report() {
    printf 'INNEROS_CACHE status=%s store=%s key=%s seconds=%s bytes=%s\n' "$1" "$2" "$3" "$SECONDS" "$4"
}

unpack() {
    local matched=$1 bytes sha
    bytes=$(stat -c %s "$stage/payload.tar.zst")
    (( bytes <= CACHE_CAP ))
    sha=$(sha256sum "$stage/payload.tar.zst" | cut -d' ' -f1)
    jq -e --arg key "$matched" --arg sha "$sha" '. == {key:$key,sha256:$sha}' "$stage/input.json" >/dev/null
    tar --zstd --extract --file "$stage/payload.tar.zst" --directory / --no-same-owner -- "${paths[@]}"
    report hit "$2" "$matched" "$bytes"
    echo 'hit=true' >> "$GITHUB_OUTPUT"
}

resolve() {
    oras resolve "${auth_args[@]}" "$1:$2" 2>/dev/null
}

auth_args=()
login() {
    local auth
    auth=$(mktemp)
    printf '{}\n' > "$auth"
    auth_args=(--registry-config "$auth")
    trap 'rm -f -- "${auth_args[1]}"' EXIT
    printf '%s' "$CACHE_TOKEN" | oras login "${auth_args[@]}" --username "$GITHUB_ACTOR" --password-stdin ghcr.io
}

case "$mode" in
    restore)
        if [[ -n $CACHE_MATCHED && ( "$CACHE_MATCHED" == "$key" || ( -n $CACHE_SEED && "$CACHE_MATCHED" == "$CACHE_SEED"* ) ) ]]; then
            unpack "$CACHE_MATCHED" actions
            exit
        fi
        if [[ -n $CACHE_TOKEN ]]; then login >/dev/null 2>&1 || true; fi
        candidates=("$key")
        if [[ -n $CACHE_SEED ]]; then
            for i in {1..7}; do candidates+=("$CACHE_SEED$(date -u -d "$i days ago" +%F)"); done
        fi
        for matched in "${candidates[@]}"; do
            for source in "$registry" ${CACHE_FALLBACK:+"ghcr.io/$CACHE_FALLBACK"}; do
                digest=$(resolve "$source" "$matched") || continue
                [[ $digest =~ ^sha256:[a-f0-9]{64}$ ]] || continue
                echo "INNEROS_CACHE manifest=$source@$digest"
                if oras pull "${auth_args[@]}" --no-tty --output "$stage" "$source@$digest"; then
                    unpack "$matched" "$source"
                    exit
                fi
                rm -f -- "$stage/input.json" "$stage/payload.tar.zst"
            done
        done
        report miss all "$key" 0
        ;;
    save)
        [[ ${GITHUB_EVENT_NAME} == push || ${GITHUB_EVENT_NAME} == workflow_dispatch ]] || exit 0
        [[ $GITHUB_REF == refs/heads/* || $GITHUB_REF == refs/tags/* ]] || exit 0
        for path in "${paths[@]}"; do [[ -e /$path ]] || exit 0; done
        cd "$stage"
        if [[ -n $CACHE_SEED ]]; then
            [[ -s $CACHE_STATS ]] || exit 0
            cat -- "$CACHE_STATS"
            # Each CI setup zeros counters after restore. Misses are the compiles that can add objects.
            grep -Eq '^ *Misses: +[1-9]' "$CACHE_STATS" || exit 0
        fi
        tar --directory / --use-compress-program='zstd -T2 -1' --create --file payload.tar.zst -- "${paths[@]}"
        bytes=$(stat -c %s payload.tar.zst)
        if (( bytes > CACHE_CAP )); then
            report over-cap local "$key" "$bytes"
            exit 0
        fi
        sha=$(sha256sum payload.tar.zst | cut -d' ' -f1)
        jq -n --arg key "$key" --arg sha "$sha" '{key:$key,sha256:$sha}' > input.json
        report packed local "$key" "$bytes"
        echo 'packed=true' >> "$GITHUB_OUTPUT"
        # No registry authentication files are placed under a cached path.
        if ! login; then
            echo '::warning::CI cache registry authentication failed'
            exit 0
        fi
        if resolve "$registry" "$key" >/dev/null; then
            report already-present "$registry" "$key" "$bytes"
            exit 0
        fi
        started=$SECONDS
        if oras push "${auth_args[@]}" --no-tty \
            --artifact-type application/vnd.inneros.ci-cache.v2 \
            --annotation "org.opencontainers.image.source=https://github.com/$GITHUB_REPOSITORY" \
            "$registry:$key" input.json:application/json payload.tar.zst:application/zstd; then
            SECONDS=$(( SECONDS - started ))
            report saved "$registry" "$key" "$bytes"
        else
            echo "::warning::CI cache registry upload failed for $key"
        fi
        ;;
    *) exit 2 ;;
esac
