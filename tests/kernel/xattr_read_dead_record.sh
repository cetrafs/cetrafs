#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a lockless xattr read of a dead record does not judge its freed block as damage
#
# Evict frees a dead file's blocks and leaves its record as it was: same
# generation, same xattr_block, same xattr_seq. A process whose cwd is
# that file (a directory) never opened it, so it does not stop a peer's
# evict, and its getxattr(".") then reads a record that still names a
# block anybody may own now. Reused as another kind, every read of it
# fails its tail check; the record still names it at the same stamp, and
# the reader judged that damage -- a corruption counted against a file
# that is gone, and under corruption=stop the mount stopped (audit N-193).
# A dead record (nlink 0) now means no xattrs: ENODATA, nothing counted.
#
# Played on one node: the peer's unlink and evict are the record's nlink
# set to 0 and the block zeroed, both written to the backing file under
# the live mount (inode_block_poke).
#
# DISCRIMINATION: xattr_read_dead_judges=1 (the old verdict): getxattr
# fails EIO and the volume counts a corruption.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
[ -w /sys/module/cetrafs/parameters/xattr_read_dead_judges ] || { skip "xattr_read_dead_judges is missing"; ct_exit; }

REC_POKE="$(ct_helper inode_block_poke)"
IMG="$(ct_image 560 xrd)"
DEV="$(ct_loop "$IMG")"
MNT="$(ct_mnt xrd)"
ct_track mnt "$MNT"
ct_mkfs_small "$DEV" >/dev/null
ct_param_set xattr_read_dead_judges 0

# <tag> <judges 0|1> -> RES "<getxattr result> <corruptions counted>"
round() {
    local ino la c0 got
    ct_mount "$DEV" "$MNT"
    mkdir "$MNT/$1"
    python3 -I -c "
import os, sys
os.setxattr(sys.argv[1], 'user.k', b'value')" "$MNT/$1"
    sync
    ino="$(stat -c %i "$MNT/$1")"
    la="$("$REC_POKE" "$IMG" xattrblk "$ino")"
    [ -n "$la" ] && [ "$la" != 0 ] || { RES="nosetup 0"; ct_umount "$MNT"; return; }
    c0="$(sed -n 's/^corruptions: //p' "$(ct_procdir "$DEV")/info")"
    echo "$2" >/sys/module/cetrafs/parameters/xattr_read_dead_judges
    # In the directory first, as its user would be; then the peer: the
    # directory removed and evicted -- record dead, its xattr block freed
    # and reused as another kind.
    got="$(cd "$MNT/$1" &&
        "$REC_POKE" "$IMG" nlink "$ino" 0 >/dev/null &&
        dd if=/dev/zero of="$IMG" bs=4096 seek="$la" count=1 conv=notrunc status=none &&
        python3 -I -c "
import errno, os
try:
    print(os.getxattr('.', 'user.k').decode())
except OSError as e:
    print(errno.errorcode.get(e.errno, str(e.errno)))")"
    echo 0 >/sys/module/cetrafs/parameters/xattr_read_dead_judges
    RES="$got $(($(sed -n 's/^corruptions: //p' "$(ct_procdir "$DEV")/info") - c0))"
    umount "$MNT" 2>/dev/null || umount -l "$MNT"
}

round c 1
log "control (dead record judged): $RES"
[ "${RES%% *}" = EIO ] && [ "${RES##* }" -ge 1 ] &&
    pass "control: the old verdict counts a corruption against the dead file ($RES)" ||
    fail "control: the hazard did not reproduce -- the check cannot tell: $RES"

round f 0
log "fixed: $RES"
[ "${RES%% *}" = ENODATA ] && [ "${RES##* }" = 0 ] &&
    pass "a dead record's freed block: ENODATA, nothing counted" ||
    fail "getxattr gave '${RES% *}', corruptions +${RES##* }"

ct_exit
