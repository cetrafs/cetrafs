#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# tests/split.sh -- share the regression set (image/ + kernel/) between boxes.
#
#   ./tests/split.sh N K            suites of share K (1..N), one per line
#   ./tests/split.sh -s N           every share's suite count and expected time
#   ./tests/split.sh -r LOG...      rewrite suite-times.txt from run.sh logs
#
# Only image/ and kernel/ suites: device/ and stress/ are opt-in, destructive
# or argument-taking, and a share must be runnable as `run.sh $(split.sh N K)`
# on any box. Shares are balanced by the time each suite took in the last
# recorded run (suite-times.txt, "path seconds"), longest first onto the
# least-loaded share; a suite with no record counts as the median. The
# assignment is deterministic, so N boxes each computing their own share
# cover every suite exactly once -- provided they run the same tree.
set -euo pipefail

CT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$CT_DIR"
TIMES="${CT_SUITE_TIMES:-$CT_DIR/suite-times.txt}"

usage() {
    sed -n '2,16p' "$0" | sed 's/^# \?//'
    exit "${1:-0}"
}

# Every suite of the regression set, sorted: the same list `run.sh image
# kernel` expands to.
all_suites() {
    local f
    for f in image/*.sh kernel/*.sh; do [ -f "$f" ] && echo "$f"; done
}

# "<share> <secs> <path>" for every suite, from the balancer.
assign() {
    local n=$1
    all_suites | awk -v n="$n" -v times="$TIMES" '
        BEGIN {
            while ((getline line < times) > 0) {
                split(line, f, " ")
                if (f[1] != "" && f[1] !~ /^#/) t[f[1]] = f[2] + 0
            }
        }
        { path[++np] = $0 }
        END {
            # median of the recorded times, the weight of an unrecorded suite
            nk = 0
            for (k in t) v[++nk] = t[k]
            for (i = 2; i <= nk; i++) { x = v[i]; for (j = i - 1; j >= 1 && v[j] > x; j--) v[j + 1] = v[j]; v[j + 1] = x }
            med = nk ? v[int((nk + 1) / 2)] : 30
            for (i = 1; i <= np; i++) w[i] = (path[i] in t) ? t[path[i]] : med
            # longest first; ties by path, so every box sorts alike
            for (i = 1; i <= np; i++) ord[i] = i
            for (i = 2; i <= np; i++) {
                x = ord[i]
                for (j = i - 1; j >= 1 && (w[ord[j]] < w[x] || (w[ord[j]] == w[x] && path[ord[j]] > path[x])); j--) ord[j + 1] = ord[j]
                ord[j + 1] = x
            }
            for (s = 1; s <= n; s++) load[s] = 0
            for (i = 1; i <= np; i++) {
                b = 1
                for (s = 2; s <= n; s++) if (load[s] < load[b]) b = s
                load[b] += w[ord[i]]
                print b, w[ord[i]], path[ord[i]]
            }
        }'
}

record() {
    local tmp="$TIMES.tmp.$$"
    {
        echo "# seconds each suite took, from: $(for l in "$@"; do basename "$l"; done | tr '\n' ' ')"
        echo "# regenerate with: tests/split.sh -r <run.sh log>..."
        # The results table: "<path>  PASS|FAIL  N passed  N failed  <dur>".
        # A later log wins over an earlier one for the same suite.
        awk '$1 ~ /^(image|kernel)\/.*\.sh$/ && ($2 == "PASS" || $2 == "FAIL") && $NF ~ /^([0-9]+m)?[0-9]+s$/ {
                d = $NF; s = 0
                if (d ~ /m/) { split(d, a, "m"); s = a[1] * 60; d = a[2] }
                sub(/s$/, "", d); s += d
                t[$1] = s
            }
            END { for (k in t) print k, t[k] }' "$@" | sort
    } >"$tmp"
    if [ "$(grep -vc '^#' "$tmp")" -eq 0 ]; then
        rm -f "$tmp"
        echo "split.sh: no results table found in $*" >&2
        exit 1
    fi
    mv "$tmp" "$TIMES"
    echo "split.sh: $(grep -vc '^#' "$TIMES") suite times written to $TIMES"
}

case "${1:-}" in
-h | --help) usage 0 ;;
-r)
    shift
    [ $# -ge 1 ] || usage 1
    record "$@"
    exit 0
    ;;
-s)
    n="${2:-}"
    [[ "$n" =~ ^[1-9][0-9]*$ ]] || usage 1
    assign "$n" | awk -v n="$n" '{ c[$1]++; s[$1] += $2 }
        END { for (i = 1; i <= n; i++) printf "share %d/%d: %4d suites, ~%dm\n", i, n, c[i], (s[i] + 59) / 60 }'
    exit 0
    ;;
esac

[ $# -eq 2 ] || usage 1
n=$1 k=$2
[[ "$n" =~ ^[1-9][0-9]*$ && "$k" =~ ^[1-9][0-9]*$ ]] && [ "$k" -le "$n" ] || usage 1
assign "$n" | awk -v k="$k" '$1 == k { print $3 }' | sort
