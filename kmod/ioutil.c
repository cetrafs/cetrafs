// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * ioutil.c -- the shared low-level read primitive for any on-disk
 * structure another cluster node might have just written.
 *
 * The Linux buffer cache assumes one kernel owns the device: once this
 * node has read a block and marked it uptodate, sb_bread() returns that
 * copy forever and never notices a peer overwriting the same LBA. That
 * undermines every "read the current cluster state" check here --
 * Node Registry rows, ZG descriptors, inode lock fields, dirent/xattr/
 * extent-leaf blocks, bitmap and BG state. A re-read after this node's
 * own write is satisfied by its own just-written buffer, so it can never
 * see what a peer wrote: on two-node hardware, when claims were still
 * verified that way, that showed up as a heartbeat renewal invisible to
 * the peer and as both nodes winning the same exclusive open-lock race.
 * Claims are compare-and-swaps now (caw.c); the reads that decide
 * anything still need the device's copy.
 *
 * cetrafs_bread_uncached() is the drop-in replacement for those call
 * sites: discard what the buffer cache believes and read the device.
 * Deliberately not used everywhere -- journal replay and freshly
 * allocated, about-to-be-overwritten blocks stay on sb_bread(), since no
 * other node reads them before this one owns them, and forcing a device
 * round trip there buys nothing but mount-time latency.
 */
#define pr_fmt(fmt) "cetrafs: " fmt

#include <linux/random.h>
#include <linux/blkdev.h>
#include <linux/buffer_head.h>
#include <linux/version.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/module.h>
#include <linux/pagemap.h>
/* struct folio_batch moved out of pagevec.h in 7.1; build against either.
 * A version test, not __has_include(): sparse cannot parse that. */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 1, 0)
#include <linux/folio_batch.h>
#else
#include <linux/pagevec.h>
#endif

#include <linux/crc32c.h>

#include "kmod.h"

struct buffer_head *cetrafs_bread_uncached(struct super_block *sb, sector_t block)
{
    struct buffer_head *bh = sb_getblk(sb, block);

    if (!bh)
        return NULL;

    /*
     * Only discard a *clean* cached copy before re-reading. A dirty
     * buffer holds a write that hasn't reached the device yet (e.g. this
     * node's own recent write, mid-flight before its own
     * sync_dirty_buffer()) -- forcing a read on top of it would fetch
     * whatever is still physically on the device and silently clobber
     * that pending write with stale content. Caught via a real
     * regression: a test helper's unsynced pwrite() direct to the block
     * device raced against an immediate remount, and this function's
     * first version discarded the test helper's not-yet-flushed write
     * every time, always reading back the previous content instead.
     * Dirty implies uptodate in this cache, so leaving a dirty buffer
     * alone here is always safe: bh_read() below will see it's already
     * uptodate and return immediately without touching it.
     */
    lock_buffer(bh);
    /* ...or deferred (leafdefer.c): the same pending write, kept out of
     * writeback rather than dirty. */
    if (buffer_uptodate(bh) && !cetrafs_bh_pending(bh))
        clear_buffer_uptodate(bh);
    unlock_buffer(bh);

    if (bh_read(bh, 0) < 0) {
        brelse(bh);
        return NULL;
    }

    return bh;
}

/*
 * sb_bread() with bounded retries, for any block another thread may be
 * invalidating underneath us.
 *
 * __bread_slow() re-checks buffer_uptodate AFTER its read completes and
 * returns NULL if the bit is no longer set -- so a perfectly healthy read
 * racing a cetrafs_invalidate_block() of the same block comes back NULL,
 * indistinguishable from a real device error. Callers turned that into
 * -EIO. It was reached constantly while cetrafs_apply_raw_to_vfs_inode()
 * invalidated a spilled inode's extent leaf on every dentry revalidate
 * (it no longer does): a thread creating files in one directory while
 * another ran `ls` over it saw open() fail with EIO several times per
 * 300 creates, with no device error anywhere. Any other invalidation of
 * a block another thread reads still opens the same window.
 *
 * A failure caused by a racing invalidation is transient and converges on
 * re-read; a real I/O error persists. Retrying a bounded number of times
 * separates the two -- the same reasoning the checksummed-record readers
 * already use for torn reads (see cetrafs_read_raw_inode() and the dirent
 * tail check), applied to the layer below them.
 */
struct buffer_head *cetrafs_bread_retry(struct super_block *sb, sector_t block)
{
    struct buffer_head *bh;
    int attempt;

    for (attempt = 0; attempt < CETRAFS_BREAD_RETRIES; attempt++) {
        bh = sb_bread(sb, block);
        if (bh)
            return bh;
        /* Back off rather than spin: the window is another thread's
         * invalidate, and retrying instantly just lands in the same
         * storm when that thread is invalidating in a loop (every
         * dentry revalidate does). */
        usleep_range(50, 200);
    }

    /* Ratelimited: a dead path makes every reader land here at once. */
    pr_err_ratelimited("block %llu unreadable after %d attempts\n", (unsigned long long) block,
                       CETRAFS_BREAD_RETRIES);
    return NULL;
}

/* Device re-reads of a bitmap block that fails its checksum before it is
 * called damaged: 0.1, 0.2, 0.4 and 0.8 ms apart. */
#define CETRAFS_BMAP_CRC_RETRIES 4

/* TEST ONLY: a confirmed-damaged bitmap block is re-checked in full on
 * every read, as before audit F-67 (tests/kernel/bmap_crc.sh). */
static bool cetrafs_bmap_bad_unremembered;
cetrafs_test_param(bmap_bad_unremembered, cetrafs_bmap_bad_unremembered, bool, 0644);
MODULE_PARM_DESC(bmap_bad_unremembered, "TEST ONLY: a damaged bitmap block is re-read with retries on every read");

/*
 * Read bitmap block 'lba' and check the sectors that hold buffer bit
 * offsets [lo, hi): the only way a bitmap block is read. Checked under
 * the buffer lock, which every in-place update holds across its change
 * and restamp, so this node's own updates are never seen half-made.
 * Another node's write, or the device, can still be caught torn: the
 * read is retried from the device a few times before the block is
 * called damaged (rule 3). A buffer this node holds back (dirty, or
 * held) is newer than the device and cannot be re-read: a mismatch
 * there is ours, and damage at once.
 */
static struct buffer_head *__cetrafs_bmap_bread(struct super_block *sb, u64 lba, u64 lo, u64 hi, int *err,
                                                bool scan)
{
    /* The range is a caller's arithmetic: clamped to the block, so a
     * wrong one checks fewer sectors, never sectors past the buffer
     * (cetrafs_bmap_sectors_ok() indexes by them). */
    const u64 hi_c = WARN_ON_ONCE(hi > CETRAFS_BMAP_BUF_BITS) ? CETRAFS_BMAP_BUF_BITS : hi;
    const u64 first = lo / (CETRAFS_BMAP_SECTOR * 8ULL);
    const u64 n = hi_c > lo ? DIV_ROUND_UP(hi_c, CETRAFS_BMAP_SECTOR * 8ULL) - first : 0;
    /* The sectors asked for, one bit each (a block has eight). */
    const u8 mask = n ? (u8) (GENMASK_ULL(first + n - 1, first) & 0xFF) : 0;
    u8 badmask = mask; /* the sectors the last read found failing */
    int attempt;

    /* Confirmed damaged a moment ago: refused at once -- for a SCAN
     * only, whose refusal is a miss (the first-fit allocator, the free
     * count). The scan reads an owned group's first bitmap block on
     * every allocation, under alloc_mutex, and with the retries below
     * each one paid ~2 ms, for the whole node, for one bad sector
     * (audit F-67). Every other reader (a free, a claim, the
     * pending-free apply, replay) still gets the full check: refused
     * there, a free is leaked, so a tear gets its retries every time.
     * The verdict lapses after CETRAFS_BMAP_BAD_SECS. */
    if (scan && !READ_ONCE(cetrafs_bmap_bad_unremembered) && cetrafs_sb_bmap_bad_fresh(sb, lba, mask)) {
        *err = -EUCLEAN;
        return NULL;
    }

    for (attempt = 0; attempt < CETRAFS_BMAP_CRC_RETRIES; attempt++) {
        struct buffer_head *bh = cetrafs_bread_retry(sb, lba);
        bool ok, mine;

        if (!bh) {
            *err = -EIO;
            return NULL;
        }
        lock_buffer(bh);
        ok = cetrafs_bmap_sectors_ok(bh->b_data, first, n);
        if (!ok) {
            u64 sct;

            badmask = 0;
            for (sct = first; sct < first + n; sct++)
                if (!cetrafs_bmap_sectors_ok(bh->b_data, sct, 1))
                    badmask |= (u8) (1U << sct);
        }
        mine = cetrafs_bh_pending(bh) || buffer_dirty(bh);
        unlock_buffer(bh);
        if (ok) {
            cetrafs_sb_bmap_bad_note(sb, lba, mask, false);
            return bh;
        }
        brelse(bh);
        if (mine)
            break;
        cetrafs_invalidate_block(sb, lba);
        usleep_range(100 << attempt, 200 << attempt);
    }
    atomic64_inc(&cetrafs_bmap_crc_bad);
    pr_err_ratelimited("bitmap block %llu: a sector fails its checksum -- the block is not used\n",
                       (unsigned long long) lba);
    /* Damaged metadata found on read, kind 2 (docs/internal/ERRORS.md):
     * counted against the volume, which corruption=stop consults, as the
     * inode bitmap's CAS refusal already is (cetrafs_cas_refused_damage()). */
    cetrafs_sb_corrupt(sb, 0);
    cetrafs_sb_bmap_bad_note(sb, lba, badmask, true);
    *err = -EUCLEAN;
    return NULL;
}

struct buffer_head *cetrafs_bmap_bread(struct super_block *sb, u64 lba, u64 lo, u64 hi, int *err)
{
    return __cetrafs_bmap_bread(sb, lba, lo, hi, err, false);
}

/* The same read for a whole-bitmap scan, whose refusal is a miss: a
 * recently confirmed-damaged sector is refused without the retries. */
struct buffer_head *cetrafs_bmap_bread_scan(struct super_block *sb, u64 lba, u64 lo, u64 hi, int *err)
{
    return __cetrafs_bmap_bread(sb, lba, lo, hi, err, true);
}

/* cetrafs_bread_uncached() with the same bounded retries as
 * cetrafs_bread_retry(), for the same reason: bh_read() reports failure
 * if the uptodate bit is gone by the time it re-checks, which a
 * concurrent forced-fresh read of the same block can cause. */
struct buffer_head *cetrafs_bread_uncached_retry(struct super_block *sb, sector_t block)
{
    struct buffer_head *bh;
    int attempt;

    for (attempt = 0; attempt < CETRAFS_BREAD_RETRIES; attempt++) {
        bh = cetrafs_bread_uncached(sb, block);
        if (bh)
            return bh;
        usleep_range(50, 200);
    }

    /* Ratelimited: when the DEVICE is gone rather than a single block
     * being bad, every caller fails, and the heartbeat alone sweeps 64
     * registry rows per tick -- measured at ~500 of these lines in
     * eight seconds, which buries the one message that explains what
     * happened. The failure is still reported, just not once per
     * block. */
    pr_err_ratelimited("block %llu unreadable (forced-fresh) after %d attempts\n", (unsigned long long) block,
                       CETRAFS_BREAD_RETRIES);
    return NULL;
}

/*
 * cetrafs_bread_uncached() over a run of n contiguous blocks, as ONE
 * batch: each clean cached copy is dropped exactly as there (a dirty or
 * held-back buffer is a write of ours still in flight, kept), every read
 * is submitted under one plug so the block layer can merge the run into
 * a few large requests, and only then is each waited for. n serial
 * round trips become about one. A block whose batched read did not come
 * back uptodate -- a device error, or a concurrent forced-fresh reader
 * clearing the bit after the read landed (see cetrafs_bread_retry()) --
 * is read again alone through cetrafs_bread_uncached_retry().
 *
 * Fills bhs[0..n) with referenced buffers. On failure every buffer is
 * released, bhs[] is zeroed and -EIO is returned.
 */
static int __cetrafs_bread_uncached_batch(struct super_block *sb, sector_t start, const sector_t *list, u32 n,
                                          struct buffer_head **bhs);

int cetrafs_bread_uncached_batch(struct super_block *sb, sector_t start, u32 n, struct buffer_head **bhs)
{
    return __cetrafs_bread_uncached_batch(sb, start, NULL, n, bhs);
}

/* The same, over n blocks anywhere: list[i] is bhs[i]'s block. One plug,
 * one wait each, instead of one round trip per block. */
int cetrafs_bread_uncached_list(struct super_block *sb, const sector_t *list, u32 n, struct buffer_head **bhs)
{
    return __cetrafs_bread_uncached_batch(sb, 0, list, n, bhs);
}

static int __cetrafs_bread_uncached_batch(struct super_block *sb, sector_t start, const sector_t *list, u32 n,
                                          struct buffer_head **bhs)
{
    struct blk_plug plug;
    u32 i;

#define CETRAFS_BATCH_BLK(i) (list ? list[i] : start + (i))
    memset(bhs, 0, n * sizeof(*bhs)); /* the failure path releases every slot */
    for (i = 0; i < n; i++) {
        bhs[i] = sb_getblk(sb, CETRAFS_BATCH_BLK(i));
        if (!bhs[i])
            goto fail;
    }

    blk_start_plug(&plug);
    for (i = 0; i < n; i++) {
        struct buffer_head *bh = bhs[i];

        lock_buffer(bh);
        if (buffer_uptodate(bh) && !cetrafs_bh_pending(bh))
            clear_buffer_uptodate(bh);
        if (buffer_uptodate(bh)) {
            unlock_buffer(bh); /* our own pending write: what bh_read() would return too */
            continue;
        }
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 2, 0)
        /* As __bh_read() on 7.2: the bio completion unlocks the buffer and
         * takes no reference of its own (as the write paths below). */
        bh_submit(bh, REQ_OP_READ, bh_end_read);
#else
        /* As __bh_read(): the completion unlocks and drops this ref. */
        get_bh(bh);
        bh->b_end_io = end_buffer_read_sync;
        submit_bh(REQ_OP_READ, bh);
#endif
    }
    blk_finish_plug(&plug);

    for (i = 0; i < n; i++) {
        wait_on_buffer(bhs[i]);
        if (buffer_uptodate(bhs[i]))
            continue;
        brelse(bhs[i]);
        bhs[i] = cetrafs_bread_uncached_retry(sb, CETRAFS_BATCH_BLK(i));
        if (!bhs[i])
            goto fail;
    }
    return 0;
#undef CETRAFS_BATCH_BLK

fail:
    for (i = 0; i < n; i++) {
        brelse(bhs[i]); /* NULL-safe */
        bhs[i] = NULL;
    }
    return -EIO;
}

/*
 * Claim a cached buffer for modification; cetrafs_bh_end_update(sb, )
 * publishes the result. Only the buffer LOCK excludes both hazards:
 *
 *  1. The forced-fresh readers above clear uptodate and re-read into the
 *     buffer's memory. Against a buffer a local thread is partway
 *     through modifying, the modification is overwritten and then
 *     persisted over -- measured as 12 of 292 dirents silently lost.
 *     They take the lock before clearing, so holding it makes them wait.
 *
 *  2. Writeback can flush a DIRTY buffer at any moment, and a block
 *     modified but not yet restamped is not a legal image: a peer reads
 *     it and it fails its tail checksum until our sync lands. Writeback
 *     locks the buffer, so holding the lock across modify-and-restamp
 *     means only complete, checksummed images reach the device.
 *
 * Marking the buffer dirty up front instead closes (1) and causes (2).
 *
 * Between begin and end, call nothing that takes the buffer lock itself
 * (sync_dirty_buffer(), bh_read()). The one exception is
 * cetrafs_journal_write_block(), which REQUIRES the buffer still locked
 * and not yet dirty and owns ending the update on every path: a
 * journaled block is modify, restamp, journal -- never end_update in the
 * caller, which would dirty it before its entry commits and let
 * writeback flush the target ahead of the journal.
 */
/* TEST ONLY: the next update of block begin_update_torn_lba finds it as
 * a concurrent forced-fresh read whose I/O failed leaves it -- uptodate
 * cleared, the bytes overwritten -- and begin_update_reread_fail makes
 * the update's own re-read fail too; begin_update_trust_cleared is the
 * old begin, which re-read nothing (tests/kernel/update_after_failed_read.sh). */
static unsigned long long cetrafs_begin_update_torn_lba;
cetrafs_test_param(begin_update_torn_lba, cetrafs_begin_update_torn_lba, ullong, 0644);
MODULE_PARM_DESC(begin_update_torn_lba, "TEST ONLY: the next update of this block finds it as a failed re-read left it");
static bool cetrafs_begin_update_reread_fail;
cetrafs_test_param(begin_update_reread_fail, cetrafs_begin_update_reread_fail, bool, 0644);
MODULE_PARM_DESC(begin_update_reread_fail, "TEST ONLY: the next update's re-read of a cleared buffer fails");
static bool cetrafs_begin_update_trust_cleared;
cetrafs_test_param(begin_update_trust_cleared, cetrafs_begin_update_trust_cleared, bool, 0644);
MODULE_PARM_DESC(begin_update_trust_cleared, "TEST ONLY: an update of a cleared buffer modifies it as it stands");

static atomic64_t cetrafs_update_rereads = ATOMIC64_INIT(0);

u64 cetrafs_update_reread_count(void)
{
    return (u64) atomic64_read(&cetrafs_update_rereads);
}

/* Read the block into the buffer's own memory, the caller holding the
 * buffer lock: bh_read() would take the lock and wait for ourselves. */
static int cetrafs_bh_reread_locked(struct buffer_head *bh)
{
    struct bio *bio = bio_alloc(bh->b_bdev, 1, REQ_OP_READ | REQ_SYNC | REQ_META, GFP_NOIO);
    int ret;

    bio->bi_iter.bi_sector = bh->b_blocknr * (bh->b_size >> 9);
    bio_add_folio_nofail(bio, bh->b_folio, bh->b_size, offset_in_folio(bh->b_folio, bh->b_data));
    ret = submit_bio_wait(bio);
    bio_put(bio);
    return ret;
}

