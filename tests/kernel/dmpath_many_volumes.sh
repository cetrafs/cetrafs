#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# every multipath volume of a node keeps its CAW path, and a device-restricted opener does not lose it
#
# On a dm node the COMPARE AND WRITE goes down one SCSI path underneath
# it (dmpath.c). The resolved path was cached in four slots for the
# whole module: a fifth mounted volume re-resolved its path on every
# CAW, heartbeat included (one "sending COMPARE AND WRITE via" line per
# tick), and the resolution opened the path's block device from
# whichever task issued the CAW. When that task sits in a cgroup with a
# device policy -- QEMU under libvirt -- the open is refused, the refusal
# read as "no path", and the file open failed EIO (GitHub issue 16).
#
# Staged: N = 6 volumes, each a dm multipath map over two LIO loopback
# paths, all mounted -o nofilelock (the VM datastore mode), each with a
# file on it.
#   setup: every map resolved a CAW path at mount;
#   1. a process allowed only /dev/null (systemd-run DevicePolicy=closed)
#      opens the file O_RDWR on EVERY volume;
#   2. over several heartbeat ticks no volume resolves its path again
#      (no new "sending ... via" line);
#   3. a path dropped as a failed command drops it (dmpath_test_forget)
#      is resolved again by the next CAW -- issued here by the
#      device-restricted process itself -- and its open succeeds. This
#      one failed on EVERY volume before the fix, the first four too: a
#      failover whose next CAW came from QEMU;
#   4. each volume's fsck is clean after unmount.
#
# DISCRIMINATION: on the module before the fix (four global slots, the
# path opened in the caller's context) 1 fails EIO on the 5th and 6th
# volumes and 2 counts a resolution per tick for them (run 2026-12-15).
# Live control for 1 and 3: dmpath_in_caller=1 resolves in the calling
# task again, and the restricted open after a drop fails EIO. It is
# tried up to three times: a heartbeat landing between the drop and
# the open resolves the path from a kernel thread first.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
modprobe dm_multipath 2>/dev/null || true
[ -w /sys/module/cetrafs/parameters/dmpath_test_forget ] && [ -w /sys/module/cetrafs/parameters/dmpath_in_caller ] ||
    { skip "dmpath_test_forget or dmpath_in_caller is missing"; ct_exit; }
command -v systemd-run >/dev/null || { skip "systemd-run is not installed"; ct_exit; }
if ! systemd-run --quiet --wait --pipe -p DevicePolicy=closed -p DeviceAllow="/dev/null rw" true >/dev/null 2>&1; then
    skip "systemd-run cannot start a device-restricted unit here"
    ct_exit
fi

