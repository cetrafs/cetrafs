#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Multi-node benchmark of shared-disk cluster filesystems: VM density and
# provisioning storms, run on every node at once through fio's
# client/server mode. See README.md in this directory.
#
#   ./run.sh -H hosts.txt [options] NAME=/mountpoint [NAME=/mountpoint ...]
#
# Each NAME=/mountpoint is one filesystem under test, mounted at that path
# on EVERY node. They are measured one at a time, never together, in an
# order that rotates every pass. Raw fio output for every run is kept in
# the results directory; report.py turns it into tables.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
JOBS="$HERE/jobs"

usage() {
    cat <<'EOF'
usage: run.sh -H HOSTS [options] NAME=/mountpoint [NAME=/mountpoint ...]

  -H FILE   fio servers, one per line (as fio --client accepts: host,
            host,port or ip:addr,port). Start "fio --server" on each first.
  -T TEST   density | provision | all                       (default all)
  -p N      passes; every test on every filesystem once per pass  (3)
  -q        quick: 1 pass, density steps "8 32"
  -s LIST   density: VMs per node at each step         ("4 8 16 32")
  -r IOPS   density: I/O per second of each VM, 70% reads       (300)
  -l MS     density: p99 latency limit that marks the knee, ms   (10)
  -S SIZE   density: disk image size per VM                      (1g)
  -t SECS   measured seconds of every timed run                  (30)
  -c N      provision: new images each node clones at once        (2)
  -C SIZE   provision: size of each clone                        (4g)
  -f N      provision: new thin images each node fills at once    (4)
  -g DEV    block device to gauge storage load before every run, as
            seen from the FIRST host (optional; read-only)
  -o DIR    results directory              (results-<date>-<time>)
EOF
    exit 2
}

HOSTS="" TEST=all PASSES=3 STEPS="4 8 16 32" RATE=300 LIMIT=10 VM_SIZE=1g
RUNTIME=30 CLONES=2 CLONE_SIZE=4g SPARSE_FILES=4 GAUGE="" OUT=""
while getopts "H:T:p:qs:r:l:S:t:c:C:f:g:o:h" o; do
    case $o in
    H) HOSTS=$OPTARG ;; T) TEST=$OPTARG ;; p) PASSES=$OPTARG ;;
    q) PASSES=1 STEPS="8 32" ;; s) STEPS=$OPTARG ;; r) RATE=$OPTARG ;;
    l) LIMIT=$OPTARG ;; S) VM_SIZE=$OPTARG ;; t) RUNTIME=$OPTARG ;;
    c) CLONES=$OPTARG ;; C) CLONE_SIZE=$OPTARG ;; f) SPARSE_FILES=$OPTARG ;;
    g) GAUGE=$OPTARG ;; o) OUT=$OPTARG ;; *) usage ;;
    esac
done
shift $((OPTIND - 1))
[ -n "$HOSTS" ] && [ -r "$HOSTS" ] && [ $# -ge 1 ] || usage
case $TEST in density | provision | all) ;; *) usage ;; esac
command -v fio >/dev/null || { echo "fio is not installed here" >&2; exit 1; }
command -v python3 >/dev/null || { echo "python3 is needed for the checks and the report" >&2; exit 1; }