/*
 * An update of part of a block: the bytes it does not touch are
 * published as they stand, so they must be the block's. A buffer this
 * caller read and has held since can still have lost its uptodate bit:
 * a forced-fresh reader clears it and re-reads into the same memory,
 * and when that read fails the bytes are whatever the failed I/O left
 * (audit 2026-11-22 N-137). So a cleared buffer is read again here,
 * under the lock, before anything is modified; a re-read that fails
 * marks it, and every publish refuses it (cetrafs_bh_refuse_unread()).
 * A complete overwrite never needs the bytes and takes
 * cetrafs_bh_begin_update_was_uptodate() instead.
 */
void cetrafs_bh_begin_update(struct buffer_head *bh)
{
    bool was;

    lock_buffer(bh);
    if (unlikely(READ_ONCE(cetrafs_begin_update_torn_lba)) && bh->b_blocknr == cetrafs_begin_update_torn_lba &&
        !cetrafs_bh_pending(bh) && cetrafs_test_take(cetrafs_begin_update_torn_lba)) {
        memset(bh->b_data, 0xa5, bh->b_size); /* TEST ONLY, one-shot */
        clear_buffer_uptodate(bh);
    }
    was = buffer_uptodate(bh);
    clear_buffer_cetra_unread(bh);
    if (!was && !cetrafs_bh_pending(bh) && !READ_ONCE(cetrafs_begin_update_trust_cleared)) {
        atomic64_inc(&cetrafs_update_rereads);
        if (cetrafs_test_take(cetrafs_begin_update_reread_fail) || cetrafs_bh_reread_locked(bh)) {
            pr_err_ratelimited("block %llu: cleared under an update and could not be read again -- it will "
                               "not be published\n",
                               (unsigned long long) bh->b_blocknr);
            set_buffer_cetra_unread(bh);
        }
    }
    set_buffer_uptodate(bh);
}

/*
 * Every publish of an update asks this first: a buffer whose image could
 * not be re-read (BH_CetraUnread) is released unpublished and the mount
 * stops -- the state a crash before the write leaves: the device keeps
 * its image and this node writes no more (docs/internal/ERRORS.md).
 * True when it refused; the buffer is then unlocked.
 */
bool cetrafs_bh_refuse_unread(struct super_block *sb, struct buffer_head *bh)
{
    if (likely(!buffer_cetra_unread(bh)))
        return false;
    clear_buffer_uptodate(bh); /* not the device's: no cached read may hand it out */
    unlock_buffer(bh);
    if (sb)
        cetrafs_sb_fatal(sb, "block %llu: an update's image could not be read from the device -- not published",
                         (unsigned long long) bh->b_blocknr);
    return true;
}

/*
 * The same, saying whether the buffer was uptodate under the lock before
 * this asserted it: the one honest answer to "does b_data hold an image
 * the device had?" A caller that needs it must ask here -- after
 * begin_update, buffer_uptodate() is true by construction (audit
 * N-126).
 *
 * Asserting uptodate is honest for exactly two kinds of caller:
 *  - one that read the block and has held a reference since: the bytes
 *    are the device's image or a local update published under this lock.
 *    A forced-fresh reader may have cleared the bit meanwhile -- it
 *    clears it on a buffer whose bytes are still that image, and re-reads
 *    into it -- so the bit must be set again before any modification;
 *  - a complete overwrite (cetrafs_getblk_overwrite(), the whole-record
 *    write), which never reads what it is about to destroy.
 * A partial update takes cetrafs_bh_begin_update(), which re-reads a
 * buffer it finds cleared rather than trust bytes a failed read may have
 * left (N-137).
 */
bool cetrafs_bh_begin_update_was_uptodate(struct buffer_head *bh)
{
    bool was;

    lock_buffer(bh);
    was = buffer_uptodate(bh);
    clear_buffer_cetra_unread(bh); /* a complete overwrite replaces whatever the bytes were */
    set_buffer_uptodate(bh);
    return was;
}

static atomic64_t cetrafs_update_crcs = ATOMIC64_INIT(0);

u64 cetrafs_update_crc_count(void)
{
    return (u64) atomic64_read(&cetrafs_update_crcs);
}

/*
 * cetrafs_bh_begin_update() for a block that is about to be JOURNALED,
 * returning the CRC32C of the pristine image it just locked.
 *
 * That CRC goes into the journal entry as prev_checksum, and is what
 * lets replay prove the target has not been rewritten by somebody else
 * since (see cetrafs_journal_header_t). Taking it here rather than at
 * the call site is the point: the lock and the snapshot come from one
 * call, so a caller cannot read the "prior" image a modification too
 * late. Costs one 4 KiB CRC (~0.5 us) on paths that are already doing a
 * synchronous device round trip (~38 ms on a shared LUN), and
 * never runs on the per-block data path -- see docs/PERFORMANCE.md
 * invariant 1 before moving it anywhere else.
 */
u32 cetrafs_bh_begin_update_crc(struct buffer_head *bh)
{
    cetrafs_bh_begin_update(bh);
    /* A held-back block (leafdefer.c) skips the pre-image CRC. Its
     * device image is already in its listing (d->disk_crc), and every
     * consumer of this value ignores it for a listed block:
     *  - cetrafs_bh_defer_update(): a listed block returns before using
     *    prev_crc (the only use is the new-entry path, reached only for
     *    an unlisted block);
     *  - cetrafs_tree_hold_back()'s fallback: taken only when the defer
     *    declines, which it does only for an UNLISTED block;
     *  - cetrafs_journal_write_block_flags(): for a block whose bit is
     *    set, a GUARDED entry takes the listing's disk_crc instead;
     *  - the boundary: its entry's prev_checksum is d->disk_crc, from
     *    the listing, never this value.
     * The bit and the listing change together under the buffer lock this
     * call holds, so "bit set, unlisted" cannot be seen here (that WARN
     * path is the one place prev_crc would be used). The TEST ONLY
     * deferred_hold_eager control computes it anyway, as before. */
    if (buffer_cetra_deferred(bh) && !cetrafs_deferred_eager())
        return 0;
    atomic64_inc(&cetrafs_update_crcs);
    return ~crc32c(~0U, bh->b_data, CETRAFS_BLOCK_SIZE);
}

/*
 * Read a cached block's bytes while no in-place update is half done.
 *
 * The update protocol above holds the buffer lock across
 * modify-and-restamp, and a cached read verifies no checksum, so a
 * reader that holds none of the writer's other locks (writeback, an
 * O_DIRECT read: cetrafs_tree_lookup_unchecked()) takes the same lock
 * to see a whole image. Hold it only to COPY what is needed: an
 * update holds it across a journal round trip.
 */
void cetrafs_bh_read_lock(struct buffer_head *bh)
{
    lock_buffer(bh);
}

void cetrafs_bh_read_unlock(struct buffer_head *bh)
{
    unlock_buffer(bh);
}

/* The pre-A-15 publish: dirty, for the block layer's writeback. Only the
 * TEST ONLY paths use it -- meta_writeback, bitmap_writeback,
 * held_store_fallback_dirty and sync_test_dirty_lba -- and an update with
 * no sb_info (no mount, no lease; it WARNs). */
void cetrafs_bh_end_update_dirty(struct buffer_head *bh)
{
    if (cetrafs_bh_refuse_unread(NULL, bh))
        return;
    cetrafs_blk_tail_settle(bh); /* dirty means writeback may write it: never with a stale tail */
    mark_buffer_dirty(bh);
    unlock_buffer(bh);
}

/* TEST ONLY: in-place metadata updates are left dirty for writeback, as
 * before A-15's second half (tests/kernel/fence_writeback_meta.sh). */
static bool cetrafs_meta_writeback;
cetrafs_test_param(meta_writeback, cetrafs_meta_writeback, bool, 0644);
MODULE_PARM_DESC(meta_writeback, "TEST ONLY: in-place metadata updates are left dirty for writeback (before A-15)");

/*
 * Publish a buffer modified under cetrafs_bh_begin_update(): it is a
 * complete, correctly-checksummed image from here on.
 *
 * HELD, not dirtied, as the allocation bitmaps are
 * (cetrafs_bh_end_update_held()): only cetrafs writes it -- the caller's
 * own gated write (cetrafs_sync_buffer(), cetrafs_write_pending_buffer()),
 * or the held flush at a heartbeat tick, sync_fs or unmount, each of
 * which refuses on a fenced mount. Dirty, it was the block layer's to
 * write too: a node frozen between this and its write -- or fenced
 * there, whose refused write left it dirty until the queued sweep ran --
 * had the flusher put the image on the device after its lease was gone,
 * over whatever a peer had written there since (audit A-15).
 */
void cetrafs_bh_end_update(struct super_block *sb, struct buffer_head *bh)
{
    if (cetrafs_bh_refuse_unread(sb, bh))
        return;
    if (READ_ONCE(cetrafs_meta_writeback)) {
        cetrafs_bh_end_update_dirty(bh); /* test-only; see the parameter */
        return;
    }
    cetrafs_blk_tail_settle(bh); /* held is written as it stands: never with a stale tail */
    cetrafs_bh_end_update_held(sb, bh, true);
}

static bool cetrafs_bitmap_writeback;
cetrafs_test_param(bitmap_writeback, cetrafs_bitmap_writeback, bool, 0644);
MODULE_PARM_DESC(bitmap_writeback, "TEST ONLY: allocation bitmaps are left dirty for writeback (before A-15)");

static int __cetrafs_keep_submit(struct super_block *sb, struct buffer_head *bh, bool *was_dirty, bool *was_held);
static int __cetrafs_keep_wait(struct buffer_head *bh, bool was_dirty, bool was_held);
static int cetrafs_meta_write_result(struct super_block *sb, struct buffer_head *bh, int ret);

static atomic64_t cetrafs_held_flushes = ATOMIC64_INIT(0);

u64 cetrafs_held_flush_count(void)
{
    return (u64) atomic64_read(&cetrafs_held_flushes);
}

/* TEST ONLY: the held list "cannot take" the next block (an xa_store
 * failure), and with held_store_fallback_dirty the old answer -- dirty,
 * for writeback -- is taken (tests/kernel/fence_writeback_race.sh). */
static bool cetrafs_held_store_fail;
cetrafs_test_param(held_store_fail, cetrafs_held_store_fail, bool, 0644);
MODULE_PARM_DESC(held_store_fail, "TEST ONLY: listing a held metadata block fails as if out of memory");
static bool cetrafs_held_store_fallback_dirty;
cetrafs_test_param(held_store_fallback_dirty, cetrafs_held_store_fallback_dirty, bool, 0644);
MODULE_PARM_DESC(held_store_fallback_dirty, "TEST ONLY: a held block that cannot be listed is dirtied for writeback, as before audit BC-8");
static atomic64_t cetrafs_held_store_retries = ATOMIC64_INIT(0);

u64 cetrafs_held_store_retry_count(void)
{
    return (u64) atomic64_read(&cetrafs_held_store_retries);
}

/*
 * End an update of an allocation-bitmap block: HELD from the device, not
 * dirtied (BH_CetraHeld; kmod.h). Only cetrafs writes it, at its own
 * gated points -- a boundary's bitmap flush (cetrafs_alloc_flush_bitmaps(),
 * through cetrafs_sync_buffer_keep()), a heartbeat tick, sync_fs, unmount
 * (cetrafs_held_flush()) -- each of which refuses on a fenced mount. The
 * block layer's writeback never sees it, so a node that froze past its
 * lease cannot have writeback lay its stale bitmap over a peer's before
 * the self-fence drops it (audit A-15).
 *
 * 'changed' false: the update changed no bit, and the block is left as it
 * was -- dirtying an unchanged image is not free either: a bitmap block
 * dirtied by a free that cleared nothing outlived the hand-back of its
 * group and was written over the next owner's (audit A-3).
 *
 * Pinned (get_bh) while listed, so reclaim cannot drop the only copy.
 * Called with the buffer locked (cetrafs_bh_begin_update()); unlocks.
 */
void cetrafs_bh_end_update_held(struct super_block *sb, struct buffer_head *bh, bool changed)
{
    struct xarray *xa = cetrafs_sb_held(sb);
    void *old;

    if (cetrafs_bh_refuse_unread(sb, bh))
        return;
    if (!changed) {
        unlock_buffer(bh);
        return;
    }
    if (READ_ONCE(cetrafs_bitmap_writeback) || !xa) {
        /* test-only; no sb_info is a block updated outside any mount,
         * where no lease exists to outlive */
        WARN_ON_ONCE(!xa && !READ_ONCE(cetrafs_bitmap_writeback));
        cetrafs_bh_end_update_dirty(bh);
        return;
    }
    if (!test_set_buffer_cetra_held(bh)) {
        get_bh(bh);
        old = READ_ONCE(cetrafs_held_store_fail) ? (void *) XA_ERROR(-ENOMEM) /* TEST ONLY */
                                                 : xa_store(xa, bh->b_blocknr, bh, GFP_NOFS);
        if (xa_is_err(old) && READ_ONCE(cetrafs_held_store_fallback_dirty)) {
            /* TEST ONLY: the old fallback, dirty for writeback. */
            clear_buffer_cetra_held(bh);
            put_bh(bh);
            cetrafs_bh_end_update_dirty(bh);
            return;
        }
        /*
         * No room to list it: it used to be dirtied instead, and the
         * block layer's writeback -- which no lease gates -- could then
         * put this node's bitmap on the device after the lease was gone,
         * over a peer's (A-15's last residue; audit BC-8: a
         * free decided before a freeze landing after it). A held block
         * is written only by cetrafs's gated flushes, so the listing is
         * tried once more, and a second failure stops the mount.
         */
        if (xa_is_err(old)) {
            atomic64_inc(&cetrafs_held_store_retries);
            old = xa_store(xa, bh->b_blocknr, bh, GFP_NOFS);
        }
        if (xa_is_err(old)) {
            /* Still no room. Neither dirty (ungated, A-15) nor held and
             * unlisted (never written: a lost bit): stop the mount, the
             * state a crash leaves -- nothing after this publishes an
             * extent naming the bit (docs/internal/ERRORS.md). */
            cetrafs_sb_fatal(sb, "a metadata block (%llu) could not be listed for its gated write (%d)",
                             (unsigned long long) bh->b_blocknr, xa_err(old));
            /* And its in-memory state goes with it: no list holds it, so
             * nothing at unmount would drop a held flag or the pin, and a
             * remount on a device kept open met the flag already set and
             * never listed the block -- written then only by a boundary's
             * per-group bitmap flush, which finds held buffers itself,
             * not by the tick's (audit F-74; no rig instrument sees the
             * difference). Not uptodate either: the bytes are this
             * mount's update that never landed, and a remount reads the
             * device's. */
            /* Only when the mount did stop: under the test-only
             * error_policy_off it runs on, and the block must stay held
             * to be written. Dirt too, as every gate-shut path drops it:
             * writeback ignores uptodate (F-74 review). */
            if (cetrafs_sb_is_fenced(sb)) {
                clear_buffer_cetra_held(bh);
                clear_buffer_dirty(bh);
                clear_buffer_uptodate(bh);
                put_bh(bh);
            }
        } else if (old) {
            put_bh((struct buffer_head *) old); /* listed already: one pin per entry */
        }
    }
    unlock_buffer(bh);
}

/* TEST ONLY: write held blocks one at a time, each waited for before the
 * next is sent -- the flush before batching (tests/kernel/held_flush_batched.sh). */
static bool cetrafs_held_flush_serial;
cetrafs_test_param(held_flush_serial, cetrafs_held_flush_serial, bool, 0644);
MODULE_PARM_DESC(held_flush_serial, "TEST ONLY: the held-bitmap flush writes one block at a time");

static atomic64_t cetrafs_held_flush_batches = ATOMIC64_INIT(0);

u64 cetrafs_held_flush_batch_count(void)
{
    return (u64) atomic64_read(&cetrafs_held_flush_batches);
}

#define CETRAFS_HELD_BATCH 256

/*
 * Write one batch of held blocks and unlist what is no longer held. The
 * writes go through cetrafs_sync_buffers_keep(), which reads each one's
 * own status off its bio: the buffer layer's completion says only
 * "uptodate or not", and a definite "no space" for a bitmap block must
 * be told from a torn write (A-4).
 */
static int __cetrafs_sync_buffers_keep(struct super_block *sb, struct buffer_head **bhs, unsigned int n, int *res,
                                       bool trylock);

static int cetrafs_held_run(struct super_block *sb, struct xarray *xa, struct buffer_head **bhs,
                            unsigned long *idx, int *res, unsigned int n, bool trylock)
{
    unsigned int i;
    int ret = 0, r;

    bool refused = cetrafs_alloc_flush_failing(); /* TEST ONLY: alloc_flush_fail, read once */

    atomic64_inc(&cetrafs_held_flush_batches);
    for (i = 0; i < n; i++)
        res[i] = refused ? -EIO : 0;
    /* Refused: nothing sent, every block stays held, as a failed write leaves it. */
    r = refused ? -EIO : __cetrafs_sync_buffers_keep(sb, bhs, n, res, trylock);
    for (i = 0; i < n; i++) {
        struct buffer_head *bh = bhs[i];

        if (r == -EIO && cetrafs_sb_is_fenced(sb))
            res[i] = -EIO; /* fenced before anything was sent */
        if (trylock ? trylock_buffer(bh) : (lock_buffer(bh), 1)) {
            if (!buffer_cetra_held(bh) && xa_cmpxchg(xa, idx[i], bh, NULL, 0) == bh)
                put_bh(bh); /* the list's pin */
            unlock_buffer(bh);
        }
        put_bh(bh);
        if (res[i] && (!ret || ret == -ENOSPC))
            ret = res[i]; /* a stop's error before a kept refusal's */
    }
    return ret;
}

