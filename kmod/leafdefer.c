// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * leafdefer.c -- a regular file's extent-tree blocks, held back from the
 * device until a durability boundary and then written through the
 * journal.
 *
 * Every 4 KiB guest write into a preallocated image converts a block out
 * of an uninit extent, so its leaf changes on every write. Journaling each
 * change costs three device cache flushes, which is the "unusably slow
 * guest" (file.c, the convert path), so a regular file's leaf and
 * interior edits wait for the next boundary -- close, fsync, sync_fs,
 * unmount. Until 2026-11-08 "wait" meant "left dirty in the buffer
 * cache", and then:
 *
 *  - the boundary wrote them IN PLACE, unjournaled. A 4 KiB leaf on a
 *    512-byte-sector device written across a power cut tears, the tear
 *    destroys the old map with the new one, every read of the range it
 *    maps returns -EIO and fsck cannot repair it: the one way a dying
 *    hypervisor left an image that neither restarts nor repairs
 *    (crash review 2026-11-08, C1);
 *  - kernel writeback could write them at ANY moment, with no flush
 *    ahead of them, so a reordering cache could persist a leaf marking a
 *    block written while the block's data or allocation bit was still
 *    volatile (C2) -- and torn, as above;
 *  - nothing dropped a deferred leaf whose block a truncate or punch
 *    freed, so writeback later wrote the old leaf over the block's next
 *    owner.
 *
 * Now a deferred block is NOT dirty. It carries BH_CetraDeferred and a
 * reference that pins it in the cache, and it is listed here with the
 * checksum of the image still on the device (the journal entry's replay
 * guard) and its inode. Writeback never sees it. A boundary writes all
 * of an inode's deferred blocks in one journal batch
 * (cetrafs_journal_write_deferred(): data and bits flushed first, then
 * the entries, a flush, the targets), so a crash anywhere leaves either
 * the old map or one the journal redoes. A free of the block drops it.
 *
 * Everything that treated "dirty" as "this buffer holds a write the
 * device has not seen; do not discard it" now asks cetrafs_bh_pending().
 */
#define pr_fmt(fmt) "cetrafs: " fmt

#include <linux/blkdev.h>
#include <linux/buffer_head.h>
#include <linux/delay.h>
#include <linux/crc32c.h>
#include <linux/fs.h>
#include <linux/pagemap.h>
#include <linux/slab.h>
#include <linux/xarray.h>

#include "kmod.h"

struct cetrafs_deferred {
    struct buffer_head *bh; /* pinned: one reference held while listed */
    u64 ino;
    u64 generation; /* with ino: the journal entry's owner (L9) */
    u32 disk_crc; /* CRC32C of the block as it reads on the device */
    /* On its inode's list, or on the mount's orphan list once the inode
     * was evicted; under the xarray's lock. A boundary walks only its
     * own inode's (leafdefer review 2026-11-08, item 3). */
    struct list_head node;
    /* On the mount's orphan list: kept with the list move, so "on this
     * inode's list" is two loads, not a walk of the list. */
    bool orphan;
};

/* Blocks handed to the orphan list by an eviction, and orphans an edit
 * brought back to their inode's list (procfs). */
atomic64_t cetrafs_deferred_orphaned = ATOMIC64_INIT(0);
atomic64_t cetrafs_deferred_adopted = ATOMIC64_INIT(0);

/* TEST ONLY: the update path as it was before the orphan flag -- it
 * walks the inode's list to decide adoption, and computes the
 * pre-image CRC of a block already held back (ioutil.c). The control
 * of tests/kernel/deferred_hold_cost.sh. */
static bool cetrafs_deferred_eager_knob;
cetrafs_test_param(deferred_hold_eager, cetrafs_deferred_eager_knob, bool, 0644);
MODULE_PARM_DESC(deferred_hold_eager, "TEST ONLY: re-hold a held-back block the old way (list walk, pre-image CRC)");

bool cetrafs_deferred_eager(void)
{
    return READ_ONCE(cetrafs_deferred_eager_knob);
}

atomic64_t cetrafs_deferred_holds = ATOMIC64_INIT(0);
atomic64_t cetrafs_deferred_list_steps = ATOMIC64_INIT(0);

/* Is 'd' on 'head'? Under the xarray lock. Only the TEST ONLY eager
 * path calls it: the flag answers the same question in O(1). */
static bool cetrafs_deferred_on_list(struct cetrafs_deferred *d, struct list_head *head)
{
    struct cetrafs_deferred *e;
    u64 steps = 0;
    bool found = false;

    list_for_each_entry(e, head, node) {
        steps++;
        if (e == d) {
            found = true;
            break;
        }
    }
    atomic64_add(steps, &cetrafs_deferred_list_steps);
    return found;
}

/* TEST ONLY: decline every NEW deferral, so the caller writes the block
 * through the journal at once -- a tree edit reaches the device at
 * update time, as before deferral existed. Lets
 * tests/crash/buffered_extent_order.sh stage the old write order (an
 * extent marked written on the device before its data) and test the
 * buffered-write fix on its own, without this file's protection in the
 * way. A block already deferred stays deferred: declining it would
 * write it twice. */
static bool cetrafs_leaf_defer_off;
cetrafs_test_param(leaf_defer_off, cetrafs_leaf_defer_off, bool, 0644);
MODULE_PARM_DESC(leaf_defer_off, "TEST ONLY: write tree-block edits through the journal at update time instead of deferring them");

/*
 * End an update by deferring the block instead of dirtying it. The
 * buffer must be locked in an update (cetrafs_bh_begin_update_crc()),
 * and prev_crc is what that returned: the image before THIS update,
 * which is the device's image the first time the block is deferred.
 *
 * 0: deferred, and the buffer is unlocked. Nonzero: nothing was done and
 * the buffer is STILL LOCKED -- the caller writes it now instead, through
 * cetrafs_journal_write_block() with the same prev_crc.
 */
int cetrafs_bh_defer_update(struct inode *inode, struct buffer_head *bh, u32 prev_crc)
{
    struct xarray *xa = cetrafs_sb_deferred(inode->i_sb);
    struct cetrafs_deferred *d, *old;

    if (!xa)
        return -EINVAL;
    /* Not the device's image: declined, so the journal write refuses it
     * and stops the mount (cetrafs_bh_refuse_unread()). */
    if (buffer_cetra_unread(bh))
        return -EIO;
    if (READ_ONCE(cetrafs_leaf_defer_off) && !buffer_cetra_deferred(bh))
        return -EAGAIN; /* test-only; see the parameter */
    if (buffer_cetra_deferred(bh)) {
        bool listed;

        /* The bit and the listing change together under the buffer
         * lock, which this update holds, so a set bit means listed --
         * with the device's image. Confirmed, not trusted: a bit without
         * its listing would leave this edit written by nothing. */
        xa_lock(xa);
        old = xa_load(xa, bh->b_blocknr);
        listed = old && old->bh == bh;
        if (listed)
            atomic64_inc(&cetrafs_deferred_holds);
        /* ...and listed on THIS inode's list. An entry its inode's
         * eviction moved to the mount's orphans (a boundary that failed)
         * is written only at sync_fs or unmount, so this edit would miss
         * the reopened file's own fsync and close, and a split's shrunk
         * source leaf would miss the batch its destination goes in
         * (cetrafs_convert_source_durable()). Bring it home: unlist and
         * settle find it through the xarray from either list. */
        if (listed) {
            bool home;

            if (cetrafs_deferred_eager())
                home = old->ino == inode->i_ino && cetrafs_deferred_on_list(old, cetrafs_inode_deferred(inode));
            else
                home = old->ino == inode->i_ino && !old->orphan;
            if (!home)
                atomic64_inc(&cetrafs_deferred_adopted);
            list_move_tail(&old->node, cetrafs_inode_deferred(inode));
            old->ino = inode->i_ino;
            old->orphan = false;
            old->generation = cetrafs_inode_get_generation(inode);
        }
        xa_unlock(xa);
        if (!WARN_ON_ONCE(!listed)) {
            cetrafs_bh_end_update_deferred(bh);
            return 0;
        }
        /* Listed again below, against this update's before-image: the
         * best evidence of the device's left. The pin is already held. */
    }
    /* Nothing leaves a tree block dirty any more: its pre-update image
     * would not be the device's, and the replay guard recorded from it
     * would refuse a torn target's redo. Say so; the boundary still
     * writes it. */
    WARN_ON_ONCE(buffer_dirty(bh) || buffer_cetra_held(bh)); /* held: written by the next tick, ahead of its journal */
    /* Cannot fail: a block not listed would have to be written now, and
     * a leaf written ahead of its index is the ordering this exists to
     * keep (cetrafs_convert_source_durable()). 24 bytes. */
    d = kmalloc(sizeof(*d), GFP_NOFS | __GFP_NOFAIL);
    d->bh = bh;
    d->ino = inode->i_ino;
    d->generation = cetrafs_inode_get_generation(inode);
    d->disk_crc = prev_crc;
    d->orphan = false;
    INIT_LIST_HEAD(&d->node);
    old = xa_store(xa, bh->b_blocknr, d, GFP_NOFS | __GFP_NOFAIL);
    xa_lock(xa);
    if (WARN_ON_ONCE(old)) {
        /* Listed without its bit: cannot happen while the pin holds the
         * buffer. Keep the older entry's device image, drop its pin. */
        d->disk_crc = old->disk_crc;
        list_del(&old->node);
    }
    /* Linked after the store, under the buffer lock this update holds:
     * an unlist takes the same lock, so it never finds the entry half
     * listed, and a boundary of this inode is excluded by
     * invalidate_lock. */
    list_add_tail(&d->node, cetrafs_inode_deferred(inode));
    xa_unlock(xa);
    if (old) {
        brelse(old->bh);
        kfree(old);
    }
    cetrafs_bh_end_update_deferred(bh); /* pins it, sets the bit, unlocks */
    return 0;
}

