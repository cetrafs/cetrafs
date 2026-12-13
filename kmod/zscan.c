// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * zscan.c -- give back the space a TRIM could only zero.
 *
 * WHY. A TRIM (punch) of a file a peer has open cannot free: the peer's
 * cached map may still name the blocks. It zeroes them in place instead
 * (cetrafs_peer_zeroed, file.c), which keeps the data right and the
 * space allocated. During a live migration that is every discard the
 * guest makes for the whole pre-copy, and an fstrim in that window gives
 * nothing back -- for good, since nothing remembered it.
 *
 * WHAT. The punch records only the FACT, not the ranges: a bit in the
 * record's flags, CETRAFS_INODE_ZERO_SCAN. Once the file has no peer, a
 * background pass reads the file and frees every whole sparse unit that
 * reads all zero, then clears the bit. The ranges are not kept anywhere:
 * whatever the guest trimmed is zeros now, and zeros are what the scan
 * looks for.
 *
 * WHO STARTS IT. This node's own punch, when it finds the bit with no
 * peer in the file (cetrafs_zscan_consider(), file.c) -- the node a VM
 * migrated TO keeps the image open and trims it again sooner or later --
 * and the scrub's pass over the inode table, for a file nobody has open
 * (cetrafs_zscan_note()).
 *
 * THE TWO BITS. ZERO_SCAN says a scan is owed. A pass starting swaps it
 * for ZERO_SCANNING in one CAS of the namespace sector; a punch zeroing
 * under a peer meanwhile sets ZERO_SCAN again, so the pass's end clears
 * only ZERO_SCANNING and the new debt stays. A pass that stops (a peer,
 * an error, an unmount) puts ZERO_SCAN back; a node that dies mid-pass
 * leaves ZERO_SCANNING set, and either bit means "owed" to every trigger.
 * The sector changes only by CAS, so neither update can take a peer's
 * presence bits or nlink backwards.
 *
 * SAFETY. The scan's look at the data is a hint, made without locks.
 * The free is an ordinary punch (cetrafs_zscan_punch()) with the punch's
 * whole protocol -- inode_lock, the direct-I/O drain, invalidate_lock
 * exclusively, the range written back, a fresh map, the peer check
 * before and the recheck before its publish, publish before free -- and
 * one thing more: under those locks, right before planning, every block
 * of the range is read again from the device and must still be zero
 * (cetrafs_zscan_range_zero(), rule 15). A guest write between the look
 * and the punch keeps its block. Any peer in the file ends the pass.
 * And the step runs pinned (cetrafs_lock_zscan_pin()): under nofilelock
 * no lock keeps a peer out, and a peer that opened, wrote the range and
 * closed between the check and the publish stamps nothing the publish
 * compares -- its write would be freed. Pinned, its open waits for the
 * step to end and then maps the file as published.
 *
 * Two nodes can run passes on one file at once (each pass takes the
 * pin per step, so their steps exclude each other); one's end then
 * clears the other's ZERO_SCANNING early. A crash of the other leaves
 * nothing owed: space, never data.
 *
 * COST. Reading is the price, and it is a background pass: the janitor's
 * ordered queue (one pass at a time per mount, defrag or scan) and the
 * same floor and ceiling of IOPS (cetrafs_defrag_brake()). Only whole,
 * aligned sparse units are freed: a hole smaller than the unit costs an
 * extent and gains less than a later first write re-allocates.
 *
 * WHAT IT CHANGES. Zeros are given back wherever they are, not only
 * where a TRIM put them: a written-zero block in a scanned file becomes
 * a hole. It reads the same; only the space accounting differs.
 * Preallocated (unwritten) extents are not read and not freed.
 */
#include <linux/delay.h>
#include <linux/sort.h>

#include "kmod.h"

static bool cetrafs_zero_scan = true;
module_param_named(zero_scan, cetrafs_zero_scan, bool, 0644);
MODULE_PARM_DESC(zero_scan, "give back, once a file has no peer, the space a TRIM could only zero (default on)");

