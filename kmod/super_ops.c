// SPDX-License-Identifier: GPL-2.0-or-later
#define pr_fmt(fmt) "cetrafs: " fmt

#include <linux/blkdev.h>
#include <linux/buffer_head.h>
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/seq_file.h>
#include <linux/statfs.h>
#include <linux/unaligned.h>

#include <linux/delay.h>

#include "kmod.h"

/*
 * Test-only: widen the gap between evict's verdict (fresh record, same
 * generation, nlink still zero) and the claim on the record that acts on
 * it (cetrafs_free_inode_begin()); the stall sits before that claim.
 * Production keeps that gap as narrow as it can; the point of the guard
 * is that "narrow" is not "closed", which is only demonstrable if
 * something can be driven into it.
 */
static unsigned int cetrafs_evict_stall_before_free_ms;
cetrafs_test_param(evict_stall_before_free_ms, cetrafs_evict_stall_before_free_ms, uint, 0644);
MODULE_PARM_DESC(evict_stall_before_free_ms, "TEST ONLY: pause between evict's verdict and its free");
/* TEST ONLY: hold an evict between owning the free and its first block
 * free -- the window a fragmented file's thousands of frees open in
 * production (tests/kernel/scrub_vs_evict_free.sh). */
static unsigned int cetrafs_evict_free_stall_ms;
cetrafs_test_param(evict_free_stall_ms, cetrafs_evict_free_stall_ms, uint, 0644);
MODULE_PARM_DESC(evict_free_stall_ms, "TEST ONLY: pause between evict owning the free and freeing the blocks");

/* TEST ONLY: the next N evictions find their "is another node using it?"
 * check failing, as a failed forced-fresh read would
 * (tests/kernel/evict_check_fails_closed.sh). */
static unsigned int cetrafs_evict_check_fail;
cetrafs_test_param(evict_check_fail, cetrafs_evict_check_fail, uint, 0644);
MODULE_PARM_DESC(evict_check_fail, "TEST ONLY: fail the next N evictions' foreign-user check");

/* TEST ONLY, one-shot: sync_fs dirties this block after its flushes,
 * then stops the mount -- a lease that ran out during them (B-30). */
static unsigned long long cetrafs_sync_test_dirty_lba;
cetrafs_test_param(sync_test_dirty_lba, cetrafs_sync_test_dirty_lba, ullong, 0644);
MODULE_PARM_DESC(sync_test_dirty_lba, "TEST ONLY, one-shot: sync_fs dirties this block after its flushes, then stops the mount");

static void cetrafs_put_super(struct super_block *sb)
{
    /* Asked before sb_info goes: a stopped mount writes nothing, not
     * even what is still dirty in the block device's cache
     * (cetrafs_free_sb_info(); audit 2026-11-06 M1). */
    bool stopped = cetrafs_sb_is_fenced(sb);

    fs_debug(info, "cetrafs_put_super");
    /* cetrafs_free_sb_info() stops defrag, the scrub and the heartbeat
     * tick synchronously before its final flush and the teardown of what
     * they use -- and all of it runs *before* sync/invalidate below, so
     * no tick can race with tearing down the backing device. */
    /* ...or stopped during it: a lease that ran out in its flushes
     * leaves dirt the sync below would write (B-30). */
    if (cetrafs_free_sb_info(sb) && !READ_ONCE(cetrafs_sync_regate_off))
        stopped = true;
    /* Flush and invalidate backing device -- or, stopped, drop what is
     * dirty: invalidate_bdev() keeps dirty pages, and writeback would
     * write them after the unmount. */
    if (sb->s_bdev) {
        if (stopped)
            cetrafs_drop_dirty_metadata(sb);
        else
            sync_blockdev(sb->s_bdev);
        invalidate_bdev(sb->s_bdev);
    }
}

/* TEST ONLY: the next writeback publish fails
 * (tests/kernel/sync_reports_failed_publish.sh). */
static bool cetrafs_write_inode_fail_once;
cetrafs_test_param(write_inode_fail_once, cetrafs_write_inode_fail_once, bool, 0644);
MODULE_PARM_DESC(write_inode_fail_once, "TEST ONLY: the next writeback record publish fails with -EIO");

static int cetrafs_write_inode(struct inode *inode, struct writeback_control *wbc)
{
    int ret;

    /*
     * A DIRECTORY's record is never writeback's to publish. Every
     * mutation of it -- mkdir, add/remove entry, growth, rename,
     * setattr -- persists the record synchronously (direct sync write
     * or the namespace lock's CAS), so the only dirt writeback can
     * hold for a directory is a stat echo of changes already on the
     * device, read-merged-written here with NO namespace lock.
     *
     * That blind merge can land AFTER a peer's update and re-publish
     * the old record. Caught frozen on a 3-node nofilelock run
     *: a directory rmdir'd by one node sat on disk with
     * nlink=2 again and its old dirent_seq restored -- which then
     * SELF-SATISFIED the holder's dirent freshness gate, pinning a
     * stale view where the same name resolved to two different inodes
     * on two nodes. Rule 4: a writer reachable with no lock drops its
     * dirt rather than clobbering. (setattr is not this path -- it
     * calls cetrafs_write_vfs_inode() directly, under the namespace
     * cluster.)
     */
    if (S_ISDIR(inode->i_mode))
        return 0;

    fs_debug(info, "cetrafs_write_inode ino=%llu", (unsigned long long) inode->i_ino);

    if (READ_ONCE(cetrafs_write_inode_fail_once) && cetrafs_test_take(cetrafs_write_inode_fail_once))
        ret = -EIO; /* TEST ONLY: see the parameter */
    else
        ret = cetrafs_write_vfs_inode(inode);
    /*
     * A failed publish used to be dropped here: the VFS had already
     * cleared the inode's dirt, nothing re-dirtied it, and sync_fs walks
     * only inodes with pending blocks -- so syncfs(2) reported success
     * with the record unpublished (audit 2026-11-06 L16). Re-dirty it,
     * and mark it for sync_fs, which retries and reports. -ESTALE is a
     * dead object for a reused number: nothing of ours to publish.
     */
    if (ret && ret != -ESTALE && !cetrafs_sb_is_fenced(inode->i_sb)) {
        fs_debug(info, "cetrafs_write_inode ino=%llu failed: %d", (unsigned long long) inode->i_ino, ret);
        cetrafs_inode_set_wb_failed(inode, true);
        mark_inode_dirty_sync(inode);
    } else if (!ret) {
        cetrafs_inode_set_wb_failed(inode, false);
    }

    return ret;
}

