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

tags_for() {
    oras repo tags "${source_auth[@]}" "$1" 2>/dev/null
}

published_tag() {
    # Exact keys: the first writer wins.  Seeds (an object cache): the newest writer wins, so every compiling
    # run's new objects reach the next build instead of the first snapshot of the day freezing the seed.
    local input=$1 tag order=()
    [[ -z $CACHE_SEED ]] || order=(-r)
    while IFS= read -r tag; do
        if [[ $tag == "$input" || ( $tag == "$input."* && ${tag#"$input."} =~ ^[a-f0-9]{16}$ ) ]]; then
            printf '%s\n' "$tag"
            return 0
        fi
    done < <(LC_ALL=C sort "${order[@]}" <<< "$2")
    return 1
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

prune() {
    local family versions owner package id
    owner=${GITHUB_REPOSITORY_OWNER,,}
    package=${registry##*/}
    family=$(sed -E 's/-[a-f0-9]{64}(-[0-9]{4}-[0-9]{2}-[0-9]{2})?$//' <<< "$key")
    [[ $family != "$key" ]] || return 0
    local api="users/$owner/packages/container/$package/versions"
    versions=$(GH_TOKEN=$CACHE_TOKEN gh api --paginate --slurp "$api?per_page=100" | jq -r --arg family "$family-" --argjson seed "$([[ -n $CACHE_SEED ]] && echo true || echo false)" '
        add | map(select((.metadata.container.tags | length) == 1)
        | .tag = .metadata.container.tags[0] | select(.tag | startswith($family))
        | .key = (.tag | sub("\\.[a-f0-9]{16}$"; "")))
        | group_by(.key) | map(sort_by(.tag) | if $seed then reverse else . end)
        | sort_by(.[0].created_at) | reverse | to_entries[]
        | (if .key < 2 then .value[1:] else .value end)[] | .id') || return
    for id in $versions; do
        GH_TOKEN=$CACHE_TOKEN gh api -X DELETE "$api/$id" || return
    done
}

case "$mode" in
    restore)
        if [[ $CACHE_MATCHED == "$key" ]]; then
            unpack "$CACHE_MATCHED" actions
            exit
        fi
        if [[ -n $CACHE_TOKEN ]]; then login >/dev/null 2>&1 || true; fi
        candidates=("$key")
        if [[ -n $CACHE_SEED ]]; then
            for i in {1..7}; do candidates+=("$CACHE_SEED$(date -u -d "$i days ago" +%F)"); done
        fi
        sources=("$registry")
        [[ -z $CACHE_FALLBACK ]] || sources+=("ghcr.io/$CACHE_FALLBACK")
        declare -A tags
        for source in "${sources[@]}"; do
            source_auth=()
            if [[ $source == "$registry" ]]; then source_auth=("${auth_args[@]}"); fi
            tags[$source]=$(tags_for "$source") || tags[$source]=''
        done
        download="$stage/registry"
        for matched in "${candidates[@]}"; do
            if [[ $CACHE_MATCHED == "$matched" ]]; then
                unpack "$matched" actions
                exit
            fi
            for source in "${sources[@]}"; do
                tag=$(published_tag "$matched" "${tags[$source]}") || continue
                source_auth=()
                if [[ $source == "$registry" ]]; then source_auth=("${auth_args[@]}"); fi
                digest=$(oras resolve "${source_auth[@]}" "$source:$tag" 2>/dev/null) || continue
                [[ $digest =~ ^sha256:[a-f0-9]{64}$ ]] || continue
                echo "INNEROS_CACHE manifest=$source@$digest"
                if oras pull "${source_auth[@]}" --no-tty --output "$download" "$source@$digest"; then
                    stage=$download unpack "$matched" "$source"
                    exit
                fi
                rm -f -- "$download/input.json" "$download/payload.tar.zst"
            done
        done
        report miss all "$key" 0
        ;;
    stage|save|save-staged)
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
        if [[ $mode == save-staged ]]; then
            [[ -f input.json && -f payload.tar.zst ]] || exit 0
        else
            rm -f -- input.json
            tar --directory / --use-compress-program='zstd -T2 -1' --create --file payload.tar.zst -- "${paths[@]}"
        fi
        bytes=$(stat -c %s payload.tar.zst)
        if (( bytes > CACHE_CAP )); then
            report over-cap local "$key" "$bytes"
            exit 0
        fi
        sha=$(sha256sum payload.tar.zst | cut -d' ' -f1)
        if [[ $mode == save-staged ]]; then
            jq -e --arg key "$key" --arg sha "$sha" '. == {key:$key,sha256:$sha}' input.json >/dev/null
        else
            jq -n --arg key "$key" --arg sha "$sha" '{key:$key,sha256:$sha}' > input.json
        fi
        report packed local "$key" "$bytes"
        [[ $mode != stage ]] || exit 0
        echo 'packed=true' >> "$GITHUB_OUTPUT"
        # No registry authentication files are placed under a cached path.
        if ! login; then
            echo '::warning::CI cache registry authentication failed'
            exit 0
        fi
        source_auth=("${auth_args[@]}")
        if [[ -z $CACHE_SEED ]] && published_tag "$key" "$(tags_for "$registry")" >/dev/null; then
            report already-present "$registry" "$key" "$bytes"
            exit 0
        fi
        # Tags include the writer ID so simultaneous misses never overwrite
        # an existing archive. Readers deterministically prefer the first
        # run; retention removes duplicate versions of the same input.
        tag="$key.$(printf '%012x%04x' "$GITHUB_RUN_ID" "$GITHUB_RUN_ATTEMPT")"
        [[ ${#tag} -le 128 ]]
        started=$SECONDS
        if oras push "${auth_args[@]}" --no-tty \
            --artifact-type application/vnd.inneros.ci-cache.v2 \
            --annotation "org.opencontainers.image.source=https://github.com/$GITHUB_REPOSITORY" \
            "$registry:$tag" input.json:application/json payload.tar.zst:application/zstd; then
            SECONDS=$(( SECONDS - started ))
            report saved "$registry" "$key" "$bytes"
            prune || echo "::warning::CI cache registry retention could not prune $key"
        else
            echo "::warning::CI cache registry upload failed for $key"
        fi
        ;;
    *) exit 2 ;;
esac
