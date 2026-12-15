# Benchmarks: cetrafs 0.11.1 against OCFS2 and GFS2 (December 2026)

cetrafs, OCFS2 and GFS2 measured as a shared datastore for VM disk images,
the job cetrafs is built for: three Proxmox VE nodes, one shared block
device, many VMs per node, each on its own sparse disk image, all nodes
working at once. Two rigs: an all-flash Fibre Channel array, and a small
NAS with spinning disks over 1 Gbit iSCSI.

The benchmarks are in this repository, [`bench/vm`](../bench/vm/) and
[`bench/cluster`](../bench/cluster/), and the commands to repeat every
number are [at the end](#reproducing-it).

## Summary

- **Filling thin disks is where the three differ most.** On the FC array
  cetrafs wrote 12,360 random 64 KiB IO/s into new space, against 10,219
  for OCFS2 and 2,464 for GFS2. Random first writes into freshly created
  thin images, every node at once: 28,295 IO/s for cetrafs, 5,262 for
  OCFS2, 3,053 for GFS2. On the NAS cetrafs filled at 995 IO/s, against
  624 for OCFS2 and 563 for GFS2, and its first writes ran at 1,908 IO/s
  against 633 and 1,367.
- **Latency under load.** With 32 VMs per node asking for 300 IO/s each
  (28,800 IO/s in all), every filesystem served all of it; the 99th
  percentile latency was 6.7 ms on cetrafs, 8.9 ms on GFS2 and 15.3 ms on
  OCFS2.
- **Reads and overwrites are close.** Steady VM I/O and random reads are
  within about 13% of each other on FC. On the NAS cetrafs and GFS2 were
  within 9% of each other, with OCFS2 a quarter or so behind both.
- **Where cetrafs is behind.** Creating the images took 1.77 s against
  1.52 s for OCFS2 on FC (1.71 s against 1.47 s on the NAS). Guest
  flushes during the fill were slower on cetrafs: 16.6 ms against
  OCFS2's 8.8 ms on FC, and 224 ms against GFS2's 64 ms on the NAS (while
  writing 1.8 times as much).
- **Sequential transfers on the NAS measure the network.** Install and
  boot stop at about 110 MiB/s for every filesystem: that is 1 Gbit.
- **OCFS2 hung on the NAS on its first kernel**, 7.0.14, in all three
  runs it was given there. The cause is a known OCFS2 deadlock, fixed in
  Linux 7.3.6 (see [below](#the-ocfs2-hangs-on-the-nas)). The FC rig
  already ran 7.3.6, and on 7.3.8 the NAS runs completed every pass:
  the NAS tables compare all three.

## The rigs

The same nodes, kernel and fio for every filesystem on a rig. Every
filesystem was created fresh with its documented settings for VM images,
mounted at the same path on all three nodes, and measured on its own.
Three passes of each benchmark, the order of the filesystems rotating every
pass (on the NAS, GFS2 ran right after the other two, in two passes).
Tables show the median of the passes, with the lowest and highest in
brackets; the best median is in bold.

| | FC array | NAS |
|---|---|---|
| nodes | 3 × Xeon Gold 5420+, 112 threads, 1 TiB RAM | 2 × Core i7-6700T (8 threads, 32 GiB), 1 × Core i7-5557U (4 threads, 16 GiB) |
| kernel | Proxmox VE 7.3.6-1-pve | Proxmox VE 7.3.8-1-pve (an earlier run on 7.0.14 is [below](#an-earlier-run-on-kernel-7014)) |
| link | 32 Gbit FC, multipath, 4 active paths | 1 Gbit Ethernet, iSCSI |
| storage | one 2 TiB LUN on an enterprise all-flash array, cut into three equal 682 GiB slices (device-mapper linear), one per filesystem | a small NAS with spinning disks; one 50 GiB LUN per filesystem |
| cache | battery-backed; the nodes see it as write-through | volatile write-back; declared write-through for the runs (below) |
| cetrafs | `mkfs.cetra <dev>`; mount `-o nofilelock` | `mkfs.cetra <dev>`; mount `-o nofilelock,nodiscard` |
| OCFS2 1.8.8 | `mkfs.ocfs2 -F -N 3 -T vmstore`, o2cb stack; mount `-o noatime` | `mkfs.ocfs2 -F -N 4 -T vmstore --nodiscard`, corosync/DLM stack; mount `-o noatime` |
| GFS2 3.6.1 | `mkfs.gfs2 -O -p lock_dlm -j 3`; mount `-o noatime` | `mkfs.gfs2 -O -K -p lock_dlm -j 3`; mount `-o noatime` |
| fio | 3.39 | 3.39 |

`nofilelock` is the mount mode for a datastore whose VMs live-migrate
(see [`docs/LOCKING.md`](LOCKING.md)); `nodiscard` keeps the NAS from
receiving UNMAP during the timed runs.

The FC filesystems shared one LUN in three slices, where
[`bench/vm`'s README](../bench/vm/README.md#a-fair-comparison) recommends a
LUN each: all three saw the same array, paths and cache.

**Cache flushes on the NAS.** The NAS caches writes in volatile memory,
and OCFS2 sends no cache flushes by default, so left alone each filesystem
would have been measured with a different durability guarantee. Every LUN
was declared write-through on every node for the timed runs
(`/sys/block/<dev>/queue/write_cache`), so no filesystem sent flushes, and
the array's cache was drained between phases (`bench/vm/hooks/drain-cache.sh`)
so one phase's writes could not slow the next.

**The storage gauge.** Before every measured run one node reads random
4 KiB blocks from the raw device for a few seconds. A low gauge means the
storage was busy with something else when the run began. The FC array is
shared with other work, and its gauge ranged from 72,712 to 173,288 IO/s;
the NAS gauge ranged from 533 to 13,644, depending mostly on what its cache
held. Every pass, with its gauge, is in the raw results.

## Fibre Channel array

### A VM disk's life

Four VMs per node, twelve at once, each with an 8 GiB sparse image.
**create** makes the images; **install** writes the first 1 GiB of each
sequentially, 1 MiB at a time; **fill** writes random 64 KiB blocks
anywhere in the image, mostly into holes, with a guest flush every 32
writes; **steady** is random 4 KiB, 70% reads, on written data, with a
flush every 64 writes; **randread** is random 4 KiB reads; **boot** reads
the installed part back. All I/O is direct and asynchronous, as qemu issues
it with `cache=none`. Rates are summed over the three nodes.

| median (lowest–highest) | cetrafs | OCFS2 | GFS2 |
|---|---|---|---|
| create, seconds | 1.77 (1.77–1.77) | **1.52 (1.52–1.63)** | 2.02 (2.02–2.26) |
| install, MiB/s | **1,410 (1,312–1,542)** | 1,256 (613–1,454) | 692 (361–702) |
| install p99, ms | **105 (82.3–135)** | 184 (165–608) | 152 (93.8–801) |
| fill, IO/s | **12,360 (11,267–13,136)** | 10,219 (3,724–10,576) | 2,464 (1,842–2,729) |
| fill p99, ms | **26.4 (25.0–29.8)** | 27.1 (26.9–279) | 44.8 (37.5–102) |
| fill flush mean, ms | 16.6 (15.3–18.7) | **8.82 (8.74–37.1)** | 14.6 (13.0–18.0) |
| steady, IO/s | **64,851 (55,851–66,484)** | 59,780 (46,942–65,258) | 59,605 (55,365–65,158) |
| steady p99, ms | **10.8 (10.7–10.9)** | 12.1 (11.1–13.7) | 11.3 (10.6–17.7) |
| randread, IO/s | **152,980 (111,920–161,253)** | 152,442 (145,117–157,302) | 135,677 (133,916–147,675) |
| randread p99, ms | **2.44 (2.15–3.26)** | 2.51 (2.24–2.67) | 2.83 (2.74–3.23) |
| boot, MiB/s | **5,889 (5,567–6,074)** | 5,822 (5,810–6,105) | 5,729 (5,615–5,828) |
| boot p99, ms | **15.4 (15.3–16.9)** | 17.7 (16.4–18.0) | 20.8 (20.6–21.1) |

### Density and provisioning storms

**Density**: every VM asks for a fixed 300 IO/s (8 KiB, 70% reads), and
the number of VMs per node grows. A filesystem keeps up while it serves all
the offered I/O with a 99th percentile under 10 ms. **Clone storm**: every
node writes two new 4 GiB images at once. **First writes**: random 4 KiB
writes into four new thin images per node, as a freshly provisioned VM
starts using its disk.

| VMs per node (IO/s offered) | cetrafs served / p99 ms | OCFS2 served / p99 ms | GFS2 served / p99 ms |
|---|---|---|---|
| 4 (3,600) | 99.7% / 3.95 | 100% / 5.21 | 100% / 4.95 |
| 8 (7,200) | 100% / 4.18 | 99.9% / 6.65 | 100% / 5.73 |
| 16 (14,400) | 100% / 5.54 | 100% / 8.72 | 100% / 6.91 |
| 32 (28,800) | 100% / 6.72 | 100% / 15.3 | 100% / 8.85 |

| median (lowest–highest) | cetrafs | OCFS2 | GFS2 |
|---|---|---|---|
| clone storm, seconds | **49.0 (44.5–52.1)** | 56.8 (50.4–57.0) | 68.6 (63.5–75.7) |
| clone storm, MiB/s | **502 (472–552)** | 433 (431–488) | 359 (325–387) |
| first writes, IO/s | **28,295 (26,887–30,752)** | 5,262 (4,978–5,806) | 3,053 (2,596–3,495) |
| first writes p99, ms | **67.6 (63.2–68.7)** | 213 (181–223) | 167 (148–225) |

OCFS2 crossed the 10 ms limit at 32 VMs per node; cetrafs and GFS2 stayed
under it at every step.

**Uneven passes.** In the third pass OCFS2's fill fell to 3,724 IO/s and
its install to 613 MiB/s, and GFS2's fill and install fell to 1,842 IO/s
and 361 MiB/s. The gauge was low for some of those runs (88,000 to 106,000
IO/s, against about 150,000 normally) but not for OCFS2's install
(146,000), so the array's other load does not explain all of it. One low
pass does not move a median of three, and nothing was dropped.

## Spinning-disk NAS

On kernel 7.3.8, cetrafs and OCFS2 ran in one session, three passes taking
turns, and GFS2 right after them in two passes. The same VM benchmark, at
the same sizes:

| median (lowest–highest) | cetrafs | OCFS2 | GFS2 |
|---|---|---|---|
| create, seconds | 1.71 (1.70–1.71) | **1.47 (1.46–1.50)** | 1.95 (1.95–1.95) |
| install, MiB/s | **120 (108–120)** | 118 (117–118) | 96.6 (93.2–100) |
| install p99, ms | 977 (944–1,669) | **885 (868–893)** | 1,283 (1,099–1,468) |
| fill, IO/s | **995 (962–998)** | 624 (620–631) | 563 (534–592) |
| fill p99, ms | 375 (375–434) | **325 (308–350)** | 1,174 (1,099–1,250) |
| fill flush mean, ms | 224 (220–232) | 216 (195–218) | **64.4 (57.9–70.9)** |
| steady, IO/s | **1,593 (1,324–1,682)** | 1,148 (1,113–1,212) | 1,547 (1,545–1,548) |
| steady p99, ms | **476 (384–505)** | 566 (558–566) | 505 (476–535) |
| randread, IO/s | **1,090 (927–1,257)** | 793 (791–797) | 1,000 (990–1,010) |
| randread p99, ms | **392 (367–451)** | 480 (455–497) | 447 (447–447) |
| boot, MiB/s | 112 (112–112) | 112 (112–112) | 112 (112–112) |
| boot p99, ms | 826 (784–843) | **642 (591–659)** | 822 (583–1,061) |

### Density and provisioning storms

The default sizes need 96 GiB, so on the 50 GiB LUNs this ran with 2, 4,
8 and 16 VMs per node, 512 MiB images and 2 GiB clones. Even two VMs per
node at 300 IO/s each is more than these disks serve, so no filesystem
has a density limit to show here: the table shows how much each served
once the disks were saturated, and at what latency.

| VMs per node (IO/s offered) | cetrafs served / p99 ms | OCFS2 served / p99 ms | GFS2 served / p99 ms |
|---|---|---|---|
| 2 (1,800) | 41.4% / 232 | 38.3% / 275 | 46.5% / 236 |
| 4 (3,600) | 23.0% / 367 | 20.1% / 531 | 29.4% / 363 |
| 8 (7,200) | 15.6% / 541 | 15.1% / 633 | 18.5% / 527 |
| 16 (14,400) | 8.7% / 734 | 7.2% / 893 | 9.9% / 738 |

| median (lowest–highest) | cetrafs | OCFS2 | GFS2 |
|---|---|---|---|
| clone storm, seconds | 374 (370–385) | **365 (324–378)** | 395 (382–408) |
| clone storm, MiB/s | 33.0 (32.0–33.0) | **34.0 (33.0–38.0)** | 31.0 (30.0–32.0) |
| first writes, IO/s | **1,908 (1,600–2,050)** | 633 (548–702) | 1,367 (1,345–1,389) |
| first writes p99, ms | **709 (684–919)** | 10,670 (7,751–11,476) | 1,434 (1,267–1,602) |

OCFS2's first writes into new images reached a 99th percentile of over
10 seconds.

### An earlier run, on kernel 7.0.14

The NAS was measured first on kernel 7.0.14, with cetrafs and GFS2 (OCFS2
hung, below). Between that run and the one above, the nodes moved to
7.3.8 and the network switch's firmware was updated. Every filesystem
filled more slowly afterwards (cetrafs 1,590 to 995 IO/s, GFS2 737 to
563) while reads changed less, and during the later run the switch was
sending the nodes' network ports about 500 pause frames a second, which
points at the network; the two changes were not measured apart. The two
runs are therefore not compared with each other, only each within itself.

| median (lowest–highest) | cetrafs | GFS2 |
|---|---|---|
| create, seconds | **1.71 (1.71–1.75)** | 1.95 (1.95–2.21) |
| install, MiB/s | **118 (109–119)** | 109 (109–110) |
| install p99, ms | 919 (885–2,055) | **768 (726–768)** |
| fill, IO/s | **1,590 (1,441–1,609)** | 737 (703–738) |
| fill p99, ms | **202 (198–246)** | 684 (659–726) |
| fill flush mean, ms | 142 (137–143) | **52.4 (48.4–53.8)** |
| steady, IO/s | 1,983 (1,580–3,005) | **2,192 (2,134–14,855)** |
| steady p99, ms | **401 (321–434)** | 434 (300–451) |
| randread, IO/s | 1,385 (1,208–1,921) | **1,442 (1,374–27,627)** |
| randread p99, ms | **367 (321–375)** | 392 (94.9–405) |
| boot, MiB/s | 111 (111–111) | 111 (111–111) |
| boot p99, ms | 810 (793–810) | **541 (484–566)** |

One GFS2 pass returned 14,855 steady and 27,627 random-read IO/s, far above
anything else on this rig and most likely answered from the NAS's cache;
the median is not affected by it.

### The OCFS2 hangs on the NAS

On kernel 7.0.14 OCFS2 hung in all three runs it was given on this rig,
each time on all three nodes at once, and it never recovered; the mount
could only be released by rebooting the nodes.

- The first run (one pass) completed every phase and hung while deleting
  the twelve images. The nodes were blocked freeing space
  (`ocfs2_evict_inode`, `ocfs2_wipe_inode`, `ocfs2_commit_truncate`) behind
  each other's inode locks and the truncate-log worker.
- The second hung in the install phase of its first pass. Writers were
  blocked reserving space (`ocfs2_reserve_suballoc_bits`,
  `ocfs2_reserve_local_alloc_bits`) waiting on a cluster lock
  (`ocfs2_cluster_lock`), the journal thread waited for those updates
  (`jbd2_journal_wait_updates`), and no I/O was in flight.
- To check whether it reproduces, the nodes were rebooted and OCFS2
  alone was given the same benchmark on a freshly formatted volume. It
  hung again five minutes into its first install phase, with no I/O in
  flight: on every node the workers completing direct writes
  (`ocfs2_dio_end_io_write`) waited for the allocator locks, the writers
  waited reserving space, and the journal waited for both.

**The cause** is a lock-ordering deadlock in OCFS2's space allocator
(CVE-2026-139508). Freeing space could give blocks back to the global
bitmap from inside a running transaction, taking the bitmap's cluster
lock there, while a writer refilling its local allocation held that lock
and waited to start a transaction -- which waited for the first to end.
Through the cluster lock manager the wait spread to every node. Linux
7.3.6 moves that give-back to a worker outside the transaction (commit
107451a4d732). The FC rig already ran 7.3.6, which is why OCFS2 completed
there; on 7.3.8 the NAS runs above completed every pass.

## Reproducing it

The benchmarks never format or mount anything. Create each filesystem,
mount it at the same path on every node, start a fio server on every node,
and drive them from one machine:

```sh
# on every node, each filesystem on its own device
mkfs.cetra /dev/<dev-a>
mount -t cetrafs -o nofilelock /dev/<dev-a> /mnt/vmb-cetrafs
mkfs.ocfs2 -F -N 3 -T vmstore -L bench --cluster-stack=o2cb --cluster-name=<c> /dev/<dev-b>
mount -t ocfs2 -o noatime /dev/<dev-b> /mnt/vmb-ocfs2
mkfs.gfs2 -O -p lock_dlm -t <c>:bench -j 3 /dev/<dev-c>
mount -t gfs2 -o noatime /dev/<dev-c> /mnt/vmb-gfs2
nohup fio --server >/dev/null 2>&1 &

# on the driving machine; hosts.txt lists the nodes, one per line
FS="cetrafs=/mnt/vmb-cetrafs ocfs2=/mnt/vmb-ocfs2 gfs2=/mnt/vmb-gfs2"
(cd bench/vm      && ./run.sh -p 3 -H hosts.txt -g /dev/<dev-a> -o out-vm      $FS)
(cd bench/cluster && ./run.sh -p 3 -H hosts.txt -g /dev/<dev-a> -o out-cluster $FS)
```

(mkfs runs once, from one node.) On the NAS OCFS2 was formatted with
`--nodiscard` and GFS2 with `-K`, so that none of the three spent minutes
discarding the LUN first; each LUN was set write-through on every node, the VM benchmark drained the array's cache
between phases, and the cluster benchmark ran at the smaller sizes:

```sh
echo "write through" > /sys/block/<sdX>/queue/write_cache    # every LUN, every node
export VB_DRAIN_HOSTS="node1 node2 node3"
export VB_DRAIN_DEV_cetrafs=/dev/<dev-a> VB_DRAIN_DEV_ocfs2=/dev/<dev-b> VB_DRAIN_DEV_gfs2=/dev/<dev-c>
(cd bench/vm      && ./run.sh -p 3 -H hosts.txt -g /dev/<dev-a> -B hooks/drain-cache.sh -o out-vm $FS)
(cd bench/cluster && ./run.sh -p 3 -s "2 4 8 16" -S 512m -C 2g -H hosts.txt -g /dev/<dev-a> -o out-cluster $FS)
```

`report.py` in each directory turns the raw fio output into tables like the
ones above. After each rig's runs `fsck.cetra` found the cetrafs volume
clean.
