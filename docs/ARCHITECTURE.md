# cetrafs — Technical Documentation


A clustered, shared-disk filesystem for Linux (positioned as "an alternative to
VMFS"). This document describes the on-disk format as defined in
`include/cetrafs.h`, and the actual state of the userspace tools and kernel
module as of this writing. This file is the format/overview reference;
`CLAUDE.md` in the repo root carries the engineering rules and invariants,
and `docs/` the long-form detail.

## Status at a glance

| Area | State | Notes |
|---|---|---|
| On-disk format (`include/cetrafs.h`) | Functional | `CETRAFS_VERSION` is bumped freely and never migrated; reformat to move between versions. Little-endian on-disk, portable across host byte order (every field `__le*`, guarded by `make endian-check`); tested on little-endian hosts (arm64, amd64) |
| `mkfs.cetra` | Functional | Full geometry, auto-tuned BG/journal sizing, `-z` clamped to the real BG count, `-N`/`-M` bounded by what the format can represent |
| `fsck.cetra` | Functional, repairs a defined subset | Four passes (structural, cluster metadata, content, namespace), plus reachability from the root and a `/lost+found`. `-r` repairs only what has one derivable answer and refuses entirely on anything ambiguous |
| Mount / umount | Functional | Validates the whole region map, not just the checksum; `-o ro` is a real read-only cluster observer; a device with no atomic CAW is refused if any peer is mounted |
| Namespace | Functional | create, mkdir, unlink, rmdir, rename, link, symlink, readdir, `user.*`/`trusted.*`/`security.*` xattrs. Directories grow through the same extent machinery as files |
| File data | Functional | depth-3 extent tree, up to 2^48 blocks (1 EiB) per file; read/write/truncate/fallocate/punch-hole/fsync/mmap/`O_DIRECT`/`SEEK_HOLE`-`DATA`/`FIEMAP` |
| Allocation | Functional | Run-aware placement, per-BG and per-ZG cached free counts kept in sync and reconciled against the bitmaps whenever a node takes ownership of a Zone Group; a block in a peer's ZG is freed by queueing it to that peer, never by touching its bitmap |
| Zone Group ownership | Functional | Claim the minimum needed, one more on demand, release a surplus that has emptied, steal from a stale peer |
| Cross-node exclusion | Functional | Atomic COMPARE AND WRITE only. Per-inode namespace lock, whole-file exclusive open lock, read-presence bitmask, Node Registry rows, ZG ownership and the pending-free queue are all compare-and-swap on a single ≤512-byte record |
| Node liveness | Functional, best-effort | Heartbeat + staleness timeout, judged against the peer's own advertised tick rate; `fence_epoch` is the lease and a fenced node fails every write with `-EIO` until remount. Timeout-based, not consensus — the split-brain caveat below still applies |
| Journal | Functional | Per-**node** physical/redo log for dirent, xattr and extent-tree blocks; write-ahead, consumed within its own operation, replayed at mount, at reclaim, and by a heartbeat sweep |
| Integrity | Functional | CRC32C on every record, on the block tails of dirent, extent (leaf/interior) and xattr blocks (v0x000F), and on every 512-byte sector of the allocation bitmaps (v0x000A), kernel-enforced on read with transient-tear retry; every disk-read address range-checked before it aims an I/O; per-inode generation detects cross-node inode-number reuse |
| Introspection | Functional | `/proc/fs/cetrafs/<device>/{info,properties,cluster,controls}` (`controls` is writable: per-mount defrag switches, bounded cluster timing, and the hand-back discard cap) |
| Sparse-file APIs | Functional | `SEEK_HOLE`/`SEEK_DATA` and `FS_IOC_FIEMAP`, so `cp --sparse=auto`, `tar -S`, `qemu-img convert` and `filefrag` all work on a thin image |
| Discard / `UNMAP` | Functional | An emptied Block Group's data region is discarded as it goes back to the unowned pool (on by default where the device supports discard; `nodiscard` or the `discard` control turns it off), and `fstrim` (`FITRIM`) discards the free runs inside the Block Groups a node owns, each one claimed before its UNMAP and held against every free path, then the pool groups handed back while discard was off (each once: a mark in the descriptor says it is done). With `-o discard` (off by default) runs freed inside a node's own Block Groups are also discarded a moment later, batched, through the same claim. `kmod/discard.c`, `docs/DISCARD-DESIGN.md` |
| Growing a volume | Functional, **online or offline** | `growfs.cetra` extends the Block Group chain into space the device already has. On a host that has the volume mounted it grows it LIVE: it writes the new Block Groups and their table segment past the published end under the volume's repair claim, then hands the new superblock to `CETRAFS_IOC_GROW`, and the kernel re-checks the whole layout before it credits the pool, links the segment and swaps block 0 (`kmod/grow.c`). New Block Groups go to the unowned pool. Every node catches up through `layout_gen` on its heartbeat, or at once when it meets an address past the end it knows; the layout is one object published by pointer (`struct cetrafs_bg_layout`, `kmod/fs.c`). Unmounted, it grows offline as before. Two-node coverage is `ctest/` |
| Not built | — | Multi-extent (spanned-across-LUNs) volumes, VAAI-style offload beyond ATS (no `XCOPY`, no `WRITE SAME`), special files (`mknod`), `O_TMPFILE`, POSIX ACLs |

What is deferred and why -- along with the deployment requirements a
cluster must satisfy -- is documented at cetrafs.com.

## Design decisions (from `cetrafs.h` header)

- Default Block Group (BG) size: 1 GiB (mkfs can override)
- Global inode space: one inode bitmap + one inode table for the whole volume
  (not per-group, unlike ext2/3/4)
- Journals are per-**node**, not per-ZG (the per-ZG layout was multi-writer and
  unsound; changed since)
- Checksummed bitmap sectors (0x000A): the inode bitmap and every per-BG data
  bitmap are 512-byte sectors of 3968 bits, each ending in a 16-byte trailer
  (`cetrafs_bmap_trailer_t`) with that sector's CRC32C and its G-6 CAS stamp.
  A sector is what a device writes atomically and the inode bitmap's CAS unit,
  so the checksum always lands with its bits: a mismatch is damage, never a
  tear. The kernel checks a sector before it uses it, re-reads it from the
  device a few times, then neither allocates from it nor frees into it
  (`bmap_crc_bad` in procfs counts each); `fsck` reports it and `fsck -r`
  rewrites it from the bits it settles on
- Fixed-size directory entries (no variable-length dirent packing), each dirent
  block carrying a `{magic,crc}` tail in its slack
- Extents use an ext4-style tree: header + inline leaves/index, depth 0 to 3
- Cross-node exclusion is atomic COMPARE AND WRITE only; the SCSI Persistent
  Reservation backend was deleted in format v0x000E, along with the
  superblock's `lock_backend` field and the `PR_AWARE` feature. A record that
  is updated by compare-and-swap lives entirely in the first `CETRAFS_HOT_SECTOR`
  (512) bytes of its block, which is the atomic unit (one logical sector).

The Zone Group / Block Group split is the clustering primitive: a ZG is "owned"
by one cluster node at a time (`owner_node_id`) and owns a span of BGs that hold
the actual data. A node claims the ZG(s) it needs, one more on demand, releases
a surplus it has emptied, and steals a stale peer's.

## On-disk layout

All values are block LBAs, block size fixed at 4096 bytes. `Z` = zone group
count, `B` = block group count (both mkfs-time choices), `N` = Node Registry
capacity (`-M`).

```
LBA  0                  Superblock (1 block)
LBA  1 .. 2047          left empty
LBA  2048               Copy of the superblock (8 MiB in; CETRAFS_SB_REPLICA_NR)
LBA  2049 ..            Zone Group table (1 block per ZG)
     ...                Block Group table (1 block per BG)
     ...                Global inode bitmap (inode_bmap_blocks)
     ...                Global inode table (inode_table_blocks, densely packed)
     ...                Node Registry (node_table_blocks, densely packed)
     ...                Per-ZG pending-free queues (pending_free_blocks_per_zg each)
     ...                Per-node journal area (N slices, node_journal_blocks each)
     ...                bg_regions_start → first Block Group region
     ...                BG region 1 .. B  (see below)
```

Every offset above is also stored explicitly in the superblock
(`zg_table_start`, `bg_table_start`, `inode_bmap_start`, `inode_table_start`,
`node_table_start`, `pending_free_start`, `node_journal_start`,
`bg_regions_start`, …), so nothing is hardcoded by position alone — a reader
only needs the superblock to find everything else. Mount validates the whole
map (every region start past block 0, no wrap, inside `total_blocks`, no
overlap, each count fitting its region), not just the superblock checksum.

### Block Group region layout

Each BG is a self-contained region: a header block, its own data bitmap, then
its data blocks. The bitmap is "self-describing" — it also has to account for
the blocks it occupies itself:

```
BG region (length_blocks total)
+--------------------+----------------------+--------------------------+
| header (1 block)   | data bitmap          | data blocks              |
| off 0              | off 1 .. 1+dbm-1     | off 1+dbm .. end         |
+--------------------+----------------------+--------------------------+
```

`dbm` (data-bitmap blocks) solves `L = length_blocks - 1` (header excluded)
against `BMAP_BLOCK_BITS = 8 * 3968 = 31744` bits/block (eight sectors, each
less its trailer):

```
dbm = ceil(L / (BMAP_BLOCK_BITS + 1))
```

Worked example, default 1 GiB BG (`length_blocks = 262144`):

```
L   = 262143
dbm = ceil(262143 / 32769) = 8
off_data_bmap   = 1
off_data_region = 9
data_block_count = 262144 - 9 = 262135   (~1023.96 MiB usable)
```

### Global inode table

Inodes are stored **one record per 4096-byte block**: a
record uses only ~204 of the block, the rest is zero padding. This is
deliberate — it makes a cross-node clobber of a block-mate record structurally
impossible (a cross-node data-loss class that packed records suffered). The
default inode count is 1 per 4 MiB, capped at 65536, so the 4 KiB stride does
not bloat a large device; `-N` overrides. The table grows the way the Block
Group table does: a grow appends a segment -- a header (`cetrafs_seg_hdr_t`,
`CETRAFS_INOSEG_MAGIC`), its bitmap, its records -- linked from the superblock
(`inode_seg_next`) or the previous segment, and inode numbers carry on where
the table ended; `inodes_count` is the total and `inode_first_count` what the
first, mkfs-time segment holds. Every reader resolves an inode through the
segment list (`struct cetrafs_iseg`), never the superblock's fields. The Node Registry packs densely by
contrast (144 bytes/row, many rows per block) — there are far fewer nodes than
inodes.

## On-disk structures

Sizes below are `sizeof()` on a `CETRA_PACKED` (byte-packed) struct — no
compiler-inserted padding. Every multi-byte field is `__le16/__le32/__le64`
and must be accessed through `cetrafs_le*()`/`cetrafs_cpu_to_le*()`; see
**Endianness** below.

### Superblock — `cetrafs_superblock_t` (424 bytes, block 0)

A copy of block 0 lives at the fixed block 2048 (8 MiB in, past what a
partition tool, a label or a stray `dd` at the start of the disk reaches,
and at a place no grow moves). It carries the layout only: its
`fsck_needed_*` fields are always zero, and comparisons ignore those and
the checksum. mkfs writes it before block 0 and growfs after block 0;
the kernel never writes it and never mounts from it. A mount whose block
0 does not verify is refused with a message naming the copy; a mount
whose copy is missing or describes another layout goes ahead, warns, and
says so in `info` (`sb_copy: ok|stale|bad`). `fsck.cetra` checks the
volume through the copy when block 0 is damaged, and `-r` restores block
0 from it -- or rewrites a copy that is stale or damaged.

| Field | Type | Meaning |
|---|---|---|
| magic | `__le32` | `0xC4553770` |
| version | `__le16` | `CETRAFS_VERSION` — currently `0x000A`; bumped freely, never migrated. `CETRAFS_VERSION_MIN` equals `CETRAFS_VERSION` as of 0.9.2: the 0x0008..0x0009 compatibility window that let a 0.8.x volume be grown in place is closed, and only the current format mounts. `growfs` stamps `CETRAFS_VERSION` on any grown volume |
| sb_bytes | `__le16` | `sizeof(superblock)`, sanity check |
| block_size | `__le32` | fixed 4096 |
| total_blocks | `__le64` | device size in blocks |
| zone_group_count / block_group_count | `__le32` | Z / B |
| zg_table_start / bg_table_start | `__le64` | LBAs of the two descriptor tables |
| inode_bmap_start / inode_bmap_blocks | `__le64` | global inode bitmap |
| inode_table_start / inode_table_blocks | `__le64` | global inode table |
| bg_regions_start | `__le64` | LBA of first BG region |
| root_ino | `__le64` | inode # of `/` (always 1 today) |
| inode_size / inodes_count | `__le32` | on-disk inode size, total inode slots |
| inode_seg_next / inode_first_count | `__le64` / `__le32` | inode table chain head; inodes in the first segment (both 0: never grown) |
| zg_seg_next / zg_first_count | `__le64` / `__le32` | Zone Group table chain head; Zone Groups in the first table, also the shard count (both 0: never grown). Room only: no build appends one yet, and the mount and fsck refuse a volume that has one |
| bg_size_blocks | `__le64` | target BG span |
| cluster_id | `__le32` | reserved: mkfs writes 0, nothing reads it (membership is the Node Registry) |
| node_table_start / node_table_blocks | `__le64` | Node Registry LBA + block count |
| node_table_count | `__le32` | Node Registry capacity (mkfs `-M`, default 64, ≤ `CETRAFS_MAX_READER_NODES`) |
| node_entry_size | `__le32` | `sizeof(cetrafs_node_entry_t)` on-disk |
| pending_free_start | `__le64` | LBA of the per-ZG pending-free queue region |
| pending_free_blocks_per_zg | `__le32` | queue blocks per ZG (`CETRAFS_PENDING_FREE_BLOCKS_PER_ZG`) |
| node_journal_start | `__le64` | LBA of the per-node journal area |
| node_journal_blocks | `__le32` | blocks per node (flag block + slots): 0 (no journal) or 17 (8 slots) up to 4 Mi blocks; the mount, fsck and growfs refuse anything else |
| layout_gen | `__le64` | layout generation counter: incremented by every grow. Mounted nodes compare it on each heartbeat and rebuild their in-core layout when it moves; a live grow requires every registered node to advertise `CETRAFS_NODE_CAP_LIVE_GROW` |
| features_compat/incompat/ro_compat | `__le64` | feature bitmasks |
| checksum | `__le64` | CRC32C over the struct with this field zeroed (low 32 bits used) |
| uuid[16] | `u8[]` | filesystem UUID |
| fsck_needed_since, fsck_needed_node | `__le64`, `__le32` | the lasting "needs fsck" mark (0x000A): when, and by which registry row, damaged metadata was first found at runtime; 0 = none. Set once by compare-and-write from the finding node's heartbeat, cleared by `fsck -r` after a clean pass. Status, not layout: the checks that block 0 still describes the mounted volume (grow, mount, refresh) compare around it, and a grow keeps it |
| data_align_blocks | `__le32` | data alignment in blocks (0x000A, `mkfs -A`, default 256 = 1 MiB): every Block Group starts on a multiple of it and its data region on the next multiple past its header and bitmap, so data and an emptied group's UNMAP line up with the array's allocation unit or stripe. A power of two up to 64 MiB that divides `bg_size_blocks` (`cetrafs_data_align_ok()`, checked by the mount, `fsck` and `growfs`); 1 is none. Fixed for the volume's life; a grow places its new groups by it |
| sparse_unit_blocks | `__le32` | the volume's sparse unit: what a first write into a hole allocates and zeroes (16 = 64 KiB, 128 = 512 KiB, 0 = auto from each node's device). The former `data_align_pad`, zero on every existing volume, so no format change. Set by `mkfs -U`, or by a mount/remount with `sparse_unit=` while no other node is live; status, not layout (`cetrafs_sb_copy_status()`). Each node reads it at mount |
| cas_stamp | `__le64` | the compare-and-write stamp of sector 0 (`CETRAFS_FEAT_INCOMPAT_CAS_STAMP`); CAS bookkeeping, not layout |
| label[32] | `u8[]` | the volume label (`mkfs -L`, `label.cetra`): up to 32 bytes of UTF-8, zero-padded, no NUL when full; all zero = none. At offset 344. Taken from the zero-filled reserved area, so no format change: a volume formatted before it reads as unlabelled. Part of the layout (block 0 and its copy carry the same one); changed only offline, under the repair claim. udev links it as `/dev/disk/by-label/<label>` through `cetrafs_id` |
| reserved[48] | `u8[]` | zero; room for fields that need no format change |

