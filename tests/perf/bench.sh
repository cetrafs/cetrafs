#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Host-side performance baseline on a REAL device, A/B interleaved.
#
#   tests/perf/bench.sh run DEV MNT OUTDIR LABEL=MODULE.ko... [-r ROUNDS] [-o MOUNTOPTS] [-c CASE-REGEX]
#   tests/perf/bench.sh summary OUTDIR/results.tsv
#
# Not part of any group run, and not a pass/fail suite: it measures. The
# device must already hold a cetrafs volume; nothing is formatted. Every
# write goes to MNT/perfbase-scratch, removed after each round, so a
# volume in use can be measured. Nothing else may have it mounted.
#
# Each round loads one module, mounts, runs every case, unmounts; the
# modules alternate (A, B, A, B, ...), because the array is shared and
# its own speed moves between runs (docs/PERFORMANCE.md, "Measured
# baseline"). Two read-only passes over the raw device, before and after,
# are the session's ceiling: compare against them, never against an
# older session's numbers. Quote the range across rounds, not one run.
#
# The cases each new file is written fresh where the case is about
# allocation (seqw-new, holew4k, buffw-new): an overwrite of allocated
# blocks never reaches the allocator. /proc/fs/cetrafs/<dev>/info is
# saved before and after each round (info-LABEL-ROUND-before/after).
#
# Every fio case also records the device's reads, writes and cache
# flushes over the case (/sys/block/<dev>/stat): counts, unlike timing,
# do not move with the array's load, so they are the first thing to
# compare. A LABEL listed twice with the same module is the session's
# noise floor. -c runs only the cases whose name matches.
#
# Needs fio, jq, python3, bc. Ends with the volume unmounted and the
# module unloaded.
set -u

usage() { sed -n '6,7p' "$0" | sed 's/^# *//'; exit 2; }

summary() { # median and range per (label, case, dir), over the numbered rounds
    {
    printf 'label\tcase\tdir\tmedian\tmin\tmax\n'
    awk -F'\t' 'NR > 1 && $1 ~ /^[0-9]+$/ {
            k = $2 "\t" $3 "\t" $4; v = ($5 == "-") ? $9 : ($6 + 0)
            n[k]++; val[k, n[k]] = v; if (!(k in seen)) { seen[k] = 1; order[++m] = k }
        }
        END {
            for (i = 1; i <= m; i++) {
                k = order[i]; c = n[k]
                for (a = 1; a <= c; a++) for (b = a + 1; b <= c; b++)
                    if (val[k, b] < val[k, a]) { t = val[k, a]; val[k, a] = val[k, b]; val[k, b] = t }
                med = (c % 2) ? val[k, (c + 1) / 2] : (val[k, c / 2] + val[k, c / 2 + 1]) / 2
                print k "\t" med "\t" val[k, 1] "\t" val[k, c]
            }
        }' "$1" | sort -t"$(printf '\t')" -k2,2 -k3,3 -k1,1
    } | column -t -s"$(printf '\t')"
    echo "(iops; MiB/s for 1M cases; seconds for falloc, unlink and the small-file steps)"
}

[ "${1:-}" = summary ] && { [ -f "${2:-}" ] || usage; summary "$2"; exit 0; }
[ "${1:-}" = run ] || usage
shift
[ $# -ge 4 ] || usage
DEV="$1" MNT="$2" O="$3"
shift 3
ROUNDS=3 MOPTS=nofilelock KOS=() CASES=.
while [ $# -gt 0 ]; do
    case "$1" in
        -r) ROUNDS="$2"; shift ;;
        -o) MOPTS="$2"; shift ;;
        -c) CASES="$2"; shift ;;
        *=*) KOS+=("$1") ;;
        *) usage ;;
    esac
    shift
