// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * prezero.c -- a small per-mount stock of sparse units zeroed ahead of need.
 *
 * WHY. A first write into a sparse file's hole allocates the 512 KiB unit
 * around it, zeroes the unit on the device (WRITE ZEROES) and only then
 * names it in the file's map (cetrafs_sparse_unit_alloc(), file.c). The
 * zeroing is one device round trip in the WRITER's context -- about
 * 0.7 ms alone on an FC array, several ms when the array is busy -- and a
 * qemu image is written through one io_uring worker, so every guest write
 * behind a first write waits for it. Measured alone (fio, 4k random into a
 * new 8 GiB sparse file): 7,737 unit zeroings, 5.7 s of a 25 s window.
 *
 * WHAT. The background zeroes a few units ahead (prezero_units, 128 by
 * default: 64 MiB per mount at the 512 KiB unit) and a first write takes
 * one already zeroed. The unit size, the unit's alignment in the file and
 * every rule about it are unchanged: only WHEN the zeros are written moves,
 * and it moves EARLIER -- a unit is named by a file's map only after its
 * zeros completed, as before. Completed is not durable (rule 8); what
 * covers them is what covered the inline zeroing: the extent naming the
 * unit reaches the device only through a publish, and a publish flushes
 * the device cache first, unconditionally (the leaf a born-written append
 * edits is held back for a boundary). Zeros completed earlier are covered
 * by the same flush. The bitmap flush is NOT that cover: it flushes only
 * when it wrote a bitmap block, and may run while a refill's zeros are
 * still in flight.
 *
 * SAFETY OF A UNIT IN STOCK. It is bitmap-allocated and named by no file,
 * which is exactly what a leak looks like. So every batch is published on
 * the mount's reservation registry (scrub.c point 3) in the same
 * alloc_mutex section that sets its bits (cetrafs_alloc_data_run_resv()),
 * and its span covers the WHOLE batch until the batch ends. A write that
 * takes a unit also publishes it on its own span, and drops that only
 * after the unit is in the file's map (where the scrub's shadow overlay
 * sees it) or freed: at no instant is a unit allocated, unnamed and
 * unregistered. A taken unit covered twice is harmless; shrinking the
 * batch's span per take instead bumped the registry's sequence -- which
 * makes the scrub refuse its frees there -- once per first write. A free
 * goes before the unpublish: a registered free block is harmless, an
 * unregistered allocated one is the scrub's to take.
 *
 * A TAKE re-asks what an allocation asks: the mount is not stopped
 * (cetrafs_sb_is_fenced(): a node's lease lapses before any peer may call
 * it stale and adopt its groups) and the unit's group is still ours. So a
 * stock unit carries the guarantee an inline one has -- both true at the
 * moment it is allocated for the write -- and nothing more is claimed.
 *
 * DISK FULL, GROUPS EXHAUSTED. The stock never makes an allocation fail:
 *  - it is filled only from Block Groups this node already owns, and only
 *    from one keeping CETRAFS_PZ_MARGIN_UNITS units free beyond the batch:
 *    it never claims a group, never takes a group's last space, and never
 *    goes into an EMPTY group (which would stop its hand-back);
 *  - cetrafs_alloc_pick_bg() asks for the stock back (cetrafs_prezero_pressure())
 *    before it answers ENOSPC, with every owned group full: the stock is
 *    freed and the scan repeated. The ask waits for a refill in flight
 *    (refill_mutex), and a refill that started before it puts nothing in
 *    stock after it (pressure_seq), so no block it freed is taken back
 *    behind the allocation's back;
 *  - no refill for CETRAFS_PZ_PRESSURE_SECS after such an ask;
 *  - a stock nobody has used for prezero_idle_secs is freed, so it cannot
 *    pin a group or a Zone Group against its hand-back for long.
 * With nothing in stock a first write zeroes its unit inline, as before.
 *
 * FENCE, CRASH, UNMOUNT. The refill's zeroing is witnessed (a fresh read
 * of this node's fence row, as a discard's); allocation refuses on a
 * stopped mount, and so does a take (above). A stopped mount frees nothing at close: its units
 * stay allocated, named by nothing, for the scrub -- a leak, never a share.
 * A crash leaves the same. An unmount frees the stock after the heartbeat,
 * the scrub and defrag have stopped and before the final bitmap and
 * free-count flush (cetrafs_prezero_close(), from cetrafs_free_sb_info()).
 *
 * LIFETIME (rule 20). One delayed work per mount, queued only under 'lock'
 * after testing 'closed'; close sets 'closed' under that lock and then
 * cancels the work synchronously: nothing runs or queues after it.
 */

