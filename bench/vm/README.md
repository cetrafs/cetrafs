# VM datastore benchmark

A test for shared-disk cluster filesystems (cetrafs, OCFS2, GFS2, or any
other) used the way a cluster of hypervisors uses one shared datastore:
**every node runs several VMs at the same time, each VM on its own sparse
disk image**, and all of them go through a VM disk's life together.

| phase | what it simulates | I/O, per VM |
|---|---|---|
| **create** | provisioning new VMs | a sparse image of `-S` bytes (default 8 GiB), as `qemu-img create -f raw` makes |
| **install** | an OS install, an image import | the first `-I` bytes (default 1 GiB) written start to end, 1 MiB at a time, then flushed |
| **fill** | a guest filling its thin disk | random 64 KiB writes anywhere in the image, mostly into holes, a guest flush every 32 writes |
| **steady** | the everyday VM | random 4 KiB, 70% reads, on written data, 8 in flight, a guest flush every 64 writes |
| **randread** | a database, a file server | random 4 KiB reads on written data, 8 in flight |
| **boot** | a boot storm | the installed part read start to end, 1 MiB at a time |

All I/O is direct and asynchronous, as qemu issues it with `cache=none`,
and a guest's flush becomes an `fsync` on its image. Every phase runs on
all nodes at once.

With the defaults (3 nodes, 4 VMs each, 3 passes) a comparison of three
filesystems takes about 1.5 hours, or about 15 minutes in quick mode (`-q`).