### Zone Group Descriptor — `cetrafs_zone_group_t` (1 block per ZG)

Split into a **hot sector** (the first `CETRAFS_HOT_SECTOR` = 512 bytes, the
atomic compare-and-swap unit — ownership and the free-count aggregate live
here) and a **cold** remainder (mkfs-time-fixed and historical fields), each with its own
checksum.

| Field | Section | Meaning |
|---|---|---|
| zg_id | hot | 0..Z-1 (also validates the sector) |
| owner_node_id | hot | Node Registry row index of the owner, or `CETRAFS_NODE_ID_NONE` (`0xFFFF`) if unclaimed. Claimed/released/stolen by CAS at runtime |
| free_data_blocks | hot | cached aggregate of its member BGs' free counts; kept in sync by the owner and reconciled from the bitmaps whenever ownership arrives |
| hb_seq | hot | heartbeat seq from the owner |
| hot_checksum | hot | CRC32C over `[0, HOT_SECTOR)` with this field zeroed |
| pool_free_blocks | hot | capacity (free blocks) of unowned Block Groups sharded to this ZG (shard key: `bg_id % zg_first_count`, the same mapping `mkfs` uses for initial assignment; it never moves when Zone Groups are added). Maintained by CAS at claim (debit) and release (credit), both ordered so a crash between the two records understates free space. `fsck` cross-checks each shard against the actual unowned members. Placed after `hot_checksum` so pre-0x0009 volumes read it as zero (correct: every BG starts owned) |
| pool_grow_gen, pool_grow_id, pool_grow_credit | hot | the live grow whose credit `pool_free_blocks` holds: the `layout_gen` it would publish (0: none), its random id, and what it added. A grow credits before it publishes the superblock; a marker above the published `layout_gen` with no growfs claim held is a grow that died in between, and is taken back by id -- by the next grow, the grow's own failure path and every mount. `fsck -r` clears it with its recount |
| first_bg_id, bg_count | cold | **UNUSED** (v0x0009+). Block Group ownership is now stored in each BG's `owner_zg` field, not in the ZG's span — this lets a grow add Block Groups without touching any existing ZG record |
| cold_checksum | cold | CRC32C over the cold region with this field zeroed |

