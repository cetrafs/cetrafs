#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# tests/run.sh -- run one or more cetrafs test suites and judge the result.
#
#   ./tests/run.sh image            every image-level suite (no module, seconds)
#   ./tests/run.sh image kernel     the full regression set (what `make check` runs)
#   ./tests/run.sh kernel/nslock.sh one suite
#   ./tests/run.sh -l               list every suite with its one-line purpose
#
# Groups are directory names under tests/: image, kernel, device, stress.
# device/ and stress/ are opt-in -- they are destructive or slow and take
# arguments, so they are never part of a group run.
#
# Each suite is an independent process with its own image, mount and
# cleanup. The module is loaded once here for a whole batch (and unloaded
# at the end); a suite run on its own loads it itself.
set -uo pipefail

CT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$CT_DIR"

# ---------------------------------------------------------------- preflight
# Refuse to START a batch that cannot finish. The largest suite writes a
# ~6 GiB image into CT_BIG_DIR; a batch that runs 19 minutes and then
# ABORTS one suite on ENOSPC wastes the whole run (it happened: a full
# check died on leftover debug images squatting in /root, 2026-10-28).
# Override the floor with CT_MIN_FREE_MB for a deliberately small box.
CT_MIN_FREE_MB="${CT_MIN_FREE_MB:-7168}"
preflight_space() {
    local dir="${CT_BIG_DIR:-/root}" free
    free=$(df -Pm "$dir" 2>/dev/null | awk 'NR==2 {print $4}')
    if [ -n "$free" ] && [ "$free" -lt "$CT_MIN_FREE_MB" ]; then
        echo "FATAL: only ${free} MiB free in $dir -- the largest suite needs ~6144 MiB" >&2
        echo "       and a batch must not start what it cannot finish." >&2
        echo "       Free space (biggest offenders: stale test images, /var/log after" >&2
        echo "       a printk-heavy run) or lower CT_MIN_FREE_MB deliberately." >&2
        exit 1
    fi
    free=$(df -Pm /tmp 2>/dev/null | awk 'NR==2 {print $4}')
    if [ -n "$free" ] && [ "$free" -lt 256 ]; then
        echo "FATAL: only ${free} MiB free in /tmp -- suites stage small images there (need ~256 MiB)" >&2
        exit 1
    fi
}
preflight_space

usage() {
    sed -n '2,16p' "$0" | sed 's/^# \?//'
    exit "${1:-0}"
}

