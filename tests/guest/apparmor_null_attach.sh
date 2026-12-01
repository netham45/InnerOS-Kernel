#!/bin/sh
# Run as root in an AppArmor-enabled Ubuntu guest. A denied exec in complain
# mode creates a null learning profile; the following child transition walks it.
set -eu

shell=/tmp/lkl-aa-null-attach-shell
policy=/tmp/lkl-aa-null-attach.policy
command -v apparmor_parser >/dev/null
cp /bin/dash "$shell"
cat > "$policy" <<'POLICY'
profile lkl-aa-null-attach /tmp/lkl-aa-null-attach-shell flags=(complain) {
  /tmp/lkl-aa-null-attach-shell mr,
  /usr/bin/true cx,
}
POLICY
cleanup() {
    apparmor_parser -R "$policy"
    rm -f "$policy" "$shell"
}
trap cleanup EXIT
apparmor_parser -r "$policy"
# The first exec creates a synthetic child learning profile. The second
# searches that child list for a cx destination. There is deliberately no
# matching child, so it must return EACCES rather than faulting in find_attach.
if "$shell" -c '/usr/bin/false || :; /usr/bin/true'; then
    echo 'unexpected child transition succeeded' >&2
    exit 1
else
    status=$?
    [ "$status" -eq 126 ] || exit "$status"
fi
printf 'APPARMOR_NULL_ATTACH_PASS\n'
