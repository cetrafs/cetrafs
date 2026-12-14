// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * discard.c -- UNMAP: giving freed space back to a thin LUN.
 *
 * Two ways in, one way out (cetrafs_discard_issue()):
 *
 *  - HAND-BACK. A Block Group that has gone empty is handed back to the
 *    unowned pool by the heartbeat (cetrafs_bg_release_empty()), usually
 *    within a tick of the delete that emptied it -- so most freed space
 *    leaves this node's ownership long before anyone runs fstrim, and a
 *    trim limited to owned Block Groups would never see it. The release
 *    therefore discards the whole data region at the one moment that is
 *    safest for it: the group already drained out of the allocator's
 *    reach, its bitmap already proven empty ON THE DEVICE, and nobody
 *    else able to claim it until the descriptor reads FREE. Space in the
 *    pool is then always space already given back. On by default where
 *    the device supports discard; `nodiscard` / the `discard` control
 *    turn it off. Budgeted per pass, in time and in size: a slow array
 *    defers the rest of the releases to the next tick instead of holding
 *    the heartbeat (which renews the lease) for as long as the array
 *    takes, and a fast one gets at most `handback_discard_mib` (controls)
 *    a beat instead of one burst the size of everything a delete freed.
 *
 *  - FITRIM (fstrim). For the space freed inside Block Groups that stay
 *    in use: a guest's TRIM punching holes in a VM image. Each free run
 *    of a Block Group this node owns is CLAIMED first -- bits set as an
 *    allocation sets them, held against the scrub and against every free
 *    path (cetrafs_trim_claim_next()) -- then discarded with no lock
 *    held, then given back. A Block Group that left this node mid-pass
 *    keeps the claimed bits set (a leak for the scrub), never has them
 *    cleared by us.
 *
 * Nothing in this module may ever rely on a discarded block reading
 * back as zero: arrays differ, and Linux dropped that guarantee. An
 * unwritten file range reads as zero because its extent is marked
 * uninitialised, never because of what the device returns.
 *
 * A device without discard is not an error anywhere but FITRIM, which
 * says -EOPNOTSUPP: the hand-back simply releases without one. A
 * discard the target REFUSED is counted and the blocks are freed
 * regardless -- discarding is best effort; freeing is not. One whose
 * outcome is unknown (a timeout, a path failure) may still execute, so
 * its blocks are not handed out: a FITRIM run stays allocated for the
 * scrub, a hand-back keeps its Block Group for a later tick
 * (cetrafs_discard_outcome_known()).
 *
 * docs/DISCARD-DESIGN.md.
 */
#include <linux/blkdev.h>
#include <linux/capability.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/jiffies.h>
#include <linux/sched/signal.h>
#include <linux/sort.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

#include "kmod.h"

/* A FITRIM claim is at most this many blocks (256 MiB): the cost of an
 * UNMAP is per command, not per byte, so big is cheap -- but the run is
 * out of the allocator's reach for as long as its discard takes, and on
 * a nearly full volume that is space a writer may be waiting for. */
#define CETRAFS_TRIM_MAX_RUN_BLOCKS (1ULL << 16)

/* How long one hand-back pass may spend starting discards. */
#define CETRAFS_HANDBACK_TRIM_BUDGET_MS 1000

atomic64_t cetrafs_discard_cmds = ATOMIC64_INIT(0);
atomic64_t cetrafs_discard_blocks = ATOMIC64_INIT(0);
atomic64_t cetrafs_discard_errors = ATOMIC64_INIT(0);
atomic64_t cetrafs_discard_refused = ATOMIC64_INIT(0);
atomic64_t cetrafs_discard_handback_bgs = ATOMIC64_INIT(0);
atomic64_t cetrafs_discard_handback_deferred = ATOMIC64_INIT(0); /* over budget */
atomic64_t cetrafs_discard_handback_unknown = ATOMIC64_INIT(0);  /* outcome unknown: kept */
atomic64_t cetrafs_discard_handback_capped = ATOMIC64_INIT(0);   /* of those, by the size cap */

/* TEST ONLY: hold a claimed run this long before its discard, so a
 * writer allocates while the UNMAP is still to come
 * (tests/kernel/fstrim_claim.sh). */
static unsigned int cetrafs_trim_discard_stall_ms;
cetrafs_test_param(trim_discard_stall_ms, cetrafs_trim_discard_stall_ms, uint, 0644);
MODULE_PARM_DESC(trim_discard_stall_ms, "TEST ONLY: pause between a FITRIM claim and its discard");

/* TEST ONLY: FITRIM skips the unowned pool, as it did before it had a
 * pool pass -- the negative control of tests/kernel/fstrim_pool.sh. */
static bool cetrafs_fitrim_skip_pool;
cetrafs_test_param(fitrim_skip_pool, cetrafs_fitrim_skip_pool, bool, 0644);
MODULE_PARM_DESC(fitrim_skip_pool, "TEST ONLY: FITRIM leaves the unowned Block Group pool alone");

/* TEST ONLY: aim the next FITRIM discard at the Block Group's own
 * bitmap instead of its run -- the negative control for the range check
 * below (tests/kernel/fstrim.sh). One-shot. */
static bool cetrafs_discard_aim_at_bitmap;
cetrafs_test_param(discard_aim_at_bitmap, cetrafs_discard_aim_at_bitmap, bool, 0644);
MODULE_PARM_DESC(discard_aim_at_bitmap, "TEST ONLY: point the next FITRIM discard at metadata, once");

/* TEST ONLY: one hand-back pass's budget, in ms (0: the default). */
static unsigned int cetrafs_handback_budget_ms;
cetrafs_test_param(handback_budget_ms, cetrafs_handback_budget_ms, uint, 0644);
MODULE_PARM_DESC(handback_budget_ms, "TEST ONLY: the hand-back discard budget per pass, in ms");

/* TEST ONLY: the next discards fail as a transport error would, with no
 * command sent -- an outcome the caller cannot know
 * (tests/kernel/discard_unknown_outcome.sh). A count, decremented per
 * discard. */
static unsigned int cetrafs_discard_fail_unknown;
cetrafs_test_param(discard_fail_unknown, cetrafs_discard_fail_unknown, uint, 0644);
MODULE_PARM_DESC(discard_fail_unknown, "TEST ONLY: fail this many discards with -EIO, as a transport error");

/* TEST ONLY: the next discards are refused as a target refuses one
 * (-EREMOTEIO, BLK_STS_TARGET): a failure whose outcome IS known -- the
 * contrast to discard_fail_unknown. A count. */
static unsigned int cetrafs_discard_fail_definite;
cetrafs_test_param(discard_fail_definite, cetrafs_discard_fail_definite, uint, 0644);
MODULE_PARM_DESC(discard_fail_definite, "TEST ONLY: refuse this many discards with -EREMOTEIO, as a target would");

/*
 * Did a failed discard certainly NOT execute? Only when the request
 * never left the host or the target answered it: refused by our own
 * range check (-EUCLEAN), unsupported, invalid, or refused by the target
 * (BLK_STS_NOTSUPP, _INVAL, _TARGET) -- or never sent because this
 * mount is fenced (-ESHUTDOWN: cetrafs_discard_issue()'s own answer; no
 * BLK_STS_ maps to it, so the device cannot give it). Anything
 * else -- a timeout, a transport or path failure, a plain I/O error --
 * may be a command the array has, or will, run anyway, and an UNMAP that
 * lands after the blocks were handed out destroys the new data (class
 * 30). Those are treated as "it will still happen".
 */
static bool cetrafs_discard_outcome_known(int err)
{
    return !err || err == -EUCLEAN || err == -EOPNOTSUPP || err == -EINVAL || err == -EREMOTEIO ||
           err == -ESHUTDOWN;
}

bool cetrafs_discard_supported(struct super_block *sb)
{
    return sb->s_bdev && bdev_max_discard_sectors(sb->s_bdev) != 0;
}

/* The range check both issuers make: [lba, +count) inside the data
 * region of Block Group bg_id, both ends resolving to it. */
