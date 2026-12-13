#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# the background defrag's brakes: a ceiling in IOPS on a quiet device, a floor on a busy one
#
# The disk is the VMs'; a background pass uses what they leave, between
# two lines (cetrafs_defrag_throttle()). Between its steps, locks
# dropped, it keeps to the CEILING (auto_defrag_max_iops, or with 0
# auto_defrag_iops_pct of the peak the device has shown) while the device
# is quiet, and drops to the FLOOR (auto_defrag_min_iops, or with 0
# auto_defrag_floor_pct of the peak) while it is busy: the requests the
# device completes without it above auto_defrag_busy_pct of the peak, or
# its own requests costing more than auto_defrag_backoff_pct of a quiet
# device's (a peer's load, which no counter here shows). A pause ends
# early when the pass is asked to stop. The harness turns the brakes off
# for every other suite.
#
# Each round fragments a fresh 8 MiB file (2048 one-block extents) and
# lets the janitor move it (old gates: every close).
#   1. brakes off: the pass pauses 0 us, and the device runs faster than
#      round 2's cap (so the cap has something to bite on).
#   2. max_iops=300: the device's rate over the pass stays under 360/s.
#   3. max_iops=0: the budget is iops_pct of the peak the device has
#      shown (25%, at least 50) -- learnt from the steps once they add up
#      to 100 ms, which the rounds before have.
#   4. busy: with another file read in a loop, busy_pct=5 holds the pass
#      at its floor (busy time grows, the file is not finished in 4 s)
#      and it finishes once the reads stop.
#      CONTROL: busy_pct=0 finishes it under the same load.
#   5. the floor is a floor: under the same load, min_iops=500 keeps
#      stepping (>= 3 steps in 4 s).
#      CONTROL: min_iops=1 holds it to its first step.
#   6. backoff: with the request cost faked 4x (defrag_fake_cost_pct,
#      TEST ONLY) and backoff 200, steps drop to the floor
#      (defrag_backoffs). CONTROL: the same fake with backoff 0 does not.
#   7. the ioctl (defrag.cetra) with max_iops=1 and busy_pct=5 pauses 0 us.
#   8. a first local open during a 2 s pause gets the file within 0.8 s.
#      CONTROL: defrag_pause_deaf (TEST ONLY) makes it wait the pause out
#      (> 1.2 s). The control also guards the baseline: rising by a share
#      of the gap, it learned a 100x cost within a few steps and the
#      deaf open came back in 180 ms.
#   9. the file unlinked during a pause: the pass ends within 0.8 s.
#      CONTROL: defrag_ignore_unlink (TEST ONLY) leaves it running 2.5 s
#      later.
#  10. every moved file reads back unchanged; fsck clean.
# SETUP (a separate failure): the file has >= 1024 extents, and the pass
# moved it.
# ct-timeout: 500
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
require_file_lock_mode "background defrag, which nofilelock refuses (no lock to pin)"
command -v filefrag >/dev/null || { skip "filefrag is not installed"; ct_exit; }
P=/sys/module/cetrafs/parameters
for k in auto_defrag_max_iops auto_defrag_iops_pct auto_defrag_min_iops auto_defrag_floor_pct auto_defrag_busy_pct \
    auto_defrag_backoff_pct defrag_fake_cost_pct defrag_pause_deaf defrag_ignore_unlink; do
    [ -w "$P/$k" ] || { skip "$k is missing"; ct_exit; }
done
ct_param_set alloc_align_blocks 1
ct_param_set alloc_run_blocks 0
ct_param_set scrub 0
ct_param_set auto_defrag 0
ct_param_set auto_defrag_iops_pct 25
ct_param_set auto_defrag_floor_pct 2
ct_param_set auto_defrag_min_iops 0
ct_janitor_old_gates

