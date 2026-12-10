# Cluster filesystem benchmark: density and provisioning

Two short tests for shared-disk cluster filesystems (cetrafs, OCFS2, GFS2,
or any other) that put load on **every node at the same time**, the way a
cluster of hypervisors uses one shared datastore:

| test | question it answers |
|---|---|
| **density** | How many busy VMs can the cluster run on this datastore before disk latency goes up? |
| **provision** | How fast can all hosts create and fill new VM disks at the same time (clones, new thin disks)? |

A whole comparison of three filesystems takes about 45 minutes (3 passes),
or about 15 minutes in quick mode (1 pass). Everything runs from one
machine with [fio](https://github.com/axboe/fio); there is nothing to
install on the nodes except fio itself.

## Why these two tests

On a single node with one storage array, filesystems mostly tie: once the
array is saturated, every filesystem waits on the same array. What
differs between cluster filesystems is what they pay to **coordinate
nodes**: cluster-wide locks, shared allocation maps, journals. These two
tests are built so that cost shows:

- **density** does not saturate the array. Every VM asks for a fixed,
  modest rate of I/O (300 per second by default) and the test adds VMs
  step by step. It measures **latency** at each step. A filesystem that
  coordinates cheaply stays fast as VMs are added; one that does not
  shows its p99 climbing earlier, while the array is still far from
  full. The step where latency crosses a limit (10 ms by default) is the
  **knee**: the cluster's practical VM capacity on this datastore.
- **provision** makes every node **allocate new space at once**. That is
  where shared-disk filesystems contend most, because space allocation
  needs cluster-wide agreement in most designs:
  - **clone storm:** each node writes a few new disk images from start
    to end, as a clone or an image import does;
  - **first writes:** each node writes random 4 KiB blocks into new thin
    (sparse) disk images, as freshly installed guests do. Nearly every
    write allocates.

## What you need

- Two or more nodes that all see the same shared block device (iSCSI, FC,
  shared virtual disk...), each filesystem under test created on it and
  **mounted at the same path on every node**.
- **fio** on every node and on the machine that drives the test, the same
  version everywhere (`fio --version`).
- **python3** on the driving machine (for the checks and the report).
- On every node, a running fio server:

      fio --server            # listens on port 8765; leave it running

  For example with `nohup fio --server >/dev/null 2>&1 &`, or a systemd
  unit. The driving machine must reach port 8765 on every node. The fio
  server runs jobs as the user it was started as and writes only where a
  job file tells it to: here, the mount points you name.
- Free space on each filesystem: about `32 x 1 GiB` per node for density
  with the default settings, plus `2 x 4 GiB` per node for the clone
  storm. The thin images are sparse and stay small.

## Running it

1. Write a hosts file with one fio server per line (`host`, `host,port`
   or `ip:192.0.2.10,8765`):

       node1
       node2
       node3

2. Run the driver, naming each filesystem and the path where it is
   mounted (the same path on every node):

       ./run.sh -H hosts.txt cetrafs=/mnt/cetrafs ocfs2=/mnt/ocfs2 gfs2=/mnt/gfs2

   Quick mode (1 pass, two density steps):

       ./run.sh -q -H hosts.txt cetrafs=/mnt/cetrafs ocfs2=/mnt/ocfs2 gfs2=/mnt/gfs2

   One test only: `-T density` or `-T provision`.

3. Read `results-<date>-<time>/summary.md`. It is also printed at the end.

Main options (`./run.sh -h` lists them all):

| option | default | meaning |
|---|---|---|
| `-p N` | 3 | passes: every test on every filesystem once per pass |
| `-q` | | quick: 1 pass, density steps "8 32" |
| `-s "LIST"` | "4 8 16 32" | density: VMs per node at each step |
| `-r IOPS` | 300 | density: I/O per second of each VM (70% reads, 8 KiB) |
| `-l MS` | 10 | density: p99 latency that marks the knee |
| `-t SECS` | 30 | measured seconds of each density step (after a 5 s warm-up) and of the first-writes run; the clone storm runs until its images are written |
| `-c N`, `-C SIZE` | 2, 4g | provision: clones per node, and their size |
| `-f N` | 4 | provision: new thin images per node |
| `-g DEV` | none | storage gauge (see below) |

## What happens, exactly

The job files in [`jobs/`](jobs/) are the whole workload; `run.sh` only
sets their variables, starts them on every node at once, and keeps the
results. In fio's client/server mode each node prefixes the file names
with its own host name, so every node works on its own files inside the
same shared directory, as VMs from several hosts do in one datastore.

For each pass, and for each filesystem in turn (the order rotates every
pass, so no filesystem is always first or always last):

1. **density** (`jobs/density.fio`): at each step, every node runs that
   many VMs for 30 s after a 5 s warm-up. Each VM does random 8 KiB I/O,
   70% reads, at a fixed rate with random (Poisson) arrival times, on its
   own disk image, with direct I/O and 4 requests in flight. If the
   filesystem falls behind, requests queue and latency grows, as it would
   inside a guest. The images (`jobs/density-prep.fio`) are written once
   per filesystem before the first step, untimed, and reused afterwards.
2. **provision, clone storm** (`jobs/provision-clone.fio`): every node
   writes `-c` new images of `-C` bytes, 1 MiB at a time, with no
   preallocation, and flushes them at the end. Reported: the time until
   the slowest node finished, and the total throughput.
3. **provision, first writes** (`jobs/provision-sparse.fio`): every node
   writes random 4 KiB blocks into `-f` new sparse images of 16 GiB for
   30 s, 16 requests in flight per image. Reported: total I/O per second
   and p99 latency.

New files are deleted after each provision run, and the density images
at the end (`jobs/cleanup.fio`).

**Storage gauge (`-g DEV`, optional).** If others share the storage
array, a result can reflect their load rather than the filesystem. With
`-g /dev/...` (the shared device as the first node sees it), the driver
runs 5 seconds of random **reads** from that device before every
measurement and records the rate next to the result. fio is started with
`--readonly`, so it cannot write. A run whose gauge is much lower than the
others ran while the array was busy elsewhere.

## Running a test by hand, without run.sh

Every job file takes its settings from environment variables, so any
single run can be repeated directly. On the driving machine:

    # density: 16 VMs per node, 300 IO/s each (210 reads + 90 writes)
    export CB_DIR=/mnt/cetrafs CB_VM_SIZE=1g CB_RUNTIME=30
    CB_VMS=32 fio --client=hosts.txt jobs/density-prep.fio     # once, untimed
    CB_VMS=16 CB_RATE_R=210 CB_RATE_W=90 fio --client=hosts.txt jobs/density.fio

    # provision
    CB_TAG=manual CB_CLONES=2 CB_CLONE_SIZE=4g fio --client=hosts.txt jobs/provision-clone.fio
    CB_TAG=manual CB_SPARSE_FILES=4 CB_SPARSE_SIZE=16g fio --client=hosts.txt jobs/provision-sparse.fio

    # remove the density images
    CB_VMS=32 fio --client=hosts.txt jobs/cleanup.fio

Without fio servers, run the same job file on each node yourself, started
at the same moment (fio then names files without the host prefix, so give
each node its own directory in `CB_DIR`).

## Reading the results

`summary.md` holds **medians over the passes**, with the spread (lowest to
highest) beside them: a small spread means a stable measurement.
`runs.csv` has every single run. The raw fio output of every run is kept
next to them, and `./report.py RESULTS_DIR` rebuilds the summary from it.

- **density:** for each step, the I/O offered and how much of it was
  served, and the latency: median (p50), p99, p99.9, and the p99 of the
  slowest node. "Served" near 100% with a flat p99 means the filesystem
  keeps up. The **knee** is the first step where the p99 passes the limit
  or less than 95% is served. More VMs before the knee is better, and so
  is a lower p99 at the same step.
- **clone storm:** seconds until every node finished (lower is better)
  and MiB/s over all nodes.
- **first writes:** I/O per second over all nodes (higher is better) and
  p99 latency (lower is better).

## A fair comparison

- Put every filesystem on the **same storage**: for example three equal
  slices of one LUN, or three LUNs from the same pool. Run nothing else on
  it during the test, and use `-g` if you cannot be sure.
- Create each filesystem fresh, with its documented settings for VM
  images, and note the `mkfs` and mount options (for example OCFS2 with
  `-T vmstore`, GFS2 with one journal per node, cetrafs with `nofilelock`
  if VMs are migrated live).
- Use the same nodes, kernel and fio for all of them. `run.sh` measures
  one filesystem at a time and rotates the order each pass; keep it that
  way rather than running the filesystems side by side.
- Use at least 3 passes for numbers you publish. Quick mode is for a first
  look.
- Report the losses too. A test that shows no difference is a result.

## Publishing your results

Please include `meta.txt` and `summary.md` from the results directory,
plus:

- the nodes: CPU, memory, kernel version, how they reach the storage;
- the storage: array or target type, link speed, LUN layout;
- each filesystem's version, `mkfs` command and mount options;
- the command line you ran.

If an earlier run was interrupted, leftover files are named `*cb-vm.*`,
`*cb-clone.*` and `*cb-sparse.*` in the directories you named, and can be
deleted.