/* A pass a peer stopped is not queued again for this long. */
#define CETRAFS_ZSCAN_QUIET_SECS 300
/* Units looked at per step, and per punch: a punch holds the file's
 * locks while it reads its range again, so it stays short. */
#define CETRAFS_ZSCAN_STEP_UNITS 8
/* What a punch's journal and record writes count as, in operations. */
#define CETRAFS_ZSCAN_COMMIT_OPS 4
/* Reads go in batches of at most this many blocks. */
#define CETRAFS_ZSCAN_READ_BLOCKS 128

atomic64_t cetrafs_zscan_marks = ATOMIC64_INIT(0);
atomic64_t cetrafs_zscan_mark_fails = ATOMIC64_INIT(0);
atomic64_t cetrafs_zscan_passes = ATOMIC64_INIT(0);
atomic64_t cetrafs_zscan_done = ATOMIC64_INIT(0);
atomic64_t cetrafs_zscan_stopped = ATOMIC64_INIT(0);
atomic64_t cetrafs_zscan_freed = ATOMIC64_INIT(0);
atomic64_t cetrafs_zscan_kept = ATOMIC64_INIT(0);

/* TEST ONLY: a punch zeroing under a peer does not mark the file -- the
 * control of tests/kernel/zero_scan.sh (nothing is ever given back). */
static bool cetrafs_zscan_no_mark;
cetrafs_test_param(zscan_no_mark, cetrafs_zscan_no_mark, bool, 0644);
MODULE_PARM_DESC(zscan_no_mark, "TEST ONLY: a TRIM zeroed under a peer does not mark the file for the zero scan");

/* TEST ONLY: the give-back frees what the scan's look found, without
 * reading it again under the punch's locks -- the control of
 * tests/kernel/zero_scan.sh's write-in-the-gap round. */
static bool cetrafs_zscan_skip_verify;
cetrafs_test_param(zscan_skip_verify, cetrafs_zscan_skip_verify, bool, 0644);
MODULE_PARM_DESC(zscan_skip_verify, "TEST ONLY: the zero scan frees without re-reading the range under the locks");

/* TEST ONLY: the give-back runs without the pin -- the control of
 * ctest's zero-scan part 4 (a peer's open-write-close inside the step). */
static bool cetrafs_zscan_no_pin;
cetrafs_test_param(zscan_no_pin, cetrafs_zscan_no_pin, bool, 0644);
MODULE_PARM_DESC(zscan_no_pin, "TEST ONLY: the zero scan frees without pinning the file against a peer's open");

/* TEST ONLY: pause between the scan's look and its punch, for a write
 * to land in. */
static unsigned int cetrafs_zscan_stall_ms;
cetrafs_test_param(zscan_stall_ms, cetrafs_zscan_stall_ms, uint, 0644);
MODULE_PARM_DESC(zscan_stall_ms, "TEST ONLY: the zero scan pauses between its look and its punch");

#define CETRAFS_ZSCAN_OWED (CETRAFS_INODE_ZERO_SCAN | CETRAFS_INODE_ZERO_SCANNING)

static bool cetrafs_zscan_owed(const cetrafs_inode_t *raw)
{
    return cetrafs_le32(raw->flags) & CETRAFS_ZSCAN_OWED;
}

/* Another node in the record: open on it, or holding its lock. */
static bool cetrafs_zscan_peer_in(const cetrafs_inode_t *raw, u32 me)
{
    u64 mine = 1ULL << (me % CETRAFS_MAX_READER_NODES);

    if (cetrafs_le64(raw->read_open_nodes) & ~mine)
        return true;
    return cetrafs_lock_mode_held(cetrafs_le32(raw->lock_mode)) && cetrafs_le32(raw->lock_owner_node) != me;
}

/* ---- the mark ---- */

static int cetrafs_zscan_apply_mark(cetrafs_inode_t *rec, void *arg)
{
    u32 f = cetrafs_le32(rec->flags);

    *(bool *) arg = false; /* per attempt: a retry re-judges */
    if (f & CETRAFS_INODE_ZERO_SCAN)
        return 1; /* owed already */
    rec->flags = cetrafs_cpu_to_le32(f | CETRAFS_INODE_ZERO_SCAN);
    *(bool *) arg = true;
    return 0;
}