DEV="$(ct_dev 700 dthr)"
MNT="$(ct_mnt dthr)"
ct_mkfs_small "$DEV" >/dev/null
ct_mount "$DEV" "$MNT"
require_cetrafs_mount "$MNT"
INFO="$(ct_procdir "$DEV")/info"
STAT="/sys/block/$(basename "$(readlink -f "$DEV")")/stat"
info() { sed -n "s/^$1: //p" "$INFO"; }
dev_ios() { awk '{ print $1 + $5 }' "$STAT"; }
next() { filefrag "$1" | sed -n 's/.*: \([0-9]*\) extents\{0,1\} found.*/\1/p'; }
brakes() { # <max_iops> <busy_pct> <backoff_pct> <fake>
    ct_param_set auto_defrag_max_iops "$1"
    ct_param_set auto_defrag_busy_pct "$2"
    ct_param_set auto_defrag_backoff_pct "$3"
    ct_param_set defrag_fake_cost_pct "$4"
}
now_ms() { echo $(($(date +%s%N) / 1000000)); }
OFF="1000000 0 0 0"

DRV="$(ct_tmp dthr-drv)"
cat >"$DRV" <<'PY'
import mmap, os, sys
op, path = sys.argv[1], sys.argv[2]
if op == "frag":  # 2048 one-block extents, a filler block between each two
    a = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC | os.O_DIRECT, 0o644)
    f = os.open(path + ".fill", os.O_WRONLY | os.O_CREAT | os.O_TRUNC | os.O_DIRECT, 0o644)
    buf = mmap.mmap(-1, 4096)
    for i in range(2048):
        buf.seek(0); buf.write(os.urandom(4096))
        os.pwritev(a, [buf], i * 4096)
        os.pwritev(f, [buf], i * 4096)
    os.fsync(a); os.fsync(f); os.close(a); os.close(f)
elif op == "load":  # read PATH (32 MiB) 4 KiB at a time, O_DIRECT, until STOP exists
    fd = os.open(path, os.O_RDONLY | os.O_DIRECT)
    buf = mmap.mmap(-1, 4096)
    i = 0
    while not (i % 256 == 0 and os.path.exists(sys.argv[3])):
        os.preadv(fd, [buf], (i * 7919 % 8192) * 4096)
        i += 1
PY
dd if=/dev/urandom of="$MNT/load" bs=1M count=32 conv=fsync status=none
LOADSTOP="$(ct_tmp dthr-stop)"
LOADPID=
load_on() {
    rm -f "$LOADSTOP"
    python3 -I "$DRV" load "$MNT/load" "$LOADSTOP" &
    LOADPID=$!
    sleep 0.5
}
load_off() {
    : >"$LOADSTOP"
    [ -n "$LOADPID" ] && wait "$LOADPID" 2>/dev/null || true
    LOADPID=
}

