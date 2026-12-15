# SPDX-License-Identifier: GPL-2.0-or-later
# tests/lib/harness.sh -- shared scaffolding for every cetrafs test suite.
#
# Sourced, never executed. Provides:
#
#   reporting        log / pass / fail / skip, a per-suite summary and the
#                    exit code the runner judges by
#   preconditions    require_root, require_module, require_cetrafs_mount
#   resources        ct_image / ct_loop / ct_mnt / ct_tmp, all auto-cleaned
#                    in reverse order on EVERY exit path
#   tools            ct_helper (compiles tests/helpers/*.c on demand),
#                    ct_mkfs / ct_fsck / ct_mount / ct_umount
#   staleness        set_stale_window / poke_dead_peer /
#                    wait_out_stale_window / reset_stale_window
#   kernel log       dmesg_mark / dmesg_since (timestamp-based, immune to
#                    ring-buffer wrap)
#
# The short names (log/pass/fail/dmesg_mark) are deliberate: suites read
# as prose, and the names match what this project's tests have always
# used.
#
# RULES FOR SUITES (see tests/README.md for the long version):
#   - a suite must be runnable on its own: own image, own mount, own
#     cleanup. Nothing may depend on another suite having run first.
#   - a suite must FAIL, not abort, when an assertion does not hold.
#     `set -e` plus an unguarded command is how a run ends with no FAIL
#     line and no summary -- which reads exactly like success.
#   - every detection a suite claims needs a negative control: break the
#     thing and watch THAT assertion fail. A test that cannot fail is
#     worse than no test.

[ -n "${CT_HARNESS_LOADED:-}" ] && return 0
CT_HARNESS_LOADED=1

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
CT_TESTS="$ROOT/tests"
CT_BUILD="${CT_BUILD:-$CT_TESTS/.build}"
CT_SUITE="$(basename "${0%.sh}")"

PASSES=0
FAILURES=0

log() { echo "== $*"; }
pass() {
    echo "PASS: $*"
    PASSES=$((PASSES + 1))
}
fail() {
    echo "FAIL: $*"
    FAILURES=$((FAILURES + 1))
}
# A skip is NOT a pass. It is printed so a run that silently stopped
# covering something is visible in the log rather than inferred from a
# shrinking total.
skip() { echo "SKIP: $*"; }

# ---------------------------------------------------------------- dmesg
#
# A line-count-based "mark, then slice from mark+1" breaks the moment the
# kernel ring buffer wraps between the mark and the slice: older entries
# are evicted, every later line shifts, and "+N+1" silently points past
# the line being looked for. CETRAFS_DEBUG's per-lookup lines can wrap
# the buffer well within one run -- this caused a real false failure
# ("alloc selftest did not run") when the line had in fact printed.
# Filtering by the kernel's own monotonic timestamp is immune: a line's
# timestamp never changes however many older lines are dropped.
# POSITIONAL markers, not timestamps. printk stamps lines with each
# CPU's local clock, which skews by milliseconds across CPUs -- so a
# line emitted AFTER the mark can carry a timestamp BEFORE it, and a
# timestamp filter silently loses it. A loaded 8-core gate lost the
# janitor's decline line to exactly that (the line sat in the ring, the
# since-mark window swore it never happened) and three defrag suites
# failed in rotation for a night. A unique token written to /dev/kmsg
# is ordered by ring POSITION, which is emission order, always.
dmesg_mark() {
    local tok="CTMARK-$$-$RANDOM-$RANDOM"
    echo "$tok" >/dev/kmsg 2>/dev/null || { dmesg | tail -1 | sed -n 's/^\[\s*\([0-9.]\+\)\].*/\1/p'; return; }
    echo "$tok"
}
# Captured, then written with SIGPIPE ignored: suites read this as
# `dmesg_since "$MARK" | grep -q ...` under pipefail, and grep -q exits
# at its first match. A producer still writing then died of SIGPIPE, the
# pipeline returned 141, and a line that WAS in the log read as missing
# -- 5 times out of 5 once ~70 KiB followed the mark
# (image/harness_dmesg_pipefail.sh). A reader that stops early is not
# this function's failure.
dmesg_since() {
    local out
    out="$(_dmesg_since_raw "$@")"
    [ -n "$out" ] || return 0
    (
        trap '' PIPE
        printf '%s\n' "$out"
    ) 2>/dev/null || true
}

_dmesg_since_raw() {
    local mark="${1:-0}"
    case "$mark" in
    CTMARK-*)
        dmesg | awk -v tok="$mark" 'found { print } index($0, tok) { found = 1 }'
        ;;
    *)
        dmesg | awk -v mark="$mark" '{
            ts = $0
            sub(/^\[[ \t]*/, "", ts)
            sub(/\].*/, "", ts)
            if ((ts + 0) > (mark + 0)) print
        }'
        ;;
    esac
}

# ----------------------------------------------------------- resources
#
# Tracked in a REGISTRY FILE, not in shell arrays, and unwound in reverse
# on exit.
#
# The file matters: the natural API here is `DEV="$(ct_loop "$IMG")"`,
# and command substitution runs in a SUBSHELL -- so an array append
# inside ct_loop would be made in a child and lost in the parent, leaving
# the cleanup trap with nothing to unwind while looking completely
# correct. That is exactly what happened: a run left ten loop devices
# attached and a filesystem still mounted, and the only reason anything
# got cleaned up was the suites' own inline teardown. A file is shared
# across the subshell boundary; arrays are not.
#
# Every expansion in the trap is :- guarded. The trap runs on EVERY exit,
# including an abort partway through setup, and under `set -u` an
# unassigned variable kills the TRAP itself -- replacing the real failure
# with "FOO: unbound variable" and skipping the rest of the cleanup.
CT_REG="$(mktemp /tmp/cetrafs-reg-XXXXXX)"
CT_MODULE_LOADED=0

# ct_track <mnt|cmd|loop|dir|file> <path>
#   cmd: a teardown COMMAND line, run after the mounts and before the
#   block devices (e.g. an LIO target exported over a loop file).
ct_track() { echo "$1 $2" >>"$CT_REG"; }