#include <linux/blkdev.h>
#include "kmod.h"

#define CETRAFS_PZ_BATCH_MAX 64U    /* units allocated in one go ... */
#define CETRAFS_PZ_ZERO_CHUNK_BLOCKS 1024U /* ... and zeroed as 4 MiB commands, all in flight together */
#define CETRAFS_PZ_MARGIN_UNITS 64U /* units a group keeps free beyond a batch */
#define CETRAFS_PZ_PRESSURE_SECS 30U
#define CETRAFS_PZ_UNITS_MAX 1024U

unsigned int cetrafs_prezero_units = 128;
module_param_named(prezero_units, cetrafs_prezero_units, uint, 0644);
MODULE_PARM_DESC(prezero_units,
                 "sparse units each mount keeps zeroed ahead of first writes (default 128, 0: off, at most 1024)");

unsigned int cetrafs_prezero_idle_secs = 300;
module_param_named(prezero_idle_secs, cetrafs_prezero_idle_secs, uint, 0644);
MODULE_PARM_DESC(prezero_idle_secs, "seconds an unused stock of zeroed units is kept before it is freed (default 300)");

/* TEST ONLY: an allocation out of space does not get the stock back (the
 * control of tests/kernel/prezero_full.sh). */
static bool cetrafs_prezero_no_pressure_drain;
cetrafs_test_param(prezero_no_pressure_drain, cetrafs_prezero_no_pressure_drain, bool, 0644);
MODULE_PARM_DESC(prezero_no_pressure_drain, "TEST ONLY: ENOSPC is answered with units still held in the zeroed stock");
/* TEST ONLY: unmount keeps the stock allocated (the control of
 * tests/kernel/prezero_unmount.sh). */
static bool cetrafs_prezero_keep_at_close;
cetrafs_test_param(prezero_keep_at_close, cetrafs_prezero_keep_at_close, bool, 0644);
MODULE_PARM_DESC(prezero_keep_at_close, "TEST ONLY: unmount leaves the zeroed stock allocated");
/* TEST ONLY: batches go unregistered (the control of
 * tests/kernel/prezero_scrub.sh: the scrub then frees them). */
static bool cetrafs_prezero_unregistered;
cetrafs_test_param(prezero_unregistered, cetrafs_prezero_unregistered, bool, 0644);
MODULE_PARM_DESC(prezero_unregistered, "TEST ONLY: zeroed-stock batches are not on the reservation registry");
/* TEST ONLY: batches are stocked without being zeroed (the control of
 * tests/kernel/prezero_basic.sh's zeros check). */
static bool cetrafs_prezero_skip_zero;
cetrafs_test_param(prezero_skip_zero, cetrafs_prezero_skip_zero, bool, 0644);
MODULE_PARM_DESC(prezero_skip_zero, "TEST ONLY: the zeroed stock is filled without zeroing");

atomic64_t cetrafs_prezero_taken = ATOMIC64_INIT(0);   /* first writes served from stock */
atomic64_t cetrafs_prezero_misses = ATOMIC64_INIT(0);  /* ... that found it empty */
atomic64_t cetrafs_prezero_refilled = ATOMIC64_INIT(0); /* units zeroed into stock */
atomic64_t cetrafs_prezero_zero_failed = ATOMIC64_INIT(0);
atomic64_t cetrafs_prezero_pressure_freed = ATOMIC64_INIT(0); /* units given back to an out-of-space allocation */
atomic64_t cetrafs_prezero_expired = ATOMIC64_INIT(0);        /* units freed unused after prezero_idle_secs */
atomic64_t cetrafs_prezero_close_freed = ATOMIC64_INIT(0);
atomic64_t cetrafs_prezero_left = ATOMIC64_INIT(0); /* units left allocated for the scrub (stopped, refused) */