/*
 * sync(2) / syncfs(2) / fsfreeze.
 *
 * This was a stub whose comment -- "nothing persistent yet" -- stopped
 * being true a long time ago. Free-space accounting is ACCRUED in
 * memory (alloc.c's per-BG dirty set, zonegroup.c's per-ZG delta) and
 * applied by cetrafs_flush_dirty_free_counts(): at the durability
 * boundaries (a file-lock close, a namespace lock release, evict_inode,
 * unmount), by a Block Group or Zone Group release, by a pending-free
 * drain that applied something, and by the heartbeat's surplus pass on
 * a tick where this node owns more than one Zone Group and no group
 * release was deferred (cetrafs_zg_release_surplus()). A file that is
 * simply held open and written on a node owning one Zone Group hits
 * none of them, so its allocations sat in memory with nothing an
 * administrator could do to force them out.
 *
 * Unmount was unaffected (generic_shutdown_super() syncs and then calls
 * ->put_super, which flushes). What was affected is sync(2)/syncfs(2):
 * an administrator flushing before a SAN snapshot got free-space
 * counters that did not match the bitmaps they summarise.
 *
 * fsfreeze is NOT supported: there is no .freeze_fs, so FIFREEZE fails
 * with EOPNOTSUPP. Supporting it needs every writer the VFS does not
 * gate held off while frozen -- the defrag pass, the scrub, pending-free
 * apply, and the lock and presence swaps that open and close make --
 * and is an open item, not something this function provides.
 */
/*
 * sync(2) promises the data, and a buffered write's blocks read as zeros
 * until something marks them written (file.c, enum cetrafs_gb_mode) --
 * fsync and close do, sync must too. Their data is already on the device
 * when ->sync_fs(wait) runs; each such inode gets fsync's metadata half.
 * The walk is drop_pagecache_sb()'s: pin, drop the list lock, work.
 */
static int cetrafs_sync_fs_pending(struct super_block *sb)
{
    struct inode *inode, *toput = NULL;
    int ret = 0, r;

    spin_lock(&sb->s_inode_list_lock);
    list_for_each_entry(inode, &sb->s_inodes, i_sb_list) {
        spin_lock(&inode->i_lock);
        if ((inode_state_read(inode) & (I_FREEING | I_WILL_FREE | I_NEW)) || !S_ISREG(inode->i_mode) ||
            (!cetrafs_pending_any(inode) && !cetrafs_inode_wb_failed(inode))) {
            spin_unlock(&inode->i_lock);
            continue;
        }
        __iget(inode);
        spin_unlock(&inode->i_lock);
        spin_unlock(&sb->s_inode_list_lock);

        iput(toput);
        r = cetrafs_pending_any(inode) ? cetrafs_inode_sync_pending(inode) : 0;
        /* A record whose writeback publish failed: retried here, and a
         * second failure is this sync's error, not a silent success. */
        if (!r && cetrafs_inode_wb_failed(inode)) {
            r = cetrafs_write_vfs_inode(inode);
            if (!r || r == -ESTALE) {
                cetrafs_inode_set_wb_failed(inode, false);
                r = 0;
            }
        }
        if (r && !ret)
            ret = r;
        toput = inode;

        cond_resched();
        spin_lock(&sb->s_inode_list_lock);
    }
    spin_unlock(&sb->s_inode_list_lock);
    iput(toput);
    return ret;
}

static int cetrafs_sync_fs(struct super_block *sb, int wait)
{
    fs_debug(info, "cetrafs_sync_fs wait=%d", wait);
    /* A stopped mount writes nothing, and sync_filesystem() -- at unmount
     * above all -- calls sync_blockdev() right after this, which would
     * write whatever metadata an operation already past its gate dirtied
     * after the stop's own sweep. Sweep again, here, where it is the last
     * thing before that write. */
    if (cetrafs_sb_is_fenced(sb)) {
        if (sb->s_bdev) {
            cetrafs_drop_dirty_metadata(sb);
            cetrafs_deferred_drop_all(sb);
            cetrafs_held_drop_all(sb);
        }
        return -EIO;
    }
    /* Allocation bits before the counters: the counters are a cache and
     * a stale one is a lying df, while an un-durable allocation bit is
     * a block two files can end up sharing. */
    {
        int pret = wait ? cetrafs_sync_fs_pending(sb) : 0;
        int bret = cetrafs_alloc_flush_bitmaps(sb);
        /* and the held frees no group mark names (ioutil.c, A-15) */
        int hret = cetrafs_held_flush(sb);
        int cret = cetrafs_flush_dirty_free_counts(sb);
        /* Extent-tree blocks held back from writeback (leafdefer.c):
         * sync_blockdev() below no longer sees them, so they go here,
         * through the journal. */
        int dret = wait ? cetrafs_deferred_flush_all(sb) : 0;
        int ret = pret ? pret : bret ? bret : hret ? hret : cret ? cret : dret;

        /* sync(2), syncfs(2) and unmount promise the data is durable,
         * and a shared LUN's write cache may well be volatile: a
         * write that completed is not one that survives power loss. The
         * VFS writes the block device out only AFTER this call, so do it
         * here, then flush the cache. fsync already did this per file;
         * nothing did it for the filesystem. On a device without a
         * volatile cache the block layer makes the flush a no-op. */
        /* TEST ONLY: a metadata buffer left dirty by an operation that
         * was past its gate when the stop came -- the dirt the re-gate
         * below keeps off the device (tests/kernel/sync_stopped_midflush.sh). */
        if (unlikely(READ_ONCE(cetrafs_sync_test_dirty_lba)) && wait) {
            struct buffer_head *tbh = cetrafs_bread_retry(sb, cetrafs_test_take(cetrafs_sync_test_dirty_lba));

            if (tbh) {
                cetrafs_bh_begin_update(tbh);
                memset(tbh->b_data, 0xd7, 64);
                /* Dirty for writeback, the point of the knob: an
                 * update ends held since d6c0a5d, which nothing but a
                 * gated cetrafs write puts on the device. */
                cetrafs_bh_end_update_dirty(tbh);
                brelse(tbh);
            }
            /* ...and the lease runs out now, after the flushes */
            cetrafs_sb_stop(sb, CETRAFS_STOP_MANUAL, "TEST: stopped after sync_fs's flushes");
        }
        /* Stopped during the flushes above (a lease that ran out in a
         * slow write): what they were refused is still dirty, and both
         * this sync and the VFS's right after it would write it (B-30).
         * Dropped instead, as the stopped branch at the top drops. */
        if (cetrafs_sb_is_fenced(sb) && !READ_ONCE(cetrafs_sync_regate_off)) {
            if (sb->s_bdev) {
                cetrafs_drop_dirty_metadata(sb);
                cetrafs_deferred_drop_all(sb);
                cetrafs_held_drop_all(sb);
            }
            return -EIO;
        }
        if (wait && sb->s_bdev) {
            int sret = sync_blockdev(sb->s_bdev);
            int fret = cetrafs_issue_flush(sb, CETRAFS_FL_SYNC_FS);

            if (!ret)
                ret = sret ? sret : fret;
        }
        return ret;
    }
}