/*
 * A punch zeroed [part of] @inode in place under a peer: the space it
 * would have freed is owed. @raw is the punch's fresh read; a mark it
 * already carries costs nothing. A mark that cannot be written loses
 * space, never data -- counted and said, and the punch still succeeds:
 * the range reads zero either way.
 */
void cetrafs_zscan_mark(struct inode *inode, const cetrafs_inode_t *raw)
{
    struct super_block *sb = inode->i_sb;
    bool wrote = false;
    int ret;

    if (READ_ONCE(cetrafs_zscan_no_mark) || (cetrafs_le32(raw->flags) & CETRAFS_INODE_ZERO_SCAN))
        return;
    ret = cetrafs_inode_ns_cas_or_skip(sb, inode->i_ino, cetrafs_inode_get_generation(inode), NULL,
                                       cetrafs_zscan_apply_mark, &wrote);
    if (ret < 0) {
        atomic64_inc(&cetrafs_zscan_mark_fails);
        pr_warn_ratelimited("zero scan: ino=%llu: could not mark it (%d) -- the space its TRIM zeroed stays "
                            "allocated until the next one\n",
                            (unsigned long long) inode->i_ino, ret);
        return;
    }
    if (!ret && wrote)
        atomic64_inc(&cetrafs_zscan_marks);
}

/* ---- the triggers ---- */

/* @raw is a fresh read of @inode's record, taken with no peer in it. */
void cetrafs_zscan_consider(struct inode *inode, const cetrafs_inode_t *raw)
{
    if (!cetrafs_zscan_owed(raw) || !READ_ONCE(cetrafs_zero_scan) || !S_ISREG(inode->i_mode))
        return;
    if (!cetrafs_lock_zscan_try_queue(inode))
        return;
    if (!cetrafs_defrag_queue_zscan(inode->i_sb, inode->i_ino, cetrafs_inode_get_generation(inode)))
        cetrafs_lock_zscan_unqueue(inode, 0);
}

/* The scrub's walk: @raw is its fresh read of a live file @ino. */
void cetrafs_zscan_note(struct super_block *sb, u64 ino, const cetrafs_inode_t *raw, u32 me)
{
    struct inode *inode;

    if (!cetrafs_zscan_owed(raw) || !READ_ONCE(cetrafs_zero_scan) || !S_ISREG(cetrafs_le32(raw->mode)) ||
        cetrafs_zscan_peer_in(raw, me))
        return;
    /* A cached inode carries the latch: one request at a time. */
    inode = ilookup(sb, ino);
    if (inode) {
        if (cetrafs_inode_get_generation(inode) == cetrafs_le64(raw->generation))
            cetrafs_zscan_consider(inode, raw);
        iput(inode);
        return;
    }
    cetrafs_defrag_queue_zscan(sb, ino, cetrafs_le64(raw->generation));
}

/* ---- reading ---- */

/*
 * Do the written blocks of @arr's n extents in [first, end) all read zero
 * on the device? 0 yes, 1 no, <0 an error. Unwritten extents and holes
 * read zero. The caller has written the range back first. @sorted: the
 * extents are in file order, and the walk stops at the first one past
 * @end (a tree's own arrays are unordered: never for those).
 */