> **Note:** `mkfs.cetra` distributes BGs across ZGs ROUND-ROBIN (BG `b`
> belongs to ZG `b % Z`), not as contiguous spans: each BG names its own
> owner, so membership needs no contiguity, and interleaving spreads
> capacity across every ZG instead of giving each one a single run at
> one end of the device. Since v0x0009,
> BG ownership is carried by each Block Group itself (`cetrafs_block_group_t.owner_zg`),
> which also enables a node to hand back empty Block Groups and lets a grow add new ones
> without mutating existing ZG records. `owner_node_id` is left at `CETRAFS_NODE_ID_NONE` at
> mkfs time; a real node claims it at runtime. Journals are per-node (below).

### Node Registry — `cetrafs_node_entry_t` (144 bytes/entry, global table)

Packed densely (many rows per block). Maps a node's stable 128-bit machine UUID
to a compact row index — *that index*, not the UUID, is what `owner_node_id`
and the inode lock fields store elsewhere.

| Field | Meaning |
|---|---|
| node_uuid[16] | the node's stable machine UUID (`uuid.c`), raw 128-bit |
| state | `CETRAFS_NODE_STATE_FREE` (0), `_REGISTERED` (1), or `_REPAIR` (2) — an offline repairer (`fsck -r`, `growfs`) holding the volume. `fill_super()` refuses to mount while such a row is still being refreshed; it is a lease, so a repairer that dies releases the volume after the usual staleness window |
| hb_seq | heartbeat sequence, bumped every heartbeat tick while mounted |
| last_seen | unix seconds of the last heartbeat write; informational only (liveness is judged by watching hb_seq, never by a timestamp) |
| label[32] | informational hostname, NUL-terminated; not used for identity |
| checksum | CRC32C over the row with this field zeroed |
| fence_epoch | the node's lease: bumped by whoever reclaims this row's claims; the owner self-fences when it changes |
| fenced_by, fence_reason, fenced_at | who last fenced this row (its registry row index, or `CETRAFS_NODE_ID_NONE` if the fencer had no row), why (`CETRAFS_FENCE_RECLAIM`, or `CETRAFS_FENCE_NOCAW_MOUNT` for the no-CAW mount watch; `NONE` = never fenced), and when (unix seconds). Stamped in the same compare-and-write that bumps `fence_epoch`, so the victim's log can name the fencer (format 0x000A) |
| hb_interval_secs | this node's own tick rate, so a peer judges staleness against the rate the node actually beats at, not the observer's setting |
| departure | why a REGISTERED row is not beating (0x000A): `NONE` (mounted, or crashed with no verdict yet -- observers watch hb_seq), `CLEAN` (the node unmounted and said so: peers reclaim at once, and it re-attaches with nothing to sweep), `DEAD` (a peer watched it stop and recorded the verdict while fencing it -- the no-CAW mount gate: nobody watches it again, and when it comes back it re-attaches as after a crash, with no twin watch, and sweeps its old claims). Registration and re-attach set `NONE`. These used to share one sentinel, `last_seen == 0`, and a node declared dead came back as if it had left cleanly (L3) |
| incarnation | random, nonzero, drawn afresh at every registration and re-attach (0x000A): which mount of the node the row is now. Every claim the node stamps carries it beside the row number |
| stale_secs | this node's own stale window (how long it waits for a silent peer), re-written every beat since it is a runtime control. The tools (`mkfs`, `fsck`, `growfs`) watch a live-looking row for the longest window any live row advertises, floored at four of its beats; a value outside 15..240 counts as 240 (format 0x000A) |
| caps | `__le32` bitmask of node capabilities (e.g., `CETRAFS_NODE_CAP_LIVE_GROW`), set by the node at registration. Gates features that require understanding new on-disk structures or sematics; a 0.8.x node without the bit cannot mount during a live grow |
| frees_inflight, frees_seq | set (and the seq bumped) before a publish that drops blocks the node then frees -- truncate, punch, a defrag step, xattr removal -- and cleared by its heartbeat once none is left; any node's scrub skips its cycle while a live row is set or a seq moved during it, since the dropped blocks are named by nothing until freed |