/*
 * statfs: free_blocks from the Zone Group aggregates plus this node's
 * accrued delta (below) -- no longer a sweep of every Block Group
 * descriptor; free_inodes from the in-memory cache in cetrafs_sb_info.
 *
 * Found via real two-node testing: a cached record is only ever kept in
 * sync by this node's own writes, so a node reading a peer's kept
 * reporting the same free count forever, never reflecting the peer's
 * writes. The records are read from a batch made at most once a second
 * (cetrafs_sb_statfs_fill_begin()), not from a cache nothing
 * invalidates.
 */
static int cetrafs_statfs(struct dentry *dentry, struct kstatfs *stat)
{
    struct super_block *sb = dentry->d_sb;
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    u64 total_blocks = 0, free_blocks = 0, avail_blocks = 0, free_inodes;
    u32 zg_count, zg_id, *gens, me;
    bool prefetched;
    int ret;

    fs_debug(info, "cetrafs_statfs");

    if (!raw_sb)
        return -EINVAL;
    /* A stopped mount refuses every access, df included: its counts are
     * the frozen view of a node a peer may already have taken over
     * (audit 2026-11-06 L17). */
    ret = cetrafs_read_gate(sb);
    if (ret)
        return ret;

    /*
     * Free space comes from the ZONE GROUP aggregates, not a sweep of
     * every Block Group descriptor.
     *
     * Sweeping reads all block_group_count descriptors and forces every
     * one this node does not own back from the device, since a peer's
     * writes are invisible in our cache. On a volume with 2047 BGs of
     * which this node owns 127, that is ~1920 synchronous 4 KiB reads
     * per statfs -- and pvestatd polls statfs every ~10 s, harder during
     * a clone.
     *
     * The ZG record's free_data_blocks is the sum over its member BGs,
     * not a second drifting number: alloc.c rolls the SAME delta into
     * both, both are applied by CAS at the same durability boundaries,
     * both are reconciled from the bitmaps on ownership transfer, and
     * fsck cross-checks ZG == sum of its BGs. Same answer, 16 ZG records
     * instead of 2047 descriptors.
     *
     * Our own accrued-but-unapplied delta is folded in, or the owner's
     * writes would not move its own df until the next boundary.
     */
    zg_count = le32_to_cpu(raw_sb->zone_group_count);
    if (cetrafs_sb_get_node_id(sb, &me))
        me = CETRAFS_NODE_ID_NONE;
    /* One batch for every record, then each read from it: one round
     * trip per record made df cost the Zone Group count (P13). */
    /* Each record's flight generation is taken BEFORE the batch reads
     * it, as the per-record loop takes it before its read: a flight
     * ending between the read and a later sample would read as settled
     * with the delta in neither place (class 52). */
    /* And the batch at most once a second, whoever asks: in between,
     * each record is read from the cache the last batch filled
     * (cetrafs_sb_statfs_fill_begin(), audit M-32). */
    gens = kmalloc_array(zg_count, sizeof(*gens), GFP_NOFS);
    if (gens) {
        for (zg_id = 0; zg_id < zg_count; zg_id++)
            gens[zg_id] = cetrafs_sb_zg_flight_gen(sb, zg_id);
        if (cetrafs_sb_statfs_fill_begin(sb)) {
            prefetched = cetrafs_zg_prefetch_all(sb);
            cetrafs_sb_statfs_fill_end(sb, prefetched);
        } else {
            prefetched = true; /* the cache a batch filled under a second ago */
        }
    } else {
        prefetched = false;
    }
    for (zg_id = 0; zg_id < zg_count; zg_id++) {
        struct cetrafs_zg_info zi;
        s64 zfree;
        bool first = prefetched;

        /* A delta on its way to the record is counted from the flush
         * in flight, not lost from both (cetrafs_sb_info.zg_flight_gen). */
        for (;;) {
            u32 gen = first ? gens[zg_id] : cetrafs_sb_zg_flight_gen(sb, zg_id);

            ret = first ? cetrafs_zg_get_info_prefetched(sb, zg_id, &zi) : cetrafs_zg_get_info(sb, zg_id, &zi);
            first = false;
            if (ret == -EUCLEAN && !READ_ONCE(cetrafs_zg_unreadable_fatal))
                break; /* a damaged record: a group nobody can claim counts no free space (B-14) */
            if (ret) {
                kfree(gens);
                return ret;
            }
            if (cetrafs_sb_zg_free_settle(sb, zg_id, gen, (s64) zi.free_data_blocks, &zfree))
                break;
            cond_resched();
        }
        if (ret == -EUCLEAN) {
            ret = 0;
            continue;
        }
        /* Bounded like the pool below: 255 records of a huge count wrap. */
        if (zfree > 0 && (u64) zfree > cetrafs_sb_total_data_blocks(sb))
            zfree = (s64) cetrafs_sb_total_data_blocks(sb);
        free_blocks += zfree > 0 ? (u64) zfree : 0;
        /* What this node can allocate: its own Zone Groups and the ones
         * nobody owns. A live peer's free space is never taken back, so
         * counting it in f_bavail told Proxmox placement and every
         * alert there was room this node would answer ENOSPC to (audit
         * 2026-11-14 A-13). It stays in f_bfree, the volume's figure. */
        if (zi.owner_node_id == me || zi.owner_node_id == CETRAFS_NODE_ID_NONE)
            avail_blocks += zfree > 0 ? (u64) zfree : 0;
        /* Capacity of unowned Block Groups sharded to this record: a
         * handed-back BG belongs to no ZG, so without this bucket df
         * would shrink by the group's full size at every surplus
         * release (the cross-node suite caught exactly that). Anyone
         * may claim it. */
        /* A record's count is a cache read off the device: a corrupt one
         * near 2^64 wrapped the sum to a small, plausible figure, past
         * the clamp below (audit N-183). Each term is bounded by the
         * volume, and the sum saturates. */
        {
            u64 pool = min_t(u64, zi.pool_free_blocks, cetrafs_sb_total_data_blocks(sb));

            free_blocks = free_blocks > U64_MAX - pool ? U64_MAX : free_blocks + pool;
            avail_blocks = avail_blocks > U64_MAX - pool ? U64_MAX : avail_blocks + pool;
        }
    }
    kfree(gens);

    /* Capacity is fixed at mkfs time, so it is computed once at mount
     * rather than re-derived from every descriptor on every call. */
    total_blocks = cetrafs_sb_total_data_blocks(sb);

    ret = cetrafs_sb_get_free_inodes(sb, &free_inodes);
    if (ret)
        return ret;
    /* Both are caches, and a cache can be wrong: an aggregate a crashed
     * owner left high, a node-local inode count driven below zero (a
     * signed counter, read back as u64 it was 2^64 - n). Never report
     * more free than exists (audit 2026-11-06 L17). */
    if (free_blocks > total_blocks)
        free_blocks = total_blocks;
    if (me == CETRAFS_NODE_ID_NONE || avail_blocks > free_blocks)
        avail_blocks = free_blocks;
    if ((s64) free_inodes < 0)
        free_inodes = 0;
    if (free_inodes > cetrafs_sb_inodes(sb))
        free_inodes = cetrafs_sb_inodes(sb);

    stat->f_type = CETRAFS_MAGIC;
    stat->f_bsize = sb->s_blocksize;
    stat->f_blocks = total_blocks;
    stat->f_bfree = free_blocks;
    stat->f_bavail = avail_blocks;
    stat->f_files = cetrafs_sb_inodes(sb);
    stat->f_ffree = free_inodes;
    stat->f_namelen = CETRAFS_FILENAME_MAX;
    /* f_fsid: the volume UUID's two halves folded, as ext4 does, so every
     * node reports one identity for one volume; the device number it was
     * built from differs per node (audit F-56). Left zero, every mount
     * looked like the same filesystem to anything that keys on it. An
     * all-zero UUID (a hostile image) keeps the device number, so two
     * such volumes on one host still differ. */
    {
        u64 lo = get_unaligned_le64(raw_sb->uuid), hi = get_unaligned_le64(raw_sb->uuid + 8);

        stat->f_fsid = (lo | hi) ? u64_to_fsid(lo ^ hi) : u64_to_fsid(huge_encode_dev(sb->s_bdev->bd_dev));
    }
    return 0;
}

