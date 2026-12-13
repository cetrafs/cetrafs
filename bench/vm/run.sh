#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# VM datastore benchmark for shared-disk cluster filesystems.
#
# Every node of the cluster runs several "VMs" at the same time; each VM is
# one sparse disk image on the filesystem under test, and goes through the
# life a real VM disk does:
#
#   create    the image is made (sparse, like "qemu-img create -f raw")
#   install   the first part of it is written from start to end (OS install)
#   fill      random writes all over it, mostly into holes, with guest
#             flushes (a guest filling its thin disk)
#   steady    random small reads and writes on written data, with guest
#             flushes (the everyday VM)
#   randread  random small reads (a database)
#   boot      the installed part read from start to end (a boot storm)
#
# All nodes do each phase at once. The workload of each phase is a fio job
# file in jobs/; this script only starts them on every node, in order,
# times them, and keeps the results. See README.md for how to use it and
# how to read the numbers.
#
#   ./run.sh -H hosts.txt [options] NAME=/mountpoint [NAME=/mountpoint ...]
#
# Each NAME=/mountpoint is one filesystem under test, already created and
# mounted at that path on EVERY node. They are measured one at a time,
# never side by side, in an order that rotates every pass.
#
# The flow, in short:
#
#   for every pass:
#     for every filesystem (order rotated each pass):
#       create the images                 (timed: wall clock of the fio run)
#       for every phase (install, fill, steady, randread, boot):
#         gauge the storage               (optional, -g)
#         run the phase on all nodes      (timed by fio)
#         run the between-phases hook     (optional, -B, untimed)
#       delete the images
#   write the summary (report.py)
#
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
JOBS="$HERE/jobs"
ALL_PHASES="install fill steady randread boot"

usage() {
    cat <<'EOF'
usage: run.sh -H HOSTS [options] NAME=/mountpoint [NAME=/mountpoint ...]

  -H FILE   fio servers, one per line (as fio --client accepts: host,
            host,port or ip:addr,port). Start "fio --server" on each first.
  -n N      VMs per node                                            (4)
  -S SIZE   size of each VM's disk image (sparse)                  (8g)
  -I SIZE   installed part of each image, written in full by the
            install phase and used by steady, randread and boot    (1g)
  -t SECS   measured seconds of each timed phase                   (60)
  -p N      passes; every filesystem once per pass                  (3)
  -P LIST   phases to run, in this order, after create
            ("install fill steady randread boot"); steady, randread
            and boot need install before them
  -q        quick: 1 pass, -t 20, -I 256m
  -g DEV    block device to gauge storage load before every phase, as
            seen from the FIRST host (optional; read-only)
  -B CMD    command run on this machine after every phase, untimed --
            for example to empty a storage array's write cache so the
            next phase starts clean (hooks/drain-cache.sh). It gets
            VB_FS, VB_PHASE and VB_PASS in its environment.
  -o DIR    results directory               (results-<date>-<time>)
EOF
    exit 2
}

# ---------------------------------------------------------------------------
# 1. Options and checks
# ---------------------------------------------------------------------------

HOSTS="" VMS=4 IMAGE_SIZE=8g INSTALL_SIZE=1g RUNTIME=60 PASSES=3
PHASES=$ALL_PHASES GAUGE="" HOOK="" OUT=""
while getopts "H:n:S:I:t:p:P:qg:B:o:h" o; do
    case $o in
    H) HOSTS=$OPTARG ;; n) VMS=$OPTARG ;; S) IMAGE_SIZE=$OPTARG ;;
    I) INSTALL_SIZE=$OPTARG ;; t) RUNTIME=$OPTARG ;; p) PASSES=$OPTARG ;;
    P) PHASES=$OPTARG ;; q) PASSES=1 RUNTIME=20 INSTALL_SIZE=256m ;;
    g) GAUGE=$OPTARG ;; B) HOOK=$OPTARG ;; o) OUT=$OPTARG ;; *) usage ;;
    esac