N=6
P=/sys/module/cetrafs/parameters
ct_param_set hb_interval_secs 2 # read at mount
ct_param_set dmpath_in_caller 0
DEVS=() MNTS=() DMS=()
for v in $(seq 1 "$N"); do
    IMG="$(ct_image 600 "dmmany$v")"
    DISKS="$(ct_lio_disks "$IMG" 2)" || { skip "no LIO loopback target here"; ct_exit; }
    set -- $DISKS
    [ $# -eq 2 ] || { fail "setup: volume $v: expected two paths, got '$DISKS'"; ct_exit; }
    NAME="ctdmmany$$v$v"
    SECTORS="$(blockdev --getsz "$1")"
    M1="$(lsblk -dno MAJ:MIN "$1" | tr -d ' ')"
    M2="$(lsblk -dno MAJ:MIN "$2" | tr -d ' ')"
    dmsetup create "$NAME" --table "0 $SECTORS multipath 0 0 1 1 round-robin 0 2 1 $M1 1000 $M2 1000" ||
        { skip "dm-multipath is not available"; ct_exit; }
    ct_track dm "$NAME"
    DEVS+=("/dev/mapper/$NAME")
    DMS+=("$(basename "$(readlink -f "/dev/mapper/$NAME")")")
done
udevadm settle 2>/dev/null || true

MARK="$(dmesg_mark)"
for v in $(seq 0 $((N - 1))); do
    ct_mkfs "${DEVS[$v]}" -z 1 -b 512 -J 0 -M 4 -N 1024 -f >/dev/null
    MNTS+=("$(ct_mnt "dmmany$v")")
    CT_MOUNT_OPTS=nofilelock ct_mount "${DEVS[$v]}" "${MNTS[$v]}"
    require_cetrafs_mount "${MNTS[$v]}"
    echo data >"${MNTS[$v]}/disk.img"
done
LOG="$(dmesg_since "$MARK")"
for v in $(seq 0 $((N - 1))); do
    grep -q "dm path: ${DMS[$v]} -> sending COMPARE AND WRITE via" <<<"$LOG" ||
        { fail "setup: volume $((v + 1)) (${DMS[$v]}) resolved no CAW path at mount"; ct_exit; }
done
pass "setup: all $N multipath volumes resolved a CAW path"

for v in $(seq 0 $((N - 1))); do
    OUT="$(systemd-run --quiet --wait --pipe -p DevicePolicy=closed -p DeviceAllow="/dev/null rw" \
        sh -c 'exec 3<>"$1" && echo ok' sh "${MNTS[$v]}/disk.img" 2>&1)" || true
    [ "$OUT" = ok ] && pass "1: volume $((v + 1)): a device-restricted process opens its file" ||
        { LOG="$(dmesg_since "$MARK")"; fail "1: volume $((v + 1)) (${DMS[$v]}): $OUT $(grep -m2 -E "no path of ${DMS[$v]}|could not publish" <<<"$LOG")"; }
done

MARK="$(dmesg_mark)"
sleep 9 # four heartbeat ticks at 2 s
LOG="$(dmesg_since "$MARK")"
for v in $(seq 0 $((N - 1))); do
    n="$(grep -c "dm path: ${DMS[$v]} -> sending COMPARE AND WRITE via" <<<"$LOG" || true)"
    [ "$n" = 0 ] && pass "2: volume $((v + 1)): its path stayed resolved across the heartbeats" ||
        fail "2: volume $((v + 1)) (${DMS[$v]}): resolved its path $n times in 9 s"
done

# restricted <volume index>: drop its path, then open its file from a
# process allowed only /dev/null -- the drop inside that process, so the
# open's CAW is the very next one. Prints "ok" or the error.
restricted() {
    systemd-run --quiet --wait --pipe -p DevicePolicy=closed -p DeviceAllow="/dev/null rw" \
        sh -c 'echo "$1" >'"$P"'/dmpath_test_forget || { echo "forget refused"; exit 0; }; exec 3<>"$2" && echo ok' \
        sh "${DMS[$1]}" "${MNTS[$1]}/disk.img" 2>&1 || true
}
MARK="$(dmesg_mark)"
OUT="$(restricted 0)"
LOG="$(dmesg_since "$MARK")"
grep -q "TEST forgot the path of ${DMS[0]}: 0" <<<"$LOG" ||
    { fail "setup: the path of ${DMS[0]} was not dropped: $OUT $(grep -m1 'TEST forgot' <<<"$LOG")"; ct_exit; }
[ "$OUT" = ok ] && pass "3: after its path was dropped, a device-restricted process's CAW resolved it and the open succeeded" ||
    fail "3: $OUT $(grep -m2 -E "no path of|cannot be opened|could not publish" <<<"$LOG")"

echo 1 >$P/dmpath_in_caller
C=""
for t in 1 2 3; do
    MARK="$(dmesg_mark)"
    OUT="$(restricted 0)"
    LOG="$(dmesg_since "$MARK")"
    if [ "$OUT" != ok ] && grep -q "cannot be opened" <<<"$LOG"; then C="try $t: $OUT"; break; fi
done
echo 0 >$P/dmpath_in_caller
[ -n "$C" ] && pass "control: resolving in the calling task, the restricted open fails ($C)" ||
    fail "control: with dmpath_in_caller=1 the restricted open still succeeded three times -- the suite does not reach the caller's device policy"

for v in $(seq 0 $((N - 1))); do
    ct_umount "${MNTS[$v]}"
    OUT="$(ct_fsck "${DEVS[$v]}" 2>&1 || true)"
    grep -qE '^ERR' <<<"$OUT" && fail "4: volume $((v + 1)) fsck: $(grep '^ERR' <<<"$OUT" | head -2)" ||
        pass "4: volume $((v + 1)): fsck clean"
done
ct_exit