`CETRAFS_NODE_ID_NONE` (`0xFFFF`) is the "no node" sentinel, capping real
registrations at 0xFFFE rows — but the read-presence bitmask (below) caps a
cluster at `CETRAFS_MAX_READER_NODES` (64), which `mkfs -M` enforces. `mkfs`
creates the table all-zero (every row `FREE`); `fsck` validates each non-`FREE`
row's state and checksum.

At mount (`kmod/node.c`'s `cetrafs_node_register()`, from `fs.c`'s
`fill_super()`), the module parses its own UUID and scans the table: a row
already carrying that UUID is re-attached (`hb_seq`/`last_seen` refreshed).
A row not left `CLEAN` is first watched for one stale window, so a second
machine with the same UUID (a cloned VM) that is still beating in it is
refused rather than merged into it; a row recorded `DEAD` is not watched,
since whoever recorded it moved its fence lease and a machine still holding
it fences at its next renewal. Otherwise the first `FREE` row is claimed by one CAS (the mutator runs only on
a `FREE` row), and a lost race is retried on the next row. With no `FREE`
row left, a row whose machine departed `CLEAN` is taken over as it is, and
failing that a row recorded `DEAD`: the new machine writes its UUID into it
by the same CAS a re-attach uses, bound to the row as it was judged, and
becomes that row's next incarnation. What a dead row leaves (its journal
area, its claims, its Zone Groups) is keyed by the row, not the machine,
so the mount then recovers it exactly as an unclean re-attach does; the
departed machine, if it ever runs again, finds a row that is not its own,
its renewal refuses, and it fences. `kmod/heartbeat.c`'s periodic tick renews the row and
checks the fence epoch; `cetrafs_node_is_stale()` is the single place that
decides whether *another* node's row still counts as a live claim.

### Per-node journal — `cetrafs_node_journal_hdr_t` (flag block) + `cetrafs_journal_header_t` (per slot)