struct cetrafs_pz_batch {
    struct list_head link;
    struct cetrafs_resv_span span; /* covers the whole batch, [lba, lba + n * unit) */
    u64 lba;
    u32 bg; /* the Block Group it was allocated from */
    u32 unit;
    u32 n;
    u32 next;
};

struct cetrafs_prezero {
    struct super_block *sb;
    spinlock_t lock;
    struct list_head batches; /* under 'lock' */
    u32 held;                 /* units in stock, under 'lock' */
    bool closed;              /* under 'lock': nothing queues, nothing stocks */
    bool off;                 /* the device refused WRITE ZEROES */
    u32 pressure_seq;         /* under 'lock': bumped by every pressure ask */
    unsigned long pressure_at; /* jiffies of the last ask; 0: none */
    unsigned long last_use;    /* jiffies of the last take or miss */
    struct mutex refill_mutex; /* held across ONE batch: allocate -> zero -> stock */
    struct delayed_work dwork;
};

static void cetrafs_pz_work(struct work_struct *w);

struct cetrafs_prezero *cetrafs_prezero_create(struct super_block *sb)
{
    struct cetrafs_prezero *p = kzalloc(sizeof(*p), GFP_KERNEL);

    if (!p)
        return NULL;
    p->sb = sb;
    spin_lock_init(&p->lock);
    INIT_LIST_HEAD(&p->batches);
    mutex_init(&p->refill_mutex);
    INIT_DELAYED_WORK(&p->dwork, cetrafs_pz_work);
    return p;
}

static u32 cetrafs_pz_target(void)
{
    return min(READ_ONCE(cetrafs_prezero_units), CETRAFS_PZ_UNITS_MAX);
}

/* The units still in 'b' go back to the allocator ('free_blocks'), or stay
 * allocated for the scrub; then the batch leaves the registry and memory.
 * Free BEFORE unpublish (see the top of the file). Outside 'lock'. */
static u32 cetrafs_pz_batch_end(struct super_block *sb, struct cetrafs_pz_batch *b, bool free_blocks)
{
    u32 left = b->n - b->next;

    if (left && (!free_blocks || cetrafs_free_data_extent(sb, b->lba + (u64) b->next * b->unit, left * b->unit)))
        atomic64_add(left, &cetrafs_prezero_left); /* stays allocated: the scrub's */
    cetrafs_resv_unpublish(sb, &b->span);
    kfree(b);
    return left;
}

/* Every batch out of stock and ended; the units they still held. */
static u32 cetrafs_pz_drain(struct cetrafs_prezero *p, bool free_blocks)
{
    LIST_HEAD(gone);
    struct cetrafs_pz_batch *b, *t;
    u32 n = 0;

    spin_lock(&p->lock);
    list_splice_init(&p->batches, &gone);
    p->held = 0;
    spin_unlock(&p->lock);
    list_for_each_entry_safe(b, t, &gone, link) {
        list_del(&b->link);
        n += cetrafs_pz_batch_end(p->sb, b, free_blocks);
    }
    return n;
}

/* Batches of a unit size no first write asks for any more, or in a group
 * no longer ours (freed to its owner's queue by the ordinary free). */
static void cetrafs_pz_drop_other_units(struct cetrafs_prezero *p, u32 unit)
{
    LIST_HEAD(gone);
    struct cetrafs_pz_batch *b, *t;

    spin_lock(&p->lock);
    list_for_each_entry_safe(b, t, &p->batches, link) {
        if (b->unit != unit || !cetrafs_sb_bg_is_ours(p->sb, b->bg)) {
            list_move(&b->link, &gone);
            p->held -= b->n - b->next;
        }
    }
    spin_unlock(&p->lock);
    list_for_each_entry_safe(b, t, &gone, link) {
        list_del(&b->link);
        cetrafs_pz_batch_end(p->sb, b, true);
    }
}

