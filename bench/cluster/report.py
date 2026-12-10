#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Summarise a run.sh results directory: report.py RESULTS_DIR

Prints Markdown tables (medians over passes, with the spread) and writes
every single run to RESULTS_DIR/runs.csv. Only reads the raw fio JSON that
run.sh kept, so it can be re-run, or run on someone else's results.
"""
import csv
import json
import os
import statistics
import sys


def load(path):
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


def p99(c, p="99.000000"):
    """Worst of the read and write p99 completion latency, in ms."""
    return max(pct(c[s], p) for s in ("read", "write") if c[s]["io_bytes"] > 0)


def gauge_iops(out, name):
    if name == "-":
        return ""
    hosts, _ = hosts_and_all(load(os.path.join(out, name)))
    return "%.0f" % sum(h["read"]["iops"] for h in hosts)


def out_line(*a):
    print(*(x.replace(" ()", "") if isinstance(x, str) else x for x in a))


def main():
    out = sys.argv[1]
    limit = float(open(os.path.join(out, "limit.txt")).read())
    nodes = len([l for l in open(os.path.join(out, "hosts.txt")) if l.strip()])
    meta = open(os.path.join(out, "meta.txt")).read()
    rate = None
    for line in meta.splitlines():
        if line.startswith("density:"):
            rate = int(line.split(",")[1].split()[0])
    rows = []
    for line in open(os.path.join(out, "index.tsv")):
        p, fs, test, step, js, g = line.rstrip("\n").split("\t")
        d = load(os.path.join(out, js))
        hosts, m = hosts_and_all(d)
        r = {"pass": p, "fs": fs, "test": test, "step": int(step), "gauge_iops": gauge_iops(out, g)}
        iops = sum(h["read"]["iops"] + h["write"]["iops"] for h in hosts)
        if test == "density":
            target = nodes * int(step) * rate
            r.update(target_iops=target, iops=round(iops), served=round(100.0 * iops / target, 1),
                     p50_ms=round(max(pct(m[s], "50.000000") for s in ("read", "write")), 2),
                     p99_ms=round(p99(m), 2), p999_ms=round(p99(m, "99.900000"), 2),
                     worst_node_p99_ms=round(max(p99(h) for h in hosts), 2))
        elif test == "clone":
            secs = max(max(h["job_runtime"] for h in hosts) / 1000.0, 0.001)
            gib = sum(h["write"]["io_bytes"] for h in hosts) / 2**30
            r.update(seconds=round(secs, 1), gib=round(gib, 1), mib_s=round(gib * 1024 / secs))
        elif test == "sparse":
            r.update(iops=round(iops), p99_ms=round(p99(m), 2), worst_node_p99_ms=round(max(p99(h) for h in hosts), 2))
        rows.append(r)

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
    med = lambda v: statistics.median(v)
    spread = lambda v: "%g-%g" % (round(min(v), 2), round(max(v), 2)) if len(v) > 1 else ""

    out_line("# Results\n\n```\n%s```\n" % meta)
    out_line("Medians over passes; spread = lowest-highest of the passes. Raw runs: runs.csv.\n")
    dens = [r for r in rows if r["test"] == "density"]
    if dens:
        out_line("## Density: VMs per node at a fixed %d IO/s each, %d nodes\n" % (rate, nodes))
        out_line("A filesystem keeps up while it serves ~100%% of the offered I/O with low p99. "
              "The knee is the first step where p99 exceeds %g ms or it serves under 95%%.\n" % limit)
        out_line("| filesystem | VMs/node | offered IO/s | served | p50 ms | p99 ms (spread) | p99.9 ms | worst node p99 ms |")
        out_line("|---|---|---|---|---|---|---|---|")
        knees = {}
        for fs in fss:
            for step in sorted({r["step"] for r in dens if r["fs"] == fs}):
                x = [r for r in dens if r["fs"] == fs and r["step"] == step]
                v = [r["p99_ms"] for r in x]
                served = med([r["served"] for r in x])
                out_line("| %s | %d | %d | %.1f%% | %.2f | %.2f (%s) | %.2f | %.2f |" % (
                    fs, step, x[0]["target_iops"], served, med([r["p50_ms"] for r in x]), med(v), spread(v),
                    med([r["p999_ms"] for r in x]), med([r["worst_node_p99_ms"] for r in x])))
                if fs not in knees and (med(v) > limit or served < 95):
                    knees[fs] = step
        out_line()
        for fs in fss:
            out_line("- %s: %s" % (fs, "knee at %d VMs per node" % knees[fs] if fs in knees
                                else "no knee up to the largest step"))
        out_line()
    for test, title, cols in (("clone", "Provision: clone storm (all nodes write new images at once)",
                               [("seconds", "seconds to finish", "%.1f"), ("mib_s", "MiB/s, all nodes", "%.0f")]),
                              ("sparse", "Provision: first writes into new thin images, all nodes at once",
                               [("iops", "IO/s, all nodes", "%.0f"), ("p99_ms", "p99 ms", "%.2f"),
                                ("worst_node_p99_ms", "worst node p99 ms", "%.2f")])):
        x = [r for r in rows if r["test"] == test]
        if not x:
            continue
        out_line("## %s\n" % title)
        out_line("| filesystem | " + " | ".join("%s (spread)" % c[1] for c in cols) + " |")
        out_line("|---|" + "---|" * len(cols))
        for fs in fss:
            y = [r for r in x if r["fs"] == fs]
            if y:
                out_line("| %s | " % fs + " | ".join((f + " (%s)") % (med([r[k] for r in y]), spread([r[k] for r in y]))
                                                 for k, _, f in cols) + " |")
        out_line()
    g = [r for r in rows if r["gauge_iops"]]
    if g:
        out_line("Storage gauge before each run (4 KiB random reads/s from one node; "
              "a low value means the storage was busy with something else): %s-%s\n" % (
                  min(int(r["gauge_iops"]) for r in g), max(int(r["gauge_iops"]) for r in g)))


if __name__ == "__main__":
    main()