list_suites() {
    local f
    for f in image/*.sh kernel/*.sh device/*.sh stress/*.sh; do
        [ -f "$f" ] || continue
        # The purpose is the first comment after the shebang that is not
        # the SPDX tag (most suites have one, a few do not).
        printf '  %-42s %s\n' "$f" "$(awk 'NR > 1 && /^#/ && !/SPDX-License-Identifier/ { sub(/^# ?/, ""); print; exit }' "$f")"
    done
}

fmt_dur() {
    local s=$1
    if [ "$s" -lt 60 ]; then echo "${s}s"; else printf '%dm%02ds\n' $((s / 60)) $((s % 60)); fi
}

[ $# -eq 0 ] && usage 1
case "${1:-}" in
-l | --list)
    list_suites
    exit 0
    ;;
-h | --help) usage 0 ;;
esac

SUITES=()
for arg in "$@"; do
    if [ -d "$arg" ]; then
        for f in "$arg"/*.sh; do [ -f "$f" ] && SUITES+=("$f"); done
    elif [ -f "$arg" ]; then
        SUITES+=("$arg")
    else
        echo "run.sh: no such suite or group: $arg" >&2
        exit 2
    fi
done
[ ${#SUITES[@]} -eq 0 ] && {
    echo "run.sh: nothing to run" >&2
    exit 2
}

[ "$(id -u)" = "0" ] || {
    echo "must run as root" >&2
    exit 2
}

# One batch per machine. The module, its parameters and the kernel log
# are machine-wide, and after every suite this runner unmounts any cetrafs
# mount it finds -- a second batch running alongside would have its live
# mounts torn down by the first (it happened). A second run.sh waits.
CT_RUN_LOCK="${CT_RUN_LOCK:-/run/lock/cetrafs-tests.lock}"
exec 9>"$CT_RUN_LOCK" || exit 2
if ! flock -n 9; then
    echo "run.sh: another batch is running on this machine -- waiting for it ($CT_RUN_LOCK)" >&2
    flock 9
fi

# What the batch needs decides what gets built. image/ suites never load
# the module -- they corrupt a structure mkfs wrote and require fsck to
# report that fault -- so building it for them demands kernel headers a
# packaging or CI host has no reason to carry.
NEED_MODULE=0
for s in "${SUITES[@]}"; do case "$s" in kernel/* | device/* | stress/*) NEED_MODULE=1 ;; esac; done

# Tell the per-suite builder too: a suite invoked directly (not through
# this runner) decides for itself, but inside a batch the batch decides.
export CT_NEED_MODULE="$NEED_MODULE"

# Build once for the whole batch rather than once per suite.
if [ "$NEED_MODULE" = "1" ]; then
    make -C "$CT_DIR/.." all >/dev/null || exit 2
else
    make -C "$CT_DIR/.." userspace >/dev/null || exit 2
fi

# Load the module once if any kernel-level suite is in the batch. Each
# suite still calls require_module, which is a no-op when it is already
# loaded -- so a suite stays runnable on its own.
CT_QUIET=1   # the runner is not a suite: no summary, no dmesg verdict of its own
. "$CT_DIR/lib/harness.sh"
# Fails fast and loudly: require_module exits 2 with the kernel's own
# message. A module that cannot be loaded at all is a property of the
# machine, and no suite below would tell us anything about the
# filesystem.
[ "$NEED_MODULE" = "1" ] && require_module

TOTAL_PASS=0
TOTAL_FAIL=0
FAILED_SUITES=()
RESULTS=()
PROFILE=()
BATCH_START=$SECONDS

# Where a suite's time goes, for the "time spent waiting" table and for
# CT_PROFILE=<file> ("path took watch wait_for timeouts", one per suite):
#   watch     seconds the module said it would spend watching registry
#             rows ("watching it [up to] Ns", and the no-CAW gate's
#             "waiting Ns to see whether" -- an upper bound, the gate ends
#             early on a verdict), plus the tools' "watching for Ns to
#             see whether" in the suite's own output (fsck/mkfs/growfs,
#             which a suite can shorten with CETRAFS_PEER_PROBE_SECS);
#             the re-attach watch is 5 s under the
#             harness unless a suite asks for the real one (ct_real_watch)
#   wait_for  seconds spent inside wait_for polls (lib/harness.sh)
#   timeouts  wait_for polls that ran out; a passing suite with these is
#             one that waits for something that never comes
#   slept     seconds the suite's own shell spent in sleep (CT_SLEEP_LOG)
# The kernel figure is read past a marker written to /dev/kmsg: if the ring
# wraps during a suite the marker is gone and the figure reads 0.
CT_WAIT_LOG="$(mktemp /tmp/ct-wait.XXXXXX)" || exit 2
CT_SLEEP_LOG="$(mktemp /tmp/ct-sleep.XXXXXX)" || exit 2
export CT_WAIT_LOG CT_SLEEP_LOG
ct_track cmd "rm -f '$CT_SLEEP_LOG'"
ct_track cmd "rm -f '$CT_WAIT_LOG'"
watch_secs() { # <marker>
    dmesg 2>/dev/null | awk -v m="$1" '
        index($0, m) { on = 1; next }
        on && /watching it (up to )?[0-9]+s/ {
            x = $0; sub(/.*watching it (up to )?/, "", x); sub(/s.*/, "", x); s += x
        }
        on && /waiting [0-9]+s to see whether/ {
            x = $0; sub(/.*waiting /, "", x); sub(/s.*/, "", x); s += x
        }
        END { print s + 0 }'
}