ct_cleanup() {
    set +e
    # Module parameters FIRST, because this trap is the only cleanup an
    # ABORTING suite runs -- ct_exit() never gets there. compress_timing
    # sets stale_secs=3 module-globally, so a suite that died after
    # calling it used to leave every LATER suite with that value: the
    # next controls write of hb_interval_secs=5 was then refused
    # (stale_secs must be >= 3 beats), and THAT suite aborted too. One
    # environmental abort cascaded into unrelated failures and made the
    # whole gate read as flaky.
    ct_param_restore_all 2>/dev/null
    ct_sysctl_restore_all 2>/dev/null
    # A suite that bails out (a setup failure's ct_exit) while it still
    # holds a descriptor on a mounted file -- the `exec 8<"$MNT/f"`
    # pattern -- keeps that mount busy: every umount below failed and the
    # mount and its loop device outlived the suite. The harness opens no
    # numbered descriptors of its own, so close 3..9 here.
    exec 3>&- 4>&- 5>&- 6>&- 7>&- 8>&- 9>&-
    # The suite's own background jobs, likewise: one still running after
    # the suite has exited keeps the file it has open on the mount -- so
    # the umount below fails -- and keeps run.sh's output pipe open, so
    # run.sh waits for it for ever. A reader waiting for a "go" file that
    # a setup failure never created hung a whole gate for hours that way
    # (kernel/close_not_behind_replay.sh). A finished suite owns no
    # running job.
    local j
    for j in $(jobs -p 2>/dev/null); do
        pkill -KILL -P "$j" 2>/dev/null
        kill -KILL "$j" 2>/dev/null
    done
    wait 2>/dev/null
    local kind path
    # Mounts first, then the loop devices under them, then the module,
    # then directories, then files -- each category in reverse order of
    # creation.
    # Mounts, then the loop devices under them. Each gets a couple of
    # retries: a umount can lose a race with a heartbeat tick or a
    # just-issued sync, and a loop device cannot be detached until the
    # filesystem on it is gone.
    #
    # A resource still present after the retries is an ASSERTION FAILURE,
    # not something to swallow: a leaked mount is what makes the module
    # unload at the end of a batch fail, and chasing that back to the
    # suite that caused it is impossible if cleanup is silent.
    local try
    # dm devices sit between the mount and the loop device backing their
    # COW, so they unwind in that order.
    for kind in mnt cmd dm loop; do
        while read -r k path; do
            [ "$k" = "$kind" ] || continue
            # 3 tries at 1s was not enough. After a suite writes to a
            # loop device, udev/blkid rescans it and holds a reference
            # for a moment, so losetup -d returns EBUSY -- seen in a
            # release run where image/fsck_count_convergence passed all
            # three of its real assertions and then failed cleanup on
            # "loop device /dev/loop0 could not be detached"; the device
            # was free seconds later. The assertion is right -- a leaked
            # loop device IS a problem -- it just had to outlast the
            # scan.
            for try in $(seq 1 15); do
                case "$k" in
                mnt)
                    ct_is_mounted "$path" || break
                    umount "$path" 2>/dev/null && break
                    ;;
                cmd)
                    eval "$path" >/dev/null 2>&1 && break
                    ;;
                loop)
                    # Not "&& break": on a device something still holds
                    # open (that udev scan), LOOP_CLR_FD only sets
                    # autoclear and SUCCEEDS, so the device is still
                    # listed when the check below runs -- a release run
                    # failed image/mkfs_partial_size that way in 0s. Wait
                    # for it to actually go.
                    losetup -d "$path" 2>/dev/null
                    losetup -a 2>/dev/null | grep -q "^$path:" || break
                    ;;
                dm)
                    dmsetup remove "$path" 2>/dev/null && break
                    dmsetup info "$path" >/dev/null 2>&1 || break
                    ;;
                esac
                # Short waits first (udev settles in well under a
                # second), lengthening only if it really is stuck.
                [ "$try" -le 5 ] && sleep 0.2 || sleep 1
            done
            case "$k" in
            mnt) ct_is_mounted "$path" &&
                fail "cleanup: $path is still mounted after three umount attempts" ;;
            loop) losetup -a 2>/dev/null | grep -q "^$path:" &&
                fail "cleanup: loop device $path could not be detached" ;;
            dm) dmsetup info "$path" >/dev/null 2>&1 &&
                fail "cleanup: device-mapper device $path could not be removed" ;;
            esac
        done < <(tac "$CT_REG" 2>/dev/null)
    done
    ct_unload_module
    for kind in dir file; do
        tac "$CT_REG" 2>/dev/null | while read -r k path; do
            [ "$k" = "$kind" ] || continue
            case "$k" in
            # A tracked dir is often used as scratch (a reference tree
            # beside the mount), and rmdir alone left every one of those
            # behind in /tmp after each gate. Remove its contents too --
            # only for our own /tmp/cetrafs-* dirs, never a mountpoint,
            # and never across into another filesystem.
            dir) case "$path" in
                 /tmp/cetrafs-*)
                     ct_is_mounted "$path" || rm -rf --one-file-system -- "$path" 2>/dev/null ;;
                 *) rmdir "$path" 2>/dev/null ;;
                 esac ;;
            file) rm -f "$path" 2>/dev/null ;;
            esac
        done
    done
    rm -f "$CT_REG" 2>/dev/null
    ct_check_dmesg
    ct_summary
}

# Unloading is an ASSERTION, not housekeeping. `rmmod` correctly refuses
# with "Module cetrafs is in use" when something still holds a reference,
# and that is exactly how a leaked module reference shows up -- a
# cas_stress kthread that outlived its run leaked one for real. A silent
# `rmmod ... 2>/dev/null` would have hidden it.
#
# Never -f. Forcing removal while a superblock object is still alive
# leaves a dangling shrinker entry that Oopses on a later reclaim pass.
ct_unload_module() {
    [ "${CT_MODULE_LOADED:-0}" = "1" ] || return 0
    CT_MODULE_LOADED=0
    if rmmod cetrafs 2>/dev/null; then
        pass "rmmod succeeded (nothing leaked a module reference)"
        # delete_module() can return before the module is fully out of the
        # kernel's list, so the NEXT suite's insmod races a half-finished
        # unload and aborts with "File exists" (seen under load). Do not
        # exit this suite until the module is genuinely gone -- that closes
        # the window at the source, since the harness runs suites in
        # sequence. Bounded (~10s); if it never clears that is a real
        # problem, not this function's to diagnose.
        # Wait on /sys/module/cetrafs, NOT lsmod. A module in "Dying"
        # state is already out of lsmod's list while still owning its
        # name, so an lsmod probe clears the instant rmmod returns and
        # the next insmod still gets "File exists". That is precisely
        # the window this loop exists to close, and watching lsmod
        # missed it entirely. 60s, because a node that has had a real
        # LUN mounted has taken over 30.
        for _ in $(seq 1 300); do
            [ -d /sys/module/cetrafs ] || break
            sleep 0.2
        done
    else
        fail "rmmod refused: $(rmmod cetrafs 2>&1 | head -1) -- something still holds a reference"
    fi
}

# Printed by the cleanup trap, so it is emitted even when the suite dies
# partway through -- a run that ends with no summary is indistinguishable
# from one that passed, and this project has been bitten by exactly that.
ct_summary() {
    # The runner sources this file too (to load the module once for a
    # batch); it is not a suite and must not print a suite's summary.
    [ -n "${CT_QUIET:-}" ] && return 0
    if [ "${FAILURES:-0}" -gt 0 ]; then
        echo "---- $CT_SUITE: $PASSES passed, $FAILURES FAILED"
    else
        echo "---- $CT_SUITE: $PASSES passed"
    fi
}

CT_DMESG_FAULT_RE='(^|[^[:alnum:]_])BUG:|Oops|Call trace|WARNING:|Busy inodes after unmount|blocked for more than|rcu.*stall|UBSAN:|general protection fault|Unable to handle kernel'

# BUG: is anchored on a non-word character because the match is
# case-insensitive: scsi_debug logs "scsi_debug:sdebug_driver_probe".