/* The device's checksum for a deferred block, or 'fallback' if it is not
 * deferred. */
u32 cetrafs_deferred_disk_crc(struct super_block *sb, struct buffer_head *bh, u32 fallback)
{
    struct xarray *xa = cetrafs_sb_deferred(sb);
    struct cetrafs_deferred *d;
    u32 crc = fallback;

    if (!xa || !buffer_cetra_deferred(bh))
        return fallback;
    xa_lock(xa);
    d = xa_load(xa, bh->b_blocknr);
    if (d)
        crc = d->disk_crc;
    xa_unlock(xa);
    return crc;
}

/*
 * Unlist a held-back block. The caller holds the buffer LOCKED (ioutil.c,
 * cetrafs_bh_deferred_unlist()) and its own reference: the bit, the
 * listing and the pin go together, so an update -- which holds the same
 * lock -- sees either all of them or none. 'drop' also forgets the
 * cached image: a freed block, or a stopped mount's unwritten change.
 */
void cetrafs_deferred_unlist_locked(struct super_block *sb, struct buffer_head *bh, bool drop)
{
    struct xarray *xa = cetrafs_sb_deferred(sb);
    struct cetrafs_deferred *d = NULL;
    bool pinned = buffer_cetra_deferred(bh);

    if (xa && pinned) {
        xa_lock(xa);
        d = xa_load(xa, bh->b_blocknr);
        if (d && d->bh == bh) {
            __xa_erase(xa, bh->b_blocknr);
            list_del(&d->node);
        } else {
            d = NULL;
        }
        xa_unlock(xa);
    }
    /* No longer held back: a cached image left in memory must carry a
     * valid tail for whoever reads or writes it next (P9). */
    if (!drop)
        cetrafs_blk_tail_settle(bh);
    clear_buffer_cetra_tail_stale(bh);
    clear_buffer_cetra_deferred(bh);
    if (drop) {
        clear_buffer_dirty(bh);
        clear_buffer_uptodate(bh);
    }
    if (pinned)
        put_bh(bh); /* the pin; the caller's reference keeps the buffer */
    kfree(d);
}

/* Under the buffer lock (listing and settle change together under it):
 * is the block still held back, and against which device image? */
bool cetrafs_deferred_listed_crc_locked(struct super_block *sb, struct buffer_head *bh, u32 *disk_crc)
{
    struct xarray *xa = cetrafs_sb_deferred(sb);
    struct cetrafs_deferred *d;
    bool listed;

    if (!xa)
        return false;
    xa_lock(xa);
    d = xa_load(xa, bh->b_blocknr);
    listed = d && d->bh == bh;
    if (listed)
        *disk_crc = d->disk_crc;
    xa_unlock(xa);
    return listed;
}

/*
 * A boundary wrote this block's image, checksum 'written_crc' (buffer
 * LOCKED, as above). If that is still the image in core, the block is
 * done with. If not, an update edited it after the write -- the batch
 * holds no lock against a file that was not in core when it started
 * (cetrafs_deferred_flush_all()) -- and it stays listed, now against
 * the image the device holds, so the next boundary's entry carries a
 * replay guard that matches the device.
 */
void cetrafs_deferred_settle_locked(struct super_block *sb, struct buffer_head *bh, u32 written_crc)
{
    struct xarray *xa = cetrafs_sb_deferred(sb);
    struct cetrafs_deferred *d;

    if (!xa || !buffer_cetra_deferred(bh))
        return;
    if (~crc32c(~0U, bh->b_data, CETRAFS_BLOCK_SIZE) == written_crc) {
        cetrafs_deferred_unlist_locked(sb, bh, false);
        return;
    }
    xa_lock(xa);
    d = xa_load(xa, bh->b_blocknr);
    if (d && d->bh == bh)
        d->disk_crc = written_crc;
    xa_unlock(xa);
}

/* Up to 16 listed blocks in [*pos, last], each with a reference; *pos
 * moves past the last one taken. */
static unsigned int cetrafs_deferred_grab(struct xarray *xa, unsigned long *pos, unsigned long last,
                                          struct buffer_head **out)
{
    struct cetrafs_deferred *d;
    unsigned long idx;
    unsigned int n = 0;

    xa_lock(xa);
    xa_for_each_range(xa, idx, d, *pos, last) {
        get_bh(d->bh);
        out[n++] = d->bh;
        *pos = idx + 1;
        if (n == 16)
            break;
    }
    xa_unlock(xa);
    return n;
}

/* Unlist every listed block in [first, last]; returns how many. */
static unsigned long cetrafs_deferred_unlist_range(struct super_block *sb, unsigned long first, unsigned long last,
                                                   bool drop)
{
    struct xarray *xa = cetrafs_sb_deferred(sb);
    struct buffer_head *bhs[16];
    unsigned long pos = first, total = 0;
    unsigned int n, i;

    if (!xa || xa_empty(xa))
        return 0;
    while (pos <= last && (n = cetrafs_deferred_grab(xa, &pos, last, bhs))) {
        for (i = 0; i < n; i++) {
            cetrafs_bh_deferred_unlist(sb, bhs[i], drop);
            brelse(bhs[i]);
        }
        total += n;
        if (!pos)
            break; /* wrapped past ULONG_MAX */
    }
    return total;
}

/*
 * Blocks [lba, lba + count) are being freed: a deferred copy of any of
 * them is an edit of a tree that no longer names it, and written later it
 * would land on the block's next owner. Dropped, image and all. Called by
 * __cetrafs_free_data_extent(), this node's free of a block, and by the
 * owner's apply of a peer's queued free (cetrafs_apply_pending_free()),
 * which clears the bits itself; the scrub asks
 * cetrafs_deferred_any_in_range() instead, and a trim release frees only
 * blocks it claimed free.
 */
void cetrafs_deferred_forget_range(struct super_block *sb, u64 lba, u32 count)
{
    if (count)
        cetrafs_deferred_unlist_range(sb, (unsigned long) lba, (unsigned long) (lba + count - 1), true);
}

/* Is any block of [lba, lba + count) held back right now? Asked by the
 * scrub's free in place of the drop above (alloc.c, audit BC-17). */
bool cetrafs_deferred_any_in_range(struct super_block *sb, u64 lba, u32 count)
{
    struct xarray *xa = cetrafs_sb_deferred(sb);
    unsigned long pos = (unsigned long) lba;
    bool any;

    if (!count || !xa || xa_empty(xa))
        return false;
    xa_lock(xa);
    any = xa_find(xa, &pos, (unsigned long) (lba + count - 1), XA_PRESENT) != NULL;
    xa_unlock(xa);
    return any;
}

/* Snapshot the entries on one list -- an inode's, or the orphans --
 * with a reference each. *out is kvmalloc'd; the caller brelse()s and
 * kvfree()s. */
static int cetrafs_deferred_collect(struct xarray *xa, struct list_head *head, struct buffer_head ***out,
                                    u32 **crcs, struct cetrafs_journal_owner **owners, unsigned int *n)
{
    struct cetrafs_deferred *d;
    unsigned int cnt = 0, i = 0;

    *out = NULL;
    *crcs = NULL;
    *owners = NULL;
    *n = 0;
    xa_lock(xa);
    list_for_each_entry(d, head, node)
        cnt++;
    xa_unlock(xa);
    if (!cnt)
        return 0;
    *out = kvmalloc_array(cnt, sizeof(**out), GFP_NOFS);
    *crcs = kvmalloc_array(cnt, sizeof(**crcs), GFP_NOFS);
    *owners = kvmalloc_array(cnt, sizeof(**owners), GFP_NOFS);
    if (!*out || !*crcs || !*owners) {
        kvfree(*out);
        kvfree(*crcs);
        kvfree(*owners);
        *out = NULL;
        *crcs = NULL;
        *owners = NULL;
        return -ENOMEM;
    }
    xa_lock(xa);
    list_for_each_entry(d, head, node) {
        if (i == cnt)
            break; /* listed since the count: the next boundary's */
        get_bh(d->bh);
        (*out)[i] = d->bh;
        (*crcs)[i] = d->disk_crc;
        (*owners)[i].ino = d->ino;
        (*owners)[i].generation = d->generation;
        i++;
    }
    xa_unlock(xa);
    *n = i;
    return 0;
}

/* Drop what cetrafs_deferred_collect() handed out: the references, then the arrays. */
static void cetrafs_deferred_collect_put(struct buffer_head **bhs, u32 *crcs, struct cetrafs_journal_owner *owners,
                                         unsigned int n)
{
    unsigned int i;

    for (i = 0; i < n; i++)
        brelse(bhs[i]);
    kvfree(bhs);
    kvfree(crcs);
    kvfree(owners);
}

/*
 * Keep an inode's held-back set small enough to be ONE journal batch,
 * which is what makes a boundary atomic (cetrafs_journal_write_deferred()):
 * at half the journal, write it now. Called by a tree mutator after
 * holding a block back, at a point where it has no other block mid-
 * update, under invalidate_lock. Writing everything held back so far
 * there is what the journal did before blocks were held back at all --
 * every edit written at this same call, in program order -- so the
 * state it makes durable is one that model already made durable. A
 * failed write is not the caller's to undo: the blocks stay held back
 * for the boundary, which reports it.
 */
atomic64_t cetrafs_deferred_cap_flushes = ATOMIC64_INIT(0);

/* TEST ONLY: the room check never refuses -- the old behaviour, the
 * control of tests/kernel/deferred_room.sh. */
static bool cetrafs_deferred_room_off;
cetrafs_test_param(deferred_room_off, cetrafs_deferred_room_off, bool, 0644);
MODULE_PARM_DESC(deferred_room_off, "TEST ONLY: never refuse a tree mutation for a held-back set at its cap");

