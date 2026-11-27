#!/bin/sh
# Exercise the stock Ubuntu session stack from one PAM-created SSH session.
# Individual command failures are evidence: every probe records its real status.
set -u

probe_timeout=${LKL_SESSION_PROBE_TIMEOUT_SECONDS:-45}

run_probe()
{
    label=$1
    shift
    printf 'SESSION_PROBE_BEGIN label=%s uid=%s parent_pid=%s\n' \
        "$label" "$(id -u)" "$$"
    set +e
    timeout --signal=TERM "$probe_timeout" /bin/sh -c '
        label=$1
        shift
        body_base64=
        if test "$#" -eq 3 && test "$1" = /bin/sh && test "$2" = -euc; then
            body_base64=$(printf %s "$3" | base64 -w0)
        fi
        printf "SESSION_PROBE_EXEC label=%s pid=%s command=argv0:%s;body_base64:%s\n" \
            "$label" "$$" "$1" "$body_base64"
        exec "$@"
    ' lkl-session-probe "$label" "$@" </dev/null
    status=$?
    set -u
    printf 'SESSION_PROBE_STATUS label=%s status=%s\n' "$label" "$status"
}

run_shell()
{
    label=$1
    command=$2
    run_probe "$label" /bin/sh -euc "$command"
}

printf 'SESSION_STACK_REMOTE_BEGIN user=%s uid=%s pid=%s tty=%s\n' \
    "$(id -un)" "$(id -u)" "$$" "$(tty 2>&1 || :)"
printf 'SESSION_ENV HOME=%s USER=%s LOGNAME=%s SHELL=%s XDG_RUNTIME_DIR=%s XDG_SESSION_ID=%s DBUS_SESSION_BUS_ADDRESS=%s\n' \
    "${HOME-}" "${USER-}" "${LOGNAME-}" "${SHELL-}" \
    "${XDG_RUNTIME_DIR-}" "${XDG_SESSION_ID-}" \
    "${DBUS_SESSION_BUS_ADDRESS-}"

run_shell identity '
id
printf "SELF_STATUS_BEGIN\\n"
cat /proc/self/status
printf "SELF_STATUS_END\\n"
'

run_shell xdg_runtime '
runtime=${XDG_RUNTIME_DIR-}
printf "XDG_RUNTIME_DIR_VALUE=%s\\n" "$runtime"
test -n "$runtime"
stat -Lc "XDG_RUNTIME_DIR_STAT mode=%a uid=%u gid=%g type=%F" "$runtime"
test "$(stat -Lc %u "$runtime")" -eq "$(id -u)"
test "$(stat -Lc %a "$runtime")" = 700
probe=$runtime/lkl-session-stack.$$
(umask 077; : > "$probe")
stat -Lc "XDG_RUNTIME_FILE_STAT mode=%a uid=%u gid=%g" "$probe"
rm -f "$probe"
'

run_shell loginctl '
status=0
loginctl --no-pager list-sessions || status=$?
loginctl --no-pager list-seats || status=$?
loginctl --no-pager seat-status seat0 || status=$?
loginctl --no-pager show-user "$(id -u)" -p State -p RuntimePath -p Sessions -p Linger || status=$?
session=${XDG_SESSION_ID-}
if test -z "$session"; then
    session=$(loginctl --no-legend list-sessions 2>/dev/null | while read -r sid uid user seat rest; do
        test "$uid" = "$(id -u)" && { printf "%s\\n" "$sid"; break; }
    done) || :
fi
printf "LOGINCTL_SELECTED_SESSION=%s\\n" "$session"
if test -n "$session"; then
    loginctl --no-pager show-session "$session" -p Id -p User -p Name -p Type -p Class -p State -p Remote -p Service -p Leader || status=$?
    loginctl --no-pager session-status "$session" || status=$?
else
    status=1
fi
exit "$status"
'