# <name> -> F (path), SUM, E0 (extents before)
frag() {
    ct_param_set auto_defrag 0
    F="$MNT/$1"
    python3 -I "$DRV" frag "$F"
    sync
    SUM="$(md5sum <"$F")"
    E0="$(next "$F")"
}
SUMS_OK=1
check_sum() { # <name>
    echo 3 >/proc/sys/vm/drop_caches
    [ "$(md5sum <"$F")" = "$SUM" ] || { SUMS_OK=0; log "$1 changed across the move"; }
}
# Start a pass on $F, the counters noted first.
start_pass() {
    S0="$(info defrag_step_us)" T0="$(info defrag_throttle_us)" B0="$(info defrag_backoffs)"
    U0="$(info defrag_busy_us)" N0="$(info defrag_steps)" P0="$(info defrag_passes)" I0="$(dev_ios)"
    ct_param_set auto_defrag 1
    TS="$(now_ms)"
    : >>"$F" # a bare write-open and close: the trigger
}
pass_over() { [ "$(info defrag_passes)" -gt "$P0" ] && [ "$(info defrag_pinned)" = 0 ]; }
# <max wait s>: wait for the pass to end -- procfs only: any open of the
# file (filefrag, md5sum) is a first local open, which stops the pass and
# queues it again.
end_pass() {
    local w=0 ms
    while [ "$w" -lt $(($1 * 10)) ] && ! pass_over; do
        sleep 0.1
        w=$((w + 1))
    done
    ct_param_set auto_defrag 0
    ms=$(($(now_ms) - TS))
    R="e0=$E0 e1=$(next "$F") step=$(($(info defrag_step_us) - S0)) thr=$(($(info defrag_throttle_us) - T0))"
    R="$R busy=$(($(info defrag_busy_us) - U0)) boff=$(($(info defrag_backoffs) - B0))"
    R="$R steps=$(($(info defrag_steps) - N0)) ms=$ms rate=$((($(dev_ios) - I0) * 1000 / (ms ? ms : 1)))"
    R="$R pinned=$(info defrag_pinned)"
}
janitor() { # <name> <max wait s>
    frag "$1"
    start_pass
    end_pass "$2"
    check_sum "$1"
}
get() { sed -n "s/.* $1=\([^ ]*\).*/\1/p" <<<" $2"; }
moved() { [ "$(get e0 "$1")" -ge 1024 ] && [ "$(get e1 "$1")" -lt 16 ]; }
setup_fail() { fail "setup: round $1 -- the pass did not move the file ($2)"; }

# 1: no brakes
brakes $OFF
janitor r1 60
log "1 (brakes off): $R"
if moved "$R" && [ "$(get rate "$R")" -gt 450 ]; then
    [ "$(get thr "$R")" = 0 ] && [ "$(get busy "$R")" = 0 ] &&
        pass "1: brakes off -- no pause, the device ran at $(get rate "$R")/s" || fail "1: $R"
else setup_fail 1 "$R (or slower than 450/s: round 2's cap would not bite)"; fi

# 2: a fixed ceiling
brakes 300 0 0 0
janitor r2 120
log "2 (max_iops 300): $R"
if moved "$R"; then
    [ "$(get rate "$R")" -le 360 ] && [ "$(get thr "$R")" -gt 0 ] &&
        pass "2: max_iops=300 -- the device ran at $(get rate "$R")/s over the pass" || fail "2: $R"
else setup_fail 2 "$R"; fi

# 3: the automatic ceiling. The peak is learnt from steps adding up to
# 100 ms; a loop device's are a millisecond or two, so unbraked passes
# first until it is (a setup failure if it never is).
w=0
while [ "$(info defrag_peak_iops)" = 0 ] && [ "$w" -lt 10 ]; do
    brakes $OFF
    janitor "r3w$w" 60
    w=$((w + 1))
done
[ "$(info defrag_peak_iops)" != 0 ] || fail "setup: round 3 -- $w unbraked passes did not teach the mount a peak"
brakes 0 0 0 0
janitor r3 120
PEAK="$(info defrag_peak_iops)"
BUDGET="$(info defrag_budget_iops)"
log "3 (auto): $R peak=$PEAK budget=$BUDGET"
WANT=$((PEAK * 25 / 100))
[ "$WANT" -lt 50 ] && WANT=50
if moved "$R"; then
    [ "$PEAK" -gt 0 ] && [ "$BUDGET" = "$WANT" ] && [ "$(get thr "$R")" -gt 0 ] &&
        pass "3: max_iops=0 -- the budget is $BUDGET/s, 25% of the $PEAK/s peak (at least 50)" ||
        fail "3: $R peak=$PEAK budget=$BUDGET"
else setup_fail 3 "$R"; fi