atomic64_t cetrafs_deferred_room_refusals = ATOMIC64_INIT(0);
/* Set once any cap flush has failed: until then the room check has
 * nothing to look at, and it runs on the per-block allocation path
 * (docs/PERFORMANCE.md 1). Never cleared -- after a failure the check
 * costs what the cap check after each mutation already costs. */
static atomic_t cetrafs_deferred_cap_failed = ATOMIC_INIT(0);

/* Write the inode's held-back set if it reached half the journal. 0:
 * below the cap, or written; else the write's error, the set intact. */
static int __cetrafs_deferred_capped(struct inode *inode)
{
    struct xarray *xa = cetrafs_sb_deferred(inode->i_sb);
    unsigned int cap = cetrafs_journal_batch_capacity(inode->i_sb) / 2, cnt = 0;
    struct cetrafs_deferred *d;

    if (!xa || !cap || !S_ISREG(inode->i_mode))
        return 0;
    xa_lock(xa);
    list_for_each_entry(d, cetrafs_inode_deferred(inode), node)
        if (++cnt >= cap)
            break;
    xa_unlock(xa);
    if (cnt < cap)
        return 0;
    atomic64_inc(&cetrafs_deferred_cap_flushes);
    {
        int ret = cetrafs_deferred_flush_inode(inode, true);

        if (ret)
            atomic_set(&cetrafs_deferred_cap_failed, 1);
        return ret;
    }
}

void cetrafs_deferred_capped(struct inode *inode)
{
    if (__cetrafs_deferred_capped(inode))
        pr_warn_ratelimited("ino=%llu: held-back tree blocks reached half the journal and could not be written "
                            "yet -- the next change to the file's map retries, and fails if this still does\n",
                            (unsigned long long) inode->i_ino);
}

/*
 * Before a tree mutation edits anything: room for it in the held-back
 * set. A cap flush that failed (above) only warns -- the mutation it
 * ran after is done -- and the set stays at the cap. Each later
 * mutation would add its blocks on top, and once the set passed the
 * journal's size no boundary could ever write it: refused for good
 * (cetrafs_journal_write_deferred()), and unmount dropped it, losing
 * the extents those leaves mapped with the data on the device. So a
 * mutation that finds the set at the cap tries the write again first,
 * and if it still fails, fails itself -- the WRITE errors, not the
 * boundary. The set therefore never holds more than the cap plus one
 * mutation's blocks, which is the bound the cap already assumes.
 */
int cetrafs_deferred_room(struct inode *inode)
{
    int ret;

    if (likely(!atomic_read(&cetrafs_deferred_cap_failed)))
        return 0;
    ret = __cetrafs_deferred_capped(inode);

    if (!ret || READ_ONCE(cetrafs_deferred_room_off))
        return 0;
    atomic64_inc(&cetrafs_deferred_room_refusals);
    pr_warn_ratelimited("ino=%llu: held-back tree blocks are at half the journal and still cannot be written (%d) "
                        "-- refusing to change the file's map\n",
                        (unsigned long long) inode->i_ino, ret);
    return ret;
}

/* An inode leaves the cache with blocks still held back (a boundary that
 * failed): they move to the mount's orphan list, which sync_fs and
 * unmount write. */
void cetrafs_deferred_evict(struct inode *inode)
{
    struct xarray *xa = cetrafs_sb_deferred(inode->i_sb);
    struct list_head *orphans = cetrafs_sb_deferred_orphans(inode->i_sb);
    struct cetrafs_deferred *d;
    u64 n = 0;

    if (!xa || !orphans)
        return;
    xa_lock(xa);
    list_for_each_entry(d, cetrafs_inode_deferred(inode), node) {
        n++;
        d->orphan = true;
    }
    list_splice_tail_init(cetrafs_inode_deferred(inode), orphans);
    xa_unlock(xa);
    if (n)
        atomic64_add(n, &cetrafs_deferred_orphaned);
}

/* TEST ONLY: hold a batch between its target writes and the settle, so a
 * suite can edit a written block there (tests/kernel/deferred_settle_race.sh). */
static unsigned int cetrafs_deferred_settle_stall_ms;
cetrafs_test_param(deferred_settle_stall_ms, cetrafs_deferred_settle_stall_ms, uint, 0644);
MODULE_PARM_DESC(deferred_settle_stall_ms, "TEST ONLY: pause between a batch's target writes and its settle");

/* TEST ONLY: sync_fs/unmount flush every listed block as if its inode
 * were not in core -- with no lock against a writer of the file, the
 * condition deferred_settle_stall_ms exists to race. */
bool cetrafs_deferred_flush_no_inode;
cetrafs_test_param(deferred_flush_no_inode, cetrafs_deferred_flush_no_inode, bool, 0644);
MODULE_PARM_DESC(deferred_flush_no_inode, "TEST ONLY: flush held-back blocks without looking up their inode");

/* TEST ONLY: a held-back set is written without asking the device first,
 * as before audit 2026-11-15 BC-31 (ctest late-flush's control,
 * tests/kernel/late_flush_stale.sh). */
static bool cetrafs_late_flush_blind;
cetrafs_test_param(late_flush_blind, cetrafs_late_flush_blind, bool, 0644);
MODULE_PARM_DESC(late_flush_blind, "TEST ONLY: write held-back tree blocks without checking the device still holds what they replace");

atomic64_t cetrafs_deferred_stale_sets = ATOMIC64_INIT(0);
atomic64_t cetrafs_deferred_window_losses = ATOMIC64_INIT(0); /* F-71: a peer's write inside the window */

/*
 * One block as the DEVICE has it, past the buffer cache (which holds
 * this node's image): 0, or the read's error. One try, deliberately for
 * the two checks before a write -- a failed read writes nothing and the
 * set stays held for the next boundary, a failed refresh keeps the
 * snapshot the check then reads against -- and retried by the read-back
 * after the writes, whose failure is reported as a loss
 * (cetrafs_window_read_block()). A mismatch here is never a tear of our
 * own: a held-back block is not written by this node until its boundary
 * (N-255).
 */
static int cetrafs_bh_dev_read(struct buffer_head *bh, void *buf)
{
    return bdev_rw_virt(bh->b_bdev, bh->b_blocknr * (bh->b_size >> SECTOR_SHIFT), buf, CETRAFS_BLOCK_SIZE,
                        REQ_OP_READ);
}

/*
 * Up to CETRAFS_DEV_READS blocks of a set read from the device at once,
 * each into its own page with its own status, and waited for together:
 * the two checks of a boundary (cetrafs_deferred_set_current(), the
 * read-back of cetrafs_deferred_window_check()) read every held-back
 * block, and one read after another they were the largest part of a
 * converting fdatasync -- ~17 blocks each way, ~120 us apiece on an FC
 * array. Same reads, past the buffer cache like cetrafs_bh_dev_read();
 * each check still judges the blocks in their order.
 */
#define CETRAFS_DEV_READS 32

struct cetrafs_dev_reads;
struct cetrafs_dev_read_slot {
    struct cetrafs_dev_reads *r;
    int status;
};
struct cetrafs_dev_reads {
    atomic_t left;
    struct completion done;
    struct cetrafs_dev_read_slot slot[CETRAFS_DEV_READS];
    struct page *pg[CETRAFS_DEV_READS];
};

atomic64_t cetrafs_deferred_dev_read_batches = ATOMIC64_INIT(0);

/* TEST ONLY: the boundary's device reads go one at a time, as before
 * (the control of tests/kernel/deferred_read_batch.sh). */
static bool cetrafs_deferred_reads_serial;
cetrafs_test_param(deferred_reads_serial, cetrafs_deferred_reads_serial, bool, 0644);
MODULE_PARM_DESC(deferred_reads_serial, "TEST ONLY: a tree boundary reads its held-back blocks from the device one at a time");

/* TEST ONLY: the next device check before a boundary's writes finds held
 * block k-1 changed (k >= 1, one-shot), in either path: the batch must
 * name the block the one-at-a-time reads name
 * (tests/kernel/deferred_read_batch.sh). */
static unsigned int cetrafs_deferred_stale_at;
cetrafs_test_param(deferred_stale_at, cetrafs_deferred_stale_at, uint, 0644);
MODULE_PARM_DESC(deferred_stale_at, "TEST ONLY: the next boundary check finds its k-th held block changed (1-based, once)");

static bool cetrafs_deferred_stale_here(unsigned int i)
{
    unsigned int k = READ_ONCE(cetrafs_deferred_stale_at);

    return unlikely(k) && k == i + 1 && cmpxchg(&cetrafs_deferred_stale_at, k, 0) == k;
}

static struct cetrafs_dev_reads *cetrafs_dev_reads_alloc(unsigned int n)
{
    struct cetrafs_dev_reads *r;
    unsigned int i;

    if (READ_ONCE(cetrafs_deferred_reads_serial))
        return NULL; /* test-only; see the parameter */
    r = kzalloc(sizeof(*r), GFP_NOFS);
    if (!r)
        return NULL;
    for (i = 0; i < min_t(unsigned int, n, CETRAFS_DEV_READS); i++) {
        r->pg[i] = alloc_page(GFP_NOFS);
        if (!r->pg[i]) {
            while (i--)
                __free_page(r->pg[i]);
            kfree(r);
            return NULL;
        }
    }
    return r;
}

static void cetrafs_dev_reads_free(struct cetrafs_dev_reads *r)
{
    unsigned int i;

    if (!r)
        return;
    for (i = 0; i < CETRAFS_DEV_READS; i++)
        if (r->pg[i])
            __free_page(r->pg[i]);
    kfree(r);
}

static void cetrafs_dev_read_end(struct bio *bio)
{
    struct cetrafs_dev_read_slot *sl = bio->bi_private;
    struct cetrafs_dev_reads *r = sl->r;

    sl->status = blk_status_to_errno(bio->bi_status);
    bio_put(bio);
    if (atomic_dec_and_test(&r->left))
        complete(&r->done);
}