/* TEST ONLY: evict inode N as if this node had seen it die. Nothing on a
 * read-only mount drops a count to 0 today (unlink and writeback are the
 * only paths, and neither runs there), so this stands in for the next
 * path that does (tests/kernel/ro_evict_frees_nothing.sh). */
static unsigned long long cetrafs_evict_drop_nlink_ino;
cetrafs_test_param(evict_drop_nlink_ino, cetrafs_evict_drop_nlink_ino, ullong, 0644);
MODULE_PARM_DESC(evict_drop_nlink_ino, "TEST ONLY: evict this inode number with its in-core link count dropped to 0");

/* Evicts that found the record changed between verdict and claim
 * (procfs evict_rereads_changed). */
atomic64_t cetrafs_evict_rereads_changed = ATOMIC64_INIT(0);

/* TEST ONLY: free what the pre-claim read named (the old behaviour;
 * tests/kernel/evict_claim_reread.sh's negative control). */
static bool cetrafs_evict_claim_no_reread;
cetrafs_test_param(evict_claim_no_reread, cetrafs_evict_claim_no_reread, bool, 0644);
MODULE_PARM_DESC(evict_claim_no_reread, "TEST ONLY: evict frees what its pre-claim read named");

/*
 * Under evict's claim, read the record once more and make 'raw' and 'ex'
 * what it names. Unchanged since the verdict (file_seq, xattr pointer
 * and stamp): nothing to do -- the shadow folded into 'raw' stays. A
 * file sector a peer published since: the extent list is fetched again
 * from this read, and the shadow's extents, published by nobody, leak to
 * the block scrub (the safe direction). Not dead or not ours any more,
 * or unreadable: an error, and the caller frees nothing.
 */
static int cetrafs_evict_reread_claimed(struct inode *inode, cetrafs_inode_t *raw, u64 verdict_file_seq,
                                        struct cetrafs_inode_extents *ex)
{
    struct super_block *sb = inode->i_sb;
    cetrafs_inode_t now;
    bool fd_moved;
    int ret;