/* May the refill allocate now? */
static bool cetrafs_pz_may_refill(struct cetrafs_prezero *p)
{
    struct super_block *sb = p->sb;
    unsigned long at = READ_ONCE(p->pressure_at);

    if (READ_ONCE(p->off) || sb_rdonly(sb) || cetrafs_sb_is_fenced(sb) || !sb->s_bdev ||
        !bdev_write_zeroes_sectors(sb->s_bdev))
        return false;
    return !at || time_after(jiffies, at + CETRAFS_PZ_PRESSURE_SECS * HZ);
}

/*
 * One batch: 'n' units (or fewer) from the owned, non-empty Block Group
 * with the least free space that keeps the margin -- packing, as the
 * allocator does -- allocated and registered in one step. A group with
 * the free COUNT but no run a unit long (a fill leaves them so) gives
 * nothing, and the stock then ran dry exactly when first writes needed
 * it: the next fullest is tried, a few at most. Still never a claim
 * (DISK FULL above): a group from the pool is the first write's to take
 * (cetrafs_sparse_unit_pool()), and once it holds data the stock is cut
 * from it like any other.
 */
#define CETRAFS_PZ_GROUP_TRIES 4U

/* TEST ONLY: the stock is cut only from the one fullest held group, as
 * before (tests/kernel/sparse_unit_pool.sh's control). */
static bool cetrafs_prezero_one_group;
cetrafs_test_param(prezero_one_group, cetrafs_prezero_one_group, bool, 0644);
MODULE_PARM_DESC(prezero_one_group, "TEST ONLY: the zeroed stock is cut from the fullest held group only");

/* The held group with the least free space above 'floor' that can keep
 * 'n' units and the margin; U32_MAX if none. */
static u32 cetrafs_pz_pick(struct super_block *sb, u32 unit, u32 n, u64 floor, u64 *out_free)
{
    u64 best_free = U64_MAX;
    u32 g, best = U32_MAX;

    for (g = cetrafs_sb_next_owned_bg(sb, 0); g != U32_MAX; g = cetrafs_sb_next_owned_bg(sb, g + 1)) {
        u64 total, free;

        if (cetrafs_bg_data_block_stats(sb, g, &total, &free) || free >= total)
            continue; /* unreadable, or empty: left for its hand-back */
        if (free < (u64) unit * (n + CETRAFS_PZ_MARGIN_UNITS) || free <= floor)
            continue;
        if (free < best_free) {
            best_free = free;
            best = g;
        }
        cond_resched();
    }
    *out_free = best_free;
    return best;
}

/* As many of 'n' units as one run in 'g' holds, halving: 0 or an error. */
static int cetrafs_pz_cut(struct super_block *sb, struct cetrafs_pz_batch *b, u32 g, u32 unit, u32 n)
{
    u64 lba;
    int ret = -ENOSPC;

    for (; n; n /= 2) {
        ret = cetrafs_alloc_data_run_resv(sb, g, (u64) n * unit, &lba,
                                          READ_ONCE(cetrafs_prezero_unregistered) ? NULL : &b->span);
        if (ret != -ENOSPC)
            break;
    }
    if (!ret) {
        b->lba = lba;
        b->bg = g;
        b->n = n;
    }
    return ret;
}

static int cetrafs_pz_alloc_batch(struct cetrafs_prezero *p, u32 unit, u32 n, struct cetrafs_pz_batch **out)
{
    struct super_block *sb = p->sb;
    struct cetrafs_pz_batch *b;
    bool one = READ_ONCE(cetrafs_prezero_one_group);
    int ret = -ENOSPC;
    u64 floor = 0, free;
    u32 g, tries;

    b = kzalloc(sizeof(*b), GFP_NOFS);
    if (!b)
        return -ENOMEM;
    INIT_LIST_HEAD(&b->link);
    INIT_LIST_HEAD(&b->span.link);
    b->unit = unit;
    for (tries = 0; tries < (one ? 1 : CETRAFS_PZ_GROUP_TRIES); tries++) {
        g = cetrafs_pz_pick(sb, unit, n, floor, &free);
        if (g == U32_MAX)
            break;
        ret = cetrafs_pz_cut(sb, b, g, unit, n);
        if (ret != -ENOSPC)
            break;
        floor = free; /* the next fullest */
    }
    if (ret) {
        kfree(b);
        return ret;
    }
    *out = b;
    return 0;
}