/* Read bhs[first .. first + cnt) (cnt <= CETRAFS_DEV_READS) into r->pg[0..]:
 * every read sent, then all waited for. A slot whose entry in 'want' is
 * false is not read (status -ENODATA). */
static void cetrafs_dev_reads_run(struct cetrafs_dev_reads *r, struct buffer_head **bhs, const bool *want,
                                  unsigned int first, unsigned int cnt)
{
    struct blk_plug plug;
    unsigned int i;

    atomic_set(&r->left, 1);
    init_completion(&r->done);
    blk_start_plug(&plug);
    for (i = 0; i < cnt; i++) {
        struct buffer_head *bh = bhs[first + i];
        struct bio *bio;

        r->slot[i].r = r;
        r->slot[i].status = -ENODATA;
        if (want && !want[first + i])
            continue;
        bio = bio_alloc(bh->b_bdev, 1, REQ_OP_READ | REQ_SYNC, GFP_NOFS);
        bio->bi_iter.bi_sector = bh->b_blocknr * (bh->b_size >> SECTOR_SHIFT);
        __bio_add_page(bio, r->pg[i], CETRAFS_BLOCK_SIZE, 0);
        bio->bi_private = &r->slot[i];
        bio->bi_end_io = cetrafs_dev_read_end;
        atomic_inc(&r->left);
        submit_bio(bio);
    }
    blk_finish_plug(&plug);
    if (!atomic_dec_and_test(&r->left))
        wait_for_completion_io(&r->done);
    atomic64_inc(&cetrafs_deferred_dev_read_batches);
}

/*
 * Does the device still hold, for every block of the set, the image it
 * was held back against (d->disk_crc)? A held-back block is written in
 * place, blind, and nothing about a boundary says the device is still
 * ours to write: a close that failed is finished later by the heartbeat,
 * a sync or the unmount, and under nofilelock no lock stood between
 * that failure and a peer opening the file, writing it and publishing
 * its own map over the same leaves (audit 2026-11-15 BC-31; CLAUDE.md
 * rule 9). Read from the device itself, not the cache, which holds
 * our image. A peer's write in flight reads as a change too: either way
 * the set is no longer the file's. One 4 KiB read per held-back block
 * per boundary, beside the batch's two cache flushes (three when it
 * spends its entries at once: cetrafs_journal_batch_chunk()).
 * 0: unchanged. -ESTALE: block *bad changed. Other: the read failed.
 */
static int cetrafs_deferred_set_current(struct buffer_head **bhs, const u32 *crcs, unsigned int n, unsigned int *bad)
{
    void *buf;
    unsigned int i;
    int ret = 0;

    /* In every mode. With the file lock on, "the lock is still ours"
     * should make this a no-op -- a failed close keeps it (B-7) -- but
     * that is an argument about every path that holds a block back, and
     * the read costs little beside the batch's flushes. */
    if (READ_ONCE(cetrafs_late_flush_blind))
        return 0; /* test-only; see the parameter */
    {
        struct cetrafs_dev_reads *r = cetrafs_dev_reads_alloc(n);
        unsigned int base, cnt;

        /* Read together, judged in order: the first block that fails
         * or differs decides, as one read after another did. */
        for (base = 0; r && base < n && !ret; base += cnt) {
            cnt = min_t(unsigned int, n - base, CETRAFS_DEV_READS);
            cetrafs_dev_reads_run(r, bhs, NULL, base, cnt);
            for (i = 0; i < cnt; i++) {
                if (r->slot[i].status) {
                    ret = -EIO;
                    break;
                }
                if (~crc32c(~0U, page_address(r->pg[i]), CETRAFS_BLOCK_SIZE) != crcs[base + i] ||
                    cetrafs_deferred_stale_here(base + i)) {
                    *bad = base + i;
                    ret = -ESTALE;
                    break;
                }
            }
        }
        if (r) {
            cetrafs_dev_reads_free(r);
            return ret;
        }
    }
    buf = kmalloc(CETRAFS_BLOCK_SIZE, GFP_NOFS);
    if (!buf)
        return -ENOMEM;
    for (i = 0; i < n; i++) {
        struct buffer_head *bh = bhs[i];

        if (cetrafs_bh_dev_read(bh, buf)) {
            ret = -EIO;
            break;
        }
        if (~crc32c(~0U, buf, CETRAFS_BLOCK_SIZE) != crcs[i] || cetrafs_deferred_stale_here(i)) {
            *bad = i;
            ret = -ESTALE;
            break;
        }
    }
    kfree(buf);
    return ret;
}

/* TEST ONLY: the late flush does not look for a peer's write inside its
 * own window, as before audit 2026-11-15 F-71 (the control of
 * tests/kernel/late_flush_window.sh). */
static bool cetrafs_late_flush_unverified;
cetrafs_test_param(late_flush_unverified, cetrafs_late_flush_unverified, bool, 0644);
MODULE_PARM_DESC(late_flush_unverified, "TEST ONLY: a late tree flush does not check its window for a peer's write");
/* TEST ONLY: a late flush waits this long between its device check and
 * its writes -- the window F-71 names. */
static unsigned int cetrafs_late_flush_window_ms;
cetrafs_test_param(late_flush_window_ms, cetrafs_late_flush_window_ms, uint, 0644);
MODULE_PARM_DESC(late_flush_window_ms, "TEST ONLY: a tree flush pauses this many ms between its check and its writes");

/* The record's file stamp, read from the device; 0 for a record of
 * another generation or one that cannot be read (never a valid stamp:
 * cetrafs_file_seq_new_as() never returns a zero value part). */
static u64 cetrafs_deferred_file_seq_gone(struct super_block *sb, const struct cetrafs_journal_owner *o, bool *gone)
{
    cetrafs_inode_t *raw = kmalloc(sizeof(*raw), GFP_NOFS);
    u64 seq = 0;

    if (gone)
        *gone = false;
    if (!raw)
        return 0;
    cetrafs_invalidate_raw_inode(sb, o->ino);
    if (!cetrafs_read_raw_inode(sb, o->ino, raw)) {
        if (cetrafs_le64(raw->generation) == o->generation)
            seq = cetrafs_le64(raw->file_seq);
        else if (gone)
            *gone = true; /* read, and another incarnation's */
    }
    kfree(raw);
    return seq;
}

static u64 cetrafs_deferred_file_seq(struct super_block *sb, const struct cetrafs_journal_owner *o)
{
    return cetrafs_deferred_file_seq_gone(sb, o, NULL);
}

/* The same read, for the journal's replay (journal.c). */
u64 cetrafs_deferred_record_seq(struct super_block *sb, const struct cetrafs_journal_owner *o)
{
    return cetrafs_deferred_file_seq(sb, o);
}

/*
 * The claim (audit 2026-11-15 F-71). A boundary writes held-back tree
 * blocks in place, and under nofilelock nothing keeps a peer from
 * writing the same leaves: a failed close finished later, a sync or an
 * unmount after the last close, an evicted inode's orphans -- or two
 * writers, which BASICS.md forbids and this must still not absorb. A
 * device check before the writes leaves the gap between it and the
 * writes, and every check after them leaves its own gap after it. What
 * closes it is an ORDER every boundary takes part in: each claims the
 * record's file_seq by CAS -- from the stamp it read, to a new one of
 * its own -- BEFORE its device check, and after its writes and their
 * read-back requires the stamp to still be exactly its claim. Of two
 * overlapping boundaries the CAS orders one first: the other either
 * fails its claim and judges again from the new stamp, or claims after
 * it -- and then either its device check runs after the first one's
 * writes (it sees them and drops its set), or the first one's final read
 * runs after the second claim and sees a stamp that is not its own (it
 * reports). Nothing overlapping passes silently.
 *
 * What it reports that may not be a loss: any other publish of the file
 * landing inside a boundary (record stamps move on every publish), and
 * a write-back of the same image. Only where a peer changes the file
 * while this node writes it -- the one-writer rule broken. Tree blocks
 * written outside a boundary are new blocks, reachable only by the
 * publish after them, or a journal replay of a dead node's, which
 * advances the stamp itself.
 *
 * Returns 0 (claimed; *before, *claimed set), -ESTALE (drop the set: a
 * block changed, or the record is another incarnation's) or an error
 * (keep it held; nothing written, the claim undone).
 */
#define CETRAFS_TREE_CLAIM_TRIES 4

/* TEST ONLY: a boundary writes without claiming the file's stamp first,
 * as before F-71's claim (tests/kernel/late_flush_stale.sh). */
static bool cetrafs_tree_flush_unclaimed;
cetrafs_test_param(tree_flush_unclaimed, cetrafs_tree_flush_unclaimed, bool, 0644);
MODULE_PARM_DESC(tree_flush_unclaimed, "TEST ONLY: a tree flush does not claim the file's stamp before its check");

/*
 * Orders, per file NUMBER, every tree boundary of this node (claim to
 * final read) and every other publish of the file's stamp it could see
 * inside its window: a set with its inode in core, an orphaned one whose
 * inode was evicted, the dead-file publish of forget_tree, the stat and
 * extent publishes. Keyed by number, not by in-core object, so an
 * orphan's boundary and a live one of the same file cannot overlap
 * (F-71). Hashed: two files sharing a lock only wait on each other; no
 * holder takes a second one. Not taken by the journal replay's stamp
 * advance, which runs inside evictions: it is an expect-CAS on the stamp
 * it judged, so a boundary's claim makes it wait, and its own advance
 * inside a boundary's window is that boundary's final read's finding.
 */
#define CETRAFS_TREE_CLAIM_LOCKS 64
static struct mutex cetrafs_tree_claim_locks[CETRAFS_TREE_CLAIM_LOCKS];

void cetrafs_deferred_module_init(void)
{
    unsigned int i;

    for (i = 0; i < CETRAFS_TREE_CLAIM_LOCKS; i++)
        mutex_init(&cetrafs_tree_claim_locks[i]);
}