static int cetrafs_zscan_read_zero(struct inode *inode, const cetrafs_extent_t *arr, u32 n, bool sorted, u64 first,
                                   u64 end, u64 *out_read)
{
    struct super_block *sb = inode->i_sb;
    struct buffer_head **bhs;
    sector_t *lba;
    int ret = 0;
    u32 i;

    bhs = kcalloc(CETRAFS_ZSCAN_READ_BLOCKS, sizeof(*bhs), GFP_NOFS);
    lba = kcalloc(CETRAFS_ZSCAN_READ_BLOCKS, sizeof(*lba), GFP_NOFS);
    if (!bhs || !lba) {
        kfree(bhs);
        kfree(lba);
        return -ENOMEM;
    }
    for (i = 0; i < n && !ret; i++) {
        const cetrafs_extent_t *e = &arr[i];
        u64 eb = cetrafs_ee_lblk(e), elen = cetrafs_ee_len(e);
        u64 lo = max_t(u64, eb, first), hi = min_t(u64, eb + elen, end);
        u64 pos;

        if (sorted && eb >= end)
            break;
        if (lo >= hi || cetrafs_ee_uninit(e))
            continue;
        /* An address read off the disk, about to aim a read (rule 19). */
        ret = cetrafs_extent_addr_check(inode, cetrafs_ee_pblk(e) + (lo - eb), hi - lo, "extent to scan", lo);
        if (ret)
            break;
        for (pos = lo; pos < hi && !ret; pos += CETRAFS_ZSCAN_READ_BLOCKS) {
            u32 nb = (u32) min_t(u64, hi - pos, CETRAFS_ZSCAN_READ_BLOCKS), j;

            for (j = 0; j < nb; j++)
                lba[j] = cetrafs_ee_pblk(e) + (pos - eb) + j;
            ret = cetrafs_bread_uncached_list(sb, lba, nb, bhs);
            if (ret)
                break;
            if (out_read)
                *out_read += nb;
            for (j = 0; j < nb; j++) {
                if (!ret && memchr_inv(bhs[j]->b_data, 0, CETRAFS_BLOCK_SIZE))
                    ret = 1;
                brelse(bhs[j]);
                bhs[j] = NULL;
            }
            cond_resched();
        }
    }
    kfree(bhs);
    kfree(lba);
    return ret;
}

/* The give-back's check, under the punch's locks (__cetrafs_fallocate()). */
int cetrafs_zscan_range_zero(struct inode *inode, const cetrafs_inode_t *raw, u64 first, u64 end)
{
    struct cetrafs_inode_extents ex;
    int ret;

    if (READ_ONCE(cetrafs_zscan_skip_verify))
        return 0; /* test-only; see the parameter */
    ret = cetrafs_inode_extents_get(inode, raw, &ex);
    if (ret)
        return ret;
    ret = cetrafs_zscan_read_zero(inode, ex.arr, ex.entries, false, first, end, NULL);
    cetrafs_inode_extents_put(&ex);
    return ret;
}

/* ---- the pass ---- */

struct cetrafs_zscan_swap {
    u32 me;
    u32 op; /* CETRAFS_ZSCAN_OP_* */
    bool done;
};
enum { CETRAFS_ZSCAN_OP_START, CETRAFS_ZSCAN_OP_END, CETRAFS_ZSCAN_OP_STOP };

static int cetrafs_zscan_apply(cetrafs_inode_t *rec, void *arg)
{
    struct cetrafs_zscan_swap *w = arg;
    u32 f = cetrafs_le32(rec->flags);

    w->done = false; /* per attempt: a retry re-judges */
    switch (w->op) {
    case CETRAFS_ZSCAN_OP_START:
        if (!(f & CETRAFS_ZSCAN_OWED) || cetrafs_zscan_peer_in(rec, w->me))
            return 1;
        f = (f & ~CETRAFS_INODE_ZERO_SCAN) | CETRAFS_INODE_ZERO_SCANNING;
        break;
    case CETRAFS_ZSCAN_OP_END: /* a mark set meanwhile stays */
        if (!(f & CETRAFS_INODE_ZERO_SCANNING))
            return 1;
        f &= ~CETRAFS_INODE_ZERO_SCANNING;
        break;
    default: /* stopped: owed again */
        f = (f & ~CETRAFS_INODE_ZERO_SCANNING) | CETRAFS_INODE_ZERO_SCAN;
        break;
    }
    rec->flags = cetrafs_cpu_to_le32(f);
    w->done = true;
    return 0;
}

static int cetrafs_zscan_swap(struct inode *inode, u32 me, u32 op, bool *done)
{
    struct cetrafs_zscan_swap w = {.me = me, .op = op};
    int ret;

    ret = cetrafs_inode_ns_cas_or_skip(inode->i_sb, inode->i_ino, cetrafs_inode_get_generation(inode), NULL,
                                       cetrafs_zscan_apply, &w);
    *done = !ret && w.done;
    return ret < 0 ? ret : 0;
}