/*
 * The next listed block at or after *idx, with a reference of the
 * caller's own, or NULL. Taken under the list's lock: a block's own write
 * unlists it and drops the list's pin at any time (cetrafs_held_unlist()),
 * so a walker that took its reference after reading the entry unlocked
 * could take one on a buffer already freed.
 */
static struct buffer_head *cetrafs_held_next(struct xarray *xa, unsigned long *idx)
{
    struct buffer_head *bh;

    xa_lock(xa);
    bh = xa_find(xa, idx, ULONG_MAX, XA_PRESENT);
    if (bh)
        get_bh(bh);
    xa_unlock(xa);
    return bh;
}

/*
 * Every held block is sent before any is waited for, a batch at a time
 * under one plug: one synchronous write per block, ~38 ms each on a SAN,
 * made deleting a 1 TiB image (~8,192 bitmap blocks) about five minutes
 * of serial writes that the pending-free drain, a Zone Group release and
 * every sync queued behind -- where writeback, before A-15, had sent them
 * together and merged neighbours.
 */
static int __cetrafs_held_flush(struct super_block *sb, bool trylock);

/*
 * Write every held bitmap block, and unlist what is no longer held. A
 * gated write: nothing on a fenced or stopped mount. On a failed write
 * the block stays held -- its bytes are the only record of bits that did
 * not land (cetrafs_sync_buffer_keep()) -- and the error is returned.
 */
int cetrafs_held_flush(struct super_block *sb)
{
    return __cetrafs_held_flush(sb, false);
}

/* The heartbeat's flush: never waits for a buffer lock (see trylock above). */
int cetrafs_held_flush_nowait(struct super_block *sb)
{
    return __cetrafs_held_flush(sb, true);
}

static int __cetrafs_held_flush(struct super_block *sb, bool trylock)
{
    struct xarray *xa = cetrafs_sb_held(sb);
    struct buffer_head *one_bh, **bhs;
    unsigned long one_idx, *idxs, idx;
    int one_res, *res;
    struct buffer_head *bh;
    unsigned int n = 0, cap;
    int ret = 0, r;

    if (!xa || xa_empty(xa))
        return 0;
    if (cetrafs_sb_fence_witnessed(sb)) /* the device's word, not only the clock's (B-18) */
        return -EIO;
    atomic64_inc(&cetrafs_held_flushes);
    cap = READ_ONCE(cetrafs_held_flush_serial) ? 1 : CETRAFS_HELD_BATCH;
    bhs = cap > 1 ? kmalloc_array(cap, sizeof(*bhs), GFP_NOFS) : NULL;
    idxs = cap > 1 ? kmalloc_array(cap, sizeof(*idxs), GFP_NOFS) : NULL;
    res = cap > 1 ? kmalloc_array(cap, sizeof(*res), GFP_NOFS) : NULL;
    if (!bhs || !idxs || !res) {
        kfree(bhs);
        kfree(idxs);
        kfree(res);
        bhs = &one_bh;
        idxs = &one_idx;
        res = &one_res;
        cap = 1;
    }
    for (idx = 0; (bh = cetrafs_held_next(xa, &idx)) != NULL; idx++) {
        bhs[n] = bh;
        idxs[n] = idx;
        if (++n < cap)
            continue;
        r = cetrafs_held_run(sb, xa, bhs, idxs, res, n, trylock);
        if (r && (!ret || ret == -ENOSPC))
            ret = r;
        n = 0;
        cond_resched();
    }
    if (n) {
        r = cetrafs_held_run(sb, xa, bhs, idxs, res, n, trylock);
        if (r && (!ret || ret == -ENOSPC))
            ret = r;
    }
    if (bhs != &one_bh) {
        kfree(bhs);
        kfree(idxs);
        kfree(res);
    }
    return ret;
}

/*
 * Forget every held block unwritten: the self-fence's sweep, a stopped
 * mount's unmount, and the last teardown (where a clean unmount has
 * flushed them and this only gives the pins back). The bytes are
 * dropped (!uptodate): the next read is the device's. Returns how many
 * were still held.
 */
unsigned long cetrafs_held_drop_all(struct super_block *sb)
{
    struct xarray *xa = cetrafs_sb_held(sb);
    struct buffer_head *bh;
    unsigned long idx, dropped = 0;

    if (!xa)
        return 0;
    /* No idx++: an entry this pass did not remove (another buffer for
     * the block listed meanwhile) is found again at the same index. */
    for (idx = 0; (bh = cetrafs_held_next(xa, &idx)) != NULL;) {
        lock_buffer(bh);
        if (test_clear_buffer_cetra_held(bh)) {
            dropped++;
            if (!buffer_dirty(bh))
                clear_buffer_uptodate(bh);
        }
        if (xa_cmpxchg(xa, idx, bh, NULL, 0) == bh)
            put_bh(bh); /* the list's pin */
        unlock_buffer(bh);
        put_bh(bh); /* ours */
    }
    return dropped;
}

static unsigned int cetrafs_sync_writeback_eio;
cetrafs_test_param(sync_writeback_eio, cetrafs_sync_writeback_eio, uint, 0644);
MODULE_PARM_DESC(sync_writeback_eio,
                 "TEST ONLY: the next N synchronous metadata writes find the buffer written and failed by writeback");

static unsigned int cetrafs_meta_write_nospc;
cetrafs_test_param(meta_write_nospc, cetrafs_meta_write_nospc, uint, 0644);
MODULE_PARM_DESC(meta_write_nospc, "TEST ONLY: the next N synchronous metadata writes return BLK_STS_NOSPC unsent");

/* TEST ONLY: every synchronous metadata write of this one block answers
 * BLK_STS_NOSPC unsent while it is set -- a block the array keeps
 * refusing, as a snapshot's copy-on-write with the pool full does
 * (tests/kernel/journal_replay_refused.sh). 0 = off. */
static unsigned long long cetrafs_meta_write_nospc_block;
cetrafs_test_param(meta_write_nospc_block, cetrafs_meta_write_nospc_block, ullong, 0644);

/* TEST ONLY, set by a caller's own test knob: the next synchronous write
 * of this one block answers BLK_STS_NOSPC unsent, once. */
static sector_t cetrafs_nospc_once_block = (sector_t) -1;

void cetrafs_test_nospc_once(sector_t block)
{
    WRITE_ONCE(cetrafs_nospc_once_block, block);
}

/*
 * A thin pool out of space refusing an OVERWRITE (A-4): the block is
 * provisioned, so the refusal is the pool's -- full, or a snapshot's
 * copy-on-write with nowhere to go -- and space can come back. As VMFS
 * does on an array's out-of-space report, the writer waits for it where
 * it stands instead of the mount stopping: still under the buffer lock,
 * the buffer still uptodate (a reader takes our bytes, never the old
 * block's -- the state of a slow write in flight), retried with a
 * backoff to a second. A fence or a stop ends the wait (the gate is
 * asked every round), and the fence's sweep waits at most one round for
 * the lock. New blocks still fail their operation with ENOSPC
 * (cetrafs_sync_new_buffer()), which pauses the guest the same way.
 *
 * Bounded by space_wait_secs. "Never longer than the lease" was said
 * here, and is false: a pool that refuses this block still takes the
 * heartbeat's, so the lease renews and nothing fences. The waiter holds
 * the buffer lock -- often inside a namespace-lock section -- and no
 * signal can end the wait, so a full pool was a stall peers waited on
 * for as long as it stayed full (N-34 / C-1). Past
 * the budget the mount stops, the state a crash leaves, which peers
 * recover from. A signal does not end it: the write is the only copy of
 * the block's new image, and the only exit that leaves the volume
 * consistent is a stop -- which one killed task must not impose on every
 * guest of the node. shutdown=now is the operator's way out.
 */
static unsigned int cetrafs_space_wait_secs = 300;
module_param_named(space_wait_secs, cetrafs_space_wait_secs, uint, 0644);
MODULE_PARM_DESC(space_wait_secs,
                 "seconds an overwrite or a last close waits for a full thin pool before the mount stops (0: no limit)");

unsigned int cetrafs_space_wait_secs_get(void)
{
    return READ_ONCE(cetrafs_space_wait_secs);
}

/* Past the space_wait_secs budget that began at 'since'? */
bool cetrafs_space_wait_over(unsigned long since)
{
    unsigned int secs = READ_ONCE(cetrafs_space_wait_secs);

    return secs && time_after(jiffies, since + (unsigned long) secs * HZ);
}
static bool cetrafs_space_wait_stops;
cetrafs_test_param(space_wait_stops, cetrafs_space_wait_stops, bool, 0644);
MODULE_PARM_DESC(space_wait_stops, "TEST ONLY: an overwrite refused for space stops the mount, as before A-4's wait");

static atomic64_t cetrafs_space_waits = ATOMIC64_INIT(0);

u64 cetrafs_space_wait_count(void)
{
    return (u64) atomic64_read(&cetrafs_space_waits);
}

static int cetrafs_write_locked_bh_once(struct buffer_head *bh);

/*
 * Write a locked buffer whose dirty bit the caller cleared, wait, unlock,
 * and return the block layer's OWN status as an errno. submit_bh()'s
 * completion is told only "uptodate or not", so a definite "space
 * allocation failed" from a thin LUN (BLK_STS_NOSPC: sd's DATA PROTECT
 * 27/07, dm-thin out of space) read exactly like a medium error, and the
 * mount stopped for it (audit A-4). On failure the buffer
 * ends as end_buffer_write_sync() leaves it: BH_Write_EIO, not uptodate.
 */
static int cetrafs_write_locked_bh(struct super_block *sb, struct buffer_head *bh, bool wait_space)
{
    unsigned int ms = 10;
    unsigned long since = jiffies;
    bool waited = false;
    int ret;

    for (;;) {
        ret = cetrafs_write_locked_bh_once(bh);
        if (ret != -ENOSPC || !wait_space || READ_ONCE(cetrafs_space_wait_stops))
            break;
        if (waited && cetrafs_space_wait_over(since)) {
            cetrafs_sb_fatal(sb, "the device has had no space to overwrite %s block %llu for %u s",
                             cetrafs_block_role(sb, bh->b_blocknr), (unsigned long long) bh->b_blocknr,
                             cetrafs_space_wait_secs_get());
            clear_buffer_uptodate(bh);
            ret = -ESHUTDOWN;
            break;
        }
        if (!waited) {
            waited = true;
            since = jiffies;
            atomic64_inc(&cetrafs_space_waits);
            pr_warn_ratelimited("%s: the device has no space to overwrite %s block %llu -- waiting for it, as for "
                                "a thin pool that fills (the mount stays up)\n",
                                sb->s_id, cetrafs_block_role(sb, bh->b_blocknr),
                                (unsigned long long) bh->b_blocknr);
        }
        schedule_timeout_idle(msecs_to_jiffies(ms));
        ms = min(ms * 2, 1000u);
        if (cetrafs_sb_is_fenced(sb)) {
            /* Fenced or stopped while waiting: nothing landed and nothing
             * will. The bytes are discarded, as the fence's sweep
             * discards every unwritten block. */
            clear_buffer_uptodate(bh);
            ret = -ESHUTDOWN;
            break;
        }
    }
    if (ret) {
        set_buffer_write_io_error(bh);
        clear_buffer_uptodate(bh);
    } else {
        set_buffer_uptodate(bh);
    }
    unlock_buffer(bh);
    if (ret == -ESHUTDOWN)
        clear_buffer_write_io_error(bh); /* not a device error: the fence's */
    return ret;
}

/* One attempt, the buffer locked and staying locked. */
static int cetrafs_write_locked_bh_once(struct buffer_head *bh)
{
    struct bio *bio;
    int ret;

    if (unlikely(READ_ONCE(cetrafs_nospc_once_block) == bh->b_blocknr)) {
        WRITE_ONCE(cetrafs_nospc_once_block, (sector_t) -1);
        ret = -ENOSPC; /* test-only: see cetrafs_test_nospc_once() */
        goto done;
    }

    if (READ_ONCE(cetrafs_meta_write_nospc_block) && bh->b_blocknr == READ_ONCE(cetrafs_meta_write_nospc_block)) {
        ret = -ENOSPC; /* test-only: see the parameter */
        goto done;
    }
    if (cetrafs_meta_write_nospc) {
        cetrafs_meta_write_nospc--;
        ret = -ENOSPC; /* test-only: what a full thin pool answers */
        goto done;
    }
    bio = bio_alloc(bh->b_bdev, 1, REQ_OP_WRITE | REQ_SYNC | REQ_META, GFP_NOIO);
    bio->bi_iter.bi_sector = bh->b_blocknr * (bh->b_size >> 9);
    /* The folio and the offset in it, as submit_bh() builds its bio: a
     * block device cache in large folios puts b_data past b_page's first
     * page, where the page form pointed at the wrong one. */
    bio_add_folio_nofail(bio, bh->b_folio, bh->b_size, offset_in_folio(bh->b_folio, bh->b_data));
    ret = submit_bio_wait(bio);
    bio_put(bio);
done:
    return ret;
}

static bool cetrafs_meta_gate_unlocked_only;
cetrafs_test_param(meta_gate_unlocked_only, cetrafs_meta_gate_unlocked_only, bool, 0644);
MODULE_PARM_DESC(meta_gate_unlocked_only, "TEST ONLY: metadata writes ask the fence only before the buffer lock");
static unsigned int cetrafs_meta_gate_stall_ms;
cetrafs_test_param(meta_gate_stall_ms, cetrafs_meta_gate_stall_ms, uint, 0644);
MODULE_PARM_DESC(meta_gate_stall_ms, "TEST ONLY: one-shot stall of the next synchronous metadata write, just after it locks its buffer");
static unsigned long long cetrafs_meta_gate_stall_block;
cetrafs_test_param(meta_gate_stall_block, cetrafs_meta_gate_stall_block, ullong, 0644);
MODULE_PARM_DESC(meta_gate_stall_block, "TEST ONLY: meta_gate_stall_ms holds only a write of this block (0 = any)");

/*
 * The fence, asked again UNDER the buffer lock. Every writer asks before
 * it starts, and then takes lock_buffer() -- which waits out a write of
 * the same block already in flight, for as long as the device takes. A
 * node whose lease lapsed in that wait submitted its newer image anyway,
 * after a peer may have taken the block over (audit BM-24).
 * Asked here, nothing is submitted once the fence is known: the buffer
 * loses its dirt there and then -- left for the fence's sweep, writeback
 * could write it in between (BC-8; every gate-shut path below, N-251) --
 * and the caller gets -ESHUTDOWN, which cetrafs_meta_write_result() reports as -EIO without
 * calling it a device error.
 */
static inline bool cetrafs_meta_gate_shut(struct super_block *sb)
{
    return sb && !READ_ONCE(cetrafs_meta_gate_unlocked_only) && cetrafs_sb_is_fenced(sb);
}

/*
 * Write a dirty buffer synchronously and say whether it reached the
 * device. Use this, not sync_dirty_buffer(), wherever the answer matters.
 *
 * sync_dirty_buffer() decides failure by looking at BH_Uptodate AFTER
 * the write completes. In this module that is a race, not an answer: a
 * forced-fresh reader (cetrafs_bread_uncached(), every stat/lookup)
 * takes the buffer lock the moment the write's completion drops it and
 * clears BH_Uptodate to re-read. The writer then sees !uptodate and
 * reports -EIO for a write that landed -- measured as creates failing
 * EIO while `ls -la` loops ran (dir_concurrency.sh), the moment the
 * record writers started honouring the result. BH_Write_EIO is set by
 * the write's own completion and nothing else clears it, so it is the
 * one honest witness.
 *
 * Not dirty: nothing to write -- after waiting out a write already in
 * flight (the buffer lock). That write carried OUR update too, and when
 * it was writeback's nobody else will ever look at its result: a failure
 * it left behind (BH_Write_EIO) is this caller's lost update and is
 * reported as one, exactly as cetrafs_sync_buffer_keep() does (audit
 * 2026-11-05, class 16; tests/kernel/sync_buffer_sees_writeback_eio.sh).
 */
static int __cetrafs_sync_buffer(struct super_block *sb, struct buffer_head *bh, bool wait_space)
{
    lock_buffer(bh);
    /* TEST ONLY: the lock won after a wait the fence landed in -- held
     * here, the fence's own sweep queues behind it as it would behind
     * the in-flight write this writer waited out. */
    if (unlikely(READ_ONCE(cetrafs_meta_gate_stall_ms)) &&
        (!READ_ONCE(cetrafs_meta_gate_stall_block) || bh->b_blocknr == READ_ONCE(cetrafs_meta_gate_stall_block))) {
        unsigned int ms = cetrafs_test_take(cetrafs_meta_gate_stall_ms);

        if (ms) {
            pr_info("meta_gate_stall: block %llu, %u ms\n", (unsigned long long) bh->b_blocknr, ms);
            msleep(ms);
        }
    }
    if (cetrafs_meta_gate_shut(sb)) {
        /* A stopped mount writes nothing: its dirt goes now, not at the
         * sweep, so writeback cannot write it in between (BC-8). */
        clear_buffer_dirty(bh);
        unlock_buffer(bh);
        return -ESHUTDOWN;
    }
    if (cetrafs_sync_writeback_eio && buffer_dirty(bh)) {
        /* what a failed flusher write leaves: clean, BH_Write_EIO */
        cetrafs_sync_writeback_eio--;
        clear_buffer_dirty(bh);
        set_buffer_write_io_error(bh);
    }
    if (!test_clear_buffer_dirty(bh) && !test_clear_buffer_cetra_held(bh)) {
        int ret = buffer_write_io_error(bh) ? -EIO : 0;

        clear_buffer_write_io_error(bh); /* reported once: the mount stops */
        unlock_buffer(bh);
        return ret;
    }
    clear_buffer_cetra_held(bh); /* written now, whichever it was */
    clear_buffer_write_io_error(bh);
    /* The lease renewal never waits: it is what bounds every other wait. */
    return cetrafs_write_locked_bh(sb, bh, wait_space && !cetrafs_sb_in_renewal(sb));
}

/*
 * Completion for cetrafs_sync_buffer_keep(): unlike end_buffer_write_sync()
 * it never clears BH_Uptodate on an error -- see there.
 */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 2, 0)