void cetrafs_tree_claim_lock(u64 ino)
{
    mutex_lock(&cetrafs_tree_claim_locks[hash_64(ino, ilog2(CETRAFS_TREE_CLAIM_LOCKS))]);
}

void cetrafs_tree_claim_unlock(u64 ino)
{
    mutex_unlock(&cetrafs_tree_claim_locks[hash_64(ino, ilog2(CETRAFS_TREE_CLAIM_LOCKS))]);
}

static int cetrafs_deferred_claim(struct super_block *sb, struct inode *inode, struct buffer_head **bhs,
                                  const u32 *crcs, unsigned int n, const struct cetrafs_journal_owner *o,
                                  u64 *before, u64 *claimed, unsigned int *bad)
{
    unsigned int tries;
    bool gone;
    int ret;

    for (tries = 0;; tries++) {
        *before = cetrafs_deferred_file_seq_gone(sb, o, &gone);
        if (gone) {
            *bad = n; /* no block: the file itself */
            return -ESTALE; /* deleted, the number reused: no file of ours to write */
        }
        if (!*before)
            return -EIO; /* unreadable: kept for the next boundary */
        /* The claim is noted for this node's gates inside the swap,
         * before it can land (cetrafs_inode_seq_unwrap()). */
        ret = cetrafs_inode_file_seq_claim(sb, inode, o->ino, o->generation, *before, 0, claimed);
        if (ret != -EAGAIN)
            break;
        if (tries == CETRAFS_TREE_CLAIM_TRIES)
            return -EBUSY; /* a peer publishing on and on: two writers; the set stays held */
        msleep(1U << tries); /* a peer's publish in flight: let it land */
    }
    if (ret == -ESTALE) {
        *bad = n;
        return -ESTALE; /* the record turned into another incarnation's */
    }
    /* Failed, or an outcome not known: nothing is written. A claim that
     * did land anyway is not taken back -- a second swap could only
     * guess at what is there. It announces a change that never came:
     * peers refetch the map once, and this node's gates look through it
     * (noted in the swap). The set stays held for the next boundary. */
    if (ret)
        return ret;
    ret = cetrafs_deferred_set_current(bhs, crcs, n, bad);
    if (ret) {
        u64 back;

        /* Nothing will be written, so the claim announced no change: put
         * back what it replaced, unless a publish has moved it since. */
        if (cetrafs_inode_file_seq_claim(sb, NULL, o->ino, o->generation, *claimed, *before, &back))
            pr_info("ino=%llu: a tree flush could not take back its stamp claim -- peers refetch the file's "
                    "map\n",
                    (unsigned long long) o->ino);
    }
    return ret;
}

/* TEST ONLY: fail the window check's reads: 1 = the next block
 * read-back once, 2 = the next stamp read once, 4 = every one
 * (tests/kernel/window_check_read_retry.sh). */
static unsigned int cetrafs_window_read_fail;
cetrafs_test_param(window_read_fail, cetrafs_window_read_fail, uint, 0644);
MODULE_PARM_DESC(window_read_fail, "TEST ONLY: fail the tree flush's read-back (1 block once, 2 stamp once, 4 all)");
/* TEST ONLY: one failed read is a loss, as before audit 2026-11-22 N-7. */
static bool cetrafs_window_read_no_retry;
cetrafs_test_param(window_read_no_retry, cetrafs_window_read_no_retry, bool, 0644);
MODULE_PARM_DESC(window_read_no_retry, "TEST ONLY: a tree flush's failed read-back counts as a loss at once");

static bool cetrafs_window_read_injected(unsigned int bit, const char *what)
{
    unsigned int v = READ_ONCE(cetrafs_window_read_fail);

    if (!(v & (bit | 4)))
        return false;
    if (!(v & 4))
        (void) cmpxchg(&cetrafs_window_read_fail, v, v & ~bit);
    pr_info("window_read_fail: failed a %s read\n", what);
    return true;
}

#define CETRAFS_WINDOW_READ_TRIES CETRAFS_BLK_TAIL_READ_RETRIES

/* One written block read back: 0 matches, 1 does not (a loss), or the
 * read's error once every try failed. */
static int cetrafs_window_read_block(struct buffer_head *bh, void *buf, u32 wcrc)
{
    int attempt, ret = -EIO;

    for (attempt = 0; attempt < CETRAFS_WINDOW_READ_TRIES; attempt++) {
        if (cetrafs_window_read_injected(1, "block"))
            ret = -EIO;
        else
            ret = cetrafs_bh_dev_read(bh, buf);
        if (!ret)
            return ~crc32c(~0U, buf, CETRAFS_BLOCK_SIZE) != wcrc;
        if (READ_ONCE(cetrafs_window_read_no_retry))
            return ret;
        if (attempt + 1 < CETRAFS_WINDOW_READ_TRIES)
            cetrafs_tear_backoff(attempt);
    }
    return ret;
}

/* The record's stamp, read: 0 with *seq set (0 when the record is now
 * another incarnation's), or the read's error once every try failed. */
static int cetrafs_window_read_stamp(struct super_block *sb, const struct cetrafs_journal_owner *o, u64 *seq)
{
    cetrafs_inode_t *raw = kmalloc(sizeof(*raw), GFP_NOFS);
    int attempt, ret = -ENOMEM;

    for (attempt = 0; raw && attempt < CETRAFS_WINDOW_READ_TRIES; attempt++) {
        if (cetrafs_window_read_injected(2, "stamp")) {
            ret = -EIO;
        } else {
            cetrafs_invalidate_raw_inode(sb, o->ino);
            ret = cetrafs_read_raw_inode(sb, o->ino, raw);
        }
        if (!ret) {
            *seq = cetrafs_le64(raw->generation) == o->generation ? cetrafs_le64(raw->file_seq) : 0;
            break;
        }
        if (READ_ONCE(cetrafs_window_read_no_retry))
            break;
        if (attempt + 1 < CETRAFS_WINDOW_READ_TRIES)
            cetrafs_tear_backoff(attempt);
    }
    kfree(raw);
    return ret;
}

atomic64_t cetrafs_deferred_window_unverified = ATOMIC64_INIT(0);

/*
 * After the writes: each written block re-read (a peer wrote after us),
 * and the record's stamp, which must still be our claim (a peer claimed
 * or published inside our window: see cetrafs_deferred_claim()). A loss
 * cannot be undone here -- the peer took no lock to exclude -- so the
 * file is marked damaged rather than left silently wrong. Unclaimed
 * (the control only), the old test: any foreign stamp since seq_before.
 * A read that never succeeds is not a loss: it proves nothing either
 * way, so it is said and counted as UNVERIFIED (procfs
 * deferred_window_unverified, beside deferred_window_losses) and the
 * file is not marked -- "say so", never "assume", in both directions.
 */
static void cetrafs_deferred_window_check(struct super_block *sb, struct buffer_head **bhs, const bool *written,
                                          const u32 *wcrc, unsigned int n,
                                          const struct cetrafs_journal_owner *o, u64 seq_before, u64 claimed)
{
    u64 seq_after = 0;
    u32 me = 0;
    void *buf;
    unsigned int i;
    bool lost = false, judged = false;
    int unread = 0, r;

    if (READ_ONCE(cetrafs_late_flush_unverified) || cetrafs_sb_get_node_id(sb, &me))
        return;
    /*
     * A mismatch is a loss: a peer wrote inside the window. A read that
     * FAILED says nothing about one -- the device that has just taken
     * the writes refused a read -- and counted as a loss it marked a
     * healthy file damaged, every later write refused (N-7). Each read
     * is retried with the tear backoff; one that never succeeds leaves
     * the window unverified: said and counted, not called damage.
     */
    buf = kmalloc(CETRAFS_BLOCK_SIZE, GFP_NOFS);
    if (!buf)
        unread = -ENOMEM;
    {
        /* The first try of every block read together; a block whose
         * first try failed (or a test made fail) goes through the
         * one-block path and its retries, as before. Judged in order. */
        struct cetrafs_dev_reads *dr = buf ? cetrafs_dev_reads_alloc(n) : NULL;
        unsigned int base, cnt, k;

        for (base = 0; dr && base < n && !lost; base += cnt) {
            cnt = min_t(unsigned int, n - base, CETRAFS_DEV_READS);
            cetrafs_dev_reads_run(dr, bhs, written, base, cnt);
            for (k = 0; k < cnt && !lost; k++) {
                i = base + k;
                if (!written[i])
                    continue;
                if (cetrafs_window_read_injected(1, "block"))
                    r = READ_ONCE(cetrafs_window_read_no_retry) ? -EIO
                                                                : cetrafs_window_read_block(bhs[i], buf, wcrc[i]);
                else if (dr->slot[k].status)
                    r = cetrafs_window_read_block(bhs[i], buf, wcrc[i]);
                else
                    r = ~crc32c(~0U, page_address(dr->pg[k]), CETRAFS_BLOCK_SIZE) != wcrc[i];
                if (r > 0)
                    lost = true;
                else if (r < 0 && !unread)
                    unread = r;
            }
        }
        judged = dr != NULL;
        cetrafs_dev_reads_free(dr);
    }
    for (i = 0; buf && !judged && i < n && !lost; i++) {
        if (!written[i])
            continue;
        r = cetrafs_window_read_block(bhs[i], buf, wcrc[i]);
        if (r > 0)
            lost = true;
        else if (r < 0 && !unread)
            unread = r;
    }
    kfree(buf);
    if (!lost && (claimed || seq_before)) {
        r = cetrafs_window_read_stamp(sb, o, &seq_after);
        if (r) {
            if (!unread)
                unread = r;
        } else if (claimed) {
            lost = seq_after != claimed;
        } else {
            /* Unclaimed: an unknown "before" would make any peer's last
             * stamp read as new. */
            if (!seq_after || (seq_after != seq_before && CETRAFS_FILE_SEQ_NODE(seq_after) != (me & 0xFFFFu)))
                lost = true;
        }
    }
    if (!lost && unread && READ_ONCE(cetrafs_window_read_no_retry))
        lost = true; /* test-only: the old judgement */
    if (!lost && unread) {
        atomic64_inc(&cetrafs_deferred_window_unverified);
        pr_warn("ino=%llu: what a tree flush wrote could not be read back -- not verified that no other node "
                "wrote the file inside it (%d); not marked damaged\n",
                (unsigned long long) o->ino, unread);
        return;
    }
    if (!lost)
        return;
    atomic64_inc(&cetrafs_deferred_window_losses);
    pr_err("ino=%llu: another node wrote the file while this node's tree flush was landing -- a write may be lost; "
           "the file is marked damaged (fsck.cetra)\n",
           (unsigned long long) o->ino);
    cetrafs_sb_corrupt_owner(sb, o->ino, o->generation);
}