for s in "${SUITES[@]}"; do
    echo
    echo "========== $s =========="
    START=$SECONDS
    # Every suite runs under a timeout, because the characteristic
    # failure of the buffer-update protocol is a HANG, not an error: a
    # begin_update that never reaches end/abort leaves the buffer locked,
    # and every later access to that block blocks forever. Without a
    # deadline that is a suite with no FAIL line, no summary and no exit
    # -- indistinguishable from "still running", and in CI it just hangs.
    # Most suites finish well inside two minutes. One that legitimately
    # needs longer says so with a "# ct-timeout: <seconds>" header line
    # rather than raising the deadline for everyone: growfs.sh moves
    # ~10 GB through a disk-backed image and took 201-300s on the same
    # box, so the shared 300s cap failed it whenever the box was busy.
    # CT_SUITE_TIMEOUT overrides both.
    LIMIT="$(sed -n 's/^# ct-timeout: *\([0-9][0-9]*\) *$/\1/p' "$s" | head -1)"
    LIMIT="${CT_SUITE_TIMEOUT:-${LIMIT:-300}}"
    : >"$CT_WAIT_LOG"
    : >"$CT_SLEEP_LOG"
    KMARK="CTRUN-$$-$RANDOM-$RANDOM"
    echo "$KMARK" >/dev/kmsg 2>/dev/null || true
    OUT="$(timeout -k 10 "$LIMIT" bash "$s" 2>&1)"
    RC=$?
    echo "$OUT"
    TOOK=$((SECONDS - START))
    WATCH="$(watch_secs "$KMARK")"
    # The tools' own registry watches (fsck, mkfs, growfs) print to the suite's output.
    WATCH=$((WATCH + $(awk '/watching (for |it )?[0-9]+s to see whether/ {
            x = $0; sub(/.*watching (for |it )?/, "", x); sub(/s.*/, "", x); s += x } END { print s + 0 }' <<<"$OUT")))
    read -r WAITED WTO < <(awk '{ s += $1; if ($2 != 0) n++ } END { print s + 0, n + 0 }' "$CT_WAIT_LOG")
    # sleep's arguments: seconds, or with an s/m suffix; anything else is skipped
    SLEPT="$(awk '{ for (i = 1; i <= NF; i++) { v = $i; m = 1
                if (v ~ /m$/) { m = 60; sub(/m$/, "", v) } else sub(/s$/, "", v)
                if (v ~ /^[0-9]*\.?[0-9]+$/) s += v * m } } END { printf "%d", s + 0.5 }' "$CT_SLEEP_LOG")"
    PROFILE+=("$s $TOOK $WATCH $WAITED $WTO $SLEPT")
    P="$(grep -c '^PASS:' <<<"$OUT")"
    F="$(grep -c '^FAIL:' <<<"$OUT")"
    TOTAL_PASS=$((TOTAL_PASS + P))
    TOTAL_FAIL=$((TOTAL_FAIL + F))
    # A nonzero exit with no FAIL line means the suite ABORTED rather than
    # failed an assertion -- the failure mode that prints no summary and
    # reads exactly like success if only the FAIL lines are counted.
    VERDICT=PASS
    if [ "$RC" = "124" ] || [ "$RC" = "137" ]; then
        # timeout(1) reports 124 (or 137 after its -k kill). A hung suite
        # is a failure, and naming it TIMEOUT rather than FAIL says where
        # to look: something is waiting on a lock that is never released.
        echo "FAIL: $s did not finish within ${LIMIT}s -- killed (a wedged buffer lock looks like this)"
        VERDICT=TIMEOUT
        TOTAL_FAIL=$((TOTAL_FAIL + 1))
    elif [ "$F" -gt 0 ]; then
        VERDICT=FAIL
    elif [ "$RC" != "0" ]; then
        VERDICT=ABORT
        TOTAL_FAIL=$((TOTAL_FAIL + 1))
    fi

    # A suite that could not load the module tells us nothing about the
    # filesystem, and the NEXT one will fail identically -- the module is
    # stuck for the machine, not for this suite. Stop the batch instead
    # of burning the per-suite retry 112 more times.
    #
    # Measured: a module left in "Dying" state (gone from lsmod, still
    # present to insmod, which says "File exists") made every one of 112
    # kernel suites wait out the full retry -- 57 minutes to report
    # nothing. An hour of waiting for a result the first suite already
    # had.
    if grep -q '^insmod failed' <<<"$OUT"; then
        echo
        echo "ABORTING THE BATCH: the module could not be loaded."
        grep -m1 '^insmod failed' <<<"$OUT" | sed 's/^/    /'
        echo
        echo "    Every remaining suite would fail the same way. Check:"
        echo "      lsmod | grep cetrafs            # loaded?"
        echo "      ls -d /sys/module/cetrafs       # present but DYING? (absent from lsmod)"
        echo "      awk '\$3 == \"cetrafs\"' /proc/self/mounts   # still mounted?"
        echo "    A dying module clears on its own once whatever holds it lets go."
        MODULE_STUCK=1
        break
    fi
    # A suite that leaves a cetrafs mount or a loop device behind is a
    # failure of that suite, named here rather than surfacing later as an
    # unexplained "Module cetrafs is in use" at the end of the batch.
    LEFT_MNT="$(awk '$3 == "cetrafs" { print $2 }' /proc/self/mounts | tr '\n' ' ')"
    if [ -n "$LEFT_MNT" ]; then
        echo "FAIL: $s left a cetrafs mount behind: $LEFT_MNT"
        for m in $LEFT_MNT; do umount "$m" 2>/dev/null; done
        TOTAL_FAIL=$((TOTAL_FAIL + 1))
        VERDICT=FAIL
    fi

    [ "$VERDICT" = PASS ] || FAILED_SUITES+=("$s ($VERDICT)")
    RESULTS+=("$(printf '%-44s %-5s %4d passed %4d failed %8s' "$s" "$VERDICT" "$P" "$F" "$(fmt_dur $TOOK)")")