static int cetrafs_issue_range_ok(struct super_block *sb, const char *what, u32 bg_id, u64 lba, u64 count)
{
    u64 data_start, data_count;
    u32 owner, first_bg, last_bg;
    int ret;

    ret = cetrafs_bg_data_region(sb, bg_id, &data_start, &data_count, &owner);
    if (ret)
        return ret;
    if (lba < data_start || lba + count > data_start + data_count || lba + count < lba ||
        cetrafs_bg_id_of_lba(sb, lba, &first_bg) || cetrafs_bg_id_of_lba(sb, lba + count - 1, &last_bg) ||
        first_bg != bg_id || last_bg != bg_id) {
        atomic64_inc(&cetrafs_discard_refused);
        pr_err("%s: %s [%llu +%llu) is not inside BG %u's data region [%llu +%llu) -- refused\n", sb->s_id, what,
               (unsigned long long) lba, (unsigned long long) count, bg_id, (unsigned long long) data_start,
               (unsigned long long) data_count);
        return -EUCLEAN;
    }
    return 0;
}

/* TEST ONLY: every discard pauses this long before it is sent, so a
 * suite can look at the device while one is about to go out
 * (tests/kernel/discard_hold_durable_first.sh). */
static unsigned int cetrafs_discard_issue_stall_ms;
cetrafs_test_param(discard_issue_stall_ms, cetrafs_discard_issue_stall_ms, uint, 0644);
MODULE_PARM_DESC(discard_issue_stall_ms, "TEST ONLY: pause before every discard is sent");

/* TEST ONLY: a discard goes out without the cache flush ahead of it, as
 * before audit 2026-11-15 BC-42 (tests/crash/discard_after_flush.sh). */
static bool cetrafs_discard_flush_off;
cetrafs_test_param(discard_flush_off, cetrafs_discard_flush_off, bool, 0644);
MODULE_PARM_DESC(discard_flush_off, "TEST ONLY: send a discard without flushing the device cache first");

/*
 * The one place a discard reaches the device. The range must lie inside
 * the data region of the Block Group it names, resolved again from the
 * LBA and from the descriptor (cetrafs_issue_range_ok()) -- not taken
 * from the caller: a discard is a write of nothing, and aimed at the
 * superblock, a table, the registry, a journal, a queue or a Block
 * Group's own header and bitmap it destroys the volume for every node.
 * Refused loudly, never clipped: a caller computing such a range is
 * wrong about something else too.
 */
static int cetrafs_discard_issue(struct super_block *sb, u32 bg_id, u64 lba, u64 count)
{
    int ret;

    if (!count)
        return 0;
    if (READ_ONCE(cetrafs_discard_issue_stall_ms)) {
        pr_info("%s: discard [%llu +%llu) of BG %u: pausing %u ms before it is sent (test)\n", sb->s_id,
                (unsigned long long) lba, (unsigned long long) count, bg_id, cetrafs_discard_issue_stall_ms);
        msleep(READ_ONCE(cetrafs_discard_issue_stall_ms));
    }
    /* Fenced: nothing is sent, and -ESHUTDOWN says so -- -EIO read as
     * "may still land", kept the run allocated and synced its hold on
     * a mount that refuses the write, which stopped it over a discard
     * that never left the host (N-38). */
    if (cetrafs_sb_fence_witnessed(sb)) /* the device's word, not only the clock's (B-18) */
        return -ESHUTDOWN;
    ret = cetrafs_issue_range_ok(sb, "discard", bg_id, lba, count);
    if (ret)
        return ret;
    /*
     * Every write this discard depends on, made durable first. A discard
     * takes effect on the device at once; the writes before it -- the
     * record publish that let the blocks go, the frees, a trim's hold,
     * a hand-back's pending flag -- only COMPLETED, and on a volatile
     * cache a power cut can lose them while the UNMAP stands: the record
     * the device keeps still names blocks that now read as zeros, the
     * state neither before nor after the operation (audit 2026-11-15
     * BC-42, rule 21). One flush per command, beside an UNMAP that
     * costs as much. Failed: nothing is sent, which is a known outcome.
     */
    if (!READ_ONCE(cetrafs_discard_flush_off)) {
        ret = cetrafs_publish_flush(sb, CETRAFS_FL_DISCARD);
        if (ret) {
            pr_warn_ratelimited("%s: discard [%llu +%llu) not sent: the cache flush ahead of it failed (%d)\n",
                                sb->s_id, (unsigned long long) lba, (unsigned long long) count, ret);
            return -EREMOTEIO;
        }
    }

    if (READ_ONCE(cetrafs_discard_fail_unknown) || READ_ONCE(cetrafs_discard_fail_definite)) {
        unsigned int n = READ_ONCE(cetrafs_discard_fail_unknown);

        ret = 0; /* test-only, both; see the parameters */
        if (n && cmpxchg(&cetrafs_discard_fail_unknown, n, n - 1) == n)
            ret = -EIO;
        n = READ_ONCE(cetrafs_discard_fail_definite);
        if (!ret && n && cmpxchg(&cetrafs_discard_fail_definite, n, n - 1) == n)
            ret = -EREMOTEIO;
        if (ret)
            goto failed;
    }
    /* Again, after the cache flush above (seconds on a SAN): a lease that
     * ran out in it must not see the UNMAP go (audit BC-8). */
    if (cetrafs_sb_is_fenced(sb))
        return -ESHUTDOWN; /* not sent, as above */
    ret = blkdev_issue_discard(sb->s_bdev, (sector_t) lba * (CETRAFS_BLOCK_SIZE >> SECTOR_SHIFT),
                               (sector_t) count * (CETRAFS_BLOCK_SIZE >> SECTOR_SHIFT), GFP_NOFS);
failed:
    if (ret) {
        atomic64_inc(&cetrafs_discard_errors);
        pr_warn_ratelimited("%s: discard [%llu +%llu) failed (%d) -- the blocks are freed regardless\n", sb->s_id,
                            (unsigned long long) lba, (unsigned long long) count, ret);
        return ret;
    }
    atomic64_inc(&cetrafs_discard_cmds);
    atomic64_add((s64) count, &cetrafs_discard_blocks);
    return 0;
}

/*
 * Ask the device whether it refuses writes for space: a failed O_DIRECT
 * write's completion, whose own status the old O_DIRECT code flattened
 * to EIO (audit BM-15, cetrafs_dio_nospc_probe()). Returns -ENOSPC when
 * the device refused a probe for space, 0 when it did not say so.
 *
 * WHERE it asks (F-57). A thin pool provisions whole chunks (dm-thin
 * 64 KiB and up, arrays 16 KiB to tens of MiB), so a probe in a chunk
 * that holds live data -- the head of a free run is, by construction,
 * right after a live block -- is taken while the pool is full. The probe
 * claims a free run as FITRIM does and writes whole chunks inside it (the
 * device's discard granularity, at least 64 KiB), from the claim's tail
 * back: nothing live shares them.
 *
 * WHAT a taken write means (F-59). Space freed without a discard (a
 * deleted image before FITRIM) is provisioned too, so a taken probe says
 * little -- and a discard of it hands the pool a chunk that the very
 * next probe write may be given. So no write follows a discard of ours
 * before the verdict: the chunks of one claim are written, the verdict
 * taken, and only then are the taken ones discarded, giving back what the
 * probe provisioned. The next group, if any, writes as many more chunks
 * as those discards handed back, so the space this probe freed cannot
 * answer it. Up to CETRAFS_SPACE_PROBE_WRITES writes in all.
 *
 * WHO asks (F-58). A full pool fails every write in flight at once, and
 * a VM has dozens: one probe runs at a time and every failure that waited
 * for it takes its answer; an ENOSPC under a second old answers at once.
 * The probe waits for trim_mutex rather than give up, and its holders
 * let it in between steps (cetrafs_trim_yield()): a FITRIM pass between
 * two runs of its own groups and between two pool groups, the
 * inline-discard worker between two queued ranges. The wait is one such
 * step -- one run, one pool group's trim, or one range -- never a pass.
 *
 * FITRIM's protocol throughout (cetrafs_trim_claim_next(),
 * cetrafs_trim_hold_durable(), cetrafs_trim_release()): the run's bits
 * are set and durable before anything is written or discarded, a crash
 * leaks at most the run, and a discard whose outcome is unknown keeps it.
 */
