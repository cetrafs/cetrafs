#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Summarise a run.sh results directory: report.py RESULTS_DIR

Prints Markdown tables (medians over passes, with the spread) and writes
every single run to RESULTS_DIR/runs.csv. Only reads what run.sh kept
(index.tsv and the raw fio JSON), so it can be re-run, or run on someone
else's results.

The flow:
  1. read index.tsv: one line per measured run (pass, filesystem, phase,
     its fio JSON, its gauge JSON, seconds taken, seconds of the hook);
  2. turn each run into one row of numbers (row()): rates summed over
     all nodes, latency percentiles, the guest flushes' latency;
  3. write every row to runs.csv;
  4. print one table per phase, one line per filesystem: the median over
     the passes, and the lowest-highest of them in brackets.
"""
import csv
import json
import os
import statistics
import sys

# phase -> (title, what it reports)
PHASES = {
    "create": "create: every node makes its images (sparse), all at once",
    "install": "install: every VM writes its installed part, 1 MiB at a time",
    "fill": "fill: random 64 KiB writes into the whole thin image, a flush every 32 writes",
    "steady": "steady: random 4 KiB, 70% reads, in written data, a flush every 64 writes",
    "randread": "randread: random 4 KiB reads in written data",
    "boot": "boot: every VM reads its installed part from start to end, all at once",
}
MB_PHASES = ("install", "boot")


# fio's JSON in client/server mode: "client_stats" holds one entry per node
# (with the node's jobs merged, thanks to group_reporting in the job files)
# and one more named "All clients", the whole cluster merged.

def load(path):
    """A fio JSON file (anything fio printed before the JSON is skipped)."""
    t = open(path).read()
    return json.loads(t[t.index("{"):])


def hosts_and_all(d):
    """Per-host entries, and the merged 'All clients' entry (the only host
    when there is one)."""
    cs = d.get("client_stats", [])
    hosts = [c for c in cs if c.get("jobname") != "All clients"]
    merged = [c for c in cs if c.get("jobname") == "All clients"]
    return hosts, (merged[0] if merged else hosts[0])


def pct(side, p):
    return side.get("clat_ns", {}).get("percentile", {}).get(p, 0) / 1e6  # ms


def p99(c):
    """Worst of the read and write p99 completion latency, in ms."""
    v = [pct(c[s], "99.000000") for s in ("read", "write") if c[s]["io_bytes"] > 0]
    return max(v) if v else 0.0


def sync_ms(hosts):
    """Mean and worst p99 of the guest flushes (fsync), over every host, ms."""
    n = sum(h.get("sync", {}).get("total_ios", 0) for h in hosts)
    if not n:
        return None, None
    mean = sum(h["sync"]["total_ios"] * h["sync"]["lat_ns"]["mean"] for h in hosts if h["sync"].get("total_ios")) / n
    worst = max(h["sync"]["lat_ns"].get("percentile", {}).get("99.000000", 0) for h in hosts if h["sync"].get("total_ios"))
    return mean / 1e6, worst / 1e6


def gauge_iops(out, name):
    if name == "-":
        return ""
    hosts, _ = hosts_and_all(load(os.path.join(out, name)))
    return "%.0f" % sum(h["read"]["iops"] for h in hosts)


def row(out, line):
    """One run of index.tsv as a dict of numbers. Rates (I/O per second,
    MiB/s) are summed over the nodes; latency is the merged cluster's p99,
    plus the p99 of the slowest node; flushes are the guest fsyncs that
    the fill and steady phases issue."""
    p, fs, phase, js, g, secs, hook = line.rstrip("\n").split("\t")
    r = {"pass": p, "fs": fs, "phase": phase, "seconds": float(secs), "hook_seconds": float(hook),
         "gauge_iops": gauge_iops(out, g)}
    if phase == "create":
        return r
    hosts, m = hosts_and_all(load(os.path.join(out, js)))
    r["read_iops"] = round(sum(h["read"]["iops"] for h in hosts))
    r["write_iops"] = round(sum(h["write"]["iops"] for h in hosts))
    r["iops"] = r["read_iops"] + r["write_iops"]
    r["mib_s"] = round(sum(h["read"]["bw_bytes"] + h["write"]["bw_bytes"] for h in hosts) / 2**20, 1)
    r["p99_ms"] = round(p99(m), 2)
    r["worst_node_p99_ms"] = round(max(p99(h) for h in hosts), 2)
    mean, worst = sync_ms(hosts)
    if mean is not None:
        r["flush_mean_ms"] = round(mean, 2)
        r["flush_p99_ms"] = round(worst, 2)
    return r


def main():
    out = sys.argv[1]
    # 1-2. every run, as numbers
    meta = open(os.path.join(out, "meta.txt")).read()
    rows = [row(out, l) for l in open(os.path.join(out, "index.tsv")) if l.strip()]

    # 3. every run, unsummarised
    keys = []
    for r in rows:
        keys += [k for k in r if k not in keys]
    with open(os.path.join(out, "runs.csv"), "w", newline="") as f:
        w = csv.DictWriter(f, keys)
        w.writeheader()
        w.writerows(rows)

    fss = []
    for r in rows:
        if r["fs"] not in fss:
            fss.append(r["fs"])
    med = statistics.median

    def cell(vals, fmt):
        vals = [v for v in vals if v is not None]
        if not vals:
            return "-"
        s = fmt % med(vals)
        return s + (" (%s-%s)" % (fmt % min(vals), fmt % max(vals)) if len(vals) > 1 else "")

    # 4. one table per phase: which columns depend on what the phase measures
    #    (create: seconds; install and boot: throughput; the rest: I/O per
    #    second, and the flush latency where the phase flushes)
    print("# Results\n\n```\n%s```\n" % meta)
    print("Medians over passes, with the spread (lowest-highest) in brackets. "
          "Rates are summed over all nodes. Raw runs: runs.csv.\n")
    for phase, title in PHASES.items():
        x = [r for r in rows if r["phase"] == phase]
        if not x:
            continue
        print("## %s\n" % title)
        if phase == "create":
            cols = [("seconds", "seconds, all nodes (lower is better)", "%.2f")]
        elif phase in MB_PHASES:
            cols = [("mib_s", "MiB/s", "%.0f"), ("p99_ms", "p99 ms", "%.1f"),
                    ("worst_node_p99_ms", "worst node p99 ms", "%.1f")]
        else:
            cols = [("iops", "IO/s", "%.0f")]
            if phase == "steady":
                cols += [("read_iops", "reads/s", "%.0f"), ("write_iops", "writes/s", "%.0f")]
            cols += [("p99_ms", "p99 ms", "%.1f")]
            if any("flush_mean_ms" in r for r in x):
                cols += [("flush_mean_ms", "flush mean ms", "%.1f"), ("flush_p99_ms", "flush p99 ms", "%.1f")]
        print("| filesystem | " + " | ".join(c[1] for c in cols) + " |")
        print("|---|" + "---|" * len(cols))
        for fs in fss:
            y = [r for r in x if r["fs"] == fs]
            if y:
                print("| %s | " % fs + " | ".join(cell([r.get(k) for r in y], f) for k, _, f in cols) + " |")
        print()
    # how busy the storage was before each run, and how long the hook took
    g = [int(r["gauge_iops"]) for r in rows if r["gauge_iops"]]
    if g:
        print("Storage gauge before each phase (4 KiB random reads/s from one node; "
              "a low value means the storage was busy with something else): %d-%d\n" % (min(g), max(g)))
    h = [r["hook_seconds"] for r in rows if r["hook_seconds"]]
    if h:
        print("Between-phases hook: %.1f-%.1f s (untimed; a long one means the phase left work "
              "behind it, such as writes still in the array's cache)\n" % (min(h), max(h)))


if __name__ == "__main__":
    main()