static void cetrafs_end_write_keep(struct bio *bio)
{
    struct buffer_head *bh;

    if (!bio_endio_bh(bio, &bh))
        set_buffer_write_io_error(bh);
    unlock_buffer(bh);
}
#else
static void cetrafs_end_write_keep(struct buffer_head *bh, int uptodate)
{
    if (!uptodate)
        set_buffer_write_io_error(bh);
    unlock_buffer(bh);
    put_bh(bh);
}
#endif

/*
 * cetrafs_sync_buffer() for a block whose cached bytes are the ONLY copy
 * of state the device does not have yet -- the allocation bitmaps. A
 * failed write must not discard them: a buffer left !uptodate is re-read
 * from the device by the next sb_bread(), which silently forgets
 * allocations of blocks already in use. So on failure the buffer stays
 * uptodate and is re-dirtied, and the next durability boundary retries.
 *
 * Also catches an EARLIER failed write of the same block (the flusher's,
 * whose completion does clear BH_Uptodate): while the bit is still clear
 * nobody has re-read the block over our bytes, so they are put back.
 */
/* The submit half: 1 submitted (finish with __cetrafs_keep_wait()), 0
 * nothing to write, -EIO an earlier failed write found and re-dirtied. */
static int __cetrafs_keep_submit(struct super_block *sb, struct buffer_head *bh, bool *was_dirty, bool *was_held)
{
    lock_buffer(bh); /* also waits out a writeback already in flight */
    if (cetrafs_meta_gate_shut(sb)) {
        clear_buffer_dirty(bh); /* a stopped mount writes nothing, writeback included */
        unlock_buffer(bh);
        return -ESHUTDOWN;
    }
    if (buffer_write_io_error(bh)) {
        clear_buffer_write_io_error(bh);
        set_buffer_uptodate(bh);
        unlock_buffer(bh);
        mark_buffer_dirty(bh);
        return -EIO;
    }
    *was_dirty = test_clear_buffer_dirty(bh);
    *was_held = test_clear_buffer_cetra_held(bh);
    if (!*was_dirty && !*was_held) {
        unlock_buffer(bh);
        return 0;
    }
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 2, 0)
    bh_submit(bh, REQ_OP_WRITE | REQ_SYNC, cetrafs_end_write_keep);
#else
    get_bh(bh);
    bh->b_end_io = cetrafs_end_write_keep;
    submit_bh(REQ_OP_WRITE | REQ_SYNC, bh);
#endif
    return 1;
}

/* The completion half of a submitted keep-write. */
static int __cetrafs_keep_wait(struct buffer_head *bh, bool was_dirty, bool was_held)
{
    wait_on_buffer(bh);
    if (buffer_write_io_error(bh)) {
        clear_buffer_write_io_error(bh);
        /* still uptodate: the next boundary retries it -- held again
         * if it was held, never handed to writeback (A-15) */
        if (was_held && !was_dirty) {
            lock_buffer(bh);
            set_buffer_cetra_held(bh);
            unlock_buffer(bh);
        } else {
            mark_buffer_dirty(bh);
        }
        return -EIO;
    }
    return 0;
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 2, 0)
static void cetrafs_end_write_pending(struct bio *bio)
{
    struct buffer_head *bh;

    if (bio_endio_bh(bio, &bh)) {
        set_buffer_uptodate(bh);
    } else {
        set_buffer_write_io_error(bh);
        clear_buffer_uptodate(bh);
    }
    unlock_buffer(bh);
}
#else
static void cetrafs_end_write_pending(struct buffer_head *bh, int uptodate)
{
    if (uptodate) {
        set_buffer_uptodate(bh);
    } else {
        set_buffer_write_io_error(bh);
        clear_buffer_uptodate(bh);
    }
    unlock_buffer(bh);
    put_bh(bh);
}
#endif

/*
 * write_dirty_buffer() for a buffer published by cetrafs_bh_end_update(sb, ):
 * held or dirty, it is submitted (no wait -- the caller waits, as it did
 * for write_dirty_buffer(), and judges uptodate); neither, nothing is.
 * Ends as end_buffer_write_sync() leaves a buffer.
 */
void cetrafs_write_pending_buffer(struct super_block *sb, struct buffer_head *bh, unsigned int op_flags)
{
    bool dirty, held;

    lock_buffer(bh);
    if (cetrafs_meta_gate_shut(sb)) {
        /* Not sent, and its caller judges by uptodate: as a failed
         * write leaves it. A fenced node writes none of its dirt. */
        clear_buffer_dirty(bh);
        clear_buffer_cetra_held(bh);
        set_buffer_write_io_error(bh);
        clear_buffer_uptodate(bh);
        unlock_buffer(bh);
        return;
    }
    dirty = test_clear_buffer_dirty(bh);
    held = test_clear_buffer_cetra_held(bh);
    if (!dirty && !held) {
        unlock_buffer(bh);
        return;
    }
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 2, 0)
    bh_submit(bh, REQ_OP_WRITE | op_flags, cetrafs_end_write_pending);
#else
    get_bh(bh);
    bh->b_end_io = cetrafs_end_write_pending;
    submit_bh(REQ_OP_WRITE | op_flags, bh);
#endif
}

/* TEST ONLY: a new block's definite NOSPC stops the mount, as before. */
static bool cetrafs_nospc_stops;
cetrafs_test_param(nospc_stops, cetrafs_nospc_stops, bool, 0644);
MODULE_PARM_DESC(nospc_stops, "TEST ONLY: a new metadata block refused for space stops the mount (the old verdict)");

static atomic64_t cetrafs_meta_nospc = ATOMIC64_INIT(0);

u64 cetrafs_meta_nospc_count(void)
{
    return (u64) atomic64_read(&cetrafs_meta_nospc);
}

static unsigned int cetrafs_meta_write_fail;
cetrafs_test_param(meta_write_fail, cetrafs_meta_write_fail, uint, 0644);
MODULE_PARM_DESC(meta_write_fail, "TEST ONLY: fail the next N synchronous metadata writes as the device would");

/* What a block of the volume IS, for the line that stops the mount over
 * it: an operator reading "block 81234" cannot tell a journal slot from
 * a directory (audit O3). Positional, from the superblock. */
const char *cetrafs_block_role(struct super_block *sb, u64 lba)
{
    const cetrafs_superblock_t *r = cetrafs_sb_raw(sb);
#define CETRAFS_IN(start, n) (lba >= (u64) (start) && lba - (u64) (start) < (u64) (n))

    if (!r)
        return "a block";
    if (lba == 0)
        return "the superblock";
    if (CETRAFS_IN(le64_to_cpu(r->zg_table_start), le32_to_cpu(r->zone_group_count)))
        return "a Zone Group record";
    if (CETRAFS_IN(le64_to_cpu(r->bg_table_start), cetrafs_raw_bg_first_count(r)))
        return "a Block Group descriptor";
    if (cetrafs_lba_in_ibmap(sb, lba))
        return "the inode bitmap";
    if (cetrafs_lba_ino(sb, lba))
        return "an inode record";
    if (CETRAFS_IN(le64_to_cpu(r->node_table_start), le64_to_cpu(r->node_table_blocks)))
        return "a Node Registry row";
    if (CETRAFS_IN(le64_to_cpu(r->node_journal_start),
                   (u64) le32_to_cpu(r->node_journal_blocks) * le32_to_cpu(r->node_table_count)))
        return "a node journal block";
    if (CETRAFS_IN(le64_to_cpu(r->pending_free_start),
                   (u64) le32_to_cpu(r->pending_free_blocks_per_zg) * le32_to_cpu(r->zone_group_count)))
        return "a pending-free queue block";
    if (lba >= le64_to_cpu(r->bg_regions_start))
        return "a Block Group header, bitmap, or tree or directory block";
    return "a reserved block";
#undef CETRAFS_IN
}

static bool cetrafs_held_unlist_off; /* TEST ONLY: see the parameter */
cetrafs_test_param(held_unlist_off, cetrafs_held_unlist_off, bool, 0644);
MODULE_PARM_DESC(held_unlist_off, "TEST ONLY: a written held block stays listed until the held flush, as before F-27");

static atomic64_t cetrafs_held_unlisted = ATOMIC64_INIT(0);

u64 cetrafs_held_unlisted_count(void)
{
    return (u64) atomic64_read(&cetrafs_held_unlisted);
}

/* How many blocks the held list pins now (procfs; a test's measure). */
unsigned long cetrafs_held_listed(struct super_block *sb)
{
    struct xarray *xa = cetrafs_sb_held(sb);
    struct buffer_head *bh;
    unsigned long idx, n = 0;

    if (!xa)
        return 0;
    xa_for_each(xa, idx, bh)
        n++;
    return n;
}

/*
 * A held block its caller's own write has just put on the device: off the
 * list, its pin dropped, now rather than at the next held flush (audit
 * F-27). Every in-place metadata update is held, defrag's
 * copied data blocks among them, and only the tick's flush unlisted: a
 * node writing fast pinned what it wrote over a whole heartbeat interval
 * or more, unreclaimable, and the flush then walked all of it.
 * Only while it is still not held: an update since the write holds it
 * again, and that one is the flush's. Under the buffer lock, as the flush
 * unlists (cetrafs_held_run()); a TRY: a buffer someone holds locked
 * stays listed, and the flush unlists it -- never a wait here.
 */
void cetrafs_held_unlist(struct super_block *sb, struct buffer_head *bh)
{
    struct xarray *xa = cetrafs_sb_held(sb);

    if (!xa || READ_ONCE(cetrafs_held_unlist_off) || xa_load(xa, bh->b_blocknr) != bh)
        return;
    if (!trylock_buffer(bh))
        return;
    if (!buffer_cetra_held(bh) && xa_cmpxchg(xa, bh->b_blocknr, bh, NULL, 0) == bh) {
        put_bh(bh); /* the list's pin */
        atomic64_inc(&cetrafs_held_unlisted);
    }
    unlock_buffer(bh);
}

/*
 * A metadata write the device refused is fatal to the mount
 * (docs/internal/ERRORS.md, kind 3). The caller has usually written
 * other blocks of the same operation already, and its unwind -- more
 * metadata writes -- would go to the device that just failed one; what
 * is on the device from here on is something this node can only guess
 * at. Stopping turns it into a crash at this point, which the journal
 * and the peers' reclaim already recover from. dm-multipath retries a
 * failed path before an error gets this far.
 *
 * The callers still see -EIO and unwind as before; on a stopped mount
 * every write they attempt is refused at its own gate, without I/O.
 */
static int cetrafs_meta_write_result(struct super_block *sb, struct buffer_head *bh, int ret)
{
    if (ret == -ESHUTDOWN)
        return -EIO; /* the fence, asked under the buffer lock: nothing was sent */
    if (!ret && cetrafs_meta_write_fail) {
        cetrafs_meta_write_fail--;
        ret = -EIO;
    }
    if (!ret)
        cetrafs_held_unlist(sb, bh);
    /* Stop, whatever the cause: a buffer write reports only that it did
     * not complete, never whether anything landed, so "refused, nothing
     * written" cannot be told from a torn write here (O3; ERRORS.md). */
    if (ret)
        cetrafs_sb_fatal(sb, "the device refused a metadata write (%s, block %llu, %d)",
                         cetrafs_block_role(sb, bh->b_blocknr), (unsigned long long) bh->b_blocknr, ret);
    return ret;
}

/* A refusal the device made BEFORE writing anything: a thin pool out of
 * space (BLK_STS_NOSPC), a target refusing the command (BLK_STS_TARGET).
 * Anything else may have landed in part. */
bool cetrafs_refusal_definite(int err)
{
    return err == -ENOSPC || err == -EREMOTEIO;
}

static bool cetrafs_bmap_refusal_stops;
cetrafs_test_param(bmap_refusal_stops, cetrafs_bmap_refusal_stops, bool, 0644);
MODULE_PARM_DESC(bmap_refusal_stops, "TEST ONLY: a bitmap write refused for space stops the mount, as before");

/* TEST ONLY: the next N bitmap-block writes answer BLK_STS_NOSPC unsent
 * (tests/kernel/bmap_nospc_retry.sh). */
static unsigned int cetrafs_bmap_write_nospc;
cetrafs_test_param(bmap_write_nospc, cetrafs_bmap_write_nospc, uint, 0644);
MODULE_PARM_DESC(bmap_write_nospc, "TEST ONLY: the next N allocation-bitmap block writes are refused for space");

static atomic64_t cetrafs_bmap_refusals = ATOMIC64_INIT(0);

u64 cetrafs_bmap_refusal_count(void)
{
    return (u64) atomic64_read(&cetrafs_bmap_refusals);
}

static atomic64_t cetrafs_held_refusals = ATOMIC64_INIT(0);

u64 cetrafs_held_refusal_count(void)
{
    return (u64) atomic64_read(&cetrafs_held_refusals);
}

/*
 * A data-allocation bitmap block the device refused DEFINITELY (A-4): the
 * mount runs on and the block stays held for the next boundary to retry.
 * Only this node writes the bitmap of a group it owns; nothing names the
 * bits since its last landed write -- every publish of an extent flushes
 * them first and stops on the error; and every hand-back of the group
 * (cetrafs_bg_release_bitmap_ready(), unmount) writes them first and
 * gives nothing up when that fails. So the wait is the thin pool's, not
 * a peer's. Any other HELD block is kept the same way (A-4, below): held
 * blocks are written at the next boundary, which has no deadline, so a
 * kept one is the state before the flush ran. A refused block that was
 * DIRTY rather than held is not kept: re-dirtied, writeback could put it
 * on the device after this node's lease, so that one still stops.
 */
static bool cetrafs_keep_refusal_survivable(struct super_block *sb, struct buffer_head *bh, int status, bool reheld)
{
    if (!cetrafs_refusal_definite(status))
        return false;
    /* Any other HELD block (A-4): it is held again, never dirty, so only
     * a later flush of ours writes it -- under the gate, the lease
     * renewed. Kept is exactly the state before this flush ran: held
     * blocks are written at the next boundary, which has no deadline,
     * so a refusal adds no state, only time in one. */
    if (!buffer_cetra_bmap(bh)) {
        if (!reheld || READ_ONCE(cetrafs_space_wait_stops))
            return false;
        atomic64_inc(&cetrafs_held_refusals);
        pr_warn_ratelimited("%s: the device refused a held %s block (%llu, %d, no space) -- kept for the next "
                            "flush\n",
                            sb->s_id, cetrafs_block_role(sb, bh->b_blocknr), (unsigned long long) bh->b_blocknr,
                            status);
        return true;
    }
    if (READ_ONCE(cetrafs_bmap_refusal_stops))
        return false;
    atomic64_inc(&cetrafs_bmap_refusals);
    pr_warn_ratelimited("%s: the device refused an allocation-bitmap write (block %llu, %d, no space) -- kept for "
                        "a retry; what names those blocks is not published until it lands\n",
                        sb->s_id, (unsigned long long) bh->b_blocknr, status);
    return true;
}

/* TEST ONLY: a refusal cetrafs_write_bhs_status() hands back in st[]
 * also stays on the buffer as its write-error flag, as before
 * (tests/kernel/journal_refused_entry_umount.sh's control). */
static bool cetrafs_bhs_status_keep_eio;
cetrafs_test_param(bhs_status_keep_eio, cetrafs_bhs_status_keep_eio, bool, 0644);
MODULE_PARM_DESC(bhs_status_keep_eio, "TEST ONLY: a status-reported write refusal also leaves the write-error flag");

/* TEST ONLY: the next N buffers cetrafs_write_bhs_status() writes -- a
 * journal entry's payload, then its header -- answer BLK_STS_NOSPC unsent
 * (tests/kernel/dirent_nospc_op.sh). */
static unsigned int cetrafs_journal_entry_nospc;
cetrafs_test_param(journal_entry_nospc, cetrafs_journal_entry_nospc, uint, 0644);
MODULE_PARM_DESC(journal_entry_nospc, "TEST ONLY: the next N journal entry blocks are refused for space");

struct cetrafs_status_bio {
    struct completion *all;
    atomic_t *left;
    int status;
};

static void cetrafs_status_bio_end(struct bio *bio)
{
    struct cetrafs_status_bio *io = bio->bi_private;

    io->status = blk_status_to_errno(bio->bi_status);
    bio_put(bio);
    if (atomic_dec_and_test(io->left))
        complete(io->all);
}

/*
 * Write buffers published by cetrafs_bh_end_update() -- a journal
 * entry's payload and header, or a whole batch of entries -- together,
 * and say for each what
 * the DEVICE answered (st[i], an errno): the buffer layer's own completion
 * keeps only "uptodate or not", and a definite "no space" must be told
 * from a write that may have landed (audit A-4). Ends each
 * buffer as end_buffer_write_sync() leaves it, except that a failure is
 * reported once, in st[], and not again as the buffer's write-error flag.
 * A buffer with nothing to write gets st 0.
 */