/* A stop the next step acts on, polled by the brake's pauses too: an
 * unmount, a fence, a peer in the file, the file unlinked or replaced.
 * @raw gets a fresh read. */
bool cetrafs_zscan_stop(struct super_block *sb, struct inode *inode, cetrafs_inode_t *raw)
{
    u32 me;

    if (cetrafs_sb_defrag_draining(sb) || cetrafs_sb_is_fenced(sb) || cetrafs_sb_get_node_id(sb, &me))
        return true;
    cetrafs_invalidate_raw_inode(sb, inode->i_ino);
    if (cetrafs_read_raw_inode(sb, inode->i_ino, raw))
        return true;
    return cetrafs_le64(raw->generation) != cetrafs_inode_get_generation(inode) || cetrafs_le32(raw->nlink) == 0 ||
           inode->i_nlink == 0 || cetrafs_zscan_peer_in(raw, me);
}

/* The written extents of the map, a copy: the pass walks it with no lock
 * held while its own punches and the file's writers change the map. A
 * stale entry costs a look; the punch decides from a fresh one. */
static int cetrafs_zscan_snapshot(struct inode *inode, cetrafs_inode_t *raw, cetrafs_extent_t **out, u32 *out_n)
{
    struct cetrafs_inode_extents ex;
    cetrafs_extent_t *arr;
    u32 i, n = 0;
    int ret;

    ret = cetrafs_read_raw_inode_overlaid(inode->i_sb, inode, raw);
    if (ret)
        return ret;
    ret = cetrafs_inode_extents_get(inode, raw, &ex);
    if (ret)
        return ret;
    arr = kvmalloc_array(max_t(u32, ex.entries, 1), sizeof(*arr), GFP_NOFS);
    if (!arr) {
        cetrafs_inode_extents_put(&ex);
        return -ENOMEM;
    }
    for (i = 0; i < ex.entries; i++)
        if (!cetrafs_ee_uninit(&ex.arr[i]) && cetrafs_ee_len(&ex.arr[i]))
            arr[n++] = ex.arr[i];
    cetrafs_inode_extents_put(&ex);
    sort(arr, n, sizeof(*arr), cetrafs_ee_lblk_cmp, NULL);
    *out = arr;
    *out_n = n;
    return 0;
}

/*
 * One pass over @inode (the janitor's worker; one at a time per mount).
 * Clears the request latch when it ends.
 */