NAMES=() DIRS=()
for t in "$@"; do
    case $t in *=/*) ;; *) echo "not NAME=/mountpoint: $t" >&2; usage ;; esac
    NAMES+=("${t%%=*}") DIRS+=("${t#*=}")
done
NODES=$(grep -cvE '^\s*(#|$)' "$HOSTS")
[ "$NODES" -ge 1 ] || { echo "no hosts in $HOSTS" >&2; exit 1; }
MAXVMS=0
for n in $STEPS; do [ "$n" -gt "$MAXVMS" ] && MAXVMS=$n; done
OUT=${OUT:-results-$(date +%Y%m%d-%H%M%S)}
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)
FIRST="$OUT/first-host.txt"
grep -vE '^\s*(#|$)' "$HOSTS" | head -1 >"$FIRST"
grep -vE '^\s*(#|$)' "$HOSTS" >"$OUT/hosts.txt"
INDEX="$OUT/index.tsv"
: >"$INDEX"

say() { echo "== $(date -u +%H:%M:%S) $*" | tee -a "$OUT/run.log" >&2; }

# Run one fio job on every host; stop on any error rather than report a
# number from a run that went wrong.
fio_all() { # <hostsfile> <jobfile> <out.json> [extra fio args]
    local hosts=$1 job=$2 out=$3
    shift 3
    if ! fio --client="$hosts" "$@" "$job" --output-format=json >"$out" 2>"${out%.json}.err"; then
        say "FAILED: $(basename "$job") -- see ${out%.json}.err"
        exit 1
    fi
    python3 - "$out" <<'PY' || { say "FAILED: $(basename "$job") -- see $out"; exit 1; }
import json, sys
p = sys.argv[1]
try:
    d = json.load(open(p))
except ValueError:
    # fio prints per-host warnings before the JSON; keep only the JSON
    t = open(p).read()
    d = json.loads(t[t.index("{"):])
    json.dump(d, open(p, "w"), indent=1)
jobs = [c for c in d.get("client_stats", []) if c.get("jobname") != "All clients"]
bad = [c for c in jobs if c.get("error")]
if not jobs or bad:
    print("no job ran" if not jobs else "error %d on %s" % (bad[0]["error"], bad[0].get("hostname")), file=sys.stderr)
    sys.exit(1)
PY
}

gauge() { # <tag> -> path of the gauge json, or "-"
    [ -n "$GAUGE" ] || { echo -; return; }
    local g="$OUT/$1.gauge.json"
    CB_GAUGE_DEV=$GAUGE fio_all "$FIRST" "$JOBS/gauge.fio" "$g" --readonly
    echo "$(basename "$g")"
}

record() { # <pass> <name> <test> <step> <json> <gauge>
    printf '%s\t%s\t%s\t%s\t%s\t%s\n' "$@" >>"$INDEX"
}

export CB_VM_SIZE=$VM_SIZE CB_RUNTIME=$RUNTIME CB_CLONE_SIZE=$CLONE_SIZE
export CB_CLONES=$CLONES CB_SPARSE_FILES=$SPARSE_FILES CB_SPARSE_SIZE=16g
export CB_RATE_R=$((RATE * 7 / 10)) CB_RATE_W=$((RATE - RATE * 7 / 10))

{
    echo "date: $(date -u +%FT%TZ)"
    echo "controller fio: $(fio --version)"
    echo "nodes: $NODES ($(tr '\n' ' ' <"$OUT/hosts.txt"))"
    echo "filesystems: $*"
    echo "test: $TEST, passes: $PASSES, measured seconds per run: $RUNTIME"
    echo "density: steps '$STEPS' VMs per node, $RATE IO/s per VM (${CB_RATE_R} reads + ${CB_RATE_W} writes, 8 KiB), image $VM_SIZE, p99 limit $LIMIT ms"
    echo "provision: $CLONES clones of $CLONE_SIZE per node; $SPARSE_FILES thin images per node, random 4 KiB first writes"
    echo "gauge: ${GAUGE:-none}"
} >"$OUT/meta.txt"
echo "$LIMIT" >"$OUT/limit.txt"
cat "$OUT/meta.txt"

PREPARED=()
prepare() { # <i>: lay the density images out once per filesystem
    local i=$1
    [ "${PREPARED[$i]:-}" = yes ] && return
    say "${NAMES[$i]}: writing $MAXVMS images of $VM_SIZE per node (untimed)"
    CB_DIR=${DIRS[$i]} CB_VMS=$MAXVMS fio_all "$OUT/hosts.txt" "$JOBS/density-prep.fio" "$OUT/prep-${NAMES[$i]}.json"
    PREPARED[$i]=yes
}

density() { # <pass> <i>
    local p=$1 i=$2 n j g
    prepare "$i"
    for n in $STEPS; do
        j="p$p-${NAMES[$i]}-density-$n"
        g=$(gauge "$j")
        CB_DIR=${DIRS[$i]} CB_VMS=$n fio_all "$OUT/hosts.txt" "$JOBS/density.fio" "$OUT/$j.json"
        record "$p" "${NAMES[$i]}" density "$n" "$j.json" "$g"
        say "$j done"
    done
}

provision() { # <pass> <i>
    local p=$1 i=$2 j g
    j="p$p-${NAMES[$i]}-clone"
    g=$(gauge "$j")
    CB_DIR=${DIRS[$i]} CB_TAG=p$p fio_all "$OUT/hosts.txt" "$JOBS/provision-clone.fio" "$OUT/$j.json"
    record "$p" "${NAMES[$i]}" clone "$CLONES" "$j.json" "$g"
    say "$j done"
    j="p$p-${NAMES[$i]}-sparse"
    g=$(gauge "$j")
    CB_DIR=${DIRS[$i]} CB_TAG=p$p fio_all "$OUT/hosts.txt" "$JOBS/provision-sparse.fio" "$OUT/$j.json"
    record "$p" "${NAMES[$i]}" sparse "$SPARSE_FILES" "$j.json" "$g"
    say "$j done"
}

K=${#NAMES[@]}
for p in $(seq 1 "$PASSES"); do
    order=""
    for k in $(seq 0 $((K - 1))); do order="$order $(((k + p - 1) % K))"; done
    say "pass $p of $PASSES: $(for i in $order; do printf '%s ' "${NAMES[$i]}"; done)"
    for i in $order; do
        case $TEST in density | all) density "$p" "$i" ;; esac
        case $TEST in provision | all) provision "$p" "$i" ;; esac
    done
done

for i in $(seq 0 $((K - 1))); do
    [ "${PREPARED[$i]:-}" = yes ] || continue
    CB_DIR=${DIRS[$i]} CB_VMS=$MAXVMS fio_all "$OUT/hosts.txt" "$JOBS/cleanup.fio" "$OUT/cleanup-${NAMES[$i]}.json"
done
say "all runs done"
python3 "$HERE/report.py" "$OUT" | tee "$OUT/summary.md"