void cetrafs_write_bhs_status(struct super_block *sb, struct buffer_head **bhs, unsigned int n, int *st)
{
    DECLARE_COMPLETION_ONSTACK(all);
    struct cetrafs_status_bio io_two[2], *io = io_two;
    bool sent_two[2], *sent = sent_two;
    atomic_t left = ATOMIC_INIT(1);
    struct blk_plug plug;
    unsigned int i;

    /* A tree batch's entries come here too, all of them at once
     * (cetrafs_journal_batch_chunk()); with no memory for that, two at
     * a time, which is slower and nothing else. */
    if (n > 2) {
        io = kmalloc_array(n, sizeof(*io), GFP_NOFS);
        sent = kmalloc_array(n, sizeof(*sent), GFP_NOFS);
        if (!io || !sent) {
            kfree(io);
            kfree(sent);
            for (i = 0; i < n; i += 2)
                cetrafs_write_bhs_status(sb, bhs + i, min(2U, n - i), st + i);
            return;
        }
    }
    for (i = 0; i < n; i++)
        sent[i] = false;
    blk_start_plug(&plug);
    for (i = 0; i < n; i++) {
        struct buffer_head *bh = bhs[i];
        bool dirty, held;
        struct bio *bio;

        st[i] = 0;
        lock_buffer(bh);
        if (cetrafs_meta_gate_shut(sb)) {
            st[i] = -ESHUTDOWN; /* not sent, and no dirt left for writeback to send */
            clear_buffer_dirty(bh);
            unlock_buffer(bh);
            continue;
        }
        dirty = test_clear_buffer_dirty(bh);
        held = test_clear_buffer_cetra_held(bh);
        if (!dirty && !held) {
            unlock_buffer(bh);
            continue;
        }
        if ((READ_ONCE(cetrafs_meta_write_nospc_block) && bh->b_blocknr == READ_ONCE(cetrafs_meta_write_nospc_block)) ||
            (cetrafs_meta_write_nospc && cetrafs_meta_write_nospc--) ||
            (cetrafs_journal_entry_nospc && cetrafs_journal_entry_nospc--)) {
            st[i] = -ENOSPC; /* test-only: what a full thin pool answers */
            if (READ_ONCE(cetrafs_bhs_status_keep_eio))
                set_buffer_write_io_error(bh);
            clear_buffer_uptodate(bh);
            unlock_buffer(bh);
            continue;
        }
        io[i].all = &all;
        io[i].left = &left;
        io[i].status = 0;
        atomic_inc(&left);
        bio = bio_alloc(bh->b_bdev, 1, REQ_OP_WRITE | REQ_SYNC | REQ_META, GFP_NOIO);
        bio->bi_iter.bi_sector = bh->b_blocknr * (bh->b_size >> 9);
        bio_add_folio_nofail(bio, bh->b_folio, bh->b_size, offset_in_folio(bh->b_folio, bh->b_data));
        bio->bi_private = &io[i];
        bio->bi_end_io = cetrafs_status_bio_end;
        submit_bio(bio);
        sent[i] = true;
    }
    blk_finish_plug(&plug);
    if (!atomic_dec_and_test(&left))
        wait_for_completion_io(&all);
    for (i = 0; i < n; i++) {
        if (!sent[i])
            continue;
        st[i] = io[i].status;
        if (st[i]) {
            /* The refusal is the caller's, in st[i]: not left behind as
             * the buffer layer's error flag too, which the next write of
             * this block through the keeping path read as a NEW device
             * error and stopped the mount on (an unmount after a boundary
             * refused for space, then landed). Not uptodate: the device
             * does not hold these bytes. */
            if (READ_ONCE(cetrafs_bhs_status_keep_eio))
                set_buffer_write_io_error(bhs[i]);
            clear_buffer_uptodate(bhs[i]);
        } else {
            set_buffer_uptodate(bhs[i]);
        }
        unlock_buffer(bhs[i]);
    }
    if (io != io_two) {
        kfree(io);
        kfree(sent);
    }
}

/*
 * cetrafs_sync_buffer() for a block whose operation can fail cleanly: a
 * DEFINITE refusal (nothing was written) comes back as the error and the
 * mount lives; the caller undoes the operation. Anything else stops, as
 * cetrafs_sync_buffer() does: it may have landed.
 */
int cetrafs_sync_buffer_op_refusable(struct super_block *sb, struct buffer_head *bh)
{
    int ret;

    if (cetrafs_sb_is_fenced(sb))
        return -EIO;
    ret = __cetrafs_sync_buffer(sb, bh, false);
    if (cetrafs_refusal_definite(ret))
        return ret;
    return cetrafs_meta_write_result(sb, bh, ret);
}

/* The wait half of a metadata write the caller submitted itself (with
 * write_dirty_buffer(), among others in one plug): same verdict as
 * cetrafs_sync_buffer(). */
int cetrafs_wait_meta_write(struct super_block *sb, struct buffer_head *bh)
{
    wait_on_buffer(bh);
    if (!buffer_uptodate(bh) && !cetrafs_sb_is_fenced(sb)) {
        /* The buffer layer's completion keeps no status, so a full thin
         * pool read as a torn write and stopped the mount (A-4). The
         * bytes are still in the page and only the caller's lock lets
         * anyone write this block: send them once more, synchronously,
         * where the status is kept -- a refusal for space then waits,
         * anything else stops as before. */
        lock_buffer(bh);
        set_buffer_uptodate(bh);
        clear_buffer_write_io_error(bh);
        set_buffer_dirty(bh);
        unlock_buffer(bh);
        return cetrafs_sync_buffer(sb, bh);
    }
    return cetrafs_meta_write_result(sb, bh, buffer_uptodate(bh) ? 0 : -EIO);
}

/* On a stopped mount nothing is written: the dirt stays for the next
 * sweep (cetrafs_drop_dirty_metadata()) to discard. */
int cetrafs_sync_buffer(struct super_block *sb, struct buffer_head *bh)
{
    if (cetrafs_sb_is_fenced(sb))
        return -EIO;
    return cetrafs_meta_write_result(sb, bh, __cetrafs_sync_buffer(sb, bh, true));
}

static bool cetrafs_replay_refusal_stops;
cetrafs_test_param(replay_refusal_stops, cetrafs_replay_refusal_stops, bool, 0644);
MODULE_PARM_DESC(replay_refusal_stops, "TEST ONLY: a replay write the device refuses stops the mount, as before");

/*
 * cetrafs_sync_buffer() for a journal replay's redo and consume: the
 * device's DEFINITE refusal -- a thin pool out of space (BLK_STS_NOSPC),
 * a target refusing the command (BLK_STS_TARGET: write protect, an
 * illegal request) -- comes back as an error, not a stop. Nothing landed;
 * the entry stays, the area stays DIRTY, and the replayer releases its
 * claim and lives. It stopped instead, and a block the array refuses
 * for everyone -- a snapshot's copy-on-write, a full pool -- stopped
 * every survivor that came to replay the dead node's area, one stale
 * window apart, and boot-looped one under errors=panic (audit
 * B-25, B-34). The cached copy, which holds the bytes that did not land,
 * is forgotten. Any other error still stops: it may have landed.
 */
int cetrafs_sync_buffer_refusable(struct super_block *sb, struct buffer_head *bh)
{
    int ret;

    if (cetrafs_sb_is_fenced(sb))
        return -EIO;
    ret = __cetrafs_sync_buffer(sb, bh, false);
    if ((ret == -ENOSPC || ret == -EREMOTEIO) && !READ_ONCE(cetrafs_replay_refusal_stops)) {
        pr_warn_ratelimited("%s: the device refused a journal replay write (%s, block %llu, %d) -- not executed; "
                            "the entry is kept for a later replay\n",
                            sb->s_id, cetrafs_block_role(sb, bh->b_blocknr), (unsigned long long) bh->b_blocknr,
                            ret);
        cetrafs_forget_block(sb, bh->b_blocknr);
        return ret;
    }
    return cetrafs_meta_write_result(sb, bh, ret);
}

/* TEST ONLY: the next N new-block writes find the thin pool full: the
 * write is not sent and answers ENOSPC (tests/kernel/thin_nospc_convert.sh).
 * Only new blocks, so the heartbeat's own writes are not the ones hit. */
static unsigned int cetrafs_new_block_nospc;
cetrafs_test_param(new_block_nospc, cetrafs_new_block_nospc, uint, 0644);
MODULE_PARM_DESC(new_block_nospc, "TEST ONLY: the next N new metadata block writes answer ENOSPC unsent");

/*
 * cetrafs_sync_buffer() for a block allocated and initialised just now,
 * which nothing references yet: its caller publishes the reference only
 * after this returns 0 (rule 8), and on an error frees the block. That
 * makes a DEFINITE "no space" from the device -- a thin LUN whose pool is
 * full, the write not executed -- an ordinary ENOSPC for the operation,
 * not a stop: nothing was written, nothing refers to the block, and the
 * buffer is forgotten so no later writeback lays it over whoever gets
 * the block next. The guest sees ENOSPC (qemu pauses it) and the mount
 * stays up for the moment the array has space again. Every other error,
 * and every other metadata write, still stops the mount (audit
 * A-4; tests/kernel/thin_nospc_new_block.sh).
 */
int cetrafs_sync_new_buffer(struct super_block *sb, struct buffer_head *bh)
{
    int ret;

    if (cetrafs_sb_is_fenced(sb))
        return -EIO;
    if (READ_ONCE(cetrafs_new_block_nospc)) {
        WRITE_ONCE(cetrafs_new_block_nospc, cetrafs_new_block_nospc - 1);
        lock_buffer(bh);
        clear_buffer_dirty(bh);
        unlock_buffer(bh);
        ret = -ENOSPC; /* test-only: what a full pool answers */
    } else {
        ret = __cetrafs_sync_buffer(sb, bh, false);
    }
    if (ret == -ENOSPC && !READ_ONCE(cetrafs_nospc_stops)) {
        atomic64_inc(&cetrafs_meta_nospc);
        pr_warn_ratelimited("%s: the device has no space for a new metadata block (%llu): the operation fails "
                            "with ENOSPC -- a thin-provisioned LUN out of space?\n",
                            sb->s_id, (unsigned long long) bh->b_blocknr);
        cetrafs_forget_block(sb, bh->b_blocknr);
        return -ENOSPC;
    }
    return cetrafs_meta_write_result(sb, bh, ret);
}

/* One new block's write in a batch: cetrafs_sync_new_buffers(). */
struct cetrafs_new_io {
    struct completion *all;
    atomic_t *left;
    int status;
};

static void cetrafs_new_io_end(struct bio *bio)
{
    struct cetrafs_new_io *io = bio->bi_private;

    io->status = blk_status_to_errno(bio->bi_status);
    bio_put(bio);
    if (atomic_dec_and_test(io->left))
        complete(io->all);
}

/*
 * cetrafs_sync_new_buffer() for several new blocks at once: every write
 * submitted under one plug, then all waited for, each judged as that
 * function judges one (a full thin pool is the operation's ENOSPC, any
 * other failure the mount's). The tree reserve wrote its four blocks
 * one at a time, each waited for -- ~150 ms per convert that needs room
 * on a SAN (F-5). Returns the first error, ENOSPC before any other.
 */
int cetrafs_sync_new_buffers(struct super_block *sb, struct buffer_head **bhs, unsigned int n)
{
    struct cetrafs_new_io io[8];
    DECLARE_COMPLETION_ONSTACK(all);
    atomic_t left;
    struct blk_plug plug;
    unsigned int i;
    int ret = 0, r;

    if (n > ARRAY_SIZE(io) || READ_ONCE(cetrafs_new_block_nospc) || READ_ONCE(cetrafs_meta_write_nospc)) {
        /* larger sets, and the test injections, one at a time */
        for (i = 0; i < n; i++) {
            r = cetrafs_sync_new_buffer(sb, bhs[i]);
            if (r && (!ret || r == -ENOSPC))
                ret = r;
        }
        return ret;
    }
    if (cetrafs_sb_is_fenced(sb))
        return -EIO;
    atomic_set(&left, n + 1);
    blk_start_plug(&plug);
    for (i = 0; i < n; i++) {
        struct buffer_head *bh = bhs[i];
        struct bio *bio;

        io[i].all = &all;
        io[i].left = &left;
        io[i].status = 0;
        lock_buffer(bh);
        if (cetrafs_meta_gate_shut(sb)) {
            /* not sent: completes as refused, never reaches the device --
             * writeback included */
            clear_buffer_dirty(bh);
            io[i].status = -ESHUTDOWN;
            if (atomic_dec_and_test(&left))
                complete(&all);
            continue;
        }
        clear_buffer_dirty(bh);
        clear_buffer_cetra_held(bh);
        clear_buffer_write_io_error(bh);
        bio = bio_alloc(bh->b_bdev, 1, REQ_OP_WRITE | REQ_SYNC | REQ_META, GFP_NOIO);
        bio->bi_iter.bi_sector = bh->b_blocknr * (bh->b_size >> 9);
        bio_add_folio_nofail(bio, bh->b_folio, bh->b_size, offset_in_folio(bh->b_folio, bh->b_data));
        bio->bi_end_io = cetrafs_new_io_end;
        bio->bi_private = &io[i];
        submit_bio(bio);
    }
    blk_finish_plug(&plug);
    if (!atomic_dec_and_test(&left))
        wait_for_completion_io(&all);
    for (i = 0; i < n; i++) {
        struct buffer_head *bh = bhs[i];

        r = io[i].status;
        if (r) {
            set_buffer_write_io_error(bh);
            clear_buffer_uptodate(bh);
        } else {
            set_buffer_uptodate(bh);
        }
        unlock_buffer(bh);
        if (r == -ENOSPC && !READ_ONCE(cetrafs_nospc_stops)) {
            atomic64_inc(&cetrafs_meta_nospc);
            pr_warn_ratelimited("%s: the device has no space for a new metadata block (%llu): the operation fails "
                                "with ENOSPC -- a thin-provisioned LUN out of space?\n",
                                sb->s_id, (unsigned long long) bh->b_blocknr);
            cetrafs_forget_block(sb, bh->b_blocknr);
        } else {
            r = cetrafs_meta_write_result(sb, bh, r);
        }
        if (r && (!ret || r == -ENOSPC))
            ret = r;
    }
    return ret;
}

/* One block, through the batch writer: the device's own status, not the
 * buffer layer's "uptodate or not", which cannot tell a definite refusal
 * from a torn write (A-4). */
int cetrafs_sync_buffer_keep(struct super_block *sb, struct buffer_head *bh)
{
    int res = -EIO, r;

    if (cetrafs_sb_is_fenced(sb))
        return -EIO;
    r = cetrafs_sync_buffers_keep(sb, &bh, 1, &res);
    return r == -EIO && cetrafs_sb_is_fenced(sb) ? -EIO : res;
}

/*
 * cetrafs_sync_buffer_keep() for several blocks: every write sent under
 * one plug, then all waited for; res[i] is each one's verdict. The
 * boundary bitmap flush wrote its blocks one synchronous write at a time
 * under the node's flush mutex -- ~38 ms a block on a SAN, minutes for
 * a large preallocation, every fsync and close of the node queued behind
 * it (audit B-29, M-8). Returns the first error.
 *
 * Each write's status is its own, carried by its bio, and the buffer
 * stays LOCKED from submit until its verdict is applied. The buffer's
 * BH_Write_EIO is shared: another bitmap writer locking the buffer
 * between the completion and our look would take the error as its own
 * and clear it, and this flush then called a write that failed a
 * success -- and its caller published extents over bits that never
 * reached the device (audit F-19).
 */
struct cetrafs_keep_bio {
    struct completion *all;
    atomic_t *left;
    int status;
};

static void cetrafs_keep_bio_end(struct bio *bio)
{
    struct cetrafs_keep_bio *io = bio->bi_private;

    io->status = blk_status_to_errno(bio->bi_status);
    bio_put(bio);
    if (atomic_dec_and_test(io->left))
        complete(io->all);
}

/* TEST ONLY: the next N batched keep-writes fail, as the device would
 * refuse them (tests/kernel/bmap_flush_batched.sh, F-19). */
static unsigned int cetrafs_keep_batch_fail;
cetrafs_test_param(keep_batch_fail, cetrafs_keep_batch_fail, uint, 0644);
MODULE_PARM_DESC(keep_batch_fail, "TEST ONLY: the next N batched bitmap writes fail");

/*
 * TEST ONLY: the batch as b1ad118 wrote it -- each write's error kept only
 * in the buffer's shared BH_Write_EIO, read after the whole batch -- and
 * a second knob that clears that flag between the completions and the
 * look, as another keep-writer taking the buffer lock there does
 * (tests/kernel/bmap_flush_batched.sh's F-19 control).
 */
static bool cetrafs_keep_batch_legacy;
cetrafs_test_param(keep_batch_legacy, cetrafs_keep_batch_legacy, bool, 0644);
MODULE_PARM_DESC(keep_batch_legacy, "TEST ONLY: batched bitmap writes judged by the shared buffer flag (F-19)");
static bool cetrafs_keep_flag_steal;
cetrafs_test_param(keep_flag_steal, cetrafs_keep_flag_steal, bool, 0644);
MODULE_PARM_DESC(keep_flag_steal, "TEST ONLY: with keep_batch_legacy, another writer clears the error flag first");

static int cetrafs_sync_buffers_keep_legacy(struct super_block *sb, struct buffer_head **bhs, unsigned int n,
                                            int *res)
{
    struct blk_plug plug;
    unsigned int i;
    int ret = 0, r;
    int *st = kmalloc_array(n, sizeof(*st), GFP_NOFS);
    bool *wd = kmalloc_array(n, sizeof(*wd), GFP_NOFS), *wh = kmalloc_array(n, sizeof(*wh), GFP_NOFS);

    if (!st || !wd || !wh) {
        kfree(st);
        kfree(wd);
        kfree(wh);
        return -ENOMEM;
    }
    blk_start_plug(&plug);
    for (i = 0; i < n; i++)
        st[i] = __cetrafs_keep_submit(sb, bhs[i], &wd[i], &wh[i]);
    blk_finish_plug(&plug);
    for (i = 0; i < n; i++) {
        if (st[i] != 1)
            continue;
        wait_on_buffer(bhs[i]);
        if (READ_ONCE(cetrafs_keep_batch_fail)) {
            WRITE_ONCE(cetrafs_keep_batch_fail, cetrafs_keep_batch_fail - 1);
            set_buffer_write_io_error(bhs[i]); /* as the completion records a failure */
        }
        if (READ_ONCE(cetrafs_keep_flag_steal))
            clear_buffer_write_io_error(bhs[i]); /* another party took it */
    }
    for (i = 0; i < n; i++) {
        r = st[i] == 1 ? __cetrafs_keep_wait(bhs[i], wd[i], wh[i]) : st[i];
        res[i] = cetrafs_meta_write_result(sb, bhs[i], r);
        if (res[i] && !ret)
            ret = res[i];
    }
    kfree(st);
    kfree(wd);
    kfree(wh);
    return ret;
}

int cetrafs_sync_buffers_keep(struct super_block *sb, struct buffer_head **bhs, unsigned int n, int *res)
{
    return __cetrafs_sync_buffers_keep(sb, bhs, n, res, false);
}