Each Node Registry row owns a private journal slice at
`node_journal_start + node_id * node_journal_blocks`: one
`cetrafs_node_journal_hdr_t` flag block (its `state` is CLEAN/DIRTY -- any
other value is damage and reads DIRTY, and a magic neither zero nor the
format's is refused, never read as CLEAN --, and
`replay_owner` is CAS-claimed so exactly one node replays a dead peer's area,
and `replay_incarnation` names the claimant's incarnation: a stale replayer's
claim is taken only while it is the incarnation judged; `park_seq` counts the
parks -- every transition to CLEAN, and a fence finding the area CLEAN -- and
every entry carries the park_seq of its session, so replay discards an entry
from before the last park and the owner's DIRTY flip, a compare-and-write on
its session's park_seq, cannot land on an area a peer has parked).
Every entry also names its owner -- the inode whose dirent, extent-tree or
xattr block the target is, with its generation -- and replay redoes a target
only while that inode still references it, then advances the owner's
`dirent_seq` / `file_seq` so a peer caching the block reads it again
followed by 2-block slots. Because a node only ever logs to its own slice, each
area is single-writer by construction.

A slot is a `cetrafs_journal_header_t` (a full block) followed by one payload
block holding the literal post-image of `target_lba`:

| Field | Meaning |
|---|---|
| magic | `CETRAFS_JOURNAL_MAGIC`; anything else = no valid entry |
| txn_id | monotonic per-node-session sequence; replay applies in this order |
| target_lba | the block this entry's payload is the full post-image of |
| payload_checksum | CRC32C of the payload block that follows |
| header_checksum | CRC32C over this header with this field zeroed |

**Write-ahead:** `cetrafs_journal_write_block()` (used by `dir.c`/`xattr.c`/`file.c`)
takes the target buffer *locked and not-yet-dirty*, writes+syncs the payload,
then writes+syncs this header as the commit marker, then lets the real in-place
write proceed and immediately **consumes** the entry (zeroes the header). A
held-back tree batch is the exception: its entries are retired only after the
next batch's first flush, so a surviving entry may belong to a batch that
completed. Replay does not need to tell the two apart -- it judges every entry
against the target, as below.

**Replay verifies before it redoes.** `prev_checksum` records what the target
held *before* the modification, and an entry is applied only while the target
still reads that way; if it holds the payload already the entry is skipped, and
if it holds neither, somebody has rewritten the block since and replay **refuses**
it loudly (`journal_replay_refused` in procfs). `F_FRESH` marks entries whose
target was a newly allocated block — nothing referenced it at crash time, so
there is nothing to repair and replay skips them outright. This used to be an
unconditional redo, justified by "the writer crashed while still holding that
operation's lock, so nobody else can have touched the target" — which is false
under `nofilelock`, where extent leaves have no cross-node lock at all, and cost
a corrupted VM image after an HA failover. Replay runs
at ownership boundaries only: a node's own area at mount, a stale peer's area at
the moment its ZG/lock is reclaimed, plus a heartbeat sweep for crashed nodes
nothing else touched. Only BG-data-region content is journaled (dirent, xattr,
extent leaf/interior blocks); the global tables are not.

### Pending-free queue — `cetrafs_pending_free_t` (32 bytes/entry)

A fixed-slot array per ZG (at `pending_free_start`), 16 slots per 512-byte
sector (the CAS unit), of which the last is the sector's trailer
(`cetrafs_pf_trailer_t`): never an entry, its `lba` always 0, its stamp
the sector's G-6 CAS stamp. Every walk over the slots skips it
(`cetrafs_pf_slot_is_entry()`), so the stamp is neither read as an entry
nor cleared as garbage. When a node frees a block
that lives in **another** node's ZG, it does not touch that ZG's bitmap; it
appends a `{lba, count, magic, free_gen}` entry (one per extent) by CAS, and the owner
drains it at mount, on every heartbeat tick, after an on-demand claim and, rate
limited, from the allocation path. Append and drain are both lock-free
compare-and-swap. A drain CONSUMES entries (zeroes them by CAS) before it
applies them, and applying is NOT idempotent: by a second apply the block may
belong to a new file. So a free queued twice must never be applied by two
drains: a drain that finds any entry reads the whole queue (one batched read),
consumes every entry each swap finds, applies a range once however many copies
it consumed, and holds back a range while any copy of it is still queued (a
region it could not consume) -- the held blocks stay allocated, so the copy
that completes the free later frees nothing anyone was given. `free_gen` is
the Block Group's free generation as the appender read it: the owner's scrub
raises the group's before it reclaims a leak there, and the drain applies an
entry only while the two are equal -- so an append whose outcome its node
never learned, landing after that reclaim, is dropped rather than freeing a
block the allocator has given out again.

### Block Group Descriptor — `cetrafs_block_group_t` (1 block per BG, in the BG table)

| Field | Meaning |
|---|---|
| bg_id | global BG id |
| owner_zg | owning ZG, per the span `mkfs` assigned it |
| start_block, length_blocks | absolute LBA + span of the BG region |
| off_data_bmap/off_data_region | intra-BG offsets, relative to `start_block` (the header is block 0); `cetrafs_calc_bg_layout()` of the length and the data alignment |
| data_block_count, free_data_blocks | usable blocks, cached free count — deltas accrue in the owner's memory on every data-block alloc/free (also rolled up into the owning ZG's aggregate) and are applied by one epoch-guarded compare-and-swap per dirty BG at the durability boundaries |
| checksum | `__le64` CRC32C, computed by `mkfs`, verified by `fsck` and by the kernel's `cetrafs_read_bg_geom()` |
| flags | `CETRAFS_BG_FLAG_DISCARDED` (in the pool, already discarded); `CETRAFS_BG_FLAG_DISCARD_PENDING` (its hand-back discard has an unknown outcome: allocated from by nobody until a later discard's outcome is known; see `docs/DISCARD-DESIGN.md`) |
| free_gen | the free generation: raised by the owner's scrub (and `fsck -r`) before it reclaims a leak here; pending-free entries carry the value they were appended under and are applied only while it is current |
| reconcile_seq | v0x0004: the count's ownership EPOCH — advanced by every reconcile (a Zone Group ownership transfer rewriting the count from the bitmap truth), so a previous owner's late delta-apply detects the rewrite and drops instead of double counting, even when the recomputed count is byte-identical to what it expects |

### BG Header — `cetrafs_bg_header_t` (first block of each BG region)

The group's geometry and nothing else: `bg_id`, `off_data_bmap`,
`off_data_region`, `length_blocks`, `data_block_count`, `checksum` (`__le64`
CRC32C). Written once by `mkfs` or `growfs`, never again; it is what `fsck -r`
rebuilds a lost descriptor from and what a live grow checks reached the device.
Ownership is the descriptor's alone (0x000A removed a never-updated `owner_zg`
copy, and the unused `flags` and `gen`, from here, and the always-zero
`off_bg_header` from the descriptor).

### Inode — `cetrafs_inode_t` (204 bytes, one record per block)