#define CETRAFS_SPACE_PROBE_WRITES 16
#define CETRAFS_SPACE_PROBE_FIRST 3     /* chunks written in the first claim */
#define CETRAFS_SPACE_PROBE_SPAN 8192   /* blocks claimed per probe: 32 MiB */

static bool cetrafs_space_probe_at_head; /* TEST ONLY: see the parameter */
cetrafs_test_param(space_probe_at_head, cetrafs_space_probe_at_head, bool, 0644);
MODULE_PARM_DESC(space_probe_at_head,
                 "TEST ONLY: the space probe writes the head of one free run, no discard (BM-15 before F-57)");

static bool cetrafs_space_probe_unshared; /* TEST ONLY: see the parameter */
cetrafs_test_param(space_probe_unshared, cetrafs_space_probe_unshared, bool, 0644);
MODULE_PARM_DESC(space_probe_unshared,
                 "TEST ONLY: a failure that finds a probe or a FITRIM running answers EIO, as 8e0f890 did (F-58)");

static bool cetrafs_space_probe_owed_off; /* TEST ONLY: see the parameter */
cetrafs_test_param(space_probe_owed_off, cetrafs_space_probe_owed_off, bool, 0644);
MODULE_PARM_DESC(space_probe_owed_off,
                 "TEST ONLY: the next group writes no more chunks than the first, whatever the discards gave back (F-59)");

static bool cetrafs_space_probe_flush; /* TEST ONLY: see the parameter */
cetrafs_test_param(space_probe_flush, cetrafs_space_probe_flush, bool, 0644);
MODULE_PARM_DESC(space_probe_flush,
                 "TEST ONLY: a cache flush after the probe's discards, as a guest's flush would commit them (F-59)");

static unsigned int cetrafs_space_probe_stall_ms; /* TEST ONLY: see the parameter */
cetrafs_test_param(space_probe_stall_ms, cetrafs_space_probe_stall_ms, uint, 0644);
MODULE_PARM_DESC(space_probe_stall_ms,
                 "TEST ONLY: a space probe takes this much longer, as on a slow SAN, so failures meet it running (F-58)");

static bool cetrafs_space_probe_seen_late; /* TEST ONLY: see the parameter */
cetrafs_test_param(space_probe_seen_late, cetrafs_space_probe_seen_late, bool, 0644);
MODULE_PARM_DESC(space_probe_seen_late,
                 "TEST ONLY: a failing write reads the shared verdict before the probe count, as before");
static unsigned int cetrafs_space_probe_seen_gap_ms; /* TEST ONLY: see the parameter */
cetrafs_test_param(space_probe_seen_gap_ms, cetrafs_space_probe_seen_gap_ms, uint, 0644);
MODULE_PARM_DESC(space_probe_seen_gap_ms,
                 "TEST ONLY: a failing write that finds a probe running waits this long between reading the verdict and the probe count");

static int cetrafs_space_probe_write(struct super_block *sb, u64 lba)
{
    struct page *page = alloc_page(GFP_NOFS);
    struct bio *bio;
    int ret;

    if (!page)
        return -ENOMEM;
    /* not zeros: an array that detects them would not allocate */
    memset(page_address(page), 0xc5, PAGE_SIZE);
    bio = bio_alloc(sb->s_bdev, 1, REQ_OP_WRITE | REQ_SYNC, GFP_NOFS);
    bio->bi_iter.bi_sector = lba * (CETRAFS_BLOCK_SIZE >> SECTOR_SHIFT);
    __bio_add_page(bio, page, CETRAFS_BLOCK_SIZE, 0);
    ret = submit_bio_wait(bio);
    bio_put(bio);
    __free_page(page);
    return ret;
}

/*
 * Between two runs, a holder of trim_mutex lets a waiting space probe
 * have it (F-58): unlock, wait until the probe holds it, take it back --
 * uninterruptibly, so the holder's own unlock stays balanced; the probe
 * holds it for a handful of writes. Holds no claim across it: callers
 * yield only between a release and the next claim.
 */
static void cetrafs_trim_yield(struct super_block *sb)
{
    struct cetrafs_space_probe_state *ps = cetrafs_sb_space_probe(sb);

    if (!atomic_read(&ps->trim_yield))
        return;
    mutex_unlock(cetrafs_sb_trim_mutex(sb));
    wait_var_event(&ps->trim_yield, !atomic_read(&ps->trim_yield));
    mutex_lock(cetrafs_sb_trim_mutex(sb));
}

/* Under trim_mutex: the probe proper. */
static int __cetrafs_space_probe(struct super_block *sb, unsigned int *tries)
{
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    bool at_head = READ_ONCE(cetrafs_space_probe_at_head);
    bool discard = !at_head && cetrafs_discard_supported(sb);
    unsigned int owed = 0; /* chunks our own discards handed the pool */
    u64 gran, off, need;
    u32 b, nbg;
    int ret = 0;

    gran = max_t(u64, DIV_ROUND_UP((u64) bdev_discard_granularity(sb->s_bdev), CETRAFS_BLOCK_SIZE),
                 SZ_64K / CETRAFS_BLOCK_SIZE);
    off = ((u64) bdev_discard_alignment(sb->s_bdev) / CETRAFS_BLOCK_SIZE) % gran;
    need = at_head ? 1 : 2 * gran - 1; /* the least run that holds one whole aligned chunk */
    nbg = le32_to_cpu(raw_sb->block_group_count);
    for (b = 0; b < nbg && *tries < CETRAFS_SPACE_PROBE_WRITES; b++) {
        struct cetrafs_trim_run run = {.span = {.link = LIST_HEAD_INIT(run.span.link)}};
        u64 taken[CETRAFS_SPACE_PROBE_WRITES];
        u64 cursor = 0, first = 0, nchunks = 1, want, step, j;
        unsigned int n = 0;
        bool keep = false;
        int rc, w = 0;

        if (!cetrafs_sb_bg_is_ours(sb, b))
            continue;
        rc = cetrafs_trim_claim_next(sb, b, &cursor, need, max_t(u64, need, CETRAFS_SPACE_PROBE_SPAN), &run);
        if (rc == -ENOSPC || rc == -EAGAIN || rc == -EPERM)
            continue; /* no run that long here, or not ours any more */
        if (rc)
            break;
        if (!at_head) {
            first = DIV64_U64_ROUND_UP(run.lba + gran - off, gran) * gran + off - gran;
            nchunks = (run.lba + run.count - first) / gran; /* >= 1: the run is 2 * gran - 1 long */
        }
        rc = cetrafs_trim_hold_durable(sb, &run);
        if (rc) {
            cetrafs_trim_release(sb, &run, false); /* nothing written */
            break;
        }
        /* As many as our discards gave back, and some: those cannot answer. */
        want = at_head ? 1 : CETRAFS_SPACE_PROBE_FIRST + (READ_ONCE(cetrafs_space_probe_owed_off) ? 0 : owed);
        want = min3(want, nchunks, (u64) (CETRAFS_SPACE_PROBE_WRITES - *tries));
        step = max_t(u64, nchunks / want, 1);
        for (j = 0; j < want; j++) {
            u64 lba = at_head ? run.lba : first + (nchunks - 1 - j * step) * gran; /* from the tail back */

            (*tries)++;
            w = cetrafs_space_probe_write(sb, lba);
            if (w)
                break;
            taken[n++] = lba;
        }
        /* The verdict is in: now give back what the probe provisioned. */
        for (j = 0; discard && j < n; j++) {
            int d = cetrafs_discard_issue(sb, b, taken[j], gran);

            if (!d)
                owed++;
            else if (!cetrafs_discard_outcome_known(d))
                keep = true;
        }
        if (discard && n && READ_ONCE(cetrafs_space_probe_flush))
            cetrafs_issue_flush(sb, CETRAFS_FL_OTHER); /* test-only: as a guest flush commits them */
        cetrafs_trim_release(sb, &run, keep);
        if (w) {
            ret = w == -ENOSPC ? w : 0; /* any other failure says nothing about space */
            break;
        }
        if (at_head)
            break; /* one write, as before F-57 */
    }
    return ret;
}