static void cetrafs_pz_refill(struct cetrafs_prezero *p, u32 unit, u32 target)
{
    struct super_block *sb = p->sb;

    /* The mutex is held per batch, not across the refill: an allocation
     * out of space waits for one batch's zeroing at most. */
    for (;;) {
        struct cetrafs_pz_batch *b = NULL;
        u32 held, seq;
        bool closed;
        int ret;

        mutex_lock(&p->refill_mutex);
        spin_lock(&p->lock);
        held = p->held;
        closed = p->closed;
        seq = p->pressure_seq;
        spin_unlock(&p->lock);
        if (closed || held >= target || !cetrafs_pz_may_refill(p) ||
            cetrafs_pz_alloc_batch(p, unit, min(target - held, CETRAFS_PZ_BATCH_MAX), &b)) {
            mutex_unlock(&p->refill_mutex); /* no group with room to spare: first writes zero inline */
            break;
        }
        ret = READ_ONCE(cetrafs_prezero_skip_zero) ? 0 : cetrafs_zeroout_issue_split(sb, b->lba, (u64) b->n * unit, false, true,
                                                                                         max(CETRAFS_PZ_ZERO_CHUNK_BLOCKS, unit));
        if (ret) {
            atomic64_inc(&cetrafs_prezero_zero_failed);
            if (ret == -EOPNOTSUPP)
                WRITE_ONCE(p->off, true);
            /* Freed unless stopped -- a witnessed refusal is a stop. */
            cetrafs_pz_batch_end(sb, b, !cetrafs_sb_is_fenced(sb));
            mutex_unlock(&p->refill_mutex);
            break;
        }
        spin_lock(&p->lock);
        if (p->closed || p->pressure_seq != seq) {
            spin_unlock(&p->lock);
            cetrafs_pz_batch_end(sb, b, true); /* asked back while it was being zeroed */
            mutex_unlock(&p->refill_mutex);
            break;
        }
        list_add_tail(&b->link, &p->batches);
        p->held += b->n;
        spin_unlock(&p->lock);
        mutex_unlock(&p->refill_mutex);
        atomic64_add(b->n, &cetrafs_prezero_refilled);
        cond_resched();
    }
}

static void cetrafs_pz_work(struct work_struct *w)
{
    struct cetrafs_prezero *p = container_of(to_delayed_work(w), struct cetrafs_prezero, dwork);
    unsigned int idle = clamp(READ_ONCE(cetrafs_prezero_idle_secs), 1U, 86400U);
    u32 unit = cetrafs_sparse_unit_size(p->sb), target = cetrafs_pz_target();
    bool held;

    if (!unit || !target) {
        cetrafs_pz_drain(p, true); /* switched off, or no unit to stock */
        return;
    }
    cetrafs_pz_drop_other_units(p, unit);
    spin_lock(&p->lock);
    held = p->held;
    spin_unlock(&p->lock);
    if (held && time_after(jiffies, READ_ONCE(p->last_use) + (unsigned long) idle * HZ)) {
        atomic64_add(cetrafs_pz_drain(p, true), &cetrafs_prezero_expired);
        return;
    }
    if (time_after(jiffies, READ_ONCE(p->last_use) + (unsigned long) idle * HZ))
        return; /* nobody is writing first writes: do not stock */
    cetrafs_pz_refill(p, unit, target);
    /* Look again when the stock would expire; a take brings it forward. */
    spin_lock(&p->lock);
    if (!p->closed && p->held)
        queue_delayed_work(cetrafs_unbound_wq, &p->dwork, (unsigned long) idle * HZ + HZ);
    spin_unlock(&p->lock);
}

/* Under 'lock': run the refill soon, unless closing. */
static void cetrafs_pz_kick_locked(struct cetrafs_prezero *p)
{
    if (!p->closed)
        mod_delayed_work(cetrafs_unbound_wq, &p->dwork, 0);
}

/*
 * A first write wants a zeroed unit of 'unit' blocks. True: *lba is one,
 * published on 'hold' (which the caller unpublishes once the unit is in
 * its map, or freed). Never sleeps: the per-write cost is a spinlock.
 */
