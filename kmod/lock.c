// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * lock.c -- the cross-node exclusive open-file lock.
 *
 * A whole-file, VMFS-style lock ("exactly one node has this open for
 * writing"), not POSIX byte-range fcntl. Opening for write while
 * unlocked claims CETRAFS_LOCK_EXCLUSIVE for this node; any open, read
 * or write, from a different node is then -ETXTBSY. Also home to
 * cetrafs_inode_info and the alloc_inode/free_inode plumbing, since the
 * local counts below need somewhere per-inode to live.
 *
 * Three rules, each guarding a real corruption window:
 *
 *  - The on-disk claim drops when this node's LAST local write-opener
 *    closes, not on any close by the holder. Two local write opens and a
 *    release on the first would let a peer claim the file out from under
 *    the second. Hence lock_writer_count.
 *
 *  - A foreign claim is -ETXTBSY only while the holder's heartbeat is
 *    fresh (node.c's cetrafs_node_is_stale()). Once stale the open
 *    proceeds and a write-open reclaims the lock, so a crashed node does
 *    not wedge the file forever.
 *
 *  - The write-side claim is one compare-and-swap, like every other
 *    contested claim here: it lands only on the exact record the
 *    decision was made against, so two nodes that both read LOCK_NONE
 *    cannot both win. A miscompare returns -ETXTBSY. The record is read
 *    again after a claim for its content (cetrafs_lock_reread_claimed()),
 *    not to confirm the claim. Release only ever clears this node's own
 *    ownership.
 *
 * On this node's FIRST local open, cetrafs_lock_open() also refreshes
 * the in-core stat fields and drops stale page cache from the same fresh
 * read -- otherwise a file written and closed on one node reads back as
 * 0 bytes on the other. Only the first: a second local opener must keep
 * seeing this node's own unflushed writes.
 */
#define pr_fmt(fmt) "cetrafs: " fmt

#include <linux/atomic.h>
#include <linux/buffer_head.h>
#include <linux/delay.h>
#include <linux/filelock.h>
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/maple_tree.h>
#include <linux/mutex.h>
#include <linux/pagemap.h>
#include <linux/slab.h>
#include <linux/timekeeping.h>

#include "kmod.h"

/* How many times the freshness gate decided a PEER had republished a
 * file and dropped this node's cached extent tree + page cache for it.
 * Expected to be ~0 on a node writing its own files: a nonzero rate
 * there means the gate is firing on our own publishes, which collapses
 * I/O to a continuous re-read of the LUN while nothing fails and dmesg
 * stays silent. That shipped once; file_cache_drops is how a test sees
 * it. */
atomic64_t cetrafs_file_cache_drops = ATOMIC64_INIT(0);
atomic64_t cetrafs_verdict_fills = ATOMIC64_INIT(0); /* foreign-opener verdicts read from the device */
atomic64_t cetrafs_settled_fills = ATOMIC64_INIT(0); /* ... and published by a peer check that read it anyway */
atomic64_t cetrafs_read_stamp_fills = ATOMIC64_INIT(0); /* reader file_seq checks read from the device */

/* Reconciles COMPLETED by the deferred worker. Every drop must be
 * followed by one: until it lands the inode reads every tree block
 * forced-fresh, which is a device round trip per read. A drops count
 * that outruns this one means inodes are stuck on the slow path --
 * which is exactly what "the VM is extremely slow" looked like. */
atomic64_t cetrafs_file_cache_reconciles = ATOMIC64_INIT(0);

/* Default-mount lock suspensions and resumptions (flock(LOCK_UN)/(LOCK_EX)
 * on a file this node auto-locked). A suspend that is never resumed shows
 * up here as a gap, which is what an orchestrator leaking handoff windows
 * looks like from outside. */
atomic64_t cetrafs_lock_suspends = ATOMIC64_INIT(0);
atomic64_t cetrafs_lock_resumes = ATOMIC64_INIT(0);

/* Poll interval for a blocking flock(LOCK_EX) waiting on a held lock
 * (local or a peer). The on-disk claim is a non-blocking CAS, so blocking
 * is an interruptible retry, same as the cluster filesystems' glock wait. */
#define CETRAFS_FLOCK_POLL_MS 100
#define CETRAFS_FLOCK_POLL_MAX_MS 1000 /* a peer opener: backoff ceiling (M-26) */

/*
 * Private per-inode state. lock_mutex serializes this node's own
 * concurrent local opens/closes of the same inode against each other
 * (so two local opens racing to claim the lock, or two local closes
 * racing to release it, can't both see a stale on-disk snapshot);
 * cross-node exclusion is the on-disk lock_mode/lock_owner_node
 * themselves, not this mutex -- it has no reach outside this node.
 */
/* P14: up to CETRAFS_EXT_CACHE_MAX remembered extents per inode,
 * all under the one record key (see cetrafs_inode_info.ext_valid). */
#define CETRAFS_EXT_CACHE_MAX 16
struct cetrafs_ext_ent {
    u64 block; /* first file-relative block covered */
    u32 len;   /* how many blocks */
    u64 lba;   /* device block 'block' lives at */
    bool uninit;
    /* [block, block + len) is a HOLE: no extent maps any of it under the
     * key (cetrafs_inode_ext_cache_store_hole()). Answered to readers
     * only; lba and uninit are meaningless. */
    bool hole;
};

struct cetrafs_inode_info {
    /* When this node last adopted the record's identity (seconds);
     * cetrafs_inode_label_may_be_stale(). Under inode_lock. */
    time64_t label_seen_at;
    /* The record's crtime (disk form) as last read or created here;
     * written once at birth, so any copy is current. */
    u64 crtime;
    /* This inode's held-back tree blocks (leafdefer.c), so a boundary
     * walks its own and not the mount's. Under the mount's deferred
     * xarray lock; emptied at eviction. */
    struct list_head deferred;
    struct mutex lock_mutex;
    atomic_t lock_writer_count;     /* this node's local open-for-write refcount */
    atomic_t read_opener_count;     /* this node's local open-for-READ refcount:
                                     * the on-disk presence bit is set on 0->1 and cleared on
                                     * 1->0, so repeated local opens cost nothing on the wire */
    atomic_t lock_local_open_count; /* this node's local open refcount, read+write alike */
    atomic_t wb_walkers; /* writeback tree walks in flight (cetrafs_inode_wb_walk_begin(), BC-9) */
    /* Tree blocks reserved for a convert that must append through the
     * tree after shrinking a full leaf (cetrafs_tree_resv_fill()). Under
     * invalidate_lock held exclusively. Kept between converts while the
     * file is open for write -- provisioned once, not per convert
     * (review F-5) -- each published in the reservation registry while
     * held, since it is set and named by nothing (the scrub's leak);
     * given back at a write close and at eviction. */
    u64 tree_resv_lba[4]; /* two appends: the written block, the tail */
    u32 tree_resv_bg[4];
    struct cetrafs_resv_span tree_resv_span[4];
    unsigned int tree_resv_n;
    bool tree_in_convert_append; /* test-only: cetrafs_convert_append_nospc */
    /*
     * Speculative allocation reservation: a contiguous run claimed in
     * the bitmap ahead of need and handed out one block at a time by
     * cetrafs_get_block() without re-entering the allocator.
     *
     * __block_write_begin() hands get_block a single block at a time, so
     * a qemu-img convert made 588,415 allocator calls for 2.24 GiB.
     * Claiming a run collapses that by the run length, and because the
     * run is contiguous the extents MERGE, so the tree stays small and
     * the journalled per-extent leaf write collapses with it.
     *
     * resv_remaining blocks from resv_next are MARKED IN THE BITMAP but
     * referenced by no extent, so whatever is left must be freed on
     * release or evict -- cetrafs_inode_drop_reservation(). That is the
     * dangerous part; the background scrub is the safety net, not the
     * plan.
     *
     * Guarded by its OWN spinlock, NOT lock_mutex, and that is
     * load-bearing: cetrafs_lock_release() holds lock_mutex across
     * filemap_write_and_wait(), which can re-enter cetrafs_get_block()
     * via writepages -- the very caller that takes a reservation.
     * Reusing lock_mutex self-deadlocks on an unmapped block at
     * writeback. (Allocation normally happens at write_begin, so
     * writeback finds everything mapped and never gets there, which is
     * why no test hangs. A filesystem must not rely on that.)
     *
     * A spinlock suffices: every critical section is a few assignments.
     * Freeing a stale remainder does I/O and happens after the unlock.
     */
    spinlock_t resv_lock;
    u64 resv_next;      /* next free LBA of the run */
    u32 resv_remaining; /* blocks left in it */
    u32 resv_bg;        /* which BG they came from (for freeing) */
    /* Length of the NEXT run to ask for: doubles each time the file
     * streams through a whole run, back to the base after a jump or a
     * close. See cetrafs_inode_next_run_len(). 0 = not started. */
    u32 resv_run;
    /* Bumped by every install (cetrafs_inode_set_reservation()), under
     * resv_lock. The span is re-pointed or unpublished only by whoever
     * still holds the latest install, so a drop or an older install that
     * did I/O in between cannot unpublish or overwrite a newer run's
     * span (audit B-9). */
    u32 resv_gen;

    /*
     * The same run, published to the mount so the background scrub can
     * see it -- guarded by the SB's resv_list_lock, not resv_lock above.
     *
     * The scrub frees a block whose bitmap bit is set and which no
     * inode's extent tree references. A reserved run is exactly that,
     * for as long as the file stays open, so without this the scrub
     * reclaims a live reservation and the owner then hands those blocks
     * out anyway -- two files, one block. The span covers the WHOLE run
     * including the part already consumed: over-covering only ever makes
     * the scrub keep a block, and the consumed part is extent-referenced
     * anyway.
     */
    struct cetrafs_resv_span resv_span;

    /*
     * Blocks a BUFFERED write mapped over preallocated (uninit) extents
     * and has not yet converted (file.c, CETRAFS_GB_BUF). The tree says
     * "reads as zeros" until the data is on the device; this set is what
     * lets THIS node read its own data meanwhile. A maple tree of merged
     * logical-block ranges, all valued xa_mk_value(1). Written only under
     * invalidate_lock held exclusively; read locklessly (RCU mode).
     * pending_wb_err is the mapping's writeback error cursor sampled when
     * the set went from empty to non-empty: a writeback error since then
     * means some of its blocks may never have received their data, and
     * nothing in the set may then be converted.
     */
    struct maple_tree pending;
    /* O_DIRECT writes in flight into preallocated blocks of this file:
     * one tracker per DIO, from its mapping to its completion (file.c,
     * cetrafs_dio_end_io()). Their data may be on the device before the
     * completion converts it, so a unit convert must not zero those
     * blocks (cetrafs_unit_dio_busy(), G-1). Under dio_track_lock. */
    struct list_head dio_tracks;
    spinlock_t dio_track_lock;
    /* O_DIRECT completions waiting to convert, batched: one of them leads
     * and converts every queued one under a single hold of
     * invalidate_lock (file.c cetrafs_dio_cv_batch()). Under cv_lock.
     * cv_plan is the leading batch's zeroing plan, read by the convert's
     * widening; set and cleared under invalidate_lock held exclusively. */
    spinlock_t cv_lock;
    struct list_head cv_queue;
    bool cv_leading;
    struct cetrafs_cv_plan *cv_plan;
    errseq_t pending_wb_err;
    /*
     * A conversion marked its blocks written in core, and the device
     * flush that makes them durable was refused (file.c
     * cetrafs_convert_pending()). The set is empty by then, so this flag
     * is what keeps the last close retrying and stopping the mount, as
     * the set did before the flush moved out of the locks.
     */
    bool conv_unflushed;

    /* The record's stat fields as this node last saw them, under
     * resv_lock (it is the inode's general-purpose short spinlock; this
     * is a handful of field copies, never I/O). See
     * cetrafs_stat_baseline in kmod.h for why ->write_inode needs it. */
    struct cetrafs_stat_baseline stat_baseline;

    /*
     * The last extent cetrafs_tree_lookup() resolved for this inode --
     * ext4's old i_cached_extent, and for the same reason.
     *
     * The buffered write path hands get_block ONE block at a time by
     * contract, so a 1 MiB write is 256 lookups, and each walks the
     * tree from the record down. On a compact file that costs nothing
     * (the root slots exclude everything). On a file with thousands of
     * extents -- a VM image written in place for months -- the
     * ei_block_end range filter stops excluding, because every leaf
     * ends up covering a wide, sparse span: measured at 6.68 leaf+index
     * reads per lookup on an 8221-extent file, against 0.00 on a
     * 2-extent one, and the per-block cost went 1.15 us -> 4.98 us with
     * throughput halved. Consecutive blocks almost always fall inside
     * the extent the previous lookup just resolved, so remembering one
     * extent answers them with no walk at all.
     *
     * KEYED ON THE RECORD IT CAME FROM: file_seq, depth, entries,
     * blocks. Every caller of cetrafs_tree_lookup() passes a freshly-read
     * record (overlaid with the shadow, which carries the file_seq it was
     * staged from), so a mutation that changed the map changes the key
     * and the entry simply misses. The counts alone were not enough:
     * they RECUR -- for a spilled tree the root entry count barely moves,
     * so a punch of k blocks and a later allocation of k brought the key
     * back over a different map, and safety rested on every rewrite
     * dropping the entry inside its exclusion. file_seq is restamped by
     * every publish -- punch, truncate, a defrag relocation -- and never
     * returns, so an entry from before a publish misses forever after
     * it whatever the drops do (rule 10: a change stamp, not a summary).
     * The drops stay, for the shadow-only changes between publishes,
     * which only append and convert uninit to init (never cached).
     *
     * Only consulted while cetrafs_lock_held_for_write_locally() holds
     * -- the same predicate that decides a CACHED leaf block may be
     * trusted at all (cetrafs_read_tree_bh()). The entry is derived
     * from those very blocks, so it is valid exactly as long as they
     * are and never a window wider. Guarded by resv_lock.
     */
    bool ext_valid;
    u8 ext_n;    /* entries in ext_ent that answer, under the key */
    u8 ext_next; /* ring slot the next store replaces once full */
    struct cetrafs_ext_ent ext_ent[CETRAFS_EXT_CACHE_MAX];
    u16 ext_key_depth;
    u16 ext_key_entries;
    u64 ext_key_blocks;
    u64 ext_key_seq; /* the record's file_seq: the change stamp */
    /* Bumped by every drop: a walk samples it before reading the tree
     * and its store is refused if it moved, so a fill that read before
     * a drop never lands after it (class 41). */
    u32 ext_gen;

    /* Offset placement (place.c): for each window of the file, the
     * device address its first block goes to -- a HINT, never a
     * mapping. Values only (xa_mk_value); place.c's marker bit is
     * "searched, no free stretch". Its own lock (the xarray's); emptied
     * at evict. */
    struct xarray place_hints;
    /* The WHOLE extent map of a spilled tree, sorted, for the read path
     * (cetrafs_inode_xmap_store()): a VM image's random reads land
     * anywhere in ~16k extents, so the ring above missed 87% of them
     * and each miss walked the tree -- ~13 us of a read's ~16-32 us in
     * the filesystem, where OCFS2 spends 2-4 us in all. Answers under
     * exactly the ring's rules: the same key (xmap_key_*), the same
     * generation (a drop marks it invalid; a build that began before a
     * drop is refused), the same trust gate, holes to readers only, and
     * a preallocated run never (it is answered as a miss). Under
     * resv_lock; freed by the next store, at close and at evict. */
    struct cetrafs_smap *xmap;
    bool xmap_valid;
    u16 xmap_key_depth;
    u16 xmap_key_entries;
    u64 xmap_key_blocks;
    u64 xmap_key_seq;
    unsigned long xmap_next_build; /* jiffies: no build before this */
    unsigned long xmap_building;   /* bit 0: a build is running */

    /* The sorted extent map fiemap and SEEK_DATA/SEEK_HOLE walk
     * (cetrafs_inode_sorted_runs()), kept between calls: sorting a
     * fragmented image's ~258k extents was ~47 ms per call, and filefrag
     * makes hundreds. Keyed on the tree's IDENTITY -- every tree block's
     * address, eh_generation and tail CRC, all restamped by every edit
     * (cetrafs_tree_identity()) -- and the key is recomputed and compared
     * at every use, so a stale map is never walked (class 51). Under
     * resv_lock; dropped at every close and at evict, so it lives only
     * while the file is open. */
    struct cetrafs_smap *smap;

    u64 generation; /* on-disk cetrafs_inode_t.generation this object was
                     * instantiated from (v0x0008) -- the cross-node
                     * inode-number-reuse detector; see inode.c */

    /* nofilelock metadata-freshness gate. With the exclusive lock OFF there
     * is nothing to guarantee "no peer can be changing this file", so a
     * cached extent tree / inode record is trustworthy only while this node
     * is the SOLE opener. A foreign bit in the on-disk read_open_nodes
     * presence mask means the file is open on another node too -- a handoff
     * in progress (a live migration) -- so metadata must be read fresh for
     * the duration. The mask is re-read at most once/sec (cheap) and the
     * verdict cached between, so steady-state I/O by the sole opener pays
     * nothing. Only consulted under nofilelock; the default lock uses
     * lock_writer_count. */
    unsigned long foreign_open_word;    /* cetrafs_verdict_word(): generation, valid, verdict */
    unsigned long foreign_open_checked; /* jiffies of the last presence read */
    /* Bumped by every invalidation of the two verdict caches (this one
     * and read_seq_word below). A fill publishes the generation it read
     * BEFORE its device read, and a verdict is trusted only while that
     * is still the current one -- so a fill that began before an
     * invalidation can never land after it as current (audit
     * 2026-11-05, N8; cetrafs_lock_expire_verdicts()). */
    atomic_t verdict_gen;
    /* Single-flight for the foreign-opener refill (cetrafs_inode_foreign_
     * opener_cached()): the task that finds the verdict expired reads the
     * device once, and the rest wait for the word it publishes. Taken
     * only on expiry, never on the cached path. */
    struct mutex verdict_fill_lock;

    /* Defrag pin (defrag.c, incremental mover): while set, the mover is
     * relying on this node's on-disk exclusive lock staying held, so the
     * last-writer close defers the on-disk release to the mover's own
     * cetrafs_lock_defrag_end(). Opens/closes/writes proceed completely
     * normally throughout -- the incremental mover holds inode_lock only
     * per small chunk, and the file-level lock it pins is OURS either
     * way (pre-held by local writers, or claimed by the mover itself
     * when there were none). */
    bool defrag_pinned;
    /* The pin's lock was claimed by the pin itself and is the pin's to
     * give back at defrag_end, writers or not: under nofilelock a writer
     * never holds the lock, so none will release it (A-14). */
    bool defrag_owns_lock;
    /* The last writeback publish of this record failed: sync_fs retries it
     * and reports it (audit L16). */
    bool wb_publish_failed;
    atomic_t defrag_queued; /* dedup: one pending background request per inode */
    atomic_t zscan_queued;  /* dedup: one pending zero scan per inode (zscan.c) */
    unsigned long zscan_next; /* jiffies before which no zero scan is queued again */
    /* jiffies before which an APPEND does not re-queue this file: set
     * when the janitor declined it (cetrafs_lock_defrag_quiet()). */
    unsigned long defrag_quiet_until;
    /* Until when the janitor leaves this file alone: it gave it up to a
     * peer that asked (cetrafs_lock_wait_yield()). A request queued
     * before the ask would otherwise pin it again at once, and the
     * peer, finding the same node relocating, waits on. */
    unsigned long defrag_yielded_until;
    /* jiffies before which no trigger queues this file again: set when a
     * background pass on it ends, whatever its outcome
     * (cetrafs_lock_defrag_pass_done(), auto_defrag_interval_secs). */
    unsigned long defrag_next_pass;
    /* Lock suspends in progress that asked the mover to stop. While
     * nonzero the mover stops at its next step boundary and no new pass
     * pins the file (cetrafs_lock_defrag_begin()): held by the suspend
     * until it has decided, so a pass cannot pin again between the old
     * one ending and the suspend re-taking lock_mutex. A count, so two
     * suspends do not end each other's request. */
    atomic_t defrag_stop_asks;
    /* A pass on the file was cancelled by this node's own stop ask (a
     * first local open, a suspend): the last local close judges the
     * file again (cetrafs_defrag_rejudge()), since a read close queues
     * nothing of its own and the pass handed back at the cancel finds
     * the opener still there. */
    bool defrag_rejudge;

    /* Userspace-driven explicit whole-file lock (flock(2), cetrafs_flock).
     * Option A / fd-scoped: the fd that acquired the lock, NULL when this
     * node does not hold it. Released by flock(LOCK_UN) or by that fd's
     * close, so a crashing holder cannot wedge the file. Only ever set
     * under nofilelock -- the default mount's lock is automatic. Guarded by
     * lock_mutex. */
    struct file *explicit_lock_file;

    /* A last writer's close whose publish failed still owes what it
     * would have withdrawn after it: the presence bit (one
     * read_opener_count reference kept per such close -- a count, as a
     * later writer's close can owe another before any lands) and, for a suspended
     * writer, its mark in suspended_writer_nodes. Withdrawing them over
     * an unpublished record told a peer the file was free while this
     * node's shadow tree could still land over the peer's changes
     * (audit H3). Settled by the first publish that lands
     * (cetrafs_lock_settle_close()). Guarded by lock_mutex. */
    unsigned int close_owes_presence;
    bool close_owes_suspend_mark;
    /* nofilelock: this node's bit in write_open_nodes is set (or a clear
     * of it did not land). Set by a write-open, cleared once the last
     * writer's publish has landed (cetrafs_lock_settle_close()) or with
     * the presence bit. Guarded by lock_mutex. */
    bool writer_bit_published;

    /* DEFAULT mount only: this node has surrendered this inode's
     * automatic lock on request (flock(LOCK_UN)) while still holding it
     * open for write. The lock is gone from the record, so a peer may
     * claim it; our writers carry on untouched, because the lock only
     * ever gated open(). Taken back by flock(LOCK_EX), or dropped when
     * the last local writer closes.
     *
     * While set, this inode must be INDISTINGUISHABLE from a nofilelock
     * inode -- on the device (our bit is published in read_open_nodes,
     * which a default-mount writer otherwise never sets) and in core
     * (both cache predicates below take the nofilelock branch). That is
     * what lets every destructive path -- unlink, rename, link,
     * truncate, setxattr, evict, scrub -- keep working unchanged: they
     * all ask the device "is anyone still using this file?", and
     * presence is the only answer left once the lock is gone.
     *
     * Guarded by lock_mutex for mutation; READ_ONCE on the per-block
     * read path, where it must stay a plain in-core bool. */
    bool lock_suspended;

    /* O_DIRECT overwrites running under the SHARED inode_lock right now
     * (file.c, cetrafs_dio_overwrite_write()). Raised and lowered only
     * under that shared lock, so it is non-zero only while no exclusive
     * i_rwsem holder can run; cetrafs_direct_IO() reads it to choose the
     * block-mapping variant. Atomic because the shared holders are many. */
    atomic_t shared_dio_writers;

    /* Serializes THIS node's own threads over the per-inode namespace
     * lock (nslock.c); the on-disk field arbitrates between nodes. Kept
     * separate from lock_mutex, which guards open/close refcounting --
     * a namespace op and an open of the same inode must not block each
     * other. */
    struct mutex ns_mutex;

    /* A record update staged by the operation the namespace lock is
     * bracketing, applied by the RELEASE instead of being written
     * separately.
     *
     * The release is already a compare-and-swap of this very record --
     * it has to be, since the lock lives in the record -- so carrying
     * the operation's own field updates in it costs nothing and saves a
     * whole synchronous 4 KiB write, ~38 ms on the real LUN. It is also
     * strictly safer than what it replaces: a blind write followed by a
     * separate CAS becomes one atomic verify-and-update.
     *
     * Written to the buffer cache unsynced when staged, so a later read
     * INSIDE the same operation (rename touching one directory twice,
     * say) sees it; the staged copy is what the release actually
     * publishes, because the CAS compares against the DEVICE and a
     * cached-only image would miscompare and be re-read away.
     *
     * Guarded by ns_mutex, which the staging and the release both hold.
     */
    bool ns_staged;
    bool ns_staged_fd; /* the staged record also changed FILE-domain fields (dir growth/shrink) */
    cetrafs_inode_t ns_record;
    u32 ns_nlink_base; /* device nlink when the record was staged -- lets the CAS publish nlink as a DELTA, not a
                          wholesale overwrite that reverts a peer's change */

    /* The task currently holding this inode's namespace lock (NULL when
     * unheld). Lets cetrafs_write_vfs_inode() tell "the caller itself
     * holds the lock -- the write is the operation's own persist
     * (setattr)" from "some other local thread holds it -- the record is
     * that operation's to publish, drop the writeback dirt". Guarded by
     * ns_mutex: set after acquire, cleared before release unlocks. */
    struct task_struct *ns_holder;

    /* v0x0005 FILE-DOMAIN SHADOW: the per-block hot path's deferred
     * record updates (extent root, size, blocks, times) live HERE, in
     * core, never in a dirty buffer -- a dirty record buffer was a time
     * bomb whose eventual whole-block flush republished stale namespace
     * -sector bytes over peers' CAS updates (the residual).
     * Published to the record's file sector (one region-1 CAS) at
     * durability boundaries: close, fsync, writeback, eviction, truncate
     * /defrag entry. Guarded by fd_lock; fd_dirty says the shadow is
     * ahead of the device. While dirty, every file-path read of this
     * inode's extent state must overlay the shadow (the device's file
     * sector is behind). */
    spinlock_t fd_lock;
    bool fd_dirty;
    cetrafs_inode_t fd_shadow;

    /* Lost-update guards for the shadow (2026-10-27, the ~15k-blocks-
     * per-fill leak and its cross-link sibling).
     *
     * fd_seq counts stages. A publisher snapshots the shadow and its
     * seq, CASes OUTSIDE fd_lock, and only then clears fd_dirty -- IF
     * the seq is still the one it took. The old protocol cleared dirty
     * at take time, so a get_block() landing inside the publisher's CAS
     * window found no overlay, rebuilt its tree from the lagging device
     * record, and staged that regressed tree over everything in flight:
     * every extent being published leaked, and the file read zeroes
     * over the lost range.
     *
     * fd_pub_mutex serialises every PUBLISHER of this record's file
     * sector (writeback's CAS, and the rebuild-then-publish paths:
     * truncate, punch, fallocate, defrag; and, since class 29, the
     * directory paths -- the nslock release's staged sector and the
     * whole-record writers). The enumeration is BUG-CLASSES class 29.
     * Without it, writeback can
     * snapshot the pre-rebuild shadow, lose the race to a rebuild's
     * publish, and land the OLD tree over the new one -- the rebuild
     * then frees the old tree's blocks while the device still
     * references them, and the next allocation cross-links two files.
     * Ordering: inode_lock -> fd_pub_mutex -> what the publish itself
     * takes: bmap_flush_mutex (the bitmap flush ahead of the swap,
     * cetrafs_alloc_flush_bitmaps()), then the swap's buffer lock and,
     * without CAW, the node's CAS mutex. Not a leaf. */
    u64 fd_seq;
    struct mutex fd_pub_mutex;

    /* Odd while an extent-tree edit MOVES entries between tree blocks
     * (a range split, or a full leaf's convert appending its piece
     * elsewhere): a lookup with no invalidate_lock that misses during one
     * may have walked past where an extent went, and re-runs
     * (cetrafs_tree_move_begin(), file.c). Written only under
     * invalidate_lock held exclusively, which serialises the moves. */
    unsigned int tree_move_seq;

    /* Directories: the dirent_seq at which this node last read this
     * directory's dirent blocks forced-fresh. While the on-disk seq
     * still matches, the cached blocks are known current and can be
     * read without touching the device (see dir.c). U64_MAX = nothing
     * cached yet. */
    u64 dirent_seq_cached;

    /* Regular files: the file_seq at which this node last reconciled its
     * cached extent tree. U64_MAX until the first check, so the first
     * one always mismatches and reads fresh -- same cold-start posture
     * as dirent_seq_cached above. */
    u64 file_seq_cached;
    u64 file_seq_noted_at; /* this mount's stamp clock when file_seq_cached was noted (TEST ONLY age compare) */
    /* Where the data of this node's last allocation in the file ended,
     * and where its last write ended: a write starting a sparse unit at
     * either is a stream continuing, and keeps the block path
     * (cetrafs_sparse_unit_alloc()). Hints only -- they pick between two
     * correct paths -- so read and written racily. */
    u64 alloc_end;
    u64 write_end;
    /* A tree boundary's claim on the record (leafdefer.c, F-71) stamps
     * it as this node's. claims[] keeps the recent ones, each with the
     * stamp it replaced -- a peer's, possibly never seen here -- and
     * every gate that decodes "the stamp is mine" judges that one
     * instead (cetrafs_inode_seq_unwrap()), so a claim never hides a
     * peer's change from this node. A ring, not one slot: a claim noted
     * for a swap that then failed must not push out the one still on the
     * record (a definite failure takes its own entry back). Under
     * fd_lock; cetrafs_tree_claim_lock() orders the boundaries. */
    struct {
        u64 stamp, before;
    } claims[CETRAFS_CLAIM_RING];
    unsigned int claim_next;

    /* "Cold": the gate saw a PEER's stamp, so this inode's cached tree
     * blocks may name the wrong physical blocks and every tree read must
     * go to the device until a safe context can reconcile. Sticky on
     * purpose -- a leaf nobody happens to re-read would otherwise stay
     * cached and become trusted again the moment the gate goes quiet.
     *
     * Two counters, not a flag. A reconcile used to clear a bool once it
     * had dropped the tree -- and a mark landing DURING that reconcile,
     * after its drop, was cleared with it: the newer peer change was
     * then trusted from a cache nobody had dropped. Now each mark bumps
     * tree_cold_marks, a reconcile records the count it started from in
     * tree_cold_done, and the tree is cold while the two differ. See
     * cetrafs_tree_is_cold(). */
    atomic_t tree_cold_marks;
    atomic_t tree_cold_done;

    /* cetrafs_lock_read_cache_trusted()'s once-a-second stamp check, the
     * reader's twin of foreign_open_word/_checked. Kept apart from
     * those because it asks only "did the file change?", never "who
     * has it open?". */
    unsigned long read_seq_word; /* cetrafs_verdict_word(), verdict bit unused */
    unsigned long read_seq_checked;

    /* Settles a cold tree (tree_cold_marks) from a context that holds
     * no buffer lock. The gate itself runs on the per-block path and must not do the
     * work (it deadlocks there); waiting for the next open() instead
     * pinned a running VM's disk to a device round trip per tree read
     * for the life of the guest -- measured at 28068 forced-fresh reads
     * to 229 cached in five seconds, while a plain dd to the same
     * filesystem ran at 600 MB/s. */
    struct work_struct cold_work;
    /* A reconcile that could not read the record waits here for the
     * heartbeat tick, holding its reference, instead of sleeping on the
     * queue's worker (cetrafs_lock_retry_cold()); cold_retries caps it. */
    struct list_head cold_park;
    unsigned int cold_retries;

    struct inode vfs_inode;
};

static void cetrafs_verdicts_invalidate(struct cetrafs_inode_info *ci); /* see cetrafs_verdict_word() */

/* TEST ONLY: one-shot stall in cetrafs_inode_drop_reservation() between
 * taking the run and giving it back -- the window a writer installs a
 * new run in (tests/kernel/resv_drop_vs_install.sh). */
static unsigned int cetrafs_resv_drop_stall_ms;
cetrafs_test_param(resv_drop_stall_ms, cetrafs_resv_drop_stall_ms, uint, 0644);
/* TEST ONLY: the old drop, which unpublished whatever the span held. */
static bool cetrafs_resv_drop_unpublish_always;
cetrafs_test_param(resv_drop_unpublish_always, cetrafs_resv_drop_unpublish_always, bool, 0644);
/* TEST ONLY: one-shot stall in cetrafs_inode_set_reservation() between
 * installing the run and publishing its span -- the window a drop takes
 * the run in (tests/kernel/resv_install_vs_drop.sh); and the old drop,
 * which left resv_gen alone, so the install went on to publish a span
 * for the run the drop had freed. */
static unsigned int cetrafs_resv_install_stall_ms;
cetrafs_test_param(resv_install_stall_ms, cetrafs_resv_install_stall_ms, uint, 0644);
MODULE_PARM_DESC(resv_install_stall_ms, "TEST ONLY: one-shot stall between a run install and its publish");
static bool cetrafs_resv_drop_keeps_gen;
cetrafs_test_param(resv_drop_keeps_gen, cetrafs_resv_drop_keeps_gen, bool, 0644);
MODULE_PARM_DESC(resv_drop_keeps_gen, "TEST ONLY: a reservation drop does not bump resv_gen (the old drop)");

/*
 * Give back whatever is left of this inode's speculative run.
 *
 * The reserved blocks are set in the bitmap and referenced by nothing,
 * so skipping this leaks every one of them. Called from the close path
 * and from evict, i.e. on every way out -- including the error ones,
 * which is why it takes no locks it might not get and is safe to call
 * when there is no reservation.
 */
void cetrafs_inode_drop_reservation(struct inode *inode)
{
    struct cetrafs_inode_info *ci = container_of(inode, struct cetrafs_inode_info, vfs_inode);
    struct super_block *sb = inode->i_sb;
    u64 lba;
    u32 n, gen;

    if (!ci)
        return;

    spin_lock(&ci->resv_lock);
    lba = ci->resv_next;
    n = ci->resv_remaining;
    /* A drop is an install of nothing: it bumps the generation like one.
     * An install whose publish is still to come took this run's
     * generation; left alone, that install found it unchanged after the
     * drop had freed the run and published a span over the freed blocks
     * -- covering whatever they became, so the scrub skipped them until
     * the inode's next install or close (audit N-88). */
    gen = READ_ONCE(cetrafs_resv_drop_keeps_gen) ? ci->resv_gen : ++ci->resv_gen;
    ci->resv_remaining = 0;
    ci->resv_next = 0;
    ci->resv_run = 0;
    spin_unlock(&ci->resv_lock);

    if (unlikely(READ_ONCE(cetrafs_resv_drop_stall_ms)))
        msleep(cetrafs_test_take(cetrafs_resv_drop_stall_ms)); /* TEST ONLY, one-shot */

    /* Free FIRST, unpublish after: the span still covers these blocks
     * while we hand them back, so a scrub running concurrently skips
     * them rather than racing us to free the same bits. One extent
     * free: the run is contiguous, inside one BG, and never cached
     * (nothing was written to it). */
    if (n)
        cetrafs_free_data_extent(sb, lba, n);

    /*
     * Only if no run was installed meanwhile. The drop runs at every
     * release -- a read-only open of the image included -- with no lock
     * a writer holds, and the free above waits on the allocator: a
     * writer that found the run gone installed and published a new one
     * in that time. Unpublishing it left a set, unreferenced run no
     * span covered, which the scrub frees while the writer goes on
     * handing its blocks out: two files, one block (B-9).
     */
    spin_lock(&ci->resv_lock);
    if (ci->resv_gen == gen || READ_ONCE(cetrafs_resv_drop_unpublish_always))
        cetrafs_resv_unpublish(sb, &ci->resv_span);
    spin_unlock(&ci->resv_lock);
}

static inline struct cetrafs_inode_info *CETRAFS_I(struct inode *inode);

/*
 * Writeback maps through the extent tree holding no invalidate_lock (it
 * cannot: truncate waits for writeback while holding it), so a rebuild's
 * free of the old tree's blocks could land under a walk that read the
 * old root before the publish (audit BC-9). The walks are
 * counted, and the free of old tree blocks waits until none is in
 * flight; a walk that begins after the publish reads the new root. The
 * walk waits on nothing the rebuild holds. Rare: writeback walks the
 * tree only for a folio without mapped buffers, and write_begin and
 * page_mkwrite map every one before it can be dirty.
 */
void cetrafs_inode_wb_walk_begin(struct inode *inode)
{
    atomic_inc(&CETRAFS_I(inode)->wb_walkers);
}

void cetrafs_inode_wb_walk_end(struct inode *inode)
{
    if (atomic_dec_and_test(&CETRAFS_I(inode)->wb_walkers))
        wake_up_var(&CETRAFS_I(inode)->wb_walkers);
}

void cetrafs_inode_wb_walk_drain(struct inode *inode)
{
    wait_var_event(&CETRAFS_I(inode)->wb_walkers, !atomic_read(&CETRAFS_I(inode)->wb_walkers));
}

static inline struct cetrafs_inode_info *CETRAFS_I(struct inode *inode)
{
    return container_of(inode, struct cetrafs_inode_info, vfs_inode);
}

/* file.c: an O_DIRECT overwrite enters and leaves the shared section
 * around its mapping and I/O (see cetrafs_dio_overwrite_write()). */
void cetrafs_inode_shared_dio_adjust(struct inode *inode, int delta)
{
    if (delta > 0)
        atomic_inc(&CETRAFS_I(inode)->shared_dio_writers);
    else
        atomic_dec(&CETRAFS_I(inode)->shared_dio_writers);
}

bool cetrafs_inode_shared_dio_active(struct inode *inode)
{
    return atomic_read(&CETRAFS_I(inode)->shared_dio_writers) != 0;
}

void cetrafs_inode_set_wb_failed(struct inode *inode, bool failed)
{
    WRITE_ONCE(CETRAFS_I(inode)->wb_publish_failed, failed);
}

bool cetrafs_inode_wb_failed(struct inode *inode)
{
    return READ_ONCE(CETRAFS_I(inode)->wb_publish_failed);
}

/*
 * Take the next block of the reservation, but ONLY if it is the block
 * the caller actually wants -- 'want_lba' is the contiguity hint, the
 * LBA right after the file's last extent. Handing out a run block that
 * is not contiguous with the file would start a new extent and lose the
 * merge, which is the entire point of reserving.
 *
 * want_lba == 0 means "no preference" (a file's first block), and the
 * reservation is taken -- if it is on the right phase for 'logical'.
 */
bool cetrafs_inode_take_reserved(struct inode *inode, u64 want_lba, u64 logical, u64 *out_lba)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    u64 mask = cetrafs_sb_alloc_align(inode->i_sb) - 1;
    u64 skip_lba = 0;
    u32 skip = 0;
    bool got = false;

    spin_lock(&ci->resv_lock);
    /* And on the block that keeps the file block 'logical' on the
     * device's I/O boundary (cetrafs_alloc_align_probe()): an O_DIRECT
     * write has no hint, and handed the next reserved block wherever it
     * lands it straddles the array's pages. The blocks before that one
     * -- fewer than the alignment -- are given back. Refusing the run
     * instead claimed a new one per write past a hole (a synchronous
     * bitmap write at the next tree edit, and a fresh page of a thin LUN
     * each time). */
    if (ci->resv_remaining && (!want_lba || want_lba == ci->resv_next)) {
        skip = (u32) ((logical - ci->resv_next) & mask);
        if (skip < ci->resv_remaining) {
            skip_lba = ci->resv_next;
            ci->resv_next += skip;
            ci->resv_remaining -= skip;
            *out_lba = ci->resv_next++;
            ci->resv_remaining--;
            got = true;
        } else {
            skip = 0;
        }
    }
    spin_unlock(&ci->resv_lock);
    /* As cetrafs_inode_set_reservation() gives back a stale remainder:
     * after the unlock, while the published span still covers them, so
     * the scrub leaves these bits to us. */
    if (skip)
        cetrafs_free_data_extent(inode->i_sb, skip_lba, skip);
    return got;
}

/*
 * The last resort before ENOSPC: the next block of the reservation,
 * wherever the hint and the alignment phase would have it. The run is
 * this file's and unused, so a write must not fail while it holds one --
 * the allocator counts these blocks as in use, and on a full volume they
 * are the only ones left (a write past a hole, or one whose phase lay
 * beyond the run's end, refused them, got ENOSPC, and the close then gave
 * them back free).
 */
bool cetrafs_inode_take_reserved_any(struct inode *inode, u64 *out_lba, u32 *out_bg)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    bool got = false;

    spin_lock(&ci->resv_lock);
    if (ci->resv_remaining) {
        *out_lba = ci->resv_next++;
        *out_bg = ci->resv_bg;
        ci->resv_remaining--;
        got = true;
    }
    spin_unlock(&ci->resv_lock);
    return got;
}

/*
 * Take up to 'max' blocks of the reservation in one go, but only if it
 * continues exactly at 'at_lba' -- the block after the one the caller
 * just got -- so what is taken extends that block's extent. Returns how
 * many were taken; 0 when the reservation is empty or elsewhere.
 */
u32 cetrafs_inode_take_reserved_run(struct inode *inode, u64 at_lba, u32 max)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    u32 n = 0;

    spin_lock(&ci->resv_lock);
    if (ci->resv_remaining && ci->resv_next == at_lba) {
        n = min(max, ci->resv_remaining);
        ci->resv_next += n;
        ci->resv_remaining -= n;
    }
    spin_unlock(&ci->resv_lock);
    return n;
}

/* Install a fresh run, giving back any stale remainder first. */
void cetrafs_inode_set_reservation(struct inode *inode, u64 next, u32 count, u32 bg)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    struct super_block *sb = inode->i_sb;
    u64 old_lba;
    u32 old_n, gen;

    spin_lock(&ci->resv_lock);
    old_lba = ci->resv_next;
    old_n = ci->resv_remaining;
    ci->resv_next = next;
    ci->resv_remaining = count;
    ci->resv_bg = bg;
    gen = ++ci->resv_gen;
    spin_unlock(&ci->resv_lock);

    if (unlikely(READ_ONCE(cetrafs_resv_install_stall_ms)))
        msleep(cetrafs_test_take(cetrafs_resv_install_stall_ms)); /* TEST ONLY, one-shot */

    /* Give the old remainder back while the published span still covers
     * it (so the scrub leaves those bits to us), then re-point the span
     * at the new run.
     *
     * That leaves the NEW run unpublished from its claim
     * (cetrafs_alloc_run_after(), which sets the bits and lets go of
     * alloc_mutex) to the publish below. A scrub cycle whose first pass
     * starts in that window does see the run set and unreferenced. What
     * keeps it is what keeps the block being written: the only caller,
     * cetrafs_get_block(), installs the run BEFORE it commits that
     * block's own extent (cetrafs_tree_append()), so the run is exposed
     * only while the written block is -- both are covered by the scrub's
     * two-pass gap and nothing else (scrub.c, point 2), and a caller that
     * installed a run after a commit, or held it longer, would need the
     * span published under alloc_mutex as the defrag run is
     * (cetrafs_alloc_data_run_resv(); audit N-97). */
    if (old_n)
        cetrafs_free_data_extent(sb, old_lba, old_n);

    /* Unless a later install or a drop came meanwhile -- both move the
     * generation: the span is the latest run's, and the latest install
     * publishes it. A drop that took this run already gave its blocks
     * back, and unpublished the span itself. */
    spin_lock(&ci->resv_lock);
    if (ci->resv_gen == gen)
        cetrafs_resv_publish(sb, &ci->resv_span, next, count);
    spin_unlock(&ci->resv_lock);
}

/*
 * How long a run to ask for next, called when a write found no usable
 * reservation. A file that consumed its whole previous run is
 * streaming (a VM image filling, a copy): give it twice as much, up to
 * 'max'. One that left blocks unused jumped elsewhere: back to 'base'.
 *
 * Two costs scale with the NUMBER of runs, not their length: one
 * allocator pass each, and -- since the extent tree may not be edited
 * while allocation bits are only cached (cetrafs_tree_append()) -- one
 * synchronous bitmap write each. Growing the run is what keeps that
 * second one off a streaming write's path: at 256 blocks it was one
 * bitmap write per MiB, at the 4096-block cap one per 16 MiB. Small
 * files never grow past 'base', so they do not tie up more space than
 * before; the remainder is given back at every close.
 */
u32 cetrafs_inode_next_run_len(struct inode *inode, u32 base, u32 max)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    u32 len;

    if (max < base)
        max = base;
    spin_lock(&ci->resv_lock);
    if (!ci->resv_run || ci->resv_remaining)
        ci->resv_run = base;
    else
        ci->resv_run = (u32) min_t(u64, (u64) ci->resv_run * 2, max);
    len = ci->resv_run;
    spin_unlock(&ci->resv_lock);
    return len;
}

void cetrafs_inode_stat_baseline_set(struct inode *inode, const cetrafs_inode_t *raw)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);

    spin_lock(&ci->resv_lock);
    ci->stat_baseline.mode = cetrafs_le32(raw->mode);
    ci->stat_baseline.uid = cetrafs_le32(raw->uid);
    ci->stat_baseline.gid = cetrafs_le32(raw->gid);
    ci->stat_baseline.nlink = cetrafs_le32(raw->nlink);
    ci->stat_baseline.size = cetrafs_le64(raw->size);
    ci->stat_baseline.blocks = cetrafs_le64(raw->blocks);
    ci->stat_baseline.atime = cetrafs_le64(raw->atime);
    ci->stat_baseline.mtime = cetrafs_le64(raw->mtime);
    ci->stat_baseline.ctime = cetrafs_le64(raw->ctime);
    ci->stat_baseline.valid = true;
    spin_unlock(&ci->resv_lock);
}

/* ------ the cached extent (see cetrafs_inode_info.ext_valid) ------ */

/*
 * Test-only: keep trusting a remembered extent after the map changed.
 *
 * Disables BOTH halves of what makes the entry safe -- the key check,
 * and the explicit drops on the paths that move or remove extents
 * without changing the key. Either alone is not a negative control:
 * with the drops still in place an ignored key changes nothing
 * observable (the drops catch it), which is how the first version of
 * tests/kernel/extent_cache.sh came to pass its own control and prove
 * nothing. Flip this and the content assertions must FAIL.
 */
static bool cetrafs_ext_cache_trust_stale;
cetrafs_test_param(ext_cache_trust_stale, cetrafs_ext_cache_trust_stale, bool, 0644);
MODULE_PARM_DESC(ext_cache_trust_stale,
                 "TEST ONLY: keep a remembered extent after the map changed (reproduces a stale "
                 "extent mapping: reads land on the wrong blocks)");

/* Turns the remembered extent off entirely -- the A/B control, and the
 * escape hatch if it ever needs to be taken out of the picture on a
 * live mount. */
static bool cetrafs_ext_cache_enabled = true;
module_param_named(ext_cache, cetrafs_ext_cache_enabled, bool, 0644);
MODULE_PARM_DESC(ext_cache, "remember the last extent resolved per inode (default on)");

/* TEST ONLY: no hole is remembered or answered -- the control of
 * tests/kernel/hole_cache.sh (a read of a hole walks per block). */
static bool cetrafs_hole_cache_off;
cetrafs_test_param(hole_cache_off, cetrafs_hole_cache_off, bool, 0644);
MODULE_PARM_DESC(hole_cache_off, "TEST ONLY: the extent cache remembers no holes");

atomic64_t cetrafs_hole_cache_hits = ATOMIC64_INIT(0);

atomic64_t cetrafs_ext_cache_hits = ATOMIC64_INIT(0);
atomic64_t cetrafs_ext_cache_misses = ATOMIC64_INIT(0);

/* TEST ONLY: the key leaves out the block count -- the negative control
 * of tests/kernel/hole_cache.sh: an allocation into a remembered hole is
 * then invisible to the key, and the hole answers for the new data. */
static bool cetrafs_ext_key_no_blocks;
cetrafs_test_param(ext_key_no_blocks, cetrafs_ext_key_no_blocks, bool, 0644);
MODULE_PARM_DESC(ext_key_no_blocks, "TEST ONLY: the extent cache key ignores the block count");

/* The record fields the entry is keyed on -- see the struct comment for
 * why these three, and for the one mutation they cannot catch. */
static bool cetrafs_ext_key_matches(const struct cetrafs_inode_info *ci, const cetrafs_inode_t *raw)
{
    return ci->ext_key_seq == cetrafs_le64(raw->file_seq) && ci->ext_key_depth == cetrafs_le16(raw->eh.eh_depth) &&
           ci->ext_key_entries == cetrafs_le16(raw->eh.eh_entries) &&
           (ci->ext_key_blocks == cetrafs_le64(raw->blocks) || READ_ONCE(cetrafs_ext_key_no_blocks));
}


/* ------ the whole sorted map (see cetrafs_inode_info.xmap) ------ */

static bool cetrafs_ext_cache_ignore_gen; /* below, with its knob */

atomic64_t cetrafs_xmap_hits = ATOMIC64_INIT(0);
atomic64_t cetrafs_xmap_builds = ATOMIC64_INIT(0);
atomic64_t cetrafs_xmap_refused = ATOMIC64_INIT(0);

/* TEST ONLY: answer from the map whatever its key and however many drops
 * came since -- both, since either alone still catches the fault (see
 * extent_cache.sh) -- and never rebuild it: the negative control of
 * tests/kernel/ext_xmap.sh. */
static bool cetrafs_xmap_trust_stale;
cetrafs_test_param(xmap_trust_stale, cetrafs_xmap_trust_stale, bool, 0644);
MODULE_PARM_DESC(xmap_trust_stale, "TEST ONLY: the read path's extent map answers after the tree changed");

static bool cetrafs_xmap_key_matches(const struct cetrafs_inode_info *ci, const cetrafs_inode_t *raw)
{
    return ci->xmap_key_seq == cetrafs_le64(raw->file_seq) && ci->xmap_key_depth == cetrafs_le16(raw->eh.eh_depth) &&
           ci->xmap_key_entries == cetrafs_le16(raw->eh.eh_entries) &&
           (ci->xmap_key_blocks == cetrafs_le64(raw->blocks) || READ_ONCE(cetrafs_ext_key_no_blocks));
}

/* Is the map valid for 'raw'? Then is a build pointless. */
bool cetrafs_inode_xmap_current(struct inode *inode, const cetrafs_inode_t *raw)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    bool cur;

    spin_lock(&ci->resv_lock);
    cur = ci->xmap && (READ_ONCE(cetrafs_xmap_trust_stale) || (ci->xmap_valid && cetrafs_xmap_key_matches(ci, raw)));
    spin_unlock(&ci->resv_lock);
    return cur;
}

/* One builder at a time, and none sooner than the last one allowed:
 * a tree that changes every few milliseconds (a write burst) would
 * otherwise be flattened on every read. false: walk as before. */
bool cetrafs_inode_xmap_build_begin(struct inode *inode)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);

    if (time_before(jiffies, READ_ONCE(ci->xmap_next_build)))
        return false;
    return !test_and_set_bit(0, &ci->xmap_building);
}

void cetrafs_inode_xmap_build_end(struct inode *inode, unsigned long pause)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);

    WRITE_ONCE(ci->xmap_next_build, jiffies + pause);
    clear_bit(0, &ci->xmap_building);
}

/* Publish a map built from 'raw' by a walk that sampled generation
 * 'gen' before reading the tree; refused (and freed) if a drop came
 * since. The map it replaces is freed either way. */
void cetrafs_inode_xmap_store(struct inode *inode, const cetrafs_inode_t *raw, struct cetrafs_smap *m, u32 gen)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    struct cetrafs_smap *old;

    spin_lock(&ci->resv_lock);
    if (ci->ext_gen != gen && !cetrafs_ext_cache_ignore_gen) {
        spin_unlock(&ci->resv_lock);
        atomic64_inc(&cetrafs_xmap_refused);
        cetrafs_smap_put(m);
        return;
    }
    old = ci->xmap;
    ci->xmap = m;
    ci->xmap_valid = true;
    ci->xmap_key_seq = cetrafs_le64(raw->file_seq);
    ci->xmap_key_depth = cetrafs_le16(raw->eh.eh_depth);
    ci->xmap_key_entries = cetrafs_le16(raw->eh.eh_entries);
    ci->xmap_key_blocks = cetrafs_le64(raw->blocks);
    spin_unlock(&ci->resv_lock);
    atomic64_inc(&cetrafs_xmap_builds);
    if (old)
        cetrafs_smap_put(old);
}

void cetrafs_xmap_key_of(const cetrafs_inode_t *raw, struct cetrafs_xmap_key *k)
{
    k->seq = cetrafs_le64(raw->file_seq);
    k->blocks = cetrafs_le64(raw->blocks);
    k->depth = cetrafs_le16(raw->eh.eh_depth);
    k->entries = cetrafs_le16(raw->eh.eh_entries);
}

atomic64_t cetrafs_xmap_carried = ATOMIC64_INIT(0);
atomic64_t cetrafs_xmap_carry_refused = ATOMIC64_INIT(0);
/* Why: no map, retired, a drop since, another stamp, another shape, full, overlap. */
atomic64_t cetrafs_xmap_carry_why[7];

/* TEST ONLY: a carry moves the key and leaves the run out -- the negative
 * control of tests/kernel/ext_xmap_carry.sh (the map then answers "hole"
 * for a block the tree has). */
static bool cetrafs_xmap_carry_drop_run;
cetrafs_test_param(xmap_carry_drop_run, cetrafs_xmap_carry_drop_run, bool, 0644);
MODULE_PARM_DESC(xmap_carry_drop_run, "TEST ONLY: carrying the read path's map across an append leaves the run out");

/*
 * Carry the read path's map across THIS node's append of one written run
 * [block, block + len) -> lba: the sparse unit of a first write
 * (cetrafs_get_block()). Without it every unit a file gained retired the
 * map -- 450 times a second under a random first-write load -- and every
 * write in between walked a tree of unordered leaves, 59% of the writer's
 * CPU on an 18,000-extent file.
 *
 * Exact, not approximate: the map is moved only if it was current for
 * 'pre' -- the record the append started from, under the same key the
 * lookup trusts -- and no drop came since 'gen' was sampled before the
 * append. The caller holds the tree lock exclusively (invalidate_lock),
 * so between 'pre' and 'post' the tree changed by this run and nothing
 * else; the new map is the old one plus the run, keyed to 'post'. Any
 * doubt -- no room, a run it would overlap -- retires the map instead,
 * which is what happened to it before.
 */
void cetrafs_inode_xmap_carry(struct inode *inode, const struct cetrafs_xmap_key *pre, u32 gen,
                              const cetrafs_inode_t *post, u64 block, u32 len, u64 lba)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    struct cetrafs_smap *m;
    u32 lo = 0, hi, why;

    if (!len)
        return;
    spin_lock(&ci->resv_lock);
    m = ci->xmap;
    why = !m ? 0 : (!ci->xmap_valid || m->overlap) ? 1 : ci->ext_gen != gen ? 2 : ci->xmap_key_seq != pre->seq ? 3
        : (ci->xmap_key_blocks != pre->blocks || ci->xmap_key_depth != pre->depth || ci->xmap_key_entries != pre->entries) ? 4
        : 7;
    if (why < 7)
        goto refuse; /* not current for 'pre': nothing to carry */
    why = 5;
    if (m->n >= m->cap)
        goto retire;
    why = 6;
    /* the first run starting after 'block' */
    hi = m->n;
    while (lo < hi) {
        u32 mid = lo + (hi - lo) / 2;

        if (m->runs[mid].start <= block)
            lo = mid + 1;
        else
            hi = mid;
    }
    if ((lo && m->runs[lo - 1].start + m->runs[lo - 1].len > block) || (lo < m->n && m->runs[lo].start < block + len))
        goto retire; /* the map already has some of it: not ours to explain */
    if (!READ_ONCE(cetrafs_xmap_carry_drop_run)) {
        memmove(&m->runs[lo + 1], &m->runs[lo], (size_t) (m->n - lo) * sizeof(m->runs[0]));
        m->runs[lo].start = block;
        m->runs[lo].len = len;
        m->runs[lo].phys = lba;
        m->runs[lo].uninit = false;
        m->n++;
    }
    ci->xmap_key_seq = cetrafs_le64(post->file_seq);
    ci->xmap_key_blocks = cetrafs_le64(post->blocks);
    ci->xmap_key_depth = cetrafs_le16(post->eh.eh_depth);
    ci->xmap_key_entries = cetrafs_le16(post->eh.eh_entries);
    spin_unlock(&ci->resv_lock);
    atomic64_inc(&cetrafs_xmap_carried);
    return;
retire:
    ci->xmap_valid = false;
refuse:
    spin_unlock(&ci->resv_lock);
    atomic64_inc(&cetrafs_xmap_carry_refused);
    atomic64_inc(&cetrafs_xmap_carry_why[why]);
}

/* Offset placement's hints (place.c). get: true with *base when window
 * 'w' has one (or place.c's "no stretch" marker). */
bool cetrafs_inode_place_hint_get(struct inode *inode, u64 w, u64 *base)
{
    void *v = xa_load(&CETRAFS_I(inode)->place_hints, (unsigned long) w);

    if (!v)
        return false;
    *base = xa_to_value(v);
    return true;
}

void cetrafs_inode_place_hint_set(struct inode *inode, u64 w, u64 base)
{
    /* A hint: one that cannot be stored (no memory) is simply absent. */
    (void) xa_store(&CETRAFS_I(inode)->place_hints, (unsigned long) w, xa_mk_value((unsigned long) base), GFP_NOFS);
}

/* A hint found wrong (its group is no longer ours): searched again. */
void cetrafs_inode_place_hint_clear(struct inode *inode, u64 w)
{
    xa_erase(&CETRAFS_I(inode)->place_hints, (unsigned long) w);
}

/* At evict: the hints describe this file only. */
void cetrafs_inode_place_hints_drop(struct inode *inode)
{
    xa_destroy(&CETRAFS_I(inode)->place_hints);
}

/* At close and evict, with the sorted map of fiemap/SEEK. */
void cetrafs_inode_xmap_drop(struct inode *inode)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    struct cetrafs_smap *old;

    spin_lock(&ci->resv_lock);
    old = ci->xmap;
    ci->xmap = NULL;
    ci->xmap_valid = false;
    spin_unlock(&ci->resv_lock);
    if (old)
        cetrafs_smap_put(old);
}

/*
 * Under resv_lock. false: the map does not decide (invalid, another
 * key, damaged, a preallocated run, or a hole asked by a writer) and the
 * caller goes on as before. true: *hit says found (out_* set) or, for a
 * reader that asked, a hole up to *out_hole_end.
 *
 * A complete map makes "no run covers iblock" a fact, not a guess: the
 * build refused any walk a tree move overlapped (it could have missed an
 * extent moving between leaves) and any map whose runs overlap.
 */
static bool cetrafs_xmap_lookup_locked(struct cetrafs_inode_info *ci, const cetrafs_inode_t *raw, u64 iblock,
                                       u64 *out_lba, u32 *out_run, bool *out_uninit, u64 *out_hole_end, bool *hit)
{
    const struct cetrafs_smap *m = ci->xmap;
    u32 lo = 0, hi;

    *hit = false;
    if (!m || m->overlap ||
        !(READ_ONCE(cetrafs_xmap_trust_stale) || (ci->xmap_valid && cetrafs_xmap_key_matches(ci, raw))))
        return false;
    /* the last run starting at or before iblock */
    hi = m->n;
    while (lo < hi) {
        u32 mid = lo + (hi - lo) / 2;

        if (m->runs[mid].start <= iblock)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo && iblock - m->runs[lo - 1].start < m->runs[lo - 1].len) {
        const struct cetrafs_ext_run *r = &m->runs[lo - 1];

        if (r->uninit)
            return false; /* never answered: see cetrafs_tree_remember() */
        *out_lba = r->phys + (iblock - r->start);
        if (out_run)
            *out_run = (u32) min_t(u64, r->len - (iblock - r->start), U32_MAX);
        if (out_uninit)
            *out_uninit = false;
        *hit = true;
        return true;
    }
    if (!out_hole_end || READ_ONCE(cetrafs_hole_cache_off))
        return false; /* a writer finds out for itself */
    *out_hole_end = lo < m->n ? m->runs[lo].start : CETRAFS_MAX_FILE_BLOCKS;
    atomic64_inc(&cetrafs_hole_cache_hits);
    *hit = true;
    return true;
}

/*
 * The same, and with 'out_hole_end' a READER may also be answered "a
 * hole, up to here": true with *out_hole_end > iblock and nothing else
 * set. NULL never sees a hole entry -- a writer must find out for
 * itself, under its own lock, before it allocates (a stale "hole" there
 * would map a second block over data the file already has).
 */
bool cetrafs_inode_ext_cache_lookup_hole(struct inode *inode,
                                         const cetrafs_inode_t *raw,
                                         u64 iblock,
                                         u64 *out_lba,
                                         u32 *out_run,
                                         bool *out_uninit,
                                         u64 *out_hole_end)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    bool hit = false;

    if (!cetrafs_ext_cache_enabled)
        return false;

    spin_lock(&ci->resv_lock);
    if (cetrafs_xmap_lookup_locked(ci, raw, iblock, out_lba, out_run, out_uninit, out_hole_end, &hit)) {
        spin_unlock(&ci->resv_lock);
        atomic64_inc(hit ? &cetrafs_xmap_hits : &cetrafs_ext_cache_misses);
        return hit;
    }
    if (ci->ext_valid && (cetrafs_ext_cache_trust_stale || cetrafs_ext_key_matches(ci, raw))) {
        u8 i;

        for (i = 0; i < ci->ext_n && !hit; i++) {
            const struct cetrafs_ext_ent *e = &ci->ext_ent[i];

            if (e->hole) {
                if (out_hole_end && !READ_ONCE(cetrafs_hole_cache_off) && iblock >= e->block &&
                    iblock < e->block + e->len) {
                    *out_hole_end = e->block + e->len;
                    hit = true;
                    atomic64_inc(&cetrafs_hole_cache_hits);
                }
                continue;
            }
            if (iblock >= e->block && iblock < e->block + e->len) {
                *out_lba = e->lba + (iblock - e->block);
                if (out_run)
                    *out_run = cetrafs_run_left(e->block, e->len, iblock);
                if (out_uninit)
                    *out_uninit = e->uninit;
                hit = true;
            }
        }
    }
    spin_unlock(&ci->resv_lock);

    atomic64_inc(hit ? &cetrafs_ext_cache_hits : &cetrafs_ext_cache_misses);
    return hit;
}

/* Remember the extent a walk just resolved, against the record it was
 * resolved from. */
/* TEST ONLY: the store ignores the generation -- the negative control of
 * tests/kernel/ext_cache_fill_fenced.sh. */
static bool cetrafs_ext_cache_ignore_gen;
cetrafs_test_param(ext_cache_ignore_gen, cetrafs_ext_cache_ignore_gen, bool, 0644);
MODULE_PARM_DESC(ext_cache_ignore_gen, "TEST ONLY: an extent-cache store ignores drops made since its walk began");

atomic64_t cetrafs_ext_cache_stale_refused = ATOMIC64_INIT(0);

/* The generation a walk samples before it reads the tree. */
u32 cetrafs_inode_ext_cache_gen(struct inode *inode)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    u32 gen;

    spin_lock(&ci->resv_lock);
    gen = ci->ext_gen;
    spin_unlock(&ci->resv_lock);
    return gen;
}

/* How many extents an inode remembers (1..CETRAFS_EXT_CACHE_MAX). 1 is
 * the one-entry cache of before P14: the control of
 * tests/kernel/extent_cache_entries.sh. */
static unsigned int cetrafs_ext_cache_entries = CETRAFS_EXT_CACHE_MAX;
cetrafs_test_param(ext_cache_entries, cetrafs_ext_cache_entries, uint, 0644);
MODULE_PARM_DESC(ext_cache_entries, "TEST ONLY: extents remembered per inode by the extent cache (1..16)");

void cetrafs_inode_ext_cache_store(struct inode *inode,
                                   const cetrafs_inode_t *raw,
                                   u64 ext_block,
                                   u32 ext_len,
                                   u64 ext_lba,
                                   bool uninit,
                                   u32 gen)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    unsigned int max = clamp(READ_ONCE(cetrafs_ext_cache_entries), 1u, (unsigned int) CETRAFS_EXT_CACHE_MAX);
    struct cetrafs_ext_ent *e;
    u8 slot;
    bool same_key;

    if (!ext_len || !cetrafs_ext_cache_enabled)
        return;

    spin_lock(&ci->resv_lock);
    if (ci->ext_gen != gen && !cetrafs_ext_cache_ignore_gen) {
        /* A drop since the walk read the tree: what it found may be
         * what the drop was about. */
        spin_unlock(&ci->resv_lock);
        atomic64_inc(&cetrafs_ext_cache_stale_refused);
        return;
    }
    /* A different record key is a different map: what was remembered
     * under the old key goes. The same key adds to the set. */
    same_key = ci->ext_valid && cetrafs_ext_key_matches(ci, raw);
    if (!same_key) {
        ci->ext_key_depth = cetrafs_le16(raw->eh.eh_depth);
        ci->ext_key_entries = cetrafs_le16(raw->eh.eh_entries);
        ci->ext_key_blocks = cetrafs_le64(raw->blocks);
        ci->ext_key_seq = cetrafs_le64(raw->file_seq);
        ci->ext_n = 0;
        ci->ext_next = 0;
        ci->ext_valid = true;
    }
    for (slot = 0; slot < ci->ext_n; slot++)
        if (ci->ext_ent[slot].block == ext_block && ci->ext_ent[slot].len == ext_len) {
            spin_unlock(&ci->resv_lock);
            return; /* already remembered */
        }
    if (ci->ext_n < max) {
        slot = ci->ext_n++;
    } else {
        slot = ci->ext_next % max;
        ci->ext_next = (u8) ((slot + 1) % max);
    }
    e = &ci->ext_ent[slot];
    e->block = ext_block;
    e->len = ext_len;
    e->lba = ext_lba;
    e->uninit = uninit;
    e->hole = false;
    spin_unlock(&ci->resv_lock);
}

/*
 * Remember that [block, block + len) is a hole, as a walk that missed
 * just proved against 'raw' (cetrafs_tree_lookup_hole()). Without it a
 * read of a hole walked the tree once per 4 KiB block -- the DIO code
 * and readahead ask block by block for a hole -- and a miss reads every
 * leaf whose range covers the block: 1.3M tree reads per GiB of hole
 * read from a file of ~49,000 extents.
 *
 * Valid under the same key as an extent, and for the same reason: what
 * fills a hole allocates, and an allocation moves raw->blocks (the key);
 * fallocate, a tree build or patch and a convert drop the whole cache
 * outright. Answered to readers only (cetrafs_inode_ext_cache_lookup_hole()).
 */
void cetrafs_inode_ext_cache_store_hole(struct inode *inode, const cetrafs_inode_t *raw, u64 block, u64 len, u32 gen)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    unsigned int max = clamp(READ_ONCE(cetrafs_ext_cache_entries), 1u, (unsigned int) CETRAFS_EXT_CACHE_MAX);
    struct cetrafs_ext_ent *e;
    u8 slot;

    if (!len || !cetrafs_ext_cache_enabled || READ_ONCE(cetrafs_hole_cache_off))
        return;
    len = min_t(u64, len, CETRAFS_EXT_LEN_MASK);

    spin_lock(&ci->resv_lock);
    if (ci->ext_gen != gen && !cetrafs_ext_cache_ignore_gen) {
        spin_unlock(&ci->resv_lock);
        atomic64_inc(&cetrafs_ext_cache_stale_refused);
        return;
    }
    if (!(ci->ext_valid && cetrafs_ext_key_matches(ci, raw))) {
        ci->ext_key_depth = cetrafs_le16(raw->eh.eh_depth);
        ci->ext_key_entries = cetrafs_le16(raw->eh.eh_entries);
        ci->ext_key_blocks = cetrafs_le64(raw->blocks);
        ci->ext_key_seq = cetrafs_le64(raw->file_seq);
        ci->ext_n = 0;
        ci->ext_next = 0;
        ci->ext_valid = true;
    }
    for (slot = 0; slot < ci->ext_n; slot++) {
        e = &ci->ext_ent[slot];
        if (e->hole && block >= e->block && block + len <= e->block + e->len) {
            spin_unlock(&ci->resv_lock);
            return; /* already inside a remembered hole */
        }
    }
    if (ci->ext_n < max) {
        slot = ci->ext_n++;
    } else {
        slot = ci->ext_next % max;
        ci->ext_next = (u8) ((slot + 1) % max);
    }
    e = &ci->ext_ent[slot];
    e->block = block;
    e->len = (u32) len;
    e->lba = 0;
    e->uninit = false;
    e->hole = true;
    spin_unlock(&ci->resv_lock);
}

/* TEST ONLY: make every drop a no-op, so the key is the sole guard
 * (tests/kernel/ext_cache_punch_refill.sh). */
static bool cetrafs_ext_cache_skip_drop;
cetrafs_test_param(ext_cache_skip_drop, cetrafs_ext_cache_skip_drop, bool, 0644);
MODULE_PARM_DESC(ext_cache_skip_drop, "TEST ONLY: extent-cache drops do nothing; the key alone must catch a change");

/*
 * Forget it.
 *
 * The key (file_seq above all) catches every mutation that publishes,
 * a relocation included; the drops cover what changes between
 * publishes, and the open-time handoff that drops the cached tree
 * blocks this entry was derived from.
 */
void cetrafs_inode_ext_cache_drop(struct inode *inode)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);

    if (cetrafs_ext_cache_trust_stale || cetrafs_ext_cache_skip_drop)
        return; /* test-only, see the knobs */

    spin_lock(&ci->resv_lock);
    ci->ext_valid = false;
    ci->ext_n = 0;
    ci->xmap_valid = false; /* freed by the next store, close or evict: a drop may not sleep */
    ci->ext_gen++;
    spin_unlock(&ci->resv_lock);
}

/* ------ the sorted map (see cetrafs_inode_info.smap) ------ */

/* TEST ONLY: hand back the cached map whatever its key -- the negative
 * control of tests/kernel/seek_map_cache.sh. */
static bool cetrafs_smap_trust_stale;
cetrafs_test_param(smap_trust_stale, cetrafs_smap_trust_stale, bool, 0644);
MODULE_PARM_DESC(smap_trust_stale, "TEST ONLY: fiemap/SEEK reuse the cached sorted map after the tree changed");

/* A reference to the cached map if its key is 'key', else NULL. */
struct cetrafs_smap *cetrafs_inode_smap_get(struct inode *inode, u64 key)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    struct cetrafs_smap *m = NULL;

    spin_lock(&ci->resv_lock);
    if (ci->smap && (ci->smap->key == key || READ_ONCE(cetrafs_smap_trust_stale))) {
        m = ci->smap;
        refcount_inc(&m->ref);
    }
    spin_unlock(&ci->resv_lock);
    return m;
}

/* Keep 'm' (the cache takes its own reference), replacing any other. */
void cetrafs_inode_smap_store(struct inode *inode, struct cetrafs_smap *m)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    struct cetrafs_smap *old;

    refcount_inc(&m->ref);
    spin_lock(&ci->resv_lock);
    old = ci->smap;
    ci->smap = m;
    spin_unlock(&ci->resv_lock);
    if (old)
        cetrafs_smap_put(old);
}

void cetrafs_inode_smap_drop(struct inode *inode)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    struct cetrafs_smap *old;

    spin_lock(&ci->resv_lock);
    old = ci->smap;
    ci->smap = NULL;
    spin_unlock(&ci->resv_lock);
    if (old)
        cetrafs_smap_put(old);
}

/* The size half of the baseline only, for the cold reconcile's size
 * apply (cetrafs_inode_apply_size_from_raw()): the times it did not
 * apply keep the baseline they had. */
void cetrafs_inode_stat_baseline_set_size(struct inode *inode, u64 size, u64 blocks)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);

    spin_lock(&ci->resv_lock);
    ci->stat_baseline.size = size;
    ci->stat_baseline.blocks = blocks;
    spin_unlock(&ci->resv_lock);
}

bool cetrafs_inode_stat_baseline_get(struct inode *inode, struct cetrafs_stat_baseline *out)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    bool valid;

    spin_lock(&ci->resv_lock);
    *out = ci->stat_baseline;
    valid = ci->stat_baseline.valid;
    spin_unlock(&ci->resv_lock);
    return valid;
}


void cetrafs_inode_set_generation(struct inode *inode, u64 gen)
{
    CETRAFS_I(inode)->generation = gen;
}

u64 cetrafs_inode_get_generation(struct inode *inode)
{
    return CETRAFS_I(inode)->generation;
}

u64 cetrafs_inode_dirent_seq_cached(struct inode *inode)
{
    return CETRAFS_I(inode)->dirent_seq_cached;
}

void cetrafs_inode_set_dirent_seq_cached(struct inode *inode, u64 seq)
{
    CETRAFS_I(inode)->dirent_seq_cached = seq;
}

/* TEST ONLY: stage_record takes its nlink base from a second, fresh read
 * of the record, failing the next N of them (the old behaviour; the
 * negative control of tests/kernel/ns_stage_base_read.sh). */
static bool cetrafs_ns_stage_base_reread;
cetrafs_test_param(ns_stage_base_reread, cetrafs_ns_stage_base_reread, bool, 0644);
MODULE_PARM_DESC(ns_stage_base_reread, "TEST ONLY: take a staged nlink's base from a second read (the old behaviour)");
static unsigned int cetrafs_ns_stage_base_read_fail;
cetrafs_test_param(ns_stage_base_read_fail, cetrafs_ns_stage_base_read_fail, uint, 0644);
MODULE_PARM_DESC(ns_stage_base_read_fail, "TEST ONLY: with ns_stage_base_reread, fail the next N of those reads");

/* Test-only: make note_local_file_seq a no-op, simulating a publish
 * path that stamps but forgets to record what it stamped -- which is
 * exactly the bug that shipped (cetrafs_write_vfs_inode did not record
 * its own stamp). With this set, the owner decode is the ONLY thing
 * standing between a local write loop and a self-invalidation storm,
 * which is the property file_local_write_cache.sh needs to test. */
static bool cetrafs_file_seq_skip_note;
cetrafs_test_param(file_seq_skip_note, cetrafs_file_seq_skip_note, bool, 0644);
MODULE_PARM_DESC(file_seq_skip_note, "TEST ONLY: do not record our own file_seq publishes");

/*
 * Adopt a file_seq this node just wrote itself.
 *
 * The freshness gate treats "the record's file_seq differs from the one
 * my cache was reconciled at" as "a peer changed this file", and throws
 * the cached extent tree away. Our OWN publishes move it too, and the
 * cache they leave behind is correct by construction -- we are the ones
 * who changed it. Without this a writing node would discard its own
 * tree once per second on the growing-file hot path.
 */
void cetrafs_inode_note_local_file_seq(struct inode *inode, u64 seq)
{
    if (cetrafs_file_seq_skip_note)
        return;
    CETRAFS_I(inode)->file_seq_noted_at = cetrafs_sb_stamp_now(inode->i_sb);
    CETRAFS_I(inode)->file_seq_cached = seq;
}

/* When the note above was taken, on this mount's stamp clock. Read only
 * by the TEST ONLY age compare (refresh_seq_age_compare). */
u64 cetrafs_inode_alloc_end(struct inode *inode)
{
    return READ_ONCE(CETRAFS_I(inode)->alloc_end);
}

void cetrafs_inode_set_alloc_end(struct inode *inode, u64 end)
{
    WRITE_ONCE(CETRAFS_I(inode)->alloc_end, end);
}

u64 cetrafs_inode_write_end(struct inode *inode)
{
    return READ_ONCE(CETRAFS_I(inode)->write_end);
}

void cetrafs_inode_set_write_end(struct inode *inode, u64 end)
{
    WRITE_ONCE(CETRAFS_I(inode)->write_end, end);
}

u64 cetrafs_inode_local_file_seq_at(struct inode *inode)
{
    return CETRAFS_I(inode)->file_seq_noted_at;
}

/* The seq our last file-sector publish stamped (U64_MAX: none noted for
 * this in-core object). inode.c's refresh settles a read against it
 * (cetrafs_refresh_settle()). */
u64 cetrafs_inode_local_file_seq(struct inode *inode)
{
    return CETRAFS_I(inode)->file_seq_cached;
}

/*
 * Stage this operation's final update to a record the namespace lock
 * covers, instead of writing it synchronously.
 *
 * Only legal for an inode in the lock set, and only for the operation's
 * LAST update to that record -- a later stage simply replaces an
 * earlier one, which is what rename touching one directory twice
 * wants. The copy is also pushed into the buffer cache unsynced so a
 * read later in the same operation sees it; it is the staged copy, not
 * the cached block, that the release publishes.
 *
 * read_nlink is the nlink of the record the caller changed, as it read
 * it: rec->nlink - read_nlink is THIS operation's change. nlink is an
 * accumulator mutated by every node that names this inode, so the
 * release does not publish the staged value: it re-reads the device in
 * its swap and applies (staged - base) to whatever it finds there, and
 * a peer's change made meanwhile survives.
 *
 * The base used to be a second, fresh read made here. A failure of that
 * read set base = staged -- a delta of zero, the unlink's decrement a
 * silent no-op and the file left live with no name -- and a peer's
 * change landing between the caller's read and this one was reverted:
 * the delta was taken against a value the change was not computed from
 * (audit 2026-11-15 BM N-70). The caller's own read is the one the
 * change is relative to, and costs nothing.
 *
 * A second stage in one operation adds its change to the first's: the
 * base moves so that (staged - base) is the sum, whether the caller read
 * the staged image (read_nlink = the first staged value) or the device.
 */
void cetrafs_inode_stage_record(struct inode *inode, const cetrafs_inode_t *rec, bool fd_too, u32 read_nlink)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    long total = (long) cetrafs_le32(rec->nlink) - (long) read_nlink;

    if (ci->ns_staged)
        total += (long) cetrafs_le32(ci->ns_record.nlink) - (long) ci->ns_nlink_base;
    if (READ_ONCE(cetrafs_ns_stage_base_reread)) {
        /* TEST ONLY: the old second read (the suite's control) */
        cetrafs_inode_t base;
        int rret = -EIO;

        cetrafs_invalidate_raw_inode(inode->i_sb, inode->i_ino);
        if (READ_ONCE(cetrafs_ns_stage_base_read_fail))
            WRITE_ONCE(cetrafs_ns_stage_base_read_fail, cetrafs_ns_stage_base_read_fail - 1);
        else
            rret = cetrafs_read_raw_inode(inode->i_sb, inode->i_ino, &base);
        total = (long) cetrafs_le32(rec->nlink) - (rret ? (long) cetrafs_le32(rec->nlink) : (long) cetrafs_le32(base.nlink));
    }
    memcpy(&ci->ns_record, rec, sizeof(ci->ns_record));
    ci->ns_nlink_base = (u32) ((long) cetrafs_le32(rec->nlink) - total);
    ci->ns_staged = true;
    ci->ns_staged_fd = fd_too;
}

/* The staged image, for a later step of the SAME operation that needs
 * to read a record it has already updated -- a rename whose source and
 * destination are one directory does exactly that.
 *
 * It has to come from here rather than from the buffer cache, and that
 * is the whole point of staging: writing the image into the cache
 * (even unsynced) hands it to writeback, which puts it on the device,
 * which is the device round trip this exists to avoid. It also breaks
 * the release itself, since a compare-and-swap compares against the
 * DEVICE and would be seeded with an image that is not there yet. */
u32 cetrafs_inode_staged_nlink_base(struct inode *inode)
{
    return CETRAFS_I(inode)->ns_nlink_base;
}

bool cetrafs_inode_peek_staged_record(struct inode *inode, cetrafs_inode_t *out)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);

    if (!ci->ns_staged)
        return false;
    memcpy(out, &ci->ns_record, sizeof(*out));
    return true;
}

/* Forget a staged record that will never be published (a release that
 * cannot proceed): left in place, the NEXT release on this inode would
 * publish it as its own. */
void cetrafs_inode_drop_staged_record(struct inode *inode)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);

    ci->ns_staged = false;
    ci->ns_staged_fd = false;
}

bool cetrafs_inode_take_staged_record(struct inode *inode, cetrafs_inode_t *out, bool *out_fd_too)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);

    if (!ci->ns_staged)
        return false;
    memcpy(out, &ci->ns_record, sizeof(*out));
    if (out_fd_too)
        *out_fd_too = ci->ns_staged_fd;
    ci->ns_staged = false;
    ci->ns_staged_fd = false;
    return true;
}

/* ---- file-domain shadow accessors (see the field's comment) ---- */

/* Record the hot path's latest file-domain state. 'raw' is the full
 * record the path was working on; only its file sector is kept. */
void cetrafs_inode_fd_stage(struct inode *inode, const cetrafs_inode_t *raw)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);

    spin_lock(&ci->fd_lock);
    cetrafs_inode_fd_copy(&ci->fd_shadow, raw);
    /* Identity for the publish's echo check. */
    ci->fd_shadow.ino = raw->ino;
    ci->fd_shadow.generation = raw->generation;
    ci->fd_dirty = true;
    ci->fd_seq++;
    spin_unlock(&ci->fd_lock);
    ctrace("FDSTAGE ino=%llu blocks=%llu entries=%u depth=%u from=%pS\n", (unsigned long long) inode->i_ino,
           (unsigned long long) cetrafs_le64(raw->blocks), (unsigned int) cetrafs_le16(raw->eh.eh_entries),
           (unsigned int) cetrafs_le16(raw->eh.eh_depth), __builtin_return_address(0));
}

/* Overlay the shadow's file sector onto 'raw' if it is ahead of the
 * device -- every file-path read of extent state goes through this. */
void cetrafs_inode_fd_overlay(struct inode *inode, cetrafs_inode_t *raw)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);

    spin_lock(&ci->fd_lock);
    if (ci->fd_dirty)
        cetrafs_inode_fd_copy(raw, &ci->fd_shadow);
    spin_unlock(&ci->fd_lock);
}

/* The dirty flag, read under the lock -- the "before" half of the
 * torn-read check below. */
bool cetrafs_inode_fd_dirty_snap(struct inode *inode)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    bool v;

    spin_lock(&ci->fd_lock);
    v = ci->fd_dirty;
    spin_unlock(&ci->fd_lock);
    return v;
}

/* cetrafs_inode_fd_overlay() with the torn-read check that the plain
 * call cannot make: the caller sampled the dirty flag BEFORE reading the
 * record, and if it was set then but is clear now, a publisher's
 * CAS-then-clear landed in between -- so the record the caller read may
 * PREDATE the publish whose content the (now clean) shadow no longer
 * carries. Proceeding would rebuild the tree from that lagging record
 * and stage it over everything published, silently dropping extents:
 * exactly how a two-writer fill with auto-defrag lost a 223-block
 * extent out of a file's middle (2026-10-28). -EAGAIN tells the caller
 * to re-read; a read STARTED after the flag was seen clear includes the
 * publish, because every publisher writes the record before it clears
 * the flag. */
int cetrafs_inode_fd_overlay_checked(struct inode *inode, cetrafs_inode_t *raw, bool dirty_before)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    int ret = 0;

    spin_lock(&ci->fd_lock);
    if (ci->fd_dirty)
        cetrafs_inode_fd_copy(raw, &ci->fd_shadow);
    else if (dirty_before)
        ret = -EAGAIN;
    spin_unlock(&ci->fd_lock);
    return ret;
}

/*
 * TEST ONLY: restore the pre-2026-10-27 bug where take cleared the
 * dirty flag immediately. With it set, a get_block landing inside a
 * publisher's CAS window finds fd_dirty=false, so its overlay is a
 * no-op, it rebuilds the file's tree from the LAGGING device record,
 * and stages that near-empty tree over everything in flight -- every
 * extent allocated since the publisher's snapshot is dropped from the
 * shadow while its bitmap bit stays set, i.e. leaked. This is the knob
 * tests/kernel/enospc_fill_no_leak.sh flips to prove it catches the
 * regression; nothing in production sets it.
 */
static bool cetrafs_fd_take_clears_dirty;
cetrafs_test_param(fd_take_clears_dirty, cetrafs_fd_take_clears_dirty, bool, 0644);
MODULE_PARM_DESC(fd_take_clears_dirty, "TEST ONLY: restore the shadow lost-update leak");

/* Snapshot the shadow for publishing. Returns false when there is
 * nothing pending. Deliberately does NOT clear the dirty flag: the
 * publish happens outside fd_lock, and anything staged meanwhile must
 * survive it. The publisher reports back with
 * cetrafs_inode_fd_published(*out_seq) once its write landed (or was
 * superseded), and the flag clears only if nothing staged since. */
bool cetrafs_inode_fd_take(struct inode *inode, cetrafs_inode_t *out, u64 *out_seq)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    bool was;

    spin_lock(&ci->fd_lock);
    was = ci->fd_dirty;
    if (was)
        memcpy(out, &ci->fd_shadow, sizeof(*out));
    *out_seq = ci->fd_seq;
    if (unlikely(cetrafs_fd_take_clears_dirty))
        ci->fd_dirty = false; /* the bug, on purpose (test knob) */
    spin_unlock(&ci->fd_lock);
    if (was)
        ctrace("FDTAKE ino=%llu blocks=%llu entries=%u depth=%u\n", (unsigned long long) inode->i_ino,
               (unsigned long long) cetrafs_le64(out->blocks), (unsigned int) cetrafs_le16(out->eh.eh_entries),
               (unsigned int) cetrafs_le16(out->eh.eh_depth));
    return was;
}

/* The publish that took (or overlaid) the shadow at 'seq' has landed --
 * or published something strictly newer built from it. Clear the dirty
 * flag ONLY if nothing staged since; a newer stage must survive to the
 * next boundary, or its extents leak exactly the way the old
 * clear-at-take protocol leaked them. */
void cetrafs_inode_fd_published(struct inode *inode, u64 seq)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);

    spin_lock(&ci->fd_lock);
    /* class 55: cleared after the publish landed, and only if nothing
     * was staged since. */
    if (ci->fd_seq == seq)
        ci->fd_dirty = false;
    spin_unlock(&ci->fd_lock);
}

u64 cetrafs_inode_fd_seq(struct inode *inode)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    u64 seq;

    spin_lock(&ci->fd_lock);
    seq = ci->fd_seq;
    spin_unlock(&ci->fd_lock);
    return seq;
}

/* Every publisher of this record's FILE sector runs its snapshot-CAS-
 * report sequence under this mutex -- see the field's comment. */
void cetrafs_inode_fd_pub_lock(struct inode *inode)
{
    mutex_lock(&CETRAFS_I(inode)->fd_pub_mutex);
}

void cetrafs_inode_fd_pub_unlock(struct inode *inode)
{
    mutex_unlock(&CETRAFS_I(inode)->fd_pub_mutex);
}

unsigned int *cetrafs_inode_tree_move_seq(struct inode *inode)
{
    return &CETRAFS_I(inode)->tree_move_seq;
}

/* Overlay AND claim: the caller is done with the shadow -- today only
 * evict (cetrafs_evict_inode()), whose frees must see the extents the
 * shadow holds -- so the shadow's content is folded into 'raw' and the
 * pending flag cleared; from here the caller's own copy carries it. An error path that bails without
 * publishing leaves the folded extents unpublished: blocks allocated and
 * referenced by nothing durable, which is the leak-safe direction (the
 * scrub reclaims), never a double reference. */
void cetrafs_inode_fd_fold(struct inode *inode, cetrafs_inode_t *raw)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);

    spin_lock(&ci->fd_lock);
    /* class 55: evict is the only caller (super_ops.c), the record's
     * last actor -- nobody else asks the mark after it. */
    if (ci->fd_dirty)
        cetrafs_inode_fd_copy(raw, &ci->fd_shadow);
    ci->fd_dirty = false;
    spin_unlock(&ci->fd_lock);
}

bool cetrafs_inode_fd_dirty(struct inode *inode)
{
    return CETRAFS_I(inode)->fd_dirty;
}

/* Killable: the holder may be sleeping through a namespace-lock
 * acquire's whole retry budget (seconds) against a peer, and a waiter
 * here should not sit in D state for that. -EINTR on a fatal signal. */
int cetrafs_inode_ns_mutex_lock(struct inode *inode)
{
    return mutex_lock_killable(&CETRAFS_I(inode)->ns_mutex);
}

/* A new record written already holding its namespace lock (dir.c's
 * cetrafs_new_record_locked()): the in-core state an acquire leaves.
 * Uncontended -- nothing else has the object yet -- so not killable: a
 * held record with no in-core holder could never be released. */
void cetrafs_inode_ns_adopt(struct inode *inode)
{
    mutex_lock(&CETRAFS_I(inode)->ns_mutex);
    cetrafs_inode_ns_holder_set(inode, true);
}

/* See ns_holder's comment in struct cetrafs_inode_info. */
void cetrafs_inode_ns_holder_set(struct inode *inode, bool held)
{
    CETRAFS_I(inode)->ns_holder = held ? current : NULL;
}

bool cetrafs_inode_ns_held_by_current(struct inode *inode)
{
    return CETRAFS_I(inode)->ns_holder == current;
}

void cetrafs_inode_ns_mutex_unlock(struct inode *inode)
{
    mutex_unlock(&CETRAFS_I(inode)->ns_mutex);
}

struct kmem_cache *cetrafs_inode_cache;

/* Defined further down, next to the gate that schedules it. */
static void cetrafs_inode_cold_work(struct work_struct *w);

/* Is the cached extent tree untrusted? While any mark has not been
 * covered by a finished reconcile. */
static bool cetrafs_tree_is_cold(struct cetrafs_inode_info *ci)
{
    return atomic_read(&ci->tree_cold_marks) != atomic_read(&ci->tree_cold_done);
}

/* A reconcile's starting point: every mark up to here is covered once it
 * has dropped the tree. Read BEFORE the drop, so a mark that lands
 * during it stays outstanding. */
static int cetrafs_tree_cold_begin(struct cetrafs_inode_info *ci)
{
    int g = atomic_read(&ci->tree_cold_marks);

    smp_mb(); /* the snapshot before any of the reconcile's reads */
    return g;
}

/* ...and its end. Only ever moves forward: the open path and the work
 * item can reconcile at once, and the one that started earlier must not
 * finish by re-marking what the later one settled -- nothing would be
 * left scheduled to settle it again. */
static void cetrafs_tree_cold_settle(struct cetrafs_inode_info *ci, int g)
{
    int cur = atomic_read(&ci->tree_cold_done);

    smp_mb(); /* the reconcile's drops before the settle */
    while ((int) (g - cur) > 0) {
        int old = atomic_cmpxchg(&ci->tree_cold_done, cur, g);

        if (old == cur)
            break;
        cur = old;
    }
}

/* Cold marks, every file (procfs info `tree_cold_marks`). */
atomic64_t cetrafs_tree_cold_marks = ATOMIC64_INIT(0);

static void cetrafs_tree_mark_cold_ci(struct cetrafs_inode_info *ci)
{
    atomic_inc(&ci->tree_cold_marks);
    smp_mb__after_atomic();
    atomic64_inc(&cetrafs_tree_cold_marks);
}

/*
 * Per-IDENTITY state: everything here describes the FILE this object
 * currently represents, so it must be re-initialized every time the
 * object takes on a new identity -- cetrafs_iget()'s I_NEW fill path
 * calls this (cetrafs_inode_identity_init()), not just the slab ctor.
 *
 * The slab constructor alone is NOT enough: it runs once per slab
 * OBJECT, never on recycle, so a recycled object arrives carrying
 * whatever these fields held when its previous file was evicted. Most
 * fields have a provable back-to-initial-at-free invariant (argued at
 * cetrafs_alloc_vfs_inode()), but defrag_queued does not: a background
 * defrag request holds no inode reference, so an eviction can free the
 * object with the dedup latch still SET -- and the next file unlucky
 * enough to recycle that slot had its auto-defrag permanently disabled
 * (every consider() declined "already queued", and the worker that
 * clears the latch is exactly what the latch was blocking). Caught by
 * a full-gate trace on an 8-core node: the armed index-gate trigger hit
 * "decline latch" on a freshly-created file no one had ever queued
 * (2026-10-29). The freshness caches (foreign_open_*, *_seq_cached,
 * tree_cold_marks/_done) are reset here for the same reason: inherited, they
 * are not merely stale, they are the WRONG FILE's answers.
 */
static void cetrafs_inode_identity_init_ci(struct cetrafs_inode_info *ci)
{
    WARN_ON_ONCE(ci->tree_resv_n);
    ci->tree_resv_n = 0;
    {
        unsigned int i;

        for (i = 0; i < ARRAY_SIZE(ci->tree_resv_span); i++) {
            ci->tree_resv_span[i].start = 0;
            ci->tree_resv_span[i].count = 0;
        }
    }
    /* class 55: a fresh in-core object -- no write stands behind it. */
    ci->fd_dirty = false;
    ci->fd_seq = 0;
    ci->resv_next = 0;
    ci->resv_remaining = 0;
    ci->resv_run = 0;
    ci->stat_baseline.valid = false;
    ci->resv_span.start = 0;
    ci->resv_span.count = 0;
    ci->foreign_open_word = 0; /* not valid: read fresh until proven sole opener */
    ci->foreign_open_checked = 0;
    atomic_set(&ci->verdict_gen, 0);
    ci->defrag_pinned = false;
    atomic_set(&ci->defrag_queued, 0);
    atomic_set(&ci->zscan_queued, 0);
    ci->zscan_next = jiffies;
    ci->defrag_quiet_until = jiffies;
    ci->defrag_yielded_until = jiffies;
    ci->defrag_next_pass = jiffies;
    atomic_set(&ci->defrag_stop_asks, 0);
    ci->explicit_lock_file = NULL;
    ci->close_owes_presence = 0;
    ci->close_owes_suspend_mark = false;
    ci->writer_bit_published = false;
    ci->lock_suspended = false;
    ci->dirent_seq_cached = U64_MAX;
    ci->file_seq_cached = U64_MAX;
    ci->alloc_end = 0;
    ci->write_end = 0;
    memset(ci->claims, 0, sizeof(ci->claims));
    ci->claim_next = 0;
    atomic_set(&ci->tree_cold_marks, 0);
    atomic_set(&ci->tree_cold_done, 0);
    ci->cold_retries = 0;
    ci->read_seq_word = 0;
    ci->read_seq_checked = 0;
    /* A slab object is recycled across identities; a remembered extent
     * carried over would map the PREVIOUS file's blocks. */
    ci->ext_valid = false;
    ci->ext_n = 0;
    ci->ext_next = 0;
    ci->xmap_valid = false;
    /* Nor may a namespace operation's staged record: the next release
     * would publish the previous file's image onto this one. The ctor
     * runs this too, so a never-used object starts clean -- slab memory
     * is not zeroed. */
    ci->ns_staged = false;
    ci->ns_staged_fd = false;
    ci->ns_holder = NULL;
}

void cetrafs_inode_identity_init(struct inode *inode)
{
    cetrafs_inode_identity_init_ci(CETRAFS_I(inode));
}

static void cetrafs_inode_init_once(void *foo)
{
    struct cetrafs_inode_info *ci = foo;

    INIT_LIST_HEAD(&ci->deferred);
    /* Balanced inc/dec under the shared lock: zero whenever the inode is
     * idle, so set once here and never reset (a reset would unbalance a
     * writer in flight). */
    atomic_set(&ci->shared_dio_writers, 0);
    ci->smap = NULL; /* evict drops it, so a recycled object has none */
    ci->xmap = NULL; /* likewise */
    xa_init(&ci->place_hints); /* evict empties it, so a recycled object has none */
    ci->xmap_valid = false;
    ci->xmap_building = 0;
    ci->xmap_next_build = jiffies;
    mutex_init(&ci->lock_mutex);
    mutex_init(&ci->verdict_fill_lock);
    spin_lock_init(&ci->resv_lock);
    spin_lock_init(&ci->fd_lock);
    mutex_init(&ci->fd_pub_mutex);
    ci->tree_move_seq = 0;
    INIT_LIST_HEAD(&ci->resv_span.link);
    INIT_LIST_HEAD(&ci->dio_tracks);
    spin_lock_init(&ci->dio_track_lock);
    spin_lock_init(&ci->cv_lock);
    INIT_LIST_HEAD(&ci->cv_queue);
    ci->cv_leading = false; /* idle whenever the object is freed: no DIO is in flight */
    ci->cv_plan = NULL;
    {
        unsigned int i;

        for (i = 0; i < ARRAY_SIZE(ci->tree_resv_span); i++)
            INIT_LIST_HEAD(&ci->tree_resv_span[i].link);
    }
    atomic_set(&ci->lock_writer_count, 0);
    atomic_set(&ci->read_opener_count, 0);
    atomic_set(&ci->lock_local_open_count, 0);
    atomic_set(&ci->wb_walkers, 0);
    mutex_init(&ci->ns_mutex);
    INIT_WORK(&ci->cold_work, cetrafs_inode_cold_work);
    INIT_LIST_HEAD(&ci->cold_park);
    mt_init_flags(&ci->pending, MT_FLAGS_USE_RCU);
    /* A slab object starts as whatever the page held: the identity init
     * below warns on a non-zero reservation count, which here would be
     * garbage, not a leak (a spurious WARN, fatal under panic_on_warn). */
    ci->tree_resv_n = 0;
    cetrafs_inode_identity_init_ci(ci);
    inode_init_once(&ci->vfs_inode);
}

int cetrafs_init_inode_cache(void)
{
    cetrafs_inode_cache = kmem_cache_create("cetrafs_inode_cache", sizeof(struct cetrafs_inode_info), 0,
                                            SLAB_RECLAIM_ACCOUNT | SLAB_ACCOUNT, cetrafs_inode_init_once);
    if (!cetrafs_inode_cache)
        return -ENOMEM;
    return 0;
}

void cetrafs_destroy_inode_cache(void)
{
    kmem_cache_destroy(cetrafs_inode_cache);
    cetrafs_inode_cache = NULL;
}

/* TEST ONLY: every new inode starts from a recycled object whose reader
 * count an owing nofilelock close left at 1; and ->alloc_inode keeps the
 * counts it finds, as before audit 2026-11-14 L-F1 (the control) --
 * tests/kernel/recycled_reader_count.sh. */
static bool cetrafs_alloc_recycled_reader;
cetrafs_test_param(alloc_recycled_reader, cetrafs_alloc_recycled_reader, bool, 0644);
MODULE_PARM_DESC(alloc_recycled_reader, "TEST ONLY: new inodes arrive with a stale reader count of 1");
static bool cetrafs_alloc_keeps_counts;
cetrafs_test_param(alloc_keeps_counts, cetrafs_alloc_keeps_counts, bool, 0644);
MODULE_PARM_DESC(alloc_keeps_counts, "TEST ONLY: a new inode keeps a recycled object's open counts");

/* ->alloc_inode: the constructor above already ran inode_init_once() and
 * zeroed the refcount for a freshly-created slab object; a recycled one
 * already has lock_writer_count==0 from the matching release path below
 * (an inode is never freed back to the slab while a local write-opener
 * still holds it open). lock_suspended rides on the same invariant:
 * suspending requires a local writer, and the last writer's close clears
 * it, so a recycled object can never arrive still believing it has
 * surrendered a lock. */
struct inode *cetrafs_alloc_vfs_inode(struct super_block *sb)
{
    struct cetrafs_inode_info *ci = alloc_inode_sb(sb, cetrafs_inode_cache, GFP_NOFS); /* namespace locks held (N6) */

    if (!ci)
        return NULL;
    ci->label_seen_at = 0; /* a recycled object keeps another file's */
    ci->crtime = 0;
    if (READ_ONCE(cetrafs_alloc_recycled_reader))
        atomic_set(&ci->read_opener_count, 1); /* test-only; see the parameter */
    /* The local open counters too, for every new inode -- iget's and
     * create's alike. A nofilelock close whose publish failed keeps
     * read_opener_count at 1 until the heartbeat's retry lands it, and an
     * inode evicted meanwhile went back to the slab with the count still
     * 1: the next file in that object never published its first
     * reader's presence (atomic_inc_return() == 1 was false), so a peer
     * saw no reader and could truncate or unlink under it (audit
     * 2026-11-14 L-F1). The owed on-disk bit is the heartbeat's
     * (cetrafs_lock_retry_presence()), not this object's. */
    if (!READ_ONCE(cetrafs_alloc_keeps_counts)) {
        atomic_set(&ci->read_opener_count, 0);
        atomic_set(&ci->lock_writer_count, 0);
        atomic_set(&ci->lock_local_open_count, 0);
    }
    return &ci->vfs_inode;
}

void cetrafs_free_vfs_inode(struct inode *inode)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);

    /* No cancel_work_sync() here: ->free_inode runs from an RCU callback,
     * in softirq, where it may not sleep -- and a cancel would wait, if
     * the reconcile whose final iput() freed this inode had not yet
     * returned. Nor is one needed. The reconcile is only ever queued
     * with an igrab() reference (cetrafs_sb_queue_cold()), so a PENDING
     * one keeps the inode alive and cannot be found here; a RUNNING one
     * touches nothing of ci after that iput(), and the workqueue core
     * does not touch a work item once its function has returned. The
     * unmount side is cetrafs_sb_cold_close(). What remains is checked,
     * not assumed: */
    WARN_ON_ONCE(work_pending(&ci->cold_work));
    WARN_ON_ONCE(!list_empty(&ci->cold_park)); /* parked holds a reference */

    /* ->evict_inode unconditionally drops the reservation, which
     * unpublishes this entry, so by here it must be off the mount's
     * list. Freeing it while still linked would corrupt that list --
     * and the next scrub would walk into freed memory. The ctor leaves
     * a recycled object with an empty link, so this also proves the
     * recycle invariant rather than assuming it. */
    WARN_ON_ONCE(!list_empty(&ci->resv_span.link));
    WARN_ON_ONCE(!list_empty(&ci->dio_tracks)); /* a DIO holds the file open */
    WARN_ON_ONCE(!list_empty(&ci->cv_queue) || ci->cv_leading || ci->cv_plan); /* likewise */
    {
        unsigned int i;

        for (i = 0; i < ARRAY_SIZE(ci->tree_resv_span); i++)
            WARN_ON_ONCE(!list_empty(&ci->tree_resv_span[i].link));
    }
    /* ->evict_inode empties it (cetrafs_pending_drop_all()); a recycled
     * object must not carry another file's pending blocks. */
    WARN_ON_ONCE(!mtree_empty(&ci->pending));
    /* ->evict_inode moves any held-back blocks to the mount's orphan
     * list (cetrafs_deferred_evict()); one left here would be freed
     * while the registry still links it. */
    WARN_ON_ONCE(!list_empty(&ci->deferred));
    /* ->evict_inode drops the sorted map (it is vmalloc memory, and this
     * runs in softirq). */
    WARN_ON_ONCE(ci->smap);

    kmem_cache_free(cetrafs_inode_cache, ci);
}

u64 *cetrafs_inode_crtime(struct inode *inode)
{
    return &CETRAFS_I(inode)->crtime;
}

time64_t *cetrafs_inode_label_seen_at(struct inode *inode)
{
    return &CETRAFS_I(inode)->label_seen_at;
}

struct list_head *cetrafs_inode_deferred(struct inode *inode)
{
    return &CETRAFS_I(inode)->deferred;
}

/* ---- buffered-write pending set (see cetrafs_inode_info.pending) ---- */

/* Add [first, first + count) -- merged with any range it touches.
 * Caller holds invalidate_lock exclusively, which serialises every
 * writer of the set, so the neighbours read here cannot move before the
 * store. */
/* The pending set is a maple tree indexed by unsigned long, and a logical
 * block is 48 bits (v0x000A): only a 64-bit kernel holds one. */
static_assert(BITS_PER_LONG == 64, "cetrafs needs 64-bit logical block indices");

int cetrafs_pending_add(struct inode *inode, u64 first, u32 count)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    unsigned long s = first, e = (unsigned long) first + count - 1;
    MA_STATE(mas, &ci->pending, 0, 0);
    void *entry;
    int ret;

    if (!count)
        return 0;
    lockdep_assert_held_write(&inode->i_mapping->invalidate_lock);
    /*
     * "Errors since now". errseq_sample() returns 0 while an earlier
     * error is still unseen, and a cursor of 0 reads that OLD error as
     * this set's (its good data dropped). The raw value is worse:
     * errseq_set() bumps the counter only once the old error has been
     * SEEN, so this set's own failure with the same errno leaves the
     * value unchanged, reads as clean, and the set is converted over
     * blocks whose data never landed -- the exposure "reads as zeros"
     * exists to prevent (audit F11). So consume the unseen state into
     * the set's cursor: errseq_check_and_advance() marks it seen, and
     * from then on any new error moves the counter. The file
     * descriptors' own cursors are untouched, so fsync and close still
     * report the old error.
     */
    if (mtree_empty(&ci->pending)) {
        errseq_t since = errseq_sample(&inode->i_mapping->wb_err);

        (void) errseq_check_and_advance(&inode->i_mapping->wb_err, &since);
        ci->pending_wb_err = since;
    }
    mtree_lock(&ci->pending);
    if (s > 0) {
        mas_set(&mas, s - 1);
        entry = mas_walk(&mas);
        if (entry)
            s = mas.index;
    }
    mas_set(&mas, e + 1);
    entry = mas_walk(&mas);
    if (entry)
        e = mas.last;
    mas_set_range(&mas, s, e);
    ret = mas_store_gfp(&mas, xa_mk_value(1), GFP_NOFS);
    mtree_unlock(&ci->pending);
    return ret;
}

/* Blocks from `block` to the end of its pending range, 0 if not pending.
 * Lockless. */
u32 cetrafs_pending_run(struct inode *inode, u64 block)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    MA_STATE(mas, &ci->pending, block, block);
    unsigned long last = 0;
    void *entry;

    if (mtree_empty(&ci->pending))
        return 0;
    rcu_read_lock();
    entry = mas_walk(&mas);
    if (entry)
        last = mas.last;
    rcu_read_unlock();
    if (!entry)
        return 0;
    return (u32) min_t(u64, (u64) last - block + 1, U32_MAX);
}

/* The first pending range ending at or after `from`: *first (clamped to
 * `from`) and *last. -ENOENT if there is none. Lockless. */
int cetrafs_pending_next(struct inode *inode, u64 from, u64 *first, u64 *last)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    MA_STATE(mas, &ci->pending, from, from);
    void *entry;
    int ret = -ENOENT;

    if (mtree_empty(&ci->pending))
        return -ENOENT;
    rcu_read_lock();
    entry = mas_find(&mas, ULONG_MAX);
    if (entry) {
        *first = max_t(u64, mas.index, from);
        *last = mas.last;
        ret = 0;
    }
    rcu_read_unlock();
    return ret;
}

/* The span of the whole pending set: *lo (its first block) to *hi (its
 * last). false if the set is empty. Lockless, like cetrafs_pending_next(). */
bool cetrafs_pending_span(struct inode *inode, u64 *lo, u64 *hi)
{
    u64 first, last, at = 0;
    bool any = false;

    *lo = U64_MAX;
    *hi = 0;
    while (!cetrafs_pending_next(inode, at, &first, &last)) {
        *lo = min_t(u64, *lo, first);
        *hi = max_t(u64, *hi, last);
        at = (u64) last + 1;
        any = true;
    }
    return any;
}

/*
 * The preallocated ranges one O_DIRECT write mapped, from its mapping to
 * its completion. Carried as the DIO's b_private, which the DIO code
 * keeps across the write's get_block calls and hands to the completion.
 * A write that maps more ranges than fit widens the last one: a busy
 * range too large only ever stops a unit convert.
 */
#define CETRAFS_DIO_TRACK_MAGIC 0x43544b44U /* "DKTC" */
#define CETRAFS_DIO_TRACK_RANGES 16

struct cetrafs_dio_track {
    u32 magic;
    u32 n;
    struct list_head link;
    struct {
        u64 first, last;
    } r[CETRAFS_DIO_TRACK_RANGES];
};

/* TEST ONLY: O_DIRECT writes in flight are not tracked, so a unit
 * convert may zero their blocks (tests/kernel/convert_unit.sh). */
static bool cetrafs_dio_track_off;
cetrafs_test_param(dio_track_off, cetrafs_dio_track_off, bool, 0644);
MODULE_PARM_DESC(dio_track_off, "TEST ONLY: unit converts do not see O_DIRECT writes in flight");

bool cetrafs_dio_is_track(void *p)
{
    return p && ((struct cetrafs_dio_track *) p)->magic == CETRAFS_DIO_TRACK_MAGIC;
}

/* Record [first, first + count) for the DIO whose b_private is 'cur'
 * (NULL: its first preallocated mapping). Returns the tracker, or NULL
 * when none could be allocated -- the write must then fail: untracked,
 * its landed data could be zeroed by a unit convert. Caller holds
 * invalidate_lock exclusively. */
void *cetrafs_dio_track_add(struct inode *inode, void *cur, u64 first, u32 count)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    struct cetrafs_dio_track *t = cur;
    u64 last = first + count - 1;

    if (!count)
        return cur;
    if (!cetrafs_dio_is_track(t)) {
        t = kzalloc(sizeof(*t), GFP_NOFS);
        if (!t)
            return NULL;
        t->magic = CETRAFS_DIO_TRACK_MAGIC;
        INIT_LIST_HEAD(&t->link);
        spin_lock(&ci->dio_track_lock);
        list_add(&t->link, &ci->dio_tracks);
        spin_unlock(&ci->dio_track_lock);
    }
    spin_lock(&ci->dio_track_lock);
    if (t->n < CETRAFS_DIO_TRACK_RANGES) {
        t->r[t->n].first = first;
        t->r[t->n].last = last;
        t->n++;
    } else {
        t->r[t->n - 1].first = min(t->r[t->n - 1].first, first);
        t->r[t->n - 1].last = max(t->r[t->n - 1].last, last);
    }
    spin_unlock(&ci->dio_track_lock);
    return t;
}

/* The DIO completed (converted, or failed): its ranges are no longer in
 * flight. After the conversion, so no unit convert sees them free with
 * their data landed and unconverted. */
void cetrafs_dio_track_done(struct inode *inode, void *p)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    struct cetrafs_dio_track *t = p;

    if (!cetrafs_dio_is_track(t))
        return;
    spin_lock(&ci->dio_track_lock);
    list_del_init(&t->link);
    spin_unlock(&ci->dio_track_lock);
    t->magic = 0;
    kfree(t);
}

/*
 * The batched O_DIRECT completion's queue (file.c cetrafs_dio_cv_batch()).
 * Enqueue: true when the caller must lead -- no batch was being led.
 * Take: the whole queue, for the leader, into 'batch'. Handoff: after a
 * batch, the next leader -- the first completion still queued -- or NULL,
 * and then nobody leads until the next enqueue.
 */
bool cetrafs_cv_enqueue(struct inode *inode, struct cetrafs_cv_req *r)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    bool lead;

    spin_lock(&ci->cv_lock);
    list_add_tail(&r->link, &ci->cv_queue);
    lead = !ci->cv_leading;
    ci->cv_leading = true;
    spin_unlock(&ci->cv_lock);
    return lead;
}

void cetrafs_cv_take(struct inode *inode, struct list_head *batch)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);

    spin_lock(&ci->cv_lock);
    list_splice_init(&ci->cv_queue, batch);
    spin_unlock(&ci->cv_lock);
}

struct cetrafs_cv_req *cetrafs_cv_handoff(struct inode *inode)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    struct cetrafs_cv_req *next = NULL;

    spin_lock(&ci->cv_lock);
    if (list_empty(&ci->cv_queue))
        ci->cv_leading = false;
    else
        next = list_first_entry(&ci->cv_queue, struct cetrafs_cv_req, link);
    spin_unlock(&ci->cv_lock);
    return next;
}

struct cetrafs_cv_plan *cetrafs_inode_cv_plan(struct inode *inode)
{
    return CETRAFS_I(inode)->cv_plan;
}

void cetrafs_inode_set_cv_plan(struct inode *inode, struct cetrafs_cv_plan *plan)
{
    lockdep_assert_held_write(&inode->i_mapping->invalidate_lock);
    CETRAFS_I(inode)->cv_plan = plan;
}

/*
 * Has an O_DIRECT write in flight mapped any of [first, first + count)?
 * Its data may have landed, unconverted: a unit convert must neither zero
 * those blocks nor mark them written. Caller holds invalidate_lock
 * exclusively, which every mapping that adds a tracker holds too.
 */
bool cetrafs_unit_dio_busy(struct inode *inode, u64 first, u32 count)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    struct cetrafs_dio_track *t;
    u64 last = first + count - 1;
    bool busy = false;
    u32 i;

    if (!count)
        return false;
    if (READ_ONCE(cetrafs_dio_track_off))
        return false;
    spin_lock(&ci->dio_track_lock);
    list_for_each_entry(t, &ci->dio_tracks, link) {
        for (i = 0; i < t->n && !busy; i++)
            busy = t->r[i].first <= last && first <= t->r[i].last;
        if (busy)
            break;
    }
    spin_unlock(&ci->dio_track_lock);
    return busy;
}

bool cetrafs_pending_any(struct inode *inode)
{
    return !mtree_empty(&CETRAFS_I(inode)->pending);
}

bool cetrafs_conv_unflushed(struct inode *inode)
{
    return READ_ONCE(CETRAFS_I(inode)->conv_unflushed);
}

void cetrafs_conv_unflushed_set(struct inode *inode, bool unflushed)
{
    WRITE_ONCE(CETRAFS_I(inode)->conv_unflushed, unflushed);
}

/* A writeback error since the set was started: see the field. */
bool cetrafs_pending_wb_failed(struct inode *inode)
{
    /* The cursor was advanced past every error the set began with
     * (cetrafs_pending_add()), so it carries the seen bit, and only a
     * new error -- which then moves the counter -- changes the value. */
    return errseq_check(&inode->i_mapping->wb_err, CETRAFS_I(inode)->pending_wb_err) != 0;
}

/* Remove [first, last]. Must not fail: a stale entry would later make a
 * NEW preallocated block at that offset read as data -- whatever its
 * previous owner left there. Caller holds invalidate_lock exclusively. */
void cetrafs_pending_clear(struct inode *inode, u64 first, u64 last)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);

    if (mtree_empty(&ci->pending) || first > last)
        return;
    lockdep_assert_held_write(&inode->i_mapping->invalidate_lock);
    mtree_store_range(&ci->pending, first, last, NULL, GFP_NOFS | __GFP_NOFAIL);
}

/*
 * Reserve the blocks a tree append may need -- a leaf and an interior --
 * BEFORE a convert shrinks a full leaf to hand its block to that append.
 * Allocated after the shrink, a full volume failed the append and left
 * the written block in no extent: data on the device, a hole in the map
 * (audit FD-1). Reserved first, ENOSPC fails the convert
 * with nothing edited, and the block stays pending for a later boundary.
 * The blocks are set and unreferenced while held -- a few microseconds,
 * the window every tree append already has between its allocation and
 * its publish. Caller holds invalidate_lock exclusively.
 */
/* TEST ONLY: a tree append made for a convert finds the volume full --
 * the reserve (fixed order) or the append itself (tree_resv_off, the
 * old order). tests/kernel/convert_append_nospc.sh. */
bool cetrafs_convert_append_nospc;
cetrafs_test_param(convert_append_nospc, cetrafs_convert_append_nospc, bool, 0644);
MODULE_PARM_DESC(convert_append_nospc, "TEST ONLY: tree blocks for a convert's append fail with ENOSPC");

/* TEST ONLY: fail the Nth tree-block allocation from now (a countdown; it
 * disarms after one failure and then reads 0). Every tree block the
 * module takes from the allocator goes through
 * cetrafs_tree_block_anywhere(), counted in cetrafs_tree_allocs (procfs
 * info tree_allocs). A block handed out of a convert's reservation is not
 * an allocation and cannot fail, so it is neither counted nor refused. The
 * class 56 instrument: tests/kernel/fsx_enospc_sweep.sh walks N over a run. */
static uint cetrafs_tree_alloc_fail_at;
cetrafs_test_param(tree_alloc_fail_at, cetrafs_tree_alloc_fail_at, uint, 0644);
MODULE_PARM_DESC(tree_alloc_fail_at, "TEST ONLY: the Nth tree-block allocation from now fails with ENOSPC (0 = off)");
atomic64_t cetrafs_tree_allocs = ATOMIC64_INIT(0);
static DEFINE_SPINLOCK(cetrafs_tree_alloc_lock);

static bool cetrafs_tree_alloc_hit(void)
{
    bool hit = false;

    atomic64_inc(&cetrafs_tree_allocs);
    if (!READ_ONCE(cetrafs_tree_alloc_fail_at))
        return false;
    spin_lock(&cetrafs_tree_alloc_lock);
    if (cetrafs_tree_alloc_fail_at && --cetrafs_tree_alloc_fail_at == 0)
        hit = true;
    spin_unlock(&cetrafs_tree_alloc_lock);
    return hit;
}

int cetrafs_tree_block_anywhere(struct super_block *sb, u32 *bg, u64 *lba)
{
    if (cetrafs_tree_alloc_hit())
        return -ENOSPC;
    return cetrafs_alloc_block_anywhere(sb, bg, lba);
}

/* TEST ONLY: reserve tree blocks without writing them first -- the
 * order before the thin-pool provisioning below (tests/kernel/
 * thin_nospc_convert.sh's control). */
static bool cetrafs_resv_provision_off;
cetrafs_test_param(resv_provision_off, cetrafs_resv_provision_off, bool, 0644);
MODULE_PARM_DESC(resv_provision_off, "TEST ONLY: reserved tree blocks are not written when reserved");

/*
 * Write a reserved block once, zeroed, before the convert edits anything:
 * on a thin-provisioned LUN the write is what allocates it. The append
 * that later uses it as a leaf or interior writes it through
 * cetrafs_sync_new_buffer(), where a full pool is an ENOSPC for the
 * operation -- clean for a block nothing names, not for one the convert
 * appends to AFTER shrinking a leaf, which may already be on the device
 * (cetrafs_convert_source_durable()): the rest of the preallocation
 * became a hole (B-2, re-opened by A-4). Provisioned here, the pool says
 * no while nothing has changed. Nothing references the block, so its
 * failure frees it.
 */
static int cetrafs_tree_resv_provision(struct super_block *sb, u64 lba)
{
    struct buffer_head *bh;
    int ret;

    if (READ_ONCE(cetrafs_resv_provision_off))
        return 0; /* test-only; see the parameter */
    bh = cetrafs_getblk_overwrite(sb, lba);
    if (!bh)
        return -EIO;
    memset(bh->b_data, 0, CETRAFS_BLOCK_SIZE);
    cetrafs_bh_end_update(sb, bh);
    ret = cetrafs_sync_new_buffer(sb, bh);
    brelse(bh);
    return ret;
}

/* TEST ONLY: provision the reserve one block at a time, each write
 * waited for -- as before F-5 (tests/kernel/tree_resv_batched.sh). */
static bool cetrafs_resv_provision_serial;
cetrafs_test_param(resv_provision_serial, cetrafs_resv_provision_serial, bool, 0644);
MODULE_PARM_DESC(resv_provision_serial, "TEST ONLY: reserved tree blocks are written one at a time");

/* TEST ONLY: kept reserve blocks are not published in the reservation
 * registry, so a scrub may take them for leaks (tests/kernel/
 * tree_resv_kept.sh's control). */
static bool cetrafs_tree_resv_unregistered;
cetrafs_test_param(tree_resv_unregistered, cetrafs_tree_resv_unregistered, bool, 0644);
MODULE_PARM_DESC(tree_resv_unregistered, "TEST ONLY: the converts' kept tree reserve is not in the reservation registry");

static void cetrafs_tree_resv_publish(struct super_block *sb, struct cetrafs_inode_info *ci)
{
    if (!READ_ONCE(cetrafs_tree_resv_unregistered))
        cetrafs_resv_publish(sb, &ci->tree_resv_span[ci->tree_resv_n], ci->tree_resv_lba[ci->tree_resv_n], 1);
}

int cetrafs_tree_resv_fill(struct inode *inode)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    struct super_block *sb = inode->i_sb;
    struct buffer_head *bhs[ARRAY_SIZE(ci->tree_resv_lba)];
    unsigned int first = ci->tree_resv_n, n = 0, i;
    int ret = 0;

    if (READ_ONCE(cetrafs_convert_append_nospc))
        return -ENOSPC;
    if (READ_ONCE(cetrafs_resv_provision_serial)) {
        while (ci->tree_resv_n < ARRAY_SIZE(ci->tree_resv_lba)) {
            ret = cetrafs_tree_block_anywhere(sb, &ci->tree_resv_bg[ci->tree_resv_n],
                                              &ci->tree_resv_lba[ci->tree_resv_n]);
            if (ret)
                return ret;
            cetrafs_tree_resv_publish(sb, ci);
            ret = cetrafs_tree_resv_provision(sb, ci->tree_resv_lba[ci->tree_resv_n]);
            if (ret) {
                cetrafs_free_data_block(sb, ci->tree_resv_lba[ci->tree_resv_n]);
                cetrafs_resv_unpublish(sb, &ci->tree_resv_span[ci->tree_resv_n]);
                return ret;
            }
            ci->tree_resv_n++;
        }
        return 0;
    }
    /* Every block allocated first, then all written together (F-5). */
    while (ci->tree_resv_n < ARRAY_SIZE(ci->tree_resv_lba)) {
        ret = cetrafs_tree_block_anywhere(sb, &ci->tree_resv_bg[ci->tree_resv_n], &ci->tree_resv_lba[ci->tree_resv_n]);
        if (ret)
            break;
        cetrafs_tree_resv_publish(sb, ci);
        ci->tree_resv_n++;
    }
    if (!READ_ONCE(cetrafs_resv_provision_off)) {
        for (i = first; i < ci->tree_resv_n; i++) {
            struct buffer_head *bh = cetrafs_getblk_overwrite(sb, ci->tree_resv_lba[i]);

            if (!bh) {
                ret = ret ? ret : -EIO;
                break;
            }
            memset(bh->b_data, 0, CETRAFS_BLOCK_SIZE);
            cetrafs_bh_end_update(sb, bh);
            bhs[n++] = bh;
        }
        if (n) {
            int wret = cetrafs_sync_new_buffers(sb, bhs, n);

            if (wret && (!ret || wret == -ENOSPC))
                ret = wret;
        }
        for (i = 0; i < n; i++)
            brelse(bhs[i]);
    }
    if (ret) {
        /* None of this fill is referenced: all of it goes back, so a
         * refused fill leaves the reserve as it found it. */
        while (ci->tree_resv_n > first) {
            ci->tree_resv_n--;
            cetrafs_free_data_block(sb, ci->tree_resv_lba[ci->tree_resv_n]);
            cetrafs_resv_unpublish(sb, &ci->tree_resv_span[ci->tree_resv_n]);
        }
    }
    return ret;
}

/* A tree block for an append: a reserved one first. */
int cetrafs_tree_alloc_block(struct inode *inode, u32 *bg, u64 *lba)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);

    if (READ_ONCE(cetrafs_convert_append_nospc) && ci->tree_in_convert_append)
        return -ENOSPC; /* test-only; see the parameter */
    if (ci->tree_resv_n) {
        ci->tree_resv_n--;
        *bg = ci->tree_resv_bg[ci->tree_resv_n];
        *lba = ci->tree_resv_lba[ci->tree_resv_n];
        /* An append's block from here: named in core by the edit it is
         * taken for, within this get_block, like any fresh allocation. */
        cetrafs_resv_unpublish(inode->i_sb, &ci->tree_resv_span[ci->tree_resv_n]);
        return 0;
    }
    return cetrafs_tree_block_anywhere(inode->i_sb, bg, lba);
}

void cetrafs_tree_mark_convert_append(struct inode *inode, bool on)
{
    CETRAFS_I(inode)->tree_in_convert_append = on;
}

/* Give back the reserve: never referenced by anything, so free at once
 * -- before the span goes, so a scrub running meanwhile still skips the
 * blocks. Caller holds invalidate_lock exclusively, or the inode is
 * being evicted. */
void cetrafs_tree_resv_release(struct inode *inode)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);

    while (ci->tree_resv_n) {
        ci->tree_resv_n--;
        cetrafs_free_data_block(inode->i_sb, ci->tree_resv_lba[ci->tree_resv_n]);
        cetrafs_resv_unpublish(inode->i_sb, &ci->tree_resv_span[ci->tree_resv_n]);
    }
}

/* At a write close: what was kept for the next convert goes back. */
void cetrafs_tree_resv_drop(struct inode *inode)
{
    if (!READ_ONCE(CETRAFS_I(inode)->tree_resv_n))
        return;
    filemap_invalidate_lock(inode->i_mapping);
    cetrafs_tree_resv_release(inode);
    filemap_invalidate_unlock(inode->i_mapping);
}

/* TEST ONLY: a last close whose conversion was refused for room stops
 * the mount, as before B-8 (tests/kernel/tree_full_convert.sh, buf). */
static bool cetrafs_close_nospc_stops;
cetrafs_test_param(close_nospc_stops, cetrafs_close_nospc_stops, bool, 0644);

/* TEST ONLY: the last close gives a refusal of the pool's three tries and
 * then drops, as before F-47 -- the control of close_space_waits.sh. */
static bool cetrafs_close_space_wait_off;
cetrafs_test_param(close_space_wait_off, cetrafs_close_space_wait_off, bool, 0644);
MODULE_PARM_DESC(close_space_wait_off, "TEST ONLY: the last close drops writes a full pool refused, as before F-47");

atomic64_t cetrafs_close_space_waits = ATOMIC64_INIT(0);

/* Every refusal the device made for space, wherever it was counted. */
static u64 cetrafs_pool_refusals(void)
{
    return cetrafs_bmap_refusal_count() + cetrafs_held_refusal_count() + cetrafs_tree_refusal_count() +
           cetrafs_meta_nospc_count();
}
MODULE_PARM_DESC(close_nospc_stops, "TEST ONLY: a last close refused ENOSPC converting buffered blocks stops the mount");

atomic64_t cetrafs_close_nospc_drops = ATOMIC64_INIT(0);

/* Drop the pending set and the page cache over its span: the blocks read
 * as zeros from the device, and a cached copy of the refused data must
 * not keep answering on this node alone. Under invalidate_lock, so no
 * fault maps a page back in between. */
static void cetrafs_pending_forget_cached(struct inode *inode)
{
    struct address_space *m = inode->i_mapping;
    unsigned int shift = PAGE_SHIFT - inode->i_blkbits;
    u64 lo, hi;
    bool any;

    filemap_invalidate_lock(m);
    any = cetrafs_pending_span(inode, &lo, &hi);
    cetrafs_pending_drop_all(inode);
    if (any)
        (void) invalidate_inode_pages2_range(m, (pgoff_t) (lo >> shift), (pgoff_t) (hi >> shift));
    filemap_invalidate_unlock(m);
}

/* Forget every pending block, converting none: they keep reading as
 * zeros. For eviction and for a writeback that failed. */
void cetrafs_pending_drop_all(struct inode *inode)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);

    /* Erase, not mtree_destroy(): destroy re-initialises the tree's
     * flags from what it finds, and this object is recycled by the slab
     * constructor (cetrafs_inode_init_once()), which alone sets
     * MT_FLAGS_USE_RCU -- the mode the lockless readers above rely on to
     * have the nodes they walk freed after a grace period. A store of
     * NULL over everything frees the same nodes, through RCU, and leaves
     * the flags as the constructor made them. */
    if (!mtree_empty(&ci->pending))
        mtree_store_range(&ci->pending, 0, ULONG_MAX, NULL, GFP_NOFS | __GFP_NOFAIL);
}

/* ---- on-disk lock field as an atomic compare-and-swap --------------
 *
 * The whole-file lock lives in three fields of the inode record, and the
 * record sits alone in the first sector of its own block (v0x0007/9), so
 * taking or releasing the lock is one CAS of that sector.
 * The swap itself carries the decision: it only lands if the record is still byte-for-byte what the
 * decision was made against, so a lost race cannot be mistaken for a
 * win. (That silent double-claim is the exact bug this file's
 * header describes; CAS makes it unrepresentable rather than merely
 * checked-for.)
 *
 * Staleness of a foreign holder cannot be judged inside the mutator (it
 * needs I/O against the Node Registry), so the caller decides first and
 * passes the verdict in: a steal is accepted ONLY from the exact owner
 * id it validated. Anything else the mutator sees -- a different owner,
 * a re-locked file, a replaced inode -- rejects the swap.
 */
/* Reader-presence modes for cetrafs_lock_cas_ctx. */
enum cetrafs_reader_op {
    CETRAFS_READER_NONE = 0,
    CETRAFS_READER_SET,
    CETRAFS_READER_CLEAR, /* clears this node's suspended-writer bit too */
    CETRAFS_SUSPEND_SET,  /* mark this node's presence as a suspended writer */
    CETRAFS_SUSPEND_CLEAR,
    CETRAFS_WRITER_SET,   /* mark this node's presence as a nofilelock writer */
    CETRAFS_WRITER_CLEAR, /* (write_open_nodes; READER_CLEAR clears it too) */
};

/* TEST ONLY: a read-open does not re-apply the record after its presence
 * is published, as before audit L-F4 -- the control of
 * tests/kernel/read_open_after_publish.sh. */
static bool cetrafs_lock_open_reapply_off;
cetrafs_test_param(lock_open_reapply_off, cetrafs_lock_open_reapply_off, bool, 0644);
MODULE_PARM_DESC(lock_open_reapply_off, "TEST ONLY: a read-open applies the record it read before its presence was published");

/* TEST ONLY: the presence swap reads past a judged-stale holder by row
 * alone, as before audit L-F3 -- the control of
 * tests/kernel/read_open_judged_incarnation.sh. */
static bool cetrafs_lock_owner_ok_row_only;
cetrafs_test_param(lock_owner_ok_row_only, cetrafs_lock_owner_ok_row_only, bool, 0644);
MODULE_PARM_DESC(lock_owner_ok_row_only, "TEST ONLY: a presence swap reads past a judged-stale holder by row only");

struct cetrafs_lock_cas_ctx {
    u32 my_node_id;
    u64 generation; /* inode must still be this incarnation (v0x0008) */
    bool claim;     /* true: take the lock; false: release ours */
    bool allow_steal;
    bool steal_release; /* clear the lock to NONE if it is EXCLUSIVE and
                         * owned by steal_from -- a steal-to-NONE, used
                         * under nofilelock to clear a stale foreign lock
                         * we are bypassing rather than claiming (we never
                         * auto-claim there). Independent of claim/release. */
    u32 steal_from;     /* meaningful when allow_steal or steal_release */
    /* Incarnations (cetrafs_node_entry_t.incarnation, format 0x000A).
     * my_incarnation: what a claim or a presence SET stamps -- this
     * mount's (cetrafs_lock_cas() fills it in). steal_incarnation: the
     * incarnation of the claim a reclaim judged (allow_steal,
     * steal_release, or a reader CLEAR of another node's bit with
     * check_incarnation): the swap takes that claim only while it still
     * carries it. A claim the node took again after re-attaching carries
     * a new one, so a reclaim cannot displace it, and there is nothing
     * to give back afterwards (F10). 'moved' (out, per attempt): the
     * claim was there under another incarnation -- a live one. */
    u32 my_incarnation;
    u32 steal_incarnation;
    bool check_incarnation;
    bool moved;

    /* relocating: a claim takes the lock as CETRAFS_LOCK_RELOCATING (the
     * defrag pin of an idle file), which a peer may ask back.
     * yield_request: ask for it -- swap RELOCATING to YIELD while the
     * record still shows steal_from's claim under steal_incarnation.
     * 'moved' (out): it is no longer that relocation (released, retaken,
     * or a real writer's). */
    bool relocating;
    bool yield_request;
    /* promote: our RELOCATING or YIELD becomes EXCLUSIVE -- a local
     * writer opened under this node's own move pin (the inverse of
     * demote below). */
    bool promote;
    /* demote: our EXCLUSIVE becomes RELOCATING -- the last writer closed
     * while the mover is pinned on its lock. */
    bool demote;

    /* Reader presence. When set, this CAS is purely about
     * read_open_nodes and leaves the write lock alone -- the two are
     * orthogonal and a reader must never disturb a writer's claim. */
    enum cetrafs_reader_op reader_op;
    /* READER_SET: set the write_open_nodes bit in the same swap (a
     * nofilelock write-open that is this node's first opener). */
    bool set_writer;

    /* The access rule (docs/internal/BASICS.md): one writer and nobody
     * else, or readers and no writer. Checked INSIDE the swap, so two
     * opens cannot both pass by each checking before the other landed:
     *  - refuse_readers: a write claim fails while another node is in
     *    read_open_nodes as a READER (suspended writers -- a handoff in
     *    progress -- do not count; stale bits were cleared beforehand);
     *  - refuse_foreign_lock: a reader publish fails while another node
     *    holds the exclusive lock or is a suspended writer -- except
     *    lock_owner_ok, a holder the caller judged stale and reads past. */
    bool refuse_readers;
    bool refuse_foreign_lock;
    /*  - refuse_foreign_excl: the exclusive-lock half of the above alone,
     *    for a nofilelock write-open (a suspended writer is a handoff to
     *    it, not a conflict). */
    bool refuse_foreign_excl;
    u32 lock_owner_ok;  /* with steal_incarnation: the judged holder's claim */
    /* out (READER_SET): the refusal was a peer's RELOCATING or YIELD
     * pin -- a background move the open may ask back, not a writer. */
    bool refused_by_mover;
};

/*
 * Inside an opener's swap (presence publish or write claim): has the
 * file lost its last name, and does this node hold nothing on it yet?
 *
 * Eviction frees a file once its record reads nlink 0 and no live peer
 * shows in read_open_nodes or the lock. It asks that with a forced-fresh
 * read, but the free itself is a later CAS that checks only nlink,
 * generation and the namespace lock -- so an open whose presence (or
 * claim) landed between the two went unseen, and the evicting node freed
 * blocks the opener then read and wrote through its fd. The opener's own
 * check of nlink ran on its read, before its swap, which is the same gap
 * from the other side.
 *
 * Refusing here closes it without moving the evict's check: both swaps
 * act on this one sector, and the evict reads nlink 0 BEFORE it asks
 * about openers. An opener that lands before that read is seen by it; one
 * that lands after it finds nlink 0 here and is refused. Nothing can land
 * in between.
 *
 * "Holds nothing yet": a node that already has the file open -- its bit
 * in read_open_nodes, or the lock -- is already visible to every evict,
 * so its further opens (a reopen of an unlinked file through
 * /proc/self/fd, a lock resumed after a suspend) are not this race.
 * tests/kernel/open_vs_evict.sh.
 */
static bool cetrafs_lock_rec_dead_to_us(const cetrafs_inode_t *rec, u32 my_node_id)
{
    u64 bit = 1ULL << (my_node_id % CETRAFS_MAX_READER_NODES);

    if (cetrafs_le32(rec->nlink) != 0)
        return false;
    if (cetrafs_le64(rec->read_open_nodes) & bit)
        return false;
    if (cetrafs_lock_mode_held(cetrafs_le32(rec->lock_mode)) && cetrafs_le32(rec->lock_owner_node) == my_node_id)
        return false;
    return true;
}

/* TEST ONLY: the lock CAS stamps a fresh checksum over a sector that
 * fails its own -- the negative control for ctest cas-image-check. */
static bool cetrafs_lock_cas_skip_crc;
cetrafs_test_param(lock_cas_skip_crc, cetrafs_lock_cas_skip_crc, bool, 0644);
MODULE_PARM_DESC(lock_cas_skip_crc, "TEST ONLY: the lock CAS does not refuse a sector failing its checksum");

/* TEST ONLY: a reclaim's reader-bit CLEAR takes the node's bit whatever
 * incarnation stamped it -- the swap before format 0x000A, the control
 * of ctest reader-reattach. */
static bool cetrafs_lock_reader_clear_any_incarnation;
cetrafs_test_param(lock_reader_clear_any_incarnation, cetrafs_lock_reader_clear_any_incarnation, bool, 0644);
MODULE_PARM_DESC(lock_reader_clear_any_incarnation,
                 "TEST ONLY: a stale reader's bit is cleared whatever incarnation stamped it");

static int cetrafs_lock_cas_mutate(void *image, unsigned int len, void *priv)
{
    struct cetrafs_lock_cas_ctx *ctx = priv;
    cetrafs_inode_t rec;

    /* v0x0005: the image is the record's NAMESPACE SECTOR (512 bytes) --
     * everything this mutate touches (locks, presence) lives there. */
    if (len < CETRAFS_INODE_NS_BYTES)
        return -EINVAL;
    memset(&rec, 0, sizeof(rec));
    memcpy(&rec, image, CETRAFS_INODE_NS_BYTES);

    /* Every branch below keeps the fields it does not change and stamps
     * a fresh checksum: over a sector that fails its own, that turns a
     * tear or damage into a record every checker accepts. Same refusal
     * as inode.c's namespace mutator. */
    if (cetrafs_inode_crc_ns(&rec) != (u32) cetrafs_le64(rec.ns_checksum) && !READ_ONCE(cetrafs_lock_cas_skip_crc)) {
        pr_warn_ratelimited("lock CAS: the namespace sector on the device fails its checksum -- refusing to "
                            "stamp a fresh one\n");
        return -EUCLEAN;
    }

    if (cetrafs_le64(rec.generation) != ctx->generation)
        return -ESTALE; /* number reused for a different file */

    if (ctx->reader_op != CETRAFS_READER_NONE) {
        u64 bit = 1ULL << (ctx->my_node_id % CETRAFS_MAX_READER_NODES);
        u64 want;

        /* Per attempt, as the lock claim's: did THIS image clear a bit
         * that was set? A CLEAR finding the bit already clear returns 1,
         * which the CAS wrapper folds into 0 -- indistinguishable from a
         * clear that landed, unless recorded here. */
        u32 slot = ctx->my_node_id % CETRAFS_MAX_READER_NODES;

        ctx->moved = false;

        if (ctx->reader_op == CETRAFS_SUSPEND_SET || ctx->reader_op == CETRAFS_SUSPEND_CLEAR) {
            u64 sw = cetrafs_le64(rec.suspended_writer_nodes);
            u64 nsw = (ctx->reader_op == CETRAFS_SUSPEND_SET) ? (sw | bit) : (sw & ~bit);

            /* Only ever a subset of read_open_nodes: presence is
             * published first, and is what every destructive path reads. */
            if (ctx->reader_op == CETRAFS_SUSPEND_SET && !(cetrafs_le64(rec.read_open_nodes) & bit))
                return -EINVAL;
            if (nsw == sw)
                return 1;
            rec.suspended_writer_nodes = cetrafs_cpu_to_le64(nsw);
            cetrafs_inode_stamp_crc_ns(&rec);
            memcpy(image, &rec, CETRAFS_INODE_NS_BYTES);
            return 0;
        }

        if (ctx->reader_op == CETRAFS_WRITER_SET || ctx->reader_op == CETRAFS_WRITER_CLEAR) {
            u64 wo = cetrafs_le64(rec.write_open_nodes);
            u64 nwo = (ctx->reader_op == CETRAFS_WRITER_SET) ? (wo | bit) : (wo & ~bit);

            /* A subset of read_open_nodes, as the suspended mark is. */
            if (ctx->reader_op == CETRAFS_WRITER_SET && !(cetrafs_le64(rec.read_open_nodes) & bit))
                return -EINVAL;
            if (nwo == wo)
                return 1;
            rec.write_open_nodes = cetrafs_cpu_to_le64(nwo);
            cetrafs_inode_stamp_crc_ns(&rec);
            memcpy(image, &rec, CETRAFS_INODE_NS_BYTES);
            return 0;
        }

        if (ctx->reader_op == CETRAFS_READER_SET && cetrafs_lock_rec_dead_to_us(&rec, ctx->my_node_id))
            return -ENOENT; /* deleted since our read: see the helper */

        if (ctx->reader_op == CETRAFS_READER_SET && (ctx->refuse_foreign_lock || ctx->refuse_foreign_excl)) {
            u32 owner = cetrafs_le32(rec.lock_owner_node);

            /* The holder the caller judged stale is read past only while
             * it is still that claim: the same row AND the incarnation
             * judged. A row that re-attached and took the lock again since
             * the judgement is a live holder (audit L-F3). */
            bool judged = owner == ctx->lock_owner_ok &&
                          (READ_ONCE(cetrafs_lock_owner_ok_row_only) ||
                           cetrafs_le32(rec.lock_owner_incarnation) == ctx->steal_incarnation);

            if (cetrafs_lock_mode_held(cetrafs_le32(rec.lock_mode)) && owner != ctx->my_node_id && !judged) {
                u32 m = cetrafs_le32(rec.lock_mode);

                ctx->refused_by_mover = m == CETRAFS_LOCK_RELOCATING || m == CETRAFS_LOCK_YIELD;
                return -ETXTBSY; /* a writer claimed it since our check -- or a mover pinned it */
            }
            if (ctx->refuse_foreign_lock && (cetrafs_le64(rec.suspended_writer_nodes) & ~bit))
                return -ETXTBSY; /* a writer handing it over still writes */
        }

        /* A reclaim clears another node's bit only while it is still the
         * incarnation that was judged: one stamped since is that node's
         * new open, a live reader (F10). */
        if (ctx->reader_op == CETRAFS_READER_CLEAR && ctx->check_incarnation &&
            !READ_ONCE(cetrafs_lock_reader_clear_any_incarnation) && (cetrafs_le64(rec.read_open_nodes) & bit) &&
            cetrafs_le32(rec.read_open_incarnation[slot]) != ctx->steal_incarnation) {
            ctx->moved = true;
            return 1;
        }

        want = (ctx->reader_op == CETRAFS_READER_SET) ? (cetrafs_le64(rec.read_open_nodes) | bit)
                                                      : (cetrafs_le64(rec.read_open_nodes) & ~bit);
        if (ctx->reader_op == CETRAFS_READER_CLEAR &&
            ((cetrafs_le64(rec.suspended_writer_nodes) | cetrafs_le64(rec.write_open_nodes)) & bit)) {
            /* Gone entirely: a suspended writer's mark and a writer's
             * bit go with its presence (last close while suspended, or a
             * dead node's bits being cleared). */
            rec.suspended_writer_nodes = cetrafs_cpu_to_le64(cetrafs_le64(rec.suspended_writer_nodes) & ~bit);
            rec.write_open_nodes = cetrafs_cpu_to_le64(cetrafs_le64(rec.write_open_nodes) & ~bit);
            rec.read_open_nodes = cetrafs_cpu_to_le64(want);
            rec.read_open_incarnation[slot] = cetrafs_cpu_to_le32(0);
            cetrafs_inode_stamp_crc_ns(&rec);
            memcpy(image, &rec, CETRAFS_INODE_NS_BYTES);
            return 0;
        }

        if (want == cetrafs_le64(rec.read_open_nodes) &&
            (ctx->reader_op != CETRAFS_READER_SET ||
             (cetrafs_le32(rec.read_open_incarnation[slot]) == ctx->my_incarnation &&
              (!ctx->set_writer || (cetrafs_le64(rec.write_open_nodes) & bit)))))
            return 1; /* already in the desired state -- nothing to do */
        rec.read_open_nodes = cetrafs_cpu_to_le64(want);
        if (ctx->reader_op == CETRAFS_READER_SET && ctx->set_writer)
            rec.write_open_nodes = cetrafs_cpu_to_le64(cetrafs_le64(rec.write_open_nodes) | bit);
        /* SET stamps this mount's incarnation -- over a leftover bit of an
         * earlier one too: the bit is this mount's open now. */
        rec.read_open_incarnation[slot] =
            cetrafs_cpu_to_le32(ctx->reader_op == CETRAFS_READER_SET ? ctx->my_incarnation : 0);
        cetrafs_inode_stamp_crc_ns(&rec);
        memcpy(image, &rec, CETRAFS_INODE_NS_BYTES);
        return 0;
    }

    if (ctx->promote) {
        u32 m = cetrafs_le32(rec.lock_mode);

        if (cetrafs_le32(rec.lock_owner_node) != ctx->my_node_id ||
            (m != CETRAFS_LOCK_RELOCATING && m != CETRAFS_LOCK_YIELD))
            return 1; /* not our move pin any more: nothing to turn */
        rec.lock_mode = cetrafs_cpu_to_le32(CETRAFS_LOCK_EXCLUSIVE);
        cetrafs_inode_stamp_crc_ns(&rec);
        memcpy(image, &rec, CETRAFS_INODE_NS_BYTES);
        return 0;
    }

    if (ctx->demote) {
        if (cetrafs_le32(rec.lock_owner_node) != ctx->my_node_id ||
            cetrafs_le32(rec.lock_mode) != CETRAFS_LOCK_EXCLUSIVE)
            return 1; /* not our writer's lock: nothing to turn */
        rec.lock_mode = cetrafs_cpu_to_le32(CETRAFS_LOCK_RELOCATING);
        cetrafs_inode_stamp_crc_ns(&rec);
        memcpy(image, &rec, CETRAFS_INODE_NS_BYTES);
        return 0;
    }

    if (ctx->yield_request) {
        u32 m = cetrafs_le32(rec.lock_mode);

        ctx->moved = false;
        if (cetrafs_le32(rec.lock_owner_node) != ctx->steal_from ||
            cetrafs_le32(rec.lock_owner_incarnation) != ctx->steal_incarnation ||
            (m != CETRAFS_LOCK_RELOCATING && m != CETRAFS_LOCK_YIELD)) {
            ctx->moved = true;
            return 1; /* not that relocation any more */
        }
        if (m == CETRAFS_LOCK_YIELD)
            return 1; /* already asked */
        rec.lock_mode = cetrafs_cpu_to_le32(CETRAFS_LOCK_YIELD);
        cetrafs_inode_stamp_crc_ns(&rec);
        memcpy(image, &rec, CETRAFS_INODE_NS_BYTES);
        return 0;
    }

    if (ctx->steal_release) {
        /* Clear a foreign lock to NONE (no new owner). Only lands if the
         * record still shows the exact stale owner we decided to displace,
         * so a live re-lock or a reclaim by someone else is left alone.
         * "Nothing to clear" returns 1, which the CAS wrapper folds into
         * 0; 'moved' records the one case the caller must hear about. */
        ctx->moved = false;
        if (!cetrafs_lock_mode_held(cetrafs_le32(rec.lock_mode)) ||
            cetrafs_le32(rec.lock_owner_node) != ctx->steal_from)
            return 1; /* not that owner any more -- nothing to clear */
        if (cetrafs_le32(rec.lock_owner_incarnation) != ctx->steal_incarnation) {
            ctx->moved = true; /* that node took it again since: a live lock (F10) */
            return 1;
        }
        rec.lock_owner_node = cetrafs_cpu_to_le32(CETRAFS_NODE_ID_NONE);
        rec.lock_owner_incarnation = cetrafs_cpu_to_le32(0);
        rec.lock_mode = cetrafs_cpu_to_le32(CETRAFS_LOCK_NONE);
        cetrafs_inode_stamp_crc_ns(&rec);
        memcpy(image, &rec, CETRAFS_INODE_NS_BYTES);
        return 0;
    }

    if (ctx->claim) {
        bool free_now = (cetrafs_le32(rec.lock_mode) == CETRAFS_LOCK_NONE);
        /* A steal takes the judged claim only: the stale owner's row AND
         * the incarnation that stamped it. A lock that node took again
         * after re-attaching carries a new incarnation and is a live
         * holder's (F10). */
        bool stealable = ctx->allow_steal && cetrafs_lock_mode_held(cetrafs_le32(rec.lock_mode)) &&
                         cetrafs_le32(rec.lock_owner_node) == ctx->steal_from &&
                         cetrafs_le32(rec.lock_owner_incarnation) == ctx->steal_incarnation;

        if (!free_now && !stealable)
            return -ETXTBSY; /* held by someone else, or taken since we looked */
        if (cetrafs_lock_rec_dead_to_us(&rec, ctx->my_node_id))
            return -ENOENT; /* deleted since our read: see the helper */
        if (ctx->refuse_readers && (cetrafs_le64(rec.read_open_nodes) & ~cetrafs_le64(rec.suspended_writer_nodes) &
                                    ~(1ULL << (ctx->my_node_id % CETRAFS_MAX_READER_NODES))))
            return -ETXTBSY; /* another node is reading it */

        rec.lock_owner_node = cetrafs_cpu_to_le32(ctx->my_node_id);
        rec.lock_owner_incarnation = cetrafs_cpu_to_le32(ctx->my_incarnation);
        rec.lock_mode = cetrafs_cpu_to_le32(ctx->relocating ? CETRAFS_LOCK_RELOCATING : CETRAFS_LOCK_EXCLUSIVE);
    } else {
        if (!cetrafs_lock_mode_held(cetrafs_le32(rec.lock_mode)) ||
            cetrafs_le32(rec.lock_owner_node) != ctx->my_node_id)
            return 1; /* not ours any more -- nothing to release, not an error */

        rec.lock_owner_node = cetrafs_cpu_to_le32(CETRAFS_NODE_ID_NONE);
        rec.lock_owner_incarnation = cetrafs_cpu_to_le32(0);
        rec.lock_mode = cetrafs_cpu_to_le32(CETRAFS_LOCK_NONE);
        /* v0x0005: the stat fields live in the FILE sector now and are
         * published by cetrafs_write_vfs_inode()'s own sector-1 CAS at
         * this same close boundary (see cetrafs_lock_release()); this
         * swap carries only the lock-clear. */
    }

    cetrafs_inode_stamp_crc_ns(&rec);
    memcpy(image, &rec, CETRAFS_INODE_NS_BYTES);
    return 0;
}

/* 'seed' is the caller's own freshly-read copy of this record, handed to
 * the CAS so it need not read the same block again -- see
 * cetrafs_cas_region_seeded(). NULL is always safe (and simply costs the
 * read). */
static int cetrafs_lock_cas(struct super_block *sb, u64 ino, struct cetrafs_lock_cas_ctx *ctx,
                            const cetrafs_inode_t *seed)
{
    /* Callers edit their copy to describe the decision they made (the
     * stale-lock reclaim clears the lock so the open sees it free)
     * without restamping it. Such a copy is not the device's image: it
     * can only miscompare, and the mutator would refuse its checksum and
     * log damage that is not there. Seed only an unedited copy;
     * cetrafs_cas_region_seeded_impl() falls back to a fresh read for
     * any other seed regardless. */
    if (seed && cetrafs_inode_crc_ns(seed) != (u32) cetrafs_le64(seed->ns_checksum))
        seed = NULL;
    ctx->my_incarnation = cetrafs_sb_incarnation(sb);
    return cetrafs_cas_record_seeded(sb, cetrafs_inode_lba(sb, ino), seed, seed ? CETRAFS_INODE_NS_BYTES : 0,
                                     cetrafs_lock_cas_mutate, ctx);
}

/* How long an open waits for a background relocation of the file to
 * step aside once asked. The mover looks between steps (128 blocks and
 * a commit), so this is many steps. 0: never ask, refuse at once. */
static unsigned int cetrafs_lock_yield_wait_ms = 10000;
module_param_named(lock_yield_wait_ms, cetrafs_lock_yield_wait_ms, uint, 0644);
MODULE_PARM_DESC(lock_yield_wait_ms,
                 "How long an open waits for a background defrag of the file to step aside (ms, 0 = refuse at once)");

atomic64_t cetrafs_lock_yield_asks = ATOMIC64_INIT(0);
/*
 * A live peer holds the file only to relocate it (RELOCATING or YIELD).
 * Ask for it back and wait, killably and bounded, until the lock is no
 * longer that relocation. 0: it is not -- the caller reads the record
 * again and decides afresh (it may be free, or a real writer's now);
 * -ETXTBSY: still relocating at the deadline, or the ask failed;
 * -EINTR, -ESTALE as their own.
 */
static int cetrafs_lock_wait_yield(struct inode *inode, const cetrafs_inode_t *raw, u32 my_node_id)
{
    struct super_block *sb = inode->i_sb;
    u32 owner = cetrafs_le32(raw->lock_owner_node);
    u32 inc = cetrafs_le32(raw->lock_owner_incarnation);
    struct cetrafs_lock_cas_ctx ctx = {
        .my_node_id = my_node_id,
        .generation = cetrafs_le64(raw->generation),
        .yield_request = true,
        .steal_from = owner,
        .steal_incarnation = inc,
    };
    unsigned long deadline;
    cetrafs_inode_t *now;
    int ret;

    unsigned int wait_ms = min_t(unsigned int, READ_ONCE(cetrafs_lock_yield_wait_ms), 600000);

    if (!wait_ms)
        return -ETXTBSY;
    ret = cetrafs_lock_cas(inode->i_sb, inode->i_ino, &ctx, raw);
    if (ret)
        return ret == -ESTALE || ret == -EINTR ? ret : -ETXTBSY;
    if (ctx.moved)
        return 0; /* not that relocation any more: decide again */
    atomic64_inc(&cetrafs_lock_yield_asks);

    now = kmalloc(sizeof(*now), GFP_NOFS);
    if (!now)
        return -ENOMEM;
    deadline = jiffies + msecs_to_jiffies(wait_ms);
    for (;;) {
        u32 m;

        if (schedule_timeout_killable(msecs_to_jiffies(50)) || fatal_signal_pending(current)) {
            ret = -EINTR;
            break;
        }
        cetrafs_invalidate_raw_inode(sb, inode->i_ino);
        ret = cetrafs_read_raw_inode(sb, inode->i_ino, now);
        if (ret)
            break;
        m = cetrafs_le32(now->lock_mode);
        if (cetrafs_le32(now->lock_owner_node) != owner || cetrafs_le32(now->lock_owner_incarnation) != inc ||
            (m != CETRAFS_LOCK_RELOCATING && m != CETRAFS_LOCK_YIELD)) {
            ret = 0;
            break;
        }
        /* The ask is a single swap, and the holder's own record
         * writes can land over it. Still RELOCATING: ask again. */
        if (m == CETRAFS_LOCK_RELOCATING) {
            struct cetrafs_lock_cas_ctx again = ctx;

            if (cetrafs_lock_cas(inode->i_sb, inode->i_ino, &again, NULL) == 0 && !again.moved)
                atomic64_inc(&cetrafs_lock_yield_asks);
        }
        if (time_after(jiffies, deadline)) {
            pr_warn_ratelimited("lock: ino=%llu node %u was asked to stop relocating it and still holds it after %u ms\n",
                                (unsigned long long) inode->i_ino, owner, wait_ms);
            ret = -ETXTBSY;
            break;
        }
    }
    kfree(now);
    return ret;
}

/* A peer's background-move pin: ask it back and wait -- defined with
 * cetrafs_lock_foreign_user_settled(), its other user, far below. */
static int cetrafs_lock_ask_mover(struct inode *inode, u32 my_node_id);

/* TEST ONLY: a local write-open under this node's own move pin leaves
 * it RELOCATING -- the control of tests/kernel/open_under_own_pin.sh. */
static bool cetrafs_lock_open_no_promote;
cetrafs_test_param(lock_open_no_promote, cetrafs_lock_open_no_promote, bool, 0644);
MODULE_PARM_DESC(lock_open_no_promote, "TEST ONLY: a write-open under our own move pin keeps it RELOCATING");

/* Clear the on-disk lock this node holds -- defined far below, next to
 * defrag_end which also uses it, but forward-declared here for the
 * explicit-lock close cleanup in cetrafs_lock_release(). */
static int cetrafs_lock_clear_on_disk(struct inode *inode);
/* Withdraw this node from read_open_nodes -- defined with the suspension
 * code below, used by the close path above it. */
static void cetrafs_lock_presence_put(struct inode *inode);
static int cetrafs_lock_writer_mark(struct inode *inode, bool set);
static int cetrafs_lock_suspend_mark(struct inode *inode, bool set);

/* TEST ONLY: fail the next presence withdraw, as a CAS the device
 * refused would (tests/kernel/presence_withdraw_retry.sh,
 * release_queue_full.sh). */
static unsigned int cetrafs_presence_withdraw_fail;
cetrafs_test_param(presence_withdraw_fail, cetrafs_presence_withdraw_fail, uint, 0644);
MODULE_PARM_DESC(presence_withdraw_fail, "TEST ONLY: fail the next N presence withdraws with -EIO");

/*
 * Withdraw this node's bit from the file's read_open_nodes. The caller
 * took read_opener_count to zero under lock_mutex.
 *
 * A failure leaves the bit set, and that is NOT self-healing: nobody
 * reclaims a live node's bit, so every peer reads this file as open
 * here -- write-open, unlink, rename-replace, truncate, punch, defrag
 * and the orphan scrub all refuse -- until this node opens and closes
 * it again. It used to be logged and left so. Now the heartbeat retries
 * it (cetrafs_lock_retry_presence()).
 */
static void cetrafs_lock_presence_withdraw(struct inode *inode)
{
    struct super_block *sb = inode->i_sb;
    cetrafs_inode_t raw;
    u32 my_node_id;
    int ret;

    ret = cetrafs_sb_get_node_id(sb, &my_node_id);
    if (!ret)
        ret = cetrafs_read_raw_inode(sb, inode->i_ino, &raw);
    if (!ret && READ_ONCE(cetrafs_presence_withdraw_fail)) {
        /* One failure per withdraw, exactly: a close and the heartbeat's
         * retry can both be here, and a plain decrement lost one of them
         * (release_queue_full.sh counts the knob). */
        unsigned int v = READ_ONCE(cetrafs_presence_withdraw_fail);

        while (v && cmpxchg(&cetrafs_presence_withdraw_fail, v, v - 1) != v)
            v = READ_ONCE(cetrafs_presence_withdraw_fail);
        if (v)
            ret = -EIO; /* test-only */
    }
    if (!ret) {
        struct cetrafs_lock_cas_ctx rctx = {
            .my_node_id = my_node_id,
            /* The in-core identity, not the record's: a record the number
             * was reused for is another file, and this node's bit on the
             * old one is not there to clear (audit L-F5). */
            .generation = cetrafs_inode_get_generation(inode),
            .reader_op = CETRAFS_READER_CLEAR,
        };

        ret = cetrafs_lock_cas(inode->i_sb, inode->i_ino, &rctx, &raw);
    }
    if (ret < 0 && ret != -ESTALE && !cetrafs_retry_hopeless(sb, inode->i_ino, ret, "a presence withdraw")) {
        pr_warn_ratelimited("ino=%llu could not withdraw this node from the opener set: %d -- retrying from the "
                            "heartbeat\n",
                            (unsigned long long) inode->i_ino, ret);
        cetrafs_sb_presence_defer(sb, inode->i_ino, cetrafs_inode_get_generation(inode));
    }
}


/*
 * ->open: called for every open() of a regular file, read-only opens
 * included -- a read-only open from another node must still be rejected
 * while the lock is held, by design. Only an open with FMODE_WRITE
 * ever claims the lock or counts toward lock_writer_count, and only a
 * write-open's claim ever writes the on-disk lock fields -- which is
 * exactly the part that needs cross-node mutual exclusion, below.
 *
 * Every open (read or write) counts toward lock_local_open_count, and
 * the first one after zero local openers refreshes this node's in-core
 * stat fields + page cache from the fresh 'raw' read below
 * (cetrafs_apply_raw_to_vfs_inode_sure()) when the record's file_seq was
 * stamped by another node -- a change stamp, not an mtime comparison,
 * which missed a peer's close within the same second (see the comment
 * at that call).
 */
/*
 * Test-only: make the reader-set publish CAS fail, so the path taken
 * when it does can actually be exercised. Without a knob it is only
 * reachable through CAS retry exhaustion or a device error, neither of
 * which a test can provoke -- and the bug it hid (an unbalanced counter
 * that permanently stopped this node from ever publishing again) is
 * invisible until long afterwards.
 */
static bool cetrafs_lock_fail_reader_publish;
cetrafs_test_param(lock_fail_reader_publish, cetrafs_lock_fail_reader_publish, bool, 0644);
MODULE_PARM_DESC(lock_fail_reader_publish, "test-only: force the reader-set publish to fail");

/*
 * Test-only: sleep between the last-writer close's two cross-node
 * steps -- clearing the on-disk lock and publishing the file sector
 * (size, blocks, extents) -- so a test can look at the device in the
 * gap. tests/kernel/close_publish_order.sh.
 */
static unsigned int cetrafs_release_step_gap_ms;
cetrafs_test_param(release_step_gap_ms, cetrafs_release_step_gap_ms, uint, 0644);
MODULE_PARM_DESC(release_step_gap_ms, "test-only: delay between the close's lock clear and state publish");

/* What the reader judge may do about a stale peer's bit.
 *  RECLAIM       -- fence the peer and clear its bit, inline (every
 *                   caller that is already entitled to write).
 *  DEFER         -- the data path's question: count the bit as a reader
 *                   and leave the fence and the clear to the heartbeat
 *                   (cetrafs_lock_retry_reader_reclaims()). A verdict fill
 *                   on an I/O path must never fence (audit M-11).
 *  RECLAIM_FILL  -- RECLAIM from inside a verdict fill: test-only, the
 *                   control that restores the fence on the data path. */
enum cetrafs_reader_mode {
    CETRAFS_READER_RECLAIM,
    CETRAFS_READER_DEFER,
    CETRAFS_READER_RECLAIM_FILL,
};

/* Defined below, next to the public wrapper it came from. 'ignore':
 * bits not to count (the caller's own exemption, e.g. suspended writers). */
static int cetrafs_foreign_reader_from_raw(struct super_block *sb,
                                           u64 ino,
                                           const cetrafs_inode_t *rawp,
                                           u32 my_node_id,
                                           u64 ignore,
                                           bool *out_exists);
static int cetrafs_foreign_reader_from_raw_mode(struct super_block *sb,
                                                u64 ino,
                                                const cetrafs_inode_t *rawp,
                                                u32 my_node_id,
                                                u64 ignore,
                                                bool *out_exists,
                                                enum cetrafs_reader_mode mode);


/*
 * Drop this file's clean cached pages after a peer changed what they
 * hold. invalidate_mapping_pages() skips a page something maps, so an
 * mmap reader kept the pre-change bytes for as long as it kept the
 * mapping (audit C-F7 / L-F7). invalidate_inode_pages2() unmaps first:
 * the next access faults and reads the device again. Dirty pages are
 * still left alone (our own unwritten data), so its -EBUSY is expected
 * and not an error here.
 */
static void cetrafs_drop_clean_cache(struct inode *inode)
{
    if (!inode->i_mapping)
        return;
    (void) invalidate_inode_pages2(inode->i_mapping);
}

/*
 * The heavy half of a reconcile, for a tree marked cold: re-read the
 * record and drop the cached tree and clean data pages it described.
 * Only where no buffer is locked and no folio held -- an open, or the
 * defrag pin. 'scratch' is caller storage, overwritten (a second
 * cetrafs_inode_t in the open path's frame broke the build on a kernel
 * with CONFIG_FRAME_WARN=1024).
 */
static void cetrafs_lock_reconcile_cold(struct inode *inode, cetrafs_inode_t *scratch)
{
    struct super_block *sb = inode->i_sb;
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    int g = cetrafs_tree_cold_begin(ci);

    /* Re-read: the tree we must stop believing in has to be walked from
     * the record as it stands NOW. */
    cetrafs_invalidate_raw_inode(sb, inode->i_ino);
    if (cetrafs_read_raw_inode(sb, inode->i_ino, scratch) == 0) {
        cetrafs_tree_invalidate_cached(inode, scratch);
        if (inode->i_mapping)
            cetrafs_drop_clean_cache(inode);
        /* Only a reconcile that dropped the tree settles it; an
         * unreadable record leaves the inode cold, reading fresh. */
        cetrafs_tree_cold_settle(ci, g);
        atomic64_inc(&cetrafs_file_cache_reconciles);
    }
}

/* TEST ONLY: the last writer's close flushes the free counts itself, as
 * before the heartbeat took them over -- the control of
 * tests/kernel/close_free_counts_on_beat.sh. */
static bool cetrafs_close_flushes_free_counts;
cetrafs_test_param(close_flushes_free_counts, cetrafs_close_flushes_free_counts, bool, 0644);
MODULE_PARM_DESC(close_flushes_free_counts, "TEST ONLY: a close flushes the BG/ZG free counts at once");

/* TEST ONLY, one-shot: pause the next open between its fresh read of the
 * record and the swaps that publish it -- where a peer's unlink can land
 * (tests/kernel/open_vs_evict.sh). Cleared by the pause it causes. */
static unsigned int cetrafs_lock_open_pause_ms;
cetrafs_test_param(lock_open_pause_ms, cetrafs_lock_open_pause_ms, uint, 0644);
MODULE_PARM_DESC(lock_open_pause_ms, "TEST ONLY: one-shot pause between an open's record read and its swaps");

static bool cetrafs_lock_ignore_readers;
cetrafs_test_param(lock_ignore_readers, cetrafs_lock_ignore_readers, bool, 0644);
MODULE_PARM_DESC(lock_ignore_readers, "TEST ONLY: drop the readers-exclude-a-writer half of the access rule");

/* TEST ONLY: hold an open (or the defrag pin) between its read of the
 * record and its claim CAS, so a peer's whole session can land in
 * between (tests/kernel/open_claim_stale_size.sh). */
static unsigned int cetrafs_lock_claim_gap_ms;
cetrafs_test_param(lock_claim_gap_ms, cetrafs_lock_claim_gap_ms, uint, 0644);
MODULE_PARM_DESC(lock_claim_gap_ms, "TEST ONLY: stall an open between its record read and its claim");

/* After a successful claim: the record as it is now, both sectors.
 * Generation is held to the one the claim was made against. */
static int cetrafs_lock_reread_claimed(struct inode *inode, cetrafs_inode_t *raw)
{
    cetrafs_inode_t now;
    int ret;

    cetrafs_invalidate_raw_inode(inode->i_sb, inode->i_ino);
    ret = cetrafs_read_raw_inode(inode->i_sb, inode->i_ino, &now);
    if (ret)
        return ret;
    if (now.generation != raw->generation)
        return -ESTALE;
    *raw = now;
    return 0;
}

/* TEST ONLY: the next write-open's open-boundary refresh fails with
 * -EBUSY, as a contended or locally-dirty refresh does
 * (tests/kernel/open_fail_gives_back_lock.sh). */
static bool cetrafs_open_refresh_fail_once;
cetrafs_test_param(open_refresh_fail_once, cetrafs_open_refresh_fail_once, bool, 0644);
MODULE_PARM_DESC(open_refresh_fail_once, "TEST ONLY: the next write-open's refresh fails with -EBUSY");

/* TEST ONLY: one open pauses between its checks and its presence swap,
 * so a peer's lock can land in between (tests/kernel/nofilelock_open_vs_flock.sh). */
static unsigned int cetrafs_open_presence_stall_ms;
cetrafs_test_param(open_presence_stall_ms, cetrafs_open_presence_stall_ms, uint, 0644);
MODULE_PARM_DESC(open_presence_stall_ms, "TEST ONLY: pause one open before its presence swap");

/* TEST ONLY: an open goes on past a silent, not-yet-stale peer with a
 * dirty journal, as before (tests/kernel/nofilelock_open_silent_peer.sh). */
static bool cetrafs_open_silent_peer_ok;
cetrafs_test_param(open_silent_peer_ok, cetrafs_open_silent_peer_ok, bool, 0644);
MODULE_PARM_DESC(open_silent_peer_ok, "TEST ONLY: a nofilelock open ignores a silent, not-yet-stale opener");

/* TEST ONLY: a nofilelock open does not replay a dead opener's journal
 * (before audit M-20) -- the control of
 * tests/kernel/nofilelock_open_replays_dead.sh. */
static bool cetrafs_open_replay_stale_off;
cetrafs_test_param(open_replay_stale_off, cetrafs_open_replay_stale_off, bool, 0644);
MODULE_PARM_DESC(open_replay_stale_off, "TEST ONLY: a nofilelock open does not replay a dead opener's journal");

/* TEST ONLY: a nofilelock open past a not-yet-stale opener with a dirty
 * journal always waits for that node's next beat, as before -- the
 * control of tests/kernel/nofilelock_open_peer_fast.sh. */
static bool cetrafs_open_journal_peek_off;
cetrafs_test_param(open_journal_peek_off, cetrafs_open_journal_peek_off, bool, 0644);
MODULE_PARM_DESC(open_journal_peek_off, "TEST ONLY: a nofilelock open waits for a dirty-journal opener's beat");

/* Opens let past such an opener by its journal, and opens that waited
 * for its beat instead (procfs open_peer_settled / open_peer_waits). */
atomic64_t cetrafs_open_peer_settled = ATOMIC64_INIT(0);
atomic64_t cetrafs_open_peer_waits = ATOMIC64_INIT(0);

/*
 * May a nofilelock open go past node n -- not stale, with a dirty
 * journal, and this file open -- without learning whether it is alive?
 * Yes when a replay of its journal would redo nothing now
 * (cetrafs_journal_node_redo_pending()): the hazard of opening past a
 * dead node is its unreplayed tree writes (M-20), and there are none.
 * Its node being alive or dead changes nothing then; only whether it
 * writes more, which a live node may do after any verdict.
 *
 * A live writer's entry is unlanded for one flush, so a pending answer
 * is asked again a few times over ~70 ms before the caller falls back
 * to watching for the node's next beat. A failed read answers no: the
 * wait then decides, as before.
 */
static bool cetrafs_lock_open_peer_settled(struct super_block *sb, u32 n)
{
    unsigned int tries;

    if (READ_ONCE(cetrafs_open_journal_peek_off))
        return false;
    for (tries = 0; tries < 4; tries++) {
        bool pending = true;

        if (tries)
            msleep(10U << (tries - 1));
        if (fatal_signal_pending(current))
            return false;
        if (cetrafs_journal_node_redo_pending(sb, n, &pending))
            return false;
        if (!pending)
            return true;
    }
    return false;
}

/* TEST ONLY: a nofilelock write-open publishes no write_open_nodes bit,
 * as before audit F-37 -- the control of
 * tests/kernel/journal_replay_writers_only.sh. */
static bool cetrafs_open_writer_bit_off;
cetrafs_test_param(open_writer_bit_off, cetrafs_open_writer_bit_off, bool, 0644);
MODULE_PARM_DESC(open_writer_bit_off, "TEST ONLY: a nofilelock write-open publishes no write_open_nodes bit");

static bool cetrafs_lock_open_slow_held;
cetrafs_test_param(lock_open_slow_held, cetrafs_lock_open_slow_held, bool, 0644);
MODULE_PARM_DESC(lock_open_slow_held, "TEST ONLY: an open keeps lock_mutex across fence, replay and waits, as before");

/*
 * The slow parts of an open -- a dead holder's fence and journal replay,
 * the watch on a silent opener, the wait for a mover to step aside --
 * run with lock_mutex DROPPED, and the open decides again from a fresh
 * read once it has it back. Held across them, every local close() of
 * the file queued behind it uninterruptibly: release cannot fail, so it
 * takes the mutex plainly, for as long as a replay runs (audit
 * M-27, BM-38). Nothing this open counts or claims happens
 * before those points, so there is nothing to undo.
 */
static void cetrafs_lock_open_drop(struct cetrafs_inode_info *ci)
{
    if (!READ_ONCE(cetrafs_lock_open_slow_held))
        mutex_unlock(&ci->lock_mutex);
}

/* 0 with the mutex held again, or -EINTR without it. */
static int cetrafs_lock_open_retake(struct cetrafs_inode_info *ci, bool dropped)
{
    return dropped ? mutex_lock_killable(&ci->lock_mutex) : 0;
}

/* TEST ONLY: a first local open does not stop this node's defrag pass on
 * the file -- the negative control of tests/kernel/open_stops_defrag.sh. */
static bool cetrafs_open_defrag_wait_off;
cetrafs_test_param(open_defrag_wait_off, cetrafs_open_defrag_wait_off, bool, 0644);
MODULE_PARM_DESC(open_defrag_wait_off, "TEST ONLY: a first local open does not stop a defrag pass on the file");

/* TEST ONLY: the open looks for a pass only before taking lock_mutex, as
 * before 2026-11-19 (tests/kernel/open_stops_defrag.sh, case 2). */
/* TEST ONLY: stall an open between its look for a defrag pin and taking
 * lock_mutex, where a pass can pin (open_stops_defrag.sh, case 2). */
static unsigned int cetrafs_open_premutex_stall_ms;
cetrafs_test_param(open_premutex_stall_ms, cetrafs_open_premutex_stall_ms, uint, 0644);
MODULE_PARM_DESC(open_premutex_stall_ms, "TEST ONLY: stall an open before it takes lock_mutex");

static bool cetrafs_open_defrag_recheck_off;
cetrafs_test_param(open_defrag_recheck_off, cetrafs_open_defrag_recheck_off, bool, 0644);
MODULE_PARM_DESC(open_defrag_recheck_off, "TEST ONLY: an open does not look for a defrag pin again under lock_mutex");

/*
 * Ask this node's defrag pass on the file to stop at its next step
 * boundary, wait for its pin to go, and take lock_mutex. A boundary that
 * must decide now -- a suspend's handoff, an open's refresh -- must not
 * fail because a background optimisation happens to be running (class
 * 43: a transient state reported as a final answer). Bounded (10 s) and
 * killable; lock_mutex is not held while waiting, as defrag_end takes
 * it. 'held': the caller holds lock_mutex now (dropped here, retaken).
 *
 * The request stays raised until lock_mutex is ours again, and
 * defrag_begin refuses under lock_mutex while one is raised: no pass can
 * pin between the wait and the caller's decision. 0: lock_mutex held.
 * -EINTR / -EBUSY: not held.
 */
static int cetrafs_lock_defrag_stop_relock(struct inode *inode, bool held, const char *who)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    unsigned long deadline = jiffies + 10 * HZ;

    atomic_inc(&ci->defrag_stop_asks);
    if (held)
        mutex_unlock(&ci->lock_mutex);
    while (READ_ONCE(ci->defrag_pinned)) {
        if (schedule_timeout_killable(msecs_to_jiffies(20)) || fatal_signal_pending(current)) {
            atomic_dec(&ci->defrag_stop_asks);
            return -EINTR;
        }
        if (time_after(jiffies, deadline)) {
            atomic_dec(&ci->defrag_stop_asks);
            pr_warn_ratelimited("lock: ino=%llu %s: the defrag pass did not stop within 10 s\n",
                                (unsigned long long) inode->i_ino, who);
            return -EBUSY;
        }
    }
    if (mutex_lock_killable(&ci->lock_mutex)) {
        atomic_dec(&ci->defrag_stop_asks);
        return -EINTR;
    }
    atomic_dec(&ci->defrag_stop_asks);
    return 0;
}

/*
 * Did a peer last stamp this record's file sector? The question every
 * boundary that takes a file over asks before applying the record -- an
 * open, a read-open's re-apply, a lock resume, a flock claim, the
 * defrag pin. Our own stamp means no peer has published the sector
 * since we did, so the in-core state is kept (and the apply refuses
 * unpublished local state anyway); a peer's is applied, which also drops the page cache and marks the tree cold
 * when the stamp is not the cached one (__cetrafs_apply_raw_to_vfs_inode()).
 * What the resume and flock boundaries do after it -- forget the noted
 * stamp, drop the tree, drop clean pages, whoever stamped -- is their
 * handoff's own reconcile, deliberately on top (N-238).
 */
static bool cetrafs_lock_seq_is_peers(struct inode *inode, const cetrafs_inode_t *raw, u32 my_node_id)
{
    return CETRAFS_FILE_SEQ_NODE(cetrafs_inode_seq_unwrap(inode, cetrafs_le64(raw->file_seq))) !=
           (u32) (my_node_id & 0xFFFFu);
}

int cetrafs_lock_open(struct inode *inode, struct file *file)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    struct super_block *sb = inode->i_sb;
    bool want_write = (file->f_mode & FMODE_WRITE) != 0;
    /* nofilelock mount: claim no exclusive lock and refuse no open. The
     * open-boundary stat refresh, the local open counts and the read
     * presence set below all still run -- only the EXCLUSIVE claim/check
     * is skipped. */
    bool lock_on = cetrafs_sb_file_lock_enabled(sb);
    cetrafs_inode_t raw;
    u32 my_node_id;
    bool reclaim_from_stale = false;
    /* Dead openers this open already replayed. A replay that kept an
     * entry for another file leaves the area dirty and returns 0
     * (cetrafs_journal_replay_node_scoped()); the reread must not take
     * that node round again. */
    u64 replayed_nodes = 0;
    /* Openers this open let go past with the mutex dropped
     * (cetrafs_lock_open_drop()): watched and found beating, or with
     * nothing in their journal a replay would redo. */
    u64 beating_nodes = 0;
    bool dropped;
    bool claimed = false; /* this open took the exclusive lock */
    u32 stale_owner = CETRAFS_NODE_ID_NONE;
    u32 stale_incarnation = 0; /* the incarnation behind the judged stale lock */
    unsigned int yield_rounds = 0; /* relocations this open asked to step aside */
    bool stop_pass;
    int ret;

    ret = cetrafs_sb_get_node_id(sb, &my_node_id);
    if (ret)
        return ret;

    if (want_write && cetrafs_sb_is_fenced(sb))
        return -EIO; /* self-fenced: no new write claims */

    /* Killable: another open of this file may hold it through a stale
     * holder's fence and journal replay -- device I/O of unbounded
     * length. Nothing is changed before this point.
     *
     * The first local open refreshes the file from a peer's record
     * under the inode's locks, and a defrag pass holds those across
     * each step: the refresh's bounded retries ran out behind one and
     * the open failed EBUSY -- a takeover's verify, in a two-node run,
     * right after the takeover's own close handed the file to the
     * janitor. A pass on a file with no local opener is this node's own
     * background work: stop it first (TEST ONLY open_defrag_wait_off:
     * as before). An explicit defrag holds the file open, so it is
     * never this case. */
    stop_pass = atomic_read(&ci->lock_local_open_count) == 0 && READ_ONCE(ci->defrag_pinned) &&
                !READ_ONCE(cetrafs_open_defrag_wait_off);
    if (cetrafs_open_premutex_stall_ms)
        msleep(cetrafs_open_premutex_stall_ms); /* TEST ONLY; see the parameter */
    if (stop_pass)
        ret = cetrafs_lock_defrag_stop_relock(inode, false, "open");
    else
        ret = mutex_lock_killable(&ci->lock_mutex);
    if (ret)
        return ret;
    /* Asked again under lock_mutex: a pass pins under it, so one could
     * pin between the unlocked look above and the mutex, and this open
     * went on without asking it to stop -- its refresh then lost every
     * trylock to the pass's steps and failed EBUSY (two-node
     * direct-write, 2026-11-19; TEST ONLY open_defrag_recheck_off: as
     * before). Under the mutex the answer holds: defrag_begin needs it. */
    if (atomic_read(&ci->lock_local_open_count) == 0 && READ_ONCE(ci->defrag_pinned) &&
        !READ_ONCE(cetrafs_open_defrag_wait_off) && !READ_ONCE(cetrafs_open_defrag_recheck_off)) {
        ret = cetrafs_lock_defrag_stop_relock(inode, true, "open");
        if (ret)
            return ret;
    }

    /* The claim below is a single atomic compare-and-swap, which
     * supplies its own atomicity against every other node; on hardware
     * without CAW, cetrafs_cas_record() takes the node-local cas_mutex. */

    /* The one read in this function that must see a peer's current
     * claim, not whatever this node happened to cache earlier (e.g. a
     * prior read-only open of this same file) -- see
     * cetrafs_invalidate_raw_inode()'s own comment. */
reread:
    cetrafs_invalidate_raw_inode(sb, inode->i_ino);

    ret = cetrafs_read_raw_inode(sb, inode->i_ino, &raw);
    if (!ret && want_write && cetrafs_lock_claim_gap_ms) {
        pr_info("lock: ino=%llu open stalled %u ms between its read and its claim (test)\n",
                (unsigned long long) inode->i_ino, cetrafs_lock_claim_gap_ms);
        msleep(cetrafs_lock_claim_gap_ms); /* test-only; see the parameter */
    }
    if (ret)
        goto out_pr_unlock;

    /* Is this record still the file this inode is? Decided HERE, before
     * anything below acts on the record's lock. The claim CAS is keyed on
     * raw.generation -- the reused number's, not ours -- so it lands on a
     * different file's record; the refresh further down then refused the
     * open with -ESTALE and left that claim on the device, owned by a
     * live node with no fd on it (tests/kernel/open_claim_estale.sh).
     * cetrafs_lock_defrag_begin() makes the same check for the same
     * reason. */
    if (cetrafs_le64(raw.generation) != cetrafs_inode_get_generation(inode)) {
        ret = -ESTALE;
        goto out_pr_unlock;
    }

    {
        unsigned int pause = cetrafs_test_take(cetrafs_lock_open_pause_ms);

        if (pause)
            msleep(pause); /* test-only: see the parameter */
    }

    /*
     * nofilelock: a DEAD node that had this file open is replayed before
     * the open goes on. Under the default lock its exclusive claim sends
     * an open through the stale-holder branch below, which fences and
     * replays it; under nofilelock it holds no claim, only its presence
     * bit, so the file was opened past its unreplayed journal. HA
     * restarting the VM elsewhere then ran it without the dead node's
     * last committed tree writes, and the heartbeat's replay a stale
     * window later raced the new writer on the same leaf -- a blind
     * redo of the dead node's older image over the live one (audit
     * M-20). Fenced first, and only when its area is dirty,
     * as the heartbeat's sweep does. A replay that cannot finish refuses
     * the open: running past it is the hazard.
     */
    if (!lock_on && !sb_rdonly(sb) && !READ_ONCE(cetrafs_open_replay_stale_off)) {
        u64 others = (cetrafs_le64(raw.read_open_nodes) | cetrafs_le64(raw.suspended_writer_nodes)) &
                     ~(1ULL << (my_node_id % CETRAFS_MAX_READER_NODES));

        while (others) {
            u32 n = (u32) __ffs64(others);
            bool stale = false, dirty = false, beating = false;

            others &= ~(1ULL << n);
            /* Replayed by this open already -- unless the row came back
             * since its fence and is another incarnation now, whose
             * journal is new. */
            if ((replayed_nodes & (1ULL << n)) && !cetrafs_node_reattached_since_fence(sb, n))
                continue;
            replayed_nodes &= ~(1ULL << n);
            /* A read that fails decides nothing, and going on is the
             * hazard: refused, not skipped (M-20 status, point 3). */
            ret = cetrafs_journal_node_is_dirty(sb, n, &dirty);
            if (!ret && dirty)
                ret = cetrafs_node_is_stale(sb, n, &stale);
            if (ret) {
                pr_err("lock: ino=%llu: could not judge node %u, which has this file open (%d) -- refusing "
                       "the open\n",
                       (unsigned long long) inode->i_ino, n, ret);
                goto out_pr_unlock;
            }
            if (!dirty)
                continue;
            /*
             * Not stale yet: beating -- a live opener, the source of a
             * live migration, whose journal is its own to flush -- or
             * silent: dead, most likely, and HA restarting the VM here
             * inside the stale window. Opened then, the file ran past
             * the dead node's unreplayed tree writes and the heartbeat's
             * redo a window later landed on top of this node's (M-20
             * status, point 1). Refused until the node is stale, when
             * this same open replays it first -- the wait a default
             * mount's ETXTBSY already imposes there (M-48).
             */
            if (!stale && !READ_ONCE(cetrafs_open_silent_peer_ok)) {
                if (beating_nodes & (1ULL << n))
                    continue;
                dropped = !READ_ONCE(cetrafs_lock_open_slow_held);
                cetrafs_lock_open_drop(ci);
                /* Nothing in its journal a replay would redo: nothing
                 * to run past, alive or dead -- no wait for its next
                 * beat (cetrafs_lock_open_peer_settled()). */
                if (cetrafs_lock_open_peer_settled(sb, n)) {
                    atomic64_inc(&cetrafs_open_peer_settled);
                    ret = cetrafs_lock_open_retake(ci, dropped);
                    if (ret)
                        return ret;
                    beating_nodes |= 1ULL << n;
                    goto reread;
                }
                atomic64_inc(&cetrafs_open_peer_waits);
                ret = cetrafs_node_peer_beating(sb, n, &beating);
                if (!ret && !beating) {
                    pr_warn_ratelimited("lock: ino=%llu: node %u had this file open, has stopped beating and is "
                                        "not stale yet -- its journal must be replayed first: open refused, "
                                        "retry\n",
                                        (unsigned long long) inode->i_ino, n);
                    ret = -EAGAIN;
                }
                if (ret) {
                    if (!dropped)
                        goto out_pr_unlock;
                    return ret;
                }
                ret = cetrafs_lock_open_retake(ci, dropped);
                if (ret)
                    return ret;
                beating_nodes |= 1ULL << n;
                goto reread;
            }
            if (!stale)
                continue;
            dropped = !READ_ONCE(cetrafs_lock_open_slow_held);
            cetrafs_lock_open_drop(ci);
            ret = cetrafs_node_fence_peer(sb, n, "an open of a file it had open (nofilelock)");
            /* The FENCE's -EBUSY: it came back, a live opener with
             * nothing to replay -- judged again below. The replay's own
             * -EBUSY (an entry kept for this file) refuses, as any
             * other replay failure. */
            if (ret == -EBUSY)
                ret = 1;
            else if (!ret)
                ret = cetrafs_journal_replay_node_scoped(sb, n, /*wait_for_claim=*/true, inode->i_ino);
            if (ret < 0) {
                pr_err("lock: ino=%llu: dead node %u had this file open and its journal could not be replayed "
                       "(%d) -- refusing the open\n",
                       (unsigned long long) inode->i_ino, n, ret);
                if (!dropped)
                    goto out_pr_unlock;
                return ret;
            }
            if (!ret)
                pr_warn("lock: ino=%llu: replayed dead node %u's journal before opening a file it had open\n",
                        (unsigned long long) inode->i_ino, n);
            ret = cetrafs_lock_open_retake(ci, dropped);
            if (ret)
                return ret;
            replayed_nodes |= 1ULL << n;
            goto reread; /* the replay may have rewritten this record */
        }
    }

    /* Enforcement honors a lock that is actually PRESENT on disk, in BOTH
     * mount modes -- this is not gated on lock_on. The default mount AND a
     * nofilelock mount both refuse an open while a live peer holds the
     * EXCLUSIVE lock. What nofilelock turns off is only the AUTOMATIC claim
     * on write-open (below, which stays gated on lock_on): under nofilelock
     * no lock is ever present unless userspace set one via flock(LOCK_EX),
     * so ordinary migration flows are unaffected and only an explicit lock
     * blocks a peer -- which is exactly its purpose. (dir.c's unlink/rename
     * already enforce a present lock in both modes; this aligns open() with
     * them.) */
    if (cetrafs_lock_mode_held(cetrafs_le32(raw.lock_mode)) && cetrafs_le32(raw.lock_owner_node) != my_node_id) {
        bool stale = false;

        /* an earlier phase: a foreign claim left behind by a node whose
         * heartbeat has gone stale is reclaimable rather than a
         * permanent -ETXTBSY -- see node.c's cetrafs_node_is_stale()
         * for what "stale" means and its caveats. Only mutate the local
         * copy here; the lock is written back only if this open goes on
         * to actually claim it below (a mere read-open just gets to
         * proceed, same as if it found the file genuinely unlocked). */
        ret = cetrafs_node_is_stale(sb, cetrafs_le32(raw.lock_owner_node), &stale);
        if (ret)
            goto out_pr_unlock;

        if (!stale) {
            u32 m = cetrafs_le32(raw.lock_mode);

            /* Held only to relocate an idle file: ask for it back and
             * decide again once it is no longer that (bounded: the
             * janitor does not re-pin a file a peer asked for, and only
             * the janitor pins RELOCATING -- defrag.cetra moves under its
             * own writer's EXCLUSIVE). A real writer is refused at once. */
            if ((m == CETRAFS_LOCK_RELOCATING || m == CETRAFS_LOCK_YIELD) && yield_rounds++ < 3) {
                dropped = !READ_ONCE(cetrafs_lock_open_slow_held);
                cetrafs_lock_open_drop(ci);
                ret = cetrafs_lock_wait_yield(inode, &raw, my_node_id);
                if (!ret)
                    ret = cetrafs_lock_open_retake(ci, dropped);
                else if (!dropped)
                    goto out_pr_unlock;
                if (ret)
                    return ret;
                goto reread;
            }
            ret = -ETXTBSY;
            goto out_pr_unlock;
        }

        /* Before granting access past a dead holder's lock, replay its
         * per-node journal: if it crashed mid-operation on
         * this very file (e.g. mid-write of an extent-leaf block its
         * exclusive lock protected), that must be repaired before anyone
         * reads or builds on those blocks. One-shot (the dead node's
         * flag goes clean on the first successful replay). */
        /* Nothing is held here (the claim is a CAS), so the
         * fence and replay below take their own claim -- which is also
         * what serializes concurrent replayers of the same dead node. */
        /* ...unless this is a read-only mount, where both halves of
         * that are writes an observer must not make: fencing CASes the
         * peer's registry row, and replay writes into its data region.
         * So we do neither and let the read through -- what it sees may
         * be the dead node's unrepaired metadata, which is why it is
         * logged. A node that can write will repair it when it reclaims
         * the lock or the Zone Group. */
        if (sb_rdonly(sb)) {
            pr_warn(
                "lock: ino=%llu read-only mount: reading past node %u's stale lock "
                "WITHOUT replaying its journal -- its metadata may be unrepaired\n",
                (unsigned long long) inode->i_ino, cetrafs_le32(raw.lock_owner_node));
        } else if (!(replayed_nodes & (1ULL << (cetrafs_le32(raw.lock_owner_node) % CETRAFS_MAX_READER_NODES))) ||
                   cetrafs_node_reattached_since_fence(sb, cetrafs_le32(raw.lock_owner_node))) {
            u32 owner = cetrafs_le32(raw.lock_owner_node);

            dropped = !READ_ONCE(cetrafs_lock_open_slow_held);
            cetrafs_lock_open_drop(ci);
            ret = cetrafs_node_fence_peer(sb, owner, "a file lock");
            if (ret == -EBUSY)
                ret = -ETXTBSY; /* its owner came back: a live holder (cetrafs_node_fence_mutate()) */
            else if (!ret)
                ret = cetrafs_journal_replay_node_scoped(sb, owner, /*wait_for_claim=*/true, inode->i_ino);
            if (ret) {
                if (ret != -ETXTBSY)
                    pr_err("lock: ino=%llu could not fence and replay stale node %u (%d), refusing open\n",
                           (unsigned long long) inode->i_ino, owner, ret);
                if (!dropped)
                    goto out_pr_unlock;
                return ret;
            }
            ret = cetrafs_lock_open_retake(ci, dropped);
            if (ret)
                return ret;
            /* Fenced and replayed: judged again from a fresh read, the
             * claim taken only if it is still that holder's. */
            replayed_nodes |= 1ULL << (owner % CETRAFS_MAX_READER_NODES);
            goto reread;
        }

        pr_warn("lock: ino=%llu reclaiming a stale lock from node %u\n", (unsigned long long) inode->i_ino,
                cetrafs_le32(raw.lock_owner_node));
        /* Record the verdict for the CAS below: the swap must be told
         * exactly whose claim it may displace. The local copy is edited
         * so this open sees the lock as free. A read-only open never
         * reaches that CAS, so it writes no lock state. The fence and
         * replay above are another matter: on a read-write mount they
         * persist for ANY open, read-only or not, since they repair the
         * dead node's state. */
        reclaim_from_stale = true;
        stale_owner = cetrafs_le32(raw.lock_owner_node);
        stale_incarnation = cetrafs_le32(raw.lock_owner_incarnation);
        raw.lock_mode = cetrafs_cpu_to_le32(CETRAFS_LOCK_NONE);
        raw.lock_owner_node = cetrafs_cpu_to_le32(CETRAFS_NODE_ID_NONE);
    }

    /* A SUSPENDED inode must not be silently re-locked by the next local
     * write-open: the window belongs to whoever asked for it, and an
     * unrelated opener closing it would strand the peer mid-handoff. The
     * window is taken back explicitly, by flock(LOCK_EX). */
    /* One writer and NOBODY else (docs/internal/BASICS.md): a peer
     * reading the file keeps a writer out, as a writer keeps a reader
     * out above. The read also clears the bits of readers that have
     * died, so the claim sees only live ones; one that opens between
     * here and the swap is caught inside it (refuse_readers). A
     * suspended writer -- the source of a handoff -- is not a reader. */
    if (lock_on && want_write && !ci->lock_suspended && !cetrafs_lock_ignore_readers &&
        (cetrafs_le32(raw.lock_mode) == CETRAFS_LOCK_NONE || reclaim_from_stale)) {
        bool reader = false;

        ret = cetrafs_foreign_reader_from_raw(sb, inode->i_ino, &raw, my_node_id,
                                              cetrafs_le64(raw.suspended_writer_nodes), &reader);
        if (ret)
            goto out_pr_unlock;
        if (reader) {
            ret = -ETXTBSY;
            goto out_pr_unlock;
        }
    }
    /* And a READ-open while a writer is handing the file over: that
     * writer is still writing, so it is the "writer" of the rule. Only
     * the suspended bits are asked about here; a dead one's are cleared. */
    if (!want_write && !cetrafs_lock_ignore_readers &&
        (cetrafs_le64(raw.suspended_writer_nodes) & ~(1ULL << (my_node_id % CETRAFS_MAX_READER_NODES)))) {
        bool writer = false;

        ret = cetrafs_foreign_reader_from_raw(sb, inode->i_ino, &raw, my_node_id,
                                              ~cetrafs_le64(raw.suspended_writer_nodes), &writer);
        if (ret)
            goto out_pr_unlock;
        if (writer) {
            ret = -ETXTBSY;
            goto out_pr_unlock;
        }
    }
    if (lock_on && want_write && !ci->lock_suspended && (cetrafs_le32(raw.lock_mode) == CETRAFS_LOCK_NONE || reclaim_from_stale)) {
        /* One atomic compare-and-swap carries the whole claim: no
         * write-then-verify-readback, because the swap can only
         * land on the exact record the decision above was made against.
         * A steal is permitted only from the specific stale owner whose
         * liveness was just checked. */
        struct cetrafs_lock_cas_ctx ctx = {
            .my_node_id = my_node_id,
            .generation = cetrafs_le64(raw.generation),
            .claim = true,
            .allow_steal = reclaim_from_stale,
            .steal_from = stale_owner,
            .steal_incarnation = stale_incarnation,
            .refuse_readers = !cetrafs_lock_ignore_readers,
        };

        if (reclaim_from_stale)
            cetrafs_node_test_stall_before_swap();
        ret = cetrafs_lock_cas(inode->i_sb, inode->i_ino, &ctx, &raw);
        if (ret) {
            if (ret == -ETXTBSY)
                pr_warn("lock: ino=%llu lost the race claiming the write lock\n", (unsigned long long) inode->i_ino);
            goto out_pr_unlock;
        }
        claimed = true;
        /* The claim compared sector 0 only, so the FILE sector in `raw`
         * is still the one read before it -- and a peer's whole session
         * (claim, write, publish, release) fits in between, ending with
         * sector 0 back as we read it. The refresh below would then set
         * a stale size and tree (audit L28). We hold the lock now: one
         * read from here is the file as it is. */
        ret = cetrafs_lock_reread_claimed(inode, &raw);
        if (ret)
            goto out_give_back;
    } else if (lock_on && want_write && !ci->lock_suspended && cetrafs_le32(raw.lock_owner_node) == my_node_id &&
               (cetrafs_le32(raw.lock_mode) == CETRAFS_LOCK_RELOCATING ||
                cetrafs_le32(raw.lock_mode) == CETRAFS_LOCK_YIELD) &&
               !READ_ONCE(cetrafs_lock_open_no_promote)) {
        /* Our own background move holds the file, and a writer is
         * opening it here. The lock stays ours either way; what changes
         * is what it SAYS. Left RELOCATING, a peer's open asks the move
         * back and waits out lock_yield_wait_ms for a mover that, with a
         * local writer present, reads its record cached and never sees
         * the ask -- then is refused anyway, after 10 s and a warning
         * blaming the move. EXCLUSIVE says a writer is here and refuses
         * the peer at once. The last writer's close demotes it again if
         * the move is still running. A failed swap only keeps the old
         * label. */
        struct cetrafs_lock_cas_ctx pctx = {
            .my_node_id = my_node_id,
            .generation = cetrafs_le64(raw.generation),
            .promote = true,
        };
        int pret = cetrafs_lock_cas(inode->i_sb, inode->i_ino, &pctx, &raw);

        if (pret)
            pr_warn_ratelimited("lock: ino=%llu could not mark the move pin as a writer's lock (%d)\n",
                                (unsigned long long) inode->i_ino, pret);
    }

    /* nofilelock: we honor a present lock (above) but never auto-claim one,
     * so a stale foreign lock we just decided to bypass would otherwise
     * linger on disk forever, every future open re-paying the staleness
     * check (a Node Registry read) to step past it. Clear it to NONE --
     * steal-to-NONE, not steal-to-self, since nofilelock must not claim.
     * Best-effort and never on a read-only mount (an observer writes
     * nothing; the stale branch above already skipped fence+replay there). */
    if (!lock_on && reclaim_from_stale && !sb_rdonly(sb)) {
        struct cetrafs_lock_cas_ctx cctx = {
            .my_node_id = my_node_id,
            .generation = cetrafs_le64(raw.generation),
            .steal_release = true,
            .steal_from = stale_owner,
            .steal_incarnation = stale_incarnation,
        };
        int cret;

        cetrafs_node_test_stall_before_swap(); /* the same staging point as the claim's */
        cret = cetrafs_lock_cas(inode->i_sb, inode->i_ino, &cctx, &raw);

        if (cret < 0)
            pr_warn_ratelimited("lock: ino=%llu could not clear stale foreign lock from node %u: %d\n",
                                (unsigned long long) inode->i_ino, stale_owner, cret);
        else if (cret == 0 && cctx.moved) {
            ret = -ETXTBSY; /* its node took it again since: an explicit lock of a live node */
            goto out_pr_unlock;
        }
    }

    /*
     * #3: "first local open" alone is not
     * proof this node has no unflushed state to lose. close() does not
     * force synchronous inode-metadata writeback -- write_inode() (and
     * so the on-disk size/mtime/nlink fields) only catches up later, via
     * ordinary lazy writeback or an explicit sync -- so a close followed
     * immediately by a local reopen hits local_open_count==0 while the
     * raw record this function just read is still the pre-write
     * snapshot. Unconditionally refreshing from it clobbered this node's
     * own correct, newer in-core i_size/page-cache content with that
     * stale on-disk zero, found via the simplest possible repro (write a
     * file, close it, cat it back, same mount, same process group: read
     * back empty, size 0) -- not a cross-node race at all, just this
     * node racing its own writeback.
     *
     * The question that actually decides it is WHOSE publish this record
     * is carrying: a peer's (take it) or our own pre-writeback one (keep
     * the in-core state). file_seq answers exactly that -- it names the
     * node that last stamped the file sector, and it is stamped on every
     * such publish including create, so it is never absent.
     *
     * This used to ask raw.mtime > our cached mtime instead. That gets
     * the local case right for the same reason, but it is wrong across
     * nodes: mtime has ONE-SECOND granularity, so a peer that wrote and
     * closed within the same second as our last known mtime is not
     * "strictly newer" and the refresh is skipped -- we open holding a
     * stale i_size and read the peer's data beyond it as a hole. The
     * identical mistake in the lock-resume path survived a two-node run
     * on slow hardware and failed the moment it met a faster three-node
     * one; this is the same bug in the path that predates it, and it is
     * reachable in BOTH mount modes.
     */
    if (atomic_read(&ci->lock_local_open_count) == 0 &&
        cetrafs_lock_seq_is_peers(inode, &raw, my_node_id)) {
        /* -EUCLEAN means the record changed type without changing
         * generation: corruption worth logging, but not worth failing a
         * read on -- the right outcome is simply not to apply it.
         *
         * -ESTALE is different, and it is why this is not just a log
         * line: the record describes a file the namespace no longer has
         * (deleted, or its number reused for another file). This read is
         * strictly fresher than the one d_revalidate made a moment ago,
         * so it can see a peer's unlink that the revalidate missed --
         * and proceeding would open a dead file's extents, which the
         * allocator may already have given to somebody else. Fail the
         * open; the next lookup resolves it correctly or reports it
         * gone. */
        int rret = cetrafs_apply_raw_to_vfs_inode_sure(inode, &raw);

        if (rret)
            pr_warn_ratelimited("ino=%llu open-boundary refresh refused: %d\n", (unsigned long long) inode->i_ino,
                                rret);
        /* A peer's record this open could not apply -- a contended lock
         * past the retries, or local state the device lacks -- is not a
         * view to open on: the open would trust a cache the record says
         * is stale. Fail it, and give back a lock this open took
         * (out_give_back) -- or a retry finds it held by us. -EUCLEAN
         * (a type change) stays logged-and-ignored, as before. */
        if (rret == -ESTALE || rret == -EBUSY || rret == -EINTR) {
            ret = rret;
            goto out_give_back;
        }
    }
    if (want_write && READ_ONCE(cetrafs_open_refresh_fail_once) && cetrafs_test_take(cetrafs_open_refresh_fail_once)) {
        pr_warn("ino=%llu open-boundary refresh refused: -16 (test injection)\n", (unsigned long long) inode->i_ino);
        ret = -EBUSY;
        goto out_give_back;
    }
    atomic_inc(&ci->lock_local_open_count);

    if (want_write)
        atomic_inc(&ci->lock_writer_count);

    /*
     * Publish this node into the file's open-presence set (read_open_nodes),
     * on the first local opener (0->1), one CAW. Read-opens ALWAYS publish,
     * so a peer about to unlink the file sees that destroying its blocks
     * would pull them from under a live reader. Write-opens publish too, but
     * ONLY under nofilelock: there is no exclusive lock there to mark this
     * node as a holder, so presence is the sole cross-node signal that the
     * file is open here -- and a peer reads it (cetrafs_lock_held_for_write_
     * locally) to know a migration handoff is in progress and switch its
     * metadata reads to fresh. Under the default lock a writer is already
     * marked by the exclusive lock, so it does not publish. The bit tracks
     * ANY opener, driven by read_opener_count, which a write-open bumps too
     * in the nofilelock case. A failure here FAILS the open -- see below.
     */
    if (!(want_write && lock_on) && atomic_inc_return(&ci->read_opener_count) == 1) {
        struct cetrafs_lock_cas_ctx rctx = {
            .my_node_id = my_node_id,
            .generation = cetrafs_le64(raw.generation),
            .reader_op = CETRAFS_READER_SET,
            /* The checks above ran before this swap; a peer may have
             * claimed the file since. Re-asked inside it. A READ-open
             * refuses both a foreign exclusive lock and a peer's
             * suspended writer. A nofilelock WRITE-open publishes here
             * too and refuses the exclusive lock -- the pre-check above
             * honours one, and a peer's flock(LOCK_EX) landing between
             * that check and this swap otherwise held the file exclusive
             * beside an open writer (audit M7) -- but not a
             * suspended writer: that is a migration handing the file to
             * exactly this open. A stale holder this open already
             * decided to read past is still allowed. */
            .refuse_foreign_lock = !want_write && !cetrafs_lock_ignore_readers,
            .refuse_foreign_excl = want_write,
            .lock_owner_ok = stale_owner,
            .steal_incarnation = stale_incarnation,
            /* And as a writer (write_open_nodes), in the same swap. */
            .set_writer = want_write && !READ_ONCE(cetrafs_open_writer_bit_off),
        };
        int rret;

        if (READ_ONCE(cetrafs_open_presence_stall_ms))
            msleep(cetrafs_test_take(cetrafs_open_presence_stall_ms)); /* test-only, one-shot; see the parameter */
        rret = cetrafs_lock_fail_reader_publish ? -EIO : cetrafs_lock_cas(inode->i_sb, inode->i_ino, &rctx, &raw);
        /* A background move pinned the file between the check above and
         * this swap. The check asks such a pin back and waits
         * (cetrafs_lock_wait_yield()); refusing it here instead was
         * ETXTBSY to a reader for a file a peer only defragments -- the
         * transient answered as final (class 43), seen by ctest
         * grow-unrescanned. Ask, wait, and publish again; a pin that
         * keeps coming back after a few rounds is a refusal. */
        for (int round = 0; rret == -ETXTBSY && rctx.refused_by_mover && round < 3; round++) {
            int w = cetrafs_lock_ask_mover(inode, my_node_id);

            if (w <= 0) {
                if (w < 0)
                    rret = w;
                break;
            }
            rctx.refused_by_mover = false;
            rret = cetrafs_lock_cas(inode->i_sb, inode->i_ino, &rctx, NULL);
        }

        if (rret < 0) {
            /*
             * Fail the open, reader and writer alike. An opener that runs
             * UNPUBLISHED is invisible to every peer that asks "is anyone
             * using this file?": a nofilelock write-open's peers keep
             * trusting cached metadata and read its changes stale, and a
             * read-open's peer unlink sees no reader and frees the blocks
             * under this fd. Read-opens used to be waved through here as
             * "the pre-existing hazard, not a new one", leaving the
             * publish to "the next open" -- but the publish only runs on
             * the counter's 0->1 edge, so for a long-lived fd (a running
             * VM image, held open for months) a single transient failure
             * meant running invisible for the fd's entire life, not until
             * some retry. There is no partial on-disk state to undo (the
             * CAS either landed or did not), a device that cannot
             * complete one CAW is about to fail this opener's reads
             * anyway, and the caller can simply retry the open -- so
             * refuse loudly instead.
             *
             * ->release is NOT called for a failed open, so unwind every
             * count this open bumped.
             */
            if (rret != -ETXTBSY && rret != -ENOENT) /* a writer got in first, or the file was deleted: ordinary refusals */
                pr_warn_ratelimited("ino=%llu could not publish this node as an opener: %d -- refusing the open\n",
                                    (unsigned long long) inode->i_ino, rret);
            atomic_dec(&ci->read_opener_count);
            if (want_write)
                atomic_dec(&ci->lock_writer_count);
            atomic_dec(&ci->lock_local_open_count);
            ret = rret;
            goto out_pr_unlock;
        }

        /* Published as a writer in that same swap. */
        if (rctx.set_writer)
            ci->writer_bit_published = true;

        /*
         * The open-boundary refresh above applied a record read BEFORE
         * this node was published as an opener. A peer that wrote and
         * closed in that gap saw no opener and never flagged this
         * node's view, so the record applied is stale for the fd's
         * life (audit 2026-11-14 L-F4). Now that this node is visible,
         * re-read it and apply the same refresh again -- under the same
         * gate: the first local opener, and a publish by a peer.
         */
        if (!want_write && atomic_read(&ci->lock_local_open_count) == 1 &&
            !READ_ONCE(cetrafs_lock_open_reapply_off)) {
            /* 'raw' is read into again: nothing past here reads the old
             * copy (a second cetrafs_inode_t would overflow the frame). */
            u64 gen = cetrafs_le64(raw.generation);
            int fret;

            cetrafs_invalidate_raw_inode(sb, inode->i_ino);
            fret = cetrafs_read_raw_inode(sb, inode->i_ino, &raw);
            if (!fret && cetrafs_le64(raw.generation) != gen)
                fret = -ESTALE;
            if (!fret && cetrafs_lock_seq_is_peers(inode, &raw, my_node_id))
                fret = cetrafs_apply_raw_to_vfs_inode_sure(inode, &raw);
            if (fret && fret != -EUCLEAN) { /* -EUCLEAN: a type change, ignored as the refresh above does */
                /* Not a view to open on: withdraw the presence just taken. */
                atomic_dec(&ci->read_opener_count);
                atomic_dec(&ci->lock_local_open_count);
                cetrafs_lock_presence_withdraw(inode);
                ret = fret;
                goto out_pr_unlock;
            }
        }
    }

    /*
     * A nofilelock write-open on a file this node already had open (for
     * read): the presence bit was there, the writer bit is not. Journal
     * replay keeps a dead node's entry back only for a WRITER
     * (write_open_nodes), so a writer that ran unmarked could have that
     * node's older image redone over its own writes (audit
     * F-37). Refused when it cannot be set, as the presence publish is.
     */
    if (want_write && !lock_on && !ci->writer_bit_published && !READ_ONCE(cetrafs_open_writer_bit_off)) {
        int wret = cetrafs_lock_writer_mark(inode, true);

        if (wret) {
            pr_warn_ratelimited("ino=%llu could not publish this node as a writer: %d -- refusing the open\n",
                                (unsigned long long) inode->i_ino, wret);
            if (atomic_dec_return(&ci->read_opener_count) == 0)
                cetrafs_lock_presence_withdraw(inode);
            atomic_dec(&ci->lock_writer_count);
            atomic_dec(&ci->lock_local_open_count);
            ret = wret;
            goto out_pr_unlock;
        }
        ci->writer_bit_published = true;
    }

    /* Force the next freshness check to go to the device instead of
     * riding the one-second verdict cache. open() is the moment a
     * handoff actually lands -- qemu starting a VM on the node HA moved
     * it to -- and it is the one moment a second of staleness is not a
     * rounding error but the difference between a disk that opens and
     * one that does not. */
    cetrafs_verdicts_invalidate(ci);

    /* The one safe place to do the heavy half of a reconcile: no buffer
     * is locked here and no folio is held, unlike the per-block gate.
     * A peer rewrote this file's layout, so its cached DATA pages may be
     * the wrong blocks' contents. Clean pages only -- dirty ones are our
     * own unwritten data and are never dropped. */
    if (cetrafs_tree_is_cold(ci))
        cetrafs_lock_reconcile_cold(inode, &raw); /* 'raw' is not read past here */

    ret = 0;
    goto out_pr_unlock;

out_give_back:
    /* The open fails after this open took the exclusive lock. ->release
     * is not called for a failed open and no count was raised, so nothing
     * else will ever clear it, and this node keeps beating, so no peer
     * reclaims it either: every peer write-open would get ETXTBSY until
     * this node happened to open and close the file again. Nothing was
     * written under the claim, so there is nothing to publish -- clear
     * it, and hand a clear that did not land to the heartbeat
     * (cetrafs_lock_retry_deferred()), as close does. lock_mutex has
     * been held since the claim, so no local opener relies on it. */
    if (claimed && cetrafs_lock_clear_on_disk(inode))
        cetrafs_sb_flock_defer(sb, inode->i_ino, cetrafs_inode_get_generation(inode));

out_pr_unlock:
    mutex_unlock(&ci->lock_mutex);
    return ret;
}

/* TEST ONLY: fail the next last-writer close's lock-clear CAS, as a
 * device error would. */
static bool cetrafs_lock_clear_fail_once;
cetrafs_test_param(lock_clear_fail_once, cetrafs_lock_clear_fail_once, bool, 0644);
MODULE_PARM_DESC(lock_clear_fail_once, "TEST ONLY: the next last-writer close's lock clear fails with -EIO");

/*
 * This node stops being a suspended WRITER of the file: clear its mark in
 * suspended_writer_nodes. The presence withdraw clears the mark too, but
 * only together with the presence bit -- and a local reader keeps the
 * bit. A clear that failed used to be dropped with (void): the mark then
 * outlived the writer, and the access rule's masks read this node as a
 * writer handing over rather than a reader -- a peer's write-open passed
 * this node's live reader, and a peer's read-open was refused, for as
 * long as the local opener lived (audit R20). Queued for the heartbeat's
 * presence retry instead (cetrafs_lock_retry_presence()).
 */
static void cetrafs_lock_drop_suspend_mark(struct inode *inode)
{
    if (cetrafs_lock_suspend_mark(inode, false))
        cetrafs_sb_presence_defer(inode->i_sb, inode->i_ino, cetrafs_inode_get_generation(inode));
}

/*
 * A last writer's publish has landed: withdraw what its close kept back
 * (see close_owes_presence). 'orphaned' is the heartbeat's retry: there,
 * with nothing owed and nothing open here, a presence bit or suspend
 * mark still set is one whose owing state went with an evicted in-core
 * inode -- the record is published now, so it goes too (both CASes are
 * no-ops on a clear record). Not on a close: a default-mode writer owes
 * neither, and two CASes per close would be pure cost. Caller holds
 * lock_mutex.
 */
static void cetrafs_lock_settle_close(struct inode *inode, bool orphaned)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    bool owed = ci->close_owes_presence || ci->close_owes_suspend_mark;

    orphaned = orphaned && !owed;
    if (ci->close_owes_suspend_mark || (orphaned && !atomic_read(&ci->lock_writer_count))) {
        ci->close_owes_suspend_mark = false;
        cetrafs_lock_drop_suspend_mark(inode);
    }
    if (ci->close_owes_presence) {
        for (; ci->close_owes_presence; ci->close_owes_presence--)
            cetrafs_lock_presence_put(inode);
    } else if (orphaned && !atomic_read(&ci->read_opener_count)) {
        cetrafs_lock_presence_withdraw(inode);
    }
    /*
     * The last writer's publish has landed: its writer bit goes too. A
     * presence withdraw just issued takes it along (or, deferred, the
     * heartbeat's READER_CLEAR does); a local reader still open keeps
     * the presence, so the bit is cleared alone. One that does not land
     * stays set, flagged for the next settle: a writer bit left behind
     * only keeps a dead node's entry back longer -- never lets one land
     * over a writer -- and it goes with the presence at the last close.
     */
    if (ci->writer_bit_published && !atomic_read(&ci->lock_writer_count)) {
        if (!atomic_read(&ci->read_opener_count) || !cetrafs_lock_writer_mark(inode, false))
            ci->writer_bit_published = false;
    }
}

/* TEST ONLY: the next N close publishes fail without writing anything. */
static unsigned int cetrafs_close_publish_fail;
cetrafs_test_param(close_publish_fail, cetrafs_close_publish_fail, uint, 0644);
MODULE_PARM_DESC(close_publish_fail, "TEST ONLY: the next N close-boundary record publishes fail with -EAGAIN");

/* TEST ONLY: the next close publish's record read fails
 * (tests/kernel/close_record_read_fail.sh). */
static bool cetrafs_close_record_read_fail;
cetrafs_test_param(close_record_read_fail, cetrafs_close_record_read_fail, bool, 0644);
MODULE_PARM_DESC(close_record_read_fail, "TEST ONLY: the next close publish's record read fails with -EIO");

/*
 * The second half of the last writer's close, from the allocation
 * bitmaps to the lock clear: shared by cetrafs_lock_release() and the
 * heartbeat's retry of a close that could not finish
 * (cetrafs_lock_retry_deferred()). Caller holds ci->lock_mutex.
 *
 * 'may_clear' is false when there is no lock of ours to clear at all
 * (nofilelock, or a suspended lock) -- the publish still runs.
 *
 * Returns nonzero when the lock is still OURS for a reason a later
 * attempt can fix (a record read, the tree or record publish, the clear
 * CAS). The lock is kept on purpose in those cases -- handing the file
 * over without this writer's state is worse -- but kept by a node that
 * keeps heartbeating, nobody reclaims it: every other node got -ETXTBSY
 * until something on this node opened and closed the file again. The
 * caller queues it for the heartbeat instead.
 */
static int cetrafs_lock_publish_and_clear(struct inode *inode, cetrafs_inode_t *raw, bool may_clear,
                                          bool *lock_cleared)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    struct super_block *sb = inode->i_sb;
    int ret, bmap_ret, tree_ret, pub_ret;

    *lock_cleared = false;
    bmap_ret = cetrafs_alloc_flush_bitmaps(sb);
    if (bmap_ret)
        pr_err("lock release: ino=%llu allocation bitmaps not durable (%d) -- extents left unpublished\n",
               (unsigned long long) inode->i_ino, bmap_ret);

    /*
     * v0x0005: the hot path's record updates live in the in-core
     * file-domain shadow, never in a dirty buffer -- the "zombie
     * flush" this spot used to need is gone by construction. The
     * shadow itself is published below by write_vfs_inode()'s file
     * -sector CAS (the !stat_persisted path, which nofilelock and
     * the lock-clear path both reach). Here we only make sure the
     * TREE-block flush below sees the shadow's view of the tree.
     * (Combined read+overlay: torn-read-safe vs a concurrent
     * publish -- see cetrafs_read_raw_inode_overlaid().)
     */
    if (cetrafs_close_record_read_fail) {
        cetrafs_close_record_read_fail = false;
        ret = -EIO; /* test-only, see the knob */
    } else {
        ret = cetrafs_read_raw_inode_overlaid(sb, inode, raw);
    }

    tree_ret = 0;
    /* Unread, the tree could not be flushed -- and the publish below
     * would then name leaves that never reached the device. It used to
     * go ahead anyway, and on a close with no lock to clear the error
     * went nowhere (audit L7). Same answer as a leaf flush
     * that failed: publish nothing, keep the lock, retry later. */
    if (ret)
        tree_ret = ret;
    else if (!bmap_ret && cetrafs_le16(raw->eh.eh_magic) == CETRAFS_EXT_MAGIC && cetrafs_le16(raw->eh.eh_depth) >= 1)
        tree_ret = cetrafs_flush_tree_blocks(inode, raw, false);
    if (tree_ret == -ESTALE) {
        /* Superseded: a peer wrote the file since our boundary failed,
         * and the set and the shadow built on it are gone
         * (cetrafs_lock_tree_superseded()). Nothing of ours is left to
         * publish over theirs -- the close is finished, not failed. */
        pr_err("lock release: ino=%llu another node wrote the file since this close failed -- its record is "
               "not published over theirs\n",
               (unsigned long long) inode->i_ino);
        if (!may_clear)
            return 0;
        /* A lock mode: whoever wrote took the lock from us. Kept as a
         * failure; the heartbeat's retry finds the set empty and the
         * lock's own checks decide the clear. */
        return tree_ret;
    } else if (tree_ret)
        pr_err("lock release: ino=%llu extent-tree blocks not durable (%d) -- leaving the record unpublished "
               "and keeping the lock\n",
               (unsigned long long) inode->i_ino, tree_ret);

    /*
     * The close boundary's FILE-sector publish (v0x0005): size,
     * blocks, times and any pending hot-path extent shadow, by
     * region-1 CAS -- every close path takes it, locked or
     * nofilelock, lock-clear or deferred (the defrag mover holding
     * the lock pinned still owes the new size its write).
     *
     * BEFORE the lock clear below, never after: a peer may open the
     * instant the lock reads NONE and refreshes from the record it
     * finds, so everything this writer did must already be in it.
     * The two used to be one CAS, then were split with the publish
     * last -- leaving a window in which the device said "free" about
     * a record missing this node's last writes
     * (tests/kernel/close_publish_order.sh).
     */
    /* Not over a tree whose leaves did not reach the device: the
     * record CAS is durable at once, and a peer opening after the
     * lock clear would map the file through the on-disk leaves --
     * without this writer's extents (rule 8). "Reached" meaning
     * durable: the data the caller wrote back, the leaves and the
     * bitmap bits above all completed, and on a volatile cache only a
     * flush makes them survive a power cut ahead of the record that
     * names them. Once per close. */
    if (!tree_ret && !bmap_ret) {
        tree_ret = cetrafs_publish_flush(sb, CETRAFS_FL_CLOSE);
        if (tree_ret)
            pr_err("lock release: ino=%llu the device refused a cache flush (%d) -- leaving the record "
                   "unpublished and keeping the lock\n",
                   (unsigned long long) inode->i_ino, tree_ret);
    }
    if (tree_ret) {
        pub_ret = tree_ret;
    } else if (cetrafs_close_publish_fail) {
        cetrafs_close_publish_fail--; /* test-only: the record CAS lost, as contention would */
        pub_ret = -EAGAIN;
    } else {
        pub_ret = cetrafs_write_vfs_inode(inode);
    }
    if (pub_ret && !tree_ret)
        pr_err("lock release: ino=%llu failed to persist inode state: %d -- keeping the lock\n",
               (unsigned long long) inode->i_ino, pub_ret);
    if (cetrafs_release_step_gap_ms)
        msleep(cetrafs_release_step_gap_ms); /* test-only; see the parameter */

    if (!may_clear) {
        /* Suspended (lock_mode is NONE by our own doing) or a
         * nofilelock mount (this open never claimed it): nothing to
         * clear. But a publish that failed is still this close's
         * unfinished work -- nofilelock is the VM-datastore mode, and the
         * last writer's close before a migration is where it lands.
         * Returned, so the caller queues it for the heartbeat
         * (cetrafs_lock_retry_deferred()) like any other (audit
         * 2026-11-05, class 21; tests/kernel/close_publish_retry.sh). */
        return pub_ret;
    } else if (pub_ret) {
        /* (A record read that failed lands here too: it is tree_ret,
         * and so pub_ret -- past this point the record read worked.)
         * What this writer did is not on the device. Handing the
         * file over now would give the next opener a record without
         * it, and leave our unpublished state to land over theirs
         * later. Fail loudly instead: the lock stays ours, and the
         * caller queues the close for the heartbeat to finish. */
        return pub_ret;
    } else if (READ_ONCE(ci->defrag_pinned)) {
        /* The incremental defrag mover is mid-pass and depends on
         * the on-disk lock staying ours: every flush above still
         * ran (the durability boundary peers rely on is intact),
         * only the lock-clear is deferred -- the mover's own
         * cetrafs_lock_defrag_end() performs it if no new writer
         * has appeared by then.
         *
         * Until then the lock is held for the move alone, so it says
         * so: RELOCATING, which a peer that wants the file may ask
         * back (cetrafs_lock_wait_yield()). Left EXCLUSIVE, every
         * peer open was refused for the rest of the pass. A failed
         * swap leaves it EXCLUSIVE: peers wait for the pass, as
         * before. */
        u32 me;
        struct cetrafs_lock_cas_ctx dctx = {
            .generation = cetrafs_inode_get_generation(inode),
            .demote = true,
        };

        if (cetrafs_sb_get_node_id(sb, &me) == 0) {
            int dret;

            dctx.my_node_id = me;
            dret = cetrafs_lock_cas(inode->i_sb, inode->i_ino, &dctx, raw);
            if (dret)
                pr_warn_ratelimited("lock release: ino=%llu could not mark the defrag pin relocating (%d) -- "
                                    "peers wait for the pass\n",
                                    (unsigned long long) inode->i_ino, dret);
        }
    } else if (!cetrafs_lock_mode_held(cetrafs_le32(raw->lock_mode))) {
        pr_err("lock release: ino=%llu lock_mode=%u, expected EXCLUSIVE -- leaving as-is\n",
               (unsigned long long) inode->i_ino, cetrafs_le32(raw->lock_mode));
    } else {
        u32 my_node_id;

        ret = cetrafs_sb_get_node_id(sb, &my_node_id);
        if (ret) {
            pr_err("lock release: failed to get node id: %d\n", ret);
            return ret;
        } else if (cetrafs_le32(raw->lock_owner_node) != my_node_id) {
            pr_err("lock release: ino=%llu held by node %u, not us (%u) -- leaving as-is\n",
                   (unsigned long long) inode->i_ino, cetrafs_le32(raw->lock_owner_node), my_node_id);
        } else {
            /* Clear our lock -- the file sector was published above.
             * It only lands on a record still showing OUR claim, so
             * a lock reclaimed from us meanwhile is left alone rather
             * than blindly stomped. */
            struct cetrafs_lock_cas_ctx ctx = {
                .my_node_id = my_node_id,
                .generation = cetrafs_inode_get_generation(inode),
                .claim = false,
            };

            if (cetrafs_lock_clear_fail_once) {
                cetrafs_lock_clear_fail_once = false; /* test-only */
                ret = -EIO;
            } else {
                ret = cetrafs_lock_cas(inode->i_sb, inode->i_ino, &ctx, raw);
            }
            if (ret == -ESTALE)
                return 0; /* the number was reused: our lock went with the old file */
            if (ret < 0) {
                pr_err("lock release: failed to write ino=%llu raw inode: %d\n", (unsigned long long) inode->i_ino,
                       ret);
                return ret;
            }
            *lock_cleared = true;
        }
    }
    return 0;
}

/* What a close needs of its file, taken before the file is gone: a
 * close handed to a work item outlives it (cetrafs_lock_release()). */
struct cetrafs_close_args {
    bool want_write;
    bool explicit_mine; /* this file held the explicit lock (flock) */
};

/* The close itself. Called with lock_mutex held; drops it. */
static void __cetrafs_lock_release(struct inode *inode, const struct cetrafs_close_args *a)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    struct super_block *sb = inode->i_sb;
    bool want_write = a->want_write;
    bool lock_on = cetrafs_sb_file_lock_enabled(sb);
    bool last_writer, rejudge;

    /* The last writer publishes below, and nothing that tells a peer the
     * file is free -- its explicit lock, its presence bit -- may go
     * before that publish has landed: a peer's punch in between is
     * overwritten by this node's shadow tree, and the blocks it freed
     * are referenced again (audit H3;
     * tests/kernel/close_presence_after_publish.sh). lock_writer_count
     * moves only under lock_mutex. */
    last_writer = want_write && atomic_read(&ci->lock_writer_count) == 1;

    /* If this fd held the userspace explicit lock (flock(LOCK_EX)) and
     * never released it via flock(LOCK_UN), its close releases it --
     * the fd-scoped lifetime (Option A) that bounds a crashing holder.
     * The last writer's is released after its publish, below. */
    if (a->explicit_mine && !last_writer) {
        /* The fd is going, so the holder goes with it; a clear that did
         * not land is the heartbeat's to finish
         * (cetrafs_lock_retry_deferred()), never dropped. */
        if (cetrafs_lock_clear_on_disk(inode))
            cetrafs_sb_flock_defer(sb, inode->i_ino, cetrafs_inode_get_generation(inode));
        ci->explicit_lock_file = NULL;
    }

    rejudge = atomic_dec_return(&ci->lock_local_open_count) == 0 && READ_ONCE(ci->defrag_rejudge) &&
              xchg(&ci->defrag_rejudge, false);

    /* Withdraw this node from the file's open-presence set, mirroring
     * lock_open's publish: read-closes always; write-closes too under
     * nofilelock (where the open published presence). One CAW on the last
     * local opener (1->0); a failure is retried by the heartbeat
     * (cetrafs_lock_presence_withdraw()). */
    if (!(want_write && lock_on) && !last_writer && atomic_dec_return(&ci->read_opener_count) == 0)
        cetrafs_lock_presence_withdraw(inode);

    if (!want_write) {
        mutex_unlock(&ci->lock_mutex);
        if (rejudge)
            cetrafs_defrag_rejudge(inode);
        return;
    }

    if (atomic_dec_return(&ci->lock_writer_count) == 0) {
        cetrafs_inode_t raw;
        bool lock_cleared;
        /* Closing while the lock is suspended: there is no lock to clear
         * (we gave it back), but the presence bit suspension published in
         * its place is ours to withdraw -- it is the only thing still
         * telling peers this file is in use here. Done AFTER the flushes
         * below for the same reason suspension does them first: the
         * signal must not disappear before the data is durable. */
        bool was_suspended = ci->lock_suspended;
        int ret, retry;
        ktime_t t0 = ktime_get();
        ktime_t t_data, t_inode, t_bg, t_leaf;

        /*
         * Flush this node's own dirty data pages to the device before
         * releasing the cross-node lock: file data is written back
         * asynchronously, so without this a node opening the file the
         * instant after this close() releases the lock could read
         * content that has not reached the shared device yet. The
         * publish below (cetrafs_lock_publish_and_clear()) then carries
         * the record and the lock clear together.
         *
         * A failure here is logged and NOT acted on: the data cannot be
         * retried (failed writeback leaves the pages clean), and the
         * chosen behaviour is to publish anyway. What reports it to the
         * application is ->flush (cetrafs_file_flush()), which ran this
         * same flush before close(2) returned -- by the time we get here
         * there is normally nothing left to write. */
        ret = filemap_write_and_wait(inode->i_mapping);
        if (ret)
            pr_err("lock release: ino=%llu failed to flush dirty data: %d\n", (unsigned long long) inode->i_ino, ret);
        /* The buffered blocks this session wrote are marked written
         * only now that their data is down (file.c, enum
         * cetrafs_gb_mode). ->flush normally did it already; a store
         * through a mapping that outlived the last close(2) did not.
         * The set may not outlive the close: once the last writer is
         * gone a peer may write the file, and an entry left behind would
         * make THIS node read a block the peer preallocated at that
         * offset as data -- whatever it held before. */
        /* Retried a few times: a refused cache flush keeps the set
         * (cetrafs_convert_pending_locked()), and a flap is often over
         * in a second. Still there after that, the set cannot be kept
         * and cannot be dropped: dropped, its blocks read as zeros for
         * good while their data is on the device (audit
         * FD-2). The mount stops instead -- the state a crash before
         * this close leaves, where the blocks were never marked written
         * either and nothing was acknowledged (docs/internal/ERRORS.md). */
        /* A refusal of the POOL's -- a kept bitmap, a held block, a
         * tree batch, a new block the device had no space for -- is not
         * the tree's ceiling: space can come back, and the drop below was
         * decided for a ceiling that never moves (audit F-47). So while
         * the refusals are the pool's the close waits for space, as a
         * VMFS host waits out a full thin pool, with no try limit; a
         * fence ends it (and the stop below follows), and so does the
         * space_wait_secs budget: renewals keep landing while the pool
         * refuses only this file's blocks, so nothing fences, and the
         * close -- the file lock still on the device, a killed writer
         * stuck in fput -- waited as long as the pool stayed full (audit
         * 2026-11-22, N-48 / C-1). Past the budget it stops the mount
         * below, as the ioutil.c overwrite wait does. A refusal counted
         * elsewhere meanwhile only makes this wait longer than it needed
         * -- the safe direction. */
        {
            int tries, cret = 0;
            bool pool = false, told = false;
            unsigned long since = jiffies;

            for (tries = 0;; tries++) {
                u64 before = cetrafs_pool_refusals();

                cret = cetrafs_convert_pending(inode);
                if (!cetrafs_pending_any(inode) && !cetrafs_conv_unflushed(inode))
                    break;
                pool = cret == -ENOSPC && cetrafs_pool_refusals() != before &&
                       !READ_ONCE(cetrafs_close_space_wait_off);
                if (pool && cetrafs_sb_is_fenced(inode->i_sb))
                    break;
                if (pool && told && cetrafs_space_wait_over(since)) {
                    pr_err("%s: ino=%llu: the last close waited %u s for space for the file's map -- stopping\n",
                           inode->i_sb->s_id, (unsigned long long) inode->i_ino, cetrafs_space_wait_secs_get());
                    break;
                }
                if (!pool && tries >= 2)
                    break;
                if (pool && !told) {
                    told = true;
                    since = jiffies;
                    atomic64_inc(&cetrafs_close_space_waits);
                    pr_warn("%s: ino=%llu: the last close is waiting for the device to have space for the file's "
                            "map (a thin pool out of space?)\n",
                            inode->i_sb->s_id, (unsigned long long) inode->i_ino);
                }
                schedule_timeout_idle(msecs_to_jiffies(pool ? 1000 : 200));
            }
            if (cret == -ENOSPC && !pool && cetrafs_pending_any(inode) && !cetrafs_conv_unflushed(inode) &&
                !READ_ONCE(cetrafs_close_nospc_stops)) {
                /* Refused for room: the tree took no new extent (its
                 * ceiling, or no block for a new tree block) and a
                 * refused convert edits nothing (cetrafs_tree_append_room(),
                 * cetrafs_tree_resv_fill()) -- the blocks are still
                 * preallocated and read as zeros on every node, and the
                 * application was told ENOSPC by this close's ->flush and
                 * by any fsync before it. That is a write that failed,
                 * not a node that no longer knows the device: it stopped
                 * the mount, every guest on the node with it (audit
                 * B-8). The set goes, and this node's cache of
                 * those blocks with it, so it reads what its peers do. */
                cetrafs_pending_forget_cached(inode);
                atomic64_inc(&cetrafs_close_nospc_drops);
                pr_warn("%s: ino=%llu: buffered writes into preallocated space could not be marked written at "
                        "the last close (no room in the extent tree or the volume): they were refused with "
                        "ENOSPC and read as zeros\n",
                        inode->i_sb->s_id, (unsigned long long) inode->i_ino);
            } else if (cetrafs_pending_any(inode) || cetrafs_conv_unflushed(inode)) {
                cetrafs_sb_fatal(inode->i_sb,
                                 "ino=%llu: buffered blocks could not be marked written and flushed at the last close (%d)",
                                 (unsigned long long) inode->i_ino, cret);
                filemap_invalidate_lock(inode->i_mapping);
                cetrafs_pending_drop_all(inode);
                filemap_invalidate_unlock(inode->i_mapping);
            }
        }
        t_data = ktime_get();

        /*
         * The in-core i_size/i_mtime/nlink reach the on-disk record only
         * via cetrafs_write_vfs_inode(), which the VFS calls on its own
         * delayed writeback schedule, never synchronously from
         * write()/close(). Without the publish further down a write()
         * followed by close()+reopen reads back the PRE-write size and
         * mtime, so the last writer's close is a durability boundary for
         * the stat fields, not just the data -- published by their own
         * file-sector CAS, ahead of the lock clear (see there).
         */
        t_inode = ktime_get();

        /*
         * The BG/ZG free_data_blocks adjustments this write session
         * accrued in memory are NOT flushed here any more: the next
         * heartbeat does it (cetrafs_heartbeat's free-count flush). They
         * are counts, not allocation state -- caches, recounted from the
         * bitmaps whenever a Zone Group changes owner -- and this node's
         * own statfs adds the accrued delta, so only a PEER's statfs
         * lags, by one beat at most. Flushing here cost a read and two
         * compare-and-writes on every close after an allocating write.
         */
        ret = READ_ONCE(cetrafs_close_flushes_free_counts) ? cetrafs_flush_dirty_free_counts(sb) : 0;
        if (ret)
            pr_err("lock release: ino=%llu failed to flush BG/ZG free counts: %d\n", (unsigned long long) inode->i_ino,
                   ret);
        t_bg = ktime_get();

        /*
         * If this file spilled into an external extent-leaf block
         * (file.c's cetrafs_get_block()), a plain contiguous append
         * only *merges* into the leaf's last entry -- no journal, no
         * sync, deferred just like the inode's own hot-path writes (see
         * that function's comment). filemap_write_and_wait() above
         * never touches this: it's a raw metadata block, not part of
         * this inode's own page-cache mapping. Without an explicit
         * flush here, a peer opening this file right after this close
         * could still read a stale (shorter) leaf and miss the tail of
         * what was just written -- same durability-boundary reasoning
         * as the data and inode flushes above, just for this one extra
         * piece of metadata.
         */
        /* The allocation bits BEFORE anything below publishes a
         * reference to them -- the extent-leaf flush, and the record
         * stamp further down, which is a CAS and therefore reaches the
         * device immediately. Unconditional: an INLINE extent (depth 0,
         * no leaf to flush) names blocks just as durably once the
         * record is stamped. If they did not reach the device, push no
         * reference to them either: the leaf flush below is skipped, and
         * the record publish refuses on its own (the same flush is its
         * choke point) -- the inode stays dirty for a later retry. */
        lock_cleared = false;
        retry = cetrafs_lock_publish_and_clear(inode, &raw, lock_on && !was_suspended, &lock_cleared);
        t_leaf = ktime_get();
        /* Only now may the file read as free. A suspended writer's mark
         * and bit, a nofilelock writer's bit and its explicit lock were
         * the only things telling peers it is in use here. A publish that
         * failed keeps them all: the heartbeat finishes the close
         * (cetrafs_lock_retry_deferred()) and settles them then. */
        if (was_suspended || !lock_on) {
            ci->close_owes_presence++; /* the reference this open published with */
            ci->close_owes_suspend_mark = ci->close_owes_suspend_mark || was_suspended;
        }
        ci->lock_suspended = false;
        if (a->explicit_mine) {
            /* The fd goes either way. A clear that cannot run now (the
             * publish failed) or did not land is the heartbeat's: it
             * publishes first and clears after. */
            ci->explicit_lock_file = NULL;
            if (retry || cetrafs_lock_clear_on_disk(inode))
                retry = retry ? retry : -EAGAIN;
        }
        if (!retry)
            cetrafs_lock_settle_close(inode, false);
        else
            cetrafs_sb_flock_defer(sb, inode->i_ino, cetrafs_inode_get_generation(inode));

        /*
         * Breakdown timing for this close's durability flush, added
         * directly in response to "1M in 9 seconds, how are
         * those spent?" on real hardware -- every other timing added
         * this session covered coordination round trips rather than
         * this file's data, which is the one phase most likely to
         * dominate a real write's wall time and the one this codebase
         * had no visibility into at all. Always logged since
         * this fires at most once per write-open file close, not on a
         * hot per-block path.
         */
        /* Automatic defrag trigger (defrag.c): this close just made the
         * final extent layout of a write session durable -- the one
         * natural moment to judge fragmentation. Depth-0 counts are in
         * hand; depth-1 costs one (cached) leaf-header read. Everything
         * past the threshold check happens in a background worker. */
        /* Only consider the janitor once the lock really is free for it
         * to claim. This used to read `raw.lock_mode`, which worked only
         * because the old lock-clear mutated that local copy in place --
         * an accidental coupling that silently disabled auto-defrag the
         * moment the clear moved into a compare-and-swap operating on
         * its own image. Ask the thing we actually mean instead. */
        if (lock_cleared && cetrafs_le16(raw.eh.eh_magic) == CETRAFS_EXT_MAGIC) {
            /* The real total extent count across ALL depths -- this is
             * the reliable fragmentation trigger (the in-flight nudge in
             * get_block only has a per-leaf count and never fires at the
             * depth-1->2 transition). cetrafs_defrag_consider() then gates
             * on the SIZE-RELATIVE fragmentation index, so a depth-2 file
             * that genuinely needs collapsing gets queued here at close. */
            u32 extents = cetrafs_tree_extent_count_for(inode, &raw, true); /* only queues a defrag */

            if (extents) {
                u64 nblk = CETRAFS_DIV_ROUND_UP(cetrafs_le64(raw.size), CETRAFS_BLOCK_SIZE);

                cetrafs_defrag_consider(inode, extents, nblk);
            }
        }

        pr_debug("lock release: ino=%llu close timing (us): data=%lld inode=%lld bg=%lld leaf=%lld total=%lld\n",
                 (unsigned long long) inode->i_ino, (long long) ktime_us_delta(t_data, t0),
                 (long long) ktime_us_delta(t_inode, t_data), (long long) ktime_us_delta(t_bg, t_inode),
                 (long long) ktime_us_delta(t_leaf, t_bg), (long long) ktime_us_delta(ktime_get(), t0));
    }

    mutex_unlock(&ci->lock_mutex);
    /* Deduplicated with the close's own consider by the queue latch. */
    if (rejudge)
        cetrafs_defrag_rejudge(inode);
}

struct cetrafs_close_work {
    struct work_struct work;
    struct inode *inode; /* a reference held for the work */
    struct cetrafs_close_args a;
};

static void cetrafs_close_work_run(struct work_struct *w)
{
    struct cetrafs_close_work *cw = container_of(w, struct cetrafs_close_work, work);

    mutex_lock(&CETRAFS_I(cw->inode)->lock_mutex);
    __cetrafs_lock_release(cw->inode, &cw->a);
    iput(cw->inode);
    kfree(cw);
}

/* TEST ONLY: never hand a dying task's close to a work item -- it waits
 * for lock_mutex as before (the control for close_dying_defers.sh). */
static bool cetrafs_close_defer_off;
cetrafs_test_param(close_defer_off, cetrafs_close_defer_off, bool, 0644);
MODULE_PARM_DESC(close_defer_off, "TEST ONLY: a dying task's close waits for lock_mutex instead of deferring");

atomic64_t cetrafs_close_deferrals = ATOMIC64_INIT(0);

/*
 * ->release: drops this node's local open count (read or write alike --
 * the counterpart to cetrafs_lock_open()'s refresh-on-first-open above,
 * so the *next* open, once this node has nothing left open locally,
 * knows to treat raw's stat fields as fresh again) and, for a
 * write-opener, drops the local write-open count too, releasing the
 * on-disk claim only once that reaches zero (the last local
 * write-opener).
 *
 * A DYING task does not wait for lock_mutex. Another local task can
 * hold it for seconds -- an open across a fence or a peer's lock, a
 * suspend waiting out a defrag -- and an uninterruptible wait in the
 * exit path left a killed process in D state for all of it. If the
 * mutex is busy and the task was killed (cetrafs_close_killed()), the
 * close is handed to a work item on the mount's cold_wq instead, with an
 * inode reference; kill_sb flushes that queue before the inode cache is
 * evicted (cetrafs_sb_cold_close()), and a mount already closing refuses
 * the queueing, in which case the close waits as before. The file is
 * gone by the time the work runs, so what the close needs of it is
 * taken now: its mode, and whether it held the explicit lock -- which
 * nothing can change once this fd is closing (only flock(2) on this
 * very file sets or clears it to this file).
 */
/* No file is at this address: the explicit lock of a file whose close was
 * handed to the work item (cetrafs_lock_release()). */
#define CETRAFS_EXPLICIT_CLOSING ((struct file *) -1L)

/*
 * A process that was KILLED, not one exiting normally: only it may have
 * its close deferred. A normal exit's close must have released the lock
 * by the time the process is gone -- the operator restarting a VM on
 * another host relies on "the process is gone" meaning "the image is
 * free", and a deferred close there is an ETXTBSY. In the exit path the
 * fatal signal is already dequeued, but exit_code carries it (its low
 * seven bits; a normal exit's status sits above them).
 */
static bool cetrafs_close_killed(void)
{
    if (fatal_signal_pending(current))
        return true;
    return (current->flags & PF_EXITING) && (current->exit_code & 0x7f);
}

int cetrafs_lock_release(struct inode *inode, struct file *file)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    struct cetrafs_close_args a = {
        .want_write = (file->f_mode & FMODE_WRITE) != 0,
        .explicit_mine = READ_ONCE(ci->explicit_lock_file) == file,
    };

    if (!mutex_trylock(&ci->lock_mutex)) {
        if (cetrafs_close_killed() && !READ_ONCE(cetrafs_close_defer_off)) {
            struct cetrafs_close_work *cw = kmalloc(sizeof(*cw), GFP_NOFS);

            if (cw) {
                INIT_WORK(&cw->work, cetrafs_close_work_run);
                ihold(inode);
                cw->inode = inode;
                cw->a = a;
                /* The file is freed when this returns, and a new open of
                 * this inode can be given the same address: left
                 * pointing at it, the explicit lock would read as THAT
                 * file's, its flock(LOCK_EX) would pass as already held
                 * without claiming, and the work would then clear the
                 * lock on the device under it. A sentinel no file can
                 * equal keeps every other fd refused (EBUSY) until the
                 * work clears it. Only flock(2) on this very file moves
                 * the pointer away from it, so nothing races the swap. */
                if (a.explicit_mine)
                    WRITE_ONCE(ci->explicit_lock_file, CETRAFS_EXPLICIT_CLOSING);
                if (cetrafs_sb_queue_cold(inode->i_sb, &cw->work)) {
                    atomic64_inc(&cetrafs_close_deferrals);
                    return 0;
                }
                if (a.explicit_mine)
                    WRITE_ONCE(ci->explicit_lock_file, file);
                iput(inode);
                kfree(cw);
            }
        }
        mutex_lock(&ci->lock_mutex);
    }
    __cetrafs_lock_release(inode, &a);
    return 0;
}

/*
 * The heartbeat's pass over closes that could not finish (see
 * cetrafs_lock_publish_and_clear()). For each one: find the inode
 * again, and if this node still has no writer, no flock holder, no
 * suspension and no defrag pin on it -- under lock_mutex, which every
 * one of those takes -- run the same publish-then-clear the close
 * would have. An inode whose publish failed stays dirty, and the inode
 * cache's reclaim skips a dirty inode (only unmount's evict_inodes()
 * takes it, after cetrafs_kill_sb() has run the queued releases one
 * last time), so iget finds the very object that holds the unpublished
 * state; one that published and was evicted since is read back fresh
 * and has nothing left but the clear.
 *
 * A local holder appearing meanwhile ends the entry: its own last
 * close does this work. A file deleted or its number reused ends it
 * too (the generation check), and so does a lock that is no longer
 * ours. Anything else that fails goes back on the queue.
 */
/*
 * Clear our lock on a record we can no longer instantiate: the file was
 * deleted (nlink 0) or its number reused. A deleted file's state needs
 * no publishing, but its lock still has to go -- the orphan scrub skips
 * any record carrying one, so a number whose evict did not free it
 * would stay allocated for good. Keyed on the generation the entry was
 * queued with: a reused number answers -ESTALE and is left alone, and a
 * lock that is no longer ours is "nothing to do".
 */
static int cetrafs_lock_clear_raw(struct super_block *sb, u64 ino, u64 generation)
{
    struct cetrafs_lock_cas_ctx ctx = {.claim = false, .generation = generation};
    int ret = cetrafs_sb_get_node_id(sb, &ctx.my_node_id);

    if (ret)
        return ret;
    ret = cetrafs_lock_cas(sb, ino, &ctx, NULL);
    return ret < 0 ? ret : 0;
}

/* TEST ONLY: the heartbeat skips the deferred reader reclaims, so a test
 * can hold a stale bit in place while it looks at the data path. */
static bool cetrafs_reader_reclaim_hb_off;
cetrafs_test_param(reader_reclaim_hb_off, cetrafs_reader_reclaim_hb_off, bool, 0644);
MODULE_PARM_DESC(reader_reclaim_hb_off, "TEST ONLY: the heartbeat does not finish deferred stale-reader reclaims");

/*
 * The heartbeat's half of the deferred reader reclaims (audit M-11): the
 * verdict fill found a stale peer's bit and counted it as a reader rather
 * than fencing from the I/O path. Each queued inode is re-read fresh and
 * judged by the same reader judge, inline, which fences the stale node and
 * clears only the bit of the incarnation it judged (rule 15). A request
 * that does not finish is dropped: the verdict stays conservative, and the
 * next fill that finds the bit asks again. Nothing here holds an inode
 * reference -- the queue names inode numbers, which the fill that queued
 * them re-validates.
 */
void cetrafs_lock_retry_reader_reclaims(struct super_block *sb, u32 my_node_id)
{
    u64 inos[CETRAFS_RDRECLAIM_MAX];
    cetrafs_inode_t *raw;
    u32 n, i;

    if (READ_ONCE(cetrafs_reader_reclaim_hb_off))
        return; /* test-only; see the parameter */
    n = cetrafs_sb_reader_reclaim_take(sb, inos, ARRAY_SIZE(inos));
    if (!n)
        return;
    raw = kmalloc(sizeof(*raw), GFP_NOFS);
    if (!raw) {
        for (i = 0; i < n; i++)
            cetrafs_sb_reader_reclaim_defer(sb, inos[i]);
        return;
    }
    for (i = 0; i < n; i++) {
        bool exists = false;
        int ret;

        cetrafs_invalidate_raw_inode(sb, inos[i]);
        ret = cetrafs_read_raw_inode(sb, inos[i], raw);
        if (ret)
            continue; /* not re-queued: the next verdict fill asks again */
        ret = cetrafs_foreign_reader_from_raw_mode(sb, inos[i], raw, my_node_id, 0, &exists,
                                                   CETRAFS_READER_RECLAIM);
        if (ret)
            pr_warn_ratelimited("reader reclaim: ino=%llu failed (%d); the next verdict fill asks again\n",
                                (unsigned long long) inos[i], ret);
    }
    kfree(raw);
}

void cetrafs_lock_retry_deferred(struct super_block *sb)
{
    struct cetrafs_nsrel_pending pend[CETRAFS_FLOCK_DEFERRED_MAX];
    cetrafs_inode_t *raw;
    u32 n, i;

    n = cetrafs_sb_flock_take_deferred(sb, pend, ARRAY_SIZE(pend));
    if (!n)
        return;
    raw = kmalloc(sizeof(*raw), GFP_NOFS);
    if (!raw) {
        for (i = 0; i < n; i++)
            cetrafs_sb_flock_defer(sb, pend[i].ino, pend[i].generation);
        return;
    }

    for (i = 0; i < n; i++) {
        struct inode *inode = cetrafs_iget(sb, pend[i].ino);
        struct cetrafs_inode_info *ci;
        bool cleared = false;
        int ret;

        if (IS_ERR(inode)) {
            if (PTR_ERR(inode) != -ESTALE && PTR_ERR(inode) != -ENOENT) {
                if (!cetrafs_retry_hopeless(sb, pend[i].ino, PTR_ERR(inode), "a lock release"))
                    cetrafs_sb_flock_defer(sb, pend[i].ino, pend[i].generation);
            } else {
                ret = cetrafs_lock_clear_raw(sb, pend[i].ino, pend[i].generation);
                if (ret && ret != -ESTALE && !cetrafs_retry_hopeless(sb, pend[i].ino, ret, "a lock release"))
                    cetrafs_sb_flock_defer(sb, pend[i].ino, pend[i].generation);
                else if (!ret || ret == -ESTALE)
                    pr_info("lock release: ino=%llu is gone; its lock was cleared by the heartbeat\n",
                            (unsigned long long) pend[i].ino);
            }
            continue;
        }
        if (cetrafs_inode_get_generation(inode) != pend[i].generation || !S_ISREG(inode->i_mode)) {
            iput(inode);
            continue;
        }
        ci = CETRAFS_I(inode);
        /* Not behind an open: one can hold lock_mutex across a fence and
         * a replay (~210 s), and this pass is the heartbeat's (audit
         * R21). Busy -> next pass. */
        if (!mutex_trylock(&ci->lock_mutex)) {
            cetrafs_sb_flock_defer(sb, pend[i].ino, pend[i].generation);
            iput(inode);
            continue;
        }
        if (!cetrafs_sb_file_lock_enabled(sb)) {
            /* nofilelock: the only lock a record can carry is a flock
             * holder's, and an entry is either a holder's close whose
             * clear did not land or a writer's close whose publish did
             * not. Writers do not claim here, so one still open -- the
             * VM a LOCK_UN handed over -- neither does this work nor may
             * it stop it: a writer still open publishes at its own last
             * close. With none left the publish is retried here first,
             * then the lock. A new local holder ends the entry: its own
             * release clears. */
            if (!ci->explicit_lock_file) {
                ret = 0;
                bool published = atomic_read(&ci->lock_writer_count) == 0;

                if (published) {
                    if (filemap_write_and_wait(inode->i_mapping) || cetrafs_flush_dirty_free_counts(sb))
                        pr_err("lock release retry: ino=%llu data or free counts not flushed\n",
                               (unsigned long long) inode->i_ino);
                    ret = cetrafs_deferred_flush_orphans_of(sb, inode);
                    if (!ret)
                        ret = cetrafs_lock_publish_and_clear(inode, raw, false, &cleared);
                }
                if (!ret)
                    ret = cetrafs_lock_clear_on_disk(inode);
                if (!ret && published)
                    cetrafs_lock_settle_close(inode, true); /* the close's bit, after its publish */
                if (ret && !cetrafs_retry_hopeless(sb, pend[i].ino, ret, "a lock release"))
                    cetrafs_sb_flock_defer(sb, pend[i].ino, pend[i].generation);
                else if (!ret)
                    pr_info("lock release: ino=%llu %s finished by the heartbeat\n", (unsigned long long) inode->i_ino,
                            published ? "close publish and flock clear" : "flock clear");
            }
            mutex_unlock(&ci->lock_mutex);
            iput(inode);
            continue;
        }
        if (ci->lock_suspended && !ci->explicit_lock_file && !READ_ONCE(ci->defrag_pinned)) {
            /* A suspended file carries no lock of ours by definition --
             * suspend cleared it for the peer. One that does is a resume
             * that claimed, failed, and could not give it back; the
             * writer is still open, so the close below never comes, and
             * a suspended writer's close does not clear either. Clear
             * only: nothing was written under that claim. lock_mutex
             * keeps a resume out meanwhile. */
            ret = cetrafs_lock_clear_on_disk(inode);
            mutex_unlock(&ci->lock_mutex);
            if (ret && !cetrafs_retry_hopeless(sb, pend[i].ino, ret, "a lock release"))
                cetrafs_sb_flock_defer(sb, pend[i].ino, pend[i].generation);
            else if (!ret)
                pr_info("lock release: ino=%llu a failed resume's lock was given back by the heartbeat\n",
                        (unsigned long long) inode->i_ino);
            iput(inode);
            continue;
        }
        if (atomic_read(&ci->lock_writer_count) > 0 || ci->lock_suspended || ci->explicit_lock_file ||
            READ_ONCE(ci->defrag_pinned)) {
            mutex_unlock(&ci->lock_mutex);
            iput(inode);
            continue;
        }
        ret = filemap_write_and_wait(inode->i_mapping);
        if (ret)
            pr_err("lock release retry: ino=%llu failed to flush dirty data: %d\n", (unsigned long long) inode->i_ino,
                   ret);
        ret = cetrafs_flush_dirty_free_counts(sb);
        if (ret)
            pr_err("lock release retry: ino=%llu failed to flush BG/ZG free counts: %d\n",
                   (unsigned long long) inode->i_ino, ret);
        /* A suspended writer's close gave its lock to the peer: nothing
         * of ours to clear, only its mark and bit to settle. Its tree
         * blocks first, wherever an eviction left them. */
        ret = cetrafs_deferred_flush_orphans_of(sb, inode);
        if (!ret)
            ret = cetrafs_lock_publish_and_clear(inode, raw, !ci->close_owes_suspend_mark, &cleared);
        if (!ret)
            cetrafs_lock_settle_close(inode, true);
        mutex_unlock(&ci->lock_mutex);
        if (ret && !cetrafs_retry_hopeless(sb, pend[i].ino, ret, "a lock release"))
            cetrafs_sb_flock_defer(sb, pend[i].ino, pend[i].generation);
        else if (!ret)
            pr_info("lock release: ino=%llu close finished by the heartbeat%s\n", (unsigned long long) inode->i_ino,
                    cleared ? "" : " (the lock was no longer ours)");
        iput(inode);
    }
    kfree(raw);
}



/* Test-only: skip the "was this my own publish?" decode, so the gate
 * treats every stamp as a peer's. The negative control for
 * file_local_write_cache.sh -- with it set, a purely local write
 * workload must start dropping its own cache. */
static bool cetrafs_file_seq_ignore_owner;
cetrafs_test_param(file_seq_ignore_owner, cetrafs_file_seq_ignore_owner, bool, 0644);
MODULE_PARM_DESC(file_seq_ignore_owner, "TEST ONLY: treat our own file_seq publishes as a peer's");

/* Test-only: ignore file_seq, restoring the pre-fix predicate ("no peer
 * has it open right now" => trust the cache). This is the negative
 * control for the staleness tests: with it set they MUST fail, which is
 * the only thing proving they test anything. Never set in production. */
static bool cetrafs_file_seq_ignore;
cetrafs_test_param(file_seq_ignore, cetrafs_file_seq_ignore, bool, 0644);
MODULE_PARM_DESC(file_seq_ignore, "TEST ONLY: ignore file_seq freshness (reproduces the stale-cache bug)");

/*
 * Test-only: force the foreign-opener verdict true, so a test can exercise
 * the "a peer is present -> read metadata fresh" path deterministically. A
 * real peer's presence cannot be simulated on the loop harness: poking a
 * foreign bit into read_open_nodes is overwritten by this node's OWN open
 * publishing its bit (the publish CAS's forced-fresh read returns the dirty
 * / loop-cached record, not the poke, then ORs our bit over it), and the
 * detection of a real live foreign opener is already covered by
 * read_presence.sh. Same approach as nocaw_force_live_peer / fence_skip_
 * precheck for an equally un-simulable condition.
 */
static bool cetrafs_force_foreign_opener;
cetrafs_test_param(force_foreign_opener, cetrafs_force_foreign_opener, bool, 0644);
MODULE_PARM_DESC(force_foreign_opener, "TEST ONLY: nofilelock metadata reads always treat a peer as present (fresh)");

/*
 * One forced-fresh record read, two answers -- and a reconcile.
 *
 * "Is a peer open?" was never enough on its own. It describes RIGHT
 * NOW, and it is consulted to decide whether a cache filled at some
 * EARLIER time is still good. A peer that wrote this file and closed it
 * is not open, so the old predicate said "trust your cache" about a
 * cache that predates those writes -- and a survivor mapped a VM image
 * through a frozen extent tree while a freshly-mounted node read the
 * same file perfectly. Directories hit the identical wall
 * a day earlier and were given dirent_seq; regular files were left
 * behind.
 *
 * So the same fresh record that answers the presence question also
 * carries file_seq, and a value different from the one our cache was
 * reconciled at means somebody republished this file's layout. The
 * stale tree blocks are dropped THEN, not merely marked suspect: a leaf
 * nobody re-reads during the untrusted window would otherwise survive
 * and be trusted again the moment the gate goes quiet.
 */
/* TEST ONLY: hold the reconcile open, before it drops the tree and again
 * before it settles, so a mark can be driven into each window
 * (tests/kernel/cold_mark_during_reconcile.sh). */
static unsigned int cetrafs_cold_work_stall_ms;
cetrafs_test_param(cold_work_stall_ms, cetrafs_cold_work_stall_ms, uint, 0644);
MODULE_PARM_DESC(cold_work_stall_ms, "TEST ONLY: stall the cold-tree reconcile before its drop and before its settle");

/* TEST ONLY: the next N reconciles fail their record read. */
static unsigned int cetrafs_cold_read_fail;
cetrafs_test_param(cold_read_fail, cetrafs_cold_read_fail, uint, 0644);
MODULE_PARM_DESC(cold_read_fail, "TEST ONLY: the next N cold-tree reconciles cannot read the record");

/* TEST ONLY: a size apply that keeps losing the inode lock counts toward
 * the park's cap and is given up, as before review F-55
 * (tests/kernel/cold_reconcile_size.sh). */
static bool cetrafs_cold_size_park_capped;
cetrafs_test_param(cold_size_park_capped, cetrafs_cold_size_park_capped, bool, 0644);
MODULE_PARM_DESC(cold_size_park_capped, "TEST ONLY: a contended cold size apply is given up after the park's cap");

/*
 * Finish a reconcile the freshness gate could only flag.
 *
 * Runs on the mount's cold_wq (see cetrafs_sb_queue_cold()):
 * no buffer is locked here and no folio is
 * held, which is the whole point -- cetrafs_invalidate_block() takes
 * lock_buffer() unconditionally, and doing that from the gate deadlocked
 * against a leaf the same call stack already held.
 *
 * Until this runs, the inode reads every tree block forced-fresh. That is
 * correct but it is a device round trip per read, so the window has to be
 * milliseconds, not "until someone reopens the file" -- a running VM never
 * reopens its disk.
 */
static void cetrafs_inode_cold_work(struct work_struct *w)
{
    struct cetrafs_inode_info *ci = container_of(w, struct cetrafs_inode_info, cold_work);
    struct inode *inode = &ci->vfs_inode;
    struct super_block *sb = inode->i_sb;
    cetrafs_inode_t *raw;
    int g = cetrafs_tree_cold_begin(ci);
    bool dropped = false, size_pending = false;
    int rret = -ENOMEM;

    if (cetrafs_cold_work_stall_ms)
        msleep(cetrafs_cold_work_stall_ms); /* test-only; see the parameter */
    raw = kmalloc(sizeof(*raw), GFP_NOFS);
    if (raw && cetrafs_cold_read_fail) {
        cetrafs_cold_read_fail--; /* test-only; see the parameter */
        kfree(raw);
        raw = NULL;
    }
    if (raw) {
        cetrafs_invalidate_raw_inode(sb, inode->i_ino);
        rret = cetrafs_read_raw_inode(sb, inode->i_ino, raw);
        if (rret == 0) {
            cetrafs_tree_invalidate_cached(inode, raw);
            dropped = true;
            /* and the size the peer's change left (B-10); a held inode
             * lock is retried from the park like an unreadable record */
            if (cetrafs_inode_apply_size_from_raw(inode, raw) == -EAGAIN) {
                dropped = false;
                rret = -EAGAIN;
                size_pending = true;
            }
        }
        kfree(raw);
    }
    /* Clean pages only -- dirty ones are our own unwritten data. */
    if (inode->i_mapping)
        cetrafs_drop_clean_cache(inode);

    /* Only now is the cache known good again -- and only as of the
     * marks counted at the start: one that landed since is still
     * outstanding, and its own scheduling queued this work again. A
     * reconcile that could not read the record dropped nothing and
     * settles nothing. */
    if (cetrafs_cold_work_stall_ms)
        msleep(cetrafs_cold_work_stall_ms); /* test-only; see the parameter */
    if (dropped) {
        ci->cold_retries = 0;
        cetrafs_tree_cold_settle(ci, g);
        atomic64_inc(&cetrafs_file_cache_reconciles);
    } else if ((rret == -ENOMEM || rret == -EIO || rret == -EAGAIN) && !cetrafs_sb_is_fenced(sb)) {
        /*
         * Nothing was read, so nothing settles -- and nothing else will
         * queue this again: only a NEW mark does, and a running VM never
         * reopens its disk. The tree stayed cold, every tree read
         * forced-fresh, for the life of the open (audit,
         * section 3; tests/kernel/cold_reconcile_retries.sh). Try again
         * shortly, handing our reference to the next run -- for the
         * failures that pass: no memory, or an I/O error short of a stop.
         * A stopped mount refuses every read and a record that is another
         * file now (-ESTALE) or damaged (-EUCLEAN) will not read better,
         * so those stay cold.
         *
         * Not by sleeping here: that held the queue's worker -- the
         * rescuer, under the memory pressure -ENOMEM means -- and retried
         * every 100 ms for as long as the record stayed unreadable. The
         * inode is parked with its reference, the heartbeat tick queues
         * it again (one beat of backoff), and after
         * CETRAFS_COLD_RETRIES_MAX tries it is left cold, said once. An
         * unmount closes the park and drops what is on it.
         */
        /* The size alone still to apply, the record read fine: the
         * inode lock was busy, under reads that may never pause long
         * enough -- a VM's overlapping O_DIRECT reads. That retry has no
         * cap: each is bounded (the apply's trylocks), the record is
         * sound, and giving up left the held fd at the old size for good
         * (review F-55). */
        if (size_pending && !READ_ONCE(cetrafs_cold_size_park_capped)) {
            if (cetrafs_sb_cold_park(sb, &ci->cold_park))
                return;
        } else if (++ci->cold_retries <= CETRAFS_COLD_RETRIES_MAX) {
            if (cetrafs_sb_cold_park(sb, &ci->cold_park))
                return;
        } else {
            pr_warn("cold reconcile: ino=%llu still not reconciled (%d) after %u tries -- its extent tree "
                    "stays uncached (every map reads the device) until the next change\n",
                    (unsigned long long) inode->i_ino, rret, CETRAFS_COLD_RETRIES_MAX);
            ci->cold_retries = 0;
        }
    }
    iput(inode);
}

/* Heartbeat tick: queue the parked reconciles again. Runs inside
 * cetrafs_sb_cold_retry_begin()/_end(), which unmount waits on, so no
 * reference taken from the park is dropped after the mount closed it. */
void cetrafs_lock_retry_cold(struct super_block *sb)
{
    LIST_HEAD(parked);
    struct cetrafs_inode_info *ci, *tmp;

    if (!cetrafs_sb_cold_retry_begin(sb))
        return;
    cetrafs_sb_cold_take(sb, &parked);
    list_for_each_entry_safe(ci, tmp, &parked, cold_park) {
        cetrafs_sb_cold_unpark(sb, &ci->cold_park);
        /* Already pending: a new mark queued it with a reference of its
         * own, so this one is surplus. Closing: nothing runs again. */
        if (!cetrafs_sb_queue_cold(sb, &ci->cold_work))
            iput(&ci->vfs_inode);
    }
    cetrafs_sb_cold_retry_end(sb);
}

/* Unmount: drop the references the park holds (cetrafs_sb_cold_close()). */
void cetrafs_lock_cold_drop_parked(struct super_block *sb, struct list_head *parked)
{
    struct cetrafs_inode_info *ci, *tmp;

    list_for_each_entry_safe(ci, tmp, parked, cold_park) {
        cetrafs_sb_cold_unpark(sb, &ci->cold_park);
        iput(&ci->vfs_inode);
    }
}

/*
 * Distrust this inode's cached extent tree until the reconcile above
 * has dropped it. For a caller that has just applied a record it read
 * fresh -- cetrafs_apply_raw_to_vfs_inode() -- and so knows the device
 * may describe a different tree than the cache does, but may not drop
 * buffers itself (see the comment there).
 */
void cetrafs_inode_mark_tree_cold(struct inode *inode)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);

    cetrafs_tree_mark_cold_ci(ci);
    if (igrab(inode)) {
        if (!cetrafs_sb_queue_cold(inode->i_sb, &ci->cold_work))
            iput(inode);
    }
}

/*
 * This node's held-back tree blocks were dropped because a peer rewrote
 * them (leafdefer.c, cetrafs_deferred_set_current()): what the
 * record shadow carries was built on them, so it goes too -- published,
 * its root would supersede the peer's (audit BC-31). The
 * extent cache and the tree are distrusted until the reconcile reads
 * the peer's map. The stat fields are not touched: they publish as a
 * delta from their baseline, which merges with the peer's.
 */
void cetrafs_lock_tree_superseded(struct inode *inode)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);

    spin_lock(&ci->fd_lock);
    /* class 55: a discard, not a claim to write -- nothing is owed for
     * this shadow any more, so a second caller reading "clean" is right. */
    ci->fd_dirty = false;
    ci->fd_seq++; /* a publish in flight from the old shadow must not clear a newer stage */
    spin_unlock(&ci->fd_lock);
    cetrafs_inode_ext_cache_drop(inode);
    ci->file_seq_cached = U64_MAX;
    cetrafs_inode_mark_tree_cold(inode);
}


/* TEST ONLY: gates take this node's own claim at face value, as before
 * the claim was unwrapped (tests/kernel/late_flush_stale.sh). */
static bool cetrafs_claim_unwrap_off;
cetrafs_test_param(claim_unwrap_off, cetrafs_claim_unwrap_off, bool, 0644);
MODULE_PARM_DESC(claim_unwrap_off, "TEST ONLY: a tree boundary's own stamp claim is not looked through by the gates");

/* The stamp a gate should judge: 'seq' itself, or -- when it is this
 * inode's last claim -- the stamp that claim replaced. */
u64 cetrafs_inode_seq_unwrap(struct inode *inode, u64 seq)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    u64 eff = seq;
    unsigned int i;

    if (!seq || READ_ONCE(cetrafs_claim_unwrap_off))
        return seq;
    spin_lock(&ci->fd_lock);
    for (i = 0; i < CETRAFS_CLAIM_RING; i++)
        if (ci->claims[i].stamp == seq) {
            eff = ci->claims[i].before;
            break;
        }
    spin_unlock(&ci->fd_lock);
    return eff;
}

/* A claim from 'before' to 'claimed' may land. Claiming over a claim of
 * ours keeps what THAT one replaced: a chain of claims unwraps to the
 * last stamp no claim of ours wrote. */
void cetrafs_inode_note_claim(struct inode *inode, u64 before, u64 claimed)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    unsigned int i;

    spin_lock(&ci->fd_lock);
    for (i = 0; i < CETRAFS_CLAIM_RING; i++)
        if (ci->claims[i].stamp && ci->claims[i].stamp == before) {
            before = ci->claims[i].before;
            break;
        }
    ci->claims[ci->claim_next].stamp = claimed;
    ci->claims[ci->claim_next].before = before;
    ci->claim_next = (ci->claim_next + 1) % CETRAFS_CLAIM_RING;
    spin_unlock(&ci->fd_lock);
}

/* A noted claim whose swap definitely did not land: its entry goes, so
 * failures never push a landed claim out of the ring. */
void cetrafs_inode_forget_claim(struct inode *inode, u64 claimed)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    unsigned int i;

    if (!claimed)
        return;
    spin_lock(&ci->fd_lock);
    for (i = 0; i < CETRAFS_CLAIM_RING; i++)
        if (ci->claims[i].stamp == claimed)
            ci->claims[i].stamp = 0;
    spin_unlock(&ci->fd_lock);
}

void cetrafs_inode_claim_lock(struct inode *inode)
{
    cetrafs_tree_claim_lock(inode->i_ino);
}

void cetrafs_inode_claim_unlock(struct inode *inode)
{
    cetrafs_tree_claim_unlock(inode->i_ino);
}

/*
 * The change-stamp half of the gate: compare a forced-fresh record's
 * file_seq with the one this node's cache was reconciled at, and if a
 * PEER moved it, mark the tree cold and schedule the reconcile.
 */
static void cetrafs_inode_note_stamp(struct inode *inode, const cetrafs_inode_t *rawp, u32 my_node_id)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    /* Judged through our own tree claim: a claim over the very stamp
     * we reconciled at is no change of the map (F-71). */
    u64 seq = cetrafs_inode_seq_unwrap(inode, cetrafs_le64(rawp->file_seq));

    if (!cetrafs_file_seq_ignore && seq != ci->file_seq_cached) {
        /* Whose publish is this? Our OWN writeback moves the stamp on
         * every durability boundary, and the cache it leaves behind is
         * correct by construction -- we are the ones who changed the
         * tree. Treating that as a peer's change throws away this
         * file's extent tree and its entire page cache once a second,
         * on the node actually running the VM: I/O collapses to
         * re-reading the LUN continuously, and dmesg says nothing
         * because nothing is failing. Found in testing.
         *
         * Decoded from the stamp rather than tracked, so a publish path
         * that forgets to record what it stamped cannot resurrect it. */
        if (cetrafs_file_seq_ignore_owner ||
            CETRAFS_FILE_SEQ_NODE(seq) != (my_node_id & 0xFFFFu)) {
            /* Only RECORD it. This runs on the per-block path --
             * cetrafs_get_block() and cetrafs_read_tree_bh() both reach
             * here -- and the extent-tree writers hold a leaf buffer
             * LOCKED across their journal write by protocol. Dropping
             * cached blocks from here called lock_buffer() on a buffer
             * this very call stack already held, wedging the task in D
             * state with nothing in dmesg: a VM's I/O simply stopped and
             * even strace could not attach.
             *
             * Nothing is lost by deferring. cetrafs_read_tree_bh() reads
             * FORCED-FRESH whenever this inode is not trusted, and the
             * flag below is what keeps it untrusted -- so every tree
             * block is refetched as it is used, with no blocking work on
             * this path at all. The page cache, which needs a real
             * sweep, is handled at open (a safe context). */
            atomic64_inc(&cetrafs_file_cache_drops);
            cetrafs_tree_mark_cold_ci(ci);
            /* Hand the actual dropping to a context that can take buffer
             * locks. igrab keeps the inode alive across the handoff; if
             * the work is already queued, drop the reference we just
             * took so it stays balanced. */
            if (igrab(inode)) {
                if (!cetrafs_sb_queue_cold(inode->i_sb, &ci->cold_work))
                    iput(inode);
            }
        }
        ci->file_seq_cached = seq;
    }
}

/* Is the record's file_seq the stamp this node's cache was reconciled at
 * (cetrafs_inode_note_stamp())? Then nothing in the file sector moved
 * since: not its size, not its tree, not a peer's write session, which
 * publishes at its close or fsync. Never true with stamps ignored, or
 * before any was noted (U64_MAX). */
bool cetrafs_inode_file_seq_current(struct inode *inode, const cetrafs_inode_t *raw)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);

    if (cetrafs_file_seq_ignore || ci->file_seq_cached == U64_MAX)
        return false;
    return cetrafs_inode_seq_unwrap(inode, cetrafs_le64(raw->file_seq)) == ci->file_seq_cached;
}

/*
 * Does a LIVE node other than us currently have this file open? Routed
 * through cetrafs_lock_foreign_reader_exists(), which reads the on-disk
 * read_open_nodes presence mask FRESH (a peer sets its bit on the device,
 * invisible to our buffer cache otherwise) AND -- crucially -- ignores a
 * bit belonging to a STALE (dead) node, opportunistically clearing it. So
 * a peer that died holding the file open does NOT pin us on the slow fresh
 * path forever: once its row goes stale it is ignored, and the stale bit is
 * cleared so later checks are cheap again. Conservative on error: if we
 * cannot tell (no node id, or the read fails), assume a peer is present and
 * read fresh -- safe, just slow. (Under nofilelock the mask carries writers
 * too, since lock_open publishes them there, so "reader" here means "any
 * opener".)
 */
static bool cetrafs_inode_has_foreign_opener(struct inode *inode, bool inline_reclaim)
{
    struct super_block *sb = inode->i_sb;
    cetrafs_inode_t raw;
    u32 my_node_id;
    bool exists = false;

    if (cetrafs_sb_get_node_id(sb, &my_node_id) != 0)
        return true;

    /* Forced-fresh: a peer publishes on the device, and our buffer cache
     * is exactly what we are here to question. */
    cetrafs_invalidate_raw_inode(sb, inode->i_ino);
    if (cetrafs_read_raw_inode(sb, inode->i_ino, &raw) != 0)
        return true; /* cannot tell -> assume present, read fresh */

    cetrafs_inode_note_stamp(inode, &raw, my_node_id);
    /* TEST ONLY: the presence verdict forced -- after the stamp is
     * noted, as every real verdict's is. Returning before the read, the
     * knob also skipped the stamp, and tests/kernel/nofilelock_coherency.sh's
     * peer change was seen only because a path stat dropped every cache
     * (audit N-32). */
    if (cetrafs_force_foreign_opener)
        return true;

    if (cetrafs_foreign_reader_from_raw_mode(sb, inode->i_ino, &raw, my_node_id, 0, &exists,
                                             inline_reclaim ? CETRAFS_READER_RECLAIM_FILL : CETRAFS_READER_DEFER) != 0)
        return true;
    return exists;
}

/*
 * The two once-a-second verdict caches (the foreign-opener verdict and
 * the reader's stamp check) publish one word each: the generation the
 * fill read before going to the device, a valid bit, and the verdict.
 * One release store, so nothing can see "valid" ahead of the verdict it
 * belongs to (arm64 reorders plain stores), and one generation, so a fill
 * that read the device before an invalidation is never current after it.
 * They used to be separate plain bools, cleared by the invalidation and
 * set by the fill, and a fill already in flight set them again with a
 * verdict read before it -- for evict, truncate and punch, whose
 * decisions free blocks (N8;
 * tests/kernel/verdict_expiry_fences_fill.sh).
 */
static unsigned int cetrafs_verdict_fill_stall_ms;
cetrafs_test_param(verdict_fill_stall_ms, cetrafs_verdict_fill_stall_ms, uint, 0644);
MODULE_PARM_DESC(verdict_fill_stall_ms,
                 "TEST ONLY: pause the next foreign-opener verdict fill between its device read and its publish");

#define CETRAFS_VERDICT_GEN_MASK (ULONG_MAX >> 2)

static unsigned long cetrafs_verdict_word(unsigned int gen, bool verdict)
{
    return (((unsigned long) gen & CETRAFS_VERDICT_GEN_MASK) << 2) | 2UL | (verdict ? 1UL : 0UL);
}

static bool cetrafs_verdict_current(struct cetrafs_inode_info *ci, unsigned long word)
{
    return (word & 2UL) &&
           (word >> 2) == ((unsigned long) (unsigned int) atomic_read(&ci->verdict_gen) & CETRAFS_VERDICT_GEN_MASK);
}

/*
 * A word is trusted only with the time of the fill that published it, and
 * the two are separate stores. The fill used to store the time first: a
 * lockless reader in between paired the PREVIOUS fill's word -- its
 * generation still current, since a peer's open bumps nothing here --
 * with the new time, and took an arbitrarily old "no foreign opener" as
 * read this second (N-20). So the word goes first and
 * the time is the release store; a reader loads the time first. A reader
 * that sees the new time sees the new word or a later one; one that
 * sees the old time judges by it, and an old time is only ever a reason
 * to read the device again (tests/kernel/verdict_publish_order.sh).
 */
static unsigned int cetrafs_verdict_publish_stall_ms;
cetrafs_test_param(verdict_publish_stall_ms, cetrafs_verdict_publish_stall_ms, uint, 0644);
MODULE_PARM_DESC(verdict_publish_stall_ms, "TEST ONLY: pause the next verdict fill between its two publishing stores");
static bool cetrafs_verdict_time_first;
cetrafs_test_param(verdict_time_first, cetrafs_verdict_time_first, bool, 0644);
MODULE_PARM_DESC(verdict_time_first, "TEST ONLY: publish a verdict's time before its word, as before audit N-20");

static void cetrafs_verdict_publish_stall(void)
{
    unsigned int ms;

    if (!READ_ONCE(cetrafs_verdict_publish_stall_ms))
        return;
    ms = cetrafs_test_take(cetrafs_verdict_publish_stall_ms); /* test-only, one fill */
    if (ms)
        msleep(ms);
}

static void cetrafs_verdict_publish(unsigned long *wordp, unsigned long *checkedp, unsigned long word,
                                    unsigned long now)
{
    if (READ_ONCE(cetrafs_verdict_time_first)) {
        WRITE_ONCE(*checkedp, now);
        cetrafs_verdict_publish_stall();
        smp_store_release(wordp, word);
        return;
    }
    WRITE_ONCE(*wordp, word);
    cetrafs_verdict_publish_stall();
    smp_store_release(checkedp, now);
}

/* The word in *wordp, if it is current and its fill read the device
 * within the second before 'now'. */
static bool cetrafs_verdict_trusted(struct cetrafs_inode_info *ci, unsigned long *wordp, unsigned long *checkedp,
                                    unsigned long now, unsigned long *word)
{
    unsigned long checked;

    if (READ_ONCE(cetrafs_verdict_time_first)) {
        *word = smp_load_acquire(wordp);
        checked = READ_ONCE(*checkedp);
    } else {
        checked = smp_load_acquire(checkedp);
        *word = smp_load_acquire(wordp); /* and before the generation read */
    }
    return cetrafs_verdict_current(ci, *word) && !time_after(now, checked + HZ);
}

static void cetrafs_verdicts_invalidate(struct cetrafs_inode_info *ci)
{
    atomic_inc(&ci->verdict_gen);
    smp_mb__after_atomic(); /* ordered before whatever the invalidator reads next */
}

/*
 * Forget the cached verdicts below, so the next freshness check reads the
 * record from the device -- and notes a peer's file_seq, which marks the
 * tree cold and sends the leaf reads fresh (CLAUDE.md rule 10).
 *
 * For the paths whose decision is DESTRUCTIVE: evict, truncate and punch
 * free the blocks their extent leaves name. A second-old "no peer has it
 * open" is fine for mapping a read; for freeing it is the wrong sign of
 * staleness (rule 6) -- a peer's session inside that second can have
 * changed a leaf this node still has cached, and freeing from the old
 * leaf frees blocks that are not this file's any more (audit L6). One
 * record read per operation, never per block.
 */
void cetrafs_lock_expire_verdicts(struct inode *inode)
{
    cetrafs_verdicts_invalidate(CETRAFS_I(inode));
}

/* TEST ONLY: refill without the single-flight lock, as before audit M-11:
 * every task that finds the verdict expired reads the device itself
 * (tests/kernel/verdict_refill_single_flight.sh, the control). */
static bool cetrafs_verdict_fill_unlocked;
cetrafs_test_param(verdict_fill_unlocked, cetrafs_verdict_fill_unlocked, bool, 0644);
MODULE_PARM_DESC(verdict_fill_unlocked, "TEST ONLY: every task that finds the foreign-opener verdict expired refills it");

/* TEST ONLY: a verdict fill fences and clears a stale peer's reader bit
 * inline, as before audit M-11 (the control for the no-fence check). */
static bool cetrafs_verdict_fill_reclaims;
cetrafs_test_param(verdict_fill_reclaims, cetrafs_verdict_fill_reclaims, bool, 0644);
MODULE_PARM_DESC(verdict_fill_reclaims, "TEST ONLY: a foreign-opener verdict fill fences a stale peer on the I/O path");

/*
 * Rate-limited wrapper: re-read the presence mask at most once per second
 * per inode and cache the verdict. The hot path (metadata read per I/O)
 * then costs a jiffies compare and a cached bool, not a device read --
 * which is the whole point, since under nofilelock this gates whether a
 * VM's every block I/O re-reads the extent tree from the LUN.
 */

/* A cached word that may be trusted now: current, and read within a second. */
static bool cetrafs_verdict_current_recent(struct cetrafs_inode_info *ci, unsigned long now, unsigned long *word)
{
    return cetrafs_verdict_trusted(ci, &ci->foreign_open_word, &ci->foreign_open_checked, now, word);
}

/*
 * The refill is single-flight (audit M-11). Before, every task on an
 * expired verdict read the device itself, all at once, so a QD-32 writer
 * paid one round trip per second per open image in parallel, and the fill
 * that found a stale peer fenced it from the I/O path.
 *
 * Staleness direction (CLAUDE.md rules 6 and 10): the cached "no foreign
 * opener" answer is the dangerous one -- a peer that opened in the last
 * second is invisible to it, and the writer then trusts a cache a peer may
 * have changed. So a waiter never uses an EXPIRED word, and never borrows
 * the word of a fill it did not wait for. It takes the lock, and the word
 * it then finds is either a current verdict within the second (published by
 * the fill it waited on, whose gen read came before the device read and is
 * still the current gen -- so no invalidation sits between that read and
 * the waiter's use), or it is not, and the waiter fills itself. A verdict
 * invalidated while the fill was in flight is never current, so an
 * invalidator's destructive check cannot be served the pre-invalidation
 * answer (tests/kernel/verdict_expiry_fences_fill.sh still holds).
 *
 * The fill itself never fences: a stale peer's bit counts as a reader, the
 * verdict says "present" (the conservative answer -- fresh reads), and the
 * reclaim is queued for the heartbeat. A stale bit is never counted as
 * absent, so the only cost of deferring it is a window of fresh reads.
 */
bool cetrafs_inode_foreign_opener_cached(struct inode *inode)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    unsigned long word;
    bool locked = !READ_ONCE(cetrafs_verdict_fill_unlocked);
    unsigned long now;
    unsigned int gen;
    bool v;

    if (cetrafs_verdict_current_recent(ci, jiffies, &word))
        return word & 1;

    if (locked) {
        mutex_lock(&ci->verdict_fill_lock);
        if (cetrafs_verdict_current_recent(ci, jiffies, &word)) {
            mutex_unlock(&ci->verdict_fill_lock);
            return word & 1;
        }
    }
    now = jiffies;
    gen = atomic_read_acquire(&ci->verdict_gen); /* BEFORE the device read */
    v = cetrafs_inode_has_foreign_opener(inode, READ_ONCE(cetrafs_verdict_fill_reclaims));
    atomic64_inc(&cetrafs_verdict_fills);
    if (READ_ONCE(cetrafs_verdict_fill_stall_ms)) {
        unsigned int ms = cetrafs_test_take(cetrafs_verdict_fill_stall_ms); /* test-only, one fill */

        if (ms)
            msleep(ms);
    }
    cetrafs_verdict_publish(&ci->foreign_open_word, &ci->foreign_open_checked, cetrafs_verdict_word(gen, v), now);
    if (locked)
        mutex_unlock(&ci->verdict_fill_lock);
    return v;
}

/*
 * Test-only. Each disables one half of what makes suspension safe, so the
 * tests asserting that safety can be shown to actually discriminate --
 * flip the knob and the test must fail.
 */
static bool cetrafs_lock_suspend_skip_publish;
cetrafs_test_param(lock_suspend_skip_publish, cetrafs_lock_suspend_skip_publish, bool, 0644);
MODULE_PARM_DESC(lock_suspend_skip_publish,
                 "TEST ONLY: suspend without publishing presence (reproduces the invisible-writer bug: "
                 "a peer's unlink or scrub frees blocks under a live writer)");

static bool cetrafs_lock_suspend_skip_gate;
cetrafs_test_param(lock_suspend_skip_gate, cetrafs_lock_suspend_skip_gate, bool, 0644);
MODULE_PARM_DESC(lock_suspend_skip_gate,
                 "TEST ONLY: suspend without draining this node's writers, and let them keep writing "
                 "(reproduces two writers after a handoff)");

static bool cetrafs_lock_suspend_trust_cache;
cetrafs_test_param(lock_suspend_trust_cache, cetrafs_lock_suspend_trust_cache, bool, 0644);
MODULE_PARM_DESC(lock_suspend_trust_cache,
                 "TEST ONLY: keep trusting cached metadata while suspended (reproduces the frozen "
                 "extent-tree bug)");

/*
 * Does *this* node currently have 'inode' open for write (i.e. is it the
 * live holder of the cross-node exclusive lock right now, locally)?
 *
 * Exposed for dir.c's cetrafs_d_revalidate(), which refreshes an already-
 * cached positive dentry's stat fields from a fresh disk read on every
 * lookup (see its own comment) -- but must never do that while
 * *this* node is the one actively writing the file: its in-core i_size/
 * mtime/etc. are ahead of whatever is currently durable on disk, and
 * blindly overwriting them with a stale on-disk snapshot would regress
 * this node's own in-flight write, the exact regression inode.c's
 * cetrafs_apply_raw_to_vfs_inode() callers have always had to guard
 * against. Unlike that guard's old mtime-comparison approach, this one
 * doesn't miss metadata-only changes that don't bump mtime (chmod,
 * truncate, link's nlink bump) -- it's also strictly simpler and more
 * directly tied to the actual invariant that matters: whether a local
 * writer is mid-flight, not when the disk last happened to change.
 */
/*
 * Does this node hold the file's cross-node EXCLUSIVE write lock right
 * now? Default lock mode only: there the lock is on the device, claimed
 * by an open before it counts as a writer (cetrafs_lock_open()), and given
 * back only after the last writer's count reached zero or under a suspend
 * that holds inode_lock and invalidate_lock from its own boundary until
 * lock_suspended is set (cetrafs_lock_suspend()). A caller holding
 * invalidate_lock (shared will do) therefore gets an answer that stays
 * true until it lets go. Never the nofilelock presence verdict of
 * cetrafs_lock_held_for_write_locally(): "no peer has it open" is not a
 * lock (CLAUDE.md rule 10). Losing the lock to a fence is not seen here:
 * the boundary's fence witness (F-8) runs before it writes.
 */
bool cetrafs_lock_writer_exclusive(struct inode *inode)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);

    return cetrafs_sb_file_lock_enabled(inode->i_sb) && !READ_ONCE(ci->lock_suspended) &&
           atomic_read(&ci->lock_writer_count) > 0 && !cetrafs_tree_is_cold(ci) && !cetrafs_sb_is_fenced(inode->i_sb);
}

bool cetrafs_lock_held_for_write_locally(struct inode *inode)
{
    /* The premise every caller builds on is "no peer can be modifying this
     * file, so a cached extent-tree/record read is authoritative and the
     * lookup-time refresh can be skipped."
     *
     * Default lock ON: that premise is exactly "we hold the file's
     * cross-node exclusive lock" -- lock_writer_count > 0.
     *
     * nofilelock: there is no exclusive lock, so the premise instead is "we
     * are the SOLE node with this file open". While that holds, no peer can
     * touch it and the cache is correct AND fast (the steady-state VM case).
     * The instant a peer also opens it -- a live-migration handoff, where a
     * stale cached extent map would send the guest's I/O to the wrong blocks
     * and corrupt the image -- we must read metadata fresh. That peer's
     * presence is published in read_open_nodes (lock_open below publishes
     * writers too under nofilelock), checked here at most once/sec. This is
     * what lets nofilelock be both correct across a handoff and fast the
     * 99.9% of the time there is only one node. It does NOT serialise two
     * nodes writing at once -- that remains the upper layer's job. */
    /* ...unless this node has SUSPENDED that lock on request while
     * keeping the file open (cetrafs_lock_suspend()). lock_writer_count
     * is still positive -- the VM has its fd -- but the lock is gone from
     * the record and a peer may be writing. Inferring ownership from the
     * writer count is exactly what stops being true there, so fall
     * through to the nofilelock logic, which asks the device. */
    /* The writer's answer still asks whether the tree is cold. The open
     * that made us the writer marks it when it applies a peer's record,
     * and settles it before returning -- but a mark it did not cover
     * (one landing during its reconcile) must not be trusted away just
     * because we hold the lock now. Free when nothing is outstanding:
     * two atomic reads. */
    if (cetrafs_sb_file_lock_enabled(inode->i_sb) &&
        (cetrafs_lock_suspend_trust_cache || !READ_ONCE(CETRAFS_I(inode)->lock_suspended)))
        return atomic_read(&CETRAFS_I(inode)->lock_writer_count) > 0 && !cetrafs_tree_is_cold(CETRAFS_I(inode));

    if (cetrafs_inode_foreign_opener_cached(inode))
        return false;
    /* Checked AFTER the gate, which is what sets it. */
    return !cetrafs_tree_is_cold(CETRAFS_I(inode));
}

/*
 * file.c's non-blocking I/O: may this file be mapped from memory alone?
 * The default mode's answer of cetrafs_lock_held_for_write_locally() --
 * this node holds the file's lock, not suspended, the tree not cold --
 * and nothing else: under nofilelock, or with the lock suspended, the
 * answer asks the device (cetrafs_inode_foreign_opener_cached()), which a
 * non-blocking caller may not wait for.
 */
bool cetrafs_lock_writer_cache_warm(struct inode *inode)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);

    return cetrafs_sb_file_lock_enabled(inode->i_sb) && !READ_ONCE(ci->lock_suspended) &&
           atomic_read(&ci->lock_writer_count) > 0 && !cetrafs_tree_is_cold(ci);
}

static bool cetrafs_read_trust_off;
cetrafs_test_param(read_trust_off, cetrafs_read_trust_off, bool, 0644);
MODULE_PARM_DESC(read_trust_off, "TEST ONLY: readers re-read the record per block (the pre-fix behaviour)");

/* TEST ONLY: a local defrag pin makes readers read the tree from the
 * device, as before 2026-11-19 (tests/kernel/read_trust_defrag_pin.sh). */
static bool cetrafs_read_trust_defrag_defers;
cetrafs_test_param(read_trust_defrag_defers, cetrafs_read_trust_defrag_defers, bool, 0644);
MODULE_PARM_DESC(read_trust_defrag_defers, "TEST ONLY: a local defrag pin makes readers re-read the tree from the device");

/* TEST ONLY: with a local writer the reader's cache question gets the
 * write lock's answer, as before audit B-12. */
bool cetrafs_read_trust_writer_defers;
cetrafs_test_param(read_trust_writer_defers, cetrafs_read_trust_writer_defers, bool, 0644);
MODULE_PARM_DESC(read_trust_writer_defers, "TEST ONLY: a local writer makes readers ask the write lock's question");

static bool cetrafs_read_trust_ignore_stamp;
cetrafs_test_param(read_trust_ignore_stamp, cetrafs_read_trust_ignore_stamp, bool, 0644);
MODULE_PARM_DESC(read_trust_ignore_stamp, "TEST ONLY: readers trust their cache without the file_seq check");

/* false: the record could not be read, so nothing is known -- the
 * caller must not trust its cache for this read. */
static bool cetrafs_inode_read_stamp_check(struct inode *inode)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    struct super_block *sb = inode->i_sb;
    unsigned long now = jiffies, word;
    cetrafs_inode_t *raw;
    u32 my_node_id;

    bool ok = false;

    bool locked = !READ_ONCE(cetrafs_verdict_fill_unlocked);

    if (cetrafs_read_trust_ignore_stamp)
        return true;
    if (cetrafs_verdict_trusted(ci, &ci->read_seq_word, &ci->read_seq_checked, now, &word))
        return true;
    /* Single-flight, as the foreign-opener fill (audit M-11): one task
     * reads the record, the rest take the word it publishes -- only a
     * current one, read within the second, never an expired one. */
    if (locked) {
        mutex_lock(&ci->verdict_fill_lock);
        now = jiffies;
        if (cetrafs_verdict_trusted(ci, &ci->read_seq_word, &ci->read_seq_checked, now, &word)) {
            mutex_unlock(&ci->verdict_fill_lock);
            return true;
        }
    }
    /* Off the stack: this is reached from deep in the read path, and
     * the record is 652 bytes (see the open path's FRAME_WARN note). */
    raw = kmalloc(sizeof(*raw), GFP_NOFS);
    if (raw && cetrafs_sb_get_node_id(sb, &my_node_id) == 0) {
        unsigned int gen = atomic_read_acquire(&ci->verdict_gen); /* BEFORE the device read */

        cetrafs_invalidate_raw_inode(sb, inode->i_ino);
        if (cetrafs_read_raw_inode(sb, inode->i_ino, raw) == 0) {
            cetrafs_inode_note_stamp(inode, raw, my_node_id);
            atomic64_inc(&cetrafs_read_stamp_fills);
            if (READ_ONCE(cetrafs_verdict_fill_stall_ms)) {
                unsigned int ms = cetrafs_test_take(cetrafs_verdict_fill_stall_ms); /* test-only, one fill */

                if (ms)
                    msleep(ms);
            }
            cetrafs_verdict_publish(&ci->read_seq_word, &ci->read_seq_checked, cetrafs_verdict_word(gen, false),
                                    now);
            ok = true;
        }
    }
    kfree(raw);
    if (locked)
        mutex_unlock(&ci->verdict_fill_lock);
    return ok;
}

static bool cetrafs_alloc_trust_off;
cetrafs_test_param(alloc_trust_off, cetrafs_alloc_trust_off, bool, 0644);
MODULE_PARM_DESC(alloc_trust_off, "TEST ONLY: an allocating mapping in the migration window re-reads the tree");

/* TEST ONLY: trust the tree without reading the fresh record's stamp --
 * what the trust would be without its gate (alloc_window_reads.sh, case 2). */
static bool cetrafs_alloc_trust_ignore_stamp;
cetrafs_test_param(alloc_trust_ignore_stamp, cetrafs_alloc_trust_ignore_stamp, bool, 0644);
MODULE_PARM_DESC(alloc_trust_ignore_stamp, "TEST ONLY: the window's allocating mapping ignores a peer's file_seq");

/* Allocating mappings in the window that found the tree cold and walked
 * it from the device (procfs alloc_trust_cold). */
atomic64_t cetrafs_alloc_trust_cold = ATOMIC64_INIT(0);

/*
 * May an ALLOCATING mapping in the migration window -- a peer in the
 * file, nofilelock -- trust this node's cached extent tree, given the
 * record 'fresh' it has just read from the device in this very call?
 *
 * The writer's own question (cetrafs_lock_held_for_write_locally())
 * answers no for the whole window, and every write into a hole re-read
 * the record and then every tree block on the way to it from the device
 * (audit B-12). Presence is the wrong gate here (rule 10);
 * the change stamp is the right one: every publish of a tree change
 * stamps file_seq, so a fresh record whose stamp is no peer's newer one
 * says the tree this node holds is the tree on the device. A foreign
 * stamp marks the tree cold (cetrafs_inode_note_stamp()), and cold sends
 * the walk to the device until the reconcile. The record stays fresh
 * per call -- the check sits next to the decision it feeds (rule 15) --
 * only the tree blocks under it are taken from the cache. A peer writing
 * the file at the same moment is two writers, which nofilelock leaves to
 * the layer above, fresh tree or not.
 */
bool cetrafs_lock_alloc_tree_trusted(struct inode *inode, const cetrafs_inode_t *fresh)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    u32 my_node_id;

    if (READ_ONCE(cetrafs_alloc_trust_off) || !S_ISREG(inode->i_mode) || READ_ONCE(ci->defrag_pinned))
        return false;
    if (cetrafs_sb_get_node_id(inode->i_sb, &my_node_id))
        return false;
    if (READ_ONCE(cetrafs_alloc_trust_ignore_stamp))
        return true; /* test-only; see the parameter */
    cetrafs_inode_note_stamp(inode, fresh, my_node_id);
    if (cetrafs_tree_is_cold(ci)) {
        atomic64_inc(&cetrafs_alloc_trust_cold);
        return false;
    }
    return true;
}

/*
 * May a READ trust this node's cached record and extent tree?
 *
 * Not the write lock's question. cetrafs_lock_held_for_write_locally()
 * asks whether anybody else can be changing the file, because a writer
 * that maps through a stale tree allocates over a peer's extents and
 * publishes the result. A reader publishes nothing: the worst a stale
 * map can do is send it to blocks the file USED to have there. That is
 * harmless exactly when those blocks cannot have been given to anybody
 * else, and they cannot: this node's read-open is published in
 * read_open_nodes, and every path that frees a file's blocks refuses
 * while a live peer is in it -- unlink, rename-replace and evict
 * (dir.c, super_ops.c), truncate and punch (cetrafs_setattr(),
 * cetrafs_fallocate()), and defrag (cetrafs_lock_defrag_begin()). What
 * is left to a peer is writing blocks the file already has and adding
 * new ones, so a stale map reads old contents or zeroes -- what a read
 * racing a write on another host gets anyway, page cache included.
 *
 * Asking the write lock's question here instead put a forced-fresh
 * record read in front of every 4 KiB a reader mapped, holes included:
 * a read-only open read at ~10 MB/s on an iSCSI LUN against ~100 MB/s
 * read-write, and a VM's qcow2 backing file is opened read-only.
 *
 * Staleness stays bounded by a CHANGE STAMP (rule 10), not by time
 * alone: once a second, and at the first read after every open, the
 * record is read fresh and a peer's file_seq marks the tree cold, which
 * sends every read fresh until the reconcile has dropped the old tree
 * and the clean pages built from it.
 *
 * Where the write lock already answers yes
 * (cetrafs_lock_held_for_write_locally()) that answer stands. Past it, a
 * local writer does not change the reader's answer: see the body.
 */
bool cetrafs_lock_read_cache_trusted(struct inode *inode)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);

    if (cetrafs_lock_held_for_write_locally(inode))
        return true;
    if (cetrafs_read_trust_off || !S_ISREG(inode->i_mode))
        return false;
    /*
     * A writer here used to make the write lock's answer stand -- a scope
     * kept when the reader's trust was introduced, not a safety argument.
     * Past the write lock's own "yes" (sole opener, lock held) it is
     * reached only when a peer is in the file or the lock is suspended:
     * the migration window, where the guest on this node reads and
     * overwrites at full rate while every mapping re-read the record and
     * the tree from the device (audit B-12). The reader's
     * argument holds with a local writer as well: a peer cannot free or
     * move a block while this node is in the file, and this node's own
     * frees and moves run under invalidate_lock exclusively, which a
     * mapping excludes.
     *
     * The local defrag pin is the same case: each step relocates and
     * edits the tree holding inode_lock and invalidate_lock exclusively,
     * and every reader's mapping holds one of them -- readahead and
     * read_folio invalidate_lock shared, an O_DIRECT read inode_lock
     * (DIO_LOCKING), which the step's drain also waits out. Between
     * steps the cache holds this node's own newest tree. Distrusting it
     * made every 4 KiB a reader mapped walk the tree from the device for
     * the whole pass, and the reader's readahead, holding invalidate_lock
     * shared across that crawl, kept the pass from its next step: a
     * buffered read of a fragmented image stalled for minutes behind the
     * janitor (two-node direct-write, 2026-11-19;
     * tests/kernel/read_trust_defrag_pin.sh).
     */
    if ((READ_ONCE(cetrafs_read_trust_defrag_defers) && READ_ONCE(ci->defrag_pinned)) ||
        (READ_ONCE(cetrafs_read_trust_writer_defers) && atomic_read(&ci->lock_writer_count) > 0))
        return false;

    /* Under nofilelock the predicate above has just run the stamp check
     * itself (cetrafs_inode_foreign_opener_cached()); asking again
     * would only add a device read. */
    if (cetrafs_sb_file_lock_enabled(inode->i_sb) && !cetrafs_inode_read_stamp_check(inode))
        return false;
    return !cetrafs_tree_is_cold(ci);
}

/*
 * May this node skip revalidating the cached IDENTITY of 'inode' -- its
 * generation, and so its type and ops?
 *
 * NOT the same question as cetrafs_lock_held_for_write_locally(), which
 * asks whether cached CONTENT is trustworthy and runs per block in
 * cetrafs_get_block() and cetrafs_read_tree_bh(). Conflating them costs
 * both ways:
 *
 *  - Under nofilelock the content predicate is "no peer has it open",
 *    which a file open on NO node satisfies trivially. Used for
 *    identity it trusts a closed file's cached inode forever and skips
 *    the generation check that detects inode-number reuse -- a peer
 *    deletes a 3 GiB file, reuses inode 3 for a directory, and two
 *    nodes keep reporting a 3 GiB regular file.
 *
 *  - Requiring a local open in the SHARED predicate fixes that but puts
 *    a device round trip back on the per-block path for any file with
 *    no local open, which is exactly what those two paths avoid.
 *
 * So identity is revalidated only at LOOKUP, which is cold, and there
 * we insist this node holds the file open. The hot paths keep the
 * looser question.
 */
bool cetrafs_lock_identity_cache_trusted(struct inode *inode)
{
    /* Suspended: same correction as the content predicate above. */
    if (cetrafs_sb_file_lock_enabled(inode->i_sb) &&
        (cetrafs_lock_suspend_trust_cache || !READ_ONCE(CETRAFS_I(inode)->lock_suspended)))
        return atomic_read(&CETRAFS_I(inode)->lock_writer_count) > 0;
    if (atomic_read(&CETRAFS_I(inode)->lock_local_open_count) <= 0)
        return false;
    return !cetrafs_inode_foreign_opener_cached(inode);
}

/* TEST ONLY: fail the next lock clear, as a CAS the device refused
 * would (tests/kernel/flock_clear_fails.sh). */
static bool cetrafs_flock_clear_fail_once;
cetrafs_test_param(flock_clear_fail_once, cetrafs_flock_clear_fail_once, bool, 0644);
MODULE_PARM_DESC(flock_clear_fail_once, "TEST ONLY: fail the next on-disk lock clear with -EIO");

/* Clear the on-disk lock we hold -- shared by the ordinary last-writer
 * close and defrag_end below. Stats are not stamped here: they publish
 * through the file-sector CAS (v0x0005). One atomic compare-and-swap: it only
 * clears a record that still shows OUR exclusive claim, so a lock that
 * was meanwhile reclaimed from us (stale-peer steal) is left alone
 * instead of being blindly stomped. Caller holds ci->lock_mutex. */
static int cetrafs_lock_clear_on_disk(struct inode *inode)
{
    struct super_block *sb = inode->i_sb;
    struct cetrafs_lock_cas_ctx ctx = {.claim = false};
    cetrafs_inode_t raw;
    int ret;

    if (READ_ONCE(cetrafs_flock_clear_fail_once) && cetrafs_test_take(cetrafs_flock_clear_fail_once)) {
        pr_err("lock clear: ino=%llu failed: -5 (test injection)\n", (unsigned long long) inode->i_ino);
        return -EIO;
    }
    ret = cetrafs_sb_get_node_id(sb, &ctx.my_node_id);
    if (!ret)
        ret = cetrafs_read_raw_inode(sb, inode->i_ino, &raw);
    if (!ret) {
        ctx.generation = cetrafs_inode_get_generation(inode);
        ret = cetrafs_lock_cas(inode->i_sb, inode->i_ino, &ctx, &raw);
    }
    if (ret < 0)
        pr_err("lock clear: ino=%llu failed: %d\n", (unsigned long long) inode->i_ino, ret);
    return ret < 0 ? ret : 0;
}

/*
 * ---- default-mount lock suspension (flock(LOCK_UN) / flock(LOCK_EX)) ----
 *
 * Everything is locked by default; a file is unlocked only on request and
 * only for as long as the request lasts. That is strictly safer than
 * nofilelock, which removes the lock from every file on every node
 * permanently in order to permit an operation that is per-file and lasts
 * seconds.
 *
 * The lock surrendered here is the SAME on-disk lock a write-open claims
 * -- same record fields, same CAS -- so there is no new primitive and no
 * format change: CETRAFS_LOCK_NONE is already "unlocked".
 *
 * THE INVARIANT: while suspended, this inode must be indistinguishable
 * from a nofilelock inode, on the device and in core. On the device that
 * means our bit in read_open_nodes, which a default-mount writer does not
 * otherwise set (cetrafs_lock_open() skips the publish for exactly that
 * case, because the lock normally marks us). Without it the file reads as
 * lock_mode=NONE, read_open_nodes=0 -- byte-identical to a file nobody
 * has open -- to unlink, rename, link, truncate, setxattr, evict and the
 * scrub's orphan reclaim, every one of which then feels free to destroy
 * it while our writer is mid-I/O. In core it means both cache predicates
 * take the nofilelock branch, or we map the guest's I/O through an extent
 * tree the peer has since rewritten.
 */

/*
 * Publish / withdraw this node in read_open_nodes for the suspension
 * path, through the same read_opener_count protocol cetrafs_lock_open()
 * and _release() use for readers (and for nofilelock writers). Going via
 * the counter rather than straight to the CAS is load-bearing: a local
 * reader of the same file may hold the bit too, and whoever takes the
 * count to zero is the only one that may clear it.
 *
 * Caller holds lock_mutex.
 */
static int cetrafs_lock_presence_get(struct inode *inode)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    struct super_block *sb = inode->i_sb;
    cetrafs_inode_t raw;
    u32 my_node_id;
    int ret;

    if (atomic_inc_return(&ci->read_opener_count) != 1)
        return 0; /* already published by a local opener */

    ret = cetrafs_sb_get_node_id(sb, &my_node_id);
    if (!ret)
        ret = cetrafs_read_raw_inode(sb, inode->i_ino, &raw);
    if (!ret) {
        struct cetrafs_lock_cas_ctx rctx = {
            .my_node_id = my_node_id,
            .generation = cetrafs_inode_get_generation(inode),
            .reader_op = CETRAFS_READER_SET,
        };

        ret = cetrafs_lock_cas(inode->i_sb, inode->i_ino, &rctx, &raw);
        if (ret > 0)
            ret = 0; /* bit already set -- nothing to do, not a failure */
    }
    if (ret < 0)
        atomic_dec(&ci->read_opener_count);
    return ret;
}

/* TEST ONLY, one-shot: the next clear of this node's suspended-writer
 * mark fails (tests/kernel/suspend_mark_retry.sh). */
static bool cetrafs_suspend_unmark_fail_once;
cetrafs_test_param(suspend_unmark_fail_once, cetrafs_suspend_unmark_fail_once, bool, 0644);
MODULE_PARM_DESC(suspend_unmark_fail_once, "TEST ONLY: fail the next clear of the suspended-writer mark");

/*
 * Mark (or unmark) this node's presence bit as a suspended WRITER in
 * suspended_writer_nodes. The access rule tells a handoff's source from
 * a reader by it: the destination may claim past the first, never past
 * the second. Caller holds lock_mutex; the presence bit is already set.
 */
static int cetrafs_lock_suspend_mark(struct inode *inode, bool set)
{
    struct super_block *sb = inode->i_sb;
    cetrafs_inode_t raw;
    u32 my_node_id;
    int ret;

    if (!set && cetrafs_suspend_unmark_fail_once) {
        cetrafs_suspend_unmark_fail_once = false;
        return -EIO;
    }
    ret = cetrafs_sb_get_node_id(sb, &my_node_id);
    if (!ret)
        ret = cetrafs_read_raw_inode(sb, inode->i_ino, &raw);
    if (!ret) {
        struct cetrafs_lock_cas_ctx rctx = {
            .my_node_id = my_node_id,
            .generation = cetrafs_inode_get_generation(inode),
            .reader_op = set ? CETRAFS_SUSPEND_SET : CETRAFS_SUSPEND_CLEAR,
        };

        ret = cetrafs_lock_cas(inode->i_sb, inode->i_ino, &rctx, &raw);
        if (ret > 0)
            ret = 0; /* already so */
    }
    return ret;
}

/* Set or clear this node's bit in write_open_nodes (nofilelock). Caller
 * holds lock_mutex; a SET needs the presence bit already set. */
static int cetrafs_lock_writer_mark(struct inode *inode, bool set)
{
    struct super_block *sb = inode->i_sb;
    cetrafs_inode_t raw;
    u32 my_node_id;
    int ret;

    ret = cetrafs_sb_get_node_id(sb, &my_node_id);
    if (!ret)
        ret = cetrafs_read_raw_inode(sb, inode->i_ino, &raw);
    if (!ret) {
        struct cetrafs_lock_cas_ctx rctx = {
            .my_node_id = my_node_id,
            .generation = cetrafs_inode_get_generation(inode),
            .reader_op = set ? CETRAFS_WRITER_SET : CETRAFS_WRITER_CLEAR,
        };

        ret = cetrafs_lock_cas(inode->i_sb, inode->i_ino, &rctx, &raw);
        if (ret > 0)
            ret = 0; /* already so */
    }
    return ret;
}

static void cetrafs_lock_presence_put(struct inode *inode)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);

    if (atomic_dec_return(&ci->read_opener_count) != 0)
        return; /* a local opener still needs the bit */
    cetrafs_lock_presence_withdraw(inode);
}

/*
 * The heartbeat's pass over presence bits this node could not withdraw
 * (cetrafs_lock_presence_withdraw()). Each is withdrawn again if no
 * local opener needs it now -- under lock_mutex, which every publish
 * and withdraw of the bit takes -- or dropped if one does (its own last
 * close withdraws it). A file deleted or its number reused is cleared
 * on the record by generation, or found to be another file's and left.
 */
void cetrafs_lock_retry_presence(struct super_block *sb)
{
    struct cetrafs_nsrel_pending pend[CETRAFS_PRESENCE_DEFERRED_MAX];
    u32 n, i, my_node_id;

    n = cetrafs_sb_presence_take_deferred(sb, pend, ARRAY_SIZE(pend));
    if (!n)
        return;
    if (cetrafs_sb_get_node_id(sb, &my_node_id)) {
        for (i = 0; i < n; i++)
            cetrafs_sb_presence_defer(sb, pend[i].ino, pend[i].generation);
        return;
    }
    for (i = 0; i < n; i++) {
        struct inode *inode = cetrafs_iget(sb, pend[i].ino);
        struct cetrafs_inode_info *ci;

        if (IS_ERR(inode)) {
            struct cetrafs_lock_cas_ctx rctx = {
                .my_node_id = my_node_id,
                .generation = pend[i].generation,
                .reader_op = CETRAFS_READER_CLEAR,
            };
            int ret;

            if (PTR_ERR(inode) != -ESTALE && PTR_ERR(inode) != -ENOENT) {
                if (!cetrafs_retry_hopeless(sb, pend[i].ino, PTR_ERR(inode), "a presence withdraw"))
                    cetrafs_sb_presence_defer(sb, pend[i].ino, pend[i].generation);
                continue;
            }
            ret = cetrafs_lock_cas(sb, pend[i].ino, &rctx, NULL);
            if (ret < 0 && ret != -ESTALE && !cetrafs_retry_hopeless(sb, pend[i].ino, ret, "a presence withdraw"))
                cetrafs_sb_presence_defer(sb, pend[i].ino, pend[i].generation);
            continue;
        }
        if (cetrafs_inode_get_generation(inode) != pend[i].generation) {
            iput(inode);
            continue;
        }
        ci = CETRAFS_I(inode);
        /* Not behind an open: one can hold lock_mutex across a fence and
         * a replay (~210 s), and this pass is the heartbeat's (audit
         * R21). Busy -> next pass. */
        if (!mutex_trylock(&ci->lock_mutex)) {
            cetrafs_sb_presence_defer(sb, pend[i].ino, pend[i].generation);
            iput(inode);
            continue;
        }
        if (atomic_read(&ci->read_opener_count) == 0)
            cetrafs_lock_presence_withdraw(inode); /* re-queues itself on failure */
        else if (!READ_ONCE(ci->lock_suspended) && cetrafs_lock_suspend_mark(inode, false))
            /* A local reader keeps the bit, so the withdraw is not what
             * clears the writer mark: a suspend or resume whose own clear
             * failed queued it here (cetrafs_lock_drop_suspend_mark()). */
            cetrafs_sb_presence_defer(sb, pend[i].ino, pend[i].generation);
        mutex_unlock(&ci->lock_mutex);
        iput(inode);
    }
}

struct cetrafs_own_claims_ctx {
    u32 me;
    u32 my_incarnation; /* claims stamped with it are this mount's: never swept */
    u64 generation;
    bool mark_unverified; /* its recount failed: flag the record as the lock is cleared */
};

/* The claims 'me' holds that an earlier incarnation left in a record: the
 * file lock, and the presence, suspended-writer and writer bits. Only an
 * earlier incarnation's: one stamped by this mount is its own open's,
 * whatever the sweep's other tests say (F10). True when it changed rec. */
static bool cetrafs_claims_clear_earlier(cetrafs_inode_t *rec, u32 me, u32 my_incarnation)
{
    u64 bit = 1ULL << (me % CETRAFS_MAX_READER_NODES);
    bool changed = false;

    if (cetrafs_le32(rec->lock_owner_node) == me && cetrafs_le32(rec->lock_mode) != CETRAFS_LOCK_NONE &&
        cetrafs_le32(rec->lock_owner_incarnation) != my_incarnation) {
        rec->lock_owner_node = cetrafs_cpu_to_le32(CETRAFS_NODE_ID_NONE);
        rec->lock_owner_incarnation = cetrafs_cpu_to_le32(0);
        rec->lock_mode = cetrafs_cpu_to_le32(CETRAFS_LOCK_NONE);
        changed = true;
    }
    if ((cetrafs_le64(rec->read_open_nodes) & bit) &&
        cetrafs_le32(rec->read_open_incarnation[me % CETRAFS_MAX_READER_NODES]) != my_incarnation) {
        rec->read_open_nodes = cetrafs_cpu_to_le64(cetrafs_le64(rec->read_open_nodes) & ~bit);
        rec->suspended_writer_nodes = cetrafs_cpu_to_le64(cetrafs_le64(rec->suspended_writer_nodes) & ~bit);
        rec->write_open_nodes = cetrafs_cpu_to_le64(cetrafs_le64(rec->write_open_nodes) & ~bit);
        rec->read_open_incarnation[me % CETRAFS_MAX_READER_NODES] = cetrafs_cpu_to_le32(0);
        changed = true;
    }
    if ((cetrafs_le64(rec->suspended_writer_nodes) & bit) && !(cetrafs_le64(rec->read_open_nodes) & bit)) {
        /* A mark without the presence it must ride on: no open has it. */
        rec->suspended_writer_nodes = cetrafs_cpu_to_le64(cetrafs_le64(rec->suspended_writer_nodes) & ~bit);
        changed = true;
    }
    if ((cetrafs_le64(rec->write_open_nodes) & bit) && !(cetrafs_le64(rec->read_open_nodes) & bit)) {
        /* The same for a writer bit (write_open_nodes). */
        rec->write_open_nodes = cetrafs_cpu_to_le64(cetrafs_le64(rec->write_open_nodes) & ~bit);
        changed = true;
    }
    return changed;
}

/* Clear every claim 'me' holds in one record: the file lock, the
 * presence and suspended-writer bits, the namespace lock (which also
 * carries a create's birth claim and a scrub's reclaim claim). */
static int cetrafs_own_claims_mutate(void *image, unsigned int len, void *priv)
{
    struct cetrafs_own_claims_ctx *ctx = priv;
    cetrafs_inode_t rec;
    bool changed;

    if (len < CETRAFS_INODE_NS_BYTES)
        return -EINVAL;
    memset(&rec, 0, sizeof(rec));
    memcpy(&rec, image, CETRAFS_INODE_NS_BYTES);
    if (cetrafs_inode_crc_ns(&rec) != (u32) cetrafs_le64(rec.ns_checksum))
        return -EUCLEAN; /* restamping it would bless the damage (cetrafs_lock_cas_mutate()) */
    if (cetrafs_le64(rec.generation) != ctx->generation)
        return -ESTALE;
    changed = cetrafs_claims_clear_earlier(&rec, ctx->me, ctx->my_incarnation);
    if (cetrafs_le32(rec.ns_lock_owner) == ctx->me &&
        cetrafs_le32(rec.ns_lock_incarnation) != ctx->my_incarnation) {
        rec.ns_lock_owner = cetrafs_cpu_to_le32(CETRAFS_NODE_ID_NONE);
        rec.ns_lock_incarnation = cetrafs_cpu_to_le32(0);
        cetrafs_ns_stamp_advance(&rec); /* as a peer's steal of a dead holder's lock does */
        if (ctx->mark_unverified)
            rec.flags = cetrafs_cpu_to_le32(cetrafs_le32(rec.flags) | CETRAFS_INODE_COUNT_UNVERIFIED);
        changed = true;
    }
    if (!changed)
        return 1;
    cetrafs_inode_stamp_crc_ns(&rec);
    memcpy(image, &rec, CETRAFS_INODE_NS_BYTES);
    return 0;
}

/* TEST ONLY: the mount sweep gives back a namespace lock without the
 * recount -- the control of tests/kernel/ns_count_reconcile.sh. */
static bool cetrafs_lock_sweep_recount_off;
cetrafs_test_param(lock_sweep_recount_off, cetrafs_lock_sweep_recount_off, bool, 0644);
MODULE_PARM_DESC(lock_sweep_recount_off, "TEST ONLY: the re-attach sweep does not recount what a stopped operation left");

/* TEST ONLY: the sweep recounts each stopped file in its own walk, as
 * before -- the control of tests/kernel/sweep_recount_one_walk.sh. */
static bool cetrafs_sweep_walk_each;
cetrafs_test_param(sweep_walk_each, cetrafs_sweep_walk_each, bool, 0644);
MODULE_PARM_DESC(sweep_walk_each, "TEST ONLY: the mount sweep recounts each stopped file in a walk of its own");
atomic64_t cetrafs_sweep_name_walks = ATOMIC64_INIT(0);
#define CETRAFS_SWEEP_RECOUNT_BATCH 256

struct cetrafs_sweep_pending {
    u64 ino[CETRAFS_SWEEP_RECOUNT_BATCH];
    u64 gen[CETRAFS_SWEEP_RECOUNT_BATCH];
    u32 names[CETRAFS_SWEEP_RECOUNT_BATCH];
    u32 n;
};

/* A recount that failed for the file the sweep is releasing. The file is
 * flagged for the next acquirer (CETRAFS_INODE_COUNT_UNVERIFIED, set by the
 * release) and refused here if it is damaged. -ESTALE is no failure: the
 * record was reborn meanwhile, and the release says so too. */
static void cetrafs_sweep_recount_verdict(struct super_block *sb, u64 ino, int ret,
                                          struct cetrafs_own_claims_ctx *ctx)
{
    if (!ret || ret == -ESTALE)
        return;
    pr_err("mount: ino=%llu: could not recount it after this node stopped inside an operation on "
           "it (%d) -- flagged for the next acquirer%s\n",
           (unsigned long long) ino, ret, ret == -EUCLEAN ? ", and refused here until fsck" : "");
    if (ret == -EUCLEAN)
        cetrafs_sb_corrupt(sb, ino);
    ctx->mark_unverified = true;
}

/* Clear this node's claims on one record and count it when they are
 * cleared. Nonzero: they could not be, and the sweep stops. */
static int cetrafs_own_claims_release(struct super_block *sb, u64 ino, struct cetrafs_own_claims_ctx *ctx, u64 *cleared)
{
    int ret = cetrafs_cas_record(sb, cetrafs_inode_lba(sb, ino), cetrafs_own_claims_mutate, ctx);

    if (ret == -ESTALE)
        ret = 0; /* reborn meanwhile: a peer's now, not ours */
    else if (!ret)
        (*cleared)++;
    if (ret)
        pr_err("mount: ino=%llu still carries this node's claims and they could not be cleared: %d\n",
               (unsigned long long) ino, ret);
    return ret;
}

/* Recount and release the files the sweep held back. Their names are
 * counted in ONE walk of the volume: each recount was a whole-volume walk
 * of its own (audit N2), and every one of these files' namespace
 * locks is still this node's on the device -- held since before the walk
 * and until the release below -- so no name of any of them can change
 * meanwhile and each count is exact. */
static int cetrafs_sweep_recount_flush(struct super_block *sb, struct cetrafs_sweep_pending *pd, u32 me,
                                       u32 my_incarnation, u64 *cleared)
{
    bool shared = !READ_ONCE(cetrafs_sweep_walk_each);
    int cret = -EINVAL, ret = 0;
    u32 k;

    if (!pd->n)
        return 0;
    if (shared) {
        atomic64_inc(&cetrafs_sweep_name_walks);
        cret = cetrafs_ns_count_names(sb, pd->ino, pd->n, pd->names);
        if (cret == -EAGAIN) {
            cetrafs_sb_layout_refresh(sb);
            atomic64_inc(&cetrafs_sweep_name_walks);
            cret = cetrafs_ns_count_names(sb, pd->ino, pd->n, pd->names);
        }
        /* A walk that failed counts nothing: each file then recounts on
         * its own below and meets the failure as it always did. */
    }
    for (k = 0; k < pd->n; k++) {
        u64 ino = pd->ino[k];
        struct cetrafs_own_claims_ctx ctx = {.me = me, .my_incarnation = my_incarnation, .generation = pd->gen[k]};

        if (cret)
            atomic64_inc(&cetrafs_sweep_name_walks);
        ret = cetrafs_ns_reconcile_counted(sb, ino, ctx.generation, NULL, cret ? NULL : &pd->names[k]);
        if (ret == -EAGAIN && cret) {
            cetrafs_sb_layout_refresh(sb);
            ret = cetrafs_ns_reconcile_counted(sb, ino, ctx.generation, NULL, NULL);
        }
        cetrafs_sweep_recount_verdict(sb, ino, ret, &ctx);
        ret = cetrafs_own_claims_release(sb, ino, &ctx, cleared);
        if (ret)
            break;
    }
    pd->n = 0;
    return ret;
}

/* TEST ONLY: the sweep renews once per bitmap block, as before BM-21
 * (tests/kernel/mount_sweep_beats.sh). */
static bool cetrafs_sweep_beat_per_block;
cetrafs_test_param(sweep_beat_per_block, cetrafs_sweep_beat_per_block, bool, 0644);
MODULE_PARM_DESC(sweep_beat_per_block, "TEST ONLY: the mount's claim sweep renews once per bitmap block");

/* TEST ONLY: the sweep sleeps this many ms per allocated record, as a
 * cold read on a slow LUN takes. */
/* TEST ONLY: the mount sweep pauses between judging a claimed dead
 * record and finishing its free (tests/kernel/sweep_claim_stolen.sh). */
static unsigned int cetrafs_sweep_judge_stall_ms;
cetrafs_test_param(sweep_judge_stall_ms, cetrafs_sweep_judge_stall_ms, uint, 0644);
MODULE_PARM_DESC(sweep_judge_stall_ms, "TEST ONLY: the mount sweep pauses before finishing a claimed free");
static unsigned int cetrafs_sweep_read_stall_ms;
cetrafs_test_param(sweep_read_stall_ms, cetrafs_sweep_read_stall_ms, uint, 0644);
MODULE_PARM_DESC(sweep_read_stall_ms, "TEST ONLY: the mount's claim sweep sleeps this many ms per allocated record");

/*
 * A mount that re-attached a row its previous incarnation left without
 * unmounting (a crash, a power cut, a fence) must give back every claim
 * that incarnation stamped with the row: file locks, presence and
 * suspended-writer bits, namespace locks. Peers reclaim a DEAD node's
 * claims lazily, when they meet them, by finding its row stale; a node
 * that comes back inside the stale window makes the row beat again and
 * every claim not yet met reads as live -- held by a node with no memory
 * of it. HA starting the VM elsewhere then got ETXTBSY until this node
 * happened to open and close that file.
 *
 * Runs once at mount, after this node's own journal replay (which
 * repairs what the namespace locks protected) and before anything here
 * can open a file, so every such claim is stale by construction. One
 * record read per allocated inode; paid only after an unclean departure.
 * A record the device will not return fails the mount: running on with
 * a claim nobody can account for is the state this exists to prevent. A
 * damaged one is counted and skipped, as everywhere else.
 */
int cetrafs_lock_sweep_own_claims(struct super_block *sb, u32 my_node_id)
{
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    u64 lba, first, nbits;
    u64 blk, seen = 0, cleared = 0;
    u64 bit = 1ULL << (my_node_id % CETRAFS_MAX_READER_NODES);
    struct cetrafs_sweep_pending *pd;
    int ret = 0;

    if (!raw_sb)
        return -EINVAL;
    pd = kvzalloc(sizeof(*pd), GFP_KERNEL);
    if (!pd)
        return -ENOMEM;

    for (blk = 0; cetrafs_ibmap_block(sb, blk, &lba, &first, &nbits) && !ret; blk++) {
        struct buffer_head *bh;
        u64 off, i;

        /* The sweep runs at mount and walks every allocated inode:
         * keep beating (audit F1). Every exit goes through
         * the kvfree() below. */
        ret = cetrafs_sb_mount_beat(sb);
        if (ret)
            break;
        bh = cetrafs_bmap_bread(sb, lba, 0, CETRAFS_BMAP_BUF_BITS, &ret);
        if (!bh && ret != -EUCLEAN)
            break;
        /* A damaged block cannot say which numbers are in use: every
         * one of them is visited, and its record judged. */
        ret = 0;
        cetrafs_bmap_for_each_set(cetrafs_bmap_bits_or_all(bh), off, i, nbits) {
            u64 ino = first + i;
            cetrafs_inode_t raw;
            struct cetrafs_own_claims_ctx ctx = {.me = my_node_id, .my_incarnation = cetrafs_sb_incarnation(sb)};

            cond_resched();
            seen++;
            /* Per record, not per bitmap block: a block covers 32768
             * numbers, and at a cold read each that was minutes between
             * renewals against a lease of 105 s (audit
             * BM-21). Renews at most once per interval. */
            if (!READ_ONCE(cetrafs_sweep_beat_per_block)) {
                ret = cetrafs_sb_mount_beat(sb);
                if (ret)
                    break;
            }
            if (READ_ONCE(cetrafs_sweep_read_stall_ms))
                msleep(READ_ONCE(cetrafs_sweep_read_stall_ms)); /* TEST ONLY */
            ret = cetrafs_read_raw_inode_walk(sb, ino, &raw);
            if (ret == -ENODATA) {
                ret = 0;
                continue; /* never written (or read back as zeros): no claim to release, nothing freed */
            }
            if (ret == -EUCLEAN) {
                /* Damaged (kind 2): counted and left to fsck, like any
                 * other read of it; it cannot carry a claim we could
                 * clear anyway. */
                cetrafs_sb_corrupt(sb, ino);
                ret = 0;
                continue;
            }
            if (ret)
                break;
            if (!(cetrafs_le32(raw.lock_owner_node) == my_node_id && cetrafs_le32(raw.lock_mode) != CETRAFS_LOCK_NONE) &&
                !(cetrafs_le64(raw.read_open_nodes) & bit) && !(cetrafs_le64(raw.suspended_writer_nodes) & bit) &&
                cetrafs_le32(raw.ns_lock_owner) != my_node_id)
                continue;
            ctx.generation = cetrafs_le64(raw.generation);
            /*
             * A dead record we still claim is a free we did not finish:
             * an evict holds the claim from before its first block free
             * until after the number's (cetrafs_free_inode_begin()), so
             * some of the blocks it names may be free now, or another
             * file's. Released as it stands, the next evict of the same
             * file -- a peer's in-core copy -- would win the claim, find
             * the number set and free them again. Free the number first,
             * then release: the blocks still set become the block
             * scrub's. Not with a LIVE node on the record: an evict
             * never claims one, so that is a namespace operation's
             * claim, released as before for its file's users to settle.
             * A DEAD node's bit or lock is no such user: evict's own
             * opener check passes over it, so an evict may well have
             * freed blocks under it, and leaving the record naming them
             * is the double free above. Judged as evict judges it --
             * "alive" keeps the old answer, which frees nothing.
             * A create's birth claim, the other dead record we claim,
             * comes out the same way -- the create never finished.
             */
            if (cetrafs_le32(raw.nlink) == 0 && cetrafs_le32(raw.ns_lock_owner) == my_node_id &&
                ((cetrafs_le64(raw.read_open_nodes) & ~bit) ||
                 (cetrafs_le32(raw.lock_mode) != CETRAFS_LOCK_NONE &&
                  cetrafs_le32(raw.lock_owner_node) != my_node_id))) {
                bool w = false, r = false;

                ret = cetrafs_lock_foreign_user_exists(sb, ino, my_node_id, &w, &r);
                if (!ret) {
                    /* The judgement may have cleared the dead node's bit,
                     * which advances the stamp forget_tree checks. */
                    cetrafs_invalidate_raw_inode(sb, ino);
                    ret = cetrafs_read_raw_inode(sb, ino, &raw);
                }
                if (ret) {
                    pr_err("mount: ino=%llu: could not judge the other node on a free this node claimed: %d\n",
                           (unsigned long long) ino, ret);
                    break;
                }
                if (w || r || cetrafs_le64(raw.generation) != ctx.generation)
                    goto release; /* a live user's, or reborn: not ours to finish */
            }
            if (cetrafs_le32(raw.nlink) == 0 && cetrafs_le32(raw.ns_lock_owner) == my_node_id) {
                u64 fseq = cetrafs_le64(raw.dirent_seq);

                if (READ_ONCE(cetrafs_sweep_judge_stall_ms)) {
                    pr_info("mount: ino=%llu: pausing %u ms before finishing its free (test)\n",
                            (unsigned long long) ino, cetrafs_sweep_judge_stall_ms);
                    msleep(READ_ONCE(cetrafs_sweep_judge_stall_ms)); /* TEST ONLY */
                }
                /* Judged from the walk's read; forget_tree reads it fresh
                 * and refuses one no longer ours (BC-49). */
                ret = cetrafs_inode_forget_tree(sb, ino, ctx.generation, &fseq);
                if (ret == -ESTALE) {
                    pr_info("mount: ino=%llu: the free this node claimed is no longer its own -- left alone\n",
                            (unsigned long long) ino);
                    ret = 0;
                    goto release; /* clears only claims that are still ours */
                }
                if (!ret)
                    ret = cetrafs_free_inode_number_claimed(sb, ino);
                if (ret < 0) {
                    pr_err("mount: ino=%llu is a free this node did not finish and its number could not be "
                           "cleared: %d\n",
                           (unsigned long long) ino, ret);
                    break;
                }
                if (!ret)
                    pr_info("mount: ino=%llu: finished a free this node had claimed before its departure\n",
                            (unsigned long long) ino);
                /* forget_tree made the claim this incarnation's, which the
                 * release below leaves alone as this mount's own: give it
                 * back at the stamp it carries, as an evict's finish does. */
                if (ret >= 0) {
                    int rr = cetrafs_inode_reclaim_claim(sb, ino, ctx.generation, CETRAFS_RECLAIM_RELEASE, &fseq);

                    if (rr && rr != -ESTALE)
                        pr_warn("mount: ino=%llu: freed, but its claim could not be given back (%d) -- the next "
                                "mount's sweep clears it\n",
                                (unsigned long long) ino, rr);
                    ret = 0;
                }
            }
            /*
             * A record whose namespace lock the previous incarnation
             * still holds: it stopped between an entry it wrote and the
             * release that publishes the count of it -- a directory's
             * size or nlink, an unlinked file's nlink. Recounted while
             * the lock is still that incarnation's, so no peer builds on
             * the old count meanwhile (cetrafs_ns_reconcile()). One it
             * cannot recount is flagged in the same swap that clears the
             * lock (CETRAFS_INODE_COUNT_UNVERIFIED), so whoever acquires
             * it next, on any node, recounts first; one found damaged is
             * also refused here until fsck.
             */
            if (cetrafs_le32(raw.nlink) != 0 && cetrafs_le32(raw.ns_lock_owner) == my_node_id &&
                cetrafs_le32(raw.ns_lock_incarnation) != ctx.my_incarnation &&
                !READ_ONCE(cetrafs_lock_sweep_recount_off) && !S_ISDIR(cetrafs_le32(raw.mode))) {
                /* A file: held back, its lock kept, to be counted in one
                 * walk with the others (cetrafs_sweep_recount_flush()). */
                if (pd->n == CETRAFS_SWEEP_RECOUNT_BATCH) {
                    ret = cetrafs_sweep_recount_flush(sb, pd, my_node_id, ctx.my_incarnation, &cleared);
                    if (ret)
                        break;
                }
                pd->ino[pd->n] = ino;
                pd->gen[pd->n] = ctx.generation;
                pd->n++;
                continue;
            }
            if (cetrafs_le32(raw.nlink) != 0 && cetrafs_le32(raw.ns_lock_owner) == my_node_id &&
                cetrafs_le32(raw.ns_lock_incarnation) != ctx.my_incarnation &&
                !READ_ONCE(cetrafs_lock_sweep_recount_off)) {
                ret = cetrafs_ns_reconcile(sb, ino, ctx.generation, NULL);
                if (ret == -EAGAIN) {
                    cetrafs_sb_layout_refresh(sb);
                    ret = cetrafs_ns_reconcile(sb, ino, ctx.generation, NULL);
                }
                cetrafs_sweep_recount_verdict(sb, ino, ret, &ctx);
            }
        release:
            ret = cetrafs_own_claims_release(sb, ino, &ctx, &cleared);
            if (ret)
                break;
        }
        brelse(bh);
    }
    if (!ret)
        ret = cetrafs_sweep_recount_flush(sb, pd, my_node_id, cetrafs_sb_incarnation(sb), &cleared);
    kvfree(pd);
    pr_info("mount: re-attached after an unclean departure -- cleared the claims of %llu of %llu inode(s)\n",
            (unsigned long long) cleared, (unsigned long long) seen);
    return ret;
}

/*
 * The late pass of the own-claim sweep (audit finding F10, the
 * non-format half).
 *
 * The mount-time sweep above clears every claim of the previous
 * incarnation, but it cannot see one given back AFTER it passed: a peer
 * that displaced this node's lock while it was down, then found the row
 * re-attached and undid its steal, handed the lock to an incarnation
 * that never opened the file. Format 0x000A's incarnations retired that
 * give-back for every claim kind (locks, presence bits, namespace locks,
 * replay claims); this pass stays as the backstop for a claim the old
 * incarnation had queued to the device past its fence, which lands
 * after the mount sweep with that incarnation's stamp. Nothing local
 * holds it, so nothing local releases it, and the row is live, so no
 * peer reclaims it -- the file is refused to writers until this node
 * happens to open and close it. The give-back follows the steal by at
 * most a fence and a replay, so one more pass well after that catches
 * what the first could not.
 *
 * Unlike the mount sweep, files can be open here. A claim is cleared
 * only on an inode instantiated and judged under its lock_mutex -- the
 * mutex every open, close, flock, suspend and defrag pin takes to change
 * these claims -- with nothing local using it at all. A busy mutex is
 * local activity: skipped. Namespace locks are left alone (they belong
 * to operations, which release them), and so are dead records (the
 * orphan scrub's), and anything not a regular file.
 */
static bool cetrafs_lock_resweep_ignore_local; /* TEST ONLY: the control */
cetrafs_test_param(lock_resweep_ignore_local, cetrafs_lock_resweep_ignore_local, bool, 0644);
MODULE_PARM_DESC(lock_resweep_ignore_local, "TEST ONLY: the late own-claim sweep ignores local users");
static bool cetrafs_lock_resweep_ignore_incarnation; /* TEST ONLY: the control's other half */
cetrafs_test_param(lock_resweep_ignore_incarnation, cetrafs_lock_resweep_ignore_incarnation, bool, 0644);
MODULE_PARM_DESC(lock_resweep_ignore_incarnation,
                 "TEST ONLY: the late own-claim sweep clears this mount's own incarnation's claims too");

atomic64_t cetrafs_late_claims_cleared = ATOMIC64_INIT(0);
struct cetrafs_late_claims_ctx {
    u32 me;
    u32 my_incarnation; /* claims stamped with it are this mount's: never swept */
    u64 generation;
};

/* The file lock, presence and suspended-writer claims of 'me' -- not the
 * namespace lock. */
static int cetrafs_late_claims_mutate(void *image, unsigned int len, void *priv)
{
    struct cetrafs_late_claims_ctx *ctx = priv;
    cetrafs_inode_t rec;
    bool changed;

    if (len < CETRAFS_INODE_NS_BYTES)
        return -EINVAL;
    memset(&rec, 0, sizeof(rec));
    memcpy(&rec, image, CETRAFS_INODE_NS_BYTES);
    if (cetrafs_inode_crc_ns(&rec) != (u32) cetrafs_le64(rec.ns_checksum))
        return -EUCLEAN;
    if (cetrafs_le64(rec.generation) != ctx->generation || cetrafs_le32(rec.nlink) == 0)
        return -ESTALE;
    changed = cetrafs_claims_clear_earlier(&rec, ctx->me, ctx->my_incarnation);
    if (!changed)
        return 1;
    cetrafs_inode_stamp_crc_ns(&rec);
    memcpy(image, &rec, CETRAFS_INODE_NS_BYTES);
    return 0;
}

/* Nothing on this node uses the inode: no opener of any kind, no
 * explicit lock, no defrag pin, no suspension, nothing a failed close
 * still owes. Under lock_mutex. */
static bool cetrafs_lock_locally_idle(struct cetrafs_inode_info *ci)
{
    if (cetrafs_lock_resweep_ignore_local)
        return true; /* test-only, see the knob */
    return atomic_read(&ci->lock_writer_count) == 0 && atomic_read(&ci->read_opener_count) == 0 &&
           atomic_read(&ci->lock_local_open_count) == 0 && !ci->explicit_lock_file && !READ_ONCE(ci->defrag_pinned) &&
           !READ_ONCE(ci->lock_suspended) && ci->close_owes_presence == 0 && !ci->close_owes_suspend_mark;
}

/* One record: true when this node's claims on it were cleared. */
static int cetrafs_lock_resweep_one(struct super_block *sb, u64 ino, u32 me)
{
    struct cetrafs_late_claims_ctx ctx = {
        .me = me,
        /* 0 is never an incarnation: with the test knob on, every claim of
         * this node reads as an earlier incarnation's. */
        .my_incarnation = READ_ONCE(cetrafs_lock_resweep_ignore_incarnation) ? 0 : cetrafs_sb_incarnation(sb),
    };
    struct cetrafs_inode_info *ci;
    struct inode *inode;
    cetrafs_inode_t raw;
    int ret;

    inode = cetrafs_iget(sb, ino);
    if (IS_ERR(inode))
        return 0; /* gone, reborn or unreadable: nothing of ours to judge here */
    if (!S_ISREG(inode->i_mode)) {
        iput(inode);
        return 0;
    }
    ci = CETRAFS_I(inode);
    if (!mutex_trylock(&ci->lock_mutex)) {
        iput(inode);
        return 0; /* local activity: whatever it is settles its own claims */
    }
    ret = 0;
    if (cetrafs_lock_locally_idle(ci)) {
        cetrafs_invalidate_raw_inode(sb, ino);
        if (cetrafs_read_raw_inode(sb, ino, &raw) == 0 &&
            cetrafs_le64(raw.generation) == cetrafs_inode_get_generation(inode)) {
            ctx.generation = cetrafs_le64(raw.generation);
            ret = cetrafs_cas_record(sb, cetrafs_inode_lba(sb, ino), cetrafs_late_claims_mutate, &ctx);
            if (ret == 0) {
                pr_info("ino=%llu: cleared a claim of this node that nothing here holds (given back after the "
                        "re-attach sweep)\n",
                        (unsigned long long) ino);
                atomic64_inc(&cetrafs_late_claims_cleared);
                ret = 1;
            } else if (ret == 1 || ret == -ESTALE) {
                ret = 0;
            }
        }
        /* The cached verdicts were about the claims just changed. */
        cetrafs_lock_expire_verdicts(inode);
    }
    mutex_unlock(&ci->lock_mutex);
    iput(inode);
    return ret;
}

/* Walk the inode bitmap for records naming this node; 'stop' ends it
 * early (unmount). Returns how many records were cleared, or <0. */
int cetrafs_lock_resweep_own_claims(struct super_block *sb, u32 my_node_id, bool (*stop)(struct super_block *))
{
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    u64 lba, first, nbits;
    u64 blk;
    u64 bit = 1ULL << (my_node_id % CETRAFS_MAX_READER_NODES);
    int cleared = 0;

    if (!raw_sb)
        return -EINVAL;

    for (blk = 0; cetrafs_ibmap_block(sb, blk, &lba, &first, &nbits); blk++) {
        struct buffer_head *bh;
        u64 off, i;
        int err;

        bh = cetrafs_bmap_bread(sb, lba, 0, CETRAFS_BMAP_BUF_BITS, &err);
        if (!bh && err != -EUCLEAN)
            return err;
        /* Damaged: every number in it is visited (see the sweep above). */
        cetrafs_bmap_for_each_set(cetrafs_bmap_bits_or_all(bh), off, i, nbits) {
            u64 ino = first + i;
            cetrafs_inode_t raw;
            int r;

            cond_resched();
            if (stop(sb) || cetrafs_sb_is_fenced(sb) || sb_rdonly(sb)) {
                brelse(bh);
                return cleared;
            }
            /* A cheap look first: one record in thousands names us. */
            cetrafs_invalidate_raw_inode(sb, ino);
            if (cetrafs_read_raw_inode_walk(sb, ino, &raw) != 0 || cetrafs_le32(raw.nlink) == 0)
                continue;
            if (!(cetrafs_le32(raw.lock_owner_node) == my_node_id && cetrafs_le32(raw.lock_mode) != CETRAFS_LOCK_NONE) &&
                !(cetrafs_le64(raw.read_open_nodes) & bit) && !(cetrafs_le64(raw.suspended_writer_nodes) & bit))
                continue;
            r = cetrafs_lock_resweep_one(sb, ino, my_node_id);
            if (r > 0)
                cleared++;
            else if (r < 0)
                pr_warn("ino=%llu: a claim of this node could not be cleared by the late sweep: %d\n",
                        (unsigned long long) ino, r);
        }
        brelse(bh);
    }
    return cleared;
}

/*
 * flock(fd, LOCK_UN) on a default mount: give this inode's automatic lock
 * back while keeping it open.
 *
 * Per INODE and node, not per fd: what is surrendered is the node's
 * automatic lock, which is itself per-inode. (The nofilelock explicit
 * lock stays fd-scoped -- a different object with a different lifetime.)
 *
 * Idempotent, and a no-op success when this node holds no automatic lock
 * on the file, both per flock(2): unlocking what you do not hold succeeds.
 */
static int cetrafs_lock_suspend(struct inode *inode, struct file *file)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    struct super_block *sb = inode->i_sb;
    bool drain = false;
    int ret;

    if (sb_rdonly(sb))
        return -EROFS;
    if (cetrafs_sb_is_fenced(sb))
        return -EIO;

    /* Killable (audit R21): an open can hold lock_mutex across a fence
     * and a replay (~210 s); a syscall queued behind it must still die. */
    if (mutex_lock_killable(&ci->lock_mutex))
        return -EINTR;

    if (ci->lock_suspended) {
        ret = 0;
        goto out;
    }
    if (atomic_read(&ci->lock_writer_count) == 0) {
        ret = 0; /* no automatic lock here to give back */
        goto out;
    }
    if (READ_ONCE(ci->defrag_pinned)) {
        /* The incremental mover's whole safety argument is that this
         * lock stays ours for the pass, so it is not pulled from under
         * it -- but a migration's handoff must not fail because a
         * background optimisation happens to be running (class 43:
         * a transient state reported as a final answer). Ask the mover
         * to stop at its next step boundary, wait for the pin to go,
         * and decide again. Bounded and killable; lock_mutex is not
         * held while waiting, as defrag_end takes it. */
        ret = cetrafs_lock_defrag_stop_relock(inode, true, "suspend");
        if (ret)
            return ret;
        /* From here the suspend decides under lock_mutex, and
         * defrag_begin checks lock_suspended under it too. */
        if (ci->lock_suspended || atomic_read(&ci->lock_writer_count) == 0) {
            ret = 0;
            goto out;
        }
        /* No pass can have pinned since: defrag_begin refuses while the
         * request is held, and it was held until lock_mutex was ours. */
        if (WARN_ON_ONCE(READ_ONCE(ci->defrag_pinned))) {
            ret = -EBUSY;
            goto out;
        }
    }

    /*
     * Stop this node's own writers first. Once the lock is gone a peer
     * may claim the file and write it, and two writers is exactly what
     * the access rule forbids (docs/internal/BASICS.md) -- so from here
     * until the lock is taken back, nothing on this node may change the
     * file. Every write entry point checks lock_suspended under the lock
     * it already holds (cetrafs_lock_write_gate()): write(2) and
     * truncate/fallocate under inode_lock, a page fault under
     * invalidate_lock. Holding both here drains whatever is in flight
     * and keeps the next one out until the flag is set; direct I/O
     * already submitted is waited for. The flush below then sees the
     * file's final bytes.
     *
     * lock_mutex ranks above both: nothing takes it under either.
     *
     * This used to rely on lock_mutex alone, under a comment saying it
     * excluded the other local writers. No write path takes lock_mutex,
     * so a writer kept writing after the lock was handed over, while the
     * peer it was handed to wrote too.
     */
    drain = !cetrafs_lock_suspend_skip_gate; /* read once: the unlock must match */
    if (drain) {
        inode_lock(inode);
        /* Before invalidate_lock, not under it: an O_DIRECT write's
         * completion takes that lock (cetrafs_dio_end_io()). inode_lock
         * keeps a new one from starting after the drain. */
        inode_dio_wait(inode);
        filemap_invalidate_lock(inode->i_mapping);
    }

    /*
     * The handoff durability boundary, and it must complete BEFORE the
     * lock goes: the peer that opens the instant after must not find a
     * short file, an extent tree naming unflushed blocks, or allocation
     * bits that have not reached the platter (rule 8 -- a reference may
     * not become durable before what it refers to; the lock-clear is a
     * CAS and reaches the device immediately). Same flushes the
     * last-writer close performs. (Writeback re-entering
     * cetrafs_get_block() does not deadlock on the locks held here --
     * lock_mutex, and with the drain inode_lock and invalidate_lock:
     * that path takes resv_lock and none of them; see resv_lock in
     * struct cetrafs_inode_info.)
     */
    ret = cetrafs_file_make_durable(file, drain);
    if (ret)
        goto out_unlock;
    ret = cetrafs_flush_dirty_free_counts(sb);
    if (ret)
        goto out_unlock;

    /*
     * Presence FIRST, lock second. Between the two we hold both signals,
     * which is merely over-protective; the other order leaves a window in
     * which this file looks unused to every peer and its blocks are free
     * for the taking.
     */
    if (!cetrafs_lock_suspend_skip_publish) {
        ret = cetrafs_lock_presence_get(inode);
        if (ret)
            goto out_unlock;
        /* ...as a WRITER: without the mark this presence reads as a
         * reader, and the destination's write-open would be refused. */
        ret = cetrafs_lock_suspend_mark(inode, true);
        if (ret) {
            cetrafs_lock_presence_put(inode);
            goto out_unlock;
        }
    }

    ret = cetrafs_lock_clear_on_disk(inode);
    if (ret) {
        /* Still locked, so nothing was handed over: undo the publish and
         * report, rather than leaving the record saying EXCLUSIVE while
         * we believe we surrendered it. */
        if (!cetrafs_lock_suspend_skip_publish) {
            cetrafs_lock_drop_suspend_mark(inode);
            cetrafs_lock_presence_put(inode);
        }
        goto out_unlock;
    }

    /* Still under inode_lock and invalidate_lock: the next writer to
     * take either sees the flag. */
    WRITE_ONCE(ci->lock_suspended, true);

    /*
     * The freshness verdict is cached for up to a second
     * (cetrafs_inode_foreign_opener_cached). Without this we would keep
     * trusting the cache for that long after giving the lock away.
     */
    cetrafs_verdicts_invalidate(ci);
    ci->file_seq_cached = U64_MAX;

    atomic64_inc(&cetrafs_lock_suspends);
    ret = 0;
out_unlock:
    if (drain) {
        filemap_invalidate_unlock(inode->i_mapping);
        inode_unlock(inode);
    }
out:
    mutex_unlock(&ci->lock_mutex);
    return ret;
}

/*
 * May this node change the file right now? Not while it has handed its
 * automatic lock to a peer (cetrafs_lock_suspend()): the peer may be
 * writing it, and one writer at a time is the rule. Called by every
 * write entry point under the lock it already holds -- inode_lock for
 * write(2), truncate and fallocate, invalidate_lock for a page fault --
 * which is what makes the check exact against a suspend in progress.
 * flock(LOCK_EX) takes the lock back and lets writes through again.
 */
int cetrafs_lock_write_gate(struct inode *inode)
{
    /* A stopped mount (-EIO) or an inode with damaged metadata
     * (-EUCLEAN) first -- docs/internal/ERRORS.md. */
    int ret = cetrafs_write_gate(inode);

    if (ret)
        return ret;
    if (cetrafs_lock_suspend_skip_gate)
        return 0;
    return READ_ONCE(CETRAFS_I(inode)->lock_suspended) ? -ETXTBSY : 0;
}

/* TEST ONLY: pause a resume just before it reconciles the cache. */
static unsigned int cetrafs_lock_resume_stall_ms;
cetrafs_test_param(lock_resume_stall_ms, cetrafs_lock_resume_stall_ms, uint, 0644);
MODULE_PARM_DESC(lock_resume_stall_ms, "TEST ONLY: pause flock(LOCK_EX)'s resume before its cache reconcile");

/* Defined with the flock code below. A resume that took the lock and
 * then fails gives it back through it, so a give-back that does not land
 * is queued for the heartbeat rather than dropped. */
static void cetrafs_lock_give_back(struct inode *inode, int (*give)(struct inode *, void *), void *arg,
                                   const char *who);
static int cetrafs_give_back_clear(struct inode *inode, void *arg)
{
    (void) arg;
    return cetrafs_lock_clear_on_disk(inode);
}

/* TEST ONLY: the next resume's re-read of the record fails, as a device
 * read error would (tests/kernel/lock_giveback_fails.sh, round C). */
static bool cetrafs_lock_resume_reread_fail_once;
cetrafs_test_param(lock_resume_reread_fail_once, cetrafs_lock_resume_reread_fail_once, bool, 0644);
MODULE_PARM_DESC(lock_resume_reread_fail_once, "TEST ONLY: the next lock resume's record re-read fails with -EIO");

/* TEST ONLY: the lock paths that re-read the record take its generation
 * as the record has it, as before audit 2026-11-14 item 1 (the control of
 * tests/kernel/flock_reused_number.sh). */
static bool cetrafs_lock_raw_gen_unchecked;
cetrafs_test_param(lock_raw_gen_unchecked, cetrafs_lock_raw_gen_unchecked, bool, 0644);
MODULE_PARM_DESC(lock_raw_gen_unchecked, "TEST ONLY: an explicit lock or resume claims a record whose generation is not this inode's");

/* A record read by a lock path must still be this inode's incarnation
 * before a claim or release is keyed on it: a reused number is another
 * file, and a claim on it lands on the wrong file (the open path's check,
 * cetrafs_lock_open(), made the same decision). */
static int cetrafs_lock_raw_is_inode(struct inode *inode, const cetrafs_inode_t *raw)
{
    if (READ_ONCE(cetrafs_lock_raw_gen_unchecked))
        return 0;
    return cetrafs_le64(raw->generation) == cetrafs_inode_get_generation(inode) ? 0 : -ESTALE;
}

/* TEST ONLY: bind the steal to the incarnation re-read after the fence
 * and replay, as d3985fd did (lock_steal_judged_inc.sh's control). */
static bool cetrafs_lock_steal_reread_inc;
cetrafs_test_param(lock_steal_reread_inc, cetrafs_lock_steal_reread_inc, bool, 0644);
MODULE_PARM_DESC(lock_steal_reread_inc, "TEST ONLY: a flock/resume steal binds to the re-read incarnation (F-22)");
/* Since the steal re-reads the record after retaking lock_mutex (N-21),
 * that re-check is what refuses a re-attached holder first, and the swap
 * binding stands behind it: the knob turns off both, or the control of
 * tests/kernel/lock_steal_judged_inc.sh never reaches its window. */

/* TEST ONLY: the steal keeps lock_mutex across the fence and the replay,
 * as before audit N-21 -- the control of
 * tests/kernel/lock_steal_drops_mutex.sh. */
static bool cetrafs_lock_steal_holds_mutex;
cetrafs_test_param(lock_steal_holds_mutex, cetrafs_lock_steal_holds_mutex, bool, 0644);
MODULE_PARM_DESC(lock_steal_holds_mutex, "TEST ONLY: a stale-lock steal holds lock_mutex across fence and replay");

/* TEST ONLY: stall this long between the fence and the replay of a
 * stale-lock steal -- where lock_mutex is not held. */
static unsigned int cetrafs_lock_steal_replay_stall_ms;
cetrafs_test_param(lock_steal_replay_stall_ms, cetrafs_lock_steal_replay_stall_ms, uint, 0644);
MODULE_PARM_DESC(lock_steal_replay_stall_ms, "TEST ONLY: stall a stale-lock steal between its fence and its replay");

/*
 * The lock is held, and a claim was refused for it. If its holder is a
 * DEAD node nothing will ever release it: fence the holder, replay its
 * journal (it may have died mid-write on this very file), and arm 'ctx'
 * to displace exactly that holder's claim and no other. 0: armed, 'raw'
 * re-read; -ETXTBSY: a live holder (or it just let go) -- keep waiting.
 *
 * Called with ci->lock_mutex held. The fence and the replay run WITHOUT
 * it (*held false meanwhile): they are node-wide and take as long as the
 * dead node's journal does (the open path quotes ~210 s), and every local
 * close, LOCK_UN and defrag end of this file waits for lock_mutex
 * unkillably -- held across them, one stale holder hung them all (audit
 * N-21, C-1). Taken back killably (-EINTR with *held false),
 * and nothing judged before is trusted after: the record is re-read and
 * the steal armed only if the SAME holder, the same incarnation, still
 * holds it; the caller re-checks its own state, which may have moved
 * while the mutex was down.
 */
static int cetrafs_lock_arm_stale_steal(struct inode *inode, u32 my_node_id, cetrafs_inode_t *raw,
                                        struct cetrafs_lock_cas_ctx *ctx, const char *who, bool *held)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    struct super_block *sb = inode->i_sb;
    bool stale = false, drop = !READ_ONCE(cetrafs_lock_steal_holds_mutex);
    u32 owner, judged_inc;
    int ret;

    cetrafs_invalidate_raw_inode(sb, inode->i_ino);
    ret = cetrafs_read_raw_inode(sb, inode->i_ino, raw);
    if (ret)
        return ret;
    owner = cetrafs_le32(raw->lock_owner_node);
    /* The incarnation that is JUDGED stale here, before the fence and
     * the replay -- not one read after them: a holder that re-attached
     * in between and took the lock again carries a new one, and binding
     * the steal to the re-read stole a live holder's lock -- two writers
     * on one image (audit F-22). The open path does the same
     * (stale_incarnation). */
    judged_inc = cetrafs_le32(raw->lock_owner_incarnation);
    if (!cetrafs_lock_mode_held(cetrafs_le32(raw->lock_mode)) || owner == my_node_id ||
        cetrafs_node_is_stale(sb, owner, &stale) != 0 || !stale)
        return -ETXTBSY;
    if (drop) {
        mutex_unlock(&ci->lock_mutex);
        *held = false;
    }
    ret = cetrafs_node_fence_peer(sb, owner, "a file lock (flock)");
    if (ret == -EBUSY)
        ret = -ETXTBSY; /* its owner came back: a live holder */
    if (!ret && READ_ONCE(cetrafs_lock_steal_replay_stall_ms)) {
        /* test-only; see the parameter. The line is the suite's sign that
         * the steal is past its fence, with lock_mutex held or dropped as
         * it will be for the replay (lock_steal_drops_mutex.sh). */
        pr_info("TEST lock_steal_replay_stall: ino=%llu stalling %u ms before the replay, lock_mutex %s\n",
                (unsigned long long) inode->i_ino, READ_ONCE(cetrafs_lock_steal_replay_stall_ms),
                drop ? "dropped" : "held");
        msleep(READ_ONCE(cetrafs_lock_steal_replay_stall_ms));
    }
    if (!ret)
        ret = cetrafs_journal_replay_node_scoped(sb, owner, /*wait_for_claim=*/true, inode->i_ino);
    if (drop) {
        if (mutex_lock_killable(&ci->lock_mutex))
            return -EINTR; /* *held stays false */
        *held = true;
    }
    if (ret == -ETXTBSY)
        return ret;
    if (ret) {
        pr_err("%s: ino=%llu could not fence and replay stale node %u (%d) -- not taking its lock\n", who,
               (unsigned long long) inode->i_ino, owner, ret);
        return ret;
    }
    pr_warn("%s: ino=%llu reclaiming a stale lock from node %u\n", who, (unsigned long long) inode->i_ino, owner);
    cetrafs_node_test_stall_before_swap();
    cetrafs_invalidate_raw_inode(sb, inode->i_ino);
    ret = cetrafs_read_raw_inode(sb, inode->i_ino, raw);
    if (!ret)
        ret = cetrafs_lock_raw_is_inode(inode, raw);
    if (ret)
        return ret;
    /* Still the holder judged stale? A peer may have taken it, or the
     * holder let go, while the mutex was down: re-decide from this read,
     * never from the one before the fence. */
    if (!cetrafs_lock_mode_held(cetrafs_le32(raw->lock_mode)) || cetrafs_le32(raw->lock_owner_node) != owner ||
        (cetrafs_le32(raw->lock_owner_incarnation) != judged_inc && !READ_ONCE(cetrafs_lock_steal_reread_inc)))
        return -ETXTBSY;
    ctx->generation = cetrafs_le64(raw->generation);
    ctx->allow_steal = true;
    ctx->steal_from = owner;
    /* The incarnation judged stale: a lock its node took again after
     * re-attaching is not stealable (F10), and the swap answers
     * -ETXTBSY -- a live holder, keep waiting. */
    ctx->steal_incarnation = READ_ONCE(cetrafs_lock_steal_reread_inc) ? cetrafs_le32(raw->lock_owner_incarnation)
                                                                         : judged_inc;
    return 0;
}

/* TEST ONLY: a default-mount resume refuses any held lock, a dead
 * holder's too (before audit M-25; lock_resume_stale_holder.sh). */
static bool cetrafs_lock_resume_no_reclaim;
cetrafs_test_param(lock_resume_no_reclaim, cetrafs_lock_resume_no_reclaim, bool, 0644);
MODULE_PARM_DESC(lock_resume_no_reclaim, "TEST ONLY: flock(LOCK_EX) resume never reclaims a dead holder's lock");

/*
 * flock(fd, LOCK_EX) on a default mount: take the automatic lock back.
 *
 * Takes a holder's lock only from a DEAD holder, after fencing it and
 * replaying its journal (cetrafs_lock_arm_stale_steal(), audit
 * M-25); a live holder's lock simply means "you cannot have it back right
 * now".
 *
 * Returns -ETXTBSY when a peer holds it, which cetrafs_flock() maps to
 * -EWOULDBLOCK (or retries, for a blocking LOCK_EX).
 */
static int cetrafs_lock_resume(struct inode *inode)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    struct super_block *sb = inode->i_sb;
    cetrafs_inode_t raw;
    u32 my_node_id;
    int ret;

    if (sb_rdonly(sb))
        return -EROFS;
    if (cetrafs_sb_is_fenced(sb))
        return -EIO;

    /* Killable (audit R21): an open can hold lock_mutex across a fence
     * and a replay (~210 s); a syscall queued behind it must still die. */
    if (mutex_lock_killable(&ci->lock_mutex))
        return -EINTR;

    if (!ci->lock_suspended) {
        /*
         * Nothing to take back. On a default mount the lock is automatic,
         * so "do we hold it" is "do we have a local writer" -- answer
         * yes rather than -EOPNOTSUPP, so a caller that does not know
         * which mount mode it is on can simply ask and get the truth.
         */
        ret = atomic_read(&ci->lock_writer_count) > 0 ? 0 : -EOPNOTSUPP;
        goto out;
    }

    ret = cetrafs_sb_get_node_id(sb, &my_node_id);
    if (ret)
        goto out;

    /* Forced-fresh: the entire point of the window is that a peer may
     * have taken the lock, and a cached record cannot show that. */
    cetrafs_invalidate_raw_inode(sb, inode->i_ino);
    ret = cetrafs_read_raw_inode(sb, inode->i_ino, &raw);
    if (!ret)
        ret = cetrafs_lock_raw_is_inode(inode, &raw);
    if (ret)
        goto out;

    {
        struct cetrafs_lock_cas_ctx ctx = {
            .my_node_id = my_node_id,
            .generation = cetrafs_le64(raw.generation),
            .claim = true,
            /* Taking the file back for writing is a write claim like
             * any other: not past a reader. */
            .refuse_readers = !cetrafs_lock_ignore_readers,
        };

        /* Held. A migration destination that claimed the file and then
         * died never releases it: the source's resume answered -ETXTBSY
         * for ever, its VM's writes failing until qemu was restarted --
         * the nofilelock flock reclaimed a dead holder and this did not
         * (audit M-25). */
        if (cetrafs_le32(raw.lock_mode) != CETRAFS_LOCK_NONE) {
            bool held = true;

            ret = READ_ONCE(cetrafs_lock_resume_no_reclaim)
                      ? -ETXTBSY
                      : cetrafs_lock_arm_stale_steal(inode, my_node_id, &raw, &ctx, "resume", &held);
            if (!held)
                return ret;
            if (ret)
                goto out;
            /* The mutex was down across the fence and the replay: a
             * local resume may have finished meanwhile. */
            if (!ci->lock_suspended) {
                ret = atomic_read(&ci->lock_writer_count) > 0 ? 0 : -EOPNOTSUPP;
                goto out;
            }
        }
        ret = cetrafs_lock_cas(inode->i_sb, inode->i_ino, &ctx, &raw);
        if (ret < 0)
            goto out; /* -ETXTBSY: lost the race to a peer */
        ret = 0;
    }

    /*
     * A peer may have rewritten this file while we were out, and once the
     * lock is ours again both cache predicates go back to saying "trust
     * the cache" -- so the reconcile has to happen HERE, not lazily. Same
     * work the open path does for an arriving handoff: re-read the record
     * fresh, drop the cached extent tree built from the old one, and drop
     * clean data pages that may now name the wrong physical blocks.
     *
     * And BEFORE the write gate reopens (lock_suspended below). It used
     * to run after, under lock_mutex alone, which no write path takes: a
     * local writer retrying its -ETXTBSY passed the gate in between,
     * found the lock held locally, trusted its cache, and wrote through
     * the pre-handoff tree and i_size -- over the peer's data
     * (tests/kernel/lock_resume_reconcile.sh). While still suspended
     * every local write path is refused, so nothing writes under us.
     *
     * A record that cannot be re-read reconciles nothing, so the resume
     * fails and gives the lock back: the file stays suspended, every
     * signal on the device as it was. It used to return 0 holding the
     * old tree.
     *
     * 'raw' is reused rather than declaring a second cetrafs_inode_t --
     * see the open path's note about CONFIG_FRAME_WARN=1024.
     */
    if (cetrafs_lock_resume_stall_ms)
        msleep(cetrafs_lock_resume_stall_ms); /* TEST ONLY */
    if (!cetrafs_lock_suspend_trust_cache) {
        cetrafs_invalidate_raw_inode(sb, inode->i_ino);
        ret = cetrafs_read_raw_inode(sb, inode->i_ino, &raw);
        if (!ret && READ_ONCE(cetrafs_lock_resume_reread_fail_once) &&
            cetrafs_test_take(cetrafs_lock_resume_reread_fail_once))
            ret = -EIO; /* TEST ONLY */
        if (ret) {
            pr_err("lock: ino=%llu resume could not re-read the record (%d) -- giving the lock back\n",
                   (unsigned long long) inode->i_ino, ret);
            cetrafs_lock_give_back(inode, cetrafs_give_back_clear, NULL, "resume");
            goto out;
        }
        cetrafs_tree_invalidate_cached(inode, &raw);

        /* Whose publish is this record carrying? Ask file_seq, which
         * names the node that stamped it -- NOT mtime.
         *
         * mtime has one-second granularity, and a handoff completes
         * well inside one second on real hardware: the peer's write
         * then carries the SAME mtime as our pre-window state, a
         * strictly-newer test is false, and we resume holding a
         * stale i_size -- the peer's data beyond it reads as a hole.
         * That is not hypothetical. It passed on slow hardware and
         * failed on a three-node run, which is the only reason it
         * was caught before release.
         *
         * If we ourselves wrote during the window the last stamp is
         * ours, so this correctly keeps our newer state; and
         * cetrafs_apply_raw_to_vfs_inode() refuses unpublished local
         * state anyway, so unflushed local work is never clobbered. */
        if (cetrafs_lock_seq_is_peers(inode, &raw, my_node_id)) {
            /* And it must have APPLIED: a silent decline left the old
             * i_size in core with the gate about to open. Still
             * suspended, so failing gives the lock back and leaves the
             * file exactly as it was. */
            ret = cetrafs_apply_raw_to_vfs_inode_sure(inode, &raw);
            if (ret) {
                pr_warn("lock: ino=%llu resume could not apply the peer's record (%d) -- giving the lock back\n",
                        (unsigned long long) inode->i_ino, ret);
                cetrafs_lock_give_back(inode, cetrafs_give_back_clear, NULL, "resume");
                if (ret != -ESTALE && ret != -EINTR)
                    ret = -ETXTBSY; /* a blocking LOCK_EX tries again */
                goto out;
            }
        }
        ci->file_seq_cached = U64_MAX;
        cetrafs_verdicts_invalidate(ci);
        if (inode->i_mapping)
            cetrafs_drop_clean_cache(inode);
    }

    /* Lock first, presence second -- the mirror of suspend, and for the
     * same reason: never a moment with neither signal on the device. The
     * writer mark goes explicitly: presence_put clears it only with the
     * bit, and a local reader may be keeping the bit. */
    if (!cetrafs_lock_suspend_skip_publish) {
        cetrafs_lock_drop_suspend_mark(inode);
        cetrafs_lock_presence_put(inode);
    }
    ci->lock_suspended = false;

    atomic64_inc(&cetrafs_lock_resumes);
out:
    mutex_unlock(&ci->lock_mutex);
    return ret;
}

/*
 * Test-only: the next post-claim reader check in flock(LOCK_EX) fails as
 * a device error reading the record would.
 */
static bool cetrafs_flock_reader_check_fail_once;
cetrafs_test_param(flock_reader_check_fail_once, cetrafs_flock_reader_check_fail_once, bool, 0644);
MODULE_PARM_DESC(flock_reader_check_fail_once, "TEST ONLY: the next flock reader check fails with -EIO");

/* TEST ONLY: the explicit claim skips its cache reconcile -- the
 * negative control of tests/kernel/nofilelock_flock_reconcile.sh. */
static bool cetrafs_flock_claim_no_reconcile;
cetrafs_test_param(flock_claim_no_reconcile, cetrafs_flock_claim_no_reconcile, bool, 0644);
MODULE_PARM_DESC(flock_claim_no_reconcile, "TEST ONLY: flock(LOCK_EX) under nofilelock does not reconcile the cache");

/* TEST ONLY: fail the next give-back of a lock taken for nothing (a
 * flock or defrag claim backing out), as a device error would.
 * tests/kernel/lock_giveback_fails.sh. */
static bool cetrafs_lock_giveback_fail_once;
cetrafs_test_param(lock_giveback_fail_once, cetrafs_lock_giveback_fail_once, bool, 0644);
MODULE_PARM_DESC(lock_giveback_fail_once, "TEST ONLY: the next flock/defrag lock give-back fails with -EIO");

/*
 * A claim that backs out -- a flock or defrag pin that found the file
 * not its own after all -- gives the lock back here. No local holder
 * exists to release it later, so a give-back that fails is queued for
 * the heartbeat (cetrafs_lock_retry_deferred()), as a close's is. It
 * used to be dropped: the lock stayed on the record of a node that keeps
 * beating, which stale reclaim never touches, and every peer got
 * -ETXTBSY until this node happened to open and close the file.
 * Caller holds ci->lock_mutex.
 */
static void cetrafs_lock_give_back(struct inode *inode, int (*give)(struct inode *, void *), void *arg,
                                   const char *who)
{
    int ret;

    if (cetrafs_lock_giveback_fail_once) {
        cetrafs_lock_giveback_fail_once = false;
        ret = -EIO;
    } else {
        ret = give(inode, arg);
    }
    if (ret) {
        pr_err("lock: ino=%llu %s could not give the lock back (%d) -- queued for retry\n",
               (unsigned long long) inode->i_ino, who, ret);
        cetrafs_sb_flock_defer(inode->i_sb, inode->i_ino, cetrafs_inode_get_generation(inode));
    }
}

static int cetrafs_give_back_cas(struct inode *inode, void *arg)
{
    return cetrafs_lock_cas(inode->i_sb, inode->i_ino, arg, NULL);
}

/* TEST ONLY: flock claims without first asking whether a peer has the
 * file open (before audit M-26; flock_waits_quietly.sh). */
static bool cetrafs_flock_no_precheck;
cetrafs_test_param(flock_no_precheck, cetrafs_flock_no_precheck, bool, 0644);
MODULE_PARM_DESC(flock_no_precheck, "TEST ONLY: nofilelock flock claims before asking about peer openers");

/* Claims flock took and gave back on finding a peer opener (procfs). */
atomic64_t cetrafs_flock_backouts = ATOMIC64_INIT(0);

/*
 * The non-blocking claim behind flock(fd, LOCK_EX) (cetrafs_flock below).
 * Claims the whole-file exclusive lock for this node: the on-disk lock it
 * takes is the exact same one a write-open claims under the default mount,
 * so once held, every other node's open() is refused (-ETXTBSY) by
 * cetrafs_lock_open()'s enforcement -- which honors a present lock in BOTH
 * mount modes. Fd-scoped (Option A): recorded against 'file', released by
 * flock(LOCK_UN) or by that fd's close.
 *
 * Only meaningful under nofilelock. Under the default mount the lock is
 * already automatic on every write-open, so an explicit claim is redundant
 * and would merely collide with our own auto-held lock -- return -EOPNOTSUPP
 * and let the caller rely on the automatic behavior instead.
 *
 * -EBUSY (another local fd holds it, or a peer has it open) and -ETXTBSY
 * (a peer holds the lock) are the contended results the flock wrapper maps
 * to -EWOULDBLOCK / retries on; everything else is terminal.
 */
static int cetrafs_lock_explicit_acquire(struct inode *inode, struct file *file)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    struct super_block *sb = inode->i_sb;
    cetrafs_inode_t raw;
    u32 my_node_id;
    bool present = false;
    int ret;

    if (cetrafs_sb_file_lock_enabled(sb))
        return -EOPNOTSUPP; /* default mount: the lock is already automatic */
    if (sb_rdonly(sb))
        return -EROFS;
    if (cetrafs_sb_is_fenced(sb))
        return -EIO; /* self-fenced: no new claims */

    ret = cetrafs_sb_get_node_id(sb, &my_node_id);
    if (ret)
        return ret;

    /* Killable (audit R21): an open can hold lock_mutex across a fence
     * and a replay (~210 s); a syscall queued behind it must still die. */
    if (mutex_lock_killable(&ci->lock_mutex))
        return -EINTR;

    if (ci->explicit_lock_file == file) {
        ret = 0; /* idempotent: this fd already holds it */
        goto out;
    }
    if (ci->explicit_lock_file) {
        ret = -EBUSY; /* another local fd holds it; one holder, one releaser */
        goto out;
    }

    /* A peer opener present now makes the claim below a claim that is
     * given straight back: two device writes per poll for a blocking
     * waiter, and every peer open landing inside that window refused
     * ETXTBSY for a lock that was never going to stand (audit
     * M-26). Asked read-only first; the check after the claim stays --
     * it is the one that decides, as only then is the set of openers
     * frozen. */
    if (!READ_ONCE(cetrafs_flock_no_precheck)) {
        ret = cetrafs_lock_foreign_reader_exists(sb, inode->i_ino, my_node_id, &present);
        if (!ret && present)
            ret = -EBUSY;
        if (ret)
            goto out;
    }

    cetrafs_invalidate_raw_inode(sb, inode->i_ino);
    ret = cetrafs_read_raw_inode(sb, inode->i_ino, &raw);
    if (!ret)
        ret = cetrafs_lock_raw_is_inode(inode, &raw);
    if (ret)
        goto out;

    {
        /* One CAS claims EXCLUSIVE for us, and only if the record is still
         * unlocked (allow_steal false) -- a peer already holding the lock
         * makes this -ETXTBSY. */
        struct cetrafs_lock_cas_ctx ctx = {
            .my_node_id = my_node_id,
            .generation = cetrafs_le64(raw.generation),
            .claim = true,
        };

        ret = cetrafs_lock_cas(inode->i_sb, inode->i_ino, &ctx, &raw);
        if (ret == -ETXTBSY) {
            /*
             * Held. If its holder is DEAD, nothing will ever release it:
             * the open path steps past a stale holder, but a holder that
             * died after this fd was opened left a blocking LOCK_EX
             * polling for ever -- the migration orchestrator's case when
             * the source host dies. Do what the open path does: fence
             * the holder, replay its journal (it may have died mid-write
             * on this very file), then displace exactly that holder's
             * claim and no other.
             */
            bool held = true;

            ret = cetrafs_lock_arm_stale_steal(inode, my_node_id, &raw, &ctx, "flock", &held);
            if (!held)
                return ret;
            if (ret)
                goto out;
            /* The mutex was down across the fence and the replay: another
             * local fd may have taken the lock meanwhile. */
            if (ci->explicit_lock_file) {
                ret = ci->explicit_lock_file == file ? 0 : -EBUSY;
                goto out;
            }
            ret = cetrafs_lock_cas(inode->i_sb, inode->i_ino, &ctx, &raw);
        }
        if (ret)
            goto out;
    }

    /* We now hold the on-disk lock, so no NEW peer can open the file:
     * every opener's presence swap refuses a foreign exclusive lock --
     * a nofilelock WRITER's too, which it once did not (audit
     * M7; tests/kernel/nofilelock_open_vs_flock.sh). But a peer that
     * opened it just before our claim is still in, and the lock's whole
     * promise is "no one else is using it" -- so detect a pre-existing
     * peer opener and back out rather than assert a false exclusivity.
     * Checking AFTER the claim (not before) means the set of possible
     * openers is frozen: only a peer already present can be found. */
    ret = cetrafs_lock_foreign_reader_exists(sb, inode->i_ino, my_node_id, &present);
    if (cetrafs_flock_reader_check_fail_once) {
        cetrafs_flock_reader_check_fail_once = false;
        ret = -EIO;
    }
    /* A check that could not run is not a check that passed: back out on
     * an error exactly as on a reader found, or flock would assert an
     * exclusivity nobody verified. */
    if (ret || present) {
        struct cetrafs_lock_cas_ctx rel = {
            .my_node_id = my_node_id,
            .generation = cetrafs_le64(raw.generation),
            .claim = false,
        };

        cetrafs_lock_give_back(inode, cetrafs_give_back_cas, &rel, "flock");
        atomic64_inc(&cetrafs_flock_backouts);
        if (!ret)
            ret = -EBUSY;
        goto out;
    }

    /*
     * The file is ours alone from here, and both cache predicates go back
     * to trusting what this node has in core. Under nofilelock this fd
     * was open while a peer -- the migration source -- kept writing, and
     * a peer that extended the file and stopped left a newer size and
     * tree on the device. Without this, the first append after the claim
     * landed at this node's old end of file, over the peer's extension
     * (tests/kernel/nofilelock_flock_reconcile.sh). Same reconcile as the
     * default mount's resume (cetrafs_lock_resume()), keyed the same way
     * on file_seq: a record stamped by us is our own newer state.
     *
     * A record that cannot be read or applied reconciles nothing, so the
     * claim is given back: a blocking LOCK_EX tries again, LOCK_NB sees
     * EWOULDBLOCK.
     */
    if (!READ_ONCE(cetrafs_flock_claim_no_reconcile)) {
        const u64 claim_gen = cetrafs_le64(raw.generation); /* what the claim was made against */

        cetrafs_invalidate_raw_inode(sb, inode->i_ino);
        ret = cetrafs_read_raw_inode(sb, inode->i_ino, &raw);
        if (!ret && cetrafs_lock_raw_is_inode(inode, &raw))
            ret = -ESTALE;
        if (!ret && cetrafs_lock_seq_is_peers(inode, &raw, my_node_id)) {
            cetrafs_tree_invalidate_cached(inode, &raw);
            ret = cetrafs_apply_raw_to_vfs_inode_sure(inode, &raw);
        }
        if (ret) {
            struct cetrafs_lock_cas_ctx rel = {
                .my_node_id = my_node_id,
                .generation = claim_gen,
                .claim = false,
            };

            pr_warn("flock: ino=%llu could not take the file as the device has it (%d) -- giving the lock back\n",
                    (unsigned long long) inode->i_ino, ret);
            cetrafs_lock_give_back(inode, cetrafs_give_back_cas, &rel, "flock");
            if (ret == -EBUSY)
                ret = -ETXTBSY; /* contended apply: a blocking LOCK_EX tries again */
            goto out;
        }
        /* The rest of resume's reconcile, which this is: forget the
         * noted stamp and the verdicts judged against it, and drop the
         * clean pages read before the handoff. A page-cache hit is served
         * before any trust predicate is asked, so only a drop removes a
         * page the source rewrote; the apply drops them only when it
         * runs, and from here the gate trusts this node's cache. */
        ci->file_seq_cached = U64_MAX;
        cetrafs_verdicts_invalidate(ci);
        if (inode->i_mapping)
            cetrafs_drop_clean_cache(inode);
    }

    ci->explicit_lock_file = file;
    ret = 0;

out:
    mutex_unlock(&ci->lock_mutex);
    return ret;
}

/*
 * The release behind flock(fd, LOCK_UN) and the fd's close. Clears the
 * on-disk EXCLUSIVE claim (only if it is still ours -- a CAS), leaving the
 * fd open. The migration orchestrator flock(LOCK_UN)s to open the handoff
 * window, then flock(LOCK_EX) again on the same fd to close it.
 *
 * Not a durability point, by design: the window opens while
 * the source still writes, so a flush here would cover nothing that
 * follows it. The destination's view at switchover is made durable by
 * the source's own flush (qemu's when it stops the VM) or close, and kept
 * fresh by nofilelock's file_seq gate. cetrafs_lock_suspend(), the
 * default mount's LOCK_UN, is different: it hands over a file this node
 * stops writing, so it drains and makes it durable first.
 * docs/internal/OPERATIONS.md ("LOCK_UN is not a durability point").
 */
static int cetrafs_lock_explicit_release(struct inode *inode, struct file *file)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    int ret;

    mutex_lock(&ci->lock_mutex);
    if (ci->explicit_lock_file != file) {
        ret = -EINVAL; /* this fd does not hold the explicit lock */
    } else {
        /* Only a clear that landed releases the holder. One that failed
         * used to be dropped and the holder forgotten: the lock stayed on
         * the device, ours and heartbeating, every peer open refused, and
         * this node's own LOCK_EX answered -ETXTBSY to itself for ever.
         * Failing, this fd still holds it: the orchestrator sees the
         * error, a LOCK_UN retries, and the close retries too. */
        ret = cetrafs_lock_clear_on_disk(inode);
        if (!ret)
            ci->explicit_lock_file = NULL;
    }
    mutex_unlock(&ci->lock_mutex);
    return ret;
}

/*
 * fcntl(2) byte-range locks -- classic POSIX and OFD alike -- are refused
 * by default. Served by the VFS they live in memory, on this node only:
 * the call succeeds and a process on another node takes the same range a
 * moment later, so the lock looks like protection and is none. The
 * cross-node lock here is flock(2) (cetrafs_flock()); cluster-wide byte
 * ranges are not implemented and will not be
 * (docs/internal/QEMU-LOCKING.md).
 *
 * Granted node-local, as a local filesystem would, in two cases:
 *  - nofilelock: the mount has handed cross-node exclusion to the layer
 *    above (docs/internal/BASICS.md), and a stock qemu's image locking
 *    -- which fails to open an image when these are refused -- is then
 *    exactly the node-local guard it is on any other filesystem. Read
 *    at the call, so a mode inherited from the cluster counts.
 *  - localposixlocks: the operator asked for the same on a mount with
 *    the file lock on, so a qemu with locking on still runs; the file
 *    lock remains the cross-node guard.
 * An unlock always goes to the VFS: with nothing granted it is a no-op,
 * and it keeps close's cleanup exact. tests/kernel/fcntl_lock_refused.sh.
 */
int cetrafs_posix_lock_refuse(struct file *file, int cmd, struct file_lock *fl)
{
    struct super_block *sb = file_inode(file)->i_sb;

    if (lock_is_unlock(fl) || !cetrafs_sb_file_lock_enabled(sb) || cetrafs_sb_posix_lock_local(sb)) {
        /* what vfs_lock_file() does with no hook, so a lock granted
         * here is released whenever its file closes */
        if (cmd == F_GETLK || cmd == F_OFD_GETLK) {
            posix_test_lock(file, fl);
            return 0;
        }
        return posix_lock_file(file, fl, NULL);
    }
    return -ENOLCK;
}

/*
 * ->flock: the standard flock(2) interface onto the userspace-driven
 * whole-file lock. flock(LOCK_EX) is a whole-file advisory exclusive lock
 * whose lifetime is the open file description (released when the fd and all
 * its dups close) -- the exact shape of this lock, so we map straight onto
 * it rather than inventing an ioctl. The other shared-disk/cluster
 * filesystems (NFS, GFS2, OCFS2) hook .flock for cross-node flock the same
 * way. Userspace uses flock(2), or the flock(1) command, and holds the
 * window open or closed by holding/releasing the lock on the fd.
 *
 * Exclusive-only (VMFS-style), matching the on-disk lock: LOCK_SH is
 * refused. The on-disk claim is non-blocking (a CAS), so LOCK_NB is one
 * shot and a blocking LOCK_EX becomes an interruptible poll -- what the
 * cluster filesystems do under their glock layer. We do NOT register a
 * local flock via locks_lock_file_wait(): local exclusion among this
 * node's own fds is the explicit_lock_file single-holder check in
 * cetrafs_lock_explicit_acquire(), and the fd's close is already a
 * durability+release boundary in cetrafs_lock_release().
 */
int cetrafs_flock(struct file *file, int cmd, struct file_lock *fl)
{
    struct inode *inode = file_inode(file);
    bool blocking = (cmd == F_SETLKW);
    bool lock_on = cetrafs_sb_file_lock_enabled(inode->i_sb);
    unsigned int poll_ms = CETRAFS_FLOCK_POLL_MS;
    int mover_rounds = 0;
    u32 me;
    int ret;

    if (!(fl->c.flc_flags & FL_FLOCK))
        return -ENOLCK; /* only real flock(2), not emulated posix/OFD */

    /*
     * On an ordinary filesystem flock(2) is advisory and open to any fd.
     * Here it drives a MANDATORY, cluster-wide lock: LOCK_EX under
     * nofilelock refuses every peer open of the file, and LOCK_UN on the
     * default mount suspends this node's lock, so the file's real writer
     * gets ETXTBSY on every write. So both need what a writer has -- a fd
     * open for writing -- or CAP_SYS_ADMIN; a read-only fd gets EBADF, as
     * a write lock through one does under fcntl(2) (audit,
     * section 4; docs/internal/OPERATIONS.md;
     * tests/kernel/flock_needs_writable_fd.sh).
     */
    if (!(file->f_mode & FMODE_WRITE) && !capable(CAP_SYS_ADMIN))
        return -EBADF;

    if (lock_is_unlock(fl)) {
        /* Default mount: give the automatic lock back for this inode,
         * keeping the file open -- the handoff window. Elsewhere: drop
         * the fd's explicit lock. Unlocking what we do not hold is a
         * no-op success in both, per flock(2). */
        if (lock_on)
            return cetrafs_lock_suspend(inode, file);
        /* -EINVAL is "this fd holds nothing": the no-op. Any other
         * error is a release that did not happen, and this fd still
         * holds the lock (cetrafs_lock_explicit_release()). */
        ret = cetrafs_lock_explicit_release(inode, file);
        return ret == -EINVAL ? 0 : ret;
    }
    if (!lock_is_write(fl))
        return -EOPNOTSUPP; /* exclusive-only: no shared (LOCK_SH) lock */

    for (;;) {
        /* Default mount: take a suspended lock back (and answer "yes, it
         * is yours" when it never left). Elsewhere: the explicit claim. */
        ret = lock_on ? cetrafs_lock_resume(inode) : cetrafs_lock_explicit_acquire(inode, file);
        if (ret != -EBUSY && ret != -ETXTBSY)
            return ret; /* 0, or terminal (-EOPNOTSUPP default mount, -EROFS, -EIO) */
        /* Held by a peer's background move of the file: ask for it
         * back and try again at once. Polling it instead waited out
         * the whole pass -- and LOCK_NB answered EWOULDBLOCK for a
         * file nobody was using (class 43). */
        if (mover_rounds < 3 && !cetrafs_sb_get_node_id(inode->i_sb, &me)) {
            int w = cetrafs_lock_ask_mover(inode, me);

            if (w < 0)
                return w;
            if (w > 0) {
                mover_rounds++;
                continue;
            }
        }
        if (!blocking)
            return -EWOULDBLOCK; /* LOCK_NB and contended */
        /* Blocking LOCK_EX: wait for the holder (local or a peer) to
         * release. Interruptible so a signal (or kill) does not wedge.
         * A peer that keeps the file open is waited for with backoff:
         * each look is a forced-fresh read, and a VM's open lasts
         * minutes, not milliseconds (M-26). */
        if (msleep_interruptible(poll_ms))
            return -EINTR;
        if (ret == -EBUSY && !READ_ONCE(cetrafs_flock_no_precheck))
            poll_ms = min(poll_ms * 2, CETRAFS_FLOCK_POLL_MAX_MS);
    }
}

static bool cetrafs_defrag_ignore_readers;
cetrafs_test_param(defrag_ignore_readers, cetrafs_defrag_ignore_readers, bool, 0644);
MODULE_PARM_DESC(defrag_ignore_readers, "TEST ONLY: defrag a file a peer has open for read");

/* TEST ONLY: pause the defrag pin just before it takes lock_mutex. */
static unsigned int cetrafs_defrag_begin_stall_ms;
cetrafs_test_param(defrag_begin_stall_ms, cetrafs_defrag_begin_stall_ms, uint, 0644);
MODULE_PARM_DESC(defrag_begin_stall_ms, "TEST ONLY: pause the defrag pin before it takes lock_mutex");

/*
 * Defrag needs the file to itself, and the exclusive lock alone does not
 * say that: a peer that opened the file for READ holds no lock, it is
 * only a bit in read_open_nodes, and the lock claim never looked there.
 * Relocating frees the old blocks, so a peer still reading through its
 * map of them could be handed another file's data. Asked once the lock
 * is OURS, which is what makes the answer final -- no peer open, read or
 * write, gets past a live holder's lock (cetrafs_lock_open()).
 *
 * noinline: the reader check carries its own cetrafs_inode_t, and
 * inlined next to the caller's that is 1360 bytes of frame -- over
 * CONFIG_FRAME_WARN=1024 on the kernels this ships to.
 */
static noinline int cetrafs_defrag_check_sole(struct inode *inode, u32 my_node_id)
{
    bool reader = false;
    int ret;

    if (cetrafs_defrag_ignore_readers)
        return 0;
    ret = cetrafs_lock_foreign_reader_exists(inode->i_sb, inode->i_ino, my_node_id, &reader);
    if (ret)
        return ret;
    return reader ? -EBUSY : 0;
}

/* Files this node has pinned for a relocation right now (procfs
 * defrag_pinned): a peer refused an open can be told apart from a
 * writer by it. */
static atomic_t cetrafs_defrag_pins = ATOMIC_INIT(0);
u32 cetrafs_defrag_pin_count(void)
{
    return (u32) atomic_read(&cetrafs_defrag_pins);
}

/* TEST ONLY: defrag runs on a nofilelock mount, for a file no peer has
 * open, as it did from audit A-14 until issue 13 -- the pin's
 * nofilelock path (tests/kernel/defrag_nofilelock.sh) and the control of
 * tests/kernel/nofilelock_no_defrag.sh. */
static bool cetrafs_defrag_nofilelock;
cetrafs_test_param(defrag_nofilelock, cetrafs_defrag_nofilelock, bool, 0644);
MODULE_PARM_DESC(defrag_nofilelock, "TEST ONLY: defrag runs on a nofilelock mount, as 0.10.x did");

bool cetrafs_defrag_nofilelock_refused(void)
{
    return !READ_ONCE(cetrafs_defrag_nofilelock);
}

/*
 * Pin this node's on-disk exclusive lock for the incremental defrag
 * mover (defrag.c). Two cases:
 *  - a local writer holds the lock (file lock on): it is already ours,
 *    so just pin it, and the last writer's close leaves the release to
 *    cetrafs_lock_defrag_end();
 *  - otherwise (always under nofilelock): claim it as a write-open does,
 *    one compare-and-swap that lands only on an unlocked record, as
 *    RELOCATING so a peer that wants the file can ask for it back. A
 *    lock anybody holds, a stale node's included, is -EBUSY: reclaiming
 *    a stale holder is left to a real open.
 * Either way a peer with the file open for read refuses the pin
 * (cetrafs_defrag_check_sole()); local readers do not. A write-open
 * that arrives while pinned proceeds (the owner is this node), and its
 * close hands the release back here.
 */
static int __cetrafs_lock_defrag_begin(struct inode *inode, bool zscan);

int cetrafs_lock_defrag_begin(struct inode *inode)
{
    return __cetrafs_lock_defrag_begin(inode, false);
}

/*
 * The same pin around one give-back step of the zero scan (zscan.c),
 * released by cetrafs_lock_defrag_end(). The scan judges a range zero
 * and frees it; a peer that opened, wrote that range and closed in
 * between -- possible under nofilelock, where no lock is held and a
 * data-only write stamps nothing the publish compares -- would lose its
 * write. Pinned, no peer can open across the step: an open honours the
 * pin and waits for it (cetrafs_lock_wait_yield()), and a peer already
 * in the file refuses it. Taken under nofilelock too, unlike a defrag
 * pass: it is held for one step of a few MiB, never for a pass, and
 * never while a peer is in the file -- the scan does not run then.
 */
int cetrafs_lock_zscan_pin(struct inode *inode)
{
    return __cetrafs_lock_defrag_begin(inode, true);
}

static int __cetrafs_lock_defrag_begin(struct inode *inode, bool zscan)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    struct super_block *sb = inode->i_sb;
    bool lock_on = cetrafs_sb_file_lock_enabled(sb);
    cetrafs_inode_t raw;
    u32 my_node_id;
    int ret;

    if (cetrafs_sb_is_fenced(sb))
        return -EIO;

    /* The defragmenter's safety RESTS on pinning the file's lock so no
     * peer can write it mid-relocation. Under nofilelock no open TAKES
     * that lock, but every open HONOURS one present on the record, in
     * both modes (cetrafs_lock_open()), and a nofilelock write-open
     * publishes its presence bit by a swap that refuses it. So the pin
     * is the same swap there: a peer present before it is seen by the
     * check after it, and a peer arriving after it asks it to step
     * aside. What nofilelock changes is only who holds the lock -- never
     * a local writer, so the pin always claims it, and always gives it
     * back (defrag_owns_lock).
     *
     * And still refused: nofilelock disables defrag (docs/internal/
     * BASICS.md). Allowed there, the background pass kept taking a VM
     * image qemu was filling -- each pass holding the file's lock -- and
     * a disk move ran at a few MB/s against hundreds (issue 13). The
     * path above is kept, reachable only under TEST ONLY
     * defrag_nofilelock; cetrafs_sb_defrag_allowed() stops the janitor
     * and the ioctl before they get here. */
    if (!lock_on && !zscan && cetrafs_defrag_nofilelock_refused())
        return -EOPNOTSUPP;

    ret = cetrafs_sb_get_node_id(sb, &my_node_id);
    if (ret)
        return ret;

    if (cetrafs_defrag_begin_stall_ms)
        msleep(cetrafs_defrag_begin_stall_ms); /* TEST ONLY */
    /* Killable (audit R21): an open can hold lock_mutex across a fence
     * and a replay (~210 s); a syscall queued behind it must still die. */
    if (mutex_lock_killable(&ci->lock_mutex))
        return -EINTR;

    /* Suspended: the lock this pass would pin is not ours right now, and
     * "local writers exist, so it is already ours" -- the premise the pin
     * below is built on -- is false. A peer may be writing the very
     * blocks the mover would relocate.
     *
     * Under lock_mutex, which the suspend sets the flag under and which
     * makes it refuse a pinned file: checked before taking it, a suspend
     * that landed in between went unseen, and the mover pinned and
     * relocated a file just handed to a peer
     * (tests/kernel/defrag_vs_suspend.sh). */
    if (ci->lock_suspended) {
        ret = -EBUSY;
        goto out;
    }
    /* A suspend is waiting for a pass to stop: do not start another
     * under it (see defrag_stop_asks). */
    if (atomic_read(&ci->defrag_stop_asks)) {
        ret = -EBUSY;
        goto out;
    }

    if (ci->defrag_pinned) {
        ret = -EBUSY; /* another pass is already pinned on this inode */
        goto out;
    }

    if (lock_on && atomic_read(&ci->lock_writer_count) > 0) {
        /* The lock is already ours via local writers -- but a peer that
         * opened for read BEFORE our writer did is still in. */
        ret = cetrafs_defrag_check_sole(inode, my_node_id);
        if (ret)
            goto out;
        ci->defrag_pinned = true;
        atomic_inc(&cetrafs_defrag_pins);
        goto out;
    }

    /* Idle file: claim the lock the same way a write-open does -- one
     * atomic compare-and-swap that only lands on a still-unlocked
     * record. A real open winning the race just makes this fail
     * -ETXTBSY, which is reported as -EBUSY: "not idle, skip". */
    cetrafs_invalidate_raw_inode(sb, inode->i_ino);
    ret = cetrafs_read_raw_inode(sb, inode->i_ino, &raw);
    if (ret)
        goto out;

    if (cetrafs_le64(raw.generation) != cetrafs_inode_get_generation(inode)) {
        ret = -ESTALE; /* number reused for a different file meanwhile */
        goto out;
    }
    if (cetrafs_le32(raw.lock_mode) != CETRAFS_LOCK_NONE || cetrafs_le32(raw.nlink) == 0) {
        ret = -EBUSY;
        goto out;
    }

    {
        /* RELOCATING, not EXCLUSIVE: a peer that wants the file may ask
         * for it back, and the move stops at its next step
         * (cetrafs_lock_wait_yield()). */
        struct cetrafs_lock_cas_ctx ctx = {
            .my_node_id = my_node_id,
            .generation = cetrafs_le64(raw.generation),
            .claim = true,
            .relocating = true,
        };

        ret = cetrafs_lock_cas(inode->i_sb, inode->i_ino, &ctx, &raw);
        if (ret) {
            ret = (ret == -ETXTBSY) ? -EBUSY : ret;
            goto out;
        }
        /* As the open: the file sector in `raw` predates the claim. */
        ret = cetrafs_lock_reread_claimed(inode, &raw);
        if (ret) {
            cetrafs_lock_give_back(inode, cetrafs_give_back_clear, NULL, "defrag");
            goto out;
        }
    }

    ret = cetrafs_defrag_check_sole(inode, my_node_id);
    if (ret) {
        /* Give back the lock we took for nothing: no local writer
         * exists to release it later. */
        cetrafs_lock_give_back(inode, cetrafs_give_back_clear, NULL, "defrag");
        goto out;
    }

    /*
     * What an open does at this boundary, and the pin is one: the file
     * was idle, so a peer may have written and closed it since this node
     * last looked. The move plans from this node's view and its final
     * publish takes size and times from the in-core inode, so a stale
     * one put the peer's file back to this node's last size -- and a
     * leaf cached before the peer's in-place append dropped its extents
     * (tests/kernel/defrag_fresh_leaf.sh). Same rule as the open: a
     * record last stamped by a peer is applied, and a tree that is
     * then cold is dropped here, where no buffer or folio is held.
     */
    if (cetrafs_lock_seq_is_peers(inode, &raw, my_node_id)) {
        /* Applied, or no pass: the final publish takes size and times
         * from core (defrag.c), and a silent decline left the old ones
         * there. */
        int aret = cetrafs_apply_raw_to_vfs_inode_sure(inode, &raw);

        if (aret) {
            cetrafs_lock_give_back(inode, cetrafs_give_back_clear, NULL, "defrag");
            ret = aret == -ESTALE ? -ESTALE : -EBUSY;
            goto out;
        }
    }
    if (cetrafs_tree_is_cold(ci))
        cetrafs_lock_reconcile_cold(inode, &raw);

    ci->defrag_pinned = true;
    ci->defrag_owns_lock = !lock_on;
    atomic_inc(&cetrafs_defrag_pins);
    ret = 0;

out:
    mutex_unlock(&ci->lock_mutex);
    return ret;
}

/* TEST ONLY: fail the next defrag_end's lock clear, as a device error
 * would. tests/kernel/lock_clear_deferred.sh. */
static bool cetrafs_defrag_clear_fail_once;
cetrafs_test_param(defrag_clear_fail_once, cetrafs_defrag_clear_fail_once, bool, 0644);
MODULE_PARM_DESC(defrag_clear_fail_once, "TEST ONLY: the next defrag_end lock clear fails with -EIO");

void cetrafs_lock_defrag_end(struct inode *inode)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);

    mutex_lock(&ci->lock_mutex);
    bool owns = ci->defrag_owns_lock;

    if (ci->defrag_pinned)
        atomic_dec(&cetrafs_defrag_pins);
    ci->defrag_pinned = false;
    ci->defrag_owns_lock = false;
    /* If writers appeared during the move, release duty is theirs again
     * (their last close now takes the normal path). If none remain --
     * either there never were any, or they closed while we were pinned
     * -- the on-disk lock is ours to put back.
     *
     * A clear that fails is queued for the heartbeat, like a close's.
     * It used to be logged and forgotten: the lock stayed on the record
     * of a node that keeps beating, which stale reclaim never touches,
     * and every peer got -ETXTBSY until this node opened and closed the
     * file again. */
    /* nofilelock (owns): the pin's claim is the pin's to give back,
     * local writers or not -- unless a flock(LOCK_EX) taken meanwhile has
     * made it that holder's, whose release clears it. */
    if (atomic_read(&ci->lock_writer_count) == 0 || (owns && !ci->explicit_lock_file)) {
        int ret;

        if (cetrafs_defrag_clear_fail_once) {
            cetrafs_defrag_clear_fail_once = false; /* test-only */
            ret = -EIO;
        } else {
            ret = cetrafs_lock_clear_on_disk(inode);
        }
        if (ret) {
            pr_err("lock: ino=%llu defrag could not give the lock back (%d) -- queued for retry\n",
                   (unsigned long long) inode->i_ino, ret);
            cetrafs_sb_flock_defer(inode->i_sb, inode->i_ino, cetrafs_inode_get_generation(inode));
        }
    }
    mutex_unlock(&ci->lock_mutex);
}

/* defrag.c's dedup latch: one queued background request per inode. */
bool cetrafs_lock_defrag_try_queue(struct inode *inode)
{
    return atomic_cmpxchg(&CETRAFS_I(inode)->defrag_queued, 0, 1) == 0;
}

void cetrafs_lock_defrag_unqueue(struct inode *inode)
{
    atomic_set(&CETRAFS_I(inode)->defrag_queued, 0);
}

/* The zero scan's latch (zscan.c): one request per inode, and none
 * before zscan_next -- set when a pass ends, so a file a peer keeps
 * coming back to is not scanned at every trigger. */
bool cetrafs_lock_zscan_try_queue(struct inode *inode)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);

    if (time_before(jiffies, READ_ONCE(ci->zscan_next)))
        return false;
    return atomic_cmpxchg(&ci->zscan_queued, 0, 1) == 0;
}

void cetrafs_lock_zscan_unqueue(struct inode *inode, unsigned int quiet_secs)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);

    WRITE_ONCE(ci->zscan_next, jiffies + (unsigned long) quiet_secs * HZ);
    atomic_set(&ci->zscan_queued, 0);
}

/*
 * A file the janitor just declined (sparse, or no run to move it into)
 * is declined again by the next attempt, and the per-extent trigger in
 * the append path re-queued it on EVERY new extent: a file filled in
 * random order makes one per write, so the worker cycled flat out --
 * iget, a forced record read, the analysis under inode_lock -- at the
 * rate the file was written, competing with that write for the device
 * (0.6 forced reads per 4 KiB write, measured on a delay device). After
 * a decline the APPEND trigger stays quiet for a while; the close-time
 * trigger and the cancel hand-back do not consult this.
 */
void cetrafs_lock_defrag_quiet_for(struct inode *inode, unsigned int secs)
{
    WRITE_ONCE(CETRAFS_I(inode)->defrag_quiet_until, jiffies + (unsigned long) secs * HZ);
}

/* A background pass on this file ended: no trigger -- append, close,
 * re-judge or hand-back -- queues it again for 'secs' (defrag.c's
 * consider()). */
void cetrafs_lock_defrag_pass_done(struct inode *inode, unsigned int secs)
{
    WRITE_ONCE(CETRAFS_I(inode)->defrag_next_pass, jiffies + (unsigned long) secs * HZ);
}

bool cetrafs_lock_defrag_too_soon(struct inode *inode)
{
    return time_before(jiffies, READ_ONCE(CETRAFS_I(inode)->defrag_next_pass));
}

void cetrafs_lock_defrag_yielded_for(struct inode *inode, unsigned int secs)
{
    WRITE_ONCE(CETRAFS_I(inode)->defrag_yielded_until, jiffies + (unsigned long) secs * HZ);
}

void cetrafs_lock_defrag_rejudge_on_close(struct inode *inode)
{
    WRITE_ONCE(CETRAFS_I(inode)->defrag_rejudge, true);
}

bool cetrafs_lock_defrag_stop_asked(struct inode *inode)
{
    return atomic_read(&CETRAFS_I(inode)->defrag_stop_asks) > 0;
}

bool cetrafs_lock_defrag_yielded(struct inode *inode)
{
    return time_before(jiffies, READ_ONCE(CETRAFS_I(inode)->defrag_yielded_until));
}

bool cetrafs_lock_defrag_quiet(struct inode *inode)
{
    return time_before(jiffies, READ_ONCE(CETRAFS_I(inode)->defrag_quiet_until));
}

/* Is the file open for write on this node right now? Its last close
 * then takes the normal path, janitor trigger included. */
bool cetrafs_lock_has_local_writer(struct inode *inode)
{
    return atomic_read(&CETRAFS_I(inode)->lock_writer_count) > 0;
}

/* Defined below, next to the public wrapper it came from. */
static int cetrafs_foreign_claim_from_raw(struct super_block *sb,
                                          const cetrafs_inode_t *rawp,
                                          u32 my_node_id,
                                          bool *out_exists,
                                          bool *out_repaired);

/* TEST ONLY: a stale node's presence bit is cleared whatever its journal
 * says, as before audit F-37 -- the control of
 * tests/kernel/dead_reader_bit_awaits_replay.sh. */
static bool cetrafs_reader_clear_dirty_ok;
cetrafs_test_param(reader_clear_dirty_ok, cetrafs_reader_clear_dirty_ok, bool, 0644);
MODULE_PARM_DESC(reader_clear_dirty_ok, "TEST ONLY: a stale node's presence bit is cleared though its journal is dirty");

/* Counters for the I/O-path verdict and its deferred reclaims (procfs
 * info; tests/kernel/verdict_refill_single_flight.sh). */
atomic64_t cetrafs_verdict_fill_fences = ATOMIC64_INIT(0);
atomic64_t cetrafs_reader_reclaims_deferred = ATOMIC64_INIT(0);

/* The decision half of cetrafs_lock_foreign_reader_exists(), from a
 * record the caller has already read fresh. Callers entitled to write
 * reclaim inline. */
static int cetrafs_foreign_reader_from_raw(struct super_block *sb,
                                           u64 ino,
                                           const cetrafs_inode_t *rawp,
                                           u32 my_node_id,
                                           u64 ignore,
                                           bool *out_exists)
{
    return cetrafs_foreign_reader_from_raw_mode(sb, ino, rawp, my_node_id, ignore, out_exists,
                                                CETRAFS_READER_RECLAIM);
}

static int cetrafs_foreign_reader_from_raw_mode(struct super_block *sb,
                                                u64 ino,
                                                const cetrafs_inode_t *rawp,
                                                u32 my_node_id,
                                                u64 ignore,
                                                bool *out_exists,
                                                enum cetrafs_reader_mode mode)
{
    const cetrafs_inode_t raw = *rawp;
    u64 others;
    int ret;

    *out_exists = false;
    (void) ret;

    others = cetrafs_le64(raw.read_open_nodes) & ~ignore & ~(1ULL << (my_node_id % CETRAFS_MAX_READER_NODES));
    while (others) {
        u32 n = (u32) __ffs64(others);
        bool stale = false;

        others &= ~(1ULL << n);

        if (cetrafs_node_is_stale(sb, n, &stale) == 0 && stale) {
            struct cetrafs_lock_cas_ctx rctx = {
                .my_node_id = n, /* clear THAT node's bit, not ours */
                .generation = cetrafs_le64(raw.generation),
                .reader_op = CETRAFS_READER_CLEAR,
                /* Only the incarnation judged: a bit that node stamped
                 * again after re-attaching is a live reader (F10). */
                .check_incarnation = true,
                .steal_incarnation = cetrafs_le32(raw.read_open_incarnation[n % CETRAFS_MAX_READER_NODES]),
            };
            /*
             * nofilelock: a dead node's bit is what sends the next open of
             * this file through a replay of its journal first (the open
             * hook in cetrafs_lock_open()). Cleared while that journal is
             * still dirty, the open skips the replay, the file runs past
             * the dead node's last tree writes, and the heartbeat's redo
             * lands on top of the live writer's -- M-20 by another door
             * (audit F-37). Kept, and counted as a reader,
             * until the journal is clean: a destroy goes the orphan way,
             * whose reclaim replays it first (scrub.c). A read that fails
             * counts it too.
             */
            if (!cetrafs_sb_file_lock_enabled(sb) && !READ_ONCE(cetrafs_reader_clear_dirty_ok)) {
                bool dirty = true;

                if (cetrafs_journal_node_is_dirty(sb, n, &dirty) || dirty) {
                    *out_exists = true;
                    return 0;
                }
            }
            if (mode == CETRAFS_READER_DEFER) {
                /* The data path's question. A stale bit is a reader still
                 * present: count it, and leave the fence and the clear to
                 * the heartbeat -- never a fence or a CAS from an I/O
                 * path (audit M-11). A read-only mount writes nothing at
                 * all, so it only counts. */
                if (!sb_rdonly(sb)) {
                    cetrafs_sb_reader_reclaim_defer(sb, ino);
                    atomic64_inc(&cetrafs_reader_reclaims_deferred);
                }
                *out_exists = true;
                return 0;
            }
            if (mode == CETRAFS_READER_RECLAIM_FILL)
                atomic64_inc(&cetrafs_verdict_fill_fences); /* test-only control */
            if (cetrafs_node_fence_peer(sb, n, "a read-open reference")) {
                /* Not revoked: it may still be reading. Count it. */
                *out_exists = true;
                return 0;
            }
            cetrafs_node_test_stall_before_swap();
            ret = cetrafs_lock_cas(sb, ino, &rctx, NULL);
            if (ret < 0)
                pr_warn_ratelimited("ino=%llu could not clear stale node %u's reader bit\n", (unsigned long long) ino,
                                    n);
            else if (ret == 0 && rctx.moved) {
                /* It came back and opened the file again: its bit carries
                 * the new incarnation, and the swap left it alone. */
                *out_exists = true;
                return 0;
            }
            continue;
        }

        *out_exists = true; /* a live peer is reading it */
        return 0;
    }

    return 0;
}

/*
 * Does a LIVE node other than us currently hold 'ino' open for read?
 *
 * The read-side counterpart to cetrafs_foreign_claim_from_raw() below,
 * for the same reason: before
 * destroying a file's data blocks, find out whether anyone is still
 * looking at them. A reader holds no lock -- it only published a bit in
 * read_open_nodes -- so this is the only trace it leaves.
 *
 * A bit belonging to a STALE node is ignored and opportunistically
 * cleared: that node is gone, its fd went with it, and leaving the bit
 * set would block this file from ever being unlinked again. Same
 * reclaim posture as every other stale claim here. Our own bit is
 * ignored too -- a local reader is already handled correctly, since
 * this node's own frees are deferred to evict_inode().
 */
int cetrafs_lock_foreign_reader_exists(struct super_block *sb, u64 ino, u32 my_node_id, bool *out_exists)
{
    cetrafs_inode_t raw;
    int ret;

    *out_exists = false;
    cetrafs_invalidate_raw_inode(sb, ino);
    ret = cetrafs_read_raw_inode(sb, ino, &raw);
    if (ret)
        return ret;
    return cetrafs_foreign_reader_from_raw(sb, ino, &raw, my_node_id, 0, out_exists);
}

/*
 * Both questions from ONE forced-fresh read.
 *
 * "Is a live peer writing this file?" and "is a live peer reading it?"
 * are asked together at every point that is about to destroy a file --
 * unlink, rename's replace path, and eviction -- and each used to
 * invalidate and re-read the same record for itself. Measured on one
 * unlink that is four forced-fresh reads of one record: two here and
 * two again in evict_inode, out of 33 reads for the whole operation,
 * each a round trip of tens of milliseconds on a real LUN.
 *
 * The ordering is not arbitrary. The claim check runs first because the
 * reader check can CAS the record (clearing a dead node's reader bit),
 * and because the claim check's own stale-holder branch REPLAYS that
 * node's journal -- which can rewrite any block, this record included.
 * So on that branch, and only on it, the record is re-read before the
 * reader question is asked of it.
 */
/* ... and, when 'out_raw' is set, the record the verdict was judged
 * from: the last forced-fresh read (cetrafs_lock_foreign_user_settled_fill()). */
static int cetrafs_lock_foreign_user_judged_raw(struct super_block *sb,
                                                u64 ino,
                                                u32 my_node_id,
                                                bool *out_writer,
                                                bool *out_reader,
                                                u32 *judged_owner,
                                                u64 *judged_readers,
                                                cetrafs_inode_t *out_raw)
{
    cetrafs_inode_t raw;
    bool repaired = false;
    int ret;

    *out_writer = false;
    *out_reader = false;

    cetrafs_invalidate_raw_inode(sb, ino);
    ret = cetrafs_read_raw_inode(sb, ino, &raw);
    if (ret)
        return ret;

    ret = cetrafs_foreign_claim_from_raw(sb, &raw, my_node_id, out_writer, &repaired);
    if (ret || *out_writer) {
        if (!ret && out_raw)
            *out_raw = raw;
        return ret;
    }

    if (repaired) {
        cetrafs_invalidate_raw_inode(sb, ino);
        ret = cetrafs_read_raw_inode(sb, ino, &raw);
        if (ret)
            return ret;
    }
    if (out_raw)
        *out_raw = raw;

    /* What was judged: a lock still here belongs to a holder found
     * stale (a live one returned above), and every presence bit is
     * either judged live below or cleared by it. */
    if (judged_owner)
        *judged_owner = (cetrafs_lock_mode_held(cetrafs_le32(raw.lock_mode)) &&
                         cetrafs_le32(raw.lock_owner_node) != my_node_id)
                            ? cetrafs_le32(raw.lock_owner_node)
                            : CETRAFS_NODE_ID_NONE;
    if (judged_readers)
        *judged_readers = cetrafs_le64(raw.read_open_nodes) & ~(1ULL << (my_node_id % CETRAFS_MAX_READER_NODES));
    return cetrafs_foreign_reader_from_raw(sb, ino, &raw, my_node_id, 0, out_reader);
}

int cetrafs_lock_foreign_user_judged(struct super_block *sb,
                                     u64 ino,
                                     u32 my_node_id,
                                     bool *out_writer,
                                     bool *out_reader,
                                     u32 *judged_owner,
                                     u64 *judged_readers)
{
    return cetrafs_lock_foreign_user_judged_raw(sb, ino, my_node_id, out_writer, out_reader, judged_owner,
                                                judged_readers, NULL);
}

int cetrafs_lock_foreign_user_exists(struct super_block *sb,
                                     u64 ino,
                                     u32 my_node_id,
                                     bool *out_writer,
                                     bool *out_reader)
{
    return cetrafs_lock_foreign_user_judged(sb, ino, my_node_id, out_writer, out_reader, NULL, NULL);
}

/* Is 'ino' exclusively locked by a LIVE node other than 'my_node_id'?
 * Judged from a record the caller has already read fresh. A lock held by
 * a STALE node does not block: on that branch the holder is fenced and
 * its journal replayed, as cetrafs_lock_open() does. *out_repaired says
 * whether this took the stale-holder branch, which replays that node's
 * journal and can therefore have rewritten ANY block -- including this
 * record -- so a caller that goes on to inspect the same record must
 * re-read it first. */
static int cetrafs_foreign_claim_from_raw(struct super_block *sb,
                                          const cetrafs_inode_t *rawp,
                                          u32 my_node_id,
                                          bool *out_exists,
                                          bool *out_repaired)
{
    const cetrafs_inode_t raw = *rawp;
    int ret;

    *out_exists = false;
    if (out_repaired)
        *out_repaired = false;

    if (cetrafs_lock_mode_held(cetrafs_le32(raw.lock_mode)) && cetrafs_le32(raw.lock_owner_node) != my_node_id) {
        bool stale = false;

        ret = cetrafs_node_is_stale(sb, cetrafs_le32(raw.lock_owner_node), &stale);
        if (ret)
            return ret;

        /* Treating a stale holder's claim as "no live claim" lets the
         * caller (dir.c's unlink/rename-replace) go on to free this
         * file's blocks -- so first replay the dead holder's journal,
         * repairing anything it was mid-writing before those blocks are
         * freed/reused. Callers run inside dir.c's ns-locked workers. */
        if (stale) {
            ret = cetrafs_node_fence_peer(sb, cetrafs_le32(raw.lock_owner_node), "a file lock");
            if (ret == -EBUSY)
                return -ETXTBSY; /* its owner came back: a live holder */
            if (ret)
                return ret;
            ret = cetrafs_journal_replay_node_scoped(sb, cetrafs_le32(raw.lock_owner_node), /*wait_for_claim=*/true,
                                                     cetrafs_le64(raw.ino));
            if (ret)
                return ret;
            if (out_repaired)
                *out_repaired = true;
            /* The caller frees on "no live claim": not if the holder
             * took this lock again after re-attaching. That lock carries
             * a new incarnation (F10), so read the record again and
             * require the claim still be the one judged. */
            {
                cetrafs_inode_t now;

                cetrafs_invalidate_raw_inode(sb, cetrafs_le64(raw.ino));
                ret = cetrafs_read_raw_inode(sb, cetrafs_le64(raw.ino), &now);
                if (ret)
                    return ret;
                if (cetrafs_lock_mode_held(cetrafs_le32(now.lock_mode)) &&
                    (cetrafs_le32(now.lock_owner_node) != cetrafs_le32(raw.lock_owner_node) ||
                     cetrafs_le32(now.lock_owner_incarnation) != cetrafs_le32(raw.lock_owner_incarnation)))
                    stale = false; /* taken since, by a live incarnation */
            }
        }

        *out_exists = !stale;
    }

    return 0;
}

/*
 * The orphan scrub's question about a DEAD record (nlink 0) that still
 * carries claims: does any belong to a node that is alive? Each dead
 * holder is fenced and its journal replayed, its presence bit cleared
 * (cetrafs_lock_foreign_user_exists()) and its lock cleared here. 0
 * when the record now carries no claim at all; -EBUSY when a live one,
 * or this node's own, remains -- this node's are its retry queues'
 * (cetrafs_lock_retry_presence(), cetrafs_lock_retry_deferred()).
 *
 * The scrub used to skip any such record for good: a peer that died
 * holding a deleted file open left its bit, and the number and every
 * block of the file leaked until fsck.
 */
int cetrafs_lock_clear_dead_claims(struct super_block *sb, u64 ino, u32 my_node_id)
{
    u64 bit = 1ULL << (my_node_id % CETRAFS_MAX_READER_NODES);
    bool writer = false, reader = false;
    cetrafs_inode_t raw;
    int ret;

    ret = cetrafs_lock_foreign_user_exists(sb, ino, my_node_id, &writer, &reader);
    if (ret)
        return ret;
    if (writer || reader)
        return -EBUSY;

    cetrafs_invalidate_raw_inode(sb, ino);
    ret = cetrafs_read_raw_inode(sb, ino, &raw);
    if (ret)
        return ret;
    if (cetrafs_le64(raw.read_open_nodes) & bit)
        return -EBUSY;
    if (cetrafs_lock_mode_held(cetrafs_le32(raw.lock_mode))) {
        u32 owner = cetrafs_le32(raw.lock_owner_node);
        struct cetrafs_lock_cas_ctx ctx = {
            .generation = cetrafs_le64(raw.generation),
            .steal_release = true,
            .steal_from = owner,
            .steal_incarnation = cetrafs_le32(raw.lock_owner_incarnation),
        };

        if (owner == my_node_id)
            return -EBUSY;
        /* Judged stale, fenced and replayed by the check above. */
        ret = cetrafs_lock_cas(sb, ino, &ctx, NULL);
        if (ret < 0)
            return ret;
        if (ret == 0 && ctx.moved)
            return -EBUSY; /* its node took it again since: live (F10) */
        pr_info("scrub: ino=%llu cleared dead node %u's lock on a deleted file\n", (unsigned long long) ino, owner);
    }

    cetrafs_invalidate_raw_inode(sb, ino);
    ret = cetrafs_read_raw_inode(sb, ino, &raw);
    if (ret)
        return ret;
    return (cetrafs_le64(raw.read_open_nodes) || cetrafs_le32(raw.lock_mode) != CETRAFS_LOCK_NONE) ? -EBUSY : 0;
}

/*
 * If the file's lock is a live peer's RELOCATING or YIELD pin -- a
 * background defrag of a file nobody is using -- ask for it back and
 * wait for the mover to step aside (cetrafs_lock_wait_yield()).
 * 1: it did, judge again; 0: no such pin (a real writer, a dead holder
 * the caller's own path deals with, nothing), or it would not let go in
 * time; <0: an error, -EINTR for a kill. lock_yield_wait_ms=0 turns the
 * asking off.
 */
static int cetrafs_lock_ask_mover(struct inode *inode, u32 my_node_id)
{
    struct super_block *sb = inode->i_sb;
    cetrafs_inode_t *raw = kmalloc(sizeof(*raw), GFP_NOFS);
    bool stale = false;
    u32 m, owner;
    int ret;

    if (!raw)
        return -ENOMEM;
    cetrafs_invalidate_raw_inode(sb, inode->i_ino);
    ret = cetrafs_read_raw_inode(sb, inode->i_ino, raw);
    if (ret)
        goto out;
    m = cetrafs_le32(raw->lock_mode);
    owner = cetrafs_le32(raw->lock_owner_node);
    if ((m != CETRAFS_LOCK_RELOCATING && m != CETRAFS_LOCK_YIELD) || owner == my_node_id)
        goto out; /* ret == 0 */
    ret = cetrafs_node_is_stale(sb, owner, &stale);
    if (ret || stale)
        goto out;
    ret = cetrafs_lock_wait_yield(inode, raw, my_node_id);
    ret = !ret ? 1 : ret == -ETXTBSY ? 0 : ret;
out:
    kfree(raw);
    return ret;
}

/*
 * Would cetrafs_lock_foreign_user_settled() WAIT on this file -- fence a
 * stale holder and replay its journal, or ask a live peer's mover back
 * and wait for it? One fresh read, nothing changed. An operation called
 * under the VFS's locks and its namespace set does that wait outside
 * them instead (cetrafs_nslock_defer_settle(), audit BM-27).
 * A read that fails answers no: the settle itself then reports it.
 */
bool cetrafs_lock_foreign_user_would_wait(struct inode *inode, u32 my_node_id)
{
    struct super_block *sb = inode->i_sb;
    cetrafs_inode_t raw;
    bool stale = false;
    u32 m, owner;

    cetrafs_invalidate_raw_inode(sb, inode->i_ino);
    if (cetrafs_read_raw_inode(sb, inode->i_ino, &raw))
        return false;
    m = cetrafs_le32(raw.lock_mode);
    owner = cetrafs_le32(raw.lock_owner_node);
    if (!cetrafs_lock_mode_held(m) || owner == my_node_id)
        return false;
    if (cetrafs_node_is_stale(sb, owner, &stale))
        return false;
    if (stale)
        return true; /* a fence and a replay */
    return (m == CETRAFS_LOCK_RELOCATING || m == CETRAFS_LOCK_YIELD) && READ_ONCE(cetrafs_lock_yield_wait_ms);
}

/*
 * cetrafs_lock_foreign_user_judged() for an operation a user asked for
 * (unlink, rename over, link, truncate, chmod, fallocate, punch, zero,
 * setxattr): a "writer" that is only a peer's background-move pin is
 * asked back and waited for (cetrafs_lock_ask_mover()), then everything
 * is judged again from a fresh read. It used to be a final ETXTBSY on a
 * file nobody was using, for as long as the move happened to take
 * (class 43). A pin still there after the wait, or coming back three
 * times, stands as a writer.
 *
 * Only where the operation has read nothing yet: waiting the mover out
 * is then the same as arriving after it finished. A check made AFTER a
 * new map was computed (cetrafs_rebuild_recheck()) must not wait -- a
 * move committed meanwhile made that map stale.
 */
static int cetrafs_lock_foreign_user_settled_raw(struct inode *inode,
                                                 u32 my_node_id,
                                                 bool *out_writer,
                                                 bool *out_reader,
                                                 u32 *judged_owner,
                                                 u64 *judged_readers,
                                                 cetrafs_inode_t *out_raw)
{
    for (int round = 0;; round++) {
        int ret = cetrafs_lock_foreign_user_judged_raw(inode->i_sb, inode->i_ino, my_node_id, out_writer,
                                                       out_reader, judged_owner, judged_readers, out_raw);

        if (ret || !*out_writer || round >= 3)
            return ret;
        ret = cetrafs_lock_ask_mover(inode, my_node_id);
        if (ret <= 0)
            return ret; /* 0: *out_writer stands */
    }
}

int cetrafs_lock_foreign_user_settled(struct inode *inode,
                                      u32 my_node_id,
                                      bool *out_writer,
                                      bool *out_reader,
                                      u32 *judged_owner,
                                      u64 *judged_readers)
{
    return cetrafs_lock_foreign_user_settled_raw(inode, my_node_id, out_writer, out_reader, judged_owner,
                                                 judged_readers, NULL);
}

/* TEST ONLY: cetrafs_lock_foreign_user_settled_fill() does not publish
 * its verdict, as before: the tree walk after it reads the record again
 * (tests/kernel/zero_range_one_read.sh, the control). */
static bool cetrafs_settled_fill_off;
cetrafs_test_param(settled_fill_off, cetrafs_settled_fill_off, bool, 0644);
MODULE_PARM_DESC(settled_fill_off, "TEST ONLY: a zero range's peer check does not refill the foreign-opener verdict");
static bool cetrafs_settled_fill_no_stamp;
cetrafs_test_param(settled_fill_no_stamp, cetrafs_settled_fill_no_stamp, bool, 0644);
MODULE_PARM_DESC(settled_fill_no_stamp,
                 "TEST ONLY: a zero range's peer check refills the verdict without noting a peer's change stamp");

/*
 * cetrafs_lock_expire_verdicts() and then cetrafs_lock_foreign_user_settled(),
 * for an operation that wants both -- and whose next step is a tree walk
 * that would refill the verdict it just expired with a second forced-fresh
 * read of the same record. A ZERO_RANGE paid both on every call: two
 * record round trips under the image's exclusive locks.
 *
 * The settle's read IS a fill: forced-fresh, made after the expiry, and
 * its record goes through cetrafs_inode_note_stamp() exactly as a fill's
 * does, so a peer's file_seq marks the tree cold here as it would there
 * (CLAUDE.md rule 10). Its verdict is "present" whenever the judge found
 * a foreign user, writer or reader, OR the record it judged carries any
 * foreign presence bit at all -- so never less present than the fill,
 * which says absent only when there is no such bit. The judge alone is
 * not enough: a dead peer's bit it fenced and then failed to clear it
 * reports as no reader, with the bit still on the device. Same
 * generation protocol as cetrafs_inode_foreign_opener_cached(): the
 * generation is read after the expiry and before the device read, so an
 * invalidation landing after it makes this word stale. Published only
 * under the single-flight
 * lock, taken without waiting: a fill in flight owns the publish (its
 * read is newer), and a lockless reader therefore never pairs this
 * word with another fill's time.
 */
int cetrafs_lock_foreign_user_settled_fill(struct inode *inode, u32 my_node_id, bool *out_writer, bool *out_reader)
{
    struct cetrafs_inode_info *ci = CETRAFS_I(inode);
    cetrafs_inode_t *raw;
    unsigned long now;
    unsigned int gen;
    int ret;

    cetrafs_verdicts_invalidate(ci);
    raw = kmalloc(sizeof(*raw), GFP_NOFS);
    if (!raw)
        return cetrafs_lock_foreign_user_settled(inode, my_node_id, out_writer, out_reader, NULL, NULL);
    now = jiffies;
    gen = atomic_read_acquire(&ci->verdict_gen); /* BEFORE the device read */
    ret = cetrafs_lock_foreign_user_settled_raw(inode, my_node_id, out_writer, out_reader, NULL, NULL, raw);
    if (!ret && !READ_ONCE(cetrafs_settled_fill_off)) {
        bool v = *out_writer || *out_reader || cetrafs_force_foreign_opener ||
                 (cetrafs_le64(raw->read_open_nodes) & ~(1ULL << (my_node_id % CETRAFS_MAX_READER_NODES)));

        if (!READ_ONCE(cetrafs_settled_fill_no_stamp))
            cetrafs_inode_note_stamp(inode, raw, my_node_id);
        if (mutex_trylock(&ci->verdict_fill_lock)) {
            cetrafs_verdict_publish(&ci->foreign_open_word, &ci->foreign_open_checked, cetrafs_verdict_word(gen, v),
                                    now);
            mutex_unlock(&ci->verdict_fill_lock);
            atomic64_inc(&cetrafs_settled_fills);
        }
    }
    kfree(raw);
    return ret;
}