/*
 * -ESTALE: the set was dropped, not written -- one inode's whole set,
 * which is one map state and must not be half applied. Each block's
 * cached image goes with it, so this node reads what the peer wrote.
 * The caller with the inode drops its record shadow too
 * (cetrafs_lock_tree_superseded()).
 */
/*
 * A boundary under this node's exclusive file lock (default lock mode):
 * the claim, the device check before the writes and the read-back after
 * them all look for ANOTHER node writing the file -- BC-31 and F-71 exist
 * because nofilelock took the lock away (CLAUDE.md rule 9). With the lock
 * ours no other node can open the file, so all three are skipped: ~0.85 ms
 * of a converting fdatasync. Only for the caller that holds
 * invalidate_lock for the whole boundary (cetrafs_deferred_flush_inode()),
 * which a suspend cannot overlap, and only for that inode's own set; the
 * fence witness still runs before the writes (F-8), and every other
 * boundary -- a late close, an orphan, a heartbeat or sync flush -- keeps
 * the checks.
 */
atomic64_t cetrafs_deferred_exclusive_sets = ATOMIC64_INIT(0);

/* TEST ONLY: every boundary checks for a peer, the lock held or not
 * (the control of tests/kernel/deferred_exclusive.sh). */
static bool cetrafs_tree_flush_exclusive_off;
cetrafs_test_param(tree_flush_exclusive_off, cetrafs_tree_flush_exclusive_off, bool, 0644);
MODULE_PARM_DESC(tree_flush_exclusive_off, "TEST ONLY: a boundary under this node's exclusive file lock still checks for a peer");
/* TEST ONLY: decide "exclusive" by the nofilelock presence verdict, a
 * predicate that is not a lock (the negative control of
 * tests/kernel/deferred_exclusive.sh, rule 10). */
static bool cetrafs_tree_flush_exclusive_loose;
cetrafs_test_param(tree_flush_exclusive_loose, cetrafs_tree_flush_exclusive_loose, bool, 0644);
MODULE_PARM_DESC(tree_flush_exclusive_loose, "TEST ONLY: a boundary takes sole presence under nofilelock for the exclusive lock");

static bool cetrafs_deferred_set_exclusive(struct inode *inode, const struct cetrafs_journal_owner *o, bool locked)
{
    if (!locked || !inode || READ_ONCE(cetrafs_tree_flush_exclusive_off))
        return false;
    if (o->ino != inode->i_ino || o->generation != cetrafs_inode_get_generation(inode))
        return false;
    if (READ_ONCE(cetrafs_tree_flush_exclusive_loose))
        return cetrafs_lock_held_for_write_locally(inode); /* test-only; see the parameter */
    return cetrafs_lock_writer_exclusive(inode);
}

static int __cetrafs_deferred_write_set(struct super_block *sb, struct inode *inode, struct buffer_head **bhs,
                                        u32 *crcs, const struct cetrafs_journal_owner *owners, unsigned int n,
                                        bool no_inode, bool locked)
{
    bool *written;
    u32 *wcrc;
    unsigned int i, bad = 0;
    u64 seq_before = 0, claimed = 0;
    bool excl = !no_inode && cetrafs_deferred_set_exclusive(inode, &owners[0], locked);
    int ret;

    if (excl) {
        ret = 0; /* nothing to claim from, nobody to check for: see above */
        atomic64_inc(&cetrafs_deferred_exclusive_sets);
    } else if (!READ_ONCE(cetrafs_tree_flush_unclaimed) && !READ_ONCE(cetrafs_late_flush_blind)) {
        ret = cetrafs_deferred_claim(sb, inode, bhs, crcs, n, &owners[0], &seq_before, &claimed, &bad);
    } else {
        /* Before the check: a peer's publish after it is in the window. */
        seq_before = cetrafs_deferred_file_seq(sb, &owners[0]);
        ret = cetrafs_deferred_set_current(bhs, crcs, n, &bad);
    }
    if (ret == -ESTALE) {
        atomic64_inc(&cetrafs_deferred_stale_sets);
        if (bad >= n)
            pr_err("ino=%llu: the file was deleted and its number reused since this node held its tree "
                   "blocks back; its %u unwritten tree block(s) are dropped\n",
                   (unsigned long long) owners[0].ino, n);
        else
            pr_err("ino=%llu: tree block %llu changed on the device since this node held it back -- another "
                   "node wrote the file; its %u unwritten tree block(s) are dropped, not written over that\n",
                   (unsigned long long) owners[0].ino, (unsigned long long) bhs[bad]->b_blocknr, n);
        for (i = 0; i < n; i++)
            cetrafs_bh_deferred_unlist(sb, bhs[i], true);
        return ret;
    }
    if (ret)
        return ret; /* nothing written: the blocks stay held back */

    written = kvcalloc(n, sizeof(*written), GFP_NOFS);
    wcrc = kvcalloc(n, sizeof(*wcrc), GFP_NOFS);
    if (!written || !wcrc) {
        kvfree(written);
        kvfree(wcrc);
        return -ENOMEM;
    }
    if (unlikely(READ_ONCE(cetrafs_late_flush_window_ms))) {
        pr_info("deferred: ino=%llu: TEST pause of %ums between the check and the writes\n",
                (unsigned long long) owners[0].ino, cetrafs_late_flush_window_ms);
        msleep(cetrafs_test_take(cetrafs_late_flush_window_ms));
    }
    ret = cetrafs_journal_write_deferred(sb, bhs, owners, crcs, n, written, wcrc);
    if (unlikely(cetrafs_deferred_settle_stall_ms) && no_inode) {
        pr_info("deferred: TEST pause of %ums between the target writes and the settle (inode not in core)\n",
                cetrafs_deferred_settle_stall_ms);
        msleep(cetrafs_deferred_settle_stall_ms);
    }
    for (i = 0; i < n; i++)
        if (written[i])
            cetrafs_bh_deferred_settle(sb, bhs[i], wcrc[i]);
    if (!excl)
        cetrafs_deferred_window_check(sb, bhs, written, wcrc, n, &owners[0], seq_before, claimed);
    kvfree(written);
    kvfree(wcrc);
    return ret;
}

/* TEST ONLY: the next boundary of inode deferred_collect_stall_ino
 * pauses this long between collecting its set and taking the file's
 * claim -- where another boundary of this node can write the same
 * blocks (tests/kernel/deferred_boundary_race.sh). */
static unsigned int cetrafs_deferred_collect_stall_ms;
cetrafs_test_param(deferred_collect_stall_ms, cetrafs_deferred_collect_stall_ms, uint, 0644);
MODULE_PARM_DESC(deferred_collect_stall_ms, "TEST ONLY: one boundary pauses between collecting its set and its claim");
static unsigned long long cetrafs_deferred_collect_stall_ino;
cetrafs_test_param(deferred_collect_stall_ino, cetrafs_deferred_collect_stall_ino, ullong, 0644);
MODULE_PARM_DESC(deferred_collect_stall_ino, "TEST ONLY: the inode whose boundary deferred_collect_stall_ms pauses");

/* TEST ONLY: judge the set by the device images collected before the
 * claim, as before -- this node's own boundary in between reads as a
 * peer's write (the control of tests/kernel/deferred_boundary_race.sh). */
static bool cetrafs_deferred_snapshot_trusted;
cetrafs_test_param(deferred_snapshot_trusted, cetrafs_deferred_snapshot_trusted, bool, 0644);
MODULE_PARM_DESC(deferred_snapshot_trusted, "TEST ONLY: a boundary judges its set by images collected before its claim");

/*
 * The device image each block of the set should have NOW, under the
 * claim. The set was collected before the claim was taken, and another
 * boundary of this node -- sync_fs, a writeback tick, the file's own
 * fsync or close -- may have written and settled the same blocks in
 * between: its settle moved the listing's image (still edited since) or
 * unlisted the block (written as it is in core). Judged by the images
 * collected before, the device showed this node's own write, which read
 * as a peer's: the set was dropped and the record's shadow with it, and
 * the file's newest extents were lost with no other node in sight (a
 * one-node churn run).
 * A block no longer listed is not this boundary's to write -- another
 * boundary wrote it, or it was freed (its image in core is then not the
 * device's) -- and its submit sends nothing: it is judged against the
 * device's own image, which passes, as it did when still listed.
 */
static void cetrafs_deferred_refresh_set(struct super_block *sb, struct buffer_head **bhs, u32 *crcs, unsigned int n)
{
    struct xarray *xa = cetrafs_sb_deferred(sb);
    void *buf = NULL;
    unsigned int i;

    if (!xa || READ_ONCE(cetrafs_deferred_snapshot_trusted))
        return;
    for (i = 0; i < n; i++) {
        struct buffer_head *bh = bhs[i];

        if (cetrafs_bh_deferred_listed_crc(sb, bh, &crcs[i]))
            continue;
        if (!buf)
            buf = kmalloc(CETRAFS_BLOCK_SIZE, GFP_NOFS);
        /* Unreadable: the snapshot stays, and the claim's own read of
         * the same block says what the device does. */
        if (buf && !cetrafs_bh_dev_read(bh, buf))
            crcs[i] = ~crc32c(~0U, buf, CETRAFS_BLOCK_SIZE);
    }
    kfree(buf);
}