bool cetrafs_prezero_take(struct super_block *sb, u32 unit, u64 *lba, struct cetrafs_resv_span *hold)
{
    struct cetrafs_prezero *p = cetrafs_sb_prezero(sb);
    struct cetrafs_pz_batch *b, *emptied = NULL;
    bool got = false;

    if (!p || !cetrafs_pz_target())
        return false;
    /* What an allocation asks (see the top of the file); outside the
     * lock, since a lapsed lease queues the stop. */
    if (cetrafs_sb_is_fenced(sb))
        return false;
    spin_lock(&p->lock);
    WRITE_ONCE(p->last_use, jiffies);
    list_for_each_entry(b, &p->batches, link) {
        if (b->unit != unit || b->next >= b->n || !cetrafs_sb_bg_is_ours(sb, b->bg))
            continue; /* a group no longer ours: the worker drops the batch */
        *lba = b->lba + (u64) b->next * unit;
        cetrafs_resv_publish(sb, hold, *lba, unit); /* the batch's span still covers it too */
        b->next++;
        p->held--;
        if (b->next == b->n) {
            list_del_init(&b->link);
            emptied = b;
        }
        got = true;
        break;
    }
    /* Not on every take: under a first-write storm that would wake the
     * worker per write. Below half the target, or empty-handed. */
    if (!got || p->held < cetrafs_pz_target() / 2)
        cetrafs_pz_kick_locked(p);
    spin_unlock(&p->lock);
    if (emptied)
        cetrafs_pz_batch_end(sb, emptied, true); /* nothing left in it: unpublish (after the hold) and free the struct */
    atomic64_inc(got ? &cetrafs_prezero_taken : &cetrafs_prezero_misses);
    return got;
}

/*
 * An allocation found every owned group full (cetrafs_alloc_pick_bg()):
 * give the stock back. Waits for a refill in flight; one that started
 * before this stocks nothing after it. The units freed (0: none held).
 */
u32 cetrafs_prezero_pressure(struct super_block *sb)
{
    struct cetrafs_prezero *p = cetrafs_sb_prezero(sb);
    u32 n;

    if (!p || READ_ONCE(cetrafs_prezero_no_pressure_drain))
        return 0;
    spin_lock(&p->lock);
    p->pressure_seq++;
    WRITE_ONCE(p->pressure_at, jiffies ? jiffies : 1);
    spin_unlock(&p->lock);
    mutex_lock(&p->refill_mutex);
    n = cetrafs_pz_drain(p, true);
    mutex_unlock(&p->refill_mutex);
    atomic64_add(n, &cetrafs_prezero_pressure_freed);
    return n;
}

/*
 * The drain (rule 20), from cetrafs_free_sb_info() after the heartbeat,
 * the scrub and defrag have stopped and before the final flush: nothing
 * queues or runs after it. The stock is freed -- unless the mount is
 * stopped or read-only, which write nothing: then it stays allocated for
 * the scrub. Idempotent.
 */
void cetrafs_prezero_close(struct cetrafs_prezero *p)
{
    struct super_block *sb;
    bool keep;
    u32 n;

    if (!p)
        return;
    sb = p->sb;
    spin_lock(&p->lock);
    p->closed = true;
    spin_unlock(&p->lock);
    cancel_delayed_work_sync(&p->dwork);
    keep = cetrafs_sb_is_fenced(sb) || sb_rdonly(sb) || READ_ONCE(cetrafs_prezero_keep_at_close);
    n = cetrafs_pz_drain(p, !keep);
    if (!keep)
        atomic64_add(n, &cetrafs_prezero_close_freed);
}

void cetrafs_prezero_destroy(struct cetrafs_prezero *p)
{
    if (!p)
        return;
    cetrafs_prezero_close(p);
    kfree(p);
}

/* Units in stock on this mount (procfs). */
u32 cetrafs_prezero_held(struct super_block *sb)
{
    struct cetrafs_prezero *p = cetrafs_sb_prezero(sb);
    u32 n;

    if (!p)
        return 0;
    spin_lock(&p->lock);
    n = p->held;
    spin_unlock(&p->lock);
    return n;
}