int cetrafs_discard_space_probe(struct super_block *sb, unsigned int *tries)
{
    struct cetrafs_space_probe_state *ps = cetrafs_sb_space_probe(sb);
    bool unshared = READ_ONCE(cetrafs_space_probe_unshared); /* test-only: 8e0f890, no answer shared */
    unsigned long at;
    u64 seen;
    int ret;

    *tries = 0;
    if (!cetrafs_sb_raw(sb) || cetrafs_sb_is_fenced(sb))
        return 0;
    /*
     * Which probe this failure has seen, sampled BEFORE the verdict: a
     * probe that ends between the two is then either the verdict read
     * below or a done count that moved by the time the mutex is ours.
     * Sampled after (as it was), a failure could read the verdict just
     * before a probe published it and the count just after, take
     * neither, and run its own probe into the chunks the finished one
     * had just given back -- "space", so the write failed EIO while 30
     * others failed ENOSPC (dio_thin_nospc 6).
     */
    if (unlikely(READ_ONCE(cetrafs_space_probe_seen_late))) {
        /* TEST ONLY: the old order, verdict first (see the parameter). */
        at = READ_ONCE(ps->at);
        if (READ_ONCE(ps->verdict) == -ENOSPC && time_before(jiffies, at + HZ) && !unshared)
            return -ENOSPC;
        if (READ_ONCE(cetrafs_space_probe_seen_gap_ms) && mutex_is_locked(&ps->mutex))
            msleep(READ_ONCE(cetrafs_space_probe_seen_gap_ms));
        seen = READ_ONCE(ps->done);
    } else {
        seen = READ_ONCE(ps->done);
        smp_rmb(); /* pairs with the smp_wmb() before done moves */
        if (READ_ONCE(cetrafs_space_probe_seen_gap_ms) && mutex_is_locked(&ps->mutex))
            msleep(READ_ONCE(cetrafs_space_probe_seen_gap_ms)); /* test-only; see the parameter */
        /* A refusal found under a second ago answers every write failing now. */
        at = READ_ONCE(ps->at);
        if (READ_ONCE(ps->verdict) == -ENOSPC && time_before(jiffies, at + HZ) && !unshared)
            return -ENOSPC;
    }
    if (unshared) {
        if (!mutex_trylock(&ps->mutex))
            return 0; /* test-only: 8e0f890's answer to a probe already running */
    } else {
        mutex_lock(&ps->mutex);
    }
    if (!unshared && ps->done != seen) {
        ret = ps->verdict; /* a probe finished while this failure waited: its answer */
        mutex_unlock(&ps->mutex);
        return ret;
    }
    if (unshared) {
        if (!mutex_trylock(cetrafs_sb_trim_mutex(sb))) {
            mutex_unlock(&ps->mutex);
            return 0; /* test-only: 8e0f890's answer to a FITRIM in progress */
        }
    } else {
        atomic_inc(&ps->trim_yield);
        mutex_lock(cetrafs_sb_trim_mutex(sb));
        atomic_dec(&ps->trim_yield);
        wake_up_var(&ps->trim_yield);
    }
    if (READ_ONCE(cetrafs_space_probe_stall_ms))
        msleep(READ_ONCE(cetrafs_space_probe_stall_ms)); /* test-only; see the parameter */
    ret = __cetrafs_space_probe(sb, tries);
    mutex_unlock(cetrafs_sb_trim_mutex(sb));
    WRITE_ONCE(ps->verdict, ret);
    WRITE_ONCE(ps->at, jiffies);
    smp_wmb(); /* the verdict before the count a waiter compares */
    WRITE_ONCE(ps->done, ps->done + 1);
    mutex_unlock(&ps->mutex);
    return ret;
}

/*
 * The device zeroes [lba, +count) in place (REQ_OP_WRITE_ZEROES), for
 * ZERO_RANGE (cetrafs_zero_range_inplace()). A write of zeros is as
 * destructive as a discard when it is aimed wrong, and with unmap
 * allowed it IS a discard on a thin array, so it goes through the same
 * range check: the run must lie inside one Block Group's data region,
 * resolved here from the LBA (class 50). The caller gives a run of one
 * extent; an extent never crosses a group, so a run that does is refused
 * as -EUCLEAN, never split. -EOPNOTSUPP: the device cannot zero in place.
 *
 * !witness skips the device read of our row (B-18) and asks the clock
 * only: for zeros inside a file's own extent, never unmapping -- a
 * convert's widening (file.c cetrafs_convert_zero()). Those land next to
 * the write being converted, which went out unwitnessed itself, so the
 * read guards nothing the data write does not already risk; it cost a
 * device round trip per converting write, under the witness mutex, in
 * the O_DIRECT completion.
 */
int cetrafs_zeroout_issue(struct super_block *sb, u64 lba, u64 count, bool unmap, bool witness)
{
    return cetrafs_zeroout_issue_split(sb, lba, count, unmap, witness, count);
}

/*
 * cetrafs_zeroout_issue(), with the run sent as commands of at most
 * 'chunk' blocks ALL IN FLIGHT AT ONCE, waited for together: a run the
 * device would take as one or two large commands is spread over its
 * queues and paths instead (the prezero refill, prezero.c). Same checks,
 * once, over the whole run; the first error any piece reports is the
 * answer, after every piece already sent has completed.
 */
int cetrafs_zeroout_issue_split(struct super_block *sb, u64 lba, u64 count, bool unmap, bool witness, u64 chunk)
{
    struct bio *bio = NULL;
    u64 done;
    u32 bg_id;
    int ret = 0, wret;

    if (!count)
        return 0;
    if (witness ? cetrafs_sb_fence_witnessed(sb) /* B-18, as a discard's */ : cetrafs_sb_is_fenced(sb))
        return -EIO;
    if (cetrafs_bg_id_of_lba(sb, lba, &bg_id))
        return -EUCLEAN;
    ret = cetrafs_issue_range_ok(sb, "zeroout", bg_id, lba, count);
    if (ret)
        return ret;
    if (!chunk || chunk >= count)
        return blkdev_issue_zeroout(sb->s_bdev, (sector_t) lba * (CETRAFS_BLOCK_SIZE >> SECTOR_SHIFT),
                                    (sector_t) count * (CETRAFS_BLOCK_SIZE >> SECTOR_SHIFT), GFP_NOFS,
                                    BLKDEV_ZERO_NOFALLBACK | (unmap ? 0 : BLKDEV_ZERO_NOUNMAP));
    for (done = 0; done < count && !ret; done += chunk)
        ret = __blkdev_issue_zeroout(sb->s_bdev, (sector_t) (lba + done) * (CETRAFS_BLOCK_SIZE >> SECTOR_SHIFT),
                                     (sector_t) min(chunk, count - done) * (CETRAFS_BLOCK_SIZE >> SECTOR_SHIFT),
                                     GFP_NOFS, &bio, BLKDEV_ZERO_NOFALLBACK | (unmap ? 0 : BLKDEV_ZERO_NOUNMAP));
    if (bio) {
        /* Wait for what was sent even when a later piece failed to start:
         * nothing of this run may still be in flight when we return. */
        wret = submit_bio_wait(bio);
        bio_put(bio);
        if (!ret)
            ret = wret;
    }
    return ret;
}

/*
 * A batch of zeroings sent together and waited for once: the batched
 * O_DIRECT completion (file.c cetrafs_dio_cv_batch()) zeroes the units of
 * every write in its batch this way, so the device works on them in
 * parallel instead of one round trip after another under the file's
 * invalidate_lock. Each run is checked as cetrafs_zeroout_issue() checks
 * it (class 50): inside one Block Group's data region, never unmapping.
 * The first error is kept and every later add refuses; the wait still
 * waits for everything already sent, so nothing of the batch is in
 * flight once it returns.
 */