    cetrafs_invalidate_raw_inode(sb, inode->i_ino);
    ret = cetrafs_read_raw_inode(sb, inode->i_ino, &now);
    if (ret) {
        pr_err("evict_inode: ino=%llu: the claimed record cannot be read (%d) -- freeing nothing\n",
               (unsigned long long) inode->i_ino, ret);
        return ret;
    }
    if (cetrafs_le64(now.generation) != cetrafs_inode_get_generation(inode) || cetrafs_le32(now.nlink) != 0) {
        pr_warn("evict_inode: ino=%llu is not the dead record it judged under its claim -- freeing nothing\n",
                (unsigned long long) inode->i_ino);
        return -ESTALE;
    }
    fd_moved = cetrafs_le64(now.file_seq) != verdict_file_seq;
    if (!fd_moved && now.xattr_block == raw->xattr_block && now.xattr_seq == raw->xattr_seq)
        return 0;
    pr_warn("evict_inode: ino=%llu was changed after the verdict (%s%s) -- freeing what the record names now\n",
            (unsigned long long) inode->i_ino, fd_moved ? "extents" : "",
            now.xattr_seq != raw->xattr_seq || now.xattr_block != raw->xattr_block ? (fd_moved ? ", xattr" : "xattr")
                                                                                     : "");
    atomic64_inc(&cetrafs_evict_rereads_changed);
    if (fd_moved) {
        struct cetrafs_inode_extents ex2;

        cetrafs_lock_expire_verdicts(inode);
        ret = cetrafs_inode_extents_get(inode, &now, &ex2);
        if (ret) {
            pr_err("evict_inode: ino=%llu: its new extent tree cannot be read (%d) -- freeing nothing\n",
                   (unsigned long long) inode->i_ino, ret);
            return ret;
        }
        cetrafs_inode_extents_put(ex);
        *ex = ex2;
        *raw = now;
    } else {
        raw->xattr_block = now.xattr_block;
        raw->xattr_seq = now.xattr_seq;
    }
    return 0;
}

/*
 * Freeing a deleted inode's blocks and bitmap bit the moment nlink hits
 * 0 is wrong whenever anything still holds the in-core VFS inode -- an
 * open fd on this node being the common case, and POSIX unlink-while-
 * open is meant to keep working until the last close. It also lets
 * cetrafs_alloc_inode() hand the same number to a new, differently
 * typed file while the old object is still in icache: cetrafs_iget()'s
 * cache-hit path refreshes stat fields but never i_op/i_fop/a_ops, so
 * the reused object keeps the old type's operations. Hold an fd on a
 * directory, rmdir it, then create a symlink landing on that number and
 * page_symlink() calls a NULL write_begin().
 *
 * So the free is deferred to eviction, as ext2 and friends do it. The
 * nlink-hits-0 sites in dir.c persist nlink=0 and let the VFS's default
 * drop_inode call this once the last reference goes -- immediately in
 * the common case, deferred when something still has it open. A number
 * can no longer be reused while a VFS object for it is alive, and the
 * same-node half of unlink-while-open works: a local reader keeps its
 * data until it closes.
 *
 * This also frees a lazily-allocated xattr block, which nothing freed on
 * final deletion before -- only xattr.c's "last xattr removed" path did
 * -- so deleting a file with user.* xattrs leaked its block.
 *
 * In a CLUSTER the deferral alone covers only this node's last local
 * reference. A peer's opens are asked about below, forced-fresh, at the
 * moment of the free: a peer's read presence (read_open_nodes) or file
 * lock refuses it (cetrafs_lock_foreign_user_exists()), and the number
 * and blocks stay allocated for the orphan scrub. What that does not
 * see is a user that leaves no mark -- under nofilelock a path-based
 * truncate or setxattr holds no open file (audit F-42).
 */