| Field | Meaning |
|---|---|
| ino | global inode number |
| mode, uid, gid, nlink | standard stat fields |
| size, blocks | bytes / 512B sectors |
| atime, mtime, ctime, crtime | signed nanoseconds since the epoch (crtime: birth, written once at create) |
| flags | `CETRAFS_INODE_*` (EXTENTS always set; XATTR set when an xattr block exists; SNAPSHOT/COMPRESSED reserved; COUNT_UNVERIFIED set when a recount owed after a stopped namespace operation failed -- the next acquirer recounts and clears it; ZERO_SCAN set when a TRIM was zeroed in place under a peer, ZERO_SCANNING while a pass gives the zero units back (kmod/zscan.c), both by CAS of the namespace sector) |
| eh + et (union) | embedded extent-tree root: a header plus 4 inline leaf extents (depth 0) or 4 inline index entries (depth 1/2). `kmod/file.c`'s extent machinery walks all depths; see "Extents" |
| xattr_block | external xattr block, or 0. Lazily allocated by `kmod/xattr.c` on the first set; freed and reset to 0 when the last entry is removed. One block, no chaining |
| lock_owner_node, lock_mode | whole-file cross-node exclusive open lock (`kmod/lock.c`): `lock_owner_node` is a Node Registry row index (`CETRAFS_NODE_ID_NONE` while unlocked), `lock_mode` is `_NONE`/`_EXCLUSIVE`, or `_RELOCATING`/`_YIELD` for a lock held only by a background move, which a peer may ask back (`docs/LOCKING.md`). A write-open claims it; any open from a *live* different node while locked gets `-ETXTBSY`; a stale holder's lock is reclaimed. Whole-file (VMFS-style), not POSIX byte-range. Reclaim keys off the owner's Node Registry row, so a long-held write-open never ages out on its own |
| ns_lock_owner | per-inode namespace lock (`kmod/nslock.c`): a *held* cross-node mutex scoping one namespace operation to the record(s) it mutates, CAS'd on the inode's own hot sector. `CETRAFS_NODE_ID_NONE` when unlocked (note: `0xFFFF`, not 0 — every creation site sets it explicitly) |
| ns_lock_incarnation | the holder's incarnation behind `ns_lock_owner`, 0 while unlocked (0x000A). A dead holder's namespace lock is broken only while it still carries the incarnation judged (F10) |
| read_open_nodes | presence bitmask (bit N = Node Registry row N has it open for read); set by CAS on a node's first read-open, cleared on its last. Lets unlink/rename refuse to destroy a file a live peer is still reading (`-ETXTBSY`). Caps the cluster at `CETRAFS_MAX_READER_NODES` |
| lock_owner_incarnation, read_open_incarnation[64] | the incarnation (the holder row's `incarnation`) behind the file lock and behind each set presence bit, 0 where there is no claim (0x000A). A reclaim takes a dead holder's claim only while it still carries the incarnation it judged: one the node took again after re-attaching carries a new one and is left alone, and nothing is given back afterwards (F10). The own-claim sweeps clear only an earlier incarnation's claims |
| suspended_writer_nodes | which `read_open_nodes` bits are a WRITER that suspended its automatic lock for a handoff (`flock(LOCK_UN)` on a default mount) rather than a reader; always a subset of `read_open_nodes`. Lets the handoff's destination claim the lock past the source while a real reader still keeps a writer out (docs/internal/BASICS.md). Carved from the sector's zero padding: an older record reads "none" |
| write_open_nodes | which `read_open_nodes` bits hold the file open FOR WRITE under `nofilelock` (0x000A): set with or after the presence bit on a node's first write-open, cleared once its last writer's close has published, or with the presence bit; always a subset of `read_open_nodes`. Journal replay keeps a dead node's entry back only for such a writer (or a suspended writer, or a lock holder) -- a reader cannot write the block the redo targets |
| dirent_seq | directories only: bumped by every dirent-block mutation, so a reader can tell cheaply that nothing changed and reuse its cached blocks |
| xattr_seq | a stamp written by every publish that changes `xattr_block` (a new block, or the last xattr removed); a lockless xattr reader keeps its copy of the block only if the stamp did not move under it, since a block number can be freed and taken again by the same file (0x000A) |
| generation | stamped once at allocation, preserved by every rewrite; detects cross-node inode-number reuse (a cached object of the wrong incarnation is unhashed and re-instantiated) |
| inode_checksum | `__le64` CRC32C; computed/verified by the kernel on every inode on every read/write (and by `mkfs`/`fsck` for the root) |

### Extents (format v2)

```
cetrafs_extent_hdr_t   (12 bytes: magic, entries, max, depth, generation)
cetrafs_extent_t       (16 bytes: 48-bit logical block [ee_block + ee_block_hi], 31-bit length [+uninit bit], phys hi/lo)
cetrafs_extent_idx_t   (16 bytes: the child's range as a 48-bit lo [ei_block + ei_block_hi] and a 32-bit span
                        [0: unknown, also a child wider than 2^32 blocks], leaf/interior phys hi/lo)
```

One extent spans up to 2^31 blocks (8 TiB), so a contiguous multi-TB image is a
handful of extents. The tree is up to **depth 3**: inode root (4 inline slots)
→ interior index blocks → interior index blocks → leaf blocks → extents,
4 × 254³ ≈ 65.5M extents (v0x000A; depth 2 held ~258k, which scattered 4 KiB
first writes exhausted at about 1 GiB of file). Logical blocks are 48-bit: a
file addresses 2^48 blocks (1 EiB). Every logical block is carried in 64 bits; the root
slots' ranges are never maintained (always unknown), only interior entries'. Arrays are **append-only and unordered** at every depth — a
new block always has the highest offset, so growth is a single-block edit with
no sorted-insert/split/rebalance; readers (fiemap, SEEK, truncate/punch)
flatten and tolerate the unordered order. Leaf and interior blocks carry a
`cetrafs_blk_tail_t` `{magic,crc}` tail (v0x000F). Directories use the same
machinery and grow the same way. `mkfs` writes only the trivial case (root as one
depth-0 extent); everything deeper is kernel-built, and `fsck` walks all depths.

### Directory entry — `cetrafs_dirent_t` (266 bytes, fixed size)

`inode (u64) + name_len (u16) + file_type (u8) + name[255]`. 15 entries fit per
4096-byte block, which also carries a `cetrafs_dirent_tail_t` `{magic,crc}` tail
in its slack. A lock-free reader that catches a peer's in-flight 4 KiB
write torn retries on the tail mismatch rather than mis-parsing.

### XAttr entry — `cetrafs_xattr_entry_t` (322 bytes)

`key[64] + value_len (u16) + value[256]`. The `xattr_block` is a dense array of
these (≈ 12 at 4096 bytes, with a `cetrafs_blk_tail_t` tail), an empty
`key[0]=='\0'` marking a free slot. `key` holds the full namespaced name.
`kmod/xattr.c` implements `user.*`, `trusted.*` (listed only to `CAP_SYS_ADMIN`)
and `security.*` (so SELinux labelling and overlayfs-as-lower work);
`security_inode_init_security()` stamps a new inode's label at creation. No
POSIX ACLs. `mkfs`/`fsck` do not create or walk this block.

## Checksums

CRC32C (Castagnoli), computed as `~crc32c(~0, buf)` over the region with its own
`checksum` field zeroed first (userspace: `userspace/crc32c.h`; kernel:
`linux/crc32c.h`, same init/final XOR convention so the two sides agree). The
CRC result is stored `cpu_to_le64(crc)`, so a volume written by a little-endian
node verifies identically on a big-endian one.

The kernel verifies checksums on read for: the superblock (at mount), Zone Group
descriptors (hot and cold), Block Group descriptors, Node Registry rows, every
inode, and the dirent / extent-leaf-or-interior / xattr block tails. All of
these are forced-fresh on the paths where staleness would matter, and a
transient mismatch (a peer's in-flight write seen torn) is retried a few times
with backoff before being declared real corruption.

## Feature flags

| Flag | Bit | Set by mkfs | Enforced |
|---|---|---|---|
| `INCOMPAT_EXTENTS` | 0 | yes | accepted at mount |
| `INCOMPAT_GLOBAL_ITBL` | 1 | yes | accepted at mount |
| `INCOMPAT_BIT2_UNUSED` | 2 | no | was `PR_AWARE`, removed with SCSI PR (v0x000E) |
| `INCOMPAT_NODE_REGISTRY` | 3 | yes | accepted at mount; gates the `node_table_*` SB fields |
| `INCOMPAT_CAS_STAMP` | 4 | yes | required at mount. G-6: every CAS sector carries a stamp (`cas_stamp`, `ns_cas_stamp`, the inode file sector's `CETRAFS_INODE_FD_STAMP_OFF`, the bitmap and pending-free trailers) that every swap moves to a value no swap wrote before -- low 32 bits the swaps taken, high 32 the swap's own token (8 bits of writer, 24 of that writer's count) -- inside the structure's checksum. A timed-out swap is judged by it. mkfs sets the bit; the kernel refuses a volume without it |
| `INCOMPAT_ZG_CHAIN` | 5 | no | reserved (A-13): the Zone Group table carries appended segments (`zg_seg_next`, `zg_first_count`); no build appends one yet, and the mount, fsck and growfs refuse a volume that has one, by the bit or by the fields |

What this build understands is one definition per class in `cetrafs.h`
(`CETRAFS_FEAT_INCOMPAT_SUPP`, `_RO_COMPAT_SUPP`, `_COMPAT_SUPP`), checked by
the module, `fsck`, `growfs` and `mkfs` alike. A later format change is a new
bit, not a version bump, wherever an older build can be told what to do:

| Class | Unknown to this build: mount | `fsck` | `fsck -r`, `growfs`, live grow |
|---|---|---|---|
| INCOMPAT | refused, read-only too | refused (1) | refused |
| RO_COMPAT | read-only only | warns, checks | refused, nothing written (`fsck -r` exits 3) |
| COMPAT | ignored | warns, checks | refused, nothing written (`fsck -r` exits 3) |

A tool that rewrites the volume refuses even a compatible unknown bit: a
structure it cannot see reads to it as space nobody uses. The same is true of
an older module's own scrub, which a COMPAT bit does not stop: a COMPAT
structure must keep its blocks set in the data bitmaps and reachable by the
scrub's reference set, or that scrub reclaims them as leaked. A structure that
cannot is RO_COMPAT. The feature bits are
read only from a superblock that passed its checksum.

## Tools

Each tool has a section-8 man page beside its source (`userspace/<tool>.8`,
installed by `cetrafs-tools`), which is the reference for its options and
exit statuses. The two below are described here for what they do to the
format; `growfs.cetra` is under "Growing a volume" above, `defrag.cetra`
moves one file's blocks into a contiguous run on a mounted volume, and
`caw-probe.cetra` reports whether a device offers atomic COMPARE AND WRITE,
and `label.cetra` shows or (offline) changes the volume label.
`resnap.cetra` lists the volumes a host sees by UUID, marking devices
that share one (array snapshots, clones and replicas of one volume), and
resignatures an unused copy offline: under the repair claim, and only
after the live-peer probe has found nobody beating in it, it records
every registered row as a peer that watched it stop would (departure
DEAD, fence epoch moved), then writes a new UUID and the label
`snap-<8 hex of the old UUID>-<old label>` into block 0 and its copy.
`--force` skips the probe, and the stale window it takes, for a script
that already knows the device is an unused copy. Nothing is replayed by
the tool: the first mount reclaims the dead rows -- journals, Zone Groups,
pending frees -- as after a crash, with no stale-window wait, and a host
that had the original mounted re-attaches to its own row, recorded dead,
at once.

libblkid has no cetrafs probe, so udev's own rules leave a cetrafs volume
unnamed. `cetrafs-tools` ships `61-cetrafs.rules` and its helper
`/usr/lib/udev/cetrafs_id`, which reads block 0 (magic, size and CRC32C
must all verify) and reports `ID_FS_TYPE=cetrafs`, the UUID and the label
the way libblkid would: `/dev/disk/by-uuid/<uuid>` and
`/dev/disk/by-label/<label>` then exist on every node, `lsblk -f` shows the
volume, and `mount UUID=`/`LABEL=` work. The rule runs after the multipath
rules, so a multipath member path (`mpath_member`) is never linked, only
the multipath device; a suspended device-mapper device is not read.
`blkid` and `wipefs` themselves still do not know cetrafs.

udev applies a rule at a device's next event, so three places send one,
each to its own devices and never a host-wide `udevadm trigger` (that
re-runs multipath and LVM on every disk of a running hypervisor): the
package's postinst, to every device `cetrafs_id` recognises (skipping
multipath member paths and suspended device-mapper devices, 5 s per
read), so existing volumes are linked at install with no reboot; and
`mkfs.cetra`, `label.cetra` and `resnap.cetra`, to the device they wrote, on the host
they ran on. Other nodes relink a relabelled volume at their own next
event for it.

### `mkfs.cetra <blockdev> [-z ZGs] [-b BG_MiB] [-N inodes] [-J MiB] [-M nodes] [-A KiB] [-U 64|512|auto] [-s size] [-L label] [--discard] [-n] [-f]`

- `-z`: zone groups, 1..255, default 16 (clamped down to the real BG count)
- `-b`: BG size in MiB, min 512, default 1024 (auto-shrunk to 512 when omitted on a small device — see below)
- `-N`: total inodes, default 1 per 4 MiB capped at 65536, bounded by what the superblock's `__le32` can hold
- `-J`: per-**node** journal size in MiB, default 2, 0 disables (capped so the total across all `-M` node slots stays ~5% of the device; an auto-sized journal that would fall under 8 slots is formatted as no journal, and mkfs says so)
  A volume with no journal has no redo for a crash in the middle of a
  batched tree edit: after a crash a file's recorded block count can be short
  of its extents. That is expected there, not a fault in the journal, and
  `fsck.cetra -r` repairs it from the extents, as it repairs a torn leaf.
  A journaled volume replays and recounts every file it holds an entry for;
  a crash after one file's batch had its entries retired by another file's
  batch, and before the first file's record was published, leaves the same
  short count, repaired the same way.
- `-M`: Node Registry capacity (max cluster nodes), default 64, ≤ `CETRAFS_MAX_READER_NODES` (the read-presence mask width)
- `-A`: data alignment in KiB, a power of two from 4 to 65536 dividing the BG size, default 1024: the first Block Group starts on it (so every one does) and each data region on the next multiple past its header and bitmap. Set it to the array's UNMAP granularity or stripe; 4 is no alignment. Costs up to one alignment unit per group (1 MiB of 1 GiB by default)
- `-U`: the volume's sparse unit, what a first write into a hole allocates and zeroes: 64 (KiB, for spinning disks), 512 (flash), or auto (the default: each node chooses from whether its device says it is rotational). Stored in the superblock's `sparse_unit_blocks`; a mount's `sparse_unit=` overrides or changes it later
- `-s`: format only this much of the device (K/M/G/T suffix, a bare number is MiB), leaving the rest for a later grow
- `--discard`: off by default. Before writing anything, discard the formatted range (BLKDISCARD, in 1 GiB steps with progress) so thin-provisioned storage and SSDs get back what the old contents held. It runs after the check that no node has the volume mounted and after block 0 is cleared, and leaves block 0 out, so a stop can never bring back an old superblock; every structure is written explicitly afterwards, so nothing depends on what a discarded block reads back as. A device without discard is formatted without it
- `-n`: dry-run (compute & print layout only)
- `-f`: force (overwrite even if the device looks non-empty)

Solves `B` from the remaining space after fixed metadata (SB + ZG table + inode
bitmap/table + Node Registry + pending-free queues + journals), lays out and
zero-initializes every structure, writes SB/ZG/BG-descriptor/BG-header
checksums, creates the root directory block and inode (with its tail/checksum),
distributes BGs across ZGs, and prints a summary. `-z` is clamped to `B` in a
bounded two-pass solve; exit code is 0 on success, 2 on usage error.

**Auto-tuning (when `-b`/`-J` are omitted):** there is no fractional trailing
BG, so a device whose size isn't a clean multiple of the BG size loses its tail
to rounding — on a small device the flat 1024 MiB default can waste a large
fraction. `cetrafs_solve_bg_count()` falls back 1024 → 512 MiB when 1024 would
waste > ~10%; the journal default caps the *total* reservation at ~5% of the
device. Both are no-ops on normal/large devices and bypassed by passing `-b`/`-J`.

### `fsck.cetra [-r] [--discard-journal row] <blockdev>`, `fsck.cetra --live <blockdev>`

Four passes: **structural** (SB/ZG/BG/root checksums and the region map, ZG↔BG
ownership contiguity, Node Registry rows), **cluster metadata** (per-node
journal flags and slots, pending-free queue entries), **content** (inode bitmap
vs the extent trees in both directions, cross-file overlap, counts vs bitmaps;
live records first, then deleted ones, whose stale extents are leftovers, not
references),
**namespace** (every directory's dirents and tails, nlink vs referring entries,
`.`/`..`, reachability from the root). It refuses to run on a volume that is
mounted locally or carries a live Node Registry row -- except as
`fsck.cetra --live`, which checks a mounted volume read-only from any node,
without claiming it, and counts a finding only if every one of up to three
walks repeats it, so a peer's write in flight is not reported as damage.

`-r` repairs only what is mechanically derivable with one right answer — a
leaked or double-claimed bitmap bit, a drifted free count, an nlink, an orphan
with a lost dirent (linked into `/lost+found`), a reclaimable `nlink==0` inode —
and **refuses entirely, loudly**, on anything ambiguous (cross-file overlap, an
unreadable record), where guessing could turn a contained fault into cross-file
corruption. Exit codes: 0 clean, 1 problems found, 2 usage, 3 could not examine.

## Endianness

The on-disk format is little-endian and **portable across host byte order**.
Every multi-byte field is `__le16/__le32/__le64` and is accessed only through
`cetrafs_le*()`/`cetrafs_cpu_to_le*()` — never raw. `make endian-check` runs
sparse (≥ 0.6.5) over the kernel module, the userspace tools and the test poke
helpers and must report 0: a raw `__le` access or a wrong-direction conversion
is a type error. On a little-endian host the format is byte-identical to its
pre-portability state (no reformat needed).

## Kernel module (`kmod/`)

| File | Role |
|---|---|
| `kmod.c` | module init/exit; registers the `file_system_type`, the inode cache and the procfs root |
| `fs.c` | `mount`/`fill_super`/`kill_sb`, the private `cetrafs_sb_info`, and the mount-time safety gate. Validates magic, version, block size, device size, SB CRC32C, feature bits and the full region map before accepting a volume |
| `inode.c` | the inode I/O choke point: `cetrafs_iget()`, `cetrafs_read_raw_inode()`/`_write_raw_inode()`, `cetrafs_apply_raw_to_vfs_inode()` and the refresh guards (generation, type, dirty, `nlink == 0`) every cross-node refresh path inherits |
| `dir.c` | directories and the whole namespace surface: lookup, readdir, create, mkdir, unlink, rmdir, rename, link, symlink, the dirent helpers and the dirent-block tail checksum |
| `nslock.c` | the per-inode namespace lock — acquired over the set of records an operation mutates, in ascending inode order |
| `file.c` | file data: the extent tree, `cetrafs_get_block()`/`cetrafs_inode_map_block()`, truncate, fallocate, fsync, `O_DIRECT`, `SEEK_HOLE`/`DATA`, `FIEMAP`, and the defrag ioctl |
| `defrag.c` | online, incremental defragmentation — whole-extent-aligned steps under the file's own cross-node lock, plus the background janitor |
| `xattr.c` | `user.*`/`trusted.*`/`security.*` extended attributes over the inode's one lazily-allocated xattr block |
| `alloc.c` | allocation primitives: global inode bitmap and per-BG data bitmaps, run-aware placement, the cached free counters and their reconcile, and the delegated (pending-free) path for a block in another node's ZG |
| `zonegroup.c` | Zone Group ownership: claim the minimum, one more on demand, release a surplus, steal from a stale peer, drain the pending-free queues, reconcile free counts when ownership arrives |
| `lock.c` | the whole-file cross-node exclusive open lock, the read-presence bitmask, and the per-inode in-core state (`cetrafs_inode_info`) |
| `node.c` | Node Registry rows: registration by stable UUID, heartbeat renewal, staleness, the fence epoch, and clean-departure marking |
| `caw.c` | atomic COMPARE AND WRITE (SCSI opcode `0x89`) and the compare-and-swap built on it — `cetrafs_cas_region()`/`_record()`/`_record_seeded()`, plus capability discovery |
| `journal.c` | the per-node physical/redo journal: write-ahead commit, replay, and the CAS replay claim |
| `heartbeat.c` | the periodic tick: self-fence check, row renewal, stale-ZG reclaim, pending-free drain, surplus release, stale-peer journal sweep |
| `ioutil.c` | forced-fresh reads, block invalidation, the buffer-update protocol, and the whole-block tail checksum |
| `super_ops.c` | `put_super`/`write_inode`/`sync_fs`/`statfs`/`evict_inode` and `reconfigure` |
| `procfs.c` | the read-only `info`/`properties`/`cluster` and the writable `controls` files under `/proc/fs/cetrafs/<device>/` |
| `uuid.c` | the stable per-machine UUID that identifies this node in the registry |

## Other notes

- **Never `rmmod -f` cetrafs.** Forcing removal bypasses the in-use refcount
  check and can yank the module's code out from under a superblock object whose
  per-sb shrinker is still registered, leaving a dangling entry in the kernel's
  global shrinker list. That Oopses on the next memory-reclaim pass and persists
  until reboot. Plain `rmmod` refuses with "Module cetrafs is in use"; umount
  cleanly first.
- `make check` is the test suite and uses loop-backed images only.
  `tests/device/` and `ctest/` are the opt-in, destructive, real-hardware
  suites — they name the device explicitly and never default to one.
  `tests/fuzz/` fuzzes the mount/fsck parse boundary.
- Several `reserved[]`/`pad[]` fields (`cetrafs_superblock_t`,
  `cetrafs_zone_group_t`, `cetrafs_inode_t`, `cetrafs_node_entry_t`) are
  deliberate reserve: new fields have been taken from them more than once
  without a format bump, since a zero-filled reserve reads as the correct
  default (e.g. `fence_epoch`/`hb_interval_secs` came from the Node Registry's).