done
[ ${#KOS[@]} -ge 1 ] || usage
[ -b "$DEV" ] || { echo "not a block device: $DEV" >&2; exit 2; }
for t in fio jq python3 bc; do command -v $t >/dev/null || { echo "needs $t" >&2; exit 2; }; done
grep -q "^$DEV " /proc/mounts && { echo "$DEV is mounted; unmount it first" >&2; exit 2; }

mkdir -p "$O/json"
DSTAT="/sys/block/$(basename "$(readlink -f "$DEV")")/stat"
[ -r "$DSTAT" ] || { echo "no $DSTAT" >&2; exit 2; }
dstat() { awk '{ print $1, $5, $16 }' "$DSTAT"; } # reads, writes, flushes
R="$O/results.tsv" L="$O/log" D="$MNT/perfbase-scratch"
log() { echo "[$(date -u +%T)] $*" | tee -a "$L"; }
proc() { ls -d /proc/fs/cetrafs/*/ 2>/dev/null | head -1; }
down() {
    if mountpoint -q "$MNT"; then rm -rf "$D"; umount "$MNT" || return 1; fi
    if lsmod | grep -q '^cetrafs '; then rmmod cetrafs || return 1; fi
    return 0
}
up() {
    down || return 1
    insmod "$1" || return 1
    mount -t cetrafs -o "$MOPTS" "$DEV" "$MNT" || return 1
    log "mounted with $(cat /sys/module/cetrafs/version)"
}

# F LABEL CASE FIO-ARGS...: one results.tsv line per direction that moved
# bytes, with the device's reads, writes and flushes over the whole case
F() {
    local lab="$1" c="$2" j t rc el d s0 s1
    shift 2
    [[ $c =~ $CASES ]] || return 0
    j="$O/json/$lab-$c-$RN.json"
    t=$SECONDS s0="$(dstat)"
    fio --name="$c" --ioengine=libaio --output-format=json "$@" >"$j" 2>"$j.err"
    rc=$? el=$((SECONDS - t)) s1="$(dstat)"
    set -- $s0 $s1
    for d in read write; do
        jq -r --arg lab "$lab" --arg c "$c" --arg d "$d" --arg r "$RN" --arg el "$el" --arg rc "$rc" \
            --arg dr $(($4 - $1)) --arg dw $(($5 - $2)) --arg df $(($6 - $3)) '
          [.jobs[] | .[$d]] as $x | ($x | map(.io_bytes) | add) as $b | select($b > 0) |
          [$r, $lab, $c, $d, (($x | map(.bw_bytes) | add) / 1048576 | floor), (($x | map(.iops) | add) | floor),
           ($x[0].clat_ns.percentile["50.000000"] / 1000 | floor), ($x[0].clat_ns.percentile["99.000000"] / 1000 | floor),
           $el, $rc, $dr, $dw, $df] | @tsv' "$j" >>"$R"
    done
}
# T LABEL CASE CMD...: wall time of one command
T() {
    local lab="$1" c="$2" t0 rc
    shift 2
    [[ $c =~ $CASES ]] || return 0
    t0=$(date +%s.%N)
    "$@" >>"$L" 2>&1
    rc=$?
    printf '%s\t%s\t%s\t-\t-\t-\t-\t-\t%s\t%s\t-\t-\t-\n' "$RN" "$lab" "$c" "$(echo "$(date +%s.%N) - $t0" | bc | cut -c1-7)" "$rc" >>"$R"
}
# Small files: create (4 KiB written), stat, unlink, each timed on its own.
META='import os, sys, time
d, n = sys.argv[1], int(sys.argv[2]); os.makedirs(d); b = b"x" * 4096
t = time.time()
for i in range(n):
    fd = os.open(f"{d}/f{i}", os.O_CREAT | os.O_WRONLY, 0o644); os.write(fd, b); os.close(fd)
c = time.time() - t; t = time.time()
for i in range(n): os.stat(f"{d}/f{i}")
s = time.time() - t; t = time.time()
for i in range(n): os.unlink(f"{d}/f{i}")
u = time.time() - t
print(f"{n} {c:.3f} {s:.3f} {u:.3f}")'
meta() {
    local lab="$1" out n c s u
    [[ meta =~ $CASES ]] || return 0
    out="$(python3 -c "$META" "$D/m" "${CT_BENCH_FILES:-2000}")" || { log "$lab meta failed"; return; }
    read -r n c s u <<<"$out"
    printf '%s\t%s\t%s\t-\t-\t-\t-\t-\t%s\t0\t-\t-\t-\n' "$RN" "$lab" "create-$n" "$c" "$RN" "$lab" "stat-$n" "$s" \
        "$RN" "$lab" "unlink-$n" "$u" >>"$R"
    log "$lab small files: create $(echo "$n / $c" | bc)/s stat $(echo "$n / $s" | bc)/s unlink $(echo "$n / $u" | bc)/s"
}

round() {
    local lab="$1"
    mkdir -p "$D"
    cp "$(proc)info" "$O/info-$lab-$RN-before"
    F $lab seqw-new --filename=$D/s --rw=write --bs=1M --iodepth=8 --direct=1 --size=8G
    F $lab seqw-over --filename=$D/s --rw=write --bs=1M --iodepth=8 --direct=1 --size=8G
    F $lab seqr --filename=$D/s --rw=read --bs=1M --iodepth=8 --direct=1 --size=8G
    F $lab seqw-qd1 --filename=$D/s --rw=write --bs=1M --iodepth=1 --direct=1 --size=4G
    F $lab rand4k-qd1 --filename=$D/s --rw=randrw --rwmixread=70 --bs=4k --iodepth=1 --direct=1 --size=8G --runtime=30 --time_based
    F $lab rand4k-qd32 --filename=$D/s --rw=randrw --rwmixread=70 --bs=4k --iodepth=32 --direct=1 --size=8G --runtime=30 --time_based
    F $lab rand8k-4x32 --directory=$D --filename_format='t.$jobnum' --rw=randrw --rwmixread=70 --bs=8k --iodepth=32 \
        --numjobs=4 --direct=1 --size=2G --runtime=30 --time_based
    F $lab holew4k-qd16 --filename=$D/h --fallocate=none --rw=randwrite --bs=4k --iodepth=16 --direct=1 --size=4G \
        --runtime=30 --time_based
    F $lab buffw-new --filename=$D/b --rw=write --bs=1M --direct=0 --size=8G --end_fsync=1
    F $lab syncw --filename=$D/y --rw=write --bs=1M --direct=1 --sync=1 --size=2G
    F $lab fsync4k --filename=$D/z --rw=randwrite --bs=4k --direct=0 --fsync=1 --size=1G --runtime=20 --time_based
    # A VM disk on a new preallocated image, and the same writes into a
    # written one: the gap between the two is the cost of converting.
    if [[ prealloc-dsync =~ $CASES ]]; then
        fallocate -l 16G $D/pa
        F $lab prealloc-dsync --filename=$D/pa --rw=randwrite --bs=4k --iodepth=16 --direct=1 --size=16G \
            --fdatasync=32 --runtime=30 --time_based
    fi
    # The same into a sparse image (a raw disk on directory storage):
    # every first write allocates in a hole.
    if [[ sparse-dsync =~ $CASES ]]; then
        truncate -s 16G $D/sa
        F $lab sparse-dsync --filename=$D/sa --rw=randwrite --bs=4k --iodepth=16 --direct=1 --size=16G \
            --fdatasync=32 --runtime=30 --time_based
    fi
    if [[ written-dsync =~ $CASES ]]; then
        fio --name=prep --filename=$D/wa --rw=write --bs=1M --iodepth=8 --direct=1 --ioengine=libaio --size=4G >/dev/null
        F $lab written-dsync --filename=$D/wa --rw=randwrite --bs=4k --iodepth=16 --direct=1 --size=4G \
            --fdatasync=32 --runtime=30 --time_based
    fi
    T $lab falloc-200g fallocate -l 200G $D/fa
    T $lab unlink-200g rm -f $D/fa
    meta $lab
    cp "$(proc)info" "$O/info-$lab-$RN-after"
    rm -rf "$D"
    sync
}
raw() { # the session's ceiling: always, whatever -c selects
    local CASES=.
    RN="raw$1"
    F raw randread4k-qd1 --filename=$DEV --readonly --direct=1 --rw=randread --bs=4k --iodepth=1 --runtime=30 --time_based
    F raw seqread1m-qd8 --filename=$DEV --readonly --direct=1 --rw=read --bs=1M --iodepth=8 --runtime=20 --time_based
}

trap down EXIT
printf 'round\tlabel\tcase\tdir\tMiB/s\tiops\tp50us\tp99us\tsecs\trc\tdev_reads\tdev_writes\tdev_flushes\n' >"$R"
down || exit 1
raw 0
for r in $(seq 1 "$ROUNDS"); do
    for kv in "${KOS[@]}"; do
        lab="${kv%%=*}" RN=$r
        up "${kv#*=}" || { log "round $r: mount with $lab failed"; continue; }
        log "round $r $lab"
        round "$lab"
    done
done
down
raw 1
log DONE
summary "$R" | tee "$O/summary"