# The suite's dmesg minus one named EXTERNAL warning, whole: a suite
# that drives some other subsystem into a WARN of its own (the LIO
# target warns when it fails a COMPARE AND WRITE) sets
# CT_DMESG_IGNORE_WARN to a regex matching that WARNING's banner line,
# and that block -- banner through its "end trace" line -- is dropped.
# Narrow by construction: one named source, everything else still counts.
ct_dmesg_checked() {
    if [ -n "${CT_DMESG_IGNORE_WARN:-}" ]; then
        dmesg_since "$CT_DMESG_MARK" | awk -v re="$CT_DMESG_IGNORE_WARN" '
            skip && /---\[ end trace/ { skip = 0; next }
            skip { next }
            $0 ~ re { skip = 1; next }
            { print }'
    else
        dmesg_since "$CT_DMESG_MARK"
    fi
}

ct_check_dmesg() {
    [ -n "${CT_QUIET:-}" ] && return 0
    [ -z "${CT_DMESG_MARK:-}" ] && return 0
    [ -n "${CT_ALLOW_DMESG_WARN:-}" ] && return 0
    # Not only the crash banners. "Busy inodes after unmount" is the VFS
    # finding an inode still pinned when the superblock goes -- the one
    # visible sign of async work outliving the mount, printed BEFORE that
    # work Oopses on freed state, possibly seconds after the suite ended.
    # It was missing here, and a field Oops on 0.9.3 was exactly that.
    # Hung tasks, RCU stalls and UBSAN reports carry no BUG:/WARNING:
    # banner either.
    if ct_dmesg_checked | grep -qiE "$CT_DMESG_FAULT_RE"; then
        fail "dmesg shows a BUG/Oops/WARNING during this suite"
        # Print the FRAMES, not just the banner. Grepping for the
        # matching lines alone keeps "WARNING: ... at foo+0x138" and
        # "Call trace:" and throws away every frame under them -- which
        # is the only part that says whose code was running. A guard
        # that detects a fault and discards the evidence turns a
        # reproducible failure into a mystery, and these faults are
        # often load-dependent and do not reproduce on demand.
        ct_dmesg_checked | grep -iE -A 30 "$CT_DMESG_FAULT_RE" | head -80
    else
        pass "no BUG/Oops/WARNING in dmesg during this suite"
    fi
}

# Exit code: nonzero if anything failed, whatever the last command did.
ct_exit() {
    ct_param_restore_all
    ct_check_params
    exit $([ "${FAILURES:-0}" -gt 0 ] && echo 1 || echo 0)
}

trap ct_cleanup EXIT

# ct_tmp [template] -> path to a tracked temporary FILE
# ct_tmp [name] [suffix] -> a tracked temporary file. The suffix is part of
# the name mktemp creates, so the file cleaned up is the one used: a
# caller that appended ".c" to the returned path wrote an untracked file,
# and source_invariants.sh left about thirty in /tmp per run.
ct_tmp() {
    local p
    p="$(mktemp --suffix="${2:-}" "/tmp/cetrafs-${1:-tmp}-XXXXXX")"
    ct_track file "$p"
    echo "$p"
}

# ct_image <size_mb> [name] -> path to a tracked sparse image file
ct_image() {
    local p avail dir="${CT_IMG_DIR:-/tmp}"
    # CT_IMG_MIN_MB: a floor on every image's size, set by the configuration
    # matrix (tests/matrix.sh) so a bigger Block Group or more Zone Groups
    # has room to exist. Sparse, so the floor costs nothing until written.
    [ -n "${CT_IMG_MIN_MB:-}" ] && [ "$1" -lt "$CT_IMG_MIN_MB" ] && set -- "$CT_IMG_MIN_MB" "${@:2}"
    # /tmp is a tmpfs here and every suite puts a half-gigabyte image in
    # it. The images are sparse, so the cost is what gets WRITTEN, and a
    # run that fills /tmp does not fail where the space ran out -- it
    # fails later, in some unrelated suite, looking like flakiness.
    # Three suites failed intermittently in one session before anyone
    # asked how much room was left. Say so here instead.
    #
    # CT_IMG_DIR redirects these images off /tmp (e.g. to a disk-backed
    # /root) for a run on a box whose tmpfs is too small to hold a
    # suite's image AND the harness's own scratch at once -- the same
    # escape hatch CT_BIG_DIR gives the grow suites.
    avail="$(df -Pm "$dir" | awk 'NR==2 {print $4}')"
    # An image is sparse, so it costs only what gets WRITTEN -- but a
    # suite that fills its volume writes all of it. On the usual dev box
    # $dir is a ~1 GiB tmpfs, so a 1800 MiB volume cannot fit however
    # sparse it starts, and the fill ends at the TMPFS's limit instead of
    # the filesystem's: bg_release_empty aborted with "rm: Input/output
    # error" (the loop device passing ENOSPC back up) and read as a
    # filesystem fault. Put the image where it fits rather than making
    # every such suite remember to ask.
    if [ -n "$avail" ] && [ "$1" -gt $((avail - 200)) ] && [ -n "${CT_BIG_DIR:-/root}" ]; then
        local big="${CT_BIG_DIR:-/root}"
        local bigavail
        bigavail="$(df -Pm "$big" | awk 'NR==2 {print $4}')"
        if [ -n "$bigavail" ] && [ "$bigavail" -gt $(($1 + 200)) ]; then
            log "image of ${1} MiB does not fit in $dir (${avail} MiB) -- placing it in $big" >&2
            dir="$big"
            avail="$bigavail"
        fi
    fi
    if [ -n "$avail" ] && [ "$avail" -lt 200 ]; then
        fail "only ${avail} MiB free in $dir -- a suite that runs out of space fails somewhere else entirely"
    fi
    p="$(mktemp "$dir/cetrafs-${2:-img}-XXXXXX.img")"
    truncate -s "${1}M" "$p"
    ct_track file "$p"
    echo "$p"
}

# ct_loop <image> -> loop device, tracked for detach
ct_loop() {
    local d
    d="$(losetup --find --show "$1")"
    ct_track loop "$d"
    echo "$d"
}

# ct_mnt [name] -> tracked empty mountpoint directory
ct_mnt() {
    local p
    p="$(mktemp -d "/tmp/cetrafs-${1:-mnt}-XXXXXX")"
    ct_track dir "$p"
    echo "$p"
}

# ct_huge_dev <terabytes> [name] -> a block device of that nominal size,
# backed by a small COW file: a dm "zero" target (reads zeros, writes
# discarded) with a dm "snapshot" over it, so only what is actually
# written costs real space.
#
# Needed because the one limit that matters at SAN scale cannot be
# reached any other way: ext4 cannot hold a sparse file larger than
# 16 TiB, which is exactly the size the test has to exceed. Returns the
# empty string if device-mapper is unavailable, so a suite can skip.
ct_huge_dev() {
    local tb="$1" name="${2:-huge}" sectors cow cowdev base big
    command -v dmsetup >/dev/null 2>&1 || return 0
    modprobe dm-snapshot 2>/dev/null || true
    modprobe dm-zero 2>/dev/null || true
    sectors=$((tb * 1024 * 1024 * 1024 * 1024 / 512))
    # The COW lives outside /tmp: it really does hold everything mkfs
    # writes (~550 MiB for 17 TiB), which a 1 GiB tmpfs will not.
    cow="$(mktemp "${CT_BIG_DIR:-/root}/cetrafs-cow-XXXXXX.img")"
    ct_track file "$cow"
    truncate -s 2G "$cow"
    cowdev="$(ct_loop "$cow")"
    base="ct${name}base$$"
    big="ct${name}$$"
    dmsetup create "$base" --table "0 $sectors zero" 2>/dev/null || return 0
    ct_track dm "$base"
    if ! dmsetup create "$big" --table "0 $sectors snapshot /dev/mapper/$base $cowdev P 8" 2>/dev/null; then
        return 0
    fi
    ct_track dm "$big"
    echo "/dev/mapper/$big"
}

# ct_failable_dev <size_mb> [name] -> a block device whose I/O can be
# made to fail and then restored, for testing what the filesystem does
# when its LUN goes away under a live mount.
#
# A dm "linear" mapping over a loop device. ct_dev_fail swaps the table
# for an "error" target, which fails every read and write exactly as an
# offline SCSI device does; ct_dev_restore puts the linear mapping back.
# Nothing else can reach this case: a loop device has no device state to
# offline, and the real LUN is the one thing a `make check` suite must
# never touch.
#
# Returns the empty string if device-mapper is unavailable, so a suite
# can skip rather than fail.
ct_failable_dev() {
    local mb="$1" name="${2:-fail}" base sectors img loopdev
    command -v dmsetup >/dev/null 2>&1 || return 0
    img="$(ct_image "$mb" "$name")"
    loopdev="$(ct_loop "$img")"
    sectors=$(blockdev --getsz "$loopdev")
    base="ctf${name}$$"
    dmsetup create "$base" --table "0 $sectors linear $loopdev 0" 2>/dev/null || return 0
    ct_track dm "$base"
    echo "/dev/mapper/$base"
}

# ct_delay_dev <size_mb> <ms> [name] -> a loop-backed device whose every
# I/O takes <ms> (dm-delay), or the empty string if dm-delay is missing.
#
# A loop device answers in microseconds, so anything that turns parallel
# I/O into serial I/O costs nothing measurable on it. A fixed latency
# makes queue depth visible: N requests in flight finish in one latency,
# N serialised ones in N.
ct_delay_dev() {
    local mb="$1" ms="$2" name="${3:-delay}" base sectors img loopdev
    command -v dmsetup >/dev/null 2>&1 || return 0
    modprobe dm-delay 2>/dev/null || true
    img="$(ct_image "$mb" "$name")"
    loopdev="$(ct_loop "$img")"
    sectors=$(blockdev --getsz "$loopdev")
    base="ctd${name}$$"
    dmsetup create "$base" --table "0 $sectors delay $loopdev 0 $ms" 2>/dev/null || return 0
    ct_track dm "$base"
    echo "/dev/mapper/$base"
}

# ct_dev_fail <dev> / ct_dev_restore <dev>: make every I/O to a
# ct_failable_dev device fail, and put it back.
#
# The table is read back from device-mapper rather than remembered in a
# variable: ct_failable_dev runs in a command substitution, so anything
# it assigns is lost with the subshell -- which is how the first version
# of this got an unbound-variable abort instead of a test.
#
# suspend --noflush --nolockfs: flushing would block on the very writes
# that are about to start failing.
ct_dev_fail() {
    local name sectors
    name="$(basename "$1")"
    dmsetup table "$name" >"/tmp/ct-dmtable.$name"
    sectors="$(awk '{print $2}' "/tmp/ct-dmtable.$name")"
    dmsetup suspend --noflush --nolockfs "$name"
    dmsetup load "$name" --table "0 $sectors error"
    dmsetup resume "$name"
}
ct_dev_restore() {
    local name
    name="$(basename "$1")"
    dmsetup suspend --noflush --nolockfs "$name"
    dmsetup load "$name" --table "$(cat "/tmp/ct-dmtable.$name")"
    dmsetup resume "$name"
}

# ct_procdir <device> -> /proc/fs/cetrafs/<s_id> for that device.
#
# The directory is named after sb->s_id, which is the kernel's name for
# the block device -- "dm-1" for a device-mapper device, not the
# /dev/mapper/ alias it was created under. basename of the resolved
# symlink is what the kernel uses.
ct_procdir() { echo "/proc/fs/cetrafs/$(basename "$(readlink -f "$1")")"; }

# ct_dev <size_mb> [name] -> a loop device over a fresh sparse image.
# The common case: one call instead of three.
# ct_big_image <size_mb> [name] -> sparse image OUTSIDE /tmp, tracked.
#
# /tmp is a ~1 GiB tmpfs on the usual dev box and ct_image guards against
# filling it. A grow suite cannot live within that: the smallest Block
# Group this filesystem will format is 512 MiB, and proving that grown
# space is real means actually WRITING into a new BG, which only happens
# once the old one is full. So two BGs get written for real, and that
# does not fit in a tmpfs.
#
# Same escape hatch ct_huge_dev's COW already uses: CT_BIG_DIR, default
# /root. Sparse, so the cost is still only what gets written.
ct_big_image() {
    local p avail dir="${CT_BIG_DIR:-/root}"
    [ -n "${CT_IMG_MIN_MB:-}" ] && [ "$1" -lt "$CT_IMG_MIN_MB" ] && set -- "$CT_IMG_MIN_MB" "${@:2}"

    avail="$(df -Pm "$dir" | awk 'NR==2 {print $4}')"
    if [ -n "$avail" ] && [ "$avail" -lt $(($1 + 200)) ]; then
        fail "only ${avail} MiB free in $dir -- need ~${1} MiB for this suite's image"
        return 1
    fi
    p="$(mktemp "$dir/cetrafs-${2:-big}-XXXXXX.img")"
    truncate -s "${1}M" "$p"
    ct_track file "$p"
    echo "$p"
}

# ct_big_dev <size_mb> [name] -> loop device over a ct_big_image
ct_big_dev() { ct_loop "$(ct_big_image "$1" "${2:-big}")"; }

# ct_sparse_dev <size_mb> [name] -> loop device over a NOMINALLY huge
# sparse image, with NO free-space check.
#
# For the one case that needs a large volume but writes almost nothing
# to it: reaching the 255-Zone-Group cap takes >127 GiB of nominal
# capacity (the smallest Block Group is 512 MiB), while mkfs and a grow
# together write only the tables and each BG's header plus bitmap -- a
# few MiB. ct_big_image's "is there room for all of it" guard would
# refuse a device nobody intends to fill.
#
# ONLY for suites that never write bulk data. A suite that fills one of
# these will fill the host filesystem instead, which fails somewhere
# else entirely -- the exact failure mode ct_image's guard exists to
# prevent.
ct_sparse_dev() {
    local p dir="${CT_BIG_DIR:-/root}"

    p="$(mktemp "$dir/cetrafs-${2:-sparse}-XXXXXX.img")"
    truncate -s "${1}M" "$p"
    ct_track file "$p"
    ct_loop "$p"
}

ct_dev() { ct_loop "$(ct_image "$1" "${2:-img}")"; }

# --------------------------------------------------------------- tools
# Build what the caller needs. A suite that never loads the module (the
# whole of image/) must not drag in a kernel-module build: that demands
# headers a packaging or CI host has no reason to carry, and the suite
# would fail for a reason that has nothing to do with the filesystem.
ct_build() {
    [ -n "${CT_BUILT:-}" ] && return 0
    log "building"
    if [ "${CT_NEED_MODULE:-1}" = "1" ]; then
        make -C "$ROOT" all >/dev/null
    else
        make -C "$ROOT" userspace >/dev/null
    fi
    CT_BUILT=1
}

# ct_helper <name> -> path to the compiled tests/helpers/<name>.c
#
# Cached in tests/.build and rebuilt only when the source (or the on-disk
# format header it reuses) is newer, so a suite costs one cc at most and
# a whole run costs nine.
ct_helper() {
    local name="$1"
    local src="$CT_TESTS/helpers/$name.c"
    local bin="$CT_BUILD/$name"

    [ -f "$src" ] || {
        echo "harness: no such helper: $src" >&2
        return 2
    }
    mkdir -p "$CT_BUILD"
    if [ ! -x "$bin" ] || [ "$src" -nt "$bin" ] || [ "$ROOT/include/cetrafs.h" -nt "$bin" ]; then
        cc -D_FILE_OFFSET_BITS=64 -I "$ROOT/include" -I "$ROOT/userspace" \
            -O2 -std=gnu99 -o "$bin" "$src" || return 1
    fi
    echo "$bin"
}

ct_mkfs() {
    local dev="$1"
    shift
    # CT_MKFS_EXTRA is appended AFTER the suite's own geometry. mkfs reads
    # its options with getopt and each one overwrites the last, so the
    # configuration matrix (tests/matrix.sh) can change -b/-z/-J without
    # touching the suite. Unset, this is exactly the old call.
    # shellcheck disable=SC2086
    "$ROOT/userspace/mkfs.cetra" "$dev" "$@" ${CT_MKFS_EXTRA:-}
}
ct_fsck() { "$ROOT/userspace/fsck.cetra" "$1"; }

# ct_sb_edit <image> <field> <value> [<field> <value> ...]: edit the
# superblock and land every edit in ONE write of block 0 (then its copy,
# as sb_poke writes it: block 0 less the fsck_needed_* status, and only
# where a copy is there). Field by field on a mounted volume, a heartbeat
# reading block 0 between two edits sees a changed layout at an unchanged
# layout_gen -- a superblock rewritten without a grow -- and stops the
# mount, whatever the edits were meant to test.
ct_sb_edit() {
    local img="$1" poke sbx sbc
    shift
    poke="$(ct_helper sb_poke)" || return 1
    sbx="$(ct_tmp sbedit)"
    sbc="$(ct_tmp sbedit-copy)"
    dd if="$img" of="$sbx" bs=4096 count=1 status=none || return 1
    while [ $# -ge 2 ]; do
        SB_POKE_PRIMARY_ONLY=1 "$poke" "$sbx" "$1" "$2" >/dev/null || return 1
        shift 2
    done
    dd if="$sbx" of="$img" bs=4096 count=1 conv=notrunc,fsync status=none || return 1
    dd if="$img" of="$sbc" bs=4096 skip=2048 count=1 status=none 2>/dev/null || return 0
    "$poke" "$sbc" >/dev/null 2>&1 || return 0 # no copy there
    cp "$sbx" "$sbc"
    SB_POKE_PRIMARY_ONLY=1 "$poke" "$sbc" fsck_needed_since 0 >/dev/null
    SB_POKE_PRIMARY_ONLY=1 "$poke" "$sbc" fsck_needed_node 0 >/dev/null
    dd if="$sbc" of="$img" bs=4096 seek=2048 count=1 conv=notrunc,fsync status=none
}
ct_growfs() { "$ROOT/userspace/growfs.cetra" "$@"; }

# suite <title> -- a one-line banner for a suite that wants to restate
# what it is testing. Two suites called this for a long time while it
# did not exist: bash printed "suite: command not found" to stderr and
# carried on, so the call did nothing and nobody noticed, because the
# runner prints the suite name anyway.
suite() { log "$*"; }

# wait_for <seconds> <shell-expression> -- poll until it succeeds.
#
# For anything the heartbeat does on its own schedule: a tick-driven
# release, a stale reclaim, a drain. Polling beats sleeping a guessed
# interval, which either flakes or wastes the difference.
# Lived in heartbeat_tick_work.sh; promoted when a second suite needed
# it rather than copied.
# Under run.sh, every sleep the suite's own shell takes is logged to
# CT_SLEEP_LOG (its argument, in seconds), so the batch can tell time
# spent waiting from time spent working. Background loops (a planted row
# beating, a twin) sleep in a subshell and are not counted: they run
# alongside the suite, not instead of it.
sleep() {
    if [ -n "${CT_SLEEP_LOG:-}" ] && [ "$BASHPID" = "$$" ]; then
        echo "$*" >>"$CT_SLEEP_LOG" 2>/dev/null || true
    fi
    command sleep "$@"
}

# Under run.sh every call is logged to CT_WAIT_LOG ("<waited> <rc> <limit>"),
# so the batch can say how much of a suite's time was spent polling and how
# many polls ran out. The locals carry a prefix: $2 is eval'd here, and
# names like "rc" in it belong to the caller.
wait_for() { # <seconds> <shell-expression>
    local _ctw_end=$((SECONDS + $1)) _ctw_t0=$SECONDS _ctw_rc=1

    while [ "$SECONDS" -lt "$_ctw_end" ]; do
        if eval "$2"; then
            _ctw_rc=0
            break
        fi
        command sleep 1 # counted as wait_for, not as a sleep
    done
    [ -z "${CT_WAIT_LOG:-}" ] || echo "$((SECONDS - _ctw_t0)) $_ctw_rc $1" >>"$CT_WAIT_LOG" 2>/dev/null || true
    return $_ctw_rc
}

# ct_beat_row <device> <row> -- make a planted registry row beat like a
# live node: its hb_seq advances every second, in the background, until
# ct_unbeat (or cleanup). The mount-time peer checks prove a row live by
# watching hb_seq move (audit 2026-11-06 M5), so a row that only LOOKS
# live -- REGISTERED with a recent last_seen -- is now judged dead there.
ct_beat_row() { # <device> <row>
    local np
    np="$(ct_helper node_poke)"
    (while :; do
        "$np" "$1" "$2" --beat >/dev/null 2>&1
        sleep 1
    done) &
    CT_BEAT_PID=$!
    ct_track cmd "kill $CT_BEAT_PID 2>/dev/null; true"
}
ct_unbeat() {
    [ -n "${CT_BEAT_PID:-}" ] || return 0
    kill "$CT_BEAT_PID" 2>/dev/null || true
    wait "$CT_BEAT_PID" 2>/dev/null || true
    CT_BEAT_PID=""
}

# ct_bgs_of_zg <device> <zg_id> -> the Block Group ids that Zone Group
# owns, one per line.
#
# A Zone Group no longer records a contiguous range of members, so this
# cannot be read off its record or out of procfs any more -- the Block
# Groups are the only place the mapping lives
# (docs/internal/BG-OWNERSHIP-DESIGN.md). Four suites used to parse
# `first_bg=`/`bg_count=` out of procfs and walk the span; they call
# this instead.
#
# Reads the raw device, so the volume should be unmounted or quiescent.
ct_bgs_of_zg() {
    local dev="$1" zg="$2" map
    map="$(ct_helper bg_map)" || return 1
    "$map" "$dev" | awk -v z="$zg" '/^bg /{split($3,a,"="); if (a[2]+0 == z+0) print $2}'
}
# fsck in REPAIR mode. Separate from ct_fsck on purpose: every other
# caller in this suite must stay read-only, so a suite cannot start
# repairing the fault it is asserting by accident.
ct_fsck_repair() { "$ROOT/userspace/fsck.cetra" -r "$1"; }

ct_mount() {
    # CT_MOUNT_OPTS: extra -o options for every ct_mount (the matrix's
    # nofilelock configuration). A suite that mounts with its own -o does
    # not go through here.
    local opts=()
    [ -n "${CT_MOUNT_OPTS:-}" ] && opts=(-o "$CT_MOUNT_OPTS")
    mount -t cetrafs ${opts[@]+"${opts[@]}"} "$1" "$2" || return $?
    ct_track mnt "$2"
    # What was mounted is cetrafs, or the suite stops here: a run that
    # "passed" without the module loaded wrote to the host filesystem
    # (suite_invariants.sh). Here once, rather than in each suite.
    require_cetrafs_mount "$2"
}
ct_umount() { umount "$1"; }

# Is <path> a mount point, from the mount table alone? `mountpoint -q`
# stats the directory, and a self-fenced or stopped mount fails every
# stat with EIO -- so it answered "not mounted", cleanup never unmounted
# it, and the loop device under it could not be detached (a KASAN gate,
# three suites whose node missed its compressed lease).
ct_is_mounted() { awk -v p="$1" '$2 == p { f = 1 } END { exit !f }' /proc/self/mounts; }

# The run's mount mode. CT_MOUNT_OPTS=nofilelock (the matrix's, or a whole
# gate run under it) turns the cluster file lock off on every ct_mount --
# and with it everything built on the lock: the automatic write-open
# claim, the LOCK_UN suspend and LOCK_EX resume handoff, the defragmenter
# (cetrafs_lock_defrag_begin() refuses without a lock to pin).
ct_nofilelock_run() {
    case ",${CT_MOUNT_OPTS:-}," in *,nofilelock,*) return 0 ;; esac
    return 1
}
# require_file_lock_mode <what needs it>: a suite whose premise is the
# default mount's file lock skips under nofilelock, naming that premise.
# Only for behaviour that does not EXIST in that mode: a hazard the mode
# has by another path is tested by that path (e.g.
# nofilelock_flock_reconcile.sh beside lock_resume_reconcile.sh).
require_file_lock_mode() {
    ct_nofilelock_run || return 0
    skip "needs the default file-lock mode under CT_MOUNT_OPTS=$CT_MOUNT_OPTS: $*"
    ct_exit
}
# ct_mode_own: a suite that sets the mount mode itself, per mount (it
# compares the two, or one is its subject) -- CT_MOUNT_OPTS would turn its
# default-mode mounts into nofilelock ones.
ct_mode_own() { CT_MOUNT_OPTS=""; }

# The standard small test volume: one ZG, one 512 MiB BG, no journal,
# 1024 inodes. Most suites want exactly this.
# ct_lio_disks <image> <nexuses> -> one /dev/sdX per nexus, all over ONE
# fileio backstore on <image>: a real SCSI target with COMPARE AND WRITE,
# on any box with the LIO loopback fabric (tcm_loop). A loop device has
# no CAW, so this is the only way a kernel suite reaches the real
# primitive. Torn down by the harness after the unmounts. Returns 1 with
# the reason on stderr when LIO is unavailable -- the caller skips.
# CT_LIO_ALUA=1: nexus i > 1 gets its own ALUA target port group, so
# ct_lio_alua can move one path's state alone (scsi_dh_alua reports it).
ct_lio_disks() {
    local img="$1" n="$2" cf=/sys/kernel/config/target tag hba bs i t a d td
    modprobe target_core_mod 2>/dev/null && modprobe target_core_file 2>/dev/null &&
        modprobe tcm_loop 2>/dev/null || { echo "the LIO loopback target (tcm_loop) is not available" >&2; return 1; }
    # The fabric registers when its directory is made; until something
    # does, it is absent, and testing for it alone skipped everywhere.
    mkdir -p "$cf/loopback" 2>/dev/null || true
    [ -d "$cf/loopback" ] || { echo "configfs target/loopback is missing" >&2; return 1; }
    tag="$(( ($$ * 131 + RANDOM) % 9000000 ))"
    hba="$cf/core/fileio_$((7000 + tag % 1000))"
    bs="$hba/ct$tag"
    td="$(ct_tmp lio-teardown)"
    {
        for i in $(seq 1 "$n"); do
            t="$cf/loopback/$(printf 'naa.5001405%07x%02x' "$tag" "$i")"
            echo "rm -f '$t/tpgt_1/lun/lun_0/ct$tag'"
            echo "rmdir '$t/tpgt_1/lun/lun_0' '$t/tpgt_1' '$t' 2>/dev/null"
        done
        [ "${CT_LIO_ALUA:-0}" = 1 ] && for i in $(seq 2 "$n"); do echo "rmdir '$bs/alua/ctg$i' 2>/dev/null"; done
        echo "rmdir '$bs' '$hba' 2>/dev/null"
        echo "[ ! -d '$bs' ]"
    } >"$td"
    ct_track cmd "bash $td"
    mkdir -p "$bs"
    echo "fd_dev_name=$img,fd_dev_size=$(stat -c %s "$img")" >"$bs/control"
    echo "ct$tag" >"$bs/wwn/vpd_unit_serial" # without it LIO lists no VPD pages: no CAW
    echo 1 >"$bs/enable"
    for i in $(seq 1 "$n"); do
        t="$cf/loopback/$(printf 'naa.5001405%07x%02x' "$tag" "$i")"
        mkdir -p "$t/tpgt_1/lun/lun_0"
        printf 'naa.5001405%07x%02x' "$tag" "$((i + 10))" >"$t/tpgt_1/nexus"
        ln -s "$bs" "$t/tpgt_1/lun/lun_0/ct$tag"
        if [ "${CT_LIO_ALUA:-0}" = 1 ] && [ "$i" -gt 1 ]; then
            modprobe scsi_dh_alua 2>/dev/null || true
            mkdir "$bs/alua/ctg$i"
            echo "$i" >"$bs/alua/ctg$i/tg_pt_gp_id"
            echo 3 >"$bs/alua/ctg$i/alua_access_type" # implicit and explicit
            echo "ctg$i" >"$t/tpgt_1/lun/lun_0/alua_tg_pt_gp"
        fi
    done
    for i in $(seq 1 "$n"); do
        a="$(cat "$cf/loopback/$(printf 'naa.5001405%07x%02x' "$tag" "$i")/tpgt_1/address")"
        d=""
        for _ in $(seq 1 50); do
            [ -d "/sys/class/scsi_device/$a:0/device/block" ] && { d="/dev/$(ls "/sys/class/scsi_device/$a:0/device/block")"; break; }
            sleep 0.1
        done
        [ -n "$d" ] || { echo "nexus $i gave no disk" >&2; return 1; }
        # The node appears before the disk finishes attaching; until
        # then an open is ENXIO.
        for _ in $(seq 1 50); do blockdev --getsize64 "$d" >/dev/null 2>&1 && break; sleep 0.1; done
        echo "$d"
    done
    udevadm settle 2>/dev/null || true
}

# ct_lio_alua <disk> <state>: set the ALUA state of the target port
# group behind one ct_lio_disks disk made with CT_LIO_ALUA=1 (0
# active/optimised, 1 active/non-optimised, 2 standby, 3 unavailable),
# and wait until the initiator's scsi_dh_alua reports it. The first
# nexus shares the default group with nothing else; it works too.
ct_lio_alua() {
    local disk="${1#/dev/}" st="$2" cf=/sys/kernel/config/target sd t gp bs want _
    local names=(active/optimized active/non-optimized standby unavailable)
    sd="$(readlink -f "/sys/block/$disk/device")"
    for t in "$cf"/loopback/naa.*; do
        [ "$sd" = "$(readlink -f "/sys/class/scsi_device/$(cat "$t/tpgt_1/address"):0/device")" ] || continue
        gp="$(sed -n 's/^TG Port Alias: //p' "$t/tpgt_1/lun/lun_0/alua_tg_pt_gp")"
        bs="$(readlink -f "$t"/tpgt_1/lun/lun_0/ct*)"
        echo "$st" >"$bs/alua/$gp/alua_access_state" || return 1
        want="${names[$st]}"
        for _ in $(seq 1 50); do
            # an RTPG refreshes what the initiator believes
            echo 1 >"$sd/rescan" 2>/dev/null || true
            [ "$(cat "$sd/access_state" 2>/dev/null)" = "$want" ] && return 0
            sleep 0.1
        done
        echo "ct_lio_alua: $disk never reported $want (reads $(cat "$sd/access_state" 2>/dev/null))" >&2
        return 1
    done
    echo "ct_lio_alua: $disk is not a ct_lio_disks disk" >&2
    return 1
}

ct_mkfs_small() { ct_mkfs "$1" -z 1 -b 512 -J 0 -N 1024 -f "${@:2}"; }

# -------------------------------------------------------- preconditions
require_root() {
    [ "$(id -u)" = "0" ] || {
        echo "must run as root" >&2
        exit 2
    }
}

# Loads the module if it is not already loaded, and unloads it at exit
# ONLY if this suite is what loaded it -- so a suite is runnable on its
# own, and the runner can also load once for a whole batch.
#
# Never rmmod -f: forcing removal while a superblock object is still
# alive leaves a dangling shrinker entry that Oopses on a later reclaim
# pass and corrupts the running kernel until reboot.
# The test parameters every module load carries.
#   cas_selftest=1: see require_module().
#   handback_grace_off=1: no 150 s hand-back grace on a loop volume.
#   row_watch_secs: an unclean re-attach watches its row for this long,
#     not the stale window (up to 240 s). A suite that stops or crashes a
#     mount and mounts again otherwise sleeps that out for a twin it is
#     not testing -- ~1.5-2 h of a serial gate. 5 s still sees a planted
#     row beating once a second (ct_beat_row). A suite whose subject is
#     the watch calls ct_real_watch. CT_ROW_WATCH_SECS=0 runs everything
#     with the real window.
#   convert_unit_blocks=1: a first write into preallocated space marks one
#     block written, not a 16-block unit. The unit is widened only where
#     the device zeroes in place (REQ_OP_WRITE_ZEROES), and a loop device
#     does or does not depending on the box: where it does, a suite that
#     builds an extent leaf or a deep tree by writing into a fallocated
#     file got two inline extents and no leaf, and failed its setup on
#     one box while passing on another. Every box now builds the same
#     tree. The suites about the unit set 16 themselves.
CT_INSMOD_TEST_ARGS="cas_selftest=1 handback_grace_off=1 row_watch_secs=${CT_ROW_WATCH_SECS:-5} convert_unit_blocks=1"

# ct_real_watch: this suite's subject is the re-attach watch itself, so it
# runs with the real window (row_watch_secs=0), restored at ct_exit.
ct_real_watch() { ct_param_set row_watch_secs 0; }

require_module() {
    # "|| true": crc32c may be built into vmlinux rather than a module, and
    # scsi_mod may already be resident. Neither is a reason to abort, and
    # under `set -e` an unguarded modprobe kills the suite before its
    # first assertion -- which prints no FAIL and no reason.
    modprobe libcrc32c 2>/dev/null || true
    modprobe scsi_mod 2>/dev/null || true
    # A module that is already present was loaded by someone else and
    # therefore does NOT carry the parameters the suites need -- notably
    # cas_selftest, which is armed at load and which
    # mount_and_superblock.sh asserts on. Silently adopting it (what
    # this did before) makes that suite fail for a reason that has
    # nothing to do with the filesystem. Take it over instead; adopt
    # only if it will not unload.
    # ...unless the BATCH RUNNER loaded it. run.sh loads once for the
    # whole batch, with these same parameters, and exports
    # CT_BATCH_MODULE so suites know to leave it alone. Taking that one
    # over would unload the module out from under run.sh's own
    # bookkeeping, which then reports "rmmod: not currently loaded" at
    # the end of the batch.
    if [ "${CT_BATCH_MODULE:-0}" != "1" ] && { lsmod | grep -q '^cetrafs ' || [ -d /sys/module/cetrafs ]; }; then
        if rmmod cetrafs 2>/dev/null; then
            for _w in $(seq 1 300); do
                [ -d /sys/module/cetrafs ] || break
                sleep 0.2
            done
        else
            echo "note: a cetrafs module is loaded and will not unload; running against it." >&2
            echo "      insmod parameters are NOT applied, so parameter-dependent suites may fail." >&2
        fi
    fi

    if ! lsmod | grep -q '^cetrafs ' && [ ! -d /sys/module/cetrafs ]; then
        ct_build
        # cas_selftest=1: exercise cetrafs_cas_record() once per mount. On a
        # loop device there is no atomic CAW, so this covers the no-CAW
        # fallback -- the path real hardware never takes, and therefore the
        # one nothing else exercises.
        if ! insmod "$ROOT/kmod/cetrafs.ko" $CT_INSMOD_TEST_ARGS "$@" 2>/dev/null; then
            # "File exists" here is the previous suite's rmmod still
            # settling: delete_module can return before the module is fully
            # out of the kernel's list, so this insmod races it. Wait for
            # the module to be genuinely GONE, then load it ourselves --
            # do NOT adopt a module we did not load (two suites each
            # unloading one instance is how "rmmod: not currently loaded"
            # happens). If it never clears, it is a real leftover and
            # loading is correctly fatal.
            # ct_unload_module() already waits for the module to clear before
            # a suite exits, so this consumer-side backstop should rarely
            # spin -- a real leftover that outlasts it is correctly fatal.
            # 30s, not 10. A module can sit in "Dying" -- gone from
            # lsmod but still present to insmod, which reports "File
            # exists" -- for as long as its teardown takes, and on a
            # node that has had a real LUN mounted (many cached inodes,
            # a slow rcu_barrier on a big machine) that is well past
            # 10s. Measured on a production node: every one of 112
            # kernel suites aborted this way in a release run, which
            # read as a build failure rather than a busy machine.
            loaded=0
            why=""
            for _try in $(seq 1 30); do
                lsmod | grep -q '^cetrafs ' && { sleep 1; continue; }
                why="$(insmod "$ROOT/kmod/cetrafs.ko" $CT_INSMOD_TEST_ARGS "$@" 2>&1)" && { loaded=1; break; }
                # "File exists" is not a failure to diagnose, it is the
                # kernel telling us a module of this name IS present --
                # whatever lsmod says. ADOPT it: proceed, and leave
                # CT_MODULE_LOADED unset so we do not unload something we
                # did not load.
                #
                # This is why 112 suites aborted in a release run: the
                # module was loaded the whole time (the batch's final
                # rmmod succeeded), yet each suite's lsmod probe said
                # otherwise and each then burned the full retry. Trust
                # the kernel's answer over the probe's.
                case "$why" in
                    *"File exists"*)
                        # A module of this name IS present, whatever
                        # lsmod says. PREFER taking it over: unload it
                        # and load ours, so the suite actually gets the
                        # insmod parameters it asked for -- a suite run
                        # under parameters it did not get is a test that
                        # proves nothing (cas_selftest is asserted on,
                        # and it is armed at load).
                        if rmmod cetrafs 2>/dev/null; then
                            for _w in $(seq 1 300); do
                                [ -d /sys/module/cetrafs ] || break
                                sleep 0.2
                            done
                            why="$(insmod "$ROOT/kmod/cetrafs.ko" $CT_INSMOD_TEST_ARGS "$@" 2>&1)" &&
                                { loaded=1; break; }
                        fi
                        # Could not take it over (in use, or it will not
                        # unload): adopt it rather than hang, and the
                        # caller is told its parameters were not applied.
                        loaded=2
                        break
                        ;;
                esac
                sleep 1
            done
            # Say WHY. A bare "insmod failed" sent a day of debugging
            # after the wrong thing; the kernel's own message
            # distinguishes a stuck module ("File exists") from a bad
            # build ("version magic", "Unknown symbol") instantly.
            # NOT a return: everything below this block -- dynamic
            # debug, the auto_defrag default, CT_DMESG_MARK -- still has
            # to run. Returning early here skipped it and every suite
            # died on "CT_DMESG_MARK: unbound variable" under set -u.
            # Adopting a module means we did not LOAD it, nothing more.
            [ "$loaded" = 1 ] || [ "$loaded" = 2 ] || {
                echo "insmod failed after 30s: ${why:-(no message)}" >&2
                echo "  module still present? $(lsmod | grep -c '^cetrafs ') in lsmod," \
                     "/sys/module/cetrafs $([ -d /sys/module/cetrafs ] && echo exists || echo gone)" >&2
                exit 2
            }
        fi
        # Only when WE loaded it -- an adopted module ("File exists",
        # loaded by someone else) must not be unloaded by our ct_exit.
        if [ "${loaded:-1}" = 2 ]; then
            # An adopted module did not get our insmod parameters, so
            # apply the ones that matter through sysfs. cas_selftest is
            # the one a suite actually asserts on (mount_and_superblock
            # checks the selftest ran), and it is writable 0644 because
            # it is consulted per mount rather than at load.
            echo 1 >/sys/module/cetrafs/parameters/cas_selftest 2>/dev/null || true
            # The suites that drive a hand-back expect it at the next beat
            # (handback_grace.sh turns the grace back on for itself).
            echo 1 >/sys/module/cetrafs/parameters/handback_grace_off 2>/dev/null || true
            # Anything else the caller asked for cannot be applied to a
            # module we did not load -- say so rather than run a suite
            # under parameters it did not get.
            [ "$#" -gt 0 ] && echo "note: adopted an already-loaded module; insmod args ignored: $*" >&2
        else
            CT_MODULE_LOADED=1
            # Tell suites spawned by this shell that the module is ours
            # and already carries the right parameters.
            export CT_BATCH_MODULE=1
        fi
    fi
    # Several suites assert on trace lines that are pr_debug() in
    # production (auto-defrag per-file lines, "pending free: ... drained",
    # the per-tick ZG claim count): enable the module's dynamic debug so
    # they land in dmesg for the suite's lifetime. Cleared automatically
    # when the module unloads; "|| true" because a kernel without
    # CONFIG_DYNAMIC_DEBUG has no control file -- there pr_debug is
    # compiled out and the suites that need those lines fail loudly,
    # which is the honest outcome rather than a silent skip.
    echo 'module cetrafs +p' >/sys/kernel/debug/dynamic_debug/control 2>/dev/null || true
    # Auto-defrag is off by default in production, and must be OFF for the
    # suites at large whatever the default: many build deliberately
    # fragmented files for unrelated reasons, and the background janitor
    # would relocate them mid-test. The defrag suites turn it on locally.
    [ -w /sys/module/cetrafs/parameters/auto_defrag ] &&
        echo 0 >/sys/module/cetrafs/parameters/auto_defrag
    # The stock of zeroed sparse units (prezero.c) allocates in the
    # background, which suites counting free blocks exactly would see.
    # Off unless CT_PREZERO says otherwise -- a full run with it on is
    # how its interactions with everything else get tested; the prezero
    # suites set it themselves.
    [ -w /sys/module/cetrafs/parameters/prezero_units ] &&
        echo "${CT_PREZERO:-0}" >/sys/module/cetrafs/parameters/prezero_units
    # Data placement alignment (alloc.c) is taken at mount from the
    # device's minimum I/O size, which a loop device does not report, so
    # every suite runs unaligned unless CT_ALIGN=<blocks> forces it: a
    # full run with CT_ALIGN=4 sends everything through the aligned
    # allocator, as a 16 KiB thin LUN does.
    [ -w /sys/module/cetrafs/parameters/alloc_align_blocks ] &&
        echo "${CT_ALIGN:-0}" >/sys/module/cetrafs/parameters/alloc_align_blocks
    # The sparse unit is the mount's, from the device's rotational flag
    # (sparse_unit=auto), and a loop device's flag depends on the box: the
    # override is put back to 1 for every suite -- one block, no unit, the
    # value the module is loaded with (CT_INSMOD_TEST_ARGS, and why) --
    # unless CT_UNIT=<blocks> says otherwise (CT_UNIT=16 or 128 runs
    # everything with 64 KiB or 512 KiB units). It was briefly 128 here,
    # which silently widened every suite's first writes and broke the
    # setups that count conversions or fill a group block by block. 0
    # hands it back to the mount, as in production; the sparse-unit
    # suites set what they test themselves.
    [ -w /sys/module/cetrafs/parameters/convert_unit_blocks ] &&
        echo "${CT_UNIT:-1}" >/sys/module/cetrafs/parameters/convert_unit_blocks
    # The background defrag's brakes wait out other I/O and keep to an
    # IOPS budget: the suites that turn the janitor on wait for a pass
    # while their own I/O runs, and time it against their budget. Off for
    # them; tests/kernel/defrag_throttle.sh turns them on.
    [ -w /sys/module/cetrafs/parameters/auto_defrag_max_iops ] &&
        echo 1000000 >/sys/module/cetrafs/parameters/auto_defrag_max_iops &&
        echo 0 >/sys/module/cetrafs/parameters/auto_defrag_busy_pct &&
        echo 0 >/sys/module/cetrafs/parameters/auto_defrag_backoff_pct
    CT_DMESG_MARK="${CT_DMESG_MARK:-$(dmesg_mark)}"
    ct_snapshot_params
    return 0
}