run_shell dbus_session '
dbus-run-session -- /bin/sh -euc '\''
printf "DBUS_RUN_SESSION_ADDRESS=%s\\n" "$DBUS_SESSION_BUS_ADDRESS"
busctl --user --no-pager list
busctl --user --no-pager call org.freedesktop.DBus /org/freedesktop/DBus org.freedesktop.DBus ListNames
'\''
'

run_shell systemd_user '
systemctl --user --no-pager show -p Version -p SystemState -p ControlGroup -p RuntimeWatchdogUSec
systemctl --user --no-pager is-system-running
systemctl --user --no-pager status
'

run_shell systemd_run_user '
unit=lkl-session-transient-$$.service
systemd-run --user --wait --pipe --collect --unit="$unit" \
    /bin/sh -uc '\''printf "SYSTEMD_RUN_USER_CHILD uid=%s pid=%s runtime=%s\\n" "$(id -u)" "$$" "$XDG_RUNTIME_DIR"'\''
'

run_shell systemd_user_timer '
unit=lkl-session-timer-$$
marker=${XDG_RUNTIME_DIR:?}/$unit.done
rm -f "$marker"
systemd-run --user --unit="$unit" --on-active=1s \
    /usr/bin/touch "$marker"
status=0
count=0
while test "$count" -lt 20 && ! test -e "$marker"; do
    sleep 1
    count=$((count + 1))
done
if test -e "$marker"; then
    printf "SYSTEMD_USER_TIMER_FIRED marker=%s waits=%s\\n" "$marker" "$count"
else
    printf "SYSTEMD_USER_TIMER_NOT_FIRED marker=%s waits=%s\\n" "$marker" "$count"
    status=1
fi
systemctl --user --no-pager list-timers --all "$unit.timer" || status=$?
systemctl --user --no-pager show "$unit.timer" -p ActiveState -p Result -p TriggerUSec || status=$?
rm -f "$marker"
systemctl --user reset-failed "$unit.service" "$unit.timer" 2>/dev/null || :
exit "$status"
'

run_shell journal_user '
journalctl --user --no-pager -n 40 -o short-monotonic
journalctl --user --no-pager --list-boots
'

run_shell polkit_actions '
command -v pkaction
pkaction --verbose
'

run_shell polkit_pkexec '
command -v pkexec
pkexec --disable-internal-agent /usr/bin/id
'

run_shell accountsservice '
dpkg-query -W -f="ACCOUNTS_PACKAGE \${binary:Package} \${db:Status-Abbrev} \${Version}\\n" accountsservice 2>/dev/null || :
status=0
systemctl --no-pager is-active accounts-daemon.service || status=$?
busctl --system --no-pager status org.freedesktop.Accounts || status=$?
busctl --system --no-pager call org.freedesktop.Accounts \
    /org/freedesktop/Accounts org.freedesktop.Accounts FindUserByName s "$(id -un)" || status=$?
exit "$status"
'

run_shell display_manager '
for package in gdm3 lightdm; do
    dpkg-query -W -f="DISPLAY_MANAGER_PACKAGE \${binary:Package} \${db:Status-Abbrev} \${Version}\\n" "$package" 2>/dev/null || printf "DISPLAY_MANAGER_PACKAGE %s absent\\n" "$package"
done
status=0
systemctl --no-pager cat display-manager.service || status=$?
systemctl --no-pager is-enabled display-manager.service || status=$?
systemctl --no-pager status display-manager.service || status=$?
systemctl get-default || status=$?
loginctl --no-pager list-seats || status=$?
exit "$status"
'

run_shell gnome_keyring_secret_service '
dpkg-query -W -f="KEYRING_PACKAGE \${binary:Package} \${db:Status-Abbrev} \${Version}\\n" gnome-keyring libsecret-tools 2>/dev/null || :
command -v gnome-keyring-daemon
command -v secret-tool
dbus-run-session -- /bin/sh -euc '\''
gnome-keyring-daemon --start --components=secrets
busctl --user --no-pager status org.freedesktop.secrets
printf lkl-session-secret | secret-tool store --label="LKL session probe" lkl probe
secret-tool lookup lkl probe
secret-tool clear lkl probe
gnome-keyring-daemon --stop
'\''
'