done

# Unloading the module is an assertion too, and it belongs to the batch
# rather than to any one suite: a leaked reference from suite N only
# surfaces here.
if [ "${CT_MODULE_LOADED:-0}" = "1" ]; then
    PASSES=0
    FAILURES=0
    ct_unload_module
    TOTAL_PASS=$((TOTAL_PASS + PASSES))
    TOTAL_FAIL=$((TOTAL_FAIL + FAILURES))
    [ "$FAILURES" -gt 0 ] && FAILED_SUITES+=("module unload")
fi

if [ -n "${CT_PROFILE:-}" ]; then
    { echo "# path took watch wait_for timeouts slept"; printf '%s\n' "${PROFILE[@]}"; } >"$CT_PROFILE"
fi
WAITING="$(printf '%s\n' "${PROFILE[@]}" | awk '$3 + $4 >= 30 || $5 > 0' | sort -k3,3nr -k4,4nr | head -20)"
if [ -n "$WAITING" ]; then
    echo
    echo "===== time spent waiting (watch + wait_for >= 30s, or a wait_for that timed out) ====="
    printf '%-44s %8s %8s %8s %8s\n' "suite" "took" "watch" "wait_for" "timeouts"
    while read -r p t w wf to _; do # _: the slept column, not in this table
        printf '%-44s %8s %8s %8s %8d\n' "$p" "$(fmt_dur "$t")" "$(fmt_dur "$w")" "$(fmt_dur "$wf")" "$to"
    done <<<"$WAITING"
fi

echo
echo "===== results ====="
printf '%s\n' "${RESULTS[@]}"
echo "-------------------"
printf '%-44s %-5s %4d passed %4d failed %8s\n' "TOTAL" "" "$TOTAL_PASS" "$TOTAL_FAIL" "$(fmt_dur $((SECONDS - BATCH_START)))"

if [ "${MODULE_STUCK:-0}" = 1 ]; then
    echo
    echo "NOT A RESULT: the batch stopped because the module would not load."
    echo "Nothing here says anything about the filesystem -- fix the machine and re-run."
    exit 2
fi

if [ "$TOTAL_FAIL" -gt 0 ]; then
    echo
    echo "FAILED: ${FAILED_SUITES[*]}"
    exit 1
fi
echo
echo "ALL CHECKS PASSED"