int cetrafs_zeroout_batch_add(struct super_block *sb, struct cetrafs_zero_batch *zb, u64 lba, u64 count,
                              bool witness)
{
    u32 bg_id;
    int ret;

    if (zb->ret || !count)
        return zb->ret;
    if (witness ? cetrafs_sb_fence_witnessed(sb) : cetrafs_sb_is_fenced(sb))
        ret = -EIO;
    else if (cetrafs_bg_id_of_lba(sb, lba, &bg_id))
        ret = -EUCLEAN;
    else
        ret = cetrafs_issue_range_ok(sb, "zeroout", bg_id, lba, count);
    if (!ret)
        ret = __blkdev_issue_zeroout(sb->s_bdev, (sector_t) lba * (CETRAFS_BLOCK_SIZE >> SECTOR_SHIFT),
                                     (sector_t) count * (CETRAFS_BLOCK_SIZE >> SECTOR_SHIFT), GFP_NOFS, &zb->bio,
                                     BLKDEV_ZERO_NOFALLBACK | BLKDEV_ZERO_NOUNMAP);
    if (!ret)
        zb->runs++;
    zb->ret = ret;
    return ret;
}

int cetrafs_zeroout_batch_wait(struct cetrafs_zero_batch *zb)
{
    if (zb->bio) {
        int wret = submit_bio_wait(zb->bio);

        bio_put(zb->bio);
        zb->bio = NULL;
        if (!zb->ret)
            zb->ret = wret;
    }
    return zb->ret;
}

/* Would cetrafs_discard_handback(pending=false) send anything? */
bool cetrafs_discard_handback_would_send(struct super_block *sb, bool force)
{
    return (force || cetrafs_sb_discard_enabled(sb)) && cetrafs_discard_supported(sb) && !cetrafs_sb_is_fenced(sb);
}

/* TEST ONLY: the budget is tested only by the discard itself, after the
 * group's drain, scan and flag swaps, as before audit 2026-11-22 N-37
 * (tests/kernel/handback_budget_first.sh). */
static bool cetrafs_handback_budget_late;
cetrafs_test_param(handback_budget_late, cetrafs_handback_budget_late, bool, 0644);
MODULE_PARM_DESC(handback_budget_late, "TEST ONLY: test the hand-back budget only after a group's release work");

/* Is the pass over either budget? Its first group never is: each pass
 * makes progress, however large one group is. */
static bool cetrafs_handback_over(struct super_block *sb, struct cetrafs_handback_pass *pass)
{
    unsigned int budget = READ_ONCE(cetrafs_handback_budget_ms);
    u64 cap = (u64) cetrafs_sb_handback_discard_mib(sb) * (1024 * 1024 / CETRAFS_BLOCK_SIZE);

    if (!pass->started)
        return false;
    if (!budget)
        budget = CETRAFS_HANDBACK_TRIM_BUDGET_MS;
    if (time_after(jiffies, pass->started + msecs_to_jiffies(budget)))
        return true;
    if (cap && pass->blocks >= cap) {
        atomic64_inc(&cetrafs_discard_handback_capped);
        return true;
    }
    return false;
}

/*
 * Is this pass's hand-back budget spent, for a group whose release would
 * send a discard? Asked BEFORE the group's release work: drained,
 * scanned, flagged and unflagged by two swaps, a group the discard then
 * deferred paid all of it for nothing and paid it again next tick -- a
 * round trip count that grew with the number of empty groups, every
 * tick (audit 2026-11-22 N-37). cetrafs_discard_handback() still tests
 * it too: the work in between takes time.
 */
bool cetrafs_discard_handback_spent(struct super_block *sb, struct cetrafs_handback_pass *pass, bool pending,
                                    bool force)
{
    if (READ_ONCE(cetrafs_handback_budget_late) || !pass->started)
        return false;
    if (pending ? !cetrafs_discard_supported(sb) || cetrafs_sb_is_fenced(sb)
                : !cetrafs_discard_handback_would_send(sb, force))
        return false;
    if (!cetrafs_handback_over(sb, pass))
        return false;
    atomic64_inc(&cetrafs_discard_handback_deferred);
    return true;
}

/*
 * The hand-back half, from cetrafs_bg_release_one() with BG 'bg_id'
 * drained and its bitmap proven empty on the device. 0: release it (the
 * region was discarded, or discard is off, unsupported or refused, or
 * its data region could not be resolved). -EBUSY: this pass's budget --
 * time, or the blocks it may discard -- is spent: keep the group and
 * release it on a later tick, so the space
 * it holds is not handed back untrimmed while discard is on. The first
 * group of a pass to get this far starts the clock and is attempted, so
 * each pass makes progress.
 * -EAGAIN: the discard failed with an UNKNOWN outcome. It may still
 * execute, so the group must not take data -- not a peer's after it
 * reads FREE, and not ours either: the caller keeps it DRAINED and marks
 * it pending (review U1), and only a later discard whose outcome is
 * known lets it go anywhere.
 *
 * 'pending': the group already carries such a discard. The switch and
 * fencing do not cancel a command already sent, so it is re-issued
 * whatever discard is set to, and a device that no longer takes
 * discards, a fenced mount, or a data region that cannot be resolved
 * keeps it pending.
 */
int cetrafs_discard_handback(struct super_block *sb, u32 bg_id, struct cetrafs_handback_pass *pass, bool pending,
                             bool force, bool *discarded)
{
    u64 data_start, data_count;
    u32 owner;
    int ret;

    *discarded = false;
    if (pending) {
        if (!cetrafs_discard_supported(sb) || cetrafs_sb_is_fenced(sb))
            return -EAGAIN;
    } else if ((!force && !cetrafs_sb_discard_enabled(sb)) || !cetrafs_discard_supported(sb) ||
               cetrafs_sb_is_fenced(sb)) {
        return 0;
    }
    if (!pass->started) {
        pass->started = jiffies ? jiffies : 1;
    } else if (cetrafs_handback_over(sb, pass)) {
        atomic64_inc(&cetrafs_discard_handback_deferred);
        return -EBUSY;
    }
    if (cetrafs_bg_data_region(sb, bg_id, &data_start, &data_count, &owner))
        return pending ? -EAGAIN : 0;
    /* Sent is sent, whatever the array answers: it counts against the cap. */
    pass->blocks += data_count;
    ret = cetrafs_discard_issue(sb, bg_id, data_start, data_count);
    if (!ret) {
        atomic64_inc(&cetrafs_discard_handback_bgs);
        *discarded = true; /* the release marks the group DISCARDED */
    } else if (!cetrafs_discard_outcome_known(ret)) {
        atomic64_inc(&cetrafs_discard_handback_unknown);
        return -EAGAIN;
    }
    return 0;
}

/* TEST ONLY: FITRIM trims on a mount whose discard switch is off, as
 * before audit 2026-11-15 B-37 (tests/kernel/fstrim_nodiscard.sh). */
static bool cetrafs_fitrim_ignores_nodiscard;
cetrafs_test_param(fitrim_ignores_nodiscard, cetrafs_fitrim_ignores_nodiscard, bool, 0644);
MODULE_PARM_DESC(fitrim_ignores_nodiscard, "TEST ONLY: FITRIM trims with the discard switch off");

/*
 * FITRIM. The range is in bytes, as fstrim(8) passes it; on return
 * range.len is the number of bytes discarded.
 *
 * Not while the mount's discard switch is off (`nodiscard`, or
 * `discard=off` in controls): the switch is what an operator turns off
 * on an array whose UNMAP is slow, and a distribution's weekly
 * fstrim.timer runs `fstrim -a` on every node unasked -- long UNMAPs
 * in flight on every node at once, on exactly the arrays they were
 * turned off for (audit 2026-11-15 B-37). EOPNOTSUPP is what fstrim(8)
 * reports as "not supported" and skips. An operator who means it turns
 * `discard=on` in controls first.
 */