It sits next to [`../cluster/`](../cluster/), which measures VM density at
a fixed load and provisioning storms; this one follows the phases of a VM
disk instead. Both drive every node from one machine with
[fio](https://github.com/axboe/fio).

## What each phase tells you

- **create** is pure metadata: making files, across nodes at once. It is
  what a VM create, a template deploy or a snapshot waits on.
- **install** and **boot** are large sequential transfers. They usually
  measure the network or the array's bandwidth more than the filesystem:
  if every filesystem lands on the same number, that number is your link.
- **fill** is where shared-disk filesystems differ most: every write may
  need new space, which needs cluster-wide agreement in most designs, and
  every guest flush has to make that new space durable. Look at the
  **flush latency** column as much as at the rate.
- **steady** is the VM's normal life: overwrites, reads, and the flushes
  that cost something even when nothing is allocated.
- **randread** shows the read path: mapping a file offset to a disk block
  and getting out of the way.

## What you need

- Two or more nodes that all see the same shared block device (iSCSI, FC,
  shared virtual disk...), each filesystem under test created on it and
  **mounted at the same path on every node**. The benchmark never formats
  or mounts anything itself.
- **fio** on every node and on the machine that drives the test, the same
  version everywhere (`fio --version`).
- **python3** on the driving machine (for the checks and the report).
- On every node, a running fio server:

      fio --server            # listens on port 8765; leave it running

  For example with `nohup fio --server >/dev/null 2>&1 &`. The driving
  machine must reach port 8765 on every node. The fio server writes only
  where a job file tells it to: here, the mount points you name.
- Free space on each filesystem: `-I` per VM for the installed part, plus
  what the fill phase writes into the holes in `-t` seconds. With the
  defaults, plan for at least 20 GiB per filesystem for 12 VMs. A
  filesystem with a large allocation unit (OCFS2's 1 MiB clusters, for
  example) uses more: each 64 KiB fill write into a hole allocates a whole
  cluster.

## Running it

1. Write a hosts file with one fio server per line (`host`, `host,port`
   or `ip:192.0.2.10,8765`):

       node1
       node2
       node3

2. Run the driver, naming each filesystem and the path where it is
   mounted:

       ./run.sh -H hosts.txt cetrafs=/mnt/cetrafs ocfs2=/mnt/ocfs2 gfs2=/mnt/gfs2

   Quick mode (1 pass, 20 s phases, a 256 MiB installed part):

       ./run.sh -q -H hosts.txt cetrafs=/mnt/cetrafs ocfs2=/mnt/ocfs2 gfs2=/mnt/gfs2

3. Read `results-<date>-<time>/summary.md`. It is also printed at the end.

| option | default | meaning |
|---|---|---|
| `-n N` | 4 | VMs per node |
| `-S SIZE` | 8g | each VM's disk image (sparse) |
| `-I SIZE` | 1g | the installed part: written by install, used by steady, randread, boot |
| `-t SECS` | 60 | measured seconds of fill, steady, randread and boot (steady and randread after a 5 s warm-up); install runs until its part is written |
| `-p N` | 3 | passes; every filesystem once per pass |
| `-P "LIST"` | all | phases to run after create, in order; steady, randread and boot need install |
| `-q` | | quick: `-p 1 -t 20 -I 256m` |
| `-g DEV` | none | storage gauge (below) |
| `-B CMD` | none | between-phases hook (below) |
| `-o DIR` | `results-<date>-<time>` | results directory |

To stop a run, interrupt `run.sh` (Ctrl-C). The fio servers stop the jobs
of a client that went away; the images of the interrupted pass stay
behind, named `*vb-vm.*` in the directories you named, and can be deleted.

## What happens, exactly

The job files in [`jobs/`](jobs/) are the whole workload, one per phase,
each with a comment saying what it does; `run.sh` only sets their
variables, starts them on every node at once, and keeps the results. In
fio's client/server mode each node prefixes the file names with its own
host name, so every node works on its own images inside the same shared
directory, as VMs from several hosts do in one datastore.

For each pass, and for each filesystem in turn (the order rotates every
pass: A B C, then B C A, then C A B, so no filesystem is always first or
always last):

1. **create** (`jobs/create.fio`): every node makes `-n` sparse images.
   fio measures nothing here, so the time reported is the wall clock of
   the whole fio run, its start-up included (about a second, the same
   for every filesystem: compare filesystems, not absolute values).
2. **install**, **fill**, **steady**, **randread**, **boot**: one job file
   each, on all nodes at once. Before each, the optional storage gauge;
   after each, the optional hook.
3. The images are deleted (`jobs/cleanup.fio`), so the next pass starts
   from an empty filesystem.

**Storage gauge (`-g DEV`, optional).** If others share the storage
array, a result can reflect their load rather than the filesystem. With
`-g /dev/...` (the shared device as the first node sees it), the driver
runs 5 seconds of random **reads** from that device before every phase
and records the rate next to the result. fio is started with
`--readonly`, so it cannot write.

**Between-phases hook (`-B CMD`, optional).** A command run on the
driving machine after every phase, untimed, with `VB_FS`, `VB_PHASE` and
`VB_PASS` set. Its purpose is to start every phase from the same state.
The one included, [`hooks/drain-cache.sh`](hooks/drain-cache.sh), empties
the storage array's write cache: without it, the writes of one phase can
still be sitting in the array's memory when the next phase starts, and
the next phase pays for them. It needs root ssh to every node:

    export VB_DRAIN_HOSTS="node1 node2 node3"
    export VB_DRAIN_DEV_cetrafs=/dev/disk/by-id/wwn-... VB_DRAIN_DEV_ocfs2=/dev/disk/by-id/wwn-...
    ./run.sh -H hosts.txt -B "$PWD/hooks/drain-cache.sh" cetrafs=/mnt/cetrafs ocfs2=/mnt/ocfs2

A long hook time in the summary means the phase before it left a lot
behind in the array's cache.

## Running a phase by hand, without run.sh

Every job file takes its settings from environment variables, so any
single phase can be repeated directly:

    export VB_DIR=/mnt/cetrafs VB_VMS=4 VB_IMAGE_SIZE=8g VB_INSTALL_SIZE=1g VB_RUNTIME=60
    fio --client=hosts.txt jobs/create.fio
    fio --client=hosts.txt jobs/install.fio
    fio --client=hosts.txt jobs/fill.fio
    fio --client=hosts.txt jobs/cleanup.fio      # delete the images

## Reading the results

`summary.md` holds **medians over the passes**, with the lowest and
highest pass in brackets: a narrow spread means a stable measurement.
`runs.csv` has every single run. The raw fio output of every run is kept
next to them, and `./report.py RESULTS_DIR` rebuilds the summary from it.
Rates are summed over all nodes.

| phase | better is | columns |
|---|---|---|
| create | lower | seconds for all nodes to create all images |
| install, boot | higher | MiB/s; p99 latency, and the slowest node's |
| fill | higher | I/O per second; p99 write latency; the guest flushes' mean and p99 latency |
| steady | higher | I/O per second, split in reads and writes; p99; flush mean and p99 |
| randread | higher | I/O per second; p99 latency |

## A fair comparison

- Put every filesystem on the **same storage**, and each on its **own
  whole device** (LUN): three LUNs from the same pool, the same size. A
  filesystem's clustering may depend on owning the whole device (cetrafs
  takes its cluster-wide locks with SCSI COMPARE AND WRITE, which Linux
  only sends to a whole disk, not to a partition).
- Set the storage up the same way for every device: the array's write
  cache, and whether it honours cache flushes ("FUA / sync cache" on some
  arrays), must be the same on every LUN, or the comparison measures the
  LUN settings.
- Say whether the nodes see the device as write-back or write-through
  (`/sys/block/X/queue/write_cache`). In write-through mode the kernel
  sends no cache flushes at all, as with an array that has a
  battery-backed cache; on write-back, every guest flush reaches the
  array.
- Create each filesystem fresh, with its documented settings for VM
  images (for example OCFS2 with `-T vmstore`, GFS2 with one journal per
  node), and note the `mkfs` and mount options.
- Use the same nodes, kernel and fio for all of them. Use at least 3
  passes for numbers you publish; quick mode is for a first look.
- Check the network: with 1 Gbit links, install and boot will stop at
  about 110 MiB/s for every filesystem, and the link, not the filesystem,
  sets that number. The random phases are far below any link's limit.
- Report the losses too. A test that shows no difference is a result.

## Publishing your results

Please include `meta.txt` and `summary.md` from the results directory,
plus:

- the nodes: CPU, memory, kernel version, how they reach the storage and
  at what link speed;
- the storage: array or target type, disks, cache settings, LUN layout;
- each filesystem's version, `mkfs` command and mount options;
- the command line you ran.
