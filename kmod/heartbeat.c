// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * heartbeat.c -- periodic heartbeat renewal + stale ZG reclaim.
 *
 * A node's registry row and the claims it holds are written at claim
 * time; without a periodic side, a node that crashes while holding a ZG
 * or a file lock would strand it permanently. This file is that
 * periodic side: a self-rearming delayed_work, started in fs.c's
 * fill_super() and stopped synchronously in super_ops.c's put_super()
 * (via cetrafs_free_sb_info(), before the backing device is touched),
 * that on every tick:
 *
 *   1. renews this node's own Node Registry row (node.c's
 *      cetrafs_node_renew_heartbeat()), so peers watching it don't
 *      mistake a merely-busy node for a dead one;
 *   2. re-runs zonegroup.c's cetrafs_zg_claim_unowned() -- the same
 *      claim pass fs.c already does once at mount, now also eligible
 *      to steal a ZG from a node whose heartbeat has gone stale
 *      (node.c's cetrafs_node_is_stale());
 *   3. runs zonegroup.c's cetrafs_zg_release_surplus() --
 *      the release-side mirror of (2): gives back any owned ZG that's
 *      gone completely empty since it was claimed, keeping at least
 *      one, so a node that no longer needs the extra capacity it once
 *      claimed doesn't sit on it forever and starve a peer that does;
 *   4. sweeps for stale peers whose per-node
 *      journal still reads dirty and replays them -- the catch-all for
 *      a crashed node nothing else (ZG steal, lock reclaim) has had a
 *      reason to replay yet.
 *

 * A crashed node's *file* lock is reclaimed lazily instead, at the
 * point another node's open() actually needs it (lock.c) -- walking
 * every inode on every tick just to notice a handful of locked files
 * would be wasteful, and nothing needs to know about a stale file lock
 * except whoever next tries to open that file.
 */
#define pr_fmt(fmt) "cetrafs: " fmt

#include <linux/fs.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/moduleparam.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#include <linux/delay.h>
#include "kmod.h"

/*
 * Test-only: suppress the fence pre-check so the RENEW becomes the sole
 * detector of a revoked lease.
 *
 * The pre-check and the renew detect the same condition, but only the
 * renew does it atomically -- and the gap between them is exactly where
 * the bug lived that this exists to test. The renew used to be a
 * read / modify / blind-write, so a peer revoking in that gap had its
 * fence_epoch bump silently REVERTED, after which the node never fenced
 * again. That window is microseconds wide and cannot be hit by poking
 * the row from userspace, which is why the original fence test passed
 * just as happily against the broken code. Taking the pre-check out of
 * the way makes the renew's own behaviour observable, and the test
 * deterministic.
 *
 * Off by default; nothing in normal operation touches it.
 */
/*
 * Heartbeat period: the default for mounts made after a write, so it
 * can be set persistently (modprobe.d) as well as per mount (the
 * controls file). The suites also use it to compress timing. A mount
 * takes it clamped to 1..30 s, and stale_secs is raised to at least
 * three beats (cetrafs_param_stale_secs()). Keep it well below
 * stale_secs -- several ticks must fit inside the stale window, or
 * ordinary jitter starts looking like a dead node.
 */
unsigned int cetrafs_hb_interval_secs = CETRAFS_HEARTBEAT_INTERVAL_SECS;
module_param_named(hb_interval_secs, cetrafs_hb_interval_secs, uint, 0644);
MODULE_PARM_DESC(hb_interval_secs,
                 "seconds between heartbeat ticks, for mounts made after a write (default 15; clamped to 1..30). "
                 "The controls file sets it per mount within 5..30");

/* TEST ONLY: fail every heartbeat renewal without touching the device,
 * as a hung or unreachable LUN would (tests/kernel/lease_expiry.sh). */
static bool cetrafs_hb_renew_fail;
cetrafs_test_param(hb_renew_fail, cetrafs_hb_renew_fail, bool, 0644);
MODULE_PARM_DESC(hb_renew_fail, "TEST ONLY: fail every heartbeat renewal");

static bool cetrafs_fence_skip_precheck;
cetrafs_test_param(fence_skip_precheck, cetrafs_fence_skip_precheck, bool, 0644);
MODULE_PARM_DESC(fence_skip_precheck,
                 "test-only: skip the heartbeat's fence pre-check so the renew alone detects a revoked lease");

/*
 * Test-only: drop one Zone Group out of this node's OWNERSHIP CACHE,
 * leaving the on-disk record untouched.
 *
 * That is the state a ZG is in between leaving this node and coming
 * back -- and the next tick's re-attach then re-seeds its Block Groups'
 * count epochs, which is the exact seam a delta accrued before the
 * handover must not survive (tests/kernel/bg_delta_vs_reattach.sh).
 * Reaching it for real needs a second node taking the ZG and dying;
 * single-node, there is no other way in. Consumed on use, so one write
 * arms exactly one re-attach.
 */
static int cetrafs_test_uncache_zg = -1;
cetrafs_test_param(test_uncache_zg, cetrafs_test_uncache_zg, int, 0644);
MODULE_PARM_DESC(test_uncache_zg, "TEST ONLY: forget owning this zone group, so the next tick re-attaches to it");

/* TEST ONLY: the heartbeat does not catch up with a grow, so the
 * on-demand refresh is the sole path (tests/kernel/grow_live_refresh.sh). */
static bool cetrafs_layout_refresh_hb_off;
cetrafs_test_param(layout_refresh_hb_off, cetrafs_layout_refresh_hb_off, bool, 0644);
MODULE_PARM_DESC(layout_refresh_hb_off, "TEST ONLY: the heartbeat does not refresh the layout");

/*
 * TEST ONLY: make the maintenance pass take this long.
 *
 * Its real duration is a dead peer's journal replay, a whole-registry
 * scan or a pending-free drain against a device that is answering
 * slowly -- none of which a single-node rig can produce on demand, and
 * all of which used to push the next lease renewal out by exactly that
 * much. See tests/kernel/heartbeat_renew_cadence.sh.
 */
static unsigned int cetrafs_hb_maint_delay_ms;
/* Completed stale-journal sweeps (the end of the maintenance pass): a
 * pass parked behind a lock stops this counter. */
atomic64_t cetrafs_hb_sweeps = ATOMIC64_INIT(0);
/* Registry round trips the sweep made, and its TEST ONLY control: one read per
 * row as before audit P13 (tests/kernel/hb_rows_batched.sh). */
atomic64_t cetrafs_hb_row_reads = ATOMIC64_INIT(0);
static bool cetrafs_hb_rows_serial;
cetrafs_test_param(hb_rows_serial, cetrafs_hb_rows_serial, bool, 0644);
MODULE_PARM_DESC(hb_rows_serial, "TEST ONLY: the heartbeat sweep reads each registry row on its own");
cetrafs_test_param(hb_maint_delay_ms, cetrafs_hb_maint_delay_ms, uint, 0644);
MODULE_PARM_DESC(hb_maint_delay_ms, "TEST ONLY: milliseconds the heartbeat's maintenance pass takes");

/* TEST ONLY: the maintenance pass skips the pending-free drain. Suites
 * asserting about a queued entry used a 3600 s beat to keep the drain
 * out; the beat is capped at 30 s since audit C2. */
static bool cetrafs_hb_drain_off;
cetrafs_test_param(hb_drain_off, cetrafs_hb_drain_off, bool, 0644);
/* TEST ONLY: the heartbeat does not replay a stale node's journal, so a
 * suite can see who else does (tests/kernel/nofilelock_open_replays_dead.sh). */
static bool cetrafs_hb_replay_sweep_off;
cetrafs_test_param(hb_replay_sweep_off, cetrafs_hb_replay_sweep_off, bool, 0644);
MODULE_PARM_DESC(hb_drain_off, "TEST ONLY: the heartbeat does not drain pending frees");

/* TEST ONLY: the tick leaves held allocation-bitmap blocks held, so a
 * suite can have bits that are only in this node's cache for longer than
 * one beat (tests/kernel/fence_drops_dirty_metadata.sh); the boundaries
 * still write theirs. */
static bool cetrafs_hb_held_flush_off;
cetrafs_test_param(hb_held_flush_off, cetrafs_hb_held_flush_off, bool, 0644);
MODULE_PARM_DESC(hb_held_flush_off, "TEST ONLY: the heartbeat does not write held allocation-bitmap blocks");

/* TEST ONLY: the heartbeat leaves accrued free counts alone, so only a
 * boundary flushes them (tests/kernel/close_free_counts_on_beat.sh). */
static bool cetrafs_hb_free_counts_off;
cetrafs_test_param(hb_free_counts_off, cetrafs_hb_free_counts_off, bool, 0644);
MODULE_PARM_DESC(hb_free_counts_off, "TEST ONLY: the heartbeat does not flush accrued free counts");

/* TEST ONLY: pause a tick right after it re-arms, where a controls
 * write can move the interval under it. */
static unsigned int cetrafs_hb_tick_stall_ms;
cetrafs_test_param(hb_tick_stall_ms, cetrafs_hb_tick_stall_ms, uint, 0644);
MODULE_PARM_DESC(hb_tick_stall_ms, "TEST ONLY: pause the next heartbeat tick after its re-arm");

/* TEST ONLY: damage this inode's namespace sector on the device -- one
 * bit of its checksum -- on the next tick. Plays a sector damaged by
 * something else while a PEER's compare-and-write on it is in flight
 * (ctest cas-image-check). One-shot. */
static unsigned long long cetrafs_test_damage_ns_ino;
cetrafs_test_param(test_damage_ns_ino, cetrafs_test_damage_ns_ino, ullong, 0644);
MODULE_PARM_DESC(test_damage_ns_ino, "TEST ONLY: flip a checksum bit of this inode's namespace sector, next tick");

/* TEST ONLY: the next maintenance pass holds this inode's cached record
 * for the held flush that follows it, unchanged -- what an update left
 * for a later flush looks like (tests/kernel/thin_overwrite_waits.sh). */
static unsigned long long cetrafs_test_hold_record_ino;
cetrafs_test_param(test_hold_record_ino, cetrafs_test_hold_record_ino, ullong, 0644);
MODULE_PARM_DESC(test_hold_record_ino, "TEST ONLY: hold this inode's cached record for the next held flush");

static void cetrafs_test_hold_record(struct super_block *sb, u64 ino)
{
    struct buffer_head *bh = sb_find_get_block(sb, cetrafs_inode_lba(sb, ino));

    if (!bh)
        return;
    if (buffer_uptodate(bh)) {
        cetrafs_bh_begin_update(bh); /* no change: only held, by the protocol */
        cetrafs_bh_end_update(sb, bh);
        pr_info("heartbeat: TEST: held ino=%llu's record for the held flush\n", (unsigned long long) ino);
    }
    brelse(bh);
}

static void cetrafs_test_damage_ns(struct super_block *sb, u64 ino)
{
    struct buffer_head *bh = cetrafs_bread_uncached(sb, cetrafs_inode_lba(sb, ino));

    if (!bh) {
        pr_warn("heartbeat: TEST: ino=%llu: could not read its record to damage it\n", (unsigned long long) ino);
        return;
    }
    cetrafs_bh_begin_update(bh);
    bh->b_data[offsetof(cetrafs_inode_t, ns_checksum)] ^= 0x01;
    cetrafs_bh_end_update(sb, bh);
    if (cetrafs_sync_buffer(sb, bh))
        pr_warn("heartbeat: TEST: ino=%llu: the damaging write failed\n", (unsigned long long) ino);
    else
        pr_info("heartbeat: TEST: damaged ino=%llu's namespace sector checksum on the device\n",
                (unsigned long long) ino);
    brelse(bh);
    /* Not ours to keep: the next read of it goes to the device. */
    cetrafs_invalidate_block(sb, cetrafs_inode_lba(sb, ino));
}

static void cetrafs_heartbeat_tick(struct work_struct *work)
{
    struct cetrafs_heartbeat *hb = container_of(work, struct cetrafs_heartbeat, work.work);
    struct super_block *sb = hb->sb;
    u32 my_node_id;
    u64 lease_t0;
    unsigned int lease_interval, lease_stale;
    /* The interval this tick ARMS the next one with -- read once. The
     * lease below is bounded by it too: the controls file can move the
     * interval while this tick runs (there is a device read before the
     * renewal), and a lease of 3 x the new, shorter interval against a
     * next tick armed at the old, longer one self-fenced a healthy node
     * (hb 30 -> 5: fenced at +15 s, next renewal at +30). Audit
     * 2026-11-05, N6; tests/kernel/heartbeat_interval_moves_mid_tick.sh. */
    unsigned int armed = cetrafs_sb_hb_interval_secs(sb);
    int ret;

    /*
     * Re-arm BEFORE doing anything, not after.
     *
     * A peer decides we are dead by watching our hb_seq stop advancing
     * for longer than its window (timed on the peer's own clock), so
     * the renewal's period is the only number that window is measured
     * against. Arming at the END of the tick made that period
     * "interval PLUS however long this tick took" -- and the tick also
     * claimed Zone Groups, drained peers' queued frees and replayed a
     * dead node's journal, none of which has a bound. A slow device
     * turned a 10-second heartbeat into minutes and a live node into a
     * fenced one.
     *
     * The work item cannot run twice at once, so arming first costs
     * nothing when a tick overruns: the next one simply starts as soon
     * as this returns.
     *
     * Unbound, like the maintenance work: on a per-CPU queue the timer
     * can migrate to a busy CPU and the beat then waits for that one CPU
     * to schedule, however idle the others are -- a non-preemptible
     * stretch there held every beat off (grow_live_owned_race.sh).
     */
    queue_delayed_work(cetrafs_unbound_wq, &hb->work, msecs_to_jiffies(armed * 1000));
    if (READ_ONCE(cetrafs_hb_tick_stall_ms)) {
        unsigned int ms = cetrafs_test_take(cetrafs_hb_tick_stall_ms); /* test-only, one tick */

        if (ms)
            msleep(ms);
    }

    if (READ_ONCE(cetrafs_test_damage_ns_ino)) {
        u64 ino = cetrafs_test_take(cetrafs_test_damage_ns_ino);

        if (ino)
            cetrafs_test_damage_ns(sb, ino);
    }

    if (cetrafs_test_uncache_zg >= 0) {
        u32 zg = (u32) cetrafs_test_uncache_zg;

        cetrafs_test_uncache_zg = -1;
        pr_info("heartbeat: TEST: forgetting ownership of ZG %u in cache\n", zg);
        cetrafs_sb_uncache_zg_ownership(sb, zg);
    }

    /* Self-fence latch: a fenced node's tick does NOTHING
     * -- renewing our row would make us look alive again and fight the
     * very reclaim that fenced us; claims/drains/releases are writes we
     * no longer have any right to make.
     *
     * It does one thing with no I/O: discard metadata dirtied since the
     * stop by an operation that had already passed its gate, before the
     * block device's own writeback gets to it (30 s by default; a tick
     * is at most 15). sync_fs does the same at unmount. */
    if (cetrafs_sb_is_fenced(sb)) {
        if (sb->s_bdev) {
            /* The held list too, as every other stopped-mount sweep
             * does: a held block is written by nothing
             * after the stop, and its pin outlived the tick. */
            unsigned long n =
                cetrafs_drop_dirty_metadata(sb) + cetrafs_deferred_drop_all(sb) + cetrafs_held_drop_all(sb);

            if (n)
                pr_err("%s: stopped mount: discarded %lu metadata buffer(s) dirtied after the stop\n", sb->s_id,
                       n);
        }
        goto reschedule;
    }

    /* No I/O: a LUN shrunk under the mount stops it (fs.c). */
    cetrafs_sb_check_device_size(sb);
    if (cetrafs_sb_is_fenced(sb))
        goto reschedule;

    ret = cetrafs_sb_get_node_id(sb, &my_node_id);
    if (ret) {
        pr_warn("heartbeat: failed to get our own node id: %d\n", ret);
        goto reschedule;
    }

    /* The registry lease: any peer that reclaimed
     * something of ours after deciding we were stale bumped our row's
     * fence_epoch. Checked BEFORE renewing: renewing would re-assert a
     * liveness we are no longer entitled to, and fight the reclaim. */
    if (!cetrafs_fence_skip_precheck) {
        bool fenced = false;
        int fret = cetrafs_node_self_fence_check(sb, my_node_id, &fenced);

        if (fret == 0 && fenced) {
            cetrafs_node_log_fencer(sb, my_node_id);
            cetrafs_sb_fence(sb, "our Node Registry lease was revoked by a peer");
            goto reschedule;
        }
    }

    /* The lease is counted from BEFORE the renewal: a peer starts its
     * watch no earlier than when the new hb_seq lands, which is later. */
    lease_t0 = cetrafs_lease_clock();
    lease_interval = cetrafs_heartbeat_interval_secs(sb);
    lease_stale = cetrafs_sb_stale_secs(sb);
    ret = cetrafs_hb_renew_fail ? -EIO /* test-only, see the parameter */
                                : cetrafs_node_renew_heartbeat(sb, my_node_id);
    if (ret == 0) {
        /* The row advertises the interval and window read during the
         * renewal, so the lease is sized from the smallest of each
         * before and after it, with the longest beat as its margin
         * (cetrafs_sb_lease_secs()). The next tick must come no later
         * than that smallest beat, or a lowered interval would leave
         * the lease outliving its next renewal: it is armed sooner. */
        unsigned int now_int = cetrafs_heartbeat_interval_secs(sb);
        unsigned int imin = min(lease_interval, now_int);
        unsigned int lease = cetrafs_sb_lease_secs(imin, max3(lease_interval, now_int, armed),
                                                   min(lease_stale, cetrafs_sb_stale_secs(sb)));

        cetrafs_sb_lease_renewed(sb, lease_t0, lease);
        if (imin < armed)
            mod_delayed_work(cetrafs_unbound_wq, &hb->work, msecs_to_jiffies(imin * 1000));
    }
    if (ret == -EPERM) {
        /* The renew itself found our lease revoked. This is the
         * authoritative detection -- the check above races, since a peer
         * can revoke between it and here, whereas the renew tests and
         * renews in one compare-and-swap. */
        cetrafs_node_log_fencer(sb, my_node_id);
        cetrafs_sb_fence(sb, "our Node Registry lease was revoked, found while renewing it");
        goto reschedule;
    }
    if (ret == -EOWNERDEAD) {
        cetrafs_sb_fence(sb, "our Node Registry row is no longer ours (freed, or taken by another node or a repairer)");
        goto reschedule;
    }
    if (ret)
        pr_warn("heartbeat: failed to renew our own row: %d\n", ret);

    /* The heavy half runs as its OWN work item -- see
     * cetrafs_heartbeat_maint(). A read-only mount queues it too, for
     * the one retry it owes: see there. */
    if (!READ_ONCE(hb->stopping))
        queue_delayed_work(cetrafs_unbound_wq, &hb->maint, 0);

reschedule:
    return;
}

/*
 * Step 4 of the maintenance tick: sweep for stale peers whose per-node
 * journal flag still reads dirty and replay them -- the catch-all for a crashed
 * node that owned no ZG and held no lock anyone has since asked
 * about (the ZG-claim and lock-reclaim paths already replay a stale
 * node's journal themselves, promptly, at the moment it matters;
 * this sweep just makes sure nobody is missed entirely). The cheap
 * flag read gates the expensive mutex+scan, so a quiet cluster pays
 * one uncached block read per registered peer per tick.
 */
static void cetrafs_hb_sweep_stale_peers(struct super_block *sb, u32 my_node_id)
{
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    u32 count = raw_sb ? le32_to_cpu(raw_sb->node_table_count) : 0;
    /* One batch for the registry, then each row judged from it: 64
     * serial reads per tick, and each registered row read again to
     * judge it (audit P13). A row the batch shows stale
     * is judged again from a fresh read before anything acts on it
     * -- a fence is destructive, and the batch is older by every
     * row before it (rule 15). */
    bool batched = !READ_ONCE(cetrafs_hb_rows_serial) && cetrafs_node_prefetch_rows(sb);
    u32 n;
    int ret;

    if (batched)
        atomic64_inc(&cetrafs_hb_row_reads); /* the one batch */

    for (n = 0; n < count; n++) {
        cetrafs_node_entry_t ne;
        bool stale = false, dirty = false;

        if (n == my_node_id)
            continue;
        ret = batched ? cetrafs_node_get_entry_prefetched(sb, n, &ne) : cetrafs_node_get_entry(sb, n, &ne);
        if (!batched)
            atomic64_inc(&cetrafs_hb_row_reads);
        /* A device error means every remaining row will fail the
         * same way, so stop rather than grinding through all 64 --
         * each costs a full retry budget against a device that is
         * simply not there. Measured as the bulk of a ~500-line
         * log flood in eight seconds when the LUN went away. A
         * per-row error (a bad checksum on one row) is different
         * and still just skips that row. */
        if (ret == -EIO)
            break;
        /* Only a NODE can have crashed mid-operation. A row in
         * CETRAFS_NODE_STATE_REPAIR belongs to an offline tool that
         * owns no journal slice; treating it as a dead peer would
         * mean fencing and replaying on behalf of something that
         * was never writing through the journal at all. */
        if (ret || cetrafs_le32(ne.state) != CETRAFS_NODE_STATE_REGISTERED)
            continue;
        if (batched && (cetrafs_node_is_stale_entry(sb, n, &ne, &stale) || !stale))
            continue;
        atomic64_inc(&cetrafs_hb_row_reads);
        if (cetrafs_node_is_stale(sb, n, &stale) || !stale)
            continue;
        if (cetrafs_journal_node_is_dirty(sb, n, &dirty) || !dirty)
            continue;
        if (READ_ONCE(cetrafs_hb_replay_sweep_off))
            continue; /* TEST ONLY: see the parameter */

        /* Revoke its lease BEFORE replaying, exactly as the ZG-steal
         * and lock-reclaim paths do (zonegroup.c, lock.c). This was
         * the one replay site that did not, and it is the site where
         * nothing else has fenced the peer -- it exists precisely
         * for a node nobody has taken a ZG or a lock from.
         *
         * A dirty journal on a node that is merely SLOW rather than
         * dead means it is mid-operation, still holding that
         * operation's lock. Replaying blind-writes its recorded
         * block images over blocks it is still working, and zeroes
         * the slot headers it is still writing into -- destroying
         * the write-ahead protection of the very operation in
         * flight. That is the hazard journal.c's attach path
         * already names and waits out for our OWN area; here the
         * fence is what makes the peer stop.
         *
         * Only on the dirty path: fencing a stale-but-clean peer
         * every tick would force a remount on a node that is slow
         * and doing nothing wrong. We fence when we take its state,
         * which is what the other callers do too. */
        if (cetrafs_node_fence_peer(sb, n, "a stale node's dirty journal"))
            continue; /* not revoked: replaying now is the hazard above; next tick tries again */

        ret = cetrafs_journal_replay_node_scoped(sb, n, /*wait_for_claim=*/false, 0);
        if (ret && ret != -EEXIST) /* -EEXIST: another replay is at it; next tick */
            pr_warn("heartbeat: replay of stale node %u's journal failed: %d\n", n, ret);
    }
}

/*
 * Everything the tick does that is NOT the lease renewal: claim and
 * release Zone Groups, retry deferred namespace-lock releases, apply
 * peers' queued frees, replay a dead peer's journal.
 *
 * All of it writes to shared state, all of it can block on the device
 * for as long as the device feels like, and none of it has a deadline
 * -- which is exactly why it must not share a work item with the one
 * thing that does.
 */
static void cetrafs_heartbeat_maint(struct work_struct *work)
{
    struct cetrafs_heartbeat *hb = container_of(work, struct cetrafs_heartbeat, maint.work);
    struct super_block *sb = hb->sb;
    u32 my_node_id;
    u8 my_uuid[CETRAFS_NODE_UUID_LEN];
    int ret;

    if (cetrafs_hb_maint_delay_ms)
        msleep(cetrafs_hb_maint_delay_ms); /* test-only; see the parameter */
    if (READ_ONCE(hb->stopping))
        return; /* unmounting: cetrafs_heartbeat_stop() */

    /* Re-checked here, not inherited from the renewal that queued us:
     * a peer may have fenced us in between, and these are all writes we
     * would no longer have any right to make. */
    if (cetrafs_sb_is_fenced(sb))
        return;

    /* A grow somewhere in the cluster: catch up with the Block Groups
     * it added. One forced read of block 0 per tick, compared and
     * dropped when layout_gen has not moved -- never the BG table
     * (PERFORMANCE.md rule 5); only an actual grow walks the new
     * descriptors, once. Read-only mounts too: they read the new
     * space as soon as a peer writes there. */
    if (!READ_ONCE(cetrafs_layout_refresh_hb_off)) /* test-only; see the parameter */
        cetrafs_sb_layout_refresh(sb);

    /* Damage this mount found goes on the device once, so it outlives a
     * remount (cetrafs_superblock_t.fsck_needed_since). Read-only mounts
     * too: the mark is the volume's status, not a change to its data. */
    cetrafs_sb_record_damage(sb);

    /* Everything below WRITES to shared state: it claims and releases
     * Zone Groups, applies peers' queued frees to their bitmaps, and
     * replays dead peers' journals into their data regions. A read-only
     * mount does none of it. It does publish read-presence bits, though
     * -- that is what stops a peer destroying a file it is reading --
     * and a withdraw that failed is cleared by nobody else while this
     * node beats: every peer write-open, unlink and truncate of that file
     * got ETXTBSY for the life of the observer mount. So that retry, and
     * nothing else. */
    if (sb_rdonly(sb)) {
        cetrafs_lock_retry_presence(sb);
        return;
    }

    if (cetrafs_sb_get_node_id(sb, &my_node_id))
        return;

    ret = cetrafs_sb_get_node_uuid(sb, my_uuid);
    if (ret) {
        pr_warn("heartbeat: failed to get our own node uuid: %d\n", ret);
        return;
    }

    /* Allocation-bitmap blocks held from writeback (ioutil.c, audit
     * A-15) go out here at the latest -- a gated write, under
     * the lease just renewed: the boundaries write the allocations their
     * publishes need, and this bounds how long a free stays only in
     * memory. A failure keeps them held for the next tick. */
    {
        u64 hino = cetrafs_test_take(cetrafs_test_hold_record_ino);

        if (hino)
            cetrafs_test_hold_record(sb, hino); /* TEST ONLY: see the parameter */
    }
    if (!READ_ONCE(cetrafs_hb_held_flush_off))
        (void) cetrafs_held_flush_nowait(sb); /* never behind a writer waiting for space (A-4) */
    /* Pool debits our claims owe, once the racing give-back they wait
     * for has landed (cetrafs_pool_owed_settle(); a trylock, never
     * behind a claim). */
    cetrafs_pool_owed_settle(sb, false);
    /* Free counts accrued since the last beat: a close no longer flushes
     * them (lock.c), so this bounds how long a peer's statfs lags this
     * node's allocations -- one beat. O(groups dirtied since), as at
     * any boundary (docs/PERFORMANCE.md invariant 4). A failure keeps
     * them accrued for the next. */
    if (!READ_ONCE(cetrafs_hb_free_counts_off))
        (void) cetrafs_flush_dirty_free_counts(sb);
    /* A completed tree batch's journal entries, spent once they are a
     * beat old: their live time is bounded (cetrafs_journal_drain_aged()). */
    cetrafs_journal_drain_aged(sb, (unsigned long) cetrafs_sb_hb_interval_secs(sb) * HZ);

    /* Our row's frees-in-flight flag goes back down once nothing is in
     * flight (cetrafs_frees_begin()); peers' scrubs wait while it is up. */
    cetrafs_frees_heartbeat(sb);

    ret = cetrafs_zg_claim_unowned(sb, my_node_id, my_uuid, /*at_mount=*/false);
    if (ret)
        pr_warn("heartbeat: stale ZG reclaim pass failed: %d\n", ret);
    /* Zone Groups a free found full under a dead owner (M6): taken
     * over here, not in the freeing thread. */
    cetrafs_zg_adopt_wanted(sb, my_node_id);

    /* Apply any frees other nodes queued against ZGs we own
     * before the release-surplus pass below, so a ZG these frees
     * just emptied can be given back on this same tick. */
    /* Namespace locks we took and could not give back. Stale reclaim
     * will not come for them -- it fires for a node that stopped
     * heartbeating, and we are the one beating. */
    cetrafs_nslock_retry_deferred(sb);
    /* Same, for file locks: a lock this node kept because its last close
     * could not finish is reclaimed by nobody while we keep beating. */
    cetrafs_lock_retry_deferred(sb);
    /* Stale peers' reader bits the I/O-path verdict left for us: fenced
     * and cleared here, never from the data path (audit M-11). */
    cetrafs_lock_retry_reader_reclaims(sb, my_node_id);
    /* And presence bits: a live node's bit is cleared by nobody else. */
    cetrafs_lock_retry_presence(sb);
    /* And inode-number reclaim claims, for the same reason. */
    cetrafs_alloc_retry_reclaim(sb);
    /* And dead peers' journal areas whose replay claim we could not
     * release: their owner cannot mount past a live replayer. */
    cetrafs_journal_retry_release(sb);
    /* And cold-tree reconciles that could not read their record: a beat
     * is their backoff (cetrafs_lock_retry_cold()). */
    cetrafs_lock_retry_cold(sb);

    ret = READ_ONCE(cetrafs_hb_drain_off) ? 0 : cetrafs_zg_drain_pending_frees(sb, true);
    if (ret)
        pr_warn("heartbeat: pending-free drain pass failed: %d\n", ret);

    ret = cetrafs_zg_release_surplus(sb, my_node_id);
    if (ret)
        pr_warn("heartbeat: surplus ZG release pass failed: %d\n", ret);

    /* 4. stale peers with a dirty journal: fence, then replay. */
    cetrafs_hb_sweep_stale_peers(sb, my_node_id);
    atomic64_inc(&cetrafs_hb_sweeps);
}

/* This node's heartbeat period, for publishing in its registry row so
 * peers can floor their staleness window at several of OUR beats rather
 * than guessing from their own configuration. */
unsigned int cetrafs_heartbeat_interval_secs(struct super_block *sb)
{
    return cetrafs_sb_hb_interval_secs(sb);
}

int cetrafs_heartbeat_start(struct super_block *sb, struct cetrafs_heartbeat **out_hb)
{
    struct cetrafs_heartbeat *hb = kzalloc(sizeof(*hb), GFP_KERNEL);

    if (!hb)
        return -ENOMEM;

    hb->sb = sb;
    INIT_DELAYED_WORK(&hb->work, cetrafs_heartbeat_tick);
    INIT_DELAYED_WORK(&hb->maint, cetrafs_heartbeat_maint);
    queue_delayed_work(cetrafs_unbound_wq, &hb->work, msecs_to_jiffies(cetrafs_sb_hb_interval_secs(sb) * 1000));

    *out_hb = hb;
    return 0;
}

/* TEST ONLY: stop the renewal before waiting for a maintenance pass, as
 * before audit BM-23 (tests/kernel/unmount_maint_lease.sh). */
static bool cetrafs_hb_stop_tick_first;
cetrafs_test_param(hb_stop_tick_first, cetrafs_hb_stop_tick_first, bool, 0644);
MODULE_PARM_DESC(hb_stop_tick_first, "TEST ONLY: unmount stops the lease renewal before the maintenance pass");

/*
 * One maintenance pass now, waited for: at unmount, for claims whose
 * release is queued for the heartbeat's retry (a close whose boundary was
 * refused, say). The pass is the heartbeat's own work item, so it never
 * runs beside another; with the heartbeat stopped they would stay on the
 * device under our id and the unmount could not announce a clean
 * departure. Not once the heartbeat is stopping.
 */
void cetrafs_heartbeat_maint_now(struct cetrafs_heartbeat *hb)
{
    if (!hb || READ_ONCE(hb->stopping))
        return;
    mod_delayed_work(cetrafs_unbound_wq, &hb->maint, 0);
    flush_delayed_work(&hb->maint);
}

/*
 * cancel_delayed_work_sync() correctly handles a delayed_work that
 * re-arms itself from inside its own callback (it keeps retrying the
 * cancel until no further requeue beats it) -- no separate "stop"
 * flag needed. Safe to call with hb == NULL (every cetrafs_free_sb_info()
 * call site before fill_super() reaches cetrafs_heartbeat_start()).
 */
void cetrafs_heartbeat_stop(struct cetrafs_heartbeat *hb)
{
    if (!hb)
        return;

    if (READ_ONCE(cetrafs_hb_stop_tick_first)) {
        cancel_delayed_work_sync(&hb->work);
        cancel_delayed_work_sync(&hb->maint);
        kfree(hb);
        return;
    }
    /*
     * The maintenance pass first, with the renewal still running: a pass
     * can block on the device for as long as it likes (a replay, a
     * drain), and waiting for it with the renewal already cancelled let
     * the lease lapse during the unmount -- the mount then self-fenced
     * and could not record its clean departure, and its peers could
     * reclaim from it while it still wrote (audit BM-23).
     * 'stopping' keeps the tick from queuing another pass; one queued
     * before the tick saw it returns at once, and the second cancel
     * below waits for it.
     */
    WRITE_ONCE(hb->stopping, true);
    cancel_delayed_work_sync(&hb->maint);
    cancel_delayed_work_sync(&hb->work);
    cancel_delayed_work_sync(&hb->maint);
    kfree(hb);
}