static void cetrafs_evict_inode(struct inode *inode)
{
    struct super_block *sb = inode->i_sb;

    truncate_inode_pages_final(&inode->i_data);
    /* The sorted extent map, if fiemap or a seek left one: vmalloc
     * memory, and ->free_inode runs in softirq. */
    cetrafs_inode_smap_drop(inode);
    cetrafs_inode_xmap_drop(inode); /* the read path's, likewise */
    cetrafs_inode_place_hints_drop(inode); /* offset placement's (place.c) */

    /* Last stop for a speculative allocation run. ->release() normally
     * returns it, but an inode can reach eviction without one (an
     * aborted open, a file unlinked while held) and the reserved blocks
     * are set in the bitmap yet referenced by no extent -- skipping this
     * leaks every one of them. Idempotent, so the common double call is
     * free. */
    cetrafs_inode_drop_reservation(inode);
    cetrafs_tree_resv_release(inode); /* the converts' kept tree reserve: nothing else holds the inode */

    /* Buffered blocks never marked written: every close and fsync tries,
     * so one left here is one those reported failing. The page cache is
     * gone, so nothing can say their data landed -- they stay unwritten,
     * reading as zeros (file.c, enum cetrafs_gb_mode). */
    if (cetrafs_pending_any(inode)) {
        if (inode->i_nlink)
            pr_warn_ratelimited("ino=%llu: evicted with buffered blocks never marked written -- they read as zeros\n",
                                (unsigned long long) inode->i_ino);
        cetrafs_pending_drop_all(inode);
    }

    if (READ_ONCE(cetrafs_evict_drop_nlink_ino) && cetrafs_evict_drop_nlink_ino == inode->i_ino) {
        WRITE_ONCE(cetrafs_evict_drop_nlink_ino, 0);
        clear_nlink(inode); /* TEST ONLY: see the parameter */
    }
    if (!inode->i_nlink) {
        cetrafs_inode_t raw;
        u64 verdict_file_seq;
        u32 my_node_id = CETRAFS_NODE_ID_NONE;
        bool check_failed = false; /* logged where it happened, not as a read failure */
        int ret;

        /* The read that decides which blocks to hand back must not come
         * from this node's cache. */
        cetrafs_invalidate_raw_inode(sb, inode->i_ino);
        ret = cetrafs_read_raw_inode(sb, inode->i_ino, &raw);
        verdict_file_seq = ret ? 0 : cetrafs_le64(raw.file_seq);
        /* v0x0005: the device's file sector can lag this node's own
         * hot-path shadow -- blocks allocated into shadow-only extents
         * would be missed by the frees below and leaked. Fold (claim)
         * the shadow; eviction is this record's end of the line. */
        if (!ret)
            cetrafs_inode_fd_fold(inode, &raw);

        /*
         * ...and neither must the read that decides WHETHER to hand
         * anything back. The test above is inode->i_nlink: this node's
         * cached count, which says only that WE dropped our last name.
         * A peer that linked or renamed a name onto this file since
         * raised nlink on the DEVICE, and nothing refreshes our copy.
         *
         * Staleness has a direction here (CLAUDE.md rule 6): an older
         * nlink reads as FEWER names, so the stale answer is always the
         * destructive one. Freeing then returns a number a peer still
         * names to the allocator, the next create takes it, and two
         * live objects share one inode -- a directory and a file at the
         * same number, which is how a name comes to resolve to
         * something that was never there.
         *
         * The fresh record is already in hand one line up; it simply
         * was not consulted for this. Generation is the companion
         * check: a mismatch means this number was recycled while we
         * held a dead in-core object, and freeing would hand away a
         * stranger's file.
         */
        if (!ret) {
            if (cetrafs_le64(raw.generation) != cetrafs_inode_get_generation(inode)) {
                pr_warn("evict_inode: ino=%llu is a DIFFERENT file now (generation disk=%llu core=%llu) -- freeing nothing\n",
                        (unsigned long long) inode->i_ino,
                        (unsigned long long) cetrafs_le64(raw.generation),
                        (unsigned long long) cetrafs_inode_get_generation(inode));
                ret = -ESTALE;
            } else if (cetrafs_le32(raw.nlink) != 0) {
                pr_warn("evict_inode: ino=%llu still has %u name(s) on disk -- a peer named it since we dropped ours; freeing nothing\n",
                        (unsigned long long) inode->i_ino, (unsigned int) cetrafs_le32(raw.nlink));
                ret = -EBUSY;
            } else if (cetrafs_sb_inode_damaged(inode)) {
                /* Freeing walks the extent tree that was found damaged:
                 * a bad address there frees someone else's blocks. Leave
                 * it all for fsck (docs/internal/ERRORS.md). */
                pr_err("evict_inode: ino=%llu has damaged metadata -- freeing nothing; fsck reclaims it\n",
                       (unsigned long long) inode->i_ino);
                ret = -EUCLEAN;
            } else if (sb_rdonly(sb)) {
                /* A read-only mount writes nothing: not this number's
                 * bit, not its blocks' bits, not a peer's pending-free
                 * queue. It used to free all three here when it was the
                 * last holder of a file a peer deleted -- including on
                 * a mount accepted read-only BECAUSE this build must not
                 * write the volume (unknown RO_COMPAT; audit 2026-11-06
                 * L15). A writer's orphan scrub reclaims the number, and
                 * its block scrub the blocks. */
                pr_info("evict_inode: ino=%llu deleted elsewhere: read-only mount, freeing nothing -- a writer's "
                        "scrub reclaims it\n",
                        (unsigned long long) inode->i_ino);
                ret = -EROFS;
            }
        }

        /*
         * Eviction is where a file is actually DESTROYED -- where its
         * blocks go back to the allocator and can be handed to someone
         * else -- so this is where "is anybody else still using it?"
         * has to be asked. It was asked only in cetrafs_unlink_locked()
         * and cetrafs_rename_locked(), which is both earlier and not
         * atomic with it: a peer's open takes the file lock and takes NO
         * namespace lock, so it can land between that check and this
         * destruction. P7's lesson in a new place -- two locks over one
         * record exclude nothing from each other, so the bridge has to
         * be at the moment that matters.
         *
         * Refusing leaves the inode number and its blocks allocated:
         * a bounded leak that fsck names, which is deliberately the same
         * trade the read-failure path below already makes. The
         * alternative is freeing blocks out from under a peer that is
         * still reading or writing them through an open fd.
         */
        /*
         * A check that could not be ASKED is not a "no". Every error --
         * no node id, the forced-fresh read failing, a stale holder's
         * fence or replay failing, the holder coming back -- refuses the
         * free exactly as a live foreign user does: a bounded leak fsck
         * names, never blocks freed under a peer's open fd. Nothing
         * downstream re-asks THIS question: the claim that acts on the
         * verdict (cetrafs_free_inode_begin()) lands only on the dead,
         * unlocked record of the generation and namespace stamp
         * (dirent_seq) the verdict read, and a claimed record refuses
         * the rest -- it never looks at who has the file open.
         * tests/kernel/evict_check_fails_closed.sh.
         */
        if (!ret) {
            bool blocked = false;
            bool reader = false;
            int crc = cetrafs_sb_get_node_id(sb, &my_node_id);

            /* One forced-fresh read for both questions:
             * this used to be two, each invalidating and re-reading the
             * same record. */
            if (!crc)
                crc = cetrafs_lock_foreign_user_exists(sb, inode->i_ino, my_node_id, &blocked, &reader);
            if (!crc && cetrafs_evict_check_fail) {
                cetrafs_evict_check_fail--;
                crc = -EIO; /* test-only; see the parameter */
            }
            if (crc) {
                pr_err("evict_inode: ino=%llu could not ask whether another node still uses it (%d) -- leaving "
                       "its inode number and data blocks allocated\n",
                       (unsigned long long) inode->i_ino, crc);
                ret = crc;
                check_failed = true;
            } else if (blocked || reader) {
                pr_err(
                    "evict_inode: ino=%llu is still open on another node -- leaving its inode number and data "
                    "blocks allocated rather than freeing them underneath it\n",
                    (unsigned long long) inode->i_ino);
                ret = -ETXTBSY;
            }
        }

        /*
         * If the raw read failed, free NEITHER. Freeing the inode number
         * while this file's data blocks were never freed is a permanent,
         * untraceable leak: cetrafs_free_inode() clears the bitmap bit
         * (and the record's nlink) and leaves the stale table record
         * naming those extents, so
         * the only evidence of which blocks leaked disappears the moment
         * some later file reuses the number. That showed up on live
         * hardware as an empty root directory beside a 128 MiB run of
         * in-use blocks that no record anywhere referenced.
         *
         * So a lost read is never absorbed by freeing the number anyway:
         * the leak stays bounded to one diagnosable inode (nlink=0,
         * never evicted) instead of becoming a hole in the data bitmap.
         */
        if (!ret) {
            /*
             * Only the winner of the free's claim frees the BLOCKS.
             *
             * Two nodes can evict the same dead inode concurrently --
             * both cached it, both saw nlink reach 0, both pass every
             * fresh-read guard above -- and block frees are not
             * idempotent: each appends its own pending-free entry for
             * the same foreign-ZG block, the owner's first drain clears
             * the bit and may reallocate it, and the second entry then
             * frees a LIVE file's block.
             *
             * The claim on the dead record is the arbiter
             * (cetrafs_free_inode_begin()): exactly one caller gets 0
             * and owns the free; a second evict, the scrub's orphan
             * reclaim and a create refuse a claimed record. The number
             * stays allocated until the blocks are freed, and goes last
             * (cetrafs_free_inode_finish()).
             *
             * A crash with the claim held leaves an allocated, dead,
             * claimed record: the orphan scrub frees the number only,
             * and the block scrub reclaims what was still set -- a leak,
             * the safe direction (rule 8).
             */
            /*
             * Guarded, not plain. The generation and nlink checks above
             * are real, but they are not ADJACENT to this: the foreign
             * -opener check between them is another forced-fresh read,
             * so the verdict is at least one device round trip old by
             * the time the claim on the record runs. The scrub lost
             * exactly that race with 378 microseconds to play with, and
             * the fix there was to re-read immediately before acting and
             * require the record to still be the dead one it judged --
             * same nlink, same generation. The same reasoning
             * applies here, so use the same primitive rather than a
             * second copy of the argument.
             *
             * -ESTALE joins the "somebody else has a claim" family
             * below: free nothing, leave it diagnosable.
             */
            int fret;
            u64 fseq = 0;
            struct cetrafs_inode_extents ex;

            /*
             * Fetch the extent list BEFORE the claim, so a tree that
             * cannot be read stops the free before anything is claimed.
             *
             * The claim decides which of two evicts (or the scrub) owns
             * this inode. What must not happen is the number going back
             * without knowing the blocks can still be found -- a tree that
             * cannot be read at that point leaves them allocated while
             * the number is already reusable, and the next file to take
             * it overwrites the only record naming them. This file's
             * own comment above says exactly that about a failed
             * RECORD read; the extent-tree read can fail the same way,
             * from an I/O error on a leaf or an allocation failure
             * flattening a large tree.
             */
            /* What is freed below is what these leaves name: not
             * through a verdict cached a second ago (audit L6). */
            cetrafs_lock_expire_verdicts(inode);
            if (cetrafs_inode_extents_get(inode, &raw, &ex) != 0) {
                pr_err("evict_inode: ino=%llu: its extent tree cannot be read -- freeing NEITHER the number nor the "
                       "blocks, so fsck can still name them\n",
                       (unsigned long long) inode->i_ino);
                goto skip_free;
            }

            if (cetrafs_evict_stall_before_free_ms)
                /* Test-only: hold the gap between the verdict and the
                 * free open long enough to drive something into it. The
                 * gap is real and microseconds wide in production; this
                 * only makes it addressable. */
                msleep(cetrafs_evict_stall_before_free_ms);

            /* Own the free -- the record claimed, the number still
             * allocated -- free the blocks, and only then the number
             * (cetrafs_free_inode_begin()): with the number freed first,
             * the blocks not yet freed were named by nothing the scrub
             * walks, for as long as thousands of frees take. */
            fret = cetrafs_free_inode_begin(sb, inode->i_ino, cetrafs_inode_get_generation(inode),
                                            cetrafs_le64(raw.dirent_seq), &fseq);

            ctrace("EVICTFREE ino=%llu fret=%d gen=%llu\n", (unsigned long long) inode->i_ino, fret,
                   (unsigned long long) cetrafs_inode_get_generation(inode));
            /* The unlink that made this file dead -- dirent gone, nlink
             * 0 -- and the claim just won are publishes; the frees
             * below must not reach the device ahead of them (rule 21),
             * and on a volatile cache only a flush orders that. If the
             * device refuses one, free nothing: the number and blocks
             * stay allocated under a dead, unclaimed record, which the
             * orphan scrub frees -- the number only, the blocks then
             * leak to the block scrub (cetrafs_publish_flush()). */
            if (fret == 0 && cetrafs_publish_flush(sb, CETRAFS_FL_EVICT) != 0) {
                pr_err("evict_inode: ino=%llu: the device refused a cache flush -- leaving its number and blocks "
                       "allocated for the scrub\n",
                       (unsigned long long) inode->i_ino);
                cetrafs_free_inode_abort(sb, inode->i_ino, cetrafs_inode_get_generation(inode), fseq);
                fret = 1;
            }
            /*
             * What the frees below use -- the extent list and the xattr
             * pointer -- was read before the claim, and the claim does not
             * bind them: it compares the namespace stamp, which a peer's
             * namespace-locked truncate, setxattr or removexattr on this
             * dead record does not move. Such a peer frees what it took
             * off the record, and the frees below then freed it a second
             * time -- a live block once it was reallocated (audit
             * 2026-11-15 BM N-69). The claim stops any further change, so
             * the record read now is final: free what it names.
             */
            if (fret == 0 && !READ_ONCE(cetrafs_evict_claim_no_reread)) {
                int rr = cetrafs_evict_reread_claimed(inode, &raw, verdict_file_seq, &ex);

                if (rr) {
                    cetrafs_free_inode_abort(sb, inode->i_ino, cetrafs_inode_get_generation(inode), fseq);
                    fret = rr;
                }
            }
            if (fret == 0) {
                int nret;

                if (cetrafs_evict_free_stall_ms)
                    msleep(cetrafs_evict_free_stall_ms); /* test-only; see the parameter */
                cetrafs_free_fetched_extents(inode, &raw, &ex);
                if (raw.xattr_block)
                    cetrafs_free_data_block(sb, cetrafs_le64(raw.xattr_block));
                /* A failure leaves the number allocated and its record
                 * dead, claimed or not: either way only the number is
                 * freed later, never the blocks again. */
                nret = cetrafs_free_inode_finish(sb, inode->i_ino, cetrafs_inode_get_generation(inode), fseq);
                if (nret)
                    pr_warn("evict_inode: ino=%llu: its blocks are freed but the number could not be (%d) -- "
                            "left for the orphan scrub\n",
                            (unsigned long long) inode->i_ino, nret);
            }
            cetrafs_inode_extents_put(&ex);
            /* fret == 1: a peer's evict or the scrub won -- the blocks
             * are theirs (or the block scrub's). fret < 0: the CAS
             * failed, or the record stopped being the dead one we
             * judged (-ESTALE); leave everything allocated and
             * diagnosable either way. */
            if (fret == -ESTALE)
                pr_warn("evict_inode: ino=%llu changed under the verdict -- freeing nothing\n",
                        (unsigned long long) inode->i_ino);
skip_free:;
        } else if (!check_failed && ret != -ETXTBSY && ret != -ESTALE && ret != -EBUSY && ret != -EUCLEAN &&
                   ret != -EROFS) {
            /* -ETXTBSY/-ESTALE/-EBUSY/-EUCLEAN/-EROFS, and a foreign-user
             * check that could not be asked: refusals above that each log
             * their own reason. Only a genuine read failure belongs here. */
            pr_err(
                "evict_inode: ino=%llu raw-inode read failed (%d), leaving its inode number and data blocks "
                "allocated rather than leaking them untraceably\n",
                (unsigned long long) inode->i_ino, ret);
        }

        /* cetrafs_free_fetched_extents()/cetrafs_free_data_block() above
         * only mark the freed block(s)' BG (and, via alloc.c's
         * owner_zg rollup, ZG) free_data_blocks dirty in memory
         * (batching, to avoid a sync per block) -- the other three
         * places that can dirty these this way (nslock.c's
         * cetrafs_nslock_release(), lock.c's close-time flush, fs.c's
         * unmount catch-all) each flush them themselves right after.
         * Eviction needs the same treatment: it runs *after*
         * the namespace lock's own release flush already returned (VFS
         * eviction happens outside dir.c's lock-wrapped unlink/rmdir
         * critical section, once the dentry's last reference drops),
         * so without this a peer's cross-node statfs would see stale
         * free-space counts until something unrelated happened to
         * flush it later -- caught via a real two-node space-
         * accounting test regression right after deferring the free
         * here. */
        cetrafs_flush_dirty_free_counts(sb);
    }

    /* Held-back tree blocks of a file leaving the cache (its frees
     * above dropped those of a deleted one): sync_fs and unmount write
     * them from the mount's orphan list. */
    cetrafs_deferred_evict(inode);
    clear_inode(inode);
}