/* One boundary of this node's at a time per file, claim to final read:
 * a second one's claim inside the first's window would read as a
 * peer's (F-71). */
static int cetrafs_deferred_write_set(struct super_block *sb, struct inode *inode, struct buffer_head **bhs,
                                      u32 *crcs, const struct cetrafs_journal_owner *owners, unsigned int n,
                                      bool no_inode, bool locked)
{
    int ret;

    if (unlikely(READ_ONCE(cetrafs_deferred_collect_stall_ms)) &&
        owners[0].ino == READ_ONCE(cetrafs_deferred_collect_stall_ino))
        msleep(cetrafs_test_take(cetrafs_deferred_collect_stall_ms)); /* test-only, one-shot */
    cetrafs_tree_claim_lock(owners[0].ino);
    cetrafs_deferred_refresh_set(sb, bhs, crcs, n);
    ret = __cetrafs_deferred_write_set(sb, inode, bhs, crcs, owners, n, no_inode, locked);
    cetrafs_tree_claim_unlock(owners[0].ino);
    return ret;
}

/* TEST ONLY: an inode flush writes nothing and reports success, so its
 * close lets the inode go with blocks still held back and an eviction
 * orphans them (tests/kernel/deferred_orphan_adopted.sh). A failed close
 * does NOT pin its inode -- it queues only (ino, generation) -- so it can
 * be evicted before the heartbeat finishes the close; the retry writes
 * the orphans first (cetrafs_deferred_flush_orphans_of(), B-7). */
static bool cetrafs_tree_flush_skip_all;
cetrafs_test_param(tree_flush_skip_all, cetrafs_tree_flush_skip_all, bool, 0644);
MODULE_PARM_DESC(tree_flush_skip_all, "TEST ONLY: extent-tree block flushes of an inode write nothing");

/* TEST ONLY: the next inode flush fails as a device error would. */
static bool cetrafs_tree_flush_fail_once;
cetrafs_test_param(tree_flush_fail_once, cetrafs_tree_flush_fail_once, bool, 0644);
MODULE_PARM_DESC(tree_flush_fail_once, "TEST ONLY: the next extent-tree block flush fails with -EIO");

/* Does this inode have tree blocks held back right now? */
bool cetrafs_deferred_inode_pending(struct inode *inode)
{
    struct xarray *xa = cetrafs_sb_deferred(inode->i_sb);
    bool pending;

    if (!xa || xa_empty(xa))
        return false;
    xa_lock(xa);
    pending = !list_empty(cetrafs_inode_deferred(inode));
    xa_unlock(xa);
    return pending;
}

/*
 * The boundary: write every deferred tree block of this inode, through
 * the journal, in one batch. Nothing may modify them meanwhile: the
 * caller holds invalidate_lock (mapping_locked) or this takes it shared
 * -- every tree mutator holds it exclusively (CLAUDE.md rule 18), the
 * O_DIRECT completion's conversion included.
 */
int cetrafs_deferred_flush_inode(struct inode *inode, bool mapping_locked)
{
    struct super_block *sb = inode->i_sb;
    struct xarray *xa = cetrafs_sb_deferred(sb);
    struct buffer_head **bhs;
    struct cetrafs_journal_owner *owners;
    unsigned int n;
    u32 *crcs;
    int ret;

    if (cetrafs_tree_flush_fail_once) {
        cetrafs_tree_flush_fail_once = false;
        return -EIO; /* test-only, see the knob */
    }
    if (cetrafs_tree_flush_skip_all)
        return 0; /* test-only, see the knob */
    if (!xa || xa_empty(xa))
        return 0;
    if (!mapping_locked)
        filemap_invalidate_lock_shared(inode->i_mapping);
    ret = cetrafs_deferred_collect(xa, cetrafs_inode_deferred(inode), &bhs, &crcs, &owners, &n);
    if (!ret && n)
        ret = cetrafs_deferred_write_set(sb, inode, bhs, crcs, owners, n, false, /*locked=*/true);
    if (ret == -ESTALE)
        cetrafs_lock_tree_superseded(inode);
    if (!mapping_locked)
        filemap_invalidate_unlock_shared(inode->i_mapping);
    cetrafs_deferred_collect_put(bhs, crcs, owners, n);
    return ret;
}

/*
 * The orphans of several evicted inodes are written one INODE per batch:
 * a batch is atomic only up to the journal's size, and each inode's set
 * was kept under half of it while it was live (cetrafs_deferred_capped())
 * -- the orphans together are not.
 */
static int cetrafs_deferred_write_by_inode(struct super_block *sb, struct inode *in_core, struct buffer_head **bhs,
                                           u32 *crcs, struct cetrafs_journal_owner *owners, unsigned int n,
                                           bool no_inode)
{
    struct buffer_head **gb = kvmalloc_array(n, sizeof(*gb), GFP_NOFS);
    u32 *gc = kvmalloc_array(n, sizeof(*gc), GFP_NOFS);
    struct cetrafs_journal_owner *go = kvmalloc_array(n, sizeof(*go), GFP_NOFS);
    bool *done = kvcalloc(n, sizeof(*done), GFP_NOFS);
    unsigned int i, k, m;
    int r = 0, w;

    if (!gb || !gc || !go || !done) {
        r = -ENOMEM;
        goto out;
    }
    for (i = 0; i < n; i++) {
        if (done[i])
            continue;
        for (k = i, m = 0; k < n; k++) {
            if (done[k] || owners[k].ino != owners[i].ino || owners[k].generation != owners[i].generation)
                continue;
            gb[m] = bhs[k];
            gc[m] = crcs[k];
            go[m] = owners[k];
            done[k] = true;
            m++;
        }
        /* The caller's inode, if this set is its file's: its claim is
         * then noted for that inode's gates (F-71). */
        w = cetrafs_deferred_write_set(sb,
                                       in_core && go[0].ino == in_core->i_ino &&
                                               go[0].generation == cetrafs_inode_get_generation(in_core)
                                           ? in_core
                                           : NULL,
                                       gb, gc, go, m, no_inode, /*locked=*/false);
        /* -ESTALE: dropped, superseded by a peer -- nothing left to write
         * and no inode in core to tell; not a boundary that failed. */
        if (w && w != -ESTALE && !r)
            r = w;
    }
out:
    kvfree(gb);
    kvfree(gc);
    kvfree(go);
    kvfree(done);
    return r;
}

static int cetrafs_deferred_flush_list(struct super_block *sb, struct inode *in_core, struct list_head *head,
                                       bool no_inode)
{
    struct buffer_head **bhs;
    struct cetrafs_journal_owner *owners;
    unsigned int n;
    u32 *crcs;
    int r;

    r = cetrafs_deferred_collect(cetrafs_sb_deferred(sb), head, &bhs, &crcs, &owners, &n);
    if (!r && n)
        r = cetrafs_deferred_write_by_inode(sb, in_core, bhs, crcs, owners, n, no_inode);
    cetrafs_deferred_collect_put(bhs, crcs, owners, n);
    return r;
}

/* TEST ONLY: the close retry does not look at the orphans, as before
 * B-7 (tests/kernel/close_retry_orphans.sh). */
static bool cetrafs_retry_orphans_off;
cetrafs_test_param(retry_orphans_off, cetrafs_retry_orphans_off, bool, 0644);
MODULE_PARM_DESC(retry_orphans_off, "TEST ONLY: a close finished by the heartbeat ignores the inode's orphaned tree blocks");

/*
 * A close that failed is finished by the heartbeat on a fresh iget: if
 * the inode was evicted in between, its held-back tree blocks are on the
 * mount's orphan list and its own list is empty, so the retry's flush
 * wrote nothing, published the record and cleared the lock -- and the
 * orphan batch later wrote the old leaf over whatever a peer had made of
 * it since (audit 2026-11-14 B-7). They are written first. With the
 * lock on it is still ours, so they are still the file's latest state;
 * under nofilelock no lock says so, and the write checks the device
 * instead -- a set a peer has rewritten since is dropped, not written
 * (cetrafs_deferred_set_current(), BC-31). A failure keeps the close
 * unfinished.
 */
int cetrafs_deferred_flush_orphans_of(struct super_block *sb, struct inode *inode)
{
    u64 ino = inode->i_ino;
    struct xarray *xa = cetrafs_sb_deferred(sb);
    struct list_head *orphans = cetrafs_sb_deferred_orphans(sb);
    struct cetrafs_deferred *d;
    bool any = false;

    if (!xa || !orphans || READ_ONCE(cetrafs_retry_orphans_off))
        return 0;
    xa_lock(xa);
    list_for_each_entry(d, orphans, node) {
        if (d->ino == ino) {
            any = true;
            break;
        }
    }
    xa_unlock(xa);
    return any ? cetrafs_deferred_flush_list(sb, inode, orphans, true) : 0;
}

/*
 * sync_fs and unmount: every deferred block on the mount. The orphans of
 * evicted inodes first -- nothing in core can edit them but a reopen,
 * and a block edited after its write stays listed (the settle) -- then
 * each inode in core, under its own lock.
 */
static bool cetrafs_flush_all_skip_unhashed;
cetrafs_test_param(flush_all_skip_unhashed, cetrafs_flush_all_skip_unhashed, bool, 0644);
MODULE_PARM_DESC(flush_all_skip_unhashed, "TEST ONLY: sync skips a set whose inode is unhashed, as before audit BL-23");

#define CETRAFS_FLUSH_ALL_UNHASHED_WAIT_MS 100