/* TEST ONLY: a batch waits for each buffer lock in turn, holding the ones
 * before it -- the order that deadlocked (tests/kernel/held_flush_lock_order.sh). */
static bool cetrafs_keep_lock_inorder;
cetrafs_test_param(keep_lock_inorder, cetrafs_keep_lock_inorder, bool, 0644);
MODULE_PARM_DESC(keep_lock_inorder, "TEST ONLY: a flush batch waits for each buffer lock holding the earlier ones");

/* A batch's buffer that someone else held locked, written after the rest
 * of the batch was released (see below). */
static atomic64_t cetrafs_keep_lock_deferred = ATOMIC64_INIT(0);

u64 cetrafs_keep_lock_deferred_count(void)
{
    return (u64) atomic64_read(&cetrafs_keep_lock_deferred);
}

/* 'trylock': a block someone holds locked is skipped, still held -- the
 * heartbeat's flush, which must never wait out a writer that is itself
 * waiting for a full pool to have space (A-4): its owner writes it, and
 * a refused one stays held for the next flush.
 *
 * Without it, a batch still never WAITS for a buffer lock while it holds
 * another: each is locked as it is sent and stays locked until the whole
 * batch completes, and the held list is walked in block order, so the
 * flush held journal blocks (the area sits below the data) while it
 * waited for a directory block whose writer held that block and waited
 * for those same journal blocks -- sync and a rename, both in D for good
 * (KASAN churn run, 2026-11-17). A buffer the batch cannot take at once
 * is written after the batch has unlocked everything, on its own. */
static int __cetrafs_sync_buffers_keep(struct super_block *sb, struct buffer_head **bhs, unsigned int n, int *res,
                                       bool trylock)
{
    struct cetrafs_keep_io {
        struct cetrafs_keep_bio b;
        int state; /* 1 sent, 0 nothing to write, 2 locked by someone: after the batch, < 0 an earlier failure found */
        bool was_dirty, was_held;
    } *io, one;
    DECLARE_COMPLETION_ONSTACK(all);
    atomic_t left;
    struct blk_plug plug;
    unsigned int i;
    int ret = 0, r;

    if (cetrafs_sb_is_fenced(sb))
        return -EIO;
    if (READ_ONCE(cetrafs_keep_batch_legacy))
        return cetrafs_sync_buffers_keep_legacy(sb, bhs, n, res);
    /* One block needs no allocation; with none to be had, one at a time
     * through the same path, which keeps each block's status: a fallback
     * that kept none stopped the mount on a held block refused for space
     * (A-4). */
    io = n == 1 ? &one : kmalloc_array(n, sizeof(*io), GFP_NOFS);
    if (!io) {
        for (i = 0; i < n; i++) {
            res[i] = __cetrafs_sync_buffers_keep(sb, &bhs[i], 1, &res[i], trylock);
            if (res[i] && (!ret || ret == -ENOSPC))
                ret = res[i];
        }
        return ret;
    }
    atomic_set(&left, 1);
    blk_start_plug(&plug);
    for (i = 0; i < n; i++) {
        struct buffer_head *bh = bhs[i];
        struct bio *bio;

        io[i].b.all = &all;
        io[i].b.left = &left;
        io[i].b.status = 0;
        if (trylock || (n > 1 && !READ_ONCE(cetrafs_keep_lock_inorder))) {
            if (!trylock_buffer(bh)) {
                /* the heartbeat leaves it to whoever holds it; any other
                 * flush writes it once this batch holds nothing */
                io[i].state = trylock ? 0 : 2;
                if (!trylock)
                    atomic64_inc(&cetrafs_keep_lock_deferred);
                continue;
            }
        } else {
            lock_buffer(bh); /* also waits out a writeback already in flight; alone, or test-only */
        }
        if (cetrafs_meta_gate_shut(sb)) {
            clear_buffer_dirty(bh); /* a stopped mount writes nothing, writeback included */
            unlock_buffer(bh);
            io[i].state = -ESHUTDOWN;
            continue;
        }
        if (buffer_write_io_error(bh)) {
            /* an earlier write of these bytes failed: put them back --
             * held again if held, never handed to writeback (BC-8) */
            bool held = buffer_cetra_held(bh);

            clear_buffer_write_io_error(bh);
            set_buffer_uptodate(bh);
            unlock_buffer(bh);
            if (!held)
                mark_buffer_dirty(bh);
            io[i].state = -EIO;
            continue;
        }
        io[i].was_dirty = test_clear_buffer_dirty(bh);
        io[i].was_held = test_clear_buffer_cetra_held(bh);
        if (!io[i].was_dirty && !io[i].was_held) {
            unlock_buffer(bh);
            io[i].state = 0;
            continue;
        }
        io[i].state = 1;
        if (READ_ONCE(cetrafs_meta_write_nospc_block) && bh->b_blocknr == READ_ONCE(cetrafs_meta_write_nospc_block)) {
            io[i].b.status = -ENOSPC; /* TEST ONLY: this block refused for space while set, unsent */
            continue;
        }
        if (buffer_cetra_bmap(bh) && READ_ONCE(cetrafs_bmap_write_nospc)) {
            WRITE_ONCE(cetrafs_bmap_write_nospc, cetrafs_bmap_write_nospc - 1);
            io[i].b.status = -ENOSPC; /* TEST ONLY: what a full thin pool answers, unsent */
            continue;
        }
        if (READ_ONCE(cetrafs_keep_batch_fail)) {
            WRITE_ONCE(cetrafs_keep_batch_fail, cetrafs_keep_batch_fail - 1);
            io[i].b.status = -EIO; /* TEST ONLY: refused, unsent */
            continue;
        }
        /* Asked again at the send: the gate above may be a whole batch
         * of buffer locks ago (audit BC-8). Unsent, as a refusal. */
        if (cetrafs_meta_gate_shut(sb)) {
            io[i].b.status = -ESHUTDOWN;
            continue;
        }
        atomic_inc(&left);
        bio = bio_alloc(bh->b_bdev, 1, REQ_OP_WRITE | REQ_SYNC | REQ_META, GFP_NOIO);
        bio->bi_iter.bi_sector = bh->b_blocknr * (bh->b_size >> 9);
        bio_add_folio_nofail(bio, bh->b_folio, bh->b_size, offset_in_folio(bh->b_folio, bh->b_data));
        bio->bi_end_io = cetrafs_keep_bio_end;
        bio->bi_private = &io[i].b;
        submit_bio(bio);
    }
    blk_finish_plug(&plug);
    if (!atomic_dec_and_test(&left))
        wait_for_completion_io(&all);
    for (i = 0; i < n; i++) {
        struct buffer_head *bh = bhs[i];
        bool kept = false;

        r = io[i].state;
        if (r == 2)
            continue; /* below, once nothing is locked */
        if (r == 1) {
            /* still locked: the verdict is applied before anyone else
             * can look at the buffer */
            r = io[i].b.status;
            if (r == -ESHUTDOWN) {
                /* the gate at the send: a stopped mount retries nothing,
                 * and its dirt is not handed back to writeback */
            } else if (r) {
                /* still uptodate: the next boundary retries it -- held
                 * again if it was held, never handed to writeback (A-15) */
                if (io[i].was_held && !io[i].was_dirty)
                    set_buffer_cetra_held(bh);
                else
                    mark_buffer_dirty(bh);
                kept = cetrafs_keep_refusal_survivable(sb, bh, r, io[i].was_held && !io[i].was_dirty);
                r = kept ? -ENOSPC : -EIO;
            }
            unlock_buffer(bh);
        }
        res[i] = kept ? r : cetrafs_meta_write_result(sb, bh, r);
        if (res[i] && (!ret || ret == -ENOSPC))
            ret = res[i]; /* a stop's error before a kept refusal's */
    }
    for (i = 0; i < n; i++) {
        if (io[i].state != 2)
            continue;
        r = __cetrafs_sync_buffers_keep(sb, &bhs[i], 1, &res[i], false);
        if (r && (!ret || ret == -ENOSPC))
            ret = r;
    }
    if (io != &one)
        kfree(io);
    return ret;
}

/*
 * End an update WITHOUT dirtying the buffer: the edit is held back for
 * the next boundary (leafdefer.c), which writes it through the journal.
 * The first time, the buffer is pinned and marked; the caller has listed
 * it already. Writeback never sees it.
 */
void cetrafs_bh_end_update_deferred(struct buffer_head *bh)
{
    /* cetrafs_bh_defer_update() declines an unread buffer before it
     * lists it; this is the backstop. */
    if (cetrafs_bh_refuse_unread(NULL, bh))
        return;
    if (!buffer_cetra_deferred(bh)) {
        get_bh(bh); /* the pin, dropped when the block is unlisted */
        set_buffer_cetra_deferred(bh);
    }
    unlock_buffer(bh);
}

/*
 * A held-back block's bit and its listing change together, under the
 * buffer lock every update holds: an update that finds the bit can then
 * trust it is listed (leafdefer review 2026-11-08, item 1). These are the two ways a
 * listing ends.
 *
 * Unlist: the block was freed, or the mount stopped ('drop' also forgets
 * the cached image), or a single journal write wrote it. The caller holds
 * its own reference.
 */
void cetrafs_bh_deferred_unlist(struct super_block *sb, struct buffer_head *bh, bool drop)
{
    lock_buffer(bh);
    cetrafs_deferred_unlist_locked(sb, bh, drop);
    unlock_buffer(bh);
}

/* Is the block still held back? If so, *disk_crc is the device image it
 * is held back against. */
bool cetrafs_bh_deferred_listed_crc(struct super_block *sb, struct buffer_head *bh, u32 *disk_crc)
{
    bool listed;

    lock_buffer(bh);
    listed = cetrafs_deferred_listed_crc_locked(sb, bh, disk_crc);
    unlock_buffer(bh);
    return listed;
}

/* Settle: a boundary wrote the image whose checksum is 'written_crc'.
 * Unlisted if that is still the image in core; an edit made since stays
 * listed, against the image now on the device. */
void cetrafs_bh_deferred_settle(struct super_block *sb, struct buffer_head *bh, u32 written_crc)
{
    lock_buffer(bh);
    cetrafs_deferred_settle_locked(sb, bh, written_crc);
    unlock_buffer(bh);
}

static bool cetrafs_tree_refusal_stops;
cetrafs_test_param(tree_refusal_stops, cetrafs_tree_refusal_stops, bool, 0644);
MODULE_PARM_DESC(tree_refusal_stops, "TEST ONLY: a tree-block write refused for space stops the mount, as before");

/* TEST ONLY: the next N held-back tree-block target writes answer
 * BLK_STS_NOSPC unsent (tests/kernel/tree_nospc_boundary.sh). */
static unsigned int cetrafs_tree_target_nospc;
cetrafs_test_param(tree_target_nospc, cetrafs_tree_target_nospc, uint, 0644);
MODULE_PARM_DESC(tree_target_nospc, "TEST ONLY: the next N tree-block target writes are refused for space");

static atomic64_t cetrafs_tree_refusals = ATOMIC64_INIT(0);

u64 cetrafs_tree_refusal_count(void)
{
    return (u64) atomic64_read(&cetrafs_tree_refusals);
}

/*
 * A held-back tree block refused DEFINITELY (A-4): nothing landed, its
 * journal entry -- durable, holding this image -- stays live for replay,
 * the block stays held back for the next boundary, and the boundary
 * fails with ENOSPC. That is the state a crash right before the target
 * write leaves, which replay and every peer already handle. Survivable
 * unless tree_refusal_stops says otherwise: counted and said once per
 * call.
 */
bool cetrafs_tree_refusal_survivable(struct super_block *sb, sector_t block, int status)
{
    if (!cetrafs_refusal_definite(status) || READ_ONCE(cetrafs_tree_refusal_stops))
        return false;
    atomic64_inc(&cetrafs_tree_refusals);
    pr_warn_ratelimited("%s: the device refused a held-back tree-block write (block %llu, %d, no space) -- kept "
                        "for the next boundary, which fails with ENOSPC meanwhile\n",
                        sb->s_id, (unsigned long long) block, status);
    return true;
}

static void cetrafs_dtarget_end(struct bio *bio)
{
    struct cetrafs_dtarget_io *io = bio->bi_private;

    io->status = blk_status_to_errno(bio->bi_status);
    bio_put(bio);
    complete(&io->done);
}

/* The two halves of cetrafs_write_deferred_target(), so a batch can
 * have every target in flight at once: submit returns 1 (no longer held
 * back, nothing submitted), 0 (submitted: wait for it) or an error. */
/*
 * Send a held-back block's current image to its own LBA, with a bio of
 * its own so its status is the device's (the buffer layer's completion
 * keeps only "uptodate or not", and a definite refusal must be told from
 * a torn write). 0: sent, the buffer stays LOCKED until
 * cetrafs_wait_deferred_target(); 1: nothing held back, nothing sent;
 * < 0: not sent.
 */
int cetrafs_submit_deferred_target(struct super_block *sb, struct buffer_head *bh, u32 *wcrc,
                                   struct cetrafs_dtarget_io *io)
{
    struct bio *bio;

    if (cetrafs_sb_is_fenced(sb))
        return -EIO;
    lock_buffer(bh);
    if (cetrafs_meta_gate_shut(sb)) {
        unlock_buffer(bh);
        return -EIO; /* not sent: the fence's sweep discards it */
    }
    if (!buffer_cetra_deferred(bh)) {
        unlock_buffer(bh);
        return 1;
    }
    cetrafs_blk_tail_settle(bh); /* what reaches the device carries its CRC */
    /* What this write puts on the device: the settle afterwards compares
     * the image in core with it, under the same lock. */
    *wcrc = ~crc32c(~0U, bh->b_data, CETRAFS_BLOCK_SIZE);
    clear_buffer_write_io_error(bh);
    clear_buffer_dirty(bh);
    init_completion(&io->done);
    io->status = 0;
    if (READ_ONCE(cetrafs_tree_target_nospc)) {
        WRITE_ONCE(cetrafs_tree_target_nospc, cetrafs_tree_target_nospc - 1);
        io->status = -ENOSPC; /* TEST ONLY: what a full thin pool answers, unsent */
        complete(&io->done);
        return 0;
    }
    bio = bio_alloc(bh->b_bdev, 1, REQ_OP_WRITE | REQ_SYNC | REQ_META, GFP_NOIO);
    bio->bi_iter.bi_sector = bh->b_blocknr * (bh->b_size >> 9);
    bio_add_folio_nofail(bio, bh->b_folio, bh->b_size, offset_in_folio(bh->b_folio, bh->b_data));
    bio->bi_private = io;
    bio->bi_end_io = cetrafs_dtarget_end;
    submit_bio(bio);
    return 0;
}

/* The verdict of a sent target. On failure the buffer keeps its image,
 * uptodate and still held back (the next boundary writes it again):
 * a definite refusal is -ENOSPC and the mount runs on, anything else
 * stops it. */
int cetrafs_wait_deferred_target(struct super_block *sb, struct buffer_head *bh, struct cetrafs_dtarget_io *io)
{
    int r;

    wait_for_completion_io(&io->done);
    r = io->status;
    if (!r)
        set_buffer_uptodate(bh);
    unlock_buffer(bh);
    if (r && cetrafs_tree_refusal_survivable(sb, bh->b_blocknr, r))
        return -ENOSPC;
    return cetrafs_meta_write_result(sb, bh, r ? -EIO : 0);
}

/*
 * Write a held-back extent-tree block (leafdefer.c) in place -- but only
 * while it is still held back. The check and the submit are under one
 * buffer lock, and so is a free's drop (cetrafs_deferred_forget_range()),
 * so a block freed meanwhile -- an inode evicted while sync_fs flushes
 * its blocks -- is never written over its next owner. On failure the
 * cached image stays uptodate: it is the only copy of the edit.
 * 1: no longer held back, nothing written.
 */
int cetrafs_write_deferred_target(struct super_block *sb, struct buffer_head *bh, u32 *wcrc)
{
    struct cetrafs_dtarget_io io;
    int r = cetrafs_submit_deferred_target(sb, bh, wcrc, &io);

    return r ? r : cetrafs_wait_deferred_target(sb, bh, &io);
}

/*
 * Copy bytes out of a buffer a writer may be modifying RIGHT NOW under
 * the update protocol above. An unlocked memcpy can copy mid-
 * modification: a torn in-memory view that fails its checksum even
 * though the device and the writer are both fine. Readers that verify
 * a checksum over what they copy must copy under the same lock the
 * writers hold.
 */
void cetrafs_bh_copy_stable(struct buffer_head *bh, void *out, size_t len)
{
    cetrafs_bh_copy_stable_at(bh, 0, out, len);
}

/* The batch's payload copy of a held-back block: stamped first, so the
 * journal's image and the target write carry the same, valid tail. */
void cetrafs_bh_copy_settled(struct buffer_head *bh, void *out)
{
    lock_buffer(bh);
    cetrafs_blk_tail_settle(bh);
    memcpy(out, bh->b_data, CETRAFS_BLOCK_SIZE);
    unlock_buffer(bh);
}

/* The same, from an offset into the block: the CAS layer copies and
 * compares one record's region, and cetrafs_cache_region_after_cas()
 * patches exactly those bytes under the buffer lock -- a local CAS on the
 * same record could otherwise tear another's compare image into a false
 * checksum failure, recorded as damage (audit M13). */
void cetrafs_bh_copy_stable_at(struct buffer_head *bh, unsigned int off, void *out, size_t len)
{
    lock_buffer(bh);
    memcpy(out, bh->b_data + off, len);
    unlock_buffer(bh);
}

int cetrafs_bh_memcmp_stable_at(struct buffer_head *bh, unsigned int off, const void *buf, size_t len)
{
    int r;

    lock_buffer(bh);
    r = memcmp(bh->b_data + off, buf, len);
    unlock_buffer(bh);
    return r;
}

