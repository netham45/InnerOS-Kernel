#!/bin/sh
# Runs in Plasma's real user session (X11 or Wayland), inheriting its display socket.
set -u
home=/home/ps5bench
url=http://127.0.0.1:8765
http_log=$home/ps5wl-http.log
mark() {
    printf 'bench_load unix_s=%s action=%s result=%s %s\n' "$(date +%s)" "$1" "$2" "${3:-}" >> "$home/ps5wl-graphics.log"
}
# Keep each diagnostic in its own file: Firefox, GL and Vulkan output must not
# overwrite one another's cause. Relay at most 80 short lines per probe.
relay_detail() {
    action=$1 index=$2 file=$3 max=$4
    count=0
    while IFS= read -r line || [ -n "$line" ]; do
        [ "$count" -lt "$max" ] || break
        mark "$action" diagnostic "index=$index line=$(printf '%.320s' "$line")"
        count=$((count + 1))
    done < "$file"
    mark "$action" diagnostic "index=$index relayed=$count total_lines=$(wc -l < "$file")"
}
# Preserve the first-present ordering without flooding the relay with raw
# WAYLAND_DEBUG. In a hang, the final "phase=begin" line names the wait.
relay_wsi_detail() {
    file=$1 count=0
    while IFS= read -r line || [ -n "$line" ]; do
        case "$line" in
            bench_wsi*|*wl_surface@*|*wl_buffer@*|*zwp_linux_dmabuf*|*wp_presentation*)
                [ "$count" -lt 120 ] || break
                mark vkcube_probe wsi "line=$(printf '%.320s' "$line")"
                count=$((count + 1))
                ;;
        esac
    done < "$file"
    mark vkcube_probe wsi "relayed=$count total_lines=$(wc -l < "$file")"
}
case "${XDG_SESSION_TYPE:-}" in
    wayland)
        cube=vkcube-wayland
        ;;
    *)
        cube=vkcube
        ;;
esac
mark graphics_session begin "display=${DISPLAY:-unset} type=${XDG_SESSION_TYPE:-unset}"
python3 -m http.server 8765 --bind 127.0.0.1 --directory /opt/ps5wl-benchmark/pages \
    >> "$http_log" 2>&1 &
http_pid=$!
firefox_pid=
mark vulkaninfo_probe begin "display=${DISPLAY:-unset} type=${XDG_SESSION_TYPE:-unset}"
timeout -k 5s 30s vulkaninfo --summary > "$home/ps5wl-vulkaninfo.log" 2>&1
mark vulkaninfo_probe end "rc=$?"
relay_detail vulkaninfo_probe 0 "$home/ps5wl-vulkaninfo.log" 80
mark vkcube_probe begin "client=$cube frames=60 loader_debug=error,warn wsi_layer=yes wayland_debug=client type=${XDG_SESSION_TYPE:-unset}"
timeout -k 5s 30s env VK_LOADER_DEBUG=error,warn \
    VK_INSTANCE_LAYERS=VK_LAYER_PS5WL_wsi_trace WAYLAND_DEBUG=client \
    "$cube" --c 60 > "$home/ps5wl-vkcube-probe.log" 2>&1
mark vkcube_probe end "rc=$? client=$cube"
relay_detail vkcube_probe 0 "$home/ps5wl-vkcube-probe.log" 40
relay_wsi_detail "$home/ps5wl-vkcube-probe.log"
cycle=0
firefox_launch_s=0
while :; do
    cycle=$((cycle + 1))
    mark graphics_cycle begin "index=$cycle"
    if [ -z "$firefox_pid" ] &&
            systemctl is-active --quiet snapd.seeded.service &&
            snap list firefox >/dev/null 2>&1; then
        mark firefox_launch begin
        firefox --new-window "$url/index.html" >> "$home/ps5wl-graphics-details.log" 2>&1 &
        firefox_pid=$!
        firefox_launch_s=$(date +%s)
        mark firefox_launch started "pid=$firefox_pid"
    fi
    if [ -n "$firefox_pid" ] && grep -Fq '"GET /index.html ' "$http_log"; then
        if timeout -k 5s 35s firefox --new-tab "$url/tiles.html" \
                >> "$home/ps5wl-graphics-details.log" 2>&1; then
            mark firefox_page ok "index=$cycle"
        else
            rc=$?
            mark firefox_page error "index=$cycle rc=$rc"
            tail -n 12 "$home/ps5wl-graphics-details.log" | while IFS= read -r line; do
                mark firefox_page diagnostic "index=$cycle line=$(printf '%.320s' "$line")"
            done
        fi
    elif [ -z "$firefox_pid" ]; then
        mark firefox_page deferred "index=$cycle snapd_seeded=no"
    else
        mark firefox_page deferred "index=$cycle initial_page_pending"
        if [ "$firefox_pid" != failed ] &&
                { ! kill -0 "$firefox_pid" 2>/dev/null ||
                  [ "$(($(date +%s) - firefox_launch_s))" -ge 180 ]; }; then
            if kill -0 "$firefox_pid" 2>/dev/null; then
                mark firefox_launch error "first_page_timeout=180s"
            else
                wait "$firefox_pid"
                rc=$?
                mark firefox_launch error "rc=$rc first_page=no"
            fi
            tail -n 12 "$home/ps5wl-graphics-details.log" | while IFS= read -r line; do
                mark firefox_launch diagnostic "line=$(printf '%.320s' "$line")"
            done
            firefox_pid=failed
        fi
    fi
    mark glxgears begin "index=$cycle"
    timeout -k 5s 45s glxgears -geometry 960x600 \
        >> "$home/ps5wl-graphics-details.log" 2>&1 &
    glx_pid=$!
    mark vkcube begin "index=$cycle client=$cube"
    timeout -k 5s 45s "$cube" \
        > "$home/ps5wl-vkcube-last.log" 2>&1 &
    vk_pid=$!
    wait "$glx_pid"
    glx_rc=$?
    mark glxgears end "index=$cycle rc=$glx_rc"
    wait "$vk_pid"
    vk_rc=$?
    mark vkcube end "index=$cycle rc=$vk_rc"
    if [ "$vk_rc" -ne 124 ]; then
        relay_detail vkcube "$cycle" "$home/ps5wl-vkcube-last.log" 40
    fi
    mark graphics_cycle end "index=$cycle"
    sleep 3
done
