#!/bin/sh
# Run inside either FreeBSD tier with the matching production blob/module loaded.
# No packages are needed. Retain the caller's panic-aware VM receipt: a panic
# terminates this script before its required summary and fails the VM command.
set -u

if [ "$#" -lt 1 ] || [ "$#" -gt 2 ] || [ ! -f "$1" ]; then
    echo 'usage: loader_preboot_ctl_native.sh /path/to/lklctl [iterations]' >&2
    exit 2
fi
ctl=$1
iterations=${2:-40}
case $iterations in ''|*[!0-9]*) echo 'iterations must be positive' >&2; exit 2;; esac
if [ "$iterations" -eq 0 ]; then echo 'iterations must be positive' >&2; exit 2; fi
checks=0
failed=0

case_run() {
    name=$1
    expected=$2
    shift 2
    output=$("$ctl" "$@" 2>&1)
    rc=$?
    checks=$((checks + 1))
    ok=0
    case $expected in
        pass) [ "$rc" -eq 0 ] && ok=1 ;;
        fail) [ "$rc" -eq 1 ] && ok=1 ;;
        enXIO)
            if [ "$rc" -eq 1 ]; then
                case $output in *'"errno":6'*) ok=1;; esac
            fi ;;
        invalid)
            if [ "$rc" -eq 1 ]; then
                case $output in *'"operation":"boot","errno":22'*) ok=1;; esac
            fi ;;
        state)
            if [ "$rc" -eq 0 ]; then
                case $output in *'"operation":"state","state":1'*) ok=1;; esac
            fi ;;
        snapshot)
            if [ "$rc" -eq 0 ]; then
                kind=$2
                case $output in *'"operation":"snapshot"'*)
                    case $output in *"\"kind\":\"$kind\""*)
                        if [ "$kind" = tasks ]; then
                            case $output in *'"count":0,"total":0'*) ok=1;; esac
                        else
                            case $output in *'"state":1'*) ok=1;; esac
                        fi ;;
                    esac ;;
                esac
            fi ;;
    esac
    if [ "$ok" -eq 0 ]; then
        failed=$((failed + 1))
        printf 'FAIL name=%s rc=%s expected=%s\n%s\n' "$name" "$rc" "$expected" "$output"
    else
        printf 'PASS name=%s rc=%s expected=%s\n' "$name" "$rc" "$expected"
    fi
}

case_run init pass init
case_run state-after-init state state
missing="/tmp/lkl-preboot-absent-$$.ext4"
if [ -e "$missing" ]; then echo 'missing fixture path already exists' >&2; exit 2; fi
case_run boot-missing-input fail boot --ram-mib 512 --disk-ro "$missing" --init /sbin/init
# Unlike the missing disk (refused by the CLI), this BOOT reaches the core:
# the kernel rejects a 1 ms watchdog before lkl_host_init, leaving host_up=0.
case_run boot-rejected-before-host-init invalid boot --ram-mib 512 --lease-watchdog-ms 1 --init /sbin/init
case_run state-after-failed-boot state state
n=0
while [ "$n" -lt "$iterations" ]; do
    case_run "$n:console-read-out" enXIO console read-out
    case_run "$n:console-read-err" enXIO console read-err
    case_run "$n:console-write-in" enXIO console write-in x
    case_run "$n:console-hup-in" enXIO console hup-in
    case_run "$n:console-winsize" enXIO console winsize 24 80
    case_run "$n:spawn" enXIO spawn --console /mnt/x
    case_run "$n:wait" enXIO wait 1
    case_run "$n:logs" pass logs
    for kind in cpu ext-user core tasks net build perf lease census; do
        case_run "$n:snapshot-$kind" snapshot snapshot "$kind"
    done
    n=$((n + 1))
done
case_run state-after-loops state state
if [ "$failed" -eq 0 ]; then passed=true; else passed=false; fi
printf '{"kind":"summary","checks":%s,"failed_checks":%s,"passed":%s}\n' "$checks" "$failed" "$passed"
[ "$failed" -eq 0 ]