/*
 * Run a read-only test over a buffer's bytes under the buffer lock, for
 * a reader that must not see a writer's half-edited image -- and must
 * not CLAIM the buffer to get that guarantee: a claim released with
 * cetrafs_bh_abort_update() drops a clean buffer's cached image, which
 * on a lookup path means a device re-read every time (file.c's
 * cetrafs_leaf_bh_holds_uninit()).
 */
bool cetrafs_bh_test_stable(struct buffer_head *bh, bool (*test)(const void *data, void *arg), void *arg)
{
    bool r;

    lock_buffer(bh);
    r = test(bh->b_data, arg);
    unlock_buffer(bh);
    return r;
}

/* Release a buffer claimed by cetrafs_bh_begin_update() WITHOUT
 * publishing it: for a path that claimed the block and then decided it
 * had nothing to write after all, or that is about to free the block
 * outright. Every begin must reach exactly one of end/abort on every
 * path -- a buffer left locked wedges every later access to it. */
void cetrafs_bh_abort_update(struct buffer_head *bh)
{
    /* Nothing was published, so drop the uptodate claim -- unless the
     * buffer holds a pending write, where clearing it would discard a
     * write that has not reached the device yet.
     *
     * This matters for a buffer claimed by cetrafs_getblk_overwrite():
     * that one was never read, so its contents are whatever memory the
     * buffer came with, and cetrafs_bh_begin_update_was_uptodate() has
     * already declared them uptodate. Leaving that behind would let the next CACHED read hand
     * out uninitialised memory as the block's real image. For a buffer
     * that really was read the clear is merely a wasted re-read on the
     * next access, and these are rare error paths. */
    if (!cetrafs_bh_pending(bh))
        clear_buffer_uptodate(bh);
    unlock_buffer(bh);
}

/*
 * Claim a block for a write that replaces ALL CETRAFS_BLOCK_SIZE bytes
 * of it.
 *
 * sb_bread() would fetch the old contents first -- a full device round
 * trip to read bytes the very next statement destroys. On a loop device
 * that is free, which is why it went unnoticed; on the shared LUN this
 * filesystem is for it is ~5 ms, and the journal pays it three times per
 * journaled block (payload, header, consume).
 *
 * sb_getblk() allocates the buffer without reading it, and
 * cetrafs_bh_begin_update_was_uptodate() locks it and marks it uptodate
 * without the re-read cetrafs_bh_begin_update() would do for a cleared
 * buffer -- honest only because the caller overwrites every byte before
 * cetrafs_bh_end_update(sb, ) publishes it. Returns the buffer LOCKED:
 * exactly one of cetrafs_bh_end_update(sb, ) / cetrafs_bh_abort_update()
 * must follow on every path, as for begin_update itself.
 *
 * ONLY for a complete overwrite. A partial update must read the block
 * first, or it publishes uninitialised memory as the untouched bytes.
 */
struct buffer_head *cetrafs_getblk_overwrite(struct super_block *sb, sector_t block)
{
    struct buffer_head *bh = sb_getblk(sb, block);

    if (!bh)
        return NULL;

    /* Never read, and about to be overwritten whole: nothing to re-read. */
    (void) cetrafs_bh_begin_update_was_uptodate(bh);
    return bh;
}

/* TEST ONLY: a one-shot stall, held halfway through the next in-place patch
 * of a Zone Group table block. It is consumed (set back to 0) by that patch
 * and holds the buffer lock across the stall, so a reader that copies the
 * record without the lock sees the half-applied image. */
static unsigned int cetrafs_zg_patch_stall_ms;
cetrafs_test_param(zg_patch_stall_ms, cetrafs_zg_patch_stall_ms, uint, 0644);
MODULE_PARM_DESC(zg_patch_stall_ms, "TEST ONLY: stall halfway through the next in-place patch of a ZG table block");

static bool cetrafs_is_zg_table_block(struct super_block *sb, sector_t block)
{
    const cetrafs_superblock_t *raw = cetrafs_sb_raw(sb);
    u64 start;

    if (!raw)
        return false;
    start = le64_to_cpu(raw->zg_table_start);
    return block >= start && block < start + le32_to_cpu(raw->zone_group_count);
}

/*
 * Patch a region of a cached block with content we KNOW is now on the
 * device, instead of dropping the cached copy.
 *
 * A successful compare-and-swap goes straight to the device behind the
 * buffer cache, so the cached copy has to stop being trusted -- but
 * invalidating it throws away a block that is about to be read again
 * (the record a namespace operation just updated is the record the next
 * lookup reads), turning each swap into a later device read. We know
 * the exact bytes the device now holds, so write them into the cached
 * buffer and leave it CLEAN: coherent, and still warm.
 *
 * Any uptodate buffer is patched, dirty or not. A dirty one holds a
 * write that has not reached the device; the swap was computed against
 * the device without it, so for THIS region the swap's bytes are the
 * newer truth, and the rest of the block keeps its pending write. What
 * must not happen is the old fallback, which cleared uptodate on a
 * dirty buffer: "dirty implies uptodate" is what every forced-fresh
 * read relies on to leave a pending write alone (cetrafs_bread_uncached
 * above), and without it the next read fetched the device over the
 * pending write and the write-back then put the old bytes back. A
 * buffer that is not uptodate has nothing stale to correct.
 */
void cetrafs_cache_region_after_cas(struct super_block *sb, sector_t block, unsigned int off, const void *src,
                                    unsigned int len)
{
    struct buffer_head *bh;

    if (off + len > CETRAFS_BLOCK_SIZE)
        return;

    bh = sb_getblk(sb, block);
    if (!bh)
        return;

    lock_buffer(bh);
    if (buffer_uptodate(bh)) {
        unsigned int stall = 0;

        if (READ_ONCE(cetrafs_zg_patch_stall_ms) && cetrafs_is_zg_table_block(sb, block))
            stall = cetrafs_test_take(cetrafs_zg_patch_stall_ms);
        if (stall) {
            /* Split inside the bytes this patch changes, so that the
             * half-applied image differs from both the old and the new
             * one: between the first and the last differing byte. */
            u8 *dst = bh->b_data + off;
            const u8 *nw = src;
            unsigned int first = 0, last = len, split;

            while (first < len && dst[first] == nw[first])
                first++;
            while (last > first && dst[last - 1] == nw[last - 1])
                last--;
            split = first >= last ? len / 2 : first + (last - first) / 2;
            memcpy(dst, nw, split);
            msleep(stall);
            memcpy(dst + split, nw + split, len - split);
        } else {
            memcpy(bh->b_data + off, src, len);
        }
    }
    unlock_buffer(bh);
    brelse(bh);
}

/*
 * Drop a clean cached copy of 'block', if any, so the next read is forced
 * to go back to the device -- the complement to cetrafs_bread_uncached()
 * above, used when a caller knows a *specific* block's ownership just
 * changed hands (a Zone Group or inode just claimed/reclaimed) rather
 * than needing every read of it to always bypass the cache. Same
 * dirty-buffer safety as cetrafs_bread_uncached(): never discard a
 * pending unflushed write. Lazy -- doesn't perform any I/O itself, just
 * clears the uptodate bit so whoever next actually reads this block pays
 * for a real fetch.
 */
void cetrafs_invalidate_block(struct super_block *sb, sector_t block)
{
    struct buffer_head *bh = sb_find_get_block(sb, block);

    if (!bh)
        return;

    lock_buffer(bh);
    if (buffer_uptodate(bh) && !cetrafs_bh_pending(bh))
        clear_buffer_uptodate(bh);
    unlock_buffer(bh);

    brelse(bh);
}

/*
 * Self-fence: discard every dirty metadata buffer this node holds, without
 * writing it.
 *
 * Fenced means a peer has declared this node dead and taken its Zone
 * Groups, locks and journal; from then on every image this node had
 * dirtied -- allocation bitmaps set in cache, tree blocks waiting
 * for a boundary -- is a write aimed at blocks somebody else now owns.
 * The entry points refuse new writes and writepages refuses file data,
 * but what was already dirty in the block device's cache went out with
 * ordinary writeback, over the new owner's bitmap
 * (tests/kernel/fence_drops_dirty_metadata.sh).
 *
 * Only the dirty state goes: buffers stay mapped and uptodate, because
 * this node still holds references to some of them and a cleared mapping
 * under a later submit_bh() is a BUG. Takes the folio lock, then each
 * buffer's lock (the order writeback uses); a write already in flight is
 * waited out -- it was issued before the fence was noticed, the window
 * the fence has always had. Call from process context with nothing held
 * (the heartbeat).
 */
unsigned long cetrafs_drop_dirty_metadata(struct super_block *sb)
{
    struct address_space *mapping = sb->s_bdev->bd_mapping;
    struct folio_batch fbatch;
    unsigned long dropped = 0;
    pgoff_t index = 0;
    unsigned int nr, i;

    folio_batch_init(&fbatch);
    while ((nr = filemap_get_folios_tag(mapping, &index, (pgoff_t) -1, PAGECACHE_TAG_DIRTY, &fbatch))) {
        for (i = 0; i < nr; i++) {
            struct folio *folio = fbatch.folios[i];
            struct buffer_head *head, *bh;

            folio_lock(folio);
            if (folio->mapping != mapping) {
                folio_unlock(folio);
                continue;
            }
            folio_wait_writeback(folio);
            head = folio_buffers(folio);
            if (head) {
                bh = head;
                do {
                    lock_buffer(bh);
                    if (test_clear_buffer_dirty(bh))
                        dropped++;
                    unlock_buffer(bh);
                    bh = bh->b_this_page;
                } while (bh != head);
            }
            folio_cancel_dirty(folio);
            folio_unlock(folio);
        }
        folio_batch_release(&fbatch);
        cond_resched();
    }
    return dropped;
}

/*
 * A block is about to be FREED: drop this node's cached copy of it,
 * dirty or not. cetrafs_invalidate_block() above deliberately leaves a
 * dirty buffer alone -- right for a block we still own, whose pending
 * write is the newest content -- and exactly wrong for one we are
 * giving away: that pending write would land after the next owner's.
 * Taking the buffer lock waits out a write already in flight, which
 * lands while the block is still ours and is harmless.
 */
void cetrafs_forget_block(struct super_block *sb, sector_t block)
{
    struct buffer_head *bh = sb_find_get_block(sb, block);

    if (!bh)
        return;

    lock_buffer(bh);
    clear_buffer_dirty(bh);
    clear_buffer_cetra_held(bh);
    {
        struct xarray *xa = cetrafs_sb_held(sb);

        /* Forgotten: off the list and unpinned now (F-27). */
        if (xa && !READ_ONCE(cetrafs_held_unlist_off) && xa_cmpxchg(xa, block, bh, NULL, 0) == bh)
            put_bh(bh);
    }
    clear_buffer_uptodate(bh);
    /* The caller has handled the write that failed: a BH_Write_EIO left
     * behind is reported again by the next sync of this block -- the
     * held flush still lists it -- and that stopped the mount a tick
     * after a refused replay redo had been survived. */
    clear_buffer_write_io_error(bh);
    unlock_buffer(bh);

    brelse(bh);
}

/* TEST ONLY: stamp every held-back edit's tail CRC at once, as before
 * P9 -- the control of tests/kernel/deferred_tail_lazy.sh. */
static bool cetrafs_tail_eager;
cetrafs_test_param(deferred_tail_eager, cetrafs_tail_eager, bool, 0644);
MODULE_PARM_DESC(deferred_tail_eager, "TEST ONLY: stamp a held-back tree block's tail CRC on every edit");

/* Edits of a held-back block whose tail CRC was left for the boundary. */
static atomic64_t cetrafs_tail_lazy = ATOMIC64_INIT(0);

u64 cetrafs_tail_lazy_count(void)
{
    return (u64) atomic64_read(&cetrafs_tail_lazy);
}

/* TEST ONLY: leave an extent block's eh_generation as it is (the
 * control for tests/kernel/journal_redo_leaf_aba.sh). */
static bool cetrafs_ext_gen_stamp_off;
cetrafs_test_param(ext_gen_stamp_off, cetrafs_ext_gen_stamp_off, bool, 0644);
MODULE_PARM_DESC(ext_gen_stamp_off, "TEST ONLY: do not stamp a new eh_generation on each extent-block write");

/*
 * The {magic, crc} tail that whole-block structures carry so a lock-free
 * reader can tell a torn concurrent write from real corruption
 * (format v0x000F).
 *
 * Generic because three structures need exactly the same thing and only
 * the magic differs: dirent blocks (which have their own implementation
 * in dir.c predating this), extent-leaf blocks and xattr blocks. Each magic is
 * distinct so a block of the wrong KIND is caught rather than parsed as
 * though it were the right one.
 *
 * A record does NOT need this: it lives wholly inside one 512-byte
 * logical sector and cannot tear. These span all eight
 * sectors of their block, so they can.
 */
void cetrafs_blk_tail_stamp(struct buffer_head *bh, u32 magic)
{
    cetrafs_blk_tail_t *tail = (cetrafs_blk_tail_t *) (bh->b_data + CETRAFS_BLK_TAIL_OFF);

    /*
     * An extent leaf or index block carries a fresh eh_generation every
     * time it is written, so its bytes never recur. Journal redo decides
     * "the target write never landed" by the target's CRC alone
     * (cetrafs_journal_judge()), and a tree rebuild writes a byte-
     * identical block elsewhere whenever the entries come out the same:
     * a leaf rebuilt into a block a dead node's entry still names read
     * as that entry's "before" image, and the redo put the dead node's
     * leaf over the live one -- an extent over blocks the survivor had
     * freed (audit J1). Random, not a counter: nothing to
     * persist, and no sequence a restart or a peer replays.
     */
    if ((magic == CETRAFS_LEAF_TAIL_MAGIC || magic == CETRAFS_INDEX_TAIL_MAGIC) && !READ_ONCE(cetrafs_ext_gen_stamp_off))
        ((cetrafs_extent_hdr_t *) bh->b_data)->eh_generation = cetrafs_cpu_to_le32(get_random_u32());

    tail->magic = cetrafs_cpu_to_le32(magic);
    /* A block already held back is not written until a boundary, and
     * every path that takes its image out of memory -- the batch's
     * payload copy, the target write, a single journal write, the end of
     * the hold -- stamps it first (cetrafs_blk_tail_settle()). So its CRC
     * waits for that, once, instead of costing a 4 KiB CRC per edit (audit
     * P9). The generation above still moves on every edit, and
     * is what the tree's cache identity tells edits apart by. */
    if (buffer_cetra_deferred(bh) && !READ_ONCE(cetrafs_tail_eager)) {
        set_buffer_cetra_tail_stale(bh);
        atomic64_inc(&cetrafs_tail_lazy);
        return;
    }
    clear_buffer_cetra_tail_stale(bh);
    atomic64_inc(&cetrafs_update_crcs);
    tail->crc = cetrafs_cpu_to_le32(~crc32c(~0U, bh->b_data, CETRAFS_BLK_TAIL_OFF));
}

/* Stamp a held-back block's tail if an edit left it stale. Under the
 * buffer lock; a no-op for a block whose tail is current. */
void cetrafs_blk_tail_settle(struct buffer_head *bh)
{
    cetrafs_blk_tail_t *tail = (cetrafs_blk_tail_t *) (bh->b_data + CETRAFS_BLK_TAIL_OFF);

    if (!test_clear_buffer_cetra_tail_stale(bh))
        return;
    atomic64_inc(&cetrafs_update_crcs);
    tail->crc = cetrafs_cpu_to_le32(~crc32c(~0U, bh->b_data, CETRAFS_BLK_TAIL_OFF));
}

/*
 * Structure sanity, which is NOT what the checksum proves.
 *
 * A CRC says the bytes are the ones that were written. It says nothing
 * about whether they make sense, and every field below was trusted the
 * moment the CRC passed: a dirent's name_len went straight to
 * dir_emit(), an xattr's value_len straight to a memcpy() aimed at
 * userspace, an extent header's entry count straight into an array
 * index. A peer running older or broken code, a crafted image, or a
 * flipped bit inside a correctly restamped block all produce exactly
 * that -- hostile values behind a valid checksum.
 *
 * Checked where the block is READ rather than at each use, because
 * eh_entries alone has 69 use sites and a rule that every one of them
 * must remember is a rule one of them will forget.
 *
 * Cost: for an extent leaf or index this is a few compares on the
 * header, because that read is on the per-block mapping path and anything proportional
 * to the entry count would land in cetrafs_get_block()'s budget
 * (docs/PERFORMANCE.md). Dirent and xattr blocks are read by namespace
 * and xattr operations only, never per block of data, so there the scan
 * over the entries is affordable and is done.
 */
bool cetrafs_blk_struct_ok_magic(const struct buffer_head *bh, u32 magic)
{
    /* The rules live in cetrafs.h, shared with fsck. */
    return cetrafs_blk_struct_ok(bh->b_data, magic);
}

/* The same test over a private copy of a block: what a reader that
 * copied the buffer must re-check, since the buffer it validated can be
 * re-read under it before the copy is taken. */
bool cetrafs_blk_image_valid(const void *img, u32 magic)
{
    const cetrafs_blk_tail_t *tail = (const cetrafs_blk_tail_t *) ((const u8 *) img + CETRAFS_BLK_TAIL_OFF);

    if (cetrafs_le32(tail->magic) != magic)
        return false;
    if (cetrafs_le32(tail->crc) != ~crc32c(~0U, img, CETRAFS_BLK_TAIL_OFF))
        return false;
    /* Integrity first, then sense. Both failures take the same route --
     * retry fresh, then -EUCLEAN -- because a lockless reader can catch
     * a writer mid-update and see either. */
    return cetrafs_blk_struct_ok(img, magic);
}

bool cetrafs_blk_tail_valid(const struct buffer_head *bh, u32 magic)
{
    /* A held-back block with a stale tail is this node's own edit, still
     * in memory (an uncached read returns a held buffer as it is): its
     * CRC is stamped when it leaves memory. Its structure is checked as
     * any block's is. */
    if (buffer_cetra_tail_stale(bh)) {
        const cetrafs_blk_tail_t *tail = (const cetrafs_blk_tail_t *) (bh->b_data + CETRAFS_BLK_TAIL_OFF);

        return cetrafs_le32(tail->magic) == magic && cetrafs_blk_struct_ok(bh->b_data, magic);
    }
    return cetrafs_blk_image_valid(bh->b_data, magic);
}