run_shell sudo_root '
sudo -n /usr/bin/id
sudo_env=$(mktemp /tmp/lkl-session-sudo-env.XXXXXX)
trap '\''rm -f "$sudo_env"'\'' EXIT HUP INT TERM
sudo -n /usr/bin/env >"$sudo_env"
LC_ALL=C sort "$sudo_env"
'

run_shell sudo_target_user '
sudo -n -u nobody /usr/bin/id
sudo -n -u nobody /bin/sh -uc '\''printf "SUDO_TARGET home=%s user=%s logname=%s runtime=%s\\n" "${HOME-}" "${USER-}" "${LOGNAME-}" "${XDG_RUNTIME_DIR-}"'\''
'

run_shell pam_graphical_audit '
status=0
sshd_effective=$(mktemp /tmp/lkl-session-sshd.XXXXXX)
trap '\''rm -f "$sshd_effective"'\'' EXIT HUP INT TERM
sudo -n /usr/sbin/sshd -T >"$sshd_effective" || status=$?
grep "^usepam yes$" "$sshd_effective" || status=$?
for package in libpam-systemd libpam-modules libpam-modules-bin gnome-keyring; do
    dpkg-query -W -f="PAM_PACKAGE \${binary:Package} \${db:Status-Abbrev} \${Version}\\n" "$package" 2>/dev/null || printf "PAM_PACKAGE %s absent\\n" "$package"
done
for file in /etc/pam.d/sshd /etc/pam.d/sudo /etc/pam.d/login /etc/pam.d/gdm-password /etc/pam.d/gdm-autologin /etc/pam.d/lightdm /etc/pam.d/common-auth /etc/pam.d/common-account /etc/pam.d/common-session /etc/pam.d/common-session-noninteractive /etc/pam.d/common-environment; do
    if test -f "$file"; then
        printf "PAM_FILE_BEGIN %s\\n" "$file"
        cat "$file"
        printf "PAM_FILE_END %s\\n" "$file"
    else
        printf "PAM_FILE_ABSENT %s\\n" "$file"
    fi
done
find /usr/lib -type f \
    \( -name pam_systemd.so -o -name pam_env.so -o -name pam_gnome_keyring.so \) \
    -print 2>/dev/null
exit "$status"
'

run_shell locale '
locale
locale -a
localectl status
'

run_shell font_cache '
command -v fc-cache
fc-cache -r -v
font_list=$(mktemp /tmp/lkl-session-fonts.XXXXXX)
trap '\''rm -f "$font_list"'\'' EXIT HUP INT TERM
fc-list : family style file >"$font_list"
sed -n "1,40p" "$font_list"
'

run_shell update_alternatives '
base=$(mktemp -d /tmp/lkl-session-alt.XXXXXX)
trap '\''rm -rf "$base"'\'' EXIT HUP INT TERM
mkdir -p "$base/alternatives" "$base/admindir"
update-alternatives --altdir "$base/alternatives" --admindir "$base/admindir" \
    --install "$base/link" lkl-session-alt /bin/true 10
update-alternatives --altdir "$base/alternatives" --admindir "$base/admindir" \
    --query lkl-session-alt
"$base/link"
update-alternatives --altdir "$base/alternatives" --admindir "$base/admindir" \
    --remove-all lkl-session-alt
'

run_shell dpkg_reconfigure '
sudo -n env DEBIAN_FRONTEND=noninteractive NEEDRESTART_MODE=a \
    dpkg-reconfigure tzdata
sudo -n dpkg --audit
'

printf 'SESSION_STACK_REMOTE_END user=%s uid=%s pid=%s\n' \
    "$(id -un)" "$(id -u)" "$$"
