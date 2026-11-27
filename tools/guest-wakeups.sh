#!/bin/sh
# guest-wakeups.sh [SECONDS=60] [SAMPLE_INTERVAL=1]  -- per-thread wake-up rates of an (idle) Linux system from /proc only (no tracer, no package, nothing written):
#   * voluntary_ctxt_switches / nonvoluntary_ctxt_switches of every thread before and after SECONDS (each voluntary switch = one block + one later wake-up);
#   * the syscall each thread is blocked in, sampled every SAMPLE_INTERVAL seconds from /proc/<tid>/syscall (readable only for threads of the caller's uid / as root) and the kernel wait channel (wchan).
# Output (TSV on stdout), sorted by wake-ups/s:  ==wakeups==  comm tid vol/s nonvol/s ;  ==blocked-in==  comm syscall(name or nr) wchan samples ;  ==total==  threads vol/s nonvol/s.
# The same script runs unchanged on the PS5 guest and on a reference Linux (native or VM) so that the rates are comparable.
secs=${1:-60}; iv=${2:-1}
snap() { for d in /proc/[0-9]*/task/[0-9]*; do
    [ -r "$d/status" ] || continue
    awk -v d="$d" '/^Name:/{n=$2} /^voluntary_ctxt_switches:/{v=$2} /^nonvoluntary_ctxt_switches:/{w=$2} END{split(d,a,"/"); print a[5], n, v+0, w+0}' "$d/status" 2>/dev/null
  done; }
tmp=${TMPDIR:-/tmp}/guest-wakeups.$$; mkdir -p "$tmp" || exit 1
snap > "$tmp/a"
n=0; : > "$tmp/s"
end=$(( $(date +%s) + secs ))
while [ "$(date +%s)" -lt "$end" ]; do
    for d in /proc/[0-9]*/task/[0-9]*; do
        c=$(cat "$d/comm" 2>/dev/null) || continue
        sc=$(cut -d' ' -f1 "$d/syscall" 2>/dev/null); wc=$(cat "$d/wchan" 2>/dev/null)
        [ -n "$sc" ] && [ "$sc" != running ] && echo "$c|$sc|$wc" >> "$tmp/s"
    done
    sleep "$iv"
done
snap > "$tmp/b"
echo "==wakeups=="
awk -v secs="$secs" 'NR==FNR{v[$1]=$3; w[$1]=$4; next} ($1 in v){dv=$3-v[$1]; dw=$4-w[$1]; if (dv<0) dv=0; if (dw<0) dw=0; tv+=dv; tw+=dw; nt++; if (dv+dw>0) printf "%s\t%s\t%.2f\t%.2f\n", $2, $1, dv/secs, dw/secs} END{printf "TOTAL\t%d threads\t%.2f\t%.2f\n", nt, tv/secs, tw/secs > "/dev/stderr"}' "$tmp/a" "$tmp/b" | sort -t"$(printf '\t')" -k3,3 -nr | head -40
echo "==blocked-in=="
sort "$tmp/s" | uniq -c | sort -nr | head -40 | awk '{c=$1; $1=""; sub(/^ /,""); n=split($0,p,"|"); printf "%s\t%s\t%s\t%d\n", p[1], p[2], p[3], c}'
rm -rf "$tmp"
