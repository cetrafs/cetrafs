# Performance invariants

Every entry here is a **caching or batching decision on a path that runs
once per 4 KiB block, or once per heartbeat tick, or once per metadata
operation.** Each one has already been broken at least once and measured
on real hardware; each is restated as a rule, with the number it cost and
the test that now guards it.

The reason this file exists: none of these show up on the loop-device
suite. A loop device serves an "uncached" read out of the host page cache
for free and has no atomic CAW, so every one of these regressions
benchmarks as *zero* in `make check` and only appears on a real iSCSI/FC
LUN. `make check` proves correctness; it cannot prove speed.

Grep `PERF:` in the tree to find the guarded sites.

### The shape of the hot path

A streaming write at 150 MB/s allocates **~36,000 blocks per second**, and
`cetrafs_get_block()` runs per block. Anything added to it — a device
read, a CRC over a block, a lock, a round trip — is multiplied by 36,000.
A CRC32C over one 4 KiB descriptor is ~0.5 us, so **one such CRC per
owned BG per block saturates a core at a few tens of owned BGs.** That is
the budget. Treat any new per-block work as a regression until measured.

---

## 1. `cetrafs_alloc_pick_bg()` must not re-derive ZG ownership from disk

Ownership comes from `cetrafs_sb_zg_owned_cached()` (fs.c), populated when
the claim path confirms ownership. It is not an optimistic guess: a ZG
this node holds cannot change owner while it stays alive and mounted (a
peer only ever reclaims a *stale* owner's ZG).

**Broken once:** it called `cetrafs_read_zg()` — forced-uncached by design
— for every ZG on every call, so every block of a write paid
`zone_group_count` real device round trips. Reported as the whole
filesystem being "extremely slow".

## 2. `cetrafs_alloc_pick_bg()` must answer from the allocation cursor

The full scan reads every owned BG descriptor, each costing a CRC32C over
a full 4096-byte block. `sbi->alloc_bg_cursor` makes the steady state one
descriptor read instead of N.

This does not weaken the scan's best-fit rule, it realises it: best-fit
exists to keep filling a partly-used BG rather than spread, which is what
staying put does. It also keeps `cetrafs_alloc_data_block_near()`'s
contiguity hint landing — see 7.

**Cost of removing it:** O(owned BGs) per 4 KiB block, *growing* as a
filling node claims more ZGs — so throughput decays as a large file
progresses ("the 32 GiB copy gets slower as it goes"). A 64 MiB write does
16384 cursor hits and 0 scans; without it, 16384 full scans.

**Guarded by:** `tests/kernel/alloc_cursor.sh`

## 3. Whole-volume descriptor sweeps must not invalidate BGs this node owns

procfs `info` forces every BG descriptor fresh so a node sees a *peer's*
writes (`cetrafs_statfs()` did too, before it read the Zone Group records
instead -- see 21). It goes through
`cetrafs_bg_desc_refresh_foreign()` (alloc.c), which skips a BG in a ZG
this node owns: this node is its only writer, and
`cetrafs_bg_data_block_stats()` already folds in the accrued-but-unapplied
delta, so the forced read tells us nothing — while dropping the cached
descriptor throws away the exact block `cetrafs_alloc_pick_bg()` reads for
every owned BG on every allocation.

**This one was invisible for a release.** It was harmless until v0x0004
*by accident*: `cetrafs_bg_adjust_free_blocks()` used to read-modify-write
the descriptor in the buffer cache, so a BG being allocated from was
DIRTY — and `cetrafs_invalidate_block()` deliberately refuses to drop a
dirty buffer, so the sweep silently skipped exactly the hot ones. v0x0004
stopped dirtying it (see 4), leaving every descriptor clean, and the
unchanged sweep began succeeding on them too.

**Cost:** on a Proxmox host, `pvestatd` polls statfs on every storage
every ~10 s, wiping the allocator's cache mid-stream, repeatedly.
Measured ~200 MB/s -> ~120 MB/s, degrading further as the file grew.

**Guarded by:** `tests/kernel/statfs_keeps_bg_cache.sh`

**The general lesson:** a cheap cache-invalidation sweep may be cheap only
because something elsewhere happens to make it a no-op. Removing the
dirtying was correct; nothing connected it to the sweep that depended on
it. When you stop dirtying a buffer, go find who was relying on
`cetrafs_invalidate_block()` not being able to drop it.

## 4. Free-count updates must accrue in memory, never sync per allocation

`cetrafs_bg_adjust_free_blocks()` accrues into `sbi->bg_free_delta[]` and
sets a dirty bit; `cetrafs_flush_dirty_free_counts()` applies them with
one CAS per dirty BG at durability boundaries (file-lock close, namespace
lock release, evict, sync_fs, unmount).

**Broken once:** syncing unconditionally per call reintroduced one real
device round trip per block allocation — a 1 MiB write went from ~2 s to
~40 s.

Note the flush must keep clearing its dirty bits and `atomic64_xchg`-ing
the delta, so a flush stays O(BGs dirtied since the last one). Re-walking
every BG ever touched makes it quadratic over a long write.

## 4b. Allocation bitmap bits sync at the BOUNDARY, never per allocation

`cetrafs_bitmap_alloc_bit()` keeps `sync=false`; the BG is marked in
`bmap_alloc_dirty` (per-BG state in `struct cetrafs_bg_chunk`) and `cetrafs_alloc_flush_bitmaps()` writes those
bitmap blocks at the same durability boundaries as invariant 4 (close,
fsync, sync_fs, and the whole-record write (`__cetrafs_write_raw_inode()`)). One bitmap
write per BG allocated from since the last boundary, NOT one per block —
the per-block version is the same ~2 s → ~40 s regression invariant 4
describes, for the same reason.

**It is not optional.** The flush exists because a reference may not
become durable before what it refers to: close stamps the inode record
with a CAS that reaches the device immediately, and a node dying with
the bitmap still cached leaves blocks referenced by an inode and reading
FREE to every node, allocator included. See CLAUDE.md invariant 8 and
`tests/crash/` phase 6, which reproduces it in one shot when the flush is
removed. Moving it off the boundary to "save" the write re-opens a
data-corruption bug, not a performance trade.

**Measured, on the deployment LUN** (3 GiB O_DIRECT, 2 runs
each, pre-fix module vs fixed, same session):

| | write MB/s | read MB/s | write/read |
|---|---|---|---|
| without the flush | 517 | 705 | 0.733 |
| with the flush | 466 | 637 | 0.731 |

Both columns fell ~10%, *including reads, whose path this change does not
touch* — that is the SAN's other tenants, not the barrier. The ratio is
the control, and it moved 0.4%, well inside its own 0.714–0.760 spread.
No write-specific cost is resolvable. Use the read path the same way when
measuring anything else on this LUN: absolute numbers here drift with
production load, ratios do not.

## 5. The heartbeat re-attach path must not reconcile or re-seed every tick

In `cetrafs_zg_try_claim_one()` (zonegroup.c), the "already ours,
re-attaching" branch runs on **every heartbeat tick**.
`cetrafs_zg_reconcile_free_counts()` belongs to mount only, and
`cetrafs_bg_seed_count_epochs()` only when ownership ENTERS the cache
(`!was_cached`).

**Broken once:** seeding on every tick invalidated and re-read every BG
descriptor of every owned ZG — ~128 synchronous reads per tick on a 2 TB
volume — *and* threw away the descriptor cache the per-block allocation
path depends on. Measured as a ~40% loss of streaming write bandwidth.

Same mechanism as 3, different trigger. Anything that runs per tick and
touches the BG table is in this category.

The live-grow layout check (`cetrafs_sb_layout_refresh()`, called from
the heartbeat) is the one per-tick read of a global structure: block 0,
forced fresh, compared and dropped unless `layout_gen` moved. It never
touches the BG table on a tick where nothing grew; only an actual grow
reads the NEW Block Groups' descriptors, once.

## 5b. Zone Group claim/release updates both halves with immediate paired CAS

Zone Group ownership changes and Block Group handback move both the per-ZG
aggregate (`free_data_blocks`) and the per-ZG shard of unowned capacity
(`pool_free_blocks`) by one CAS each, debit before credit so any window in
between understates free space (never phantom space). They are **not** lazy
accruals applied later — both CAS writes land at claim/release time, running
on every heartbeat tick during the final quiesce window, and are thus
heartbeat-paced rather than per-block. The per-tick cost is bounded by ZG
count (typically 16), not block count — so the invariant stands. Lazy
accrual remains as a fallback if a CAS fails; late beats lost.

**Why this is not a hot path:** claim/release are not per-block — they happen
at mount and whenever ownership must transfer (typically seconds apart or at
explicit heartbeat rebalance), not 36,000 times a second. On a real device,
the two CAS writes (each a 512-byte atomic operation) are serialised by the
array's own atomicity and cost far less than the magnitude of the blocks they
move, so the CAS overhead is invisible against the durability boundary.

## 6. `cetrafs_read_bg_geom()`'s first attempt must stay on the cached path

Only the checksum-mismatch retries force a fresh read
(`cetrafs_invalidate_block()` then re-read). The first attempt is the
per-allocation hot path for a BG's own owner, whose cache is
authoritative.

## 7. The contiguity hint must keep landing

`cetrafs_alloc_data_block_near(preferred_lba)` starts each new block right
after the file's last extent. When it misses,
`cetrafs_alloc_data_block()` degrades to the four-pass run scan
(1024 -> 256 -> 32 -> 1 blocks), which gets slower as a BG fills.

It compounds: a miss means a new extent, a new extent means an
extent-tree leaf update, and a leaf update is a **journalled** write —
2 `blkdev_issue_flush` plus 3 synchronous waits, on a LUN where a
synchronous write is ~38 ms. Anything that makes `pick_bg` return a BG
other than the one holding the file's last extent pays all of that.

## 8. CAS must flush the target block before the CAW, and repopulate after

In `cetrafs_cas_region_seeded_impl()` (caw.c):

- `cetrafs_cas_flush_block()` before the CAW is **not optional**, even
  when seeding. A CAW compares against what is physically on the device;
  a dirty cached copy means the compare image is wrong and every first
  attempt miscompares. Skipping it took an empty create from 297 ms to
  550 ms on the real LUN — a wasted CAW *plus* the re-read and CAW it was
  trying to avoid.
- On success, a `sole_region` block is repopulated via
  `cetrafs_cache_region_after_cas()`, not dropped. Invalidating turns
  every swap into a later device read of a block about to be wanted again.

## 9. The journal's payload and header go out together

`cetrafs_journal_write_block()` issues both under one `blk_start_plug` and
waits once. They are adjacent LBAs, so the block layer usually merges
them. Ordering them (header last) is redundant — replay already verifies
`hdr->payload_checksum` and skips a torn payload — and costs a second
round trip on every create, mkdir and unlink.

## 10. `SB_NOATIME` is forced at mount

So reads stop generating inode-record dirt. This is a correctness
convenience and a performance one; don't make atime configurable without
accounting for the record writes.

## 11. `cetrafs_get_block()` must report contiguous runs

`map_bh()` hard-sets `b_size` to one block. A `get_block()` that stops
there forces every caller back once per 4 KiB however contiguous the file
is. `blockdev_direct_IO()`, `mpage_writepages()` and `mpage_readahead()`
pass a `b_size` covering the whole remaining request and use what we return to learn how
much got mapped, so reporting the run collapses the callback count.

**Measured:** an O_DIRECT read of 2048 contiguous blocks went from 2048
`get_block()` calls to **1**. O_DIRECT has no page cache to amortise the
callback, and qemu `cache=none` -- Proxmox's default for shared storage
-- is exactly O_DIRECT.

The run is **clamped to the caller's requested `b_size`, and that is
required for correctness, not just politeness**: `__block_write_begin()`
and `block_read_full_folio()` hand in a REAL `buffer_head` belonging to a
folio, sized to one block, and widening it past what they asked for
corrupts it. They ask for one block and must keep getting one. Same
contract as ext4's `_ext4_get_block()`.

Only within ONE extent: the extent arrays are append-only and unordered
at every depth, so physically adjacent extents are not necessarily
adjacent in the array and merging would cost a scan per lookup.

**Guarded by:** `tests/kernel/get_block_runs.sh` -- which asserts both
directions (runs for O_DIRECT and readahead, 1:1 for `read_folio`), so a
change that widens a folio's own buffer fails too.

## 12. A repeat lookup must not re-walk the extent tree

Invariant 11 collapses the callback count for the callers that offer a
window. The BUFFERED path is not one of them -- it hands in a real
`buffer_head` sized to one block and must keep getting one block -- so
every 4 KiB of a buffered write walks the tree from the record down.

On a compact file that walk is free: up to four extents live inline in
the record (depth 0), and the walk reads no block at all. Past that, only
interior index entries carry ranges (lo + span); the root slots' are
always unknown. The filter degenerates with fragmentation,
because the arrays are append-only and unordered, so a file written in
place for months ends up with leaves whose ranges are wide and nearly
empty -- "may hold this block" becomes true for most of them and the
walk reads most of them.

`cetrafs_inode_info.ext_*` remembers the last extent a walk resolved
(ext4's old `i_cached_extent`). Consecutive blocks fall inside it, so
the walk happens once per extent instead of once per block.

**Measured** on the reference FC array, 1 GiB rewritten at 64 KiB over a
file whose blocks were already allocated:

| | compact (2 extents) | fragmented, no cache | fragmented, cached |
|---|---|---|---|
| throughput | 1173 MB/s | 710 MB/s | **1091 MB/s** |
| per `get_block` | 1.16 us | 3.24 us | **1.44 us** |
| leaf+index reads per lookup | 0.00 | 4.39 | **0.12** |
| tree reads, whole run | — | 1,150,546 | **32,109** |

It is **keyed on the record it came from** (depth, entry count, block
count), so a mutation that changed the map misses instead of needing
every writer to remember to invalidate -- and it is only consulted where
`cetrafs_lock_held_for_write_locally()` already says a CACHED leaf may be
trusted, so it never widens that window. A preallocated extent is never
remembered: clearing its uninit flag rewrites a leaf without touching
any of the three keyed fields.

**Guarded by:** `tests/kernel/extent_cache.sh` -- which asserts the hit
counter moves AND runs its own negative control, because a content check
that skips the punched range passes whether the entry was invalidated or
not (the first version of that suite did exactly that).

## 13. A READ must not re-read the record per block

`cetrafs_get_block()` re-reads the inode record from the device whenever
the cache predicate says "not trusted". For a writer that predicate is
the write lock, and it must stay that strict: a writer mapping through a
stale tree allocates over a peer's extents. A READER asked the same
question and got the same answer -- not trusted, because a read-only
open holds no lock -- so every 4 KiB it mapped, holes included, cost a
synchronous device round trip.

The read paths (`read_folio`, `readahead`, an O_DIRECT lookup) ask
`cetrafs_lock_read_cache_trusted()` instead. A reader may trust its cache
because nothing it maps through can be freed under it: its open is
published in `read_open_nodes`, and every block-freeing path refuses
while a live peer is there -- defrag included, since 0.9.3. A peer can
only write blocks the file already has or add new ones, so a stale map
reads old contents or zeroes. Staleness is bounded by `file_seq`,
re-checked once a second and at the first read after every open; a
peer's stamp sends the reader fresh until the reconcile has dropped the
old tree. The function gives the write lock's answer whenever this node
has the file open for write, which is what makes it safe on the paths
that can write.

**Measured** on the reference FC array, 2 GiB data / 8 GiB sparse,
`read()` in 1 MiB:

| read-only open | before | after |
|---|---|---|
| default mount, sparse | 18 MB/s | **2051 MB/s** |
| default mount, data | 18 MB/s | **2361 MB/s** |
| nofilelock, file also open on a second node | 17 MB/s | **2393 MB/s** |

`.readahead` (it had none, so every page was its own 4 KiB bio) came in
the same change and lifted the read-WRITE data path too, 1834 to 2730
MB/s on the default mount.

A defrag pass THIS node runs on the file is no reason to distrust it
either. Each step relocates and edits the tree holding `inode_lock` and
`invalidate_lock` exclusively, and every reader's mapping holds one of
them; between steps the cache is this node's own newest tree. The pin
used to send every reader to the device, and the cost was not linear:
the tree was walked off the disk per 4 KiB, while readahead held
`invalidate_lock` shared across that walk -- the lock the pass needed
for its next step. A buffered read of a fragmented 1 GiB image during a
background pass had not finished after ten minutes. `tree_reads_fresh`
in procfs counts the tree reads the trust still withholds.

**Guarded by:** `tests/kernel/read_cache_trust.sh` -- device reads per
cold read-only pass, a held read-only fd keeping its map, a peer's stamp
still sending it fresh, and defrag refusing a file a peer has open; each
with the knob that breaks it. `tests/kernel/read_trust_defrag_pin.sh` --
a full read of a 4096-extent file during a paced pass takes 0 fresh tree
reads, against 7,974 with `read_trust_defrag_defers`.

## 14. An O_DIRECT write into a hole or preallocated space stays direct

`blockdev_direct_IO()` passes `DIO_SKIP_HOLES`, which maps a write inside
i_size with `create == 0`. A hole or a preallocated block came back
unmapped, the DIO code gave up on it (`-ENOTBLK`) and the VFS finished
the write through the page cache plus a synchronous flush -- under
`inode_lock`, so every such write ran at queue depth 1 whatever the
caller asked for. That is the first write to every block of a sparse
or fallocated VM image, and the `rand-write-4k-sparse` line of the
2026-11-03 host benchmarks: 1,232-1,510 IOPS against ~22,000 for
overwrites on the same arrays.

`cetrafs_direct_IO()` now passes `DIO_LOCKING` only, and a DIO write maps
with `create == 1`: a preallocated block as it is, a hole allocated
PREALLOCATED; the write's completion (`cetrafs_dio_end_io()`, deferred to
the DIO workqueue) converts the range once the data is on the device.
Until then the blocks read as zeros, so nothing -- a reader, a peer, a
crash -- can see what they held before. Three things came with it,
each found by measuring:

- **No allocation hint for a direct write**: it takes the next block of
  the file's reserved run. The buffered hint (end of the last array
  entry) went arbitrary once completions reordered the array; the run
  was refused, a new one claimed, and the next tree edit flushed the
  bitmap synchronously under `invalidate_lock` -- one write in four. A
  hint from the LOGICAL predecessor fixed that but cost a tree lookup
  per allocation, which on a randomly filled file is a walk of every
  leaf (below).