# 4, 5: a busy device. <name> <busy_pct> <min_iops> -> MID (4 s into the
# load), R (the pass's end)
busy_round() {
    frag "$1"
    brakes 1000000 "$2" 0 0
    ct_param_set auto_defrag_min_iops "$3"
    load_on
    start_pass
    sleep 4
    MID="busy=$(($(info defrag_busy_us) - U0)) steps=$(($(info defrag_steps) - N0)) done=$(pass_over && echo 1 || echo 0)"
    load_off
    end_pass 60
    ct_param_set auto_defrag_min_iops 0
    check_sum "$1"
}
busy_round r4c 0 1
C="$MID"
CR="$R"
busy_round r4 5 1
log "4 control (busy_pct 0): $C / $CR"
log "4 (busy_pct 5, min_iops 1): $MID / $R"
if moved "$R" && moved "$CR"; then
    [ "$(get done "$C")" = 1 ] && pass "4 control: with busy_pct=0 the pass finished under the load" ||
        fail "4 control: $C -- the load slowed the pass by itself, so 4 proves nothing"
    [ "$(get done "$MID")" = 0 ] && [ "$(get busy "$MID")" -ge 2000000 ] && [ "$(get steps "$MID")" -le 1 ] &&
        pass "4: busy_pct=5 -- held at its floor $(($(get busy "$MID") / 1000)) ms of 4 s under load, then finished" ||
        fail "4: $MID / $R"
else setup_fail 4 "$R / $CR"; fi
L="$MID"
busy_round r5 5 500
log "5 (busy_pct 5, min_iops 500): $MID / $R"
if moved "$R"; then
    [ "$(get steps "$MID")" -ge 3 ] && [ "$(get busy "$MID")" -gt 0 ] &&
        pass "5: min_iops=500 kept the busy pass stepping ($(get steps "$MID") steps in 4 s; at min_iops=1, $(get steps "$L"))" ||
        fail "5: $MID (min_iops=1 control: $L)"
else setup_fail 5 "$R"; fi

# 6: backoff on a request cost faked 4x; control without the backoff
brakes 1000000 0 0 400
janitor r6c 60
C="$R"
log "6 control (fake 4x, backoff off): $C"
brakes 1000000 0 200 400
janitor r6 120
log "6 (fake 4x, backoff 200): $R"
if moved "$R" && moved "$C"; then
    [ "$(get boff "$C")" = 0 ] && [ "$(get thr "$C")" = 0 ] && [ "$(get busy "$C")" = 0 ] &&
        pass "6 control: with the backoff off a slow device holds nothing back" || fail "6 control: $C"
    [ "$(get boff "$R")" -ge 1 ] && [ "$(get busy "$R")" -ge "$(get step "$R")" ] &&
        pass "6: a 4x slower device sent $(get boff "$R") steps to the floor ($(get busy "$R") us held)" || fail "6: $R"
else setup_fail 6 "$R / $C"; fi

# 7: the ioctl is not braked
brakes 1 5 200 0
frag r7
s0="$(info defrag_step_us)"
t0="$(info defrag_throttle_us)"
"$ROOT/userspace/defrag.cetra" "$F" >/dev/null 2>&1 || true
E1="$(next "$F")"
T7=$(($(info defrag_throttle_us) - t0))
S7=$(($(info defrag_step_us) - s0))
check_sum r7
if [ "$E0" -ge 1024 ] && [ "$E1" -lt 16 ]; then
    [ "$T7" = 0 ] && [ "$S7" = 0 ] && pass "7: defrag.cetra is not braked (max_iops 1, busy_pct 5 set)" ||
        fail "7: the ioctl paused $T7 us over $S7 us of measured steps"
else fail "setup: round 7 -- the ioctl did not move the file ($E0 -> $E1)"; fi