done
shift $((OPTIND - 1))
[ -n "$HOSTS" ] && [ -r "$HOSTS" ] && [ $# -ge 1 ] || usage
for ph in $PHASES; do
    case " $ALL_PHASES " in *" $ph "*) ;; *) echo "unknown phase: $ph" >&2; usage ;; esac
done
command -v fio >/dev/null || { echo "fio is not installed here" >&2; exit 1; }
command -v python3 >/dev/null || { echo "python3 is needed for the checks and the report" >&2; exit 1; }

# The filesystems under test: NAMES[i] is how the report calls it, DIRS[i]
# where it is mounted (the same path on every node).
NAMES=() DIRS=()
for t in "$@"; do
    case $t in *=/*) ;; *) echo "not NAME=/mountpoint: $t" >&2; usage ;; esac
    NAMES+=("${t%%=*}") DIRS+=("${t#*=}")
done
NODES=$(grep -cvE '^\s*(#|$)' "$HOSTS")
[ "$NODES" -ge 1 ] || { echo "no hosts in $HOSTS" >&2; exit 1; }

# ---------------------------------------------------------------------------
# 2. The results directory
#
#   hosts.txt        the fio servers, comments and blank lines removed
#   first-host.txt   the first of them: the storage gauge runs there only
#   meta.txt         every setting of this run
#   index.tsv        one line per measured run:
#                    pass, filesystem, phase, fio json, gauge json,
#                    seconds the run took, seconds the hook took
#   *.json / *.err   raw fio output (and its warnings) of every run
#   run.log          progress, as printed
#   hook.log         what the between-phases hook printed
#   summary.md       the tables (report.py), runs.csv every single run
# ---------------------------------------------------------------------------

OUT=${OUT:-results-$(date +%Y%m%d-%H%M%S)}
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)
FIRST="$OUT/first-host.txt"
grep -vE '^\s*(#|$)' "$HOSTS" | head -1 >"$FIRST"
grep -vE '^\s*(#|$)' "$HOSTS" >"$OUT/hosts.txt"
INDEX="$OUT/index.tsv"
: >"$INDEX"

say() { echo "== $(date -u +%H:%M:%S) $*" | tee -a "$OUT/run.log" >&2; }
now() { date +%s.%N; }
since() { echo "$(now) $1" | awk '{ printf "%.2f", $1 - $2 }'; } # seconds since <now>

# ---------------------------------------------------------------------------
# 3. Helpers
# ---------------------------------------------------------------------------

# Run one job file on every host at once (fio client/server mode: fio on
# this machine drives the "fio --server" of each node). Every node runs the
# same job; fio prefixes each node's file names with its host name, so the
# nodes never share an image. On any error the whole benchmark stops,
# rather than report a number from a run that went wrong.
fio_all() { # <hostsfile> <jobfile> <out.json> [extra fio args]
    local hosts=$1 job=$2 out=$3
    shift 3
    if ! fio --client="$hosts" "$@" "$job" --output-format=json >"$out" 2>"${out%.json}.err"; then
        say "FAILED: $(basename "$job") -- see ${out%.json}.err"
        exit 1
    fi
    # Check the JSON: fio may print host warnings before it (kept out of
    # the file), and a job can fail on one node while fio itself exits 0.
    python3 - "$out" <<'PY' || { say "FAILED: $(basename "$job") -- see $out"; exit 1; }
import json, sys
p = sys.argv[1]
try:
    d = json.load(open(p))
except ValueError:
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

# Storage gauge (-g): 5 s of raw random reads from the shared device, on
# the first host only, read-only. Recorded next to each result so a run
# made while the array was busy with something else can be spotted.
# Prints the gauge's json file name, or "-" without -g.
gauge() { # <tag>
    [ -n "$GAUGE" ] || { echo -; return; }
    local g="$OUT/$1.gauge.json"
    VB_GAUGE_DEV=$GAUGE fio_all "$FIRST" "$JOBS/gauge.fio" "$g" --readonly
    basename "$g"
}

# Between-phases hook (-B): any command, run here after every phase and
# not counted in its time. It is told which filesystem, phase and pass just
# ended. Prints how long it took (0 without -B); a failing hook stops the
# benchmark.
hook() { # <pass> <name> <phase>
    [ -n "$HOOK" ] || { echo 0; return; }
    local t0
    t0=$(now)
    VB_PASS=$1 VB_FS=$2 VB_PHASE=$3 bash -c "$HOOK" >>"$OUT/hook.log" 2>&1 ||
        { say "FAILED: the hook after $3 on $2 -- see $OUT/hook.log"; exit 1; }
    since "$t0"
}

# One line of index.tsv: what report.py reads.
record() { # <pass> <name> <phase> <json> <gauge> <seconds> <hook seconds>
    printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\n' "$@" >>"$INDEX"
}

# ---------------------------------------------------------------------------
# 4. One filesystem, one pass: create, every phase, then delete the images
# ---------------------------------------------------------------------------

one_pass() { # <pass> <index of the filesystem>
    local p=$1 i=$2 name j g t0 secs hs ph
    name=${NAMES[$i]}
    export VB_DIR=${DIRS[$i]} # where the job files put the images

    # Create: fio measures nothing here (it only makes the files), so the
    # time is the wall clock of the whole run, start-up included.
    j="p$p-$name-create"
    g=$(gauge "$j")
    t0=$(now)
    fio_all "$OUT/hosts.txt" "$JOBS/create.fio" "$OUT/$j.json"
    secs=$(since "$t0")
    hs=$(hook "$p" "$name" create)
    record "$p" "$name" create "$j.json" "$g" "$secs" "$hs"
    say "$j: $((NODES * VMS)) images in $secs s"

    # The phases, in the order given: each one's numbers come from fio.
    for ph in $PHASES; do
        j="p$p-$name-$ph"
        g=$(gauge "$j")
        t0=$(now)
        fio_all "$OUT/hosts.txt" "$JOBS/$ph.fio" "$OUT/$j.json"
        secs=$(since "$t0")
        hs=$(hook "$p" "$name" "$ph")
        record "$p" "$name" "$ph" "$j.json" "$g" "$secs" "$hs"
        say "$j done ($secs s, hook $hs s)"
    done

    # Delete the images on every node, so the next pass starts empty.
    fio_all "$OUT/hosts.txt" "$JOBS/cleanup.fio" "$OUT/p$p-$name-cleanup.json"
}

# ---------------------------------------------------------------------------
# 5. Run it
# ---------------------------------------------------------------------------

# The job files read their settings from these variables.
export VB_VMS=$VMS VB_IMAGE_SIZE=$IMAGE_SIZE VB_INSTALL_SIZE=$INSTALL_SIZE VB_RUNTIME=$RUNTIME

{
    echo "date: $(date -u +%FT%TZ)"
    echo "controller fio: $(fio --version)"
    echo "nodes: $NODES ($(tr '\n' ' ' <"$OUT/hosts.txt"))"
    echo "filesystems: $*"
    echo "passes: $PASSES, phases: create $PHASES"
    echo "VMs: $VMS per node, images $IMAGE_SIZE (sparse), installed part $INSTALL_SIZE, measured seconds per phase $RUNTIME"
    echo "gauge: ${GAUGE:-none}"
    echo "hook: ${HOOK:-none}"
} >"$OUT/meta.txt"
cat "$OUT/meta.txt"

# Pass p starts with filesystem p-1 and wraps around (A B C, B C A, C A B):
# no filesystem is always first, when the array is fresh, or always last.
K=${#NAMES[@]}
for p in $(seq 1 "$PASSES"); do
    order=""
    for k in $(seq 0 $((K - 1))); do order="$order $(((k + p - 1) % K))"; done
    say "pass $p of $PASSES: $(for i in $order; do printf '%s ' "${NAMES[$i]}"; done)"
    for i in $order; do one_pass "$p" "$i"; done
done

say "all runs done"
python3 "$HERE/report.py" "$OUT" | tee "$OUT/summary.md"
