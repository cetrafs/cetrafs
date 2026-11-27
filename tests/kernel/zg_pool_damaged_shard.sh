#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a pool update on a damaged Zone Group record of a group this node does not own leaves the mount running
#
# A Block Group claimed from the unowned pool debits the pool shard kept
# in a Zone Group record -- any group's, owned by this node or not. A
# damaged record of a group this node does not own is left alone by
# every read (zg_record_damaged.sh), but the pool swap's refusal marked
# the whole volume corrupt, and under corruption=stop the claim stopped
# the mount (audit N-180). The pool move now fails like any other it
# cannot land (df off until fsck), and the group is marked unreadable.
#
# Four Zone Groups, one Block Group each; Block Group 3 put in the pool,
# Zone Group 3's hot half damaged; mounted with corruption=stop. The
# owned group is filled and a write spills into the pool:
#   setup: the spill claimed Block Group 3 (the pool debit was tried);
#   1. the mount is not stopped and the write landed;
#   2. the damage is reported once -- by whichever read met it first,
#      the mount's or the pool update's -- and the debit is refused as
#      damaged (-EBADMSG), not swapped.
#
# DISCRIMINATION: with the refusal read as volume corruption again, the
# claim stops the mount (STOPPED in the log, the write fails).
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
[ -w /sys/module/cetrafs/parameters/alloc_claim_zg_off ] || { skip "alloc_claim_zg_off is missing"; ct_exit; }
POKE="$(ct_helper csum_poke)"
BG_POKE="$(ct_helper bg_poke)"
MAP="$(ct_helper bg_map)"
MNT="$(ct_mnt zgpds)"
ct_track mnt "$MNT"
ct_param_set scrub 0
ct_param_set auto_defrag 0
ct_param_set alloc_claim_zg_off 1 # the writer reaches the pool, not an unowned Zone Group

IMG="$(ct_image 2200 zgpds)"
DEV="$(ct_loop "$IMG")"
ct_mkfs "$DEV" -z 4 -b 512 -J 0 -M 4 -N 1024 -f >/dev/null
[ "$("$MAP" "$DEV" | grep -c '^bg ')" = 4 ] || { fail "setup: not four Block Groups"; ct_exit; }
"$BG_POKE" "$DEV" 3 --owner 65535 >/dev/null
blockdev --flushbufs "$DEV" # its writes on the device before the image is poked under it
"$POKE" "$IMG" zg-hot 3 >/dev/null
blockdev --flushbufs "$DEV"
mark="$(dmesg_mark)"
mount -t cetrafs -o corruption=stop "$DEV" "$MNT" || { fail "setup: the mount failed"; ct_exit; }
proc="$(ct_procdir "$DEV")"
me="$(sed -n 's/^this_node_id: //p' "$proc/info")"
zg="$(grep -oP "^\s+zg \K[0-9]+(?=: owner=$me )" "$proc/info" | head -1)"
free="$(grep -P "^\s+zg $zg: " "$proc/info" | grep -oP 'free_data_blocks=\K[0-9]+' || echo 0)"
log "this node owns Zone Group $zg with $free free blocks"
[ -n "$zg" ] && [ "$free" -gt 0 ] || { fail "setup: no owned Zone Group with free blocks"; ct_umount "$MNT"; ct_exit; }
fallocate -l "$((free * 4096))" "$MNT/fill" 2>/dev/null || true
rc=0
dd if=/dev/urandom of="$MNT/spill" bs=1M count=16 conv=fsync status=none 2>/dev/null || rc=$?
msgs="$(dmesg_since "$mark")"
stopped="$(grep -c 'STOPPED' <<<"$msgs" || true)"
claimed="$(grep -c 'claimed free BG 3 ' <<<"$msgs" || true)"
report="$(grep -c 'ZG 3: its record' <<<"$msgs" || true)"
refused="$(grep -c 'BG 3: its pool shard debit .*(-74)' <<<"$msgs" || true)"
log "spill rc=$rc stopped=$stopped claimed=$claimed report=$report debit_refused=$refused"
grep -E 'BG 3|ZG 3' <<<"$msgs" | head -5 | sed 's/^/  /' >&2 || true
[ "$claimed" -ge 1 ] || [ "$stopped" -ge 1 ] ||
    { fail "setup: the spill never claimed Block Group 3"; ct_umount "$MNT"; ct_exit; }
[ "$report" -ge 1 ] || [ "$stopped" -ge 1 ] ||
    { fail "setup: Zone Group 3's record was not found damaged"; ct_umount "$MNT"; ct_exit; }
[ "$stopped" = 0 ] && [ "$rc" = 0 ] && pass "1: the mount ran on and the write landed" ||
    fail "1: stopped=$stopped write rc=$rc -- a damaged shard of another group stopped the mount"
[ "$report" = 1 ] && [ "$refused" -ge 1 ] && pass "2: reported once; the debit refused as damaged" ||
    fail "2: reported $report times, debit refused as damaged $refused times"
ct_umount "$MNT"
ct_exit