long cetrafs_fitrim_ioctl(struct file *file, struct fstrim_range __user *arg)
{
    struct super_block *sb = file_inode(file)->i_sb;
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    struct fstrim_range range;
    u64 start, end, minlen, maxlen, gran, trimmed = 0;
    u32 b, nbg;
    int ret = 0;

    if (!capable(CAP_SYS_ADMIN))
        return -EPERM;
    if (!raw_sb)
        return -EINVAL;
    if (!cetrafs_discard_supported(sb))
        return -EOPNOTSUPP;
    if (!cetrafs_sb_discard_enabled(sb) && !READ_ONCE(cetrafs_fitrim_ignores_nodiscard)) {
        pr_info_ratelimited("%s: fstrim refused: discard is off on this mount (nodiscard, or discard=off in "
                            "controls); turn discard=on in controls to trim\n",
                            sb->s_id);
        return -EOPNOTSUPP;
    }
    if (sb_rdonly(sb))
        return -EROFS;
    if (cetrafs_sb_is_fenced(sb))
        return -EIO;
    if (copy_from_user(&range, arg, sizeof(range)))
        return -EFAULT;

    if (range.minlen > (u64) le64_to_cpu(raw_sb->total_blocks) * CETRAFS_BLOCK_SIZE)
        return -EINVAL;
    start = range.start / CETRAFS_BLOCK_SIZE;
    end = range.len >= U64_MAX - range.start ? U64_MAX : (range.start + range.len) / CETRAFS_BLOCK_SIZE;
    gran = DIV_ROUND_UP((u64) bdev_discard_granularity(sb->s_bdev), CETRAFS_BLOCK_SIZE);
    minlen = max3(DIV_ROUND_UP(range.minlen, CETRAFS_BLOCK_SIZE), gran, 1ULL);
    maxlen = min_t(u64, bdev_max_discard_sectors(sb->s_bdev) / (CETRAFS_BLOCK_SIZE >> SECTOR_SHIFT),
                   CETRAFS_TRIM_MAX_RUN_BLOCKS);
    if (!maxlen)
        maxlen = 1;
    if (maxlen < minlen)
        maxlen = minlen;

    if (mutex_lock_killable(cetrafs_sb_trim_mutex(sb)))
        return -EINTR;

    nbg = le32_to_cpu(raw_sb->block_group_count);
    for (b = 0; b < nbg && !ret; b++) {
        u64 data_start, data_count, cursor;
        u32 owner;

        if (!cetrafs_sb_bg_is_ours(sb, b))
            continue;
        if (cetrafs_bg_data_region(sb, b, &data_start, &data_count, &owner))
            continue;
        if (data_start + data_count <= start || data_start >= end)
            continue;
        cursor = start > data_start ? start - data_start : 0;

        while (cursor < data_count) {
            struct cetrafs_trim_run run = {.span = {.link = LIST_HEAD_INIT(run.span.link)}};
            u64 lba, count;
            int rc;

            if (fatal_signal_pending(current)) {
                ret = -EINTR;
                break;
            }
            cetrafs_trim_yield(sb); /* a failed write's space probe first (F-58) */
            rc = cetrafs_trim_claim_next(sb, b, &cursor, minlen, maxlen, &run);
            if (rc == -ENOSPC || rc == -EAGAIN || rc == -EPERM)
                break; /* nothing more here, or the group is not ours any more */
            if (rc) {
                ret = rc;
                break;
            }
            if (run.lba >= end) {
                cetrafs_trim_release(sb, &run, false);
                break;
            }
            lba = run.lba;
            count = min(run.count, end - run.lba);

            if (cetrafs_trim_discard_stall_ms)
                msleep(cetrafs_trim_discard_stall_ms); /* test-only; see the parameter */
            if (READ_ONCE(cetrafs_discard_aim_at_bitmap) && cetrafs_test_take(cetrafs_discard_aim_at_bitmap)) {
                u64 bmap_lba = 0;

                /* test-only: from the group's FIRST bitmap block -- the one
                 * mapping its live files -- on into the data. */
                if (!cetrafs_bg_data_layout(sb, b, NULL, NULL, &bmap_lba, NULL)) {
                    lba = bmap_lba;
                    count = data_start - bmap_lba + 256;
                }
            }

            rc = cetrafs_trim_hold_durable(sb, &run);
            if (rc) {
                cetrafs_trim_release(sb, &run, false); /* nothing sent */
                ret = rc;
                break;
            }
            rc = cetrafs_discard_issue(sb, b, lba, count);
            cetrafs_trim_release(sb, &run, !cetrafs_discard_outcome_known(rc));
            if (rc == -EOPNOTSUPP || rc == -ESHUTDOWN || !cetrafs_discard_outcome_known(rc)) {
                /* The device stopped taking them, we are fenced, or the
                 * path is failing: no more this pass. */
                ret = rc;
                break;
            }
            if (!rc)
                trimmed += count;
            cond_resched();
        }
    }

    /*
     * The unowned pool: groups handed back while discard was off went
     * there still mapped, and are trimmed here, once each
     * (cetrafs_bg_trim_pool_one()). Only groups wholly inside the range:
     * trimming less than was asked is allowed, more is not.
     */
    if (!ret && !READ_ONCE(cetrafs_fitrim_skip_pool)) {
        for (b = 0; b < nbg && !ret; b++) {
            u64 data_start, data_count, blocks;
            u32 owner;

            if (fatal_signal_pending(current)) {
                ret = -EINTR;
                break;
            }
            cetrafs_trim_yield(sb); /* a failed write's space probe first (F-58) */
            if (cetrafs_sb_bg_is_ours(sb, b))
                continue;
            if (cetrafs_bg_data_region(sb, b, &data_start, &data_count, &owner))
                continue;
            /* Its owner is judged fresh in cetrafs_bg_trim_pool_one(): a
             * cached copy could say "a peer's" of a group in the pool
             * for as long as nothing here re-reads it. */
            if (data_start < start || data_start + data_count > end)
                continue;
            ret = cetrafs_bg_trim_pool_one(sb, b, &blocks);
            if (ret == -ENOENT) {
                ret = 0; /* no Zone Group of ours to claim into: nothing to do */
                break;
            }
            trimmed += blocks;
            cond_resched();
        }
    }
    mutex_unlock(cetrafs_sb_trim_mutex(sb));

    if (ret)
        return ret;
    range.len = trimmed * CETRAFS_BLOCK_SIZE;
    if (copy_to_user(arg, &range, sizeof(range)))
        return -EFAULT;
    return 0;
}

/* ------------------------------------------------------------------ */
/*
 * INLINE DISCARD (`-o discard`, docs/DISCARD-DESIGN.md step 2).
 *
 * Space freed inside a Block Group that STAYS this node's -- a guest's
 * TRIM punching holes in a VM image -- is otherwise given back only when
 * someone runs fstrim. With `discard` on, every run freed in a group
 * this node owns is noted here, and a worker gives it back a moment
 * later, batched.
 *
 * Never on the free path itself: one UNMAP costs a fixed ~25 ms on an
 * array (docs/internal/UNMAP-BENCHMARK.md), a punch of a fragmented
 * range frees thousands of extents, and the free runs under the
 * caller's invalidate_lock. The free path only appends a range to a
 * bounded in-memory queue, under a spinlock, with no allocation and no
 * I/O (cetrafs_inline_discard_note()).
 *
 * The worker is FITRIM, aimed: for each noted range it takes trim_mutex
 * and runs the very claim -> discard -> give-back cycle fstrim runs
 * (cetrafs_trim_claim_next(), cetrafs_discard_issue(),
 * cetrafs_trim_release()), over the bits that read free NOW. A block
 * reallocated since its free reads allocated and is not claimed, so it
 * is not discarded; a block claimed is held against the allocator, the
 * scrub and every free path exactly as fstrim's run is. There is no
 * second discard path to get wrong.
 *
 * When. ext4 waits for the journal commit that makes a free durable
 * before discarding it. Here a free in a group this node owns comes
 * after the publish that stopped referencing the blocks has completed
 * (rule 21), and cetrafs_discard_issue() flushes the device cache
 * before every UNMAP, so that publish is durable before the discard is
 * sent -- which is what lets fstrim discard any free bit at any time,
 * and the worker stands on exactly fstrim's footing. The delay only batches: a burst
 * of frees becomes one sorted, coalesced pass.
 *
 * Best effort, as discarding is everywhere here; freeing never waits on
 * it. A full queue drops the new range (the blocks are free already;
 * only their discard is lost, and fstrim still finds them). The worker
 * gives up -- drops what is queued, counted -- when the mount is
 * closing, stopped or read-only, when discard has been turned off, and
 * when an allocation has just found every owned group full
 * (cetrafs_inline_discard_pressure()): a claimed run is space a writer
 * cannot have, and an ENOSPC must never wait on the array digesting
 * UNMAPs. The queue is preallocated at mount, so memory pressure never
 * reaches the free path through it, and the worker allocates nothing.
 *
 * A discard of UNKNOWN outcome keeps its run allocated for the scrub,
 * its bits synced, and ends the pass (fstrim's handling, in
 * cetrafs_trim_release()); a refused one frees the run and carries on.
 *
 * Lifetime (rule 20): the queue and its delayed work live from mount to
 * cetrafs_inline_discard_close(), which cetrafs_free_sb_info() calls on
 * unmount and on every fill_super failure, after the heartbeat, the
 * scrub and defrag (the other freers) have stopped and before anything
 * the worker reads is torn down. It marks the queue closed under the
 * same spinlock a note queues the work under, then cancels the work
 * synchronously: nothing can queue after it.
 */