- **In-leaf coalescing** (`cetrafs_leaf_array_coalesce()`): a converted
  run grows an adjacent written extent instead of adding one. Without it
  a sequential fill converted out of order fragmented (4-5 extents per
  256 MiB, ~190 with the old hint as well); with it, 1.
- **Auto-defrag quiet period** (`auto_defrag_quiet_secs`): a declined
  file was re-queued on every new extent, i.e. on every random write
  into a hole -- 0.6 forced record reads per write.

`dio_fill_holes=0` restores the fallback (A/B and escape hatch);
`dio_fallbacks` in procfs `info` counts O_DIRECT writes that still go
through the page cache, and should stay at zero.

**Measured** on a 2 ms dm-delay device (loop-backed, 256 MiB file):

| 4 KiB O_DIRECT writes, QD32 | fallback | direct |
|---|---|---|
| random, into a hole | 243 IOPS | **5,688** |
| sequential, into a hole | 247 IOPS | **7,798** (1 extent) |
| random, into fallocated space | 143 IOPS | 288 |
| random overwrite (reference) | 7,907 | 7,907 |

**Measured** on a 1 Gbit iSCSI node (143 GB LUN, 8 GiB file, QD as
fio's `rand-write-4k-sparse`; two runs each, same module, A/B by knob):

| O_DIRECT writes | fallback | direct |
|---|---|---|
| random 4 KiB into a hole, QD32 | 1,357-1,371 IOPS | 1,578-1,597 |
| sequential 1 MiB into a hole, QD16 | 72 MiB/s | 94-95 (link-bound) |
| random 4 KiB into fallocated space, QD32 | 960-965 IOPS | 1,291-1,296 |
| random 4 KiB overwrite (reference) | | 21,019-21,226 |

Random writes into a hole on a real file stay bounded by the extent
tree, not the device: a file filled in random order has leaves whose
index ranges all span the whole file, so the lookup of a hole visits
most of them -- ~89 leaf reads per 4 KiB write at 62k extents (ftrace
profile on the 1 Gbit iSCSI node), with the submitting thread at 94%
system CPU. That cost predates this change (the buffered path did the
same lookup); making a missed lookup sub-linear is a design change.

A conversion inside a FULL extent leaf moves the converted block to
another leaf, and the source and the destination must reach the device
together. That used to cost a whole journal batch -- three cache
flushes -- per such write (`cetrafs_convert_source_durable()`), because
a boundary went in chunks of 16 that were atomic only one at a time. A
boundary is now one atomic batch, every entry durable before any
target, and an inode's held-back set is kept under half the journal so
it always fits (`cetrafs_deferred_capped()`); the extra batch is paid
only with no journal or one under 8 slots. Counted on a loop device: 79
cache flushes for 1500 random writes into a fallocated image with the
old writes, 13 without (`tests/kernel/convert_split_no_flush.sh`,
`convert_source_flushes` in procfs). On the FC array (2026-11-12,
`docs/internal/UNMAP-BENCHMARK.md`): 738 IOPS into a fresh fallocated
image as built, 174 with every tree edit journalled at once.

A direct write that does not cover whole blocks (a 512-byte guest
sector, say) is serialised: it waits for the file's in-flight direct
I/O before it starts and for its own before it returns, as in ext4.
Into a new block it must -- the DIO code zeroes the rest of that block,
and two such writes in flight zero each other's data
(`tests/kernel/dio_unaligned_race.sh`). Block-aligned writes, all that
a 4 KiB guest issues, keep their queue depth.

**Guarded by:** `tests/kernel/dio_no_fallback.sh` -- the fallback
counter, QD16 against QD1 on a 3 ms device, a sequential fill's extent
count, fio verify at QD32, and punches beside in-flight writes; with
`dio_fill_holes=0`, `dio_skip_convert=1` and the coalescing removed as
controls.

## 15. Buffered writes into preallocated space pay at fsync and close

**Cost, NOT MEASURED.** A buffered write into a preallocated extent
leaves the block "reads as zeros" on disk until its data is there
(rule 8); the blocks wait in the inode's pending set. At every fsync
and every close with a non-empty set, `cetrafs_convert_pending_locked()`
writes back the set's SPAN -- its first to its last pending block --
waits for it, and issues one device cache flush before the first
conversion. Until 2026-11-08 it wrote back the whole file, so an
O_DSYNC write of one block paid for every dirty page of a large image;
every caller already writes its own range back first (->flush, the last
close, fsync's range). A file with an empty set -- every O_DIRECT
writer, and any file not fallocated -- pays one emptiness check and
nothing else.

What this costs a workload that fsyncs a large, buffered, fallocated
file often has not been measured on real hardware; a loop device makes
the flush free. A set whose span covers most of the file still writes
most of it back.

**Guarded by:** `tests/kernel/buffered_pending_reads.sh`,
`pending_wb_cursor.sh` (correctness), `pending_convert_span.sh` (the
span: an O_DSYNC write leaves unrelated dirty pages alone).

## 16. Per-BG state is reached through the published layout, with no lock

Every per-BG accessor (`cetrafs_bgc()` in fs.c) does two acquire loads
-- the layout pointer and its count come from one snapshot -- and one
extra pointer step into a fixed chunk. That is the whole cost a live
grow adds to the per-block path. Do not put a lock, an RCU read
section or a reference count there: the layout is replaced by pointer
and old ones live until unmount precisely so readers need none. And an
address the validator would refuse as past the end refreshes the layout
first (`cetrafs_lba_run_past_end()`) -- off the per-block budget only
because a valid address never gets there; never call the refresh on a
path that valid I/O takes.

## 17. A pending-free drain sweeps its whole queue only when it has work, and in one read

A drain runs on every heartbeat tick for every owned Zone Group, and
rate limited from the allocation path. On a quiet tick it must cost what
the queue's occupancy costs: appends fill from the front, so it reads
from block 0 and stops at `CETRAFS_PF_DRAIN_EMPTY_RUN` (2) empty blocks
-- two uncached reads. Only a drain that finds an entry reads the whole
queue (`CETRAFS_PENDING_FREE_BLOCKS_PER_ZG`, 512 blocks, 2 MiB), which
correctness needs: a copy of a free past an empty run, left behind by a
drain that applied the other copy, freed a reallocated block (L19,
`cetrafs_zg_drain_one()`).

That sweep must be ONE batched read (`cetrafs_bread_uncached_batch()`:
every forced-fresh read submitted under one plug, then waited for), not
one serial read per block. Measured, at the 256-block queue of the time, on the deployment array (2026-11-10, two nodes,
one owned Zone Group, one node deleting the other's files; three
interleaved runs of each build, drain passes timed with ftrace):

| | before | after |
|---|---|---|
| quiet tick, median pass | 0.44 -- 0.52 ms | 0.37 -- 0.49 ms |
| the 1 MiB sweep read | -- | 1.09 -- 1.21 ms median, 2.0 ms max |
| 2000-file delete: all drain passes | 167 -- 185 ms | 223 -- 242 ms |
| the deleting node's 2000 `rm`s | 135 -- 151 s | 147 -- 157 s (noise) |

One serial uncached read costs ~0.25 ms there, so an unbatched sweep is
~64 ms per owned Zone Group per pass with work -- on every tick, once
UNMAP makes foreign frees continuous. Per owned Zone Group that has
entries, the batched sweep adds about 1.2 ms per pass; quiet ones add
nothing. A drain that consumed anything then reads the whole queue a
second time, after consuming (a copy appended meanwhile into a region
the first read found empty is held, not left for a later drain to
apply): one more batched read, so about 2.4 ms per pass with work --
unmeasured on the array, estimated from the row above.

The head is not the whole story, though: an entry a drain left behind
(a held copy, a busy region) or a peer's append that landed after the
sweep that emptied the head sits past it, and with only the head read,
nothing ever brought a drain back for it -- its blocks stayed allocated
(audit 2026-11-15 BM-3). So a queue whose last drain left something is
swept whole on every heartbeat drain until it does not, and every owned
queue is swept whole by the mount's drain and then one heartbeat drain
in `CETRAFS_PF_FULL_SWEEP_TICKS` (20): one batched 2 MiB read per owned
Zone Group every five minutes at the 15 s beat, about 1.2 ms each by the
row above. The allocation path's drain never does either. Counted by
procfs `pf_whole_sweeps`; `tests/kernel/pf_residue_found.sh`.

A busy region (a consume that keeps losing to appenders) is retried
with a back-off of 1 .. 128 ms, about a quarter of a second, only by a
drain that may wait: the heartbeat's and the mount's. A drain from the
allocation path runs inside a write, under its inode_lock and
invalidate_lock, so it tries a busy region once and holds its entries
for the next pass -- correct because of the hold, and a quarter second
per busy region off the write. Guarded by procfs `pf_drain_busy_waits`
and `tests/kernel/pf_alloc_drain_no_wait.sh`.

**Guarded by:** procfs `pf_drain_blocks` / `pf_drain_sweeps` (a quiet
volume's blocks per drain stay ~2 per owned ZG, beside the scheduled
`pf_whole_sweeps`; `tests/kernel/pending_free_backoff.sh`);
`tests/kernel/pf_stale_copy_later_drain.sh` (correctness). Neither
measures time -- a loop device serves the reads from the page cache.

## 18. A full extent leaf is split by range, never appended past

Random writes into a preallocated image split an uninit extent on
every write. Once the leaf holding the preallocation is full, a convert
that cannot fit its leaf must SPLIT it by logical range
(`cetrafs_tree_split_leaf()`): the lower half of its entries moves to a
new leaf and both get the exact range they hold. Appending the moved
pieces to the tree's last leaf instead -- what it used to do -- gave
every leaf filled that way a range spanning the file, and a lookup read
about half the leaves. And a depth-2 lookup finds its candidate leaves
in an interior under ONE hold of its buffer lock, not one per entry.

Measured on a loop device (4 GiB fallocated file, 4k random O_DIRECT
writes, qd16, fdatasync every 32): `cetrafs_tree_lookup()` 94 us -> 3.9
us per call, tree reads per mapped write 23 -> ~6, 1854 -> 5314 IOPS.
Before the journal batch change (d823296) the same run did 1290.

**Guarded by:** `tests/kernel/prealloc_random_lookup.sh` (tree reads
per lookup after random writes into a fallocated file; control
`leaf_split_off` restores the append) and procfs `leaf_splits` /
`convert_leaf_full` (the second should stay small next to the first).

A split leaves both halves part full, so on its own it would bring a
fragmented image to the tree's limit (four interiors) with fewer
extents than an append-only tree, which fills every leaf. At that limit
the append fills ANY leaf with a free slot instead
(`cetrafs_tree_insert_any_leaf()`, procfs `tree_any_leaf_inserts`),
giving it an unknown range: capacity is at least the append-only
tree's, and only lookups past the limit pay for it.
`tests/kernel/tree_full_any_leaf.sh` measures it on a capped tree
(control `tree_any_leaf_off`).

## 19. fiemap and SEEK_DATA/SEEK_HOLE pay for the map once, not per call

Both report a file's map, which for a depth-2 tree means flattening up
to ~258k extents out of ~1,000 tree blocks and sorting them. They did
both on EVERY call, and asked the write lock's freshness question while
doing it, so a node not holding the file for write read every tree
block from the device each time. filefrag makes hundreds of FIEMAP
calls and qemu's block status is one lseek pair per request -- all of
it under the inode lock, so the file's writers wait.

Now the tree is read under the reader rule
(`cetrafs_lock_read_cache_trusted()`, as invariant 13), and the sorted
map is kept on the inode while the file is open, reused while the
tree's identity is unchanged (`cetrafs_inode_sorted_runs()`: every
tree block's address, `eh_generation` and tail CRC, recomputed at each
use from cached headers). The close-time defrag nudge counts extents
under the reader rule too.

**Measured** on the reference FC array, a 16 GiB fallocated image after
60 s of 4k random writes (258,064 extents, 1,021 tree blocks):

| | before | reader rule | + kept map |
|---|---|---|---|
| filefrag | 285 s, 901,680 device reads | 42 s, 1,156 | **0.63 s**, ~1,000 |
| 300 SEEK_DATA/SEEK_HOLE pairs | minutes | 28.5 s | **0.52 s** |

The ~1,000 device reads left are one read of the tree per open (the
open is where a handoff lands), not per call.

The kept map has a memory budget of 1M runs (32 MiB). A tree past it
(a depth-3 tree holds 65.5M extents) is answered by windows: the 1M
runs of lowest start past the block asked about, found by one walk of
the tree, kept and reused while the caller moves forward inside it. A
full filefrag or `qemu-img` pass therefore costs one tree walk per 1M
runs, never a 2 GiB copy.

**Guarded by:** `tests/kernel/fiemap_reader_cache.sh` (device reads for
filefrag, a seek walk and a close; control `read_trust_off`),
`tests/kernel/seek_map_cache.sh` (one build per filefrag, and a held
fd's SEEK_DATA after an in-place convert; control `smap_trust_stale`),
`tests/kernel/seek_map_budget.sh` (windowed answers equal the whole
map's; control `smap_unbounded`), procfs `smap_hits` / `smap_builds` /
`smap_windows`.

## 20. A nofilelock open does not wait on a live peer's heartbeat

A nofilelock open of a file a not-yet-stale peer has open, while that
peer's journal is dirty, must not run past a DEAD node's unreplayed
journal (M-20). It learned that by watching the peer's row for its next
heartbeat -- and a live writer's journal is always dirty (held-back
batch entries stay live until the next batch retires them), so every
open of a migration source's image waited most of a beat: 8-15 s per
open, several per `qemu-img info`, and longer still when the wait lost
beats to the heartbeat tick (bug class 59).

Now the open first asks the journal itself
(`cetrafs_journal_node_redo_pending()`: every slot header in batches,
each current entry's target judged as replay judges it). When a replay
would redo nothing there is nothing to run past, alive or dead, and the
open goes on. Only an entry still to redo -- a dead node's, or a live
writer's caught between its journal flush and its target write, asked
again over ~70 ms first -- falls back to the wait, which now ends at the
peer's next beat.

**Measured** on the reference FC array, a 2 GiB image under 20 MB/s of
64k O_DIRECT writes on one node, opened on the other:

| | before | after |
|---|---|---|
| first open | 9 s (once 330 s) | 0.85 s |
| each later open / `qemu-img info` | up to a beat (15 s) each | 20-30 ms / 40-70 ms |

**Guarded by:** `tests/kernel/nofilelock_open_peer_fast.sh` (three opens
under 800 ms with a live peer's settled journal; control
`open_journal_peek_off`), procfs `open_peer_settled` /
`open_peer_waits`.

## 21. statfs reads the Zone Group table fresh at most once a second

`cetrafs_statfs()` reads the free counts from the Zone Group records,
forced fresh so a peer's allocations show, as one batched read of the
table (`cetrafs_zg_prefetch_all()`). That read is made at most once per
`statfs_fresh_ms` (1 s), one caller at a time
(`cetrafs_sb_statfs_fill_begin()`); in between, every record comes from
the buffer cache it filled. This node's own records are current there
(its CAS installs what it wrote), and a peer's are at most a second old.

**Cost of removing it:** statfs is callable by any user, as often as
they like. Per call, one fresh read of the table on the LUN every node
shares: a `df` loop in a container was read load on every node's
storage (audit M-32). Measured on a loop device, 3 s of an unprivileged
statfs loop: about 294,000 calls cost 5 read requests with the window,
one request per call without it.

**Guarded by:** `tests/kernel/statfs_fresh_once.sh` (control:
`statfs_fresh_ms=0`); the cost of one fresh read by
`tests/kernel/statfs_zg_batched.sh`.

## 22. A hole is looked up once, not once per block

A lookup that misses proves a hole, and in an unordered tree that means
reading every leaf whose range covers the block: its cost grows with the
file's extent count. A VM image is exactly a large, sparse, fragmented
file -- a qcow2 with metadata preallocation is all holes until the guest
writes -- and two paths paid that walk for every 4 KiB block of a hole:

- **An O_DIRECT write into a hole** allocated one block per get_block
  call, so the DIO code came back 256 times for a 1 MiB write. Now the
  blocks after the first, as far as the request, the hole and the file's
  reservation (`cetrafs_inode_take_reserved_run()`) all reach, go into
  the same extent and the same mapping, allocated preallocated and
  tracked for the completion together like any widened DIO mapping.
- **A read of a hole** (O_DIRECT or buffered): the DIO code and
  readahead ask for a hole one block at a time. Now the miss also works
  out where the hole ends -- from the leaves it read and the starts of
  the children it skipped, no extra I/O -- and the extent cache
  remembers the hole under its usual key. What fills a hole allocates,
  which moves the key's block count, and every conversion drops the
  cache besides; a remembered hole answers READS only, so a mapping that
  may allocate always walks for itself (`cetrafs_inode_ext_cache_lookup_hole()`).

The write side reuses the hole end its own lookup computed, so it walks
once per request, not twice.

**Measured** on an FC array, 1 GiB, in a file of ~49,000 extents against
one with none:

| | before | after | no extents |
|---|---|---|---|
| O_DIRECT 1 MiB write into a hole | 241-243 MB/s | 709-748 | 616-696 |
| O_DIRECT 1 MiB read of a hole | 829 MB/s | 13.0 GB/s | 14.1-15.8 GB/s |
| buffered read of a hole | 587 MB/s | 2.0 GB/s | 2.0-2.1 GB/s |

Lookup misses per GiB: 264,195 -> ~3,200 for the write, 262,144 -> 1
for the read. Inside a guest on a qcow2 of ~32,800 extents, a fresh
write ran at 175-234 MB/s depending on qemu's aio mode, against 455-510
on a near-empty image.

Not covered: a BUFFERED write into a hole still looks it up per block --
each page's allocation moves the key, so the hole is never reused
(`docs/internal/TODO.md`).

`dio_hole_runs` / `dio_hole_run_blocks` and `hole_cache_hits` in procfs
`info` count both.

**Guarded by:** `tests/kernel/dio_hole_run.sh` (control
`dio_hole_run_off=1`) and `tests/kernel/hole_cache.sh` (controls
`hole_cache_off=1`; `ext_key_no_blocks=1` with `ext_cache_skip_drop=1`,
under which a remembered hole hides writes, and `ext_cache_skip_drop=1`
alone, under which the key by itself keeps them visible).

## 23. Test-only knobs stay in the release module

About 700 `cetrafs_test_param()` knobs are compiled into every build,
including some read on the per-block path. They stay: the module the
suites prove is the module that ships, and a build with them compiled
out would be a different, untested module. Each is a `READ_ONCE()` of a
module-local variable behind `unlikely()`, and the per-block ones were
measured on an FC LUN at well under a nanosecond per block (0.13 and
0.3 ns per block for the two hottest, over 32 GiB of buffered writes),
against a budget of about 0.5 us.

**Rule:** a new knob on the per-block path is a plain
`READ_ONCE(var)` test, never a function call, a lock or a shared
cache line written per block. A one-shot knob is taken with
`cetrafs_test_take()`, which loads first and writes only when set; a
bare `xchg()` wrote the cache line on every call, and 124 knobs did,
two of them on every tree append and every conversion of preallocated
blocks. `tests/image/source_invariants.sh` refuses a bare `xchg()` of a
knob. The measurement above covers the two hottest plain-load knobs, not
the bare `xchg()` the rule now forbids.

## 24. Background and boundary paths that keep their cost

These paths were reviewed for a cheaper shape. Each keeps its present
cost, for the reason given. The cost is written down here so that a
later change does not mistake it for an oversight.

**A deferred tree batch reads each held-back block before it writes**
(`cetrafs_deferred_set_current()`). One 4 KiB device read per block of
the set, one after another, at every boundary. The set is capped at half
the journal's slots (`cetrafs_deferred_capped()`): 127 blocks at the
default 2 MiB journal, most boundaries hold a handful. The reads are the
check that the device still holds the image the block was held back
against, so they must be fresh and must complete before the write they
guard. Batching them needs asynchronous bios and a completion count on
the path that decides whether a block may be written over.
Cost: n read round trips per boundary, after the batch's cache flushes.
**Guarded by:** `tests/kernel/late_flush_stale.sh`,
`tests/kernel/deferred_settle_race.sh`.

**A scrub pass re-reads the bitmap of each group with candidates**
(`scrub_free_confirmed()`). Pass 1 reads every bit of every owned group.
Groups with no candidate are dropped before the gap, so pass 2 touches
only groups that have one. For those, pass 2 re-reads the bitmap and
tests each block after the gap. That re-read is the check that the
verdict still holds at the moment of the free (CLAUDE.md rule 15), so
it stays. Cost: one bitmap read and a bit loop over the group's data
blocks (262,144 for a 1 GiB group) per candidate-bearing group per cycle,
in the background. **Guarded by:** `tests/kernel/scrub_vs_evict_free.sh`,
`tests/kernel/scrub_skips_damaged_bitmap.sh`.

**A defrag step re-reads and sorts the extent map** (`cetrafs_defrag_read_extents()`
under `inode_lock`). The re-read is what makes a step correct after a
concurrent change: the map is compared with the snapshot the pass began
from, and the moved prefix is walked again, so a rewrite or a punch
between steps is seen. Keeping a sorted list across steps would be the
cached read rules 1 and 15 forbid. What was removed is the free loop's
rescan of the whole map for every block (now one walk per step). The
remaining per-step cost is a fresh flatten of the map plus an O(n log n)
sort of it. **Guarded by:** `tests/kernel/defrag_fresh_leaf.sh`,
`tests/kernel/defrag_prefix_moved.sh`.

**A directory walk re-checks its record when any directory's install
lands** (`cetrafs_dirent_loads_moved()`). The install counter is global,
so an install into one directory makes every walk in the system re-read
its own record once per block it copies, until it reads that the count
is still. Measured: `ls -l` of 2,000 files, 11.75 s with nothing else
running and 14.2 s with four directories being created into (+21%). A
per-directory stamp would move the freshness gate itself (rules 2 and
10), and the journal's replayed redos carry no directory to stamp, so
it is not a small change. Cost stays. **Guarded by:**
`tests/kernel/dir_walk_block_reused.sh`.

**A hand-back discard is one command over a Block Group's data region**
(`cetrafs_discard_issue()`). The region is the group's whole data area:
1 GiB by default, and up to 0xFFFFFFFF blocks (16 TiB) with `mkfs -b`.
It runs on the heartbeat's maintenance work item, not on the renewal
timer, so a long UNMAP does not stop the lease renewal. What it delays
is the next maintenance pass, and an unmount waits for a discard in
flight. The 1-second hand-back budget is checked between groups, not
inside one. Splitting the command would not change the lease or the
unknown-outcome rule for the group (a group is released only after its
whole range is known discarded). The cost is device time on a
background path, and a loop device has none to measure.
**Guarded by:** `tests/kernel/handback_budget_first.sh`.

## 25. The per-block address check stays on the map path

Every extent's physical address is checked before I/O is aimed at it:
`cetrafs_extent_addr_check()` (kmod.h) runs `cetrafs_lba_run_check()`,
the box test followed by the one-Block-Group data-region test. The
extent's `ee_start` is 48 bits read off the device, and a checksum
does not prove an address is valid (rule 19). This check is what keeps
an extent that names the inode table or a group's bitmap from being
written through. It stays inline on the map path. On a volume that was
never grown, the group half is one division and two loads; on a grown
one it is a binary search over the group starts held in memory.

**Measured:** a kernel microbenchmark on an FC LUN ran 10 million
checks over one Block Group's data region, with every call on a valid
address, so the full check runs and no refusal path is taken. Run twice,
the check costs about **4.1 ns per call** above the cost of the loop
itself (4.44 and 4.44 ns per iteration against 0.34 ns for the bare
loop). The Block Group half alone costs about 3.1 ns. The per-block
budget is about 27.8 us (36,000 blocks/s, CLAUDE.md invariant 1), so the
check is about **0.015%** of it per call.

The check is not called per block. A function-hit count over 3 GiB of
O_DIRECT transfers (a 1 GiB write, a 1 GiB read of unwritten extents, a
1 GiB read of written extents) recorded 14,599 calls to the Block Group
half, about 0.02 per 4 KiB block, because one lookup covers a whole
extent run (section 11). At that rate the check averages about 0.1 ns
per block.

For context, the same session measured 656 MB/s direct write, 343 MB/s
direct read of unwritten extents and 1.1 GB/s direct read of written
extents, and 2,760 random 4 KiB direct reads per second (about 360 us
average latency). These are one session's figures on a shared array,
not an A/B. No test knob skips the whole check: `cetrafs_lba_bg_check_off`
skips only the Block Group half, and it was not used for these numbers.

**Guarded by:** `tests/kernel/extent_phys_guard.sh` (a forged extent
aimed at the inode table is refused, and the table is not written),
`tests/kernel/extent_aims_bitmap.sh` (an extent aimed at a group's
bitmap is refused), `tests/kernel/dirent_read_addr.sh` (the dirent
reader's address check).

## 26. The owned-block walk reruns on any tree move on the node

`cetrafs_raw_inode_for_each_owned_block()` (file.c) feeds the scrub's
reference set, and a tree move can hide entries from a walk that
overlaps it -- a hidden block reads as unreferenced, and the scrub
frees on that verdict (rule 6). The walk has no inode in hand, so the
overlap test is module-wide (`cetrafs_tree_moves_begun/ended`): a move
in ANY file on the node reruns the walk, and after
`CETRAFS_TREE_MOVE_RERUNS` (200) overlapped passes it answers `-EIO`
and the scrub abandons that cycle, freeing nothing. A per-inode
sequence would rerun only for moves in the file walked; it stays
module-wide because the cost does not justify a second freshness
mechanism on a path whose verdicts free blocks.

**Measured:** 12 minutes on an FC LUN, six preallocated 4 GiB images,
one writer each doing 4 KiB random O_DIRECT writes with an fsync after
every write -- every write converts a preallocated block, the case that
moves the tree most -- with the scrub cycling every second. Of 1,032
walks, 3 reran, once each; none needed a second rerun and none reached
`-EIO`. 44 of 45 scrub cycles completed, the last still running when
the counters were read, and none was abandoned. The tree-move counters
are not exported, so the overlap rate itself was not measured; the
rerun count is the signal. `tree_move_reruns` in procfs `info` counts
reruns in production.

**Guarded by:** `tests/kernel/convert_split_no_flush.sh` case 4 forces
a second pass of the walk (`owned_count_rerun_once`) and checks a count
taken through it. `tests/kernel/split_hides_extent.sh` covers the same
rerun rule on the lookup path (`tree_move_rerun_off` is its control).
No suite stages a move overlapping the scrub's own walk; the rerun
there is the same loop, not a separate test.

## 27. qemu's `aio=threads` fragments an image; `io_uring` and `native` do not

An O_DIRECT write takes the next blocks of its file's reserved run in
the order writes ARRIVE (`cetrafs_get_block()`): submissions are assumed
to come in file order, and qemu's `io_uring` and `native` engines send
them that way. Its `threads` engine does not -- several worker threads
issue one disk's writes concurrently, slightly shuffled -- so the image
is laid out as a shuffle of its write-sized pieces, and the extent tree
keeps one entry per piece (`cetrafs_leaf_array_insert()` merges only
with the last entry).

**Measured** on an FC array, `qemu-img bench -w -t none -s 1M` into a
sparse raw image, extents per GiB:

| engine | depth 1 | depth 4 | depth 16 |
|---|---|---|---|
| `io_uring` (Proxmox's default) | - | 11 | 17 |
| `native` | 16 | 16 | 17 |
| `threads` | 13 | 1,098 | 1,472 |

Reading the fragmented image costs nothing measurable there: a 4 GiB
image of 5,793 extents read sequentially at 4.8-5.6 GB/s and at
8,000-8,300 random 4 KiB IOPS (QD1), against 5.3-5.8 GB/s and
5,300-5,600 for 51 extents. What it costs is the per-file extent limit
(about 258,000): at 1,100-1,500 extents per GiB a disk reaches it at
roughly 170-240 GiB, after which allocating writes to it fail -- and
the online defragmenter, which would merge it, needs the file lock that
`nofilelock` removes.

Not fixed in the allocator: placing reserved blocks by file offset
would lay the pieces out contiguously, but the tree would still not
merge an extent appended out of order with its neighbour, so both
would have to change, on the per-block path. The guidance instead is
the one in the README: leave the disk's `aio` at its default.

## 28. A sparse unit is zeroed before it is named, and born written

A first O_DIRECT write into a sparse file's hole allocates the aligned
64 KiB unit around it (`cetrafs_sparse_unit_alloc()`). It used to go in
preallocated, and the write's completion zeroed the rest of the unit and
marked it written: two WRITE ZEROES, one each side of the block, one
after the other, under the file's exclusive `invalidate_lock`. Every
other first write into the file waited behind those two round trips,
so a 4k random fill of a thin image ran at ~800 IOPS whatever the
queue depth (QD1 ~600).

Now the whole unit is zeroed with one WRITE ZEROES before the extent is
appended, and appended WRITTEN: the write is an overwrite, its
completion has nothing to convert, and one device round trip leaves
the lock path. A zeroing that fails frees the run (nothing names it)
and the block is allocated alone.

**Measured** on an FC array, 8 GiB sparse file, 4k random O_DIRECT
writes, 30 s, 3 rounds interleaved: QD32 802-834 -> 1,157-1,222 IOPS,
QD1 582-622 -> 865-896, QD1 p99 4.3-5.1 -> 1.8 ms; device writes per
first write 2.8 -> 2.0.

What still serialises is that one zeroing, under the inode lock of the
allocating write. Moving it out would mean allocating outside the lock
-- rules 17 and 18 -- and was not done. The other lever is the unit
size (`convert_unit_blocks`), same build and array, two rounds:

| unit | sparse QD32 | space after 35 s | sparse, fdatasync/32 | preallocated, fdatasync/32 |
|---|---|---|---|---|
| 64 KiB | 1,182-1,238 | 2.3-2.4 GiB | 700-977 | 696-903 |
| 256 KiB | 1,829-1,847 | 5.4 GiB | 1,196-1,203 | 926-969 |
| 1 MiB | 4,579-4,615 | 6.5 GiB | 1,649-1,784 | 1,154-1,219 |

A bigger unit costs thin-provisioned space: a scattered 4 KiB first
write takes the whole unit (OCFS2's 1 MiB clusters make the same trade).
The default is 512 KiB (`convert_unit_blocks` 128) since this
measurement: most of the 1 MiB gain at half the space per scattered
first write. At 64 KiB a thin image filled by scattered writes reached
the per-file extent ceiling after ~16 GiB of them; at 512 KiB, ~125 GiB.

**Tried and dropped: zeroing outside the inode lock.** The run was
allocated (on the reservation list) and zeroed before the write took
its lock, and get_block took it. Measured, 3 rounds against the above
at 512 KiB: 1,618-1,625 IOPS against 2,193-3,388 -- slower. Half the
runs were zeroed for nothing (the hint could not see a unit already
partly mapped), and even with that fixed it could not win where it
matters: fio, and qemu's `io_uring` and `native` engines, submit every
write of a disk from ONE thread, so the zeroing sits on that thread's
submission path wherever the lock is. Only zeroing off the submission
path entirely (an async chain, which needs iomap, or a background pool
of zeroed runs) would help. The pool was built later: section 32.
A raw-device probe of the same array: a WRITE ZEROES costs 200-350 us
idle at any size from 64 KiB to 4 MiB, and the array runs them one at a
time (2,000-3,000 a second however many are queued), with or without
unmap allowed.

## 29. A sparse unit the cursor group cannot hold goes to another group

`cetrafs_alloc_pick_bg()` keeps its cursor group while it has a single
free block, to pack groups full (section 2). Near its end that group has
blocks but no run a unit long, and a sparse unit refused there went in
as a single block -- partly mapped for good, so every later first write
into that unit was a single block too, each chopping the cursor group
further. A diagnostic build counted it on a random 4k fill of an 8 GiB
sparse file: 3,270 units refused for want of a run in the cursor group
(always the same group), 16,785 refused afterwards because their unit
was partly mapped, 20,120 single-block allocations in all, and 33,139
extents for the file -- half of them in 3,328 partly mapped units.

Now such a unit goes to another owned group
(`cetrafs_sparse_unit_other_bg()`): where the last one went first, then
the first group whose CACHED free count holds a unit -- a group without
one is passed over on its descriptor, its bitmap never searched. The
cursor is left alone and still takes the single blocks; nothing is
claimed for a unit.

**Measured** on an FC array, Test 2's sparse job (8 GiB, 4k random
O_DIRECT, QD32, 30 s after a 5 s ramp), 3 rounds, a fresh volume per run:

| | before | after |
|---|---|---|
| IOPS | 3,059-3,200 | 10,692-11,153 |
| mean / p99 latency | 10.0-10.5 / 24-31 ms | 2.9-3.0 / 15-18 ms |
| single-block allocations | 19,000-20,284 | 1,240-1,300 |
| partly mapped units | 3,328-3,330 | 65 |
| extents | 32,008-33,302 | 17,559-17,619 |
| descriptor reads | 93.5k | 120.4k |

Unchanged within the rounds' spread: sparse QD1, sparse and preallocated
writes with fdatasync, sequential 64 KiB and 1 MiB fills (and their
extent counts). Regression suite: `tests/kernel/sparse_unit_elsewhere.sh`.

## 30. An O_DIRECT read takes the inode lock shared

`blockdev_direct_IO()` (its `DIO_LOCKING`) took `inode_lock` EXCLUSIVELY
for every direct read, from its entry through the mapping and the
submission. Readers of one file queued behind each other: ftrace put the
helper at 5 us a read with one job and 58 us with eight, while
`cetrafs_get_block()` itself went from 1.4 to 2.1 us. It also hits a
single qemu disk: a legacy direct read cannot be submitted without
blocking, so io_uring hands it to worker threads (7-9 seen), and they
took turns -- 4k random reads 14% below libaio from one job.

Now `cetrafs_file_read_iter()` takes the lock SHARED, as ext4 and XFS
do and as the aligned overwrite already did
(`cetrafs_dio_overwrite_write()`), and calls the helper without
`DIO_LOCKING`. Everything that frees or remaps a block still takes it
exclusively and drains direct I/O first; procfs `dio_shared_reads`
counts the reads that took it shared.

**Measured** on an FC array, 8 GiB file, 20 s per case, 3 rounds
alternating the two builds, means (ranges in brackets):

| | exclusive (before) | shared (after) |
|---|---|---|
| libaio 4k QD32, 8 jobs | 163,433 IOPS [153k-177k], 1,571 us, sys 83% | 217,690 [210k-224k], 1,176 us, sys 76% |
| io_uring 4k QD32 | 72,734 [70.7k-74.4k] | 76,965 [75.5k-79.2k] |
| io_uring 4k QD1 | 2,035 [2,005-2,080] | 2,188 [2,087-2,302] |

Within the rounds' spread: io_uring 64k QD32 (~4 GB/s), io_uring 8k
70/30 QD32, libaio 4k QD32 from one job (62k-103k on the old build
alone). Writes are untouched. Regression suite:
`tests/kernel/dio_read_shared.sh` -- punch, truncate and defrag raced
into a read held between its mapping and its I/O, the defrag with the
lock removed as the control (punch and truncate also drain direct I/O,
so they wait without it), and a 4-reader gain control against the
exclusive lock.

## 31. A reader looks blocks up in the whole sorted extent map

Leaf arrays are append-only, so they hold extents in the order the file
was written, not in file order. A VM image written in random order --
any thin image a guest fills -- ends up with every leaf covering nearly
the whole file: a lookup's index ranges exclude almost nothing, and one
block means scanning most of the leaves, each under its buffer lock. The
16-slot extent cache cannot help: random reads over ~30k extents miss it
almost always. On a 33k-extent image a direct read spent 3.7 ms in
`cetrafs_get_block()`, and 47-53 ms with four readers queued on the same
leaf locks.

Now a reader of a spilled tree that has no current map builds one: every
extent, sorted (`cetrafs_xmap_build()`, at most `xmap_max_runs`, 65,536 by
default, 32 bytes each), and looks blocks up by binary search
(`cetrafs_inode_ext_cache_lookup_hole()`). It answers under the 16-slot
cache's rules: the same key (`file_seq`, depth, root entries, blocks),
the same drop generation, the same trust gate, holes to readers only, and
a preallocated run never. A build is not published if a tree move
overlapped its walk or a drop came since. One reader builds at a time,
and not again within 50 ms, so a write burst does not flatten the tree
on every read. The map is freed at close and evict; procfs counts
`xmap_hits`, `xmap_builds`, `xmap_refused`, `xmap_build_fails`.

**Measured** on an FC array, 16 GiB file of 33k extents written in random
order, 8k random reads over a 2 GiB slice in the array's cache, io_uring
QD32, 16 s per case, 3 rounds alternating builds:

| | before | after |
|---|---|---|
| 1 job: IOPS | 7,226-7,699 | 60,467-75,821 |
| 1 job: time in `read_iter` per read | 3.7-4.0 ms | 6.5-6.8 us |
| 4 jobs: IOPS | 2,408-2,675 | 174,626-209,365 |
| 4 jobs: time in `read_iter` per read | 47-53 ms | 7-24 us |
| `get_block` per call | 3.7-53 ms | 1.0-1.8 us |

PostgreSQL 19 in a VM (pgbench scale 1000, 32 read-only clients, image
of 16k extents laid down mostly in order): 62,499 -> 68,876 TPS, p99
2.21 -> 1.82 ms. Regression suites: `tests/kernel/ext_xmap.sh` (used;
never stale after a punch, shrink and regrow, with a stale-map control;
a build across a tree move refused, with the move check off as the
control) and `tests/kernel/ext_cache_fill_fenced.sh`, which runs its
drop-during-fill race against the map as well as the ring.

## 32. First writes take a unit zeroed ahead

Section 28's one WRITE ZEROES still ran under the allocating write's
exclusive lock, on the submitting thread. Now each mount keeps a stock
of units zeroed in the background (`prezero.c`, `prezero_units`, 128 by
default: 64 MiB per mount at the 512 KiB unit), and a first write takes
one already zeroed; with the stock empty it zeroes inline as before.
The stock is refilled below half: up to 64 units allocated as one run,
zeroed as 4 MiB WRITE ZEROES all in flight together
(`cetrafs_zeroout_issue_split()`), not one after another -- one at a
time the refill made ~380 units a second against ~450 asked for under
load, and a deeper stock did not help (1,024 units: 8.6k IOPS against
9.0k at 32). It is registered against the scrub, given back before any
allocation answers ENOSPC, freed when idle for `prezero_idle_secs`, and
freed at unmount (`tests/kernel/prezero_*.sh`).

**Measured** on an FC array, 8 GiB sparse file, fio 4k random O_DIRECT
QD32, alone: 11.6k -> 15.7k IOPS, p99 7.1 -> 5.2 ms. Under load (OCFS2
and GFS2 running the same job on the same array at once) the misses
fell from 21% to 8% of first writes, but IOPS stayed at about half of
OCFS2's: the next limit was the CPU (section 33).

## 33. A first write carries the read path's map, it does not retire it

Profiled under load after section 32, 59% of the fio thread's CPU was
the leaf scan (`cetrafs_leaf_array_lookup()`, `cetrafs_lookup_leaf()`):
an O_DIRECT write inside the file's size maps through the READ path, and
the sorted map of section 31 was never current -- every unit a first
write added moved the key, 450 times a second. Three changes:

- the append of a born-written unit carries the map
  (`cetrafs_inode_xmap_carry()`): if the map was current for the record
  the append started from, with no drop since, the run is inserted in
  order and the key moved to the new record; anything else (no room, an
  overlap) retires it as before. The map is built with room to grow;
- a build takes `invalidate_lock` shared when it can without waiting
  (trylock: it can run where the lock is held), so no append lands
  between its walk and its store and the map it stores can be carried;
- a first write starting a unit after a mapped block went down the
  single-block path as a stream (section 28's sequential rule), one write
  in 128 under random load, and each one's convert at completion dropped
  the map. A stream is now "starts where this node's last allocation in
  the file ended" (`cetrafs_inode_alloc_end()`), and anything else takes
  its unit.

procfs: `xmap_carried`, `xmap_carry_refused` and
`xmap_carry_refused_why` (no map, retired, a drop since, another stamp,
another shape, full, overlap).

**Measured**, same file and job. Alone: 16.5k -> 27.1-27.6k IOPS, p99 5.0
-> 3.9-4.1 ms. Under load, three runs back to back: 13.4-14.9k IOPS
against OCFS2's 12.5-14.0k (before: 8.6-10.2k against 12.9-15.9k),
p99 6.1-7.2 ms against OCFS2's 8.7-13.8 ms. pgbench load in a guest
unchanged (142 s; OCFS2 148 s in the same round). The guest image ends
with ~12% more extents (5,195 against 4,647): a guest write starting a
unit now takes the unit instead of merging. Regression suites:
`tests/kernel/ext_xmap_carry.sh` (every block read through a carried
map, before and after a remount; control: the run left out) and
`tests/kernel/sparse_unit_alloc.sh` cases 5 and 6 (a sequential fill of
a sized file allocates no unit; a write starting a unit after another
takes it; control: the old rule).

## 34. A record swap at fdatasync compares against the clean cached record

A first write into a preallocated block ends at fdatasync in two swaps of
the inode record -- the tree claim and the publish -- and the same
fdatasync has just read that record forced-fresh each time. Each swap's
first attempt therefore takes its compare image from the buffer cache
(`cetrafs_cas_cached_region()`), uptodate and CLEAN only, after the
swap's own flush, instead of reading the device again. Only
`cetrafs_cas_record_fd_seeded()` asks for it.

It is a seed like the caller seeds above it: a peer's write since makes
the CAW miscompare and the next attempt reads the device. Every verdict
the mutator gives on a cached image -- a refusal, an error, "nothing to
do" -- is re-asked of the device (`cas_seed_reverdicts`), never acted on.

procfs: `cas_cache_seeds`. Test knobs: `cas_cache_seed_off` (the control),
`cas_cache_seed_stale_once` (a peer's swap between the seed and the CAW).

**Measured** (FC array, 4k O_DIRECT write + fdatasync into an
fallocated file, 8 interleaved pairs): 13 device round trips per
converting fdatasync -> 11; median +15%, 6 of 8 pairs ahead, no
miscompare in ~25,000 cache seeds on one node. Regression suite:
`tests/kernel/cas_cache_seed.sh` (fewer device reads than the control;
a stale seed miscompares and the fdatasync still lands; data and fsck).

## 35. O_DIRECT completions into preallocated space convert in batches

A first O_DIRECT write into preallocated space is converted by its
completion, widened to its aligned unit (section 28's convert unit), and
the unit's other blocks are zeroed on the device first -- under
`invalidate_lock` held exclusively, which every completion and every new
mapping of the file also takes. Each completion waited for its own WRITE
ZEROES under the lock, so the file did one zeroing round trip at a time
whatever the queue depth: ~1,200 first writes a second, the completions'
summed waiting 50+ s in a 10 s window, the device idle in between.

Now the completions queued on a file convert in one batch
(`cetrafs_dio_cv_batch()`): one of them leads, takes the lock once, plans
every write's widening (`CETRAFS_GB_CONVERT_PLAN`: the same lookup and
in-flight check, its zeroing queued into one bio chain), waits for the
whole chain once, then converts each write -- the CONVERT pass skips the
zeroing of a unit the plan zeroed for exactly that unit and range. Every
write's in-flight tracker stays until all are converted, so both passes
see the same writes in flight. The next completion still queued leads the
next batch; a waiter holds no lock.

procfs: `cv_batches`, `cv_batched`, `cv_planned`. Test knobs:
`cv_batch_off` (the old path, the control), `cv_lead_stall_ms`,
`cv_plan_skip_zero` (the negative control).

**Measured** on the FC array, same module, `cv_batch_off` toggled, 3
interleaved pairs, fio 4k random O_DIRECT QD16 into a fresh fallocated
16 GiB file, 20 s: no fsync 1,221-1,487 -> 11,869-14,738 IOPS, p99 26-33
-> 5.8-6.7 ms (OCFS2 the same session: 7,395); fdatasync every 32 writes
697-979 -> 2,737-3,140 (OCFS2: 13,353 -- the rest is the fdatasync
itself). Regression suite: `tests/kernel/dio_convert_batch.sh` (writes in
batches; every written block reads back and every other one reads zeros,
none the device's old bytes; control: a plan that does not zero is
caught).

## 36. A tree boundary reads its held-back blocks together

A boundary that writes held-back tree blocks reads each of them from the
device twice: before the writes (BC-31, `cetrafs_deferred_set_current()`:
none changed since it was held back) and after them (F-71,
`cetrafs_deferred_window_check()`: none written over). One block after
another, at ~120 us each on the FC array, they were ~17 + ~17 round trips
of a converting fdatasync -- ~4 ms of its ~9 ms off-CPU once section 35
made the conversions cheap.

They now go out together, up to 32 at a time, each into its own page
with its own status, and are waited for once (`cetrafs_dev_reads_run()`).
The checks are unchanged: each still judges the blocks in their order, so
the first block that differs decides, as the single reads did; a block
whose read-back fails takes the one-block path with its retries, as
before.

Since section 37 these reads run only where this node does not hold the
file's exclusive lock -- nofilelock, a late close, an orphan -- so
that is where the batch still pays; the default mode's own
boundaries no longer read at all.

procfs: `deferred_dev_read_batches`. Test knobs: `deferred_reads_serial`
(the control), `deferred_stale_at`.

**Measured** on the FC array, same module, `deferred_reads_serial`
toggled, 3 interleaved pairs, fio 4k random O_DIRECT QD16 into a fresh
fallocated 16 GiB file, 20 s: fdatasync every 32 writes 2,783-3,187 ->
3,947-4,102 IOPS (p99 21 -> 14 ms); fdatasync every write 974-1,171 ->
1,278-1,378. Off-CPU per fdatasync 9.3 -> 4.7 ms. Regression suite:
`tests/kernel/deferred_read_batch.sh` (the reads batched, none with the
control; a block made to read as changed is named by the batch exactly
as by the single reads).

## 37. Under its own exclusive file lock, a tree boundary does not look for a peer

A boundary that writes held-back tree blocks claims the file's stamp by
CAS (F-71), checks the device still holds what each block was held back
against (BC-31), and reads back what it wrote (F-71). All three look for
ANOTHER node writing the file -- they exist because nofilelock took the
lock away (CLAUDE.md rule 9) -- and they ran in every mode: ~0.85 ms of
a ~3.7 ms converting fdatasync in the default lock mode, where no other
node can even open a file this node writes.

Now the inode's own boundary (`cetrafs_deferred_flush_inode()`, which
holds invalidate_lock throughout) skips them when this node holds the
file's exclusive write lock (`cetrafs_lock_writer_exclusive()`: default
mode, a local writer, not suspended, the tree not cold, not fenced). A
suspend -- the migration handoff -- holds invalidate_lock exclusively
from its own boundary until `lock_suspended` is set, so it cannot overlap
such a boundary; an open claims the lock before it counts as a writer and
the last close counts down before it clears it. The fence witness (F-8)
still runs before the writes. Every other boundary -- a late close, an
orphan, a heartbeat or sync flush, and every boundary under nofilelock --
keeps the checks. The predicate is NOT
`cetrafs_lock_held_for_write_locally()`, whose nofilelock answer is "no
peer has it open" (rule 10).

procfs: `deferred_exclusive_sets`. Test knobs: `tree_flush_exclusive_off`
(the control), `tree_flush_exclusive_loose` (the negative control).

**Measured** on the FC array, default lock mode, same module,
`tree_flush_exclusive_off` toggled, 3 interleaved pairs, fio 4k random
O_DIRECT QD16 into a fresh fallocated 16 GiB file, 20 s: fdatasync after
every write 1,370-1,524 -> 1,971-2,633 IOPS; every 32 writes 3,974-5,305
-> 5,174-5,756. OCFS2 on the same job: 483-678 and 4,628-10,311. A
converting fdatasync is ~2 ms after sections 35-37 (journal rounds ~1.15,
record publish CAS ~0.4, two witnesses ~0.3). Regression suite:
`tests/kernel/deferred_exclusive.sh` (skipped under the lock, never under
nofilelock; control: the presence verdict would have skipped them).

## 38. A sparse unit's stream hint is where the data ended, not the unit's end

A first write that starts a sparse unit where this node's last write
or allocation ended is a stream continuing and keeps the block path
(`cetrafs_sparse_unit_alloc()`). After a unit, the hint used to be the
unit's END, so a strided writer touching one block per unit started the
next unit right there and took a lone block: every second unit. Each
later first write into those 15/16-empty stretches then allocated a
block alone, converted it, and retired the read path's map, so the next
write walked every leaf of a tree that grew by an extent per write. The
hint is now the block after what the allocating call was asked to map,
or where the last write ended (`cetrafs_inode_write_end()`).

**Measured** on the FC array, same module, `sparse_unit_stream_by_alloc`
toggled, 2 interleaved pairs: a 2 GiB sparse file filled with one 4 KiB
O_DIRECT write per 512 KiB (4,096 writes), then 15 s of random 4 KiB
QD1 writes into it. Before: the fill allocated half its steps as lone
blocks (2.11 M sectors), and the random writes took the file from 4,096
to 16,721-17,150 extents at 113 us of submission per write, 1,725-1,813
IOPS. After: every step a whole unit (4.19 M sectors), 61 extents
throughout, 27 us of submission, 1,903-1,966 IOPS (QD1 is bound by the
array's ~0.45 ms). Regression suite: `tests/kernel/sparse_unit_strided.sh`
(every step a unit; a sequential writer still one unit; control: the
old hint gives half the steps a lone block).

## 39. A new allocation does not start in a group's crumbs

`cetrafs_alloc_pick_bg()` stays on the Block Group it is filling (the
cursor, then best-fit by free COUNT) until that count reads zero. A
group with free blocks only in pieces shorter than `CETRAFS_ALLOC_CRUMB`
(32) still has a count, so every allocation that had to start somewhere
new -- an O_DIRECT write whose file run ran out, a zeroed-range
preallocation -- landed in a crumb, and the run it then claimed after
that block got nothing: an extent per crumb. A group whose run search
falls through to single blocks is now marked with its free count
(`cetrafs_sb_bg_mark_crumbs()`), and picked again only once 32 more
blocks are free in it, or when no owned group, Zone Group claim or pool
group has room. The crumbs are still taken before an ENOSPC; after a
pick finds nothing else, the claims are skipped for a second
(`cetrafs_sb_crumbs_recent()`) instead of being retried per allocation.

**Measured** on the FC array: a 64 GiB VM image rebuilt by a 15 GB
database load in the guest, with every allocation traced. Before, 1,477
of 2,514 new allocations got 1-4 blocks for writes of 60-84 blocks, and
1,855 zeroed-range extents of 1-4 blocks sat back to back in the file;
the node owned 34 groups 72% full while the volume was 4% used. Same
module, `alloc_crumbs_first` toggled, back to back: 3,685 extents (114
of 4 KiB, 220 under 512 KiB) against 6,914 (1,283 and 2,177); OCFS2's
image of the same load has 2,992. Load time, sparse random writes and
the 16-writer mail test unchanged within their spread: the mail gap to
OCFS2 is not the image's layout. `alloc_crumb_picks` in procfs counts the
picks that found only crumbs. Regression suite:
`tests/kernel/alloc_skip_crumbs.sh` (a 16 MiB write next to a group of
crumbs: 5 extents, control 3,880; a fill to ENOSPC still takes the
crumbs; fsck clean).

## 40. io_uring issues O_DIRECT overwrites inline (FMODE_NOWAIT)

io_uring issues a request from the submitting thread with `IOCB_NOWAIT`
only to a file that advertises `FMODE_NOWAIT`; otherwise every request
goes to an io-wq worker, and those run the writes to one regular file
one at a time. cetrafs advertised none, so a VM disk on io_uring (qemu's
default) had every write handed off: during a 16-writer mail run in a
guest, all 86,359 of cetrafs's writes against 3,086 of OCFS2's. Files now
advertise it. An aligned O_DIRECT overwrite of written blocks inside
`i_size` -- the steady state of a VM image -- runs the shared-lock
overwrite path with trylocks (`cetrafs_dio_overwrite_write()`); every
other non-blocking write is `-EAGAIN` before anything is mapped, and the
worker redoes it as before. Writes without the flag run unchanged code.
A non-blocking read or write also needs its whole mapping in memory
(`cetrafs_dio_nowait_mapped()`: the file lock held here with a warm
cache, the record cached, every block in the inline extents or the
in-memory map); a cold map would read leaves from the device on the
submitting thread, so it is `-EAGAIN` too. The measurement below predates
that check.

**Measured** on the FC array, same session, qemu `aio` switched between
io_uring and threads on both data disks, interleaved: 96-97% of cetrafs's
writes inline on io_uring, none on threads. cetrafs on io_uring against
threads: mail16 1,811-1,882 msgs/s vs 1,415-1,477, pgbench read-write
8,066-8,195 tps vs 6,828-7,201, read-only 57,413-81,393 vs
34,156-45,872. Host fio, 4 KiB random at depth 32: io_uring now matches
libaio on writes (21,885-24,463 vs 22,961-23,933 IOPS) and leads it on
reads (101,367-106,219 vs 92,713-97,370); it used to trail by 13-20%.
`dio_nowait_writes` and `nowait_punts` in procfs count both outcomes.
Regression suite: `tests/kernel/dio_nowait.sh` (overwrites served,
six kinds of write refused with nothing changed, -EAGAIN at once under
a held lock, fio on io_uring with verify, a cold map of 2,048 extents
declined; controls: without the flag every request goes to a worker,
and with `nowait_map_unchecked` the cold read is served).

## 41. Where a random fill pays its seeks: placement, the cursor, defrag

A thin VM image is filled in whatever order the guest writes it. The
allocator's cursor puts each first write at the next free place, so the
image lies on the device in WRITE order and reading it in file order
seeks for every unit. Offset placement (`kmod/place.c`, `sparse_place`,
TEST ONLY, off) puts each unit at its file offset inside a 64 MiB
stretch per window instead. It does what it says -- 128 extents for an
8 GiB fill, against 16,000-130,000 -- and on spinning disks it does not
remove the seeks, it moves them: the device now receives the fill's
writes in random order. Measured on an iSCSI volume backed by spinning
disks (1 GbE), 4 images x 2 GiB, random 64 KiB writes, write-through:

| 64 KiB unit | fill | 1 image read | 4 at once |
|---|---|---|---|
| cursor | 106-110 s | 33 MiB/s | 32 MiB/s |
| placement | 437 s | 34 MiB/s | 108 MiB/s |
| cursor, then defrag of each image | 106 s + ~300 s per image | 94 MiB/s | 110 MiB/s |

- **Why placement's fill is 4x slower:** the device trace shows it. With
  the cursor, 76% of the device's writes began where the previous one
  ended and merged to 108 KiB; placed, 0%, at 53 KiB. On the same volume
  and an already-written file, 64 KiB writes ran at 1538 IOPS in order
  and 485 at random. The stock of zeroed units explains only ~9% (the
  cursor with the stock off: 1089 IOPS against 1192).
- **Why placement's single-image read did not improve there:** this
  volume keeps blocks in the order they arrive. A file written
  sequentially reads at 101 MiB/s; the placed image, in file order on
  the volume but written at random, reads at 34. Defrag rewrites an
  image in one sequential pass, so it reads at 94.
- **On FC** (same session, interleaved) placement costs the fill 5-12%,
  all of it the zeroing that a placed unit cannot take from the stock
  (the stock turned off costs the same), and reads are no slower: equal
  at 4 requests in flight, 6-9% faster at 16-32. A single-run read A/B
  at depth 4 showed -20% to -37%; three repeats put it inside the noise.

Defrag needs room to move into. It used to search only the groups the
node held, which a random fill leaves full of the very fragments to
move: it failed ENOSPC with the volume 83% free. It now claims a group
(`docs/internal/BUG-CLASSES.md` class 62). Its I/O is real -- ~7 MiB/s
of random reads on these disks -- which is why throttling it is the
open question, not whether to run it.

## 42. The sparse unit follows the device: 64 KiB on spinning disks, 512 KiB on flash

A first write into a hole allocates a whole aligned unit and zeroes it in
place (WRITE ZEROES); one into preallocated space marks the unit around
it written and zeroes the rest. The unit was 512 KiB everywhere, sized on
a FC array, where zeroing costs the same at any size (section 28). On
spinning disks the device writes the zeros, so a 64 KiB write paid for
512 KiB of writing. The mount now takes the unit from `sparse_unit=` or,
by default, from the device: 64 KiB when it reports itself rotational,
512 KiB otherwise (`cetrafs_unit_auto()`).

A timing at mount was tried first and dropped: on the spinning-disk
volume it measured 400 us for both sizes, the array's cache absorbing one
zeroing at idle and not the thousands of a fill.

**Measured** (64 KiB random writes, a flush every 32, 4 images per node):

| | 512 KiB unit | 64 KiB unit |
|---|---|---|
| spinning disks, one node, preallocated images | 118 IOPS | 526 |
| spinning disks, one node, thin images | 327 IOPS | 1,184 |
| spinning disks, three nodes, thin images (VM bench fill) | 218 IOPS | 1,025 |
| FC array, one node, preallocated images | 8,051 / 6,152 | 5,411 / 4,930 |

On the spinning disks the preallocated fill had spent 29% of its samples
waiting for the mapping lock behind the zeroing of the unit around
another write; with 64 KiB units, where a 64 KiB write is the whole unit,
there is nothing beside it to zero. On FC, auto keeps 512 KiB: 8,296 and
6,530 IOPS, the same as before. In the three-node VM bench, steady,
randread, install and boot did not move. Regression suite:
`tests/kernel/sparse_unit_auto.sh` (the option, auto on a rotational and
a non-rotational loop device, the widening of a preallocated write). The
harness pins the unit for every other suite (`CT_UNIT`, default 1 block: no unit).

## 43. Background defrag keeps between a floor and a ceiling

A background pass (`auto_defrag=1`) used to run flat out, its only brake
a fixed delay between steps. The disk is the VMs': now a pass uses what
they leave, between two lines it never crosses
(`cetrafs_defrag_throttle()`, between steps, locks dropped):

- the CEILING while the device is quiet: `auto_defrag_max_iops`, or 25%
  of the most requests per second this node has seen the device complete
  (`auto_defrag_iops_pct`), learnt from the steps' first 100 ms;
- the FLOOR while it is busy: `auto_defrag_min_iops`, or 2% of that peak
  (`auto_defrag_floor_pct`, at least 20). Never nothing: a datastore that
  is always busy is still tidied.

Busy is other I/O on this node above 5% of the peak while the pass is
idle, or -- a peer's load, which no counter here sees -- the pass's own
requests costing twice their quiet time. The pass counts its own work in
4 KiB operations: counted in requests, a step over 64 KiB fragments was a
dozen, under any floor, and the brakes never engaged while the pass
seeked 5 MB/s through a busy spinning disk. `defrag.cetra` is not braked.

**Measured** (spinning-disk NAS, one node; steady 16 KiB random load,
70% reads, on a 2 GiB image; the janitor on another 2 GiB image of
32,752 extents; 2 minutes a round; peak learnt ~10,000/s, so ceiling
~2,500 and floor ~200 operations/s):

| | load IOPS r/w, cycle 1 | cycle 2 | defrag moved, 2 min |
|---|---|---|---|
| defrag off | 1,976 / 849 | 2,455 / 1,054 | 0 |
| floor and ceiling (defaults) | 2,357 / 1,013 | 1,856 / 797 | 44 / 55 MiB |
| unbraked | 1,793 / 771 | 2,508 / 1,076 | 310 / 185 MiB |
| no load: defaults / unbraked | | | 364 / >= 512 MiB |

Under load the defaults move 5x less and spend the round held at the
floor and the ceiling; idle, they move ~3 MB/s. What the load gains is
not shown here: it swings +-25% with the array's cache from round to
round, in both directions (TODO.md). Earlier designs, measured the same
way: a fixed 20% duty cycle cost the load as much as no brake at all
(the array's cache, not its disk time, was what the pass took). Suite:
`tests/kernel/defrag_throttle.sh` (each line, busy and the floor, the
backoff, a pause ended by an open, an unlink; the harness turns the
brakes off for every other suite).

## Measured baseline

On the reference hardware -- an enterprise FC array over 32GFC multipath (two
active/optimised paths under ALUA), arm64 Proxmox nodes, cetrafs 0.6+
with the allocator and statfs work below in place:

| workload | cetrafs |
|---|---|
| `dd bs=1M oflag=direct` (in-place rewrite) | **613-710 MB/s** |
| `dd bs=1M iflag=direct` (read) | **1.0-1.2 GB/s** |
| `dd bs=1M oflag=sync` | 340-424 MB/s |

The cetrafs direct figures are the range across 8 runs spread over three
nodes. **Quote the range, never a single number**: one node alone
produced 622, 707 and 624 MB/s on consecutive runs, so the spread within
a node is as wide as the spread between nodes.

For scale against the work recorded below: the same test measured
120 MB/s when the statfs-sweep regression was found, and the 0x0003
baseline it was compared against was about 200 MB/s.

What these numbers are NOT: a controlled benchmark. See the noise floor
in the measurement notes at the end.

**Always measure the raw device in the same session before concluding
anything about cetrafs.** The array is shared, and its own figure moves:
on 2026-10-29 the same LUN measured 564 MB/s at `bs=1M oflag=direct`
with no filesystem in the path at all, while cetrafs on it measured
470-543 -- 83-96% of a ceiling that was itself below this table's range.
A session that skips the raw control reads that as a 30% regression in
cetrafs. The same session A/B'd 0.9 against 0.8.2 on a freshly made
volume and found them within the run-to-run spread (0.9: 436 then 461;
0.8.2: 510 then 470), which is what the range above is warning about.

---

## Before changing any of this

- Loop-backed `make check` will **not** catch a regression in this file.
  Re-measure on real hardware, or on `ctest/`.
- A second write to the *same* filename overwrites already-allocated
  blocks and never calls `cetrafs_alloc_pick_bg()` at all. Benchmarking
  allocation needs a fresh filename every run; comparing an overwrite
  against an allocation has produced a wrong conclusion in this repo more
  than once.
- **The SAN is shared with production load, so throughput is not a
  controlled variable.** The same `dd` on the same build has measured
  505 MB/s and 695 MB/s on different nodes at different times. Any A/B
  taken minutes apart, or on two different nodes, is confounded by
  whatever else is hitting the array. Interleave the two configurations
  (A, B, A, B) and treat a difference smaller than the spread between
  repeats of the SAME configuration as noise.

  **That spread has been measured, and it is large.** Two back-to-back
  runs of the identical command on one node, same build, same file:
  678 vs 576 MB/s written (18% apart) and 1.1 GB/s vs 859 MB/s read
  (28% apart). So a single-run A/B showing less than ~30% difference
  measures nothing. A conclusion was drawn here from a 9.58 vs 10.33 s
  pair -- 8%, comfortably inside the noise -- and it was wrong.
- `/proc/fs/cetrafs/<dev>/info` exposes the counters that make these
  visible without a profiler: `bg_pick_cursor` / `bg_pick_scan` (is the
  per-block path scanning?), `bg_desc_kept` / `bg_desc_refreshed` (are
  sweeps wiping our own cache?), and `cas_ops` / `cas_miscompares`.
