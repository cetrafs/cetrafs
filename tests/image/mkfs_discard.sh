#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# mkfs --discard gives the device's space back; without it, nothing is discarded
#
# --discard tells the device the formatted range is unused before mkfs
# writes anything, so a thin-provisioned LUN or an SSD gets back what the
# previous contents held. It is opt-in: a plain mkfs must discard nothing.
#
# The device is a loop device over a file filled with data, so a discard
# shows up as space the file no longer has allocated (a loop device turns
# a discard into a hole in its file):
#   1. a plain mkfs leaves the file fully allocated (the default is off);
#   2. mkfs --discard frees most of it;
#   3. and that volume is clean (fsck);
#   4. --discard with -s discards only the formatted range: the space past
#      the volume's end is still allocated;
#   5. a dry run (-n --discard) discards nothing.
#
# DISCRIMINATION: assertion 1 is the control for 2 -- the same device and
# measurement with the discard not asked for. If --discard did nothing, 2
# fails against the same numbers 1 passes with.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
MKFS="$ROOT/userspace/mkfs.cetra"
FSCK="$ROOT/userspace/fsck.cetra"
export CETRAFS_PEER_PROBE_SECS=3
SIZE=560

# <size MiB> [name] -> a loop device over a file holding data in every block
filled_dev() {
    local img dev
    img="$(ct_image "$1" "${2:-mdisc}")"
    tr '\0' '\377' </dev/zero | dd of="$img" bs=1M count="$1" iflag=fullblock conv=notrunc status=none
    sync -f "$img"
    dev="$(ct_loop "$img")"
    echo "$img $dev"
}
# <image> -> MiB of it actually allocated on the host filesystem
alloc_mib() { sync -f "$1"; echo $(($(stat -c '%b * %B' "$1") / 1048576)); }

read -r img dev <<<"$(filled_dev $SIZE mdisc-probe)"
q="/sys/block/$(basename "$dev")/queue/discard_max_bytes"
if [ ! -r "$q" ] || [ "$(cat "$q")" = 0 ]; then
    skip "this loop device does not support discard (the host filesystem cannot punch holes)"
    ct_exit
fi
a="$(alloc_mib "$img")"
log "setup: a filled ${SIZE} MiB device has $a MiB allocated"
if [ "$a" -lt $((SIZE * 95 / 100)) ]; then
    fail "setup: the device was not filled ($a of $SIZE MiB allocated) -- nothing to measure"
    ct_exit
fi

# 1. the default: no discard
"$MKFS" "$dev" -z 1 -b 512 -J 0 -N 1024 -f >/dev/null 2>&1
a1="$(alloc_mib "$img")"
log "plain mkfs: $a1 MiB still allocated"
[ "$a1" -ge $((SIZE * 95 / 100)) ] && pass "1: a plain mkfs discards nothing ($a1 of $SIZE MiB still allocated)" ||
    fail "1: a plain mkfs freed space: $a1 of $SIZE MiB allocated"

# 2-3. --discard
read -r img dev <<<"$(filled_dev $SIZE mdisc-d)"
out="$("$MKFS" "$dev" -z 1 -b 512 -J 0 -N 1024 -f --discard 2>&1 >/dev/null)" || true
a2="$(alloc_mib "$img")"
log "mkfs --discard: $a2 MiB allocated; it said: $(echo "$out" | grep -i discard | head -1)"
[ "$a2" -le $((SIZE / 4)) ] && pass "2: mkfs --discard gave the space back ($a2 of $SIZE MiB still allocated)" ||
    fail "2: mkfs --discard left $a2 of $SIZE MiB allocated"
rc=0
"$FSCK" "$dev" >/dev/null 2>&1 || rc=$?
[ "$rc" = 0 ] && pass "3: the discarded volume is clean" || fail "3: fsck exit $rc after mkfs --discard"

# 4. -s: only the formatted range
read -r img dev <<<"$(filled_dev 800 mdisc-s)"
"$MKFS" "$dev" -z 1 -b 512 -J 0 -N 1024 -s 560 -f --discard >/dev/null 2>&1
a4="$(alloc_mib "$img")"
log "-s 560 of 800 MiB with --discard: $a4 MiB allocated"
[ "$a4" -ge $((240 * 95 / 100)) ] && [ "$a4" -le $((240 + 560 / 4)) ] &&
    pass "4: --discard with -s freed the volume and left the $((800 - 560)) MiB past its end allocated ($a4 MiB)" ||
    fail "4: -s 560 of 800 MiB with --discard: $a4 MiB allocated (expected the 240 MiB past the end, and little else)"

# 5. a dry run discards nothing
read -r img dev <<<"$(filled_dev $SIZE mdisc-n)"
"$MKFS" "$dev" -z 1 -b 512 -J 0 -N 1024 -f -n --discard >/dev/null 2>&1
a5="$(alloc_mib "$img")"
[ "$a5" -ge $((SIZE * 95 / 100)) ] && pass "5: a dry run with --discard discards nothing ($a5 MiB allocated)" ||
    fail "5: a dry run with --discard freed space: $a5 of $SIZE MiB allocated"
ct_exit
