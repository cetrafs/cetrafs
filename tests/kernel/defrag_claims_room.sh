#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# defrag claims a group for its destination when the groups held have no room
#
# A defrag's destination came from the groups this node holds only
# (cetrafs_alloc_pick_run_resv()). A random fill covers exactly those
# groups with the fragments to be moved, so a 2 GiB image was half moved
# and then refused "No space left on device" on a volume 83% free, every
# other image refused at once. cetrafs_defrag_dst_grow() now claims a
# group more (cetrafs_alloc_claim_for_run(): a free Block Group, else a
# Zone Group) before it halves its request.
#
# Volume of eight Zone Groups of one 512 MiB group each; the node starts
# out holding one. With Zone Group claims off for the setup, a 256 MiB
# victim filled by random 64 KiB O_DIRECT writes (fio's verify headers)
# and a pad file written until ENOSPC leave the held group with no free
# block: everything free is in groups nobody holds. Claims back on:
#   1. the defrag succeeds, the victim ends in a few extents, at least
#      one group was claimed for it (defrag_claims);
#   2. the victim reads back what was written (fio verify), fsck clean.
# SETUP (a separate failure): the held group is full -- the pad stopped on
# ENOSPC -- and the victim is fragmented.
#
# DISCRIMINATION: defrag_claim_off=1 (the destination from the held
# groups only, as before) -- the same defrag fails ENOSPC and the victim
# keeps its extents and its bytes.
# ct-timeout: 300
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
command -v fio >/dev/null || { skip "no fio"; ct_exit; }
command -v filefrag >/dev/null || { skip "no filefrag"; ct_exit; }
[ -w /sys/module/cetrafs/parameters/defrag_claim_off ] || { skip "defrag_claim_off is missing"; ct_exit; }
require_file_lock_mode "defrag, which needs the file lock to pin"
DEFRAG="$ROOT/userspace/defrag.cetra"
export CT_IMG_DIR="${CT_IMG_DIR:-/var/tmp}"
MNT="$(ct_mnt dcr)"
ct_track mnt "$MNT"
ct_param_set auto_defrag 0
ct_param_set scrub 0
ct_param_set prezero_units 0
info() { awk -v k="$1:" '$1 == k { print $2 }' "$PROC/info"; }
nextents() { filefrag "$1" | awk '{ print $2 }'; }

# <tag> <defrag_claim_off> -> RES
round() {
    local img dev f rc vrc fsck_rc c0 before padrc pad_log
    img="$(ct_image 4700 "dcr$1")"
    dev="$(ct_loop "$img")"
    ct_mkfs "$dev" -z 8 -b 512 -J 0 -N 1024 -f >/dev/null
    ct_mount "$dev" "$MNT"
    PROC="$(ct_procdir "$dev")"
    f="$MNT/victim"
    ct_param_set alloc_claim_zg_off 1
    truncate -s 256M "$f"
    fio --name=fill --filename="$f" --ioengine=libaio --direct=1 --rw=randwrite --bs=64k --iodepth=4 \
        --size=256M --verify=crc32c --do_verify=0 >"$(ct_tmp "dcr$1-fill")" 2>&1
    padrc=0
    pad_log="$(ct_tmp "dcr$1-pad")"
    dd if=/dev/zero of="$MNT/pad" bs=1M oflag=direct status=none 2>"$pad_log" || padrc=$?
    sync
    ct_param_set alloc_claim_zg_off 0
    before="$(nextents "$f")"
    SETUP="pad_rc=$padrc pad_err=$(grep -c "No space left on device" "$pad_log" || true) before=$before"
    echo "$2" >/sys/module/cetrafs/parameters/defrag_claim_off
    c0="$(info defrag_claims)"
    rc=0
    "$DEFRAG" "$f" >"$(ct_tmp "dcr$1-defrag")" 2>&1 || rc=$?
    echo 0 >/sys/module/cetrafs/parameters/defrag_claim_off
    vrc=0
    fio --name=fill --filename="$f" --ioengine=libaio --direct=1 --rw=randwrite --bs=64k --iodepth=4 \
        --size=256M --verify=crc32c --verify_only=1 --verify_fatal=1 >"$(ct_tmp "dcr$1-verify")" 2>&1 || vrc=$?
    RES="rc=$rc before=$before after=$(nextents "$f") claims=$(($(info defrag_claims) - c0)) verify=$vrc"
    ct_umount "$MNT"
    fsck_rc=0
    ct_fsck "$dev" >/dev/null 2>&1 || fsck_rc=$?
    RES="$RES fsck=$fsck_rc"
}
get() { grep -o "$1=[^ ]*" <<<"$2" | cut -d= -f2; }
setup_ok() { [ "$(get pad_err "$1")" -ge 1 ] && [ "$(get before "$1")" -ge 1000 ]; }

round fix 0
R="$RES"
S="$SETUP"
log "defrag with the claim: $R ($S)"
if ! setup_ok "$S"; then
    fail "setup: the held group was not left full of a fragmented victim ($S)"
else
    [ "$(get rc "$R")" = 0 ] && [ "$(get after "$R")" -le 4 ] && [ "$(get claims "$R")" -ge 1 ] &&
        pass "1: defrag claimed $(get claims "$R") group(s) and left $(get before "$R") extents as $(get after "$R")" ||
        fail "1: $R"
    [ "$(get verify "$R")" = 0 ] && [ "$(get fsck "$R")" = 0 ] &&
        pass "2: the victim reads back what was written, fsck clean" ||
        fail "2: $R"
fi

round ctl 1
C="$RES"
S="$SETUP"
log "control (no claim): $C ($S)"
if ! setup_ok "$S"; then
    fail "setup (control): the held group was not left full of a fragmented victim ($S)"
else
    [ "$(get rc "$C")" != 0 ] && [ "$(get after "$C")" = "$(get before "$C")" ] && [ "$(get verify "$C")" = 0 ] &&
        [ "$(get fsck "$C")" = 0 ] &&
        pass "control: without the claim the defrag fails and the victim is untouched" ||
        fail "control: $C -- the setup does not show the claim's effect"
fi
ct_exit
