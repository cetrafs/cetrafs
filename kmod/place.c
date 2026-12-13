// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * place.c -- offset placement: a sparse file's first writes go where its
 * file offsets say, not where the allocator's cursor happens to be.
 *
 * WHY. A thin VM image is filled in whatever order the guest writes it.
 * Each first write into a hole allocates a sparse unit (file.c,
 * cetrafs_sparse_unit_alloc()), and the unit went to the allocator's
 * cursor: the next free space, whatever the offset. A randomly filled
 * image therefore lay on the device in the order it was WRITTEN, one
 * piece per unit, and reading it in file order -- a backup, a clone, a
 * migration copy, a guest reading a large file -- sought for every
 * unit. Measured on spinning disks: a 2 GiB image filled at random read
 * back at 31 MiB/s with 512 KiB units, and four at once at 32 MiB/s
 * with 64 KiB units. A bigger unit only makes the pieces bigger.
 *
 * WHAT. The file is cut into windows of place_window_blocks (64 MiB by
 * default). The first unit of a window claims a free stretch of the
 * device as long as the window, aligned to it, and goes to its own
 * offset inside it; every later unit of the window goes to ITS offset
 * in the same stretch. However the guest orders its writes, a window's
 * data ends up in file order on the device, and reading the file seeks
 * once per window at most.
 *
 * WHAT IT IS NOT. A stretch is not reserved: nothing records it on the
 * device, and only the per-inode hint (lock.c, place_hints) remembers
 * where a window's stretch is. Its free blocks are as free as any
 * other: a new window does not take a stretch that has a block in use
 * (the search wants the whole stretch free), but the cursor allocator
 * may. A unit whose place is taken, in a group no longer ours, or
 * outside every group is simply allocated as before
 * (cetrafs_sparse_unit_alloc()'s other paths). So a hint can be wrong
 * and cost contiguity; it can never cost correctness: the claim
 * (cetrafs_alloc_data_run_at()) goes through the bitmap under
 * alloc_mutex, in a group this node owns, exactly as any allocation.
 *
 * WHAT IT COSTS (measured 2026-12-13, 4 images x 2 GiB filled at
 * random in 64 KiB writes):
 *  - Writes reach the device in RANDOM order. Without placement the
 *    cursor turns a random fill into a sequential write stream (76% of
 *    the device's writes began where the previous one ended, merged to
 *    108 KiB); placed, none did (0%, 53 KiB). On spinning disks that is
 *    the whole cost: random 64 KiB writes ran at 485 IOPS against 1538
 *    sequential on the same volume, and the fill went from 1192 IOPS to
 *    300. Placement moves the seeks from the reads to the writes.
 *  - A placed unit does not come from the zeroed stock (prezero.c): it
 *    is zeroed on the write path. On a FC array that is all it costs
 *    (5-12% on the fill, the same as the stock turned off).
 *  - Reads: on FC no slower (equal at 4 requests in flight, 6-9% faster
 *    at 16-32 -- fewer, larger requests). On an iSCSI volume that keeps
 *    blocks in the order they ARRIVE, one image read no faster (34 MiB/s
 *    against 33): the data is in file order on the volume but not on
 *    its disks. Four images at once: 32 -> 108 MiB/s.
 *  Rewriting a filled image in order (defrag) read back at 94 MiB/s on
 *  that volume, because its writes are sequential: see
 *  docs/PERFORMANCE.md section 41 before turning placement on by default.
 * A new window searches the owned groups' bitmaps for a stretch -- one
 * pass over each bitmap -- until it has one: a window with none is
 * remembered, and searched again only after a few seconds
 * (CETRAFS_PLACE_RETRY_SECS); a stretch taken between the search and its
 * first unit is searched again by the window's next unit.
 * Off by default (sparse_place, TEST ONLY).
 */

#include "kmod.h"

/* TEST ONLY until offset placement is a mount option: on/off, and the
 * window. */
static bool cetrafs_sparse_place;
cetrafs_test_param(sparse_place, cetrafs_sparse_place, bool, 0644);
MODULE_PARM_DESC(sparse_place, "TEST ONLY: place a sparse file's first writes by their file offset (default off)");

static unsigned int cetrafs_place_window_blocks = 16384;
cetrafs_test_param(place_window_blocks, cetrafs_place_window_blocks, uint, 0644);
MODULE_PARM_DESC(place_window_blocks,
                 "TEST ONLY: offset placement's window, blocks of file kept in file order on the device (power of "
                 "two, 256-262144; default 16384 = 64 MiB)");

/* TEST ONLY: a window finds its stretch only in the groups this node
 * already owns, as first written (the control of tests/kernel/sparse_place.sh). */
static bool cetrafs_place_claim_off;
cetrafs_test_param(place_claim_off, cetrafs_place_claim_off, bool, 0644);
MODULE_PARM_DESC(place_claim_off, "TEST ONLY: offset placement never claims a group for a stretch");

atomic64_t cetrafs_place_hits = ATOMIC64_INIT(0);    /* units placed in their window's stretch */
atomic64_t cetrafs_place_new = ATOMIC64_INIT(0);     /* windows given a new stretch */
atomic64_t cetrafs_place_taken = ATOMIC64_INIT(0);   /* units whose place was taken: allocated as before */
atomic64_t cetrafs_place_nostretch = ATOMIC64_INIT(0); /* searches that found no free stretch, a pool claim included */
atomic64_t cetrafs_place_claims = ATOMIC64_INIT(0);    /* stretches found in a group claimed for them */

/*
 * A window with no stretch is remembered as such, with the jiffy it was
 * searched, and searched again after CETRAFS_PLACE_RETRY_SECS: never per
 * write (a search scans every owned group's bitmap), never for good
 * (space is freed, groups are released and claimed). Real bases are
 * device addresses, and jiffies_64 a count from boot: both far below
 * the marker bit.
 */
#define CETRAFS_PLACE_NONE (1ULL << 61)
#define CETRAFS_PLACE_RETRY_SECS 5

static u64 cetrafs_place_window(void)
{
    u32 w = READ_ONCE(cetrafs_place_window_blocks);

    return w >= 256 && w <= 262144 && is_power_of_2(w) ? w : 0;
}

/*
 * A free stretch of 'win' blocks in a group this node owns: the
 * allocator's current group first, then the others. The cursor is READ,
 * not picked: cetrafs_alloc_pick_bg() claims and waits -- for a release,
 * for a dead owner's group to be adopted, for a drain -- and this runs
 * under place_lock, where one such wait would stall every new window of
 * the mount. -EFBIG: no group held could hold a stretch this long at
 * all, so claiming one more like them is no use.
 */
static int cetrafs_place_scan_owned(struct super_block *sb, u64 win, u64 *out)
{
    u32 cur = cetrafs_sb_alloc_cursor(sb), b;
    bool fits = false;
    int ret;

    if (cetrafs_sb_bg_is_ours(sb, cur)) {
        ret = cetrafs_alloc_find_free_stretch(sb, cur, win, out);
        if (!ret)
            return 0;
        fits |= ret != -EFBIG;
    }
    for (b = cetrafs_sb_next_owned_bg(sb, 0); b != U32_MAX; b = cetrafs_sb_next_owned_bg(sb, b + 1)) {
        if (b != cur) {
            ret = cetrafs_alloc_find_free_stretch(sb, b, win, out);
            if (!ret)
                return 0;
            fits |= ret != -EFBIG;
        }
        cond_resched();
    }
    return fits ? -ENOSPC : -EFBIG;
}

/*
 * A free stretch for a new window: in the groups held, else in one
 * claimed for it (cetrafs_alloc_claim_for_run(): a free Block Group,
 * else one more Zone Group) and the held groups scanned again. Without the claim a node only ever placed windows in the groups
 * it started with: once their stretches were used, every new window's
 * units went to the cursor -- and the cursor then allocated inside the
 * stretches of the windows already placed, taking their places
 * (measured: 16,216 units of a 4-image fill found their place taken,
 * 1,179 were placed). Both claims fold concurrent callers into one
 * ('seen', -EAGAIN: another thread's claim since -- rescan). Never a
 * claim for a window no group held can fit (-EFBIG): every group is the
 * same size, and a claim would take a group nothing can be placed in.
 */
static int cetrafs_place_find_stretch(struct super_block *sb, u64 win, u64 *out)
{
    int seen = cetrafs_alloc_pool_claims(sb), ret;

    ret = cetrafs_place_scan_owned(sb, win, out);
    if (ret != -ENOSPC)
        return ret ? -ENOSPC : 0;
    if (READ_ONCE(cetrafs_place_claim_off))
        return -ENOSPC; /* TEST ONLY: see the parameter */
    ret = cetrafs_alloc_claim_for_run(sb, seen);
    if (ret)
        return ret;
    if (cetrafs_place_scan_owned(sb, win, out))
        return -ENOSPC;
    atomic64_inc(&cetrafs_place_claims);
    return 0;
}

/*
 * A unit in its window's stretch, at 'base'. A stretch in a group no
 * longer ours (released, handed back, fenced) is forgotten, and the
 * window's next unit searches again: kept, it sent every later unit of
 * the window to the cursor for as long as the inode stayed in memory.
 */
static int cetrafs_place_hit(struct inode *inode, u64 w, u64 base, u64 off, u32 unit, u64 *ulba)
{
    struct super_block *sb = inode->i_sb;
    int ret = cetrafs_alloc_data_run_at(sb, base + off, unit);
    u32 bg;

    if (ret) {
        atomic64_inc(&cetrafs_place_taken);
        if (cetrafs_bg_id_of_lba(sb, base, &bg) || !cetrafs_sb_bg_is_ours(sb, bg))
            cetrafs_inode_place_hint_clear(inode, w);
        return ret;
    }
    atomic64_inc(&cetrafs_place_hits);
    *ulba = base + off;
    return 0;
}

/* The window's hint: 1 and *base a stretch, 0 none (or a "no stretch"
 * mark old enough to search again), -ENOSPC searched a moment ago. */
static int cetrafs_place_hint(struct inode *inode, u64 w, u64 *base)
{
    if (!cetrafs_inode_place_hint_get(inode, w, base))
        return 0;
    if (!(*base & CETRAFS_PLACE_NONE))
        return 1;
    if (time_before64(get_jiffies_64(), (*base & ~CETRAFS_PLACE_NONE) + CETRAFS_PLACE_RETRY_SECS * HZ))
        return -ENOSPC;
    return 0;
}

/*
 * Place [ws, ws + unit) of 'inode' by its file offset: 0 with *ulba
 * allocated, or < 0 and nothing allocated -- the caller allocates as
 * before.
 *
 * A new window's search and its first allocation run under place_lock,
 * one window at a time on this mount. The stretch is not reserved: it is
 * only "fully free", and stops being so with the first unit allocated in
 * it. Between the two, a search for another window -- the same file's
 * next O_DIRECT write in flight, or another file's -- would find the
 * SAME stretch, and both windows would place their units in it, each
 * taking the other's places. (Not what the suite's taken places were:
 * those were the cursor's, cetrafs_alloc_find_free_stretch(). No test
 * isolates this window; the lock is from the argument.) Under the lock the hint is looked at
 * again: a concurrent first write of the same window found it set and
 * goes to it. A unit in a window already placed takes no lock -- it only
 * ever allocates its own offset, through the bitmap under alloc_mutex.
 */
static int cetrafs_place_run(struct inode *inode, u64 ws, u32 unit, u64 *ulba)
{
    struct super_block *sb = inode->i_sb;
    struct mutex *lock = &cetrafs_sb_pool_claim(sb)->place_lock;
    u64 win = cetrafs_place_window(), w, off, base = 0;
    int ret;

    if (!READ_ONCE(cetrafs_sparse_place) || !win || unit > win)
        return -EAGAIN;
    w = ws / win;
    off = ws - w * win;
    if (off + unit > win)
        return -EAGAIN; /* across a window's end: never asked by the callers below */
    ret = cetrafs_place_hint(inode, w, &base);
    if (ret)
        return ret < 0 ? ret : cetrafs_place_hit(inode, w, base, off, unit, ulba);
    if (mutex_lock_killable(lock))
        return -EINTR;
    ret = cetrafs_place_hint(inode, w, &base);
    if (ret) {
        mutex_unlock(lock);
        return ret < 0 ? ret : cetrafs_place_hit(inode, w, base, off, unit, ulba);
    }
    ret = cetrafs_place_find_stretch(sb, win, &base);
    if (ret) {
        if (ret != -EINTR) { /* EINTR: a write waiting on a signal, not "no stretch" */
            atomic64_inc(&cetrafs_place_nostretch);
            cetrafs_inode_place_hint_set(inode, w, CETRAFS_PLACE_NONE | get_jiffies_64());
        }
        mutex_unlock(lock);
        return ret;
    }
    /* Taken since the search: only by the cursor, which never holds the
     * lock; not remembered, searched again by the next unit. */
    ret = cetrafs_alloc_data_run_at(sb, base + off, unit);
    if (!ret) {
        cetrafs_inode_place_hint_set(inode, w, base);
        atomic64_inc(&cetrafs_place_new);
        *ulba = base + off;
    }
    mutex_unlock(lock);
    return ret;
}

/* A sparse unit (file.c, cetrafs_sparse_unit_alloc()): not zeroed here,
 * the caller zeroes it. A unit never crosses a window: both are aligned
 * powers of two, the window the larger. */
int cetrafs_place_unit(struct inode *inode, u64 ws, u32 unit, u64 *ulba)
{
    return cetrafs_place_run(inode, ws, unit, ulba);
}

/*
 * One block of a first write that does not take a unit -- the first
 * block of the file, or a write continuing where the last one ended
 * (cetrafs_sparse_unit_alloc() keeps those on the block path): placed
 * as a unit is, so a random fill whose writes happen to touch does not
 * leave pieces at the cursor. 'eligible': a regular file's data write
 * inside its size, as a unit's is (the caller's judgement).
 */
int cetrafs_place_block(struct inode *inode, u64 iblock, bool eligible, u64 *lba)
{
    if (!eligible)
        return -EAGAIN;
    return cetrafs_place_run(inode, iblock, 1, lba);
}