/* The test cetrafs_blk_tail_bread() applies to a fresh read, for a caller
 * that batches its own reads (the tree walk's batch, file.c). */
bool cetrafs_blk_read_accepts(const struct buffer_head *bh, u32 magic)
{
    return !cetrafs_tear_injected() && cetrafs_blk_tail_valid(bh, magic);
}

/* TEST ONLY: for this many ms after it is set, every tail-checksummed
 * image read reads torn -- a peer's write that takes that long to land. */
static unsigned int cetrafs_tail_tear_ms;
static unsigned long cetrafs_tail_tear_until;
static int cetrafs_tail_tear_do(const char *val, const struct kernel_param *kp)
{
    int ret = param_set_uint(val, kp);

    if (!ret)
        WRITE_ONCE(cetrafs_tail_tear_until, jiffies + msecs_to_jiffies(cetrafs_tail_tear_ms));
    return ret;
}
static int cetrafs_tail_tear_set(const char *val, const struct kernel_param *kp)
{
    return cetrafs_test_param_set(val, kp, cetrafs_tail_tear_do);
}
static const struct kernel_param_ops cetrafs_tail_tear_ops = {.set = cetrafs_tail_tear_set, .get = param_get_uint};
module_param_cb(tail_tear_ms, &cetrafs_tail_tear_ops, &cetrafs_tail_tear_ms, CETRAFS_TEST_PARAM_PERM(0644));
MODULE_PARM_DESC(tail_tear_ms, "TEST ONLY: every tail-checksummed read reads torn for this many ms from now");

bool cetrafs_tear_injected(void)
{
    return READ_ONCE(cetrafs_tail_tear_ms) && time_before(jiffies, READ_ONCE(cetrafs_tail_tear_until));
}

/* TEST ONLY: the same for the checksummed RECORD readers -- inode record,
 * node row, ZG record, BG descriptor (tests/kernel/record_tear_converges.sh). */
static unsigned int cetrafs_record_tear_ms;
static unsigned long cetrafs_record_tear_until;
static int cetrafs_record_tear_do(const char *val, const struct kernel_param *kp)
{
    int ret = param_set_uint(val, kp);

    if (!ret)
        WRITE_ONCE(cetrafs_record_tear_until, jiffies + msecs_to_jiffies(cetrafs_record_tear_ms));
    return ret;
}
static int cetrafs_record_tear_set(const char *val, const struct kernel_param *kp)
{
    return cetrafs_test_param_set(val, kp, cetrafs_record_tear_do);
}
static const struct kernel_param_ops cetrafs_record_tear_ops = {.set = cetrafs_record_tear_set, .get = param_get_uint};
module_param_cb(record_tear_ms, &cetrafs_record_tear_ops, &cetrafs_record_tear_ms, CETRAFS_TEST_PARAM_PERM(0644));
MODULE_PARM_DESC(record_tear_ms, "TEST ONLY: every checksummed record read reads torn for this many ms from now");

/* 'what' names the reader in the log: the test's proof that its
 * operation reached the reader it is about. Not ratelimited -- a
 * suppressed line would read as "never reached"; the window bounds it. */
bool cetrafs_record_tear_injected(const char *what)
{
    if (likely(!READ_ONCE(cetrafs_record_tear_ms)) || !time_before(jiffies, READ_ONCE(cetrafs_record_tear_until)))
        return false;
    pr_info("record_tear_ms: tore a %s read\n", what);
    return true;
}

void cetrafs_tear_backoff(int attempt)
{
    msleep(1U << min(attempt, 7));
}

/* TEST ONLY: a damaged tree or xattr block marks inode 0, as before
 * audit M-13 -- no file's writes are refused
 * (tests/kernel/tree_damage_marks_inode.sh). */
static bool cetrafs_tree_damage_ino0;
cetrafs_test_param(tree_damage_ino0, cetrafs_tree_damage_ino0, bool, 0644);
MODULE_PARM_DESC(tree_damage_ino0, "TEST ONLY: a damaged tree, xattr or dirent block marks no file");

bool cetrafs_tree_damage_unowned(void)
{
    return READ_ONCE(cetrafs_tree_damage_ino0);
}

/* TEST ONLY: a torn tree block awaiting a peer's replay counts as
 * damage, as before audit F-35 (tests/kernel/torn_leaf_awaits_replay.sh). */
static bool cetrafs_tear_replay_ignored;
cetrafs_test_param(tear_replay_ignored, cetrafs_tear_replay_ignored, bool, 0644);
MODULE_PARM_DESC(tear_replay_ignored, "TEST ONLY: a torn tree block whose file a dirty-journal node has open is damage");

/* TEST ONLY: any dirty journal excuses the tear, its entries unread, as
 * before audit N-33 (tests/kernel/torn_leaf_awaits_replay.sh). */
static bool cetrafs_tear_replay_any_entry;
cetrafs_test_param(tear_replay_any_entry, cetrafs_tear_replay_any_entry, bool, 0644);
MODULE_PARM_DESC(tear_replay_any_entry, "TEST ONLY: a dirty journal excuses a torn tree block without an entry for it");

/*
 * A tree block of file 'ino' that stays torn while another node that
 * has the file open -- or holds its lock -- has a DIRTY journal is that
 * node's write, most likely stopped by its death: its replay rewrites
 * the block, and until then the read fails. Marked damaged, the file
 * refused every write on this node until it remounted -- a VM image
 * HA had just restarted here, unwritable after the replay had repaired
 * it (audit F-35, BM-37). Read fresh; a read that fails
 * explains nothing, and the verdict stands.
 *
 * The flag alone is not that write: it stays set for a node's whole
 * session, so any tear in any file such a node had open went uncounted
 * -- real damage with it (audit N-33). The excuse needs the
 * file to be the incarnation the block was read for, and the node's
 * journal to hold an entry its replay would redo ON THIS BLOCK
 * (cetrafs_journal_node_redo_targets(); undecidable answers yes, and
 * the next read judges again).
 */
static bool cetrafs_tear_awaits_replay(struct super_block *sb, u64 ino, u64 generation, u64 lba,
                                       const char *what)
{
    cetrafs_inode_t raw;
    u64 others;
    u32 me;

    if (!ino || READ_ONCE(cetrafs_tear_replay_ignored) || cetrafs_sb_get_node_id(sb, &me))
        return false;
    cetrafs_invalidate_raw_inode(sb, ino);
    if (cetrafs_read_raw_inode(sb, ino, &raw))
        return false;
    if (generation && cetrafs_le64(raw.generation) != generation)
        return false; /* another file's now: no replay of the old one's writes repairs it */
    others = cetrafs_le64(raw.read_open_nodes) | cetrafs_le64(raw.suspended_writer_nodes);
    if (cetrafs_lock_mode_held(cetrafs_le32(raw.lock_mode)))
        others |= 1ULL << (cetrafs_le32(raw.lock_owner_node) % CETRAFS_MAX_READER_NODES);
    others &= ~(1ULL << (me % CETRAFS_MAX_READER_NODES));
    while (others) {
        u32 n = (u32) __ffs64(others);
        bool dirty = false;

        others &= ~(1ULL << n);
        bool redo = true;

        if (!cetrafs_journal_node_is_dirty(sb, n, &dirty) && dirty &&
            (READ_ONCE(cetrafs_tear_replay_any_entry) || cetrafs_journal_node_redo_targets(sb, n, lba, &redo) ||
             redo)) {
            pr_warn_ratelimited("%s block %llu of ino=%llu reads torn while node %u, which has the file open, has "
                                "an unreplayed journal -- its write, awaiting replay: not counted as damage\n",
                                what, (unsigned long long) lba, (unsigned long long) ino, n);
            return true;
        }
    }
    return false;
}

struct cetrafs_sr_tail {
    u32 magic;
    int (*copy)(struct buffer_head *bh, void *ctx);
    void *ctx;
    int copies_torn;
};

/* cetrafs_read_stable()'s judge for a tail-checksummed block: kept --
 * or, for a reader that parses a private copy, copied, and the COPY
 * judged: the buffer can be re-read torn under it between the check and
 * the copy (audit L3). */
static int cetrafs_sr_blk_tail(struct buffer_head *bh, void *ctx)
{
    struct cetrafs_sr_tail *t = ctx;
    int v;

    if (!cetrafs_blk_read_accepts(bh, t->magic))
        return CETRAFS_SR_TORN;
    if (!t->copy)
        return CETRAFS_SR_KEEP;
    v = t->copy(bh, t->ctx);
    if (v == CETRAFS_SR_TORN)
        t->copies_torn++;
    return v;
}

/*
 * Forced-fresh read of a tail-checksummed block, retrying a mismatch.
 *
 * A mismatch is usually NOT corruption: it is a peer's in-flight 4 KiB
 * write seen torn, which converges as soon as that write completes. So
 * back off and re-read, with a budget measured in the time a peer's
 * write takes (milliseconds on a real LUN) rather than in microseconds
 * -- P5's rule, learned when three readers spent a five-attempt budget
 * in a few microseconds against a write that takes milliseconds.
 */
/*
 * 0 with the block in *keep (copy NULL) or copied (copy set); -EAGAIN
 * when some read was whole but no copy of it was (copy set only): a
 * block in motion, not damage; the copy's errno; -EIO otherwise,
 * *unjudged as below.
 */
static int __cetrafs_blk_tail_read(struct super_block *sb, u64 ino, u64 generation, u64 lba, u32 magic,
                                   const char *what, bool *unjudged, int (*copy)(struct buffer_head *bh, void *ctx),
                                   void *cctx, struct buffer_head **keep)
{
    struct cetrafs_sr_tail t = {.magic = magic, .copy = copy, .ctx = cctx};
    struct buffer_head *bh = NULL;
    int nread, chk, v;

    /* The block is its file's: marking inode 0 counted the damage and
     * refused nothing, so writes went on through a tree that had just
     * failed its checksum (audit M-13). */
    if (cetrafs_tree_damage_unowned())
        ino = generation = 0;

    /* Every block read here -- extent leaf, interior index, xattr -- is
     * reached through an address read off the device, and the xattr and
     * leaf writers journal and write back what they read. The tree
     * readers checked theirs before calling (inode.c); an inode's
     * xattr_block went straight here unchecked (rule 19's asymmetry), so
     * the one check now sits where all of them pass. */
    chk = cetrafs_block_addr_check(sb, ino, generation, lba, what);
    if (chk)
        return -EIO; /* not data (marked), or cannot tell: never -EAGAIN, a block in motion to a copy reader */

    v = cetrafs_read_stable(sb, lba, CETRAFS_BLK_TAIL_READ_RETRIES, CETRAFS_SR_FRESH, true, cetrafs_sr_blk_tail, &t,
                            &bh, &nread);
    if (!v) {
        if (keep)
            *keep = bh;
        return 0;
    }
    if (v != -EAGAIN)
        return v; /* the copy's own error */

    /* Corrupt only if every attempt READ the block and every one failed
     * its checks. A read that failed is the device's error, not the
     * block's: counting it made a transient path error "run fsck" and,
     * under corruption=stop, a stopped mount (ERRORS.md kind 1). */
    if (nread < CETRAFS_BLK_TAIL_READ_RETRIES) {
        pr_err_ratelimited("%s block %llu could not be read (%d of %d attempts failed) -- I/O error\n", what,
                           (unsigned long long) lba, CETRAFS_BLK_TAIL_READ_RETRIES - nread,
                           CETRAFS_BLK_TAIL_READ_RETRIES);
        return -EIO;
    }
    /* A read that came back whole is not damage, whatever its copy did:
     * that is a block being rewritten under the reader, and the caller
     * gives up on it as such. */
    if (t.copies_torn)
        return -EAGAIN;
    if (cetrafs_tear_awaits_replay(sb, ino, generation, lba, what)) {
        cetrafs_invalidate_block(sb, lba); /* the next read checks again */
        return -EIO;
    }
    if (unjudged) {
        *unjudged = true;
        cetrafs_invalidate_block(sb, lba);
        return -EIO;
    }
    pr_err("%s block %llu failed its tail checksum %d times -- corrupted, not just a torn concurrent read\n", what,
           (unsigned long long) lba, CETRAFS_BLK_TAIL_READ_RETRIES);
    cetrafs_sb_corrupt_owner(sb, ino, generation);
    /* And do not leave it behind. The last attempt's buffer is still
     * cached and uptodate, and a reader that trusts its cache takes an
     * uptodate block as already verified -- so the read that this call
     * just refused would be served, unchecked, by the next one. */
    cetrafs_invalidate_block(sb, lba);
    return -EIO;
}

struct buffer_head *cetrafs_blk_tail_bread(struct super_block *sb, u64 ino, u64 generation, u64 lba, u32 magic,
                                          const char *what)
{
    struct buffer_head *bh = NULL;

    return __cetrafs_blk_tail_read(sb, ino, generation, lba, magic, what, NULL, NULL, NULL, &bh) ? NULL : bh;
}

/*
 * For a LOCKLESS reader, who read the record naming the block with no
 * lock held: a block that fails every attempt may simply not be this
 * file's any more -- freed by a peer's setxattr and reused as another
 * kind -- and judging it damage marked a healthy file (writes refused,
 * under corruption=stop the mount stopped; audit, N-51). So
 * the verdict is the caller's: *bad says every read of it failed its
 * checks, and the caller re-reads the record. Still named, it calls
 * cetrafs_blk_tail_judge(); moved, it starts over.
 */
struct buffer_head *cetrafs_blk_tail_bread_unjudged(struct super_block *sb, u64 ino, u64 generation, u64 lba,
                                                   u32 magic, const char *what, bool *bad)
{
    struct buffer_head *bh = NULL;

    *bad = false;
    return __cetrafs_blk_tail_read(sb, ino, generation, lba, magic, what, bad, NULL, NULL, &bh) ? NULL : bh;
}

/*
 * The same read for a reader that parses a private COPY of the block:
 * 'copy' takes it from each read whose block checks pass, and judges the
 * copy as cetrafs_read_stable() judges a block -- CETRAFS_SR_TORN reads
 * again, 0 accepts, an errno ends it. 'bad' NULL judges a block that
 * never read whole here, as cetrafs_blk_tail_bread(); else as the
 * _unjudged read. 0, -EAGAIN when no copy came out whole (a block in
 * motion: never damage), the copy's errno, or -EIO.
 */
int cetrafs_blk_tail_read_copy(struct super_block *sb, u64 ino, u64 generation, u64 lba, u32 magic, const char *what,
                               bool *bad, int (*copy)(struct buffer_head *bh, void *ctx), void *ctx)
{
    if (bad)
        *bad = false;
    return __cetrafs_blk_tail_read(sb, ino, generation, lba, magic, what, bad, copy, ctx, NULL);
}

void cetrafs_blk_tail_judge(struct super_block *sb, u64 ino, u64 generation, u64 lba, const char *what)
{
    pr_err("%s block %llu failed its tail checksum %d times and its file still names it -- corrupted, not just a "
           "torn concurrent read\n",
           what, (unsigned long long) lba, CETRAFS_BLK_TAIL_READ_RETRIES);
    cetrafs_sb_corrupt_owner(sb, ino, generation);
}

/*
 * TEST ONLY: the publish-point cache flushes below become no-ops (the
 * pre-fix behaviour). tests/kernel/publish_flushes_cache.sh.
 */
static bool cetrafs_publish_flush_skip;
cetrafs_test_param(publish_flush_skip, cetrafs_publish_flush_skip, bool, 0644);
MODULE_PARM_DESC(publish_flush_skip, "TEST ONLY: skip the device cache flush at publish points");

/* TEST ONLY: every publish-point flush sleeps this long first, as a slow
 * array's cache flush would (tests/kernel/fsync_convert_stall.sh). */
static unsigned int cetrafs_publish_flush_stall_ms;
cetrafs_test_param(publish_flush_stall_ms, cetrafs_publish_flush_stall_ms, uint, 0644);
MODULE_PARM_DESC(publish_flush_stall_ms, "TEST ONLY: sleep this long before each publish-point cache flush");

/*
 * Make every write that has COMPLETED so far durable: a cache flush.
 *
 * Completed is not durable. On a volatile write cache -- and a
 * shared LUN may well be write-back -- two writes that completed in
 * order can survive a power cut in either order, or one without the
 * other. Every publish is an ordering claim of that kind: the record
 * names blocks whose data, leaves and bitmap bits were written first
 * (rule 8), and a free that follows a publish relies on the publish
 * having reached the device (rule 21). Both halves need a flush between
 * them, not a completion. On a device without a volatile cache the block
 * layer completes the flush at once.
 */
int cetrafs_publish_flush(struct super_block *sb)
{
    if (READ_ONCE(cetrafs_publish_flush_skip) || !sb->s_bdev)
        return 0;
    if (READ_ONCE(cetrafs_publish_flush_stall_ms))
        msleep(READ_ONCE(cetrafs_publish_flush_stall_ms));
    return blkdev_issue_flush(sb->s_bdev);
}

/*
 * Copy 'len' bytes of a cached block out WHOLE: under the buffer lock,
 * which every in-place patch of a cached block takes
 * (cetrafs_cache_region_after_cas(), the update protocol). A plain
 * memcpy of b_data can interleave with such a patch and produce an
 * image that never existed. 'split', 'stall_ms' and 'unlocked' are for
 * tests: copy in two pieces with a pause between them, and optionally
 * without the lock (the pre-fix behaviour), so a tear can be held open.
 */
void cetrafs_bh_snapshot(struct buffer_head *bh, void *dst, unsigned int len, unsigned int split,
                         unsigned int stall_ms, bool unlocked)
{
    if (split > len)
        split = len;
    if (!unlocked)
        lock_buffer(bh);
    memcpy(dst, bh->b_data, split);
    if (stall_ms)
        msleep(stall_ms);
    memcpy((u8 *) dst + split, bh->b_data + split, len - split);
    if (!unlocked)
        unlock_buffer(bh);
}