/* TEST ONLY: the walk stops at a set it cannot reach or write, as before audit
 * 2026-11-15 F-73 (tests/kernel/sync_unreachable_set.sh). */
static bool cetrafs_flush_all_stop_at_failure;
cetrafs_test_param(flush_all_stop_at_failure, cetrafs_flush_all_stop_at_failure, bool, 0644);
MODULE_PARM_DESC(flush_all_stop_at_failure, "TEST ONLY: sync stops at a held set it cannot reach or write");

/* TEST ONLY, one-shot: the next sync first unhashes this inode, as the
 * refresh does to an object it finds deleted or reused -- the state the
 * walk below meets (tests/kernel/sync_unreachable_set.sh). */
static unsigned long long cetrafs_flush_all_unhash_ino;
cetrafs_test_param(flush_all_unhash_ino, cetrafs_flush_all_unhash_ino, ullong, 0644);
MODULE_PARM_DESC(flush_all_unhash_ino, "TEST ONLY: the next sync first unhashes this inode number");

/*
 * A listed set whose inode ilookup() does not give back. An eviction is
 * not that: ilookup() waits for an inode being freed, and the eviction
 * moves its set to the orphans before it ends. What is left is an
 * object UNHASHED while alive -- a peer deleted the file and reused the
 * number, and the refresh dropped the stale object from the hash
 * (inode.c, rule 2) while an fd still holds it: ilookup() then finds
 * nothing, or the new file under the same number with an empty list.
 * The walk skipped it, met the same entry on every round until its
 * bound ran out, and the sync returned success with that set -- and
 * every set after it -- still held (audit 2026-11-15 BL-23). Now the
 * sync fails: the set is the live object's to write, at its close or
 * once evicted, when it becomes an orphan. A short re-check first
 * covers an eviction that began just after the lookup.
 */
static int cetrafs_deferred_unreachable(struct xarray *xa, unsigned long idx, u64 ino, u64 generation)
{
    unsigned long until = jiffies + msecs_to_jiffies(CETRAFS_FLUSH_ALL_UNHASHED_WAIT_MS);
    struct cetrafs_deferred *d;
    bool still;

    for (;;) {
        xa_lock(xa);
        d = xa_load(xa, idx);
        still = d && d->ino == ino && d->generation == generation && !d->orphan;
        xa_unlock(xa);
        if (!still)
            return 0;
        if (time_after(jiffies, until)) {
            pr_warn("deferred: ino=%llu (generation %llx) holds tree blocks on an object no longer in the inode "
                    "cache -- deleted elsewhere while open here; this sync did not write them\n",
                    (unsigned long long) ino, (unsigned long long) generation);
            return -EBUSY;
        }
        msleep(1);
    }
}

/* An owner this walk has already failed to write: its other blocks are
 * passed over, not tried again (F-73). Grown as needed; the walk stops,
 * with its error, only if even that allocation fails. */
struct cetrafs_flush_skip {
    u64 *ent; /* ino, generation pairs */
    unsigned int n, cap;
};

static bool cetrafs_flush_skip_has(const struct cetrafs_flush_skip *sk, u64 ino, u64 gen)
{
    unsigned int k;

    for (k = 0; k < sk->n; k++)
        if (sk->ent[2 * k] == ino && sk->ent[2 * k + 1] == gen)
            return true;
    return false;
}

static bool cetrafs_flush_skip_add(struct cetrafs_flush_skip *sk, u64 ino, u64 gen)
{
    if (sk->n == sk->cap) {
        unsigned int cap = sk->cap ? sk->cap * 2 : 16;
        u64 *e = krealloc_array(sk->ent, (size_t) cap * 2, sizeof(*e), GFP_NOFS);

        if (!e)
            return false;
        sk->ent = e;
        sk->cap = cap;
    }
    sk->ent[2 * sk->n] = ino;
    sk->ent[2 * sk->n + 1] = gen;
    sk->n++;
    return true;
}

int cetrafs_deferred_flush_all(struct super_block *sb)
{
    struct xarray *xa = cetrafs_sb_deferred(sb);
    struct list_head *orphans = cetrafs_sb_deferred_orphans(sb);
    unsigned long rounds = 0, orphan_rounds = 0, limit = 0, idx, cursor = 0;
    struct cetrafs_flush_skip skip = {0};
    bool wrapped = false, orphans_done = false;
    struct cetrafs_deferred *d;
    int ret = 0;

    if (!xa || !orphans)
        return cetrafs_journal_drain_retiring(sb);
    if (unlikely(READ_ONCE(cetrafs_flush_all_unhash_ino))) {
        struct inode *u = ilookup(sb, cetrafs_test_take(cetrafs_flush_all_unhash_ino));

        if (u) {
            remove_inode_hash(u); /* test-only: see the parameter */
            iput(u);
        }
    }
    /* Bounded by what is listed now: a writer still deferring blocks
     * must not keep a sync going for ever. */
    xa_lock(xa);
    xa_for_each(xa, idx, d)
        limit++;
    xa_unlock(xa);
    /*
     * One failing or unreachable set must not keep back every set after
     * it: the walk goes on past it from a cursor and returns the error at
     * the end (audit 2026-11-15 F-73). Passing over an owner already met
     * costs no round, so the bound counts only writes; the cursor goes
     * forward, and back to the start once, for a set listed behind it
     * meanwhile.
     */
    while (!xa_empty(xa) && rounds <= limit) {
        unsigned long first = cursor;
        struct inode *inode;
        bool orphan, is_orphan = false;
        u64 ino = 0, gen = 0;
        int r;

        /* A stopped mount writes nothing more, whatever the last set did. */
        if (cetrafs_sb_is_fenced(sb)) {
            if (!ret)
                ret = -EIO;
            break;
        }
        xa_lock(xa);
        orphan = !orphans_done && !list_empty(orphans);
        if (!orphan) {
            d = xa_find(xa, &first, ULONG_MAX, XA_PRESENT);
            if (!d && cursor && !wrapped) {
                wrapped = true;
                first = cursor = 0;
                d = xa_find(xa, &first, ULONG_MAX, XA_PRESENT);
            }
            ino = d ? d->ino : 0;
            gen = d ? d->generation : 0;
            is_orphan = d && d->orphan;
        }
        xa_unlock(xa);
        if (orphan) {
            /* The whole orphan list goes in one batch, owner by owner
             * (cetrafs_deferred_write_by_inode()). A failure there, or
             * a list that never empties, ends the orphan rounds; the
             * walk goes on over the live sets. */
            r = cetrafs_deferred_flush_list(sb, NULL, orphans, true);
            if (r) {
                if (!ret || ret == -EBUSY)
                    ret = r;
                orphans_done = true;
            } else if (++orphan_rounds > limit) {
                orphans_done = true;
            }
            continue;
        }
        if (!d)
            break;
        /* An orphan entry is on the list (both change under the lock
         * read above): the orphan rounds' to write, or over and left. */
        if (is_orphan || cetrafs_flush_skip_has(&skip, ino, gen)) {
            cursor = first + 1; /* left listed; go on past it */
            cond_resched();
            continue;
        }
        rounds++;
        /* Not an orphan, so in core -- unless it was evicted since,
         * and then it is an orphan on the next round. */
        inode = ilookup(sb, ino);
        if (inode && cetrafs_inode_get_generation(inode) != gen) {
            iput(inode); /* the number's new file: not this set's owner */
            inode = NULL;
        }
        if (!inode) {
            if (READ_ONCE(cetrafs_flush_all_skip_unhashed))
                continue; /* test-only: the old skip; see the parameter */
            r = cetrafs_deferred_unreachable(xa, first, ino, gen);
            if (!r)
                continue; /* orphaned meanwhile: the next round writes it */
            /* Left listed for its owner's close or eviction. The error is
             * the sync's answer, at the end. */
            if (!ret)
                ret = r;
            if (READ_ONCE(cetrafs_flush_all_stop_at_failure) || !cetrafs_flush_skip_add(&skip, ino, gen))
                break;
            cursor = first + 1;
            continue;
        }
        if (cetrafs_deferred_flush_no_inode)
            r = cetrafs_deferred_flush_list(sb, NULL, cetrafs_inode_deferred(inode), true); /* test-only */
        else
            r = cetrafs_deferred_flush_inode(inode, false);
        iput(inode);
        if (r == -ESTALE)
            r = 0; /* dropped: a peer's newer map, nothing of ours left to write */
        if (r) {
            /* Left listed: the next sync, or unmount, retries. */
            if (!ret || ret == -EBUSY)
                ret = r;
            if (READ_ONCE(cetrafs_flush_all_stop_at_failure) || !cetrafs_flush_skip_add(&skip, ino, gen))
                break;
            cursor = first + 1;
        }
    }
    kfree(skip.ent);
    /* Orphan rounds that ended with sets still on the list wrote none of
     * them: not a success. */
    if (!ret && orphans_done) {
        bool left;

        xa_lock(xa);
        left = !list_empty(orphans);
        xa_unlock(xa);
        if (left) {
            pr_warn("deferred: orphaned tree blocks stayed listed through this sync -- not written\n");
            ret = -EIO;
        }
    }
    /* The last batch's entries, live until a flush after their targets:
     * this point is where they are spent (journal.c). */
    {
        int dr = cetrafs_journal_drain_retiring(sb);

        if (ret && dr)
            pr_warn_ratelimited("deferred: the journal drain after a failed sync failed too (%d)\n", dr);
        return ret ? ret : dr;
    }
}

/*
 * A stopped mount writes nothing (docs/internal/ERRORS.md): its deferred
 * blocks are dropped, as its dirty ones are, and unmount releases what is
 * left the same way. Returns how many.
 */
unsigned long cetrafs_deferred_drop_all(struct super_block *sb)
{
    return cetrafs_deferred_unlist_range(sb, 0, ULONG_MAX, true);
}