# A pass caught in one of its 2 s pauses (max_iops 1: every pause is the
# cap). <name> -> CAUGHT=1 if it is in one now
in_pause() {
    local s0 w
    brakes $OFF
    frag "$1"
    rm -f "$F.fill"
    brakes 1 0 0 0
    s0="$(info defrag_step_us)"
    ct_param_set auto_defrag 1
    : >>"$F"
    w=0
    while [ "$(info defrag_step_us)" = "$s0" ] && [ "$w" -lt 300 ]; do
        sleep 0.02
        w=$((w + 1))
    done
    ct_param_set auto_defrag 0
    CAUGHT=0
    [ "$(info defrag_step_us)" != "$s0" ] && [ "$(info defrag_pinned)" = 1 ] && CAUGHT=1
    return 0
}
settle() { # let whatever pass is left finish quickly
    local w=0
    brakes $OFF
    ct_param_set defrag_pause_deaf 0
    ct_param_set defrag_ignore_unlink 0
    while [ "$(info defrag_pinned)" != 0 ] && [ "$w" -lt 300 ]; do
        sleep 0.1
        w=$((w + 1))
    done
}

# 8: a first open during a pause. <deaf 0|1> -> OPEN_MS
open_in_pause() {
    local t
    ct_param_set defrag_pause_deaf "$1"
    in_pause "r8d$1"
    OPEN_MS=setup
    if [ "$CAUGHT" = 1 ]; then
        t="$(now_ms)"
        head -c1 "$F" >/dev/null
        OPEN_MS=$(($(now_ms) - t))
    fi
    settle
    check_sum "r8d$1"
}
open_in_pause 1
DEAF="$OPEN_MS"
open_in_pause 0
LIVE="$OPEN_MS"
log "8: open during a pause took $LIVE ms (deaf pause: $DEAF ms)"
if [ "$DEAF" = setup ] || [ "$LIVE" = setup ]; then
    fail "setup: round 8 -- no pass was caught in a pause (deaf $DEAF, live $LIVE)"
else
    [ "$DEAF" -gt 1200 ] && pass "8 control: a deaf pause kept the open waiting $DEAF ms" ||
        fail "8 control: a deaf pause answered the open in $DEAF ms -- something else broke it off"
    [ "$LIVE" -lt 800 ] && pass "8: an open during a pause got the file in $LIVE ms" ||
        fail "8: an open during a pause waited $LIVE ms"
fi

# 9: unlinked during a pause. <ignore 0|1> -> GONE_MS (ms until the pass
# ended, "still" if it had not 2.5 s later)
unlink_in_pause() {
    local t
    ct_param_set defrag_ignore_unlink "$1"
    in_pause "r9i$1"
    GONE_MS=setup
    if [ "$CAUGHT" = 1 ]; then
        t="$(now_ms)"
        rm -f "$F"
        GONE_MS=still
        while [ $(($(now_ms) - t)) -lt 2500 ]; do
            [ "$(info defrag_pinned)" = 0 ] && { GONE_MS=$(($(now_ms) - t)); break; }
            sleep 0.02
        done
    fi
    settle
}
unlink_in_pause 1
IGN="$GONE_MS"
unlink_in_pause 0
GONE="$GONE_MS"
log "9: unlinked during a pause, the pass ended after $GONE ms (ignoring the unlink: $IGN)"
if [ "$IGN" = setup ] || [ "$GONE" = setup ]; then
    fail "setup: round 9 -- no pass was caught in a pause (ignore $IGN, live $GONE)"
else
    [ "$IGN" = still ] && pass "9 control: a pass that ignores the unlink was still moving it 2.5 s later" ||
        fail "9 control: the ignoring pass ended after $IGN ms -- something else stopped it"
    [ "$GONE" != still ] && [ "$GONE" -lt 800 ] && pass "9: the pass on an unlinked file ended in $GONE ms" ||
        fail "9: the pass on an unlinked file ended after $GONE ms"
fi

[ "$SUMS_OK" = 1 ] && pass "10: every file read back unchanged" || fail "10: a file changed across its move"
brakes $OFF
ct_umount "$MNT"
OUT="$(ct_fsck "$DEV" 2>&1)" && pass "10: fsck clean" || fail "10: fsck: $(grep -i err <<<"$OUT" | head -2)"
ct_exit