/*
 * alloc_inode/free_inode (lock.c) back a private cetrafs_inode_info per
 * in-core inode -- needed starting an earlier phase to track this node's
 * own local open-for-write refcount on a cluster-locked file.
 */
/*
 * ->show_options: the filesystem's own half of the /proc/mounts line.
 *
 * Without this callback the VFS prints only its generic flags (rw,
 * relatime, ...) and NO cetrafs option ever appears -- so an operator
 * reading /proc/mounts could not tell whether a node was running with
 * the whole-file lock off, which on a cluster is the difference between
 * "a peer cannot open this image" and "it can". On a multipath cluster
 * that is the first thing worth knowing and the last place it was
 * visible.
 *
 * Only genuine mount options are printed, so the line stays
 * round-trippable: anything that rebuilds a mount command from
 * /proc/mounts must not be handed a word mount(8) would reject. The
 * per-mount timing controls (procfs 'controls') are therefore NOT shown
 * here -- they are tunables, not mount options.
 *
 * The EFFECTIVE mode is reported, not the one this node asked for. The
 * file-lock mode is cluster-wide: the first mounter establishes it and
 * later mounters inherit it, so a node that passed no option at all may
 * legitimately be running nofilelock. Printing the request would
 * describe the command line; printing the effect describes the
 * filesystem, which is what someone reading this during an incident
 * needs. The two cannot disagree the other way round -- an explicit
 * nofilelock against a lock-on cluster is refused at mount -- so what is
 * printed is always also a valid way to reproduce this state.
 */