# ---------------------------------------------------- module parameters
#
# Several suites turn a module parameter on or off for a section and are
# expected to put it back -- the failure-injection knobs, the heartbeat
# interval, auto_defrag. A suite that forgets leaves that state for
# every LATER suite sharing the module load, and the symptom is not an
# error: it is a later suite quietly testing something other than what
# it says. `make check` masks this because each suite rmmods at exit,
# which is exactly why it would go unnoticed until someone ran suites by
# hand against one load.
#
# Checked rather than left to each suite's own discipline. Restoring
# silently was the other option and is worse: a suite that leaks has a
# bug in it, and the point is to be told.
ct_snapshot_params() {
    CT_PARAM_SNAPSHOT="$(ct_param_state)"
}

ct_param_state() {
    local f
    for f in /sys/module/cetrafs/parameters/*; do
        [ -r "$f" ] || continue
        echo "$(basename "$f")=$(cat "$f" 2>/dev/null)"
    done
    # Explicit: a for loop returns its last command's status, so a final
    # unreadable (write-only) parameter file made this return 1 -- and
    # under `set -e` the caller's `now="$(ct_param_state)"` then killed
    # the suite silently, mid-check, with no output at all. That is the
    # same shape as the hang P4 added a timeout for: a check that
    # disappears is worse than one that fails.
    return 0
}

# Change a module parameter for the life of this suite, restoring it at
# exit. Use this rather than writing to /sys directly: a suite that
# forgets to restore leaves the state for every later suite sharing the
# module load, and ct_check_params() below will fail it.
ct_param_set() { # <name> <value>
    local f="/sys/module/cetrafs/parameters/$1"
    [ -w "$f" ] || { fail "module parameter $1 is not writable"; return 1; }
    if [ -z "${CT_PARAM_RESTORE_SET:-}" ] || ! printf '%s' "$CT_PARAM_RESTORE_SET" | grep -q "^$1\$"; then
        CT_PARAM_RESTORE="${CT_PARAM_RESTORE:-}$1 $(cat "$f")
"
        CT_PARAM_RESTORE_SET="${CT_PARAM_RESTORE_SET:-}$1
"
    fi
    echo "$2" >"$f"
}

# The background defrag's qualifying gates as they were before it went
# off by default and rare: 4 extents, no size, average-extent or per-file
# interval gate. For suites that exercise the janitor itself on small
# files; it does not switch the janitor on (a suite does that, often
# after its setup). Set a suite's own thresholds AFTER this.
ct_janitor_old_gates() {
    ct_param_set auto_defrag_min_extents 4
    ct_param_set auto_defrag_min_mib 0
    ct_param_set auto_defrag_max_avg_kib 0
    ct_param_set auto_defrag_interval_secs 0
}

# A box-wide sysctl, restored when the suite ends, aborted or not (the
# same rule as a module parameter above). Suites run one at a time per box.
ct_sysctl_set() { # <name> <value>
    local f="/proc/sys/${1//.//}"
    [ -w "$f" ] || { fail "sysctl $1 is not writable"; return 1; }
    if ! printf '%s' "${CT_SYSCTL_RESTORE:-}" | grep -q "^$1 "; then
        CT_SYSCTL_RESTORE="${CT_SYSCTL_RESTORE:-}$1 $(cat "$f")
"
    fi
    echo "$2" >"$f"
}

ct_sysctl_restore_all() {
    local name val
    [ -n "${CT_SYSCTL_RESTORE:-}" ] || return 0
    # In reverse: some settings move others when written.
    while read -r name val; do
        [ -n "$name" ] && echo "$val" >"/proc/sys/${name//.//}"
    done < <(printf '%s' "$CT_SYSCTL_RESTORE" | tac)
    return 0
}

ct_param_restore_all() {
    [ -n "${CT_PARAM_RESTORE:-}" ] || return 0
    [ -d /sys/module/cetrafs/parameters ] || return 0
    local name val
    while read -r name val; do
        [ -n "$name" ] || continue
        [ -w "/sys/module/cetrafs/parameters/$name" ] && echo "$val" >"/sys/module/cetrafs/parameters/$name"
    done <<EOF
$CT_PARAM_RESTORE
EOF
    return 0
}

ct_check_params() {
    [ -n "${CT_PARAM_SNAPSHOT:-}" ] || return 0
    [ -d /sys/module/cetrafs/parameters ] || return 0
    local now changed
    now="$(ct_param_state)"
    if [ "$now" = "$CT_PARAM_SNAPSHOT" ]; then
        pass "no module parameter was left changed"
        return 0
    fi
    # `|| true`: diff exits 1 when the inputs differ, which is precisely
    # the case being reported, and under `set -o pipefail` that status
    # propagates and `set -e` then kills the suite -- silently, right
    # after computing the answer. Third time this project has been bitten
    # by a tool whose nonzero exit IS the finding (both earlier cases were fsck).
    changed="$( (diff <(echo "$CT_PARAM_SNAPSHOT") <(echo "$now") || true) | grep '^>' | sed 's/^> //' | tr '\n' ' ')"
    fail "module parameters left changed: $changed-- restore them, or a later suite inherits the state"
}

# Assert a path really is on a cetrafs mount before asserting anything
# about its contents. Three times in this project's history a run
# reported success while writing to the HOST filesystem through a
# mountpoint that was just an ordinary directory.
require_cetrafs_mount() {
    local mnt="$1"
    awk -v m="$mnt" '$2 == m && $3 == "cetrafs" { found = 1 } END { exit !found }' \
        /proc/self/mounts || {
        echo "harness: $mnt is not a cetrafs mount -- refusing to assert against it" >&2
        exit 2
    }
}

# ----------------------------------------------------------- staleness
#
# Staleness is NOT "last_seen is old by MY clock" any more. That compared
# two machines' wall clocks and, on a real pair 1h55m apart, made the
# node that was ahead treat its LIVE peer as dead, break its namespace
# lock and lose 85 of 200 directory entries. A peer is stale when its own
# hb_seq stops advancing for stale_secs of the OBSERVER's clock.
#
# So a test cannot fake staleness with a timestamp: it has to leave a
# row's hb_seq still and let the window pass. Both the window and the
# tick are module params so that costs seconds, not a minute.
CETRAFS_STALE_PARAM=/sys/module/cetrafs/parameters/stale_secs
CETRAFS_HB_PARAM=/sys/module/cetrafs/parameters/hb_interval_secs
# Both windows are compressed hard. The real values (60s stale, 15s
# tick) would make this suite spend minutes asleep: before these were
# used consistently, two suites waiting on the DEFAULT 15s tick
# (`sleep 25`, `sleep 18`) were 35 of the suite's 210 seconds on their
# own. Nothing here needs the production numbers -- what is under test
# is "a tick observes it", not how long a tick takes.
# A slow kernel (KASAN) can miss a 3 s window under a heavy fill and
# self-fence: CT_TEST_STALE_SECS/CT_TEST_HB_SECS widen both for such a
# run; the defaults are what every gate uses. A suite counting ticks
# sleeps in multiples of TEST_HB_SECS so it still sees as many.
TEST_STALE_SECS="${CT_TEST_STALE_SECS:-3}"
TEST_HB_SECS="${CT_TEST_HB_SECS:-1}"

# Compress the heartbeat tick AND the staleness window together. Call it
# in any suite that waits for a tick to do something; call
# reset_stale_window() when done, since both are module-global.
compress_timing() { set_stale_window "$TEST_STALE_SECS"; }

set_stale_window() {
    # Through ct_param_set so both are restored at ct_exit: these are
    # module-global, and a suite that compressed them and did not reset
    # left every later suite on a 1s tick and a 3s staleness window --
    # which is not a failure, just a different filesystem than the one
    # those suites meant to test.
    ct_param_set stale_secs "$1"
    ct_param_set hb_interval_secs "$TEST_HB_SECS"
    return 0
}

# Park a row as a peer that registered and then died: REGISTERED, a
# nonzero last_seen (0 means "left cleanly", a different path), and an
# hb_seq nobody will ever bump again.
# The peer ran this node's timing, and advertises its window as a real
# node would (format 0x000A): a row advertising nothing legal is watched
# for the maximum, 240 s (kmod/node.c cetrafs_row_stale_window()). Under
# compressed timing (a window below the legal 15 s) nothing is planted --
# the kernel waits its own window for such a row.
poke_dead_peer() {
    local st
    "$(ct_helper node_poke)" "$1" "$2" 1 "$3" "$(date +%s)" >/dev/null
    st="$(cat "$CETRAFS_STALE_PARAM" 2>/dev/null || echo 0)"
    if [ "$st" -ge 15 ] && [ "$st" -le 240 ]; then
        "$(ct_helper node_poke)" "$1" "$2" --stale "$st" >/dev/null
    fi
}

wait_out_stale_window() { sleep $((TEST_STALE_SECS + 2)); }

# Put the window back. The params are module-global, so leaving them
# compressed would quietly rot any later section that poses a row as a
# LIVE peer: such rows have a frozen hb_seq and would turn stale partway
# through the assertion that depends on them being alive.
reset_stale_window() {
    [ -w "$CETRAFS_STALE_PARAM" ] && echo 60 >"$CETRAFS_STALE_PARAM"
    [ -w "$CETRAFS_HB_PARAM" ] && echo 15 >"$CETRAFS_HB_PARAM"
    return 0
}
