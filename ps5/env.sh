#!/usr/bin/env bash
# Source inside ps5/env/run when invoking PS5 tools directly.
_lklfb_root=$(CDPATH= cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
export PS5_PAYLOAD_SDK="$_lklfb_root/.sdk"
export LLVM_CONFIG=${LLVM_CONFIG:-/usr/bin/llvm-config}
IFS=: read -r -a _lklfb_path_entries <<< "$PATH"
PATH="$_lklfb_root/ps5/cross/bin:$PS5_PAYLOAD_SDK/bin"
for _lklfb_entry in "${_lklfb_path_entries[@]}"; do
    case "$_lklfb_entry" in
        "$_lklfb_root/ps5/cross/bin"|"$PS5_PAYLOAD_SDK/bin") ;;
        *) PATH+=":$_lklfb_entry" ;;
    esac
done
export PATH
unset _lklfb_root _lklfb_entry _lklfb_path_entries