/* Ranges the queue holds before it drops new ones. 16 bytes each, two
 * arrays (one filling while the worker owns the other): 128 KiB. */
#define CETRAFS_IDQ_CAP 4096
/* A worker claim is at most this many blocks (32 MiB): the run is out
 * of the allocator's reach while its UNMAP runs. */
#define CETRAFS_IDQ_MAX_RUN_BLOCKS (1ULL << 13)
/* How long after a no-space verdict the worker keeps giving up. */
#define CETRAFS_IDQ_PRESSURE_SECS 5
#define CETRAFS_IDQ_DELAY_MS 1000

struct cetrafs_idq_ent {
    u64 lba;
    u32 count;
    u32 bg;
};

struct cetrafs_inline_discard {
    struct super_block *sb;
    spinlock_t lock;
    struct cetrafs_idq_ent *fill; /* notes append here, under 'lock' */
    struct cetrafs_idq_ent *work; /* the worker's batch (one worker runs at a time) */
    u32 n;
    bool on;                   /* the `discard` mount option / `inline_discard` control */
    bool closed;               /* cetrafs_inline_discard_close() began: nothing queues */
    unsigned long pressure_at; /* jiffies of the last no-space verdict; 0: none */
    struct delayed_work dwork;
    atomic64_t queued;  /* ranges noted */
    atomic64_t dropped; /* ranges lost to a full queue */
    atomic64_t gave_up; /* ranges the worker dropped: pressure, closing, off, a failing path */
    atomic64_t cmds;    /* discards the worker issued */
    atomic64_t blocks;  /* the blocks they covered */
};

/* TEST ONLY: the worker's batching delay, in ms (0: the default). */
static unsigned int cetrafs_inline_discard_delay_ms;
cetrafs_test_param(inline_discard_delay_ms, cetrafs_inline_discard_delay_ms, uint, 0644);
MODULE_PARM_DESC(inline_discard_delay_ms, "TEST ONLY: the inline-discard worker's batching delay, in ms");

/* TEST ONLY: hold the worker this long between a claim and its discard,
 * so a writer allocates while the UNMAP is still to come
 * (tests/kernel/inline_discard_claim.sh). The claim itself is disabled
 * with trim_skip_claim, fstrim's control, since it is the same claim. */
static unsigned int cetrafs_inline_discard_stall_ms;
cetrafs_test_param(inline_discard_stall_ms, cetrafs_inline_discard_stall_ms, uint, 0644);
MODULE_PARM_DESC(inline_discard_stall_ms, "TEST ONLY: pause between an inline-discard claim and its discard");

/* TEST ONLY: the worker ignores space pressure and a closing mount --
 * the negative control for the give-up
 * (tests/kernel/inline_discard_give_up.sh). */
static bool cetrafs_inline_discard_never_give_up;
cetrafs_test_param(inline_discard_never_give_up, cetrafs_inline_discard_never_give_up, bool, 0644);
MODULE_PARM_DESC(inline_discard_never_give_up, "TEST ONLY: the inline-discard worker ignores pressure and unmount");

static void cetrafs_inline_discard_work(struct work_struct *w);

struct cetrafs_inline_discard *cetrafs_inline_discard_create(struct super_block *sb, bool on)
{
    struct cetrafs_inline_discard *d = kzalloc(sizeof(*d), GFP_KERNEL);

    if (!d)
        return NULL;
    d->fill = kvcalloc(CETRAFS_IDQ_CAP, sizeof(*d->fill), GFP_KERNEL);
    d->work = kvcalloc(CETRAFS_IDQ_CAP, sizeof(*d->work), GFP_KERNEL);
    if (!d->fill || !d->work) {
        kvfree(d->fill);
        kvfree(d->work);
        kfree(d);
        return NULL;
    }
    d->sb = sb;
    d->on = on;
    spin_lock_init(&d->lock);
    INIT_DELAYED_WORK(&d->dwork, cetrafs_inline_discard_work);
    return d;
}

/*
 * The drain (rule 20). Once it returns no work is pending or running,
 * and none can be queued: a note tests 'closed' and queues the work
 * under the lock this sets it under. What was queued is dropped (counted
 * as given up). The memory stays until _destroy().
 */
void cetrafs_inline_discard_close(struct cetrafs_inline_discard *d)
{
    u32 n;

    if (!d)
        return;
    spin_lock(&d->lock);
    d->closed = true;
    spin_unlock(&d->lock);
    cancel_delayed_work_sync(&d->dwork);
    spin_lock(&d->lock);
    n = d->n;
    atomic64_add(n, &d->gave_up);
    d->n = 0;
    spin_unlock(&d->lock);
    if (n)
        pr_info("%s: inline discard: dropped %u queued range(s) (unmount)\n", d->sb->s_id, n);
}

void cetrafs_inline_discard_destroy(struct cetrafs_inline_discard *d)
{
    if (!d)
        return;
    cetrafs_inline_discard_close(d); /* idempotent */
    kvfree(d->fill);
    kvfree(d->work);
    kfree(d);
}

bool cetrafs_inline_discard_on(struct super_block *sb)
{
    struct cetrafs_inline_discard *d = cetrafs_sb_inline_discard(sb);

    return d && READ_ONCE(d->on);
}

void cetrafs_inline_discard_set(struct super_block *sb, bool on)
{
    struct cetrafs_inline_discard *d = cetrafs_sb_inline_discard(sb);

    if (d)
        WRITE_ONCE(d->on, on);
}

/* An allocation found every owned group full (zonegroup.c): the worker
 * stops claiming space for a while. */
void cetrafs_inline_discard_pressure(struct super_block *sb)
{
    struct cetrafs_inline_discard *d = cetrafs_sb_inline_discard(sb);

    if (d)
        WRITE_ONCE(d->pressure_at, jiffies ? jiffies : 1);
}

/*
 * From the free paths, once bits of [lba, +count) in Block Group 'bg' --
 * one this node owns -- have been cleared. Under the caller's locks: a
 * spinlock, an append or a merge into the last entry, never I/O and
 * never an allocation.
 */
void cetrafs_inline_discard_note(struct super_block *sb, u32 bg, u64 lba, u32 count)
{
    struct cetrafs_inline_discard *d = cetrafs_sb_inline_discard(sb);
    unsigned int delay;
    struct cetrafs_idq_ent *last;

    if (!d || !count || !READ_ONCE(d->on) || !cetrafs_sb_discard_enabled(sb))
        return;
    delay = READ_ONCE(cetrafs_inline_discard_delay_ms);
    if (!delay)
        delay = CETRAFS_IDQ_DELAY_MS;
    spin_lock(&d->lock);
    if (d->closed) {
        spin_unlock(&d->lock);
        return;
    }
    last = d->n ? &d->fill[d->n - 1] : NULL;
    if (last && last->bg == bg && last->lba + last->count == lba && (u64) last->count + count <= U32_MAX) {
        last->count += count; /* the common case: a punch frees its extents in order */
    } else if (d->n < CETRAFS_IDQ_CAP) {
        d->fill[d->n].lba = lba;
        d->fill[d->n].count = count;
        d->fill[d->n].bg = bg;
        d->n++;
    } else {
        atomic64_inc(&d->dropped);
        spin_unlock(&d->lock);
        return; /* free already; only the discard is lost */
    }
    atomic64_inc(&d->queued);
    /* Under the lock, so close() cannot fall between the test of
     * 'closed' and this (rule 20). A no-op while already pending. */
    queue_delayed_work(cetrafs_unbound_wq, &d->dwork, msecs_to_jiffies(delay));
    spin_unlock(&d->lock);
}

