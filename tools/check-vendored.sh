#!/bin/bash
# Keeps the emulator's copies of other repos' sources honest.
#
# The ULP shim answers pathfinding by compiling the exact file the LP core
# binary is built from, and it shares graceloader_ulp.h with the apps. That is
# only worth anything while the copies really are the same bytes: if the app's
# search and the emulator's search drift apart, the emulator happily returns a
# route the badge would never return, which is the worst possible failure for a
# tool whose whole job is "tell me what the badge will do before I have a
# badge". So this compares, and says so loudly.
#
# It also checks the trap list against what the real graceloader exports, for
# the ULP symbols: an app.so that links on a badge must link here too.
set -u

here="$(cd "$(dirname "$0")/.." && pwd)"
apps="${APPS_ROOT:-$here/..}"

template="$apps/tanmatsu-template-grace"
synthminer="$apps/tanmatsu-synthminer-grace"
graceloader="$apps/tanmatsu-graceloader"

status=0

check_copy() {
    local vendored="$1" upstream="$2" how="$3"
    if [ ! -f "$upstream" ]; then
        echo "MISSING  $upstream"
        echo "         cannot verify $vendored"
        status=1
        return
    fi
    if diff -u "$upstream" "$vendored" > /dev/null; then
        echo "ok       $vendored"
    else
        echo "STALE    $vendored"
        echo "         differs from $upstream"
        echo "         fix: cp $upstream $vendored"
        echo "         why: $how"
        status=1
    fi
}

check_copy "$here/include/graceloader_ulp.h" \
           "$template/include/graceloader_ulp.h" \
           "the ABI both sides of the mailbox agree on comes from the app template"

check_copy "$here/src/shims/ulp/pathfind_core.c" \
           "$synthminer/main/game/pathfind_core.c" \
           "the emulator must search exactly as the LP core binary searches"

check_copy "$here/src/shims/ulp/game/pathfind_core.h" \
           "$synthminer/main/game/pathfind_core.h" \
           "same file, same layout, same bounds"

# --- trap list vs. the real loader's exported symbols ---------------------
exported="$graceloader/main/symbol_export/all"
if [ ! -f "$exported" ]; then
    echo "MISSING  $exported"
    status=1
else
    missing=$(grep -o 'graceloader_ulp_[a-z_]*' "$exported" | sort -u | while read -r sym; do
        grep -q "X($sym)" "$here/src/shims/trap_list.h" || echo "$sym"
    done)
    extra=$(grep -o 'X(graceloader_ulp_[a-z_]*)' "$here/src/shims/trap_list.h" | sed 's/X(//; s/)//' | sort -u | while read -r sym; do
        grep -qx "$sym" "$exported" || echo "$sym"
    done)
    if [ -n "$missing" ]; then
        echo "STALE    src/shims/trap_list.h"
        echo "         the real graceloader exports these and this emulator does not answer them:"
        echo "$missing" | sed 's/^/           /'
        echo "         why: the same app.so links on a badge and fails to link here"
        status=1
    else
        echo "ok       src/shims/trap_list.h (ulp symbols)"
    fi
    if [ -n "$extra" ]; then
        echo "STALE    src/shims/trap_list.h"
        echo "         this emulator answers ULP symbols the real graceloader does not export:"
        echo "$extra" | sed 's/^/           /'
        echo "         why: an app built against them here would not link on a badge"
        status=1
    fi
fi

if [ "$status" -eq 0 ]; then
    echo "check-vendored: every copy is current"
fi
exit "$status"