static int cetrafs_show_options(struct seq_file *m, struct dentry *root)
{
    if (!cetrafs_sb_file_lock_enabled(root->d_sb))
        seq_puts(m, ",nofilelock");
    if (cetrafs_sb_errors_panic(root->d_sb))
        seq_puts(m, ",errors=panic");
    if (cetrafs_sb_corruption_stop(root->d_sb))
        seq_puts(m, ",corruption=stop");
    if (cetrafs_sb_posix_lock_local(root->d_sb))
        seq_puts(m, ",localposixlocks");
    if (cetrafs_sb_fsync_times(root->d_sb))
        seq_puts(m, ",fsynctimes");
    /* Only a stated unit: a measured one is in procfs info, and the
     * line must stay a way to reproduce the mount. */
    if (cetrafs_sb_unit_stated(root->d_sb))
        seq_printf(m, ",sparse_unit=%u", cetrafs_sb_unit_blocks(root->d_sb) * 4);
    /* The switch as it stands: the `discard` control can move it after
     * the mount, and this line describes the mount now. */
    if (!cetrafs_sb_discard_enabled(root->d_sb))
        seq_puts(m, ",nodiscard");
    return 0;
}

/*
 * The block device went away (hot removal, a dm table torn down). Every
 * later I/O would fail one by one, each error path writing what it
 * could not; stop at once instead (docs/internal/ERRORS.md). A failed
 * path under dm-multipath does not get here -- the dm device stays.
 */
static void cetrafs_shutdown(struct super_block *sb)
{
    cetrafs_sb_stop(sb, CETRAFS_STOP_DEVICE_GONE, "the block device was removed");
}

const struct super_operations cetrafs_super_ops = {
    .shutdown = cetrafs_shutdown,
    .alloc_inode = cetrafs_alloc_vfs_inode,
    .free_inode = cetrafs_free_vfs_inode,
    .put_super = cetrafs_put_super,
    .write_inode = cetrafs_write_inode,
    .evict_inode = cetrafs_evict_inode,
    .sync_fs = cetrafs_sync_fs,
    .statfs = cetrafs_statfs,
    .show_options = cetrafs_show_options,
};