static int cetrafs_idq_cmp(const void *a, const void *b)
{
    const struct cetrafs_idq_ent *x = a, *y = b;

    return x->lba < y->lba ? -1 : x->lba > y->lba;
}

/* Why the worker must stop now, or NULL. */
static const char *cetrafs_idq_give_up(struct cetrafs_inline_discard *d)
{
    struct super_block *sb = d->sb;
    unsigned long p = READ_ONCE(d->pressure_at);

    if (READ_ONCE(cetrafs_inline_discard_never_give_up))
        return NULL; /* test-only; see the parameter */
    if (READ_ONCE(d->closed))
        return "unmount";
    if (cetrafs_sb_is_fenced(sb))
        return "stopped";
    if (sb_rdonly(sb))
        return "read-only";
    if (!READ_ONCE(d->on) || !cetrafs_sb_discard_enabled(sb) || !cetrafs_discard_supported(sb))
        return "off";
    if (p && time_before(jiffies, p + CETRAFS_IDQ_PRESSURE_SECS * HZ))
        return "no space";
    return NULL;
}

/*
 * One noted range, through fstrim's cycle. 0: done, go on. 1: the
 * worker must give up (cetrafs_idq_give_up()), part way through this
 * range. Negative: the discard's error (unsupported, stopped, unknown
 * outcome) or a hold that could not be made durable, and the pass ends.
 */
static int cetrafs_idq_range(struct cetrafs_inline_discard *d, const struct cetrafs_idq_ent *e, u64 minlen,
                             u64 maxlen)
{
    struct super_block *sb = d->sb;
    u64 data_start, data_count, cursor, end_bit, end_lba;
    u32 owner;

    if (cetrafs_bg_data_region(sb, e->bg, &data_start, &data_count, &owner))
        return 0;
    if (e->lba < data_start || e->lba + e->count > data_start + data_count)
        return 0; /* not this group's data: the discard's own check would refuse it */
    cursor = e->lba - data_start;
    end_bit = cursor + e->count;
    end_lba = e->lba + e->count;

    while (cursor < end_bit) {
        struct cetrafs_trim_run run = {.span = {.link = LIST_HEAD_INIT(run.span.link)}};
        u64 count;
        int rc;

        if (cetrafs_idq_give_up(d))
            return 1;
        rc = cetrafs_trim_claim_next(sb, e->bg, &cursor, minlen, max(min(maxlen, end_bit - cursor), minlen), &run);
        if (rc)
            return 0; /* nothing free here any more, or the group is not ours (drained, released) */
        if (run.lba >= end_lba) {
            cetrafs_trim_release(sb, &run, false);
            return 0;
        }
        count = min(run.count, end_lba - run.lba);
        if (cetrafs_inline_discard_stall_ms) {
            /* test-only; see the parameter */
            pr_info("%s: inline discard: claimed [%llu +%llu), pausing %u ms (test)\n", sb->s_id,
                    (unsigned long long) run.lba, (unsigned long long) count, cetrafs_inline_discard_stall_ms);
            msleep(cetrafs_inline_discard_stall_ms);
        }
        rc = cetrafs_trim_hold_durable(sb, &run);
        if (rc) {
            cetrafs_trim_release(sb, &run, false); /* nothing sent */
            return rc;
        }
        rc = cetrafs_discard_issue(sb, e->bg, run.lba, count);
        cetrafs_trim_release(sb, &run, !cetrafs_discard_outcome_known(rc));
        if (rc == -EOPNOTSUPP || rc == -ESHUTDOWN || !cetrafs_discard_outcome_known(rc))
            return rc; /* the device stopped taking them, we are stopped, or the path is failing */
        if (!rc) {
            atomic64_inc(&d->cmds);
            atomic64_add((s64) count, &d->blocks);
        }
        cond_resched();
    }
    return 0;
}

static void cetrafs_inline_discard_work(struct work_struct *w)
{
    struct cetrafs_inline_discard *d = container_of(to_delayed_work(w), struct cetrafs_inline_discard, dwork);
    struct super_block *sb = d->sb;
    struct cetrafs_idq_ent *batch;
    const char *why;
    u64 gran, minlen, maxlen;
    u32 n, i, m;

    /* Take the filled array; notes go on into the other one. A work
     * item never runs concurrently with itself, so 'work' is ours
     * until we return. */
    spin_lock(&d->lock);
    batch = d->fill;
    d->fill = d->work;
    d->work = batch;
    n = d->n;
    d->n = 0;
    spin_unlock(&d->lock);
    if (!n)
        return;

    /* Sorted and coalesced: frees from many files and many moments
     * become the fewest ranges -- an UNMAP costs per command. */
    sort(batch, n, sizeof(*batch), cetrafs_idq_cmp, NULL);
    for (i = 1, m = 0; i < n; i++) {
        struct cetrafs_idq_ent *p = &batch[m];

        if (batch[i].bg == p->bg && batch[i].lba <= p->lba + p->count) {
            u64 e = max(p->lba + p->count, batch[i].lba + batch[i].count);

            if (e - p->lba <= U32_MAX) {
                p->count = (u32) (e - p->lba);
                continue;
            }
        }
        batch[++m] = batch[i];
    }
    n = m + 1;

    gran = DIV_ROUND_UP((u64) bdev_discard_granularity(sb->s_bdev), CETRAFS_BLOCK_SIZE);
    minlen = max(gran, 1ULL);
    maxlen = min_t(u64, bdev_max_discard_sectors(sb->s_bdev) / (CETRAFS_BLOCK_SIZE >> SECTOR_SHIFT),
                   CETRAFS_IDQ_MAX_RUN_BLOCKS);
    if (maxlen < minlen)
        maxlen = minlen;

    i = 0;
    why = cetrafs_idq_give_up(d);
    if (!why) {
        mutex_lock(cetrafs_sb_trim_mutex(sb)); /* one claim at a time, fstrim's included */
        for (; i < n; i++) {
            int rc;

            cetrafs_trim_yield(sb); /* a failed write's space probe first (F-58) */
            why = cetrafs_idq_give_up(d);
            if (why)
                break;
            rc = cetrafs_idq_range(d, &batch[i], minlen, maxlen);
            if (rc > 0) {
                why = cetrafs_idq_give_up(d) ?: "gave up";
                break; /* stopped part way: counted with the rest */
            }
            if (rc < 0) {
                why = "a discard failed";
                i++; /* that range went as far as it could */
                break;
            }
        }
        mutex_unlock(cetrafs_sb_trim_mutex(sb));
    }
    if (why && i < n) {
        atomic64_add(n - i, &d->gave_up);
        pr_info_ratelimited("%s: inline discard: dropped %u queued range(s) (%s)\n", sb->s_id, n - i, why);
    }
}

void cetrafs_inline_discard_counts(struct super_block *sb, u64 *queued, u64 *dropped, u64 *gave_up, u64 *cmds,
                                   u64 *blocks)
{
    struct cetrafs_inline_discard *d = cetrafs_sb_inline_discard(sb);

    *queued = d ? (u64) atomic64_read(&d->queued) : 0;
    *dropped = d ? (u64) atomic64_read(&d->dropped) : 0;
    *gave_up = d ? (u64) atomic64_read(&d->gave_up) : 0;
    *cmds = d ? (u64) atomic64_read(&d->cmds) : 0;
    *blocks = d ? (u64) atomic64_read(&d->blocks) : 0;
}