void cetrafs_zscan_inode(struct inode *inode)
{
    struct super_block *sb = inode->i_sb;
    cetrafs_inode_t *raw = NULL;
    cetrafs_extent_t *arr = NULL;
    u32 me, n = 0, i, j, unit = max_t(u32, cetrafs_sb_unit_blocks(sb), 1);
    bool started = false, stopped = false, done;
    unsigned int quiet = 0;
    int ret;

    if (!READ_ONCE(cetrafs_zero_scan) || !S_ISREG(inode->i_mode) || inode->i_nlink == 0 ||
        cetrafs_sb_get_node_id(sb, &me))
        goto out;
    raw = kmalloc(sizeof(*raw), GFP_NOFS);
    if (!raw)
        goto out;
    ret = cetrafs_zscan_swap(inode, me, CETRAFS_ZSCAN_OP_START, &started);
    if (ret || !started) {
        quiet = CETRAFS_ZSCAN_QUIET_SECS; /* a peer, or nothing owed */
        goto out;
    }
    atomic64_inc(&cetrafs_zscan_passes);
    ret = cetrafs_zscan_snapshot(inode, raw, &arr, &n);
    if (ret) {
        stopped = true;
        goto end;
    }

    /*
     * Units are judged by the FILE's offsets, not one extent's: an image
     * written by parallel direct writes into an empty file is single
     * blocks in shuffled places, and a unit is then many extents. A run
     * of written extents contiguous in the file is walked as one; a unit
     * qualifies when written extents cover it whole and all of it reads
     * zero. k follows the units through the sorted copy, so a walk is
     * O(extents + units), however fragmented.
     */
    for (i = 0; i < n && !stopped; i = j) {
        u64 rs = cetrafs_ee_lblk(&arr[i]), re = rs + cetrafs_ee_len(&arr[i]);
        u64 u = roundup(rs, (u64) unit);
        u32 k = i;

        for (j = i + 1; j < n && cetrafs_ee_lblk(&arr[j]) <= re; j++)
            re = max_t(u64, re, cetrafs_ee_lblk(&arr[j]) + cetrafs_ee_len(&arr[j]));

        while (u + unit <= re && !stopped) {
            struct cetrafs_defrag_meter m;
            u64 wend = min_t(u64, re - (re - u) % unit, u + (u64) CETRAFS_ZSCAN_STEP_UNITS * unit);
            u64 read = 0, run = U64_MAX, p;
            u32 punches = 0, punched = 0;

            if (cetrafs_zscan_stop(sb, inode, raw)) {
                stopped = true;
                break;
            }
            cetrafs_defrag_meter_start(sb, &m);
            /* Look, unit by unit; punch each run of zero units. */
            for (p = u; p <= wend && !stopped; p += unit) {
                int z = 1;

                if (p < wend) {
                    while (k < j && cetrafs_ee_lblk(&arr[k]) + cetrafs_ee_len(&arr[k]) <= p)
                        k++;
                    z = cetrafs_zscan_read_zero(inode, &arr[k], j - k, true, p, p + unit, &read);
                    if (z < 0) {
                        stopped = true;
                        break;
                    }
                }
                if (z == 0) {
                    if (run == U64_MAX)
                        run = p;
                    continue;
                }
                if (run == U64_MAX)
                    continue;
                /* [run, p) read zero: give it back. */
                if (READ_ONCE(cetrafs_zscan_stall_ms))
                    msleep(READ_ONCE(cetrafs_zscan_stall_ms)); /* test-only; see the parameter */
                /* Pinned for the step: no peer opens between the
                 * punch's zero check and its free (rule 15, rule 9). A
                 * pin refused is a peer in the file, or its lock. */
                if (READ_ONCE(cetrafs_zscan_no_pin)) {
                    ret = (int) cetrafs_zscan_punch(inode, (loff_t) run * CETRAFS_BLOCK_SIZE,
                                                    (loff_t) (p - run) * CETRAFS_BLOCK_SIZE); /* test-only */
                } else {
                    ret = cetrafs_lock_zscan_pin(inode);
                    if (!ret) {
                        ret = (int) cetrafs_zscan_punch(inode, (loff_t) run * CETRAFS_BLOCK_SIZE,
                                                        (loff_t) (p - run) * CETRAFS_BLOCK_SIZE);
                        cetrafs_lock_defrag_end(inode);
                    }
                }
                punches++;
                if (!ret) {
                    punched += (u32) (p - run);
                    atomic64_add(p - run, &cetrafs_zscan_freed);
                } else if (ret == -ENODATA) {
                    atomic64_add(p - run, &cetrafs_zscan_kept);
                } else {
                    stopped = true; /* a peer (-EAGAIN), or an error */
                }
                run = U64_MAX;
            }
            m.ops = (u32) min_t(u64, read + punched + (u64) punches * CETRAFS_ZSCAN_COMMIT_OPS, U32_MAX);
            m.blocks = (u32) read;
            if (!stopped)
                cetrafs_defrag_brake(sb, inode, raw, &m);
            u = wend;
        }
    }

end:
    if (stopped) {
        atomic64_inc(&cetrafs_zscan_stopped);
        quiet = CETRAFS_ZSCAN_QUIET_SECS;
        /* Owed again. Should this swap fail, ZERO_SCANNING stays set,
         * which every trigger reads as owed too. */
        cetrafs_zscan_swap(inode, me, CETRAFS_ZSCAN_OP_STOP, &done);
    } else if (!cetrafs_zscan_swap(inode, me, CETRAFS_ZSCAN_OP_END, &done)) {
        atomic64_inc(&cetrafs_zscan_done);
    }
out:
    kvfree(arr);
    kfree(raw);
    cetrafs_lock_zscan_unqueue(inode, quiet);
}
