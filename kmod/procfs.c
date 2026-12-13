// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * procfs.c -- /proc/fs/cetrafs/<device>/ introspection.
 *
 * Read-only diagnostic text dumps, one subdirectory per mounted instance
 * (named by sb->s_id, the device's informational name -- same
 * /proc/fs/<fstype>/<device> convention ext4/nfsd/jbd2 use). Chosen over
 * /sys/fs/ per the original design discussion: sysfs's
 * one-value-per-attribute convention is a worse fit for multi-line text
 * dumps like these (the same reason ext4 exposes mb_groups this way
 * rather than through sysfs). Three files per mount, all read-only:
 *
 *  - info: topology + live usage -- block size, total/free blocks and
 *    inodes, ZG/BG counts and sizes, this node's own ZG/BG ownership.
 *  - properties: static format/feature info -- on-disk version, feature
 *    flags, and whether the underlying device supports atomic COMPARE
 *    AND WRITE (CAW), which the cluster's claims are built on.
 *  - cluster: the live Node Registry -- every non-FREE row's UUID,
 *    state, hb_seq, last_seen, and whether this node currently considers
 *    it stale.
 *  - controls: the one WRITABLE file -- per-mount switches an operator
 *    can flip on a live mount. See cetrafs_proc_controls_write().
 *
 * The read-only three are each a single seq_file view
 * (proc_create_single_data()) with 'sb' as private data -- no state of
 * their own beyond the live superblock they read fresh on every open,
 * so there is nothing to keep in sync.
 */
#define pr_fmt(fmt) "cetrafs: " fmt

#include <linux/blkdev.h>
#include <linux/fs.h>
#include <linux/moduleparam.h>
#include <linux/kernel.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/slab.h>

#include <linux/delay.h>
#include "kmod.h"

/* /proc/fs/cetrafs itself -- created once at module init (kmod.c), torn
 * down at module exit. Holds one subdirectory per mounted instance. */
static struct proc_dir_entry *cetrafs_proc_root;

int cetrafs_proc_module_init(void)
{
    cetrafs_proc_root = proc_mkdir("fs/cetrafs", NULL);
    if (!cetrafs_proc_root) {
        pr_err("failed to create /proc/fs/cetrafs\n");
        return -ENOMEM;
    }
    return 0;
}

void cetrafs_proc_module_exit(void)
{
    /* Recursive -- harmless even if a mount's subdirectory somehow
     * outlived its umount, which shouldn't be reachable: the VFS won't
     * let this module unload while any filesystem instance (and thus
     * its proc_mount_exit() call) is still outstanding. */
    proc_remove(cetrafs_proc_root);
    cetrafs_proc_root = NULL;
}

struct cetrafs_proc_mount {
    struct proc_dir_entry *dir;
};

/* TEST ONLY: a sweep reads on through an unmount and a kill, as before
 * audit 2026-11-15 BM-52 (tests/kernel/procfs_sweep_stops.sh). */
static bool cetrafs_proc_sweep_unstoppable;
cetrafs_test_param(proc_sweep_unstoppable, cetrafs_proc_sweep_unstoppable, bool, 0644);
MODULE_PARM_DESC(proc_sweep_unstoppable, "TEST ONLY: procfs sweeps ignore unmount and fatal signals");

/* TEST ONLY: each step of a procfs sweep sleeps this long, standing in
 * for a stalled device read (tests/kernel/procfs_sweep_stops.sh). */
static unsigned int cetrafs_proc_sweep_step_ms;
cetrafs_test_param(proc_sweep_step_ms, cetrafs_proc_sweep_step_ms, uint, 0644);
MODULE_PARM_DESC(proc_sweep_step_ms, "TEST ONLY: each procfs sweep step sleeps this many ms");

/*
 * Should a sweep stop before its next device read? The info and cluster
 * files read every Block Group, Zone Group or registry row in turn, each
 * an uninterruptible read; on a stalled device the reader hung for all
 * of them, unkillable, and unmount's proc_remove() waited for it (audit
 * 2026-11-15 BM-52). Now a kill, or an unmount under way, ends it at the
 * next step, with the file saying so.
 */
static bool cetrafs_proc_sweep_stop(struct seq_file *m, struct super_block *sb)
{
    unsigned int step = READ_ONCE(cetrafs_proc_sweep_step_ms);

    if (step)
        msleep(step); /* TEST ONLY: see the parameter */
    if (READ_ONCE(cetrafs_proc_sweep_unstoppable))
        return false;
    if (fatal_signal_pending(current) || cetrafs_sb_proc_closing(sb)) {
        seq_puts(m, "sweep: interrupted\n");
        return true;
    }
    return false;
}

/* Gap between whole-volume foreign-descriptor sweeps. Tunable because
 * statfs_no_bg_sweep.sh and statfs_keeps_bg_cache.sh OBSERVE statfs via
 * this file's counters -- rate-limiting it unconditionally made those
 * suites blind, which is a worse failure than the cost it saves. At 0
 * every read sweeps, which is what they set. */
static unsigned int cetrafs_bg_sweep_min_secs = CETRAFS_BG_SWEEP_MIN_SECS;
module_param_named(bg_sweep_min_secs, cetrafs_bg_sweep_min_secs, uint, 0644);
MODULE_PARM_DESC(bg_sweep_min_secs, "minimum seconds between foreign BG descriptor sweeps (0 = every info read)");

/* TEST ONLY: the cluster file's staleness check of row N-1 fails. */
static unsigned int cetrafs_cluster_stale_fail_row;
cetrafs_test_param(cluster_stale_fail_row, cetrafs_cluster_stale_fail_row, uint, 0644);
MODULE_PARM_DESC(cluster_stale_fail_row, "TEST ONLY: the cluster file cannot judge row N-1's staleness (0 = off)");

static int cetrafs_proc_info_show(struct seq_file *m, void *v)
{
    struct super_block *sb = m->private;
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    u64 free_inodes = 0, total_data_blocks = 0, free_data_blocks = 0, free_owned = 0, free_unowned = 0;
    u32 zg_count, bg_count, my_node_id, z, *members;
    int ret, stats_err = 0;

    if (!raw_sb)
        return -EINVAL;

    zg_count = le32_to_cpu(raw_sb->zone_group_count);
    bg_count = le32_to_cpu(raw_sb->block_group_count);

    /*
     * The answers that need NO device I/O come first, and nothing below
     * may abort before they are printed.
     *
     * This file used to print the live free-space figures first and
     * return their error, so a device that had gone away made the WHOLE
     * file -EIO -- and `fenced:` and `write_ready:` are exactly what an
     * operator wants when the device has gone away. Both are answerable
     * from memory. Found by pulling the device out from under a live
     * mount; nothing else reaches it.
     */
    if (cetrafs_sb_get_node_id(sb, &my_node_id))
        my_node_id = CETRAFS_NODE_ID_NONE;
    seq_printf(m, "this_node_id: %u\n", my_node_id);
    /* Mounting with zero owned ZGs is normal (every ZG already claimed
     * by a live peer), not a mount failure -- but it means this node
     * can't allocate a single new block until one frees up. Surfaced
     * here so that's visible without reading dmesg or inferring it
     * from a failed write. */
    seq_printf(m, "write_ready: %s\n", cetrafs_sb_owns_any_zg(sb) ? "yes" : "no");
    /* The cross-node exclusive open lock -- off means this mount claims no
     * lock and refuses no open (nofilelock; set at mount, fixed for life). */
    seq_printf(m, "file_lock: %s\n", cetrafs_sb_file_lock_enabled(sb) ? "on" : "off");
    seq_printf(m, "fenced: %s\n", cetrafs_sb_is_fenced(sb) ? "yes" : "no");
    /* Block 0's copy, as found at mount: ok, stale or bad (A-7). */
    seq_printf(m, "sb_copy: %s\n", cetrafs_sb_copy_state_name(sb));
    /* Why (docs/internal/ERRORS.md): none, fenced, lease, error,
     * corruption, manual or device_gone. 'fenced: yes' for every one of
     * them -- the state is the same, only the cause differs. */
    seq_printf(m, "stopped: %s\n", cetrafs_sb_stop_cause_name(sb));
    /* Damaged metadata found by this mount, every retry included; any
     * nonzero count means unmount everywhere and run fsck.cetra. */
    seq_printf(m, "corruptions: %u\n", cetrafs_sb_corruptions(sb));
    seq_printf(m, "fence_witness_reads: %llu\n", (unsigned long long) atomic64_read(&cetrafs_fence_witness_reads));
    seq_printf(m, "fallocate_alloc_calls: %ld\n", atomic_long_read(&cetrafs_falloc_alloc_calls));
    seq_printf(m, "fallocate_publishes: %llu\n", atomic64_read(&cetrafs_falloc_publishes));
    seq_printf(m, "zero_range_ahead: %llu\n", atomic64_read(&cetrafs_zero_range_ahead));
    seq_printf(m, "zero_range_ahead_fallbacks: %llu\n", atomic64_read(&cetrafs_zero_range_ahead_fallbacks));
    seq_printf(m, "fallocate_tree_lookups: %ld\n", atomic_long_read(&cetrafs_falloc_tree_lookups));
    {
        u64 rstalls, rcands, rrefused;

        /* Module-wide, not per mount: the refresh counters the suite reads. */
        cetrafs_refresh_counters(&rstalls, &rcands, &rrefused);
        seq_printf(m, "refresh_stalls: %llu\nrefresh_seq_candidates: %llu\nrefresh_seq_refused: %llu\n",
                   (unsigned long long) rstalls, (unsigned long long) rcands,
                   (unsigned long long) rrefused);
    }
    {
        u64 rdrops, rkept;

        cetrafs_refresh_cache_counters(&rdrops, &rkept);
        seq_printf(m, "refresh_cache_drops: %llu\nrefresh_cache_kept: %llu\n", (unsigned long long) rdrops,
                   (unsigned long long) rkept);
    }
    {
        u32 fnode = 0;
        u64 fsince = cetrafs_sb_fsck_needed(sb, &fnode);

        if (fsince)
            seq_printf(m, "fsck_needed: since %llu by row %u\n", (unsigned long long) fsince, fnode);
        else
            seq_printf(m, "fsck_needed: no\n");
    }
    /* The largest file on the layout this node holds: the capacity,
     * capped by the format (cetrafs_max_file_size_for(), zonegroup.c) --
     * what write, truncate and fallocate enforce. A live grow raises it;
     * sb->s_maxbytes is the format ceiling alone. */
    seq_printf(m, "max_file_size_bytes: %lld\n", (long long) cetrafs_sb_max_file_size(sb));

    seq_printf(m, "volume_uuid: %pUb\n", raw_sb->uuid); /* F-56 */
    seq_printf(m, "block_size: %u\n", le32_to_cpu(raw_sb->block_size));
    seq_printf(m, "total_blocks: %llu\n", (unsigned long long) le64_to_cpu(raw_sb->total_blocks));
    seq_printf(m, "zone_group_count: %u\n", zg_count);
    seq_printf(m, "block_group_count: %u\n", bg_count);
    seq_printf(m, "layout_gen: %llu\n", (unsigned long long) le64_to_cpu(raw_sb->layout_gen));
    seq_printf(m, "bg_size_blocks: %llu\n", (unsigned long long) le64_to_cpu(raw_sb->bg_size_blocks));

    seq_printf(m, "inodes_count: %llu\n", (unsigned long long) cetrafs_sb_inodes(sb));
    ret = cetrafs_sb_get_free_inodes(sb, &free_inodes);
    if (ret)
        seq_printf(m, "free_inodes: unavailable (%d)\n", ret);
    else
        seq_printf(m, "free_inodes: %llu\n", (unsigned long long) free_inodes);

    bool sweep_foreign = false;

    /*
     * Refresh the FOREIGN descriptors at most once per
     * CETRAFS_BG_SWEEP_MIN_SECS, not on every read of this file.
     *
     * Each refresh invalidates a descriptor, so the next read of it is
     * a 4 KiB device read plus a CRC. On a node owning one Zone Group
     * of sixteen, a sweep drops ~1900 of 2047 descriptors --
     * and anything polling this file (the Proxmox storage plugin, a
     * monitoring loop, me with a diagnostic one-liner) made the whole
     * volume's descriptors cold over and over. Measured on the
     * shared LUN as bg_desc_refreshed climbing from 3840 to 13440
     * while a guest was writing: ~9600 device reads competing with it.
     * docs/PERFORMANCE.md invariant 3 predicted exactly
     * this and named pvestatd as the trigger.
     *
     * The numbers below are explicitly a cache -- free counts accrue in
     * memory and reconcile at ownership boundaries -- so serving a few
     * seconds of staleness to a status poll costs nothing that matters,
     * while re-reading two thousand descriptors per poll costs the
     * allocator its warm cache mid-stream.
     */
    {
        unsigned long now = jiffies;
        unsigned long last = cetrafs_sb_bg_sweep_last(sb);
        /* Clamped, and in unsigned long: secs * HZ in 32 bits wrapped
         * for a large setting -- to a small interval as easily as to a
         * large one, sweeping on every read (audit 2026-11-11 P1). A
         * day is longer than anyone wants a status poll to lag. */
        unsigned long secs = min_t(unsigned int, READ_ONCE(cetrafs_bg_sweep_min_secs), 86400);

        if (!last || !secs || time_after(now, last + secs * HZ)) {
            cetrafs_sb_set_bg_sweep_last(sb, now);
            sweep_foreign = true;
        }
    }

    for (z = 0; z < bg_count; z++) {
        u64 total, free;

        if (cetrafs_proc_sweep_stop(m, sb)) {
            stats_err = -EINTR;
            break;
        }
        if (sweep_foreign)
            cetrafs_bg_desc_refresh_foreign(sb, z);
        ret = cetrafs_bg_data_block_stats(sb, z, &total, &free);
        if (ret) {
            stats_err = ret;
            break;
        }
        total_data_blocks += total;
        free_data_blocks += free;
        if (cetrafs_sb_bg_is_ours(sb, z))
            free_owned += free;
        else if (cetrafs_sb_bg_owner(sb, z) == CETRAFS_BG_OWNER_FREE)
            free_unowned += free;
    }
    if (stats_err) {
        seq_printf(m, "total_data_blocks: unavailable (%d)\n", stats_err);
        seq_printf(m, "free_data_blocks: unavailable (%d)\n", stats_err);
    } else {
        seq_printf(m, "total_data_blocks: %llu\n", (unsigned long long) total_data_blocks);
        seq_printf(m, "free_data_blocks: %llu\n", (unsigned long long) free_data_blocks);
        /* What THIS node can allocate: the free blocks of the Block
         * Groups it owns, and of the ones nobody owns (claimable). The
         * rest of free_data_blocks sits in groups a live peer owns, and
         * a node never takes space back from a live peer -- so a node
         * can return ENOSPC while free_data_blocks, and df, show room
         * (audit 2026-11-14 O4; docs/internal/LIMITATIONS.md). Zone
         * Groups no node owns are claimable too, and counted under
         * neither line. */
        seq_printf(m, "free_data_blocks_owned: %llu\n", (unsigned long long) free_owned);
        seq_printf(m, "free_data_blocks_unowned_bgs: %llu\n", (unsigned long long) free_unowned);
    }

    /*
     * How many compare-and-swaps this module has had REJECTED by the
     * device because the on-disk image had changed under them -- i.e.
     * how much genuine cross-node contention this host is seeing. Each
     * one was retried against a fresh image, so a rising count is
     * healthy traffic, not errors; a count stuck at zero on a volume
     * two nodes are both working means they are not actually meeting.
     *
     * Module-wide rather than per-mount (the counter lives in caw.c and
     * the primitive is shared), which is why it is not labelled with
     * this device.
     */
    seq_printf(m, "cas_miscompares: %llu\n", cetrafs_cas_miscompare_count());
    seq_printf(m, "cas_undecided_naps: %llu\n", atomic64_read(&cetrafs_cas_undecided_naps));
    seq_printf(m, "cas_ops: %llu\n", atomic64_read(&cetrafs_cas_ops));
    seq_printf(m, "record_writes: %llu\n", atomic64_read(&cetrafs_record_writes));
    seq_printf(m, "pending_free_appends: %llu\n", atomic64_read(&cetrafs_pending_appends));
    seq_printf(m, "held_store_retries: %llu\n", atomic64_read(&cetrafs_held_store_retries));
    seq_printf(m, "cas_unstamped: %llu\n", atomic64_read(&cetrafs_cas_unstamped));
    seq_printf(m, "cas_stamp_decided: %llu\n", atomic64_read(&cetrafs_cas_stamp_decided));
    seq_printf(m, "pf_append_reads: %llu\n", atomic64_read(&cetrafs_pf_append_reads));
    seq_printf(m, "pending_free_entries: %llu\n", atomic64_read(&cetrafs_pending_entries));
    seq_printf(m, "foreign_free_leaks: %llu\n", (u64) atomic64_read(&cetrafs_foreign_free_leaks));
    seq_printf(m, "scrub_reclaimed: %llu\n", atomic64_read(&cetrafs_scrub_reclaimed));
    seq_printf(m, "scrub_orphan_inodes_reclaimed: %llu\n", atomic64_read(&cetrafs_scrub_orphans));
    seq_printf(m, "scrub_cycles: %llu\n", atomic64_read(&cetrafs_scrub_cycles));
    seq_printf(m, "resv_releases: %llu\n", cetrafs_sb_resv_seq_range(sb, 0, 0)); /* node-wide */
    seq_printf(m, "scrub_inflight_skips: %llu\n", atomic64_read(&cetrafs_scrub_inflight_skips));
    seq_printf(m, "scrub_dead_journal_skips: %llu\n", atomic64_read(&cetrafs_scrub_dead_journal_skips));
    seq_printf(m, "scrub_dead_journal_kept: %llu\n", atomic64_read(&cetrafs_scrub_dead_journal_kept));
    seq_printf(m, "frees_announced: %llu\n", atomic64_read(&cetrafs_frees_announced));
    seq_printf(m, "scrub_last_run_unix: %llu\n", atomic64_read(&cetrafs_scrub_last_start));
    seq_printf(m, "scrub_last_run_ms: %llu\n", atomic64_read(&cetrafs_scrub_last_ms));
    /* Descriptor sweeps that LEFT this node's own BG descriptors cached
     * vs ones they forced back to the device. kept must rise on any
     * volume this node owns ZGs on -- it is what keeps
     * cetrafs_alloc_pick_bg()'s per-block reads off the wire. */
    seq_printf(m, "bg_desc_kept: %llu\n", atomic64_read(&cetrafs_bg_desc_kept));
    seq_printf(m, "bg_desc_refreshed: %llu\n", atomic64_read(&cetrafs_bg_desc_refreshed));
    /* Allocation-cursor hits vs full owned-BG scans in
     * cetrafs_alloc_pick_bg(), which runs once per allocated block.
     * scan climbing in step with cursor means the per-block path is
     * reading (and CRC-ing) every owned BG descriptor again. */
    seq_printf(m, "bg_pick_cursor: %llu\n", atomic64_read(&cetrafs_bg_pick_cursor));
    seq_printf(m, "bg_pick_scan: %llu\n", atomic64_read(&cetrafs_bg_pick_scan));
    seq_printf(m, "alloc_crumb_picks: %llu\n", atomic64_read(&cetrafs_alloc_crumb_picks));
    seq_printf(m, "dio_nowait_writes: %llu\n", atomic64_read(&cetrafs_dio_nowait_writes));
    seq_printf(m, "nowait_punts: %llu\n", atomic64_read(&cetrafs_nowait_punts));
    /* Descriptor reads by the LBA -> Block Group lookup once its
     * arithmetic missed (a grown volume, or an LBA in no region). */
    seq_printf(m, "bg_lookup_reads: %llu\n", atomic64_read(&cetrafs_bg_lookup_reads));
    /* CAS seeds a mutator refused and re-read fresh (torn or edited). */
    seq_printf(m, "cas_seed_refused: %llu\n", atomic64_read(&cetrafs_cas_seed_refused));
    seq_printf(m, "cas_seed_reverdicts: %llu\n", atomic64_read(&cetrafs_cas_seed_reverdicts));
    seq_printf(m, "cas_cache_seeds: %llu\n", atomic64_read(&cetrafs_cas_cache_seeds));
    /* ZG records copied torn (failed their own checksum after the copy) and re-read. */
    seq_printf(m, "zg_copy_torn: %llu\n", atomic64_read(&cetrafs_zg_copy_torn));
    seq_printf(m, "zg_unreadable: %u\n", cetrafs_sb_zg_unreadable_count(sb));
    seq_printf(m, "nslock_restarts: %llu\n", atomic64_read(&cetrafs_nslock_restarts));
    seq_printf(m, "nslock_silent_extends: %llu\n", atomic64_read(&cetrafs_nslock_silent_extends));
    seq_printf(m, "nslock_settle_deferred: %llu\n", atomic64_read(&cetrafs_nslock_settle_deferred));
    seq_printf(m, "nslock_restart_elsewhere: %llu\n", atomic64_read(&cetrafs_nslock_restart_elsewhere));
    seq_printf(m, "close_deferrals: %llu\n", atomic64_read(&cetrafs_close_deferrals));
    seq_printf(m, "convert_source_flushes: %llu\n", atomic64_read(&cetrafs_convert_source_flushes));
    seq_printf(m, "deferred_cap_flushes: %llu\n", atomic64_read(&cetrafs_deferred_cap_flushes));
    seq_printf(m, "deferred_room_refusals: %llu\n", atomic64_read(&cetrafs_deferred_room_refusals));
    seq_printf(m, "deferred_stale_sets: %llu\n", atomic64_read(&cetrafs_deferred_stale_sets));
    seq_printf(m, "deferred_window_losses: %llu\n", atomic64_read(&cetrafs_deferred_window_losses));
    seq_printf(m, "deferred_window_unverified: %llu\n", atomic64_read(&cetrafs_deferred_window_unverified));
    seq_printf(m, "wb_tree_walks: %llu\n", atomic64_read(&cetrafs_wb_tree_walks));
    /* Heartbeat maintenance passes that reached their end. */
    seq_printf(m, "hb_sweeps: %llu\n", atomic64_read(&cetrafs_hb_sweeps));
    seq_printf(m, "hb_row_reads: %llu\n", atomic64_read(&cetrafs_hb_row_reads));
    seq_printf(m, "zg_claim_replay_deferrals: %llu\n", atomic64_read(&cetrafs_zg_claim_replay_deferrals));
    seq_printf(m, "zg_claim_replay_skips: %llu\n", atomic64_read(&cetrafs_zg_claim_replay_skips));
    /* Existing-block mappings vs the blocks they covered. Equal means
     * every caller is coming back per 4 KiB; blocks > calls means
     * cetrafs_get_block() is answering with contiguous runs. */
    seq_printf(m, "map_calls: %llu\n", atomic64_read(&cetrafs_map_calls));
    seq_printf(m, "map_blocks: %llu\n", atomic64_read(&cetrafs_map_blocks));
    /* O_DIRECT writes finished through the page cache (each one a
     * synchronous flush under inode_lock), and O_DIRECT completions that
     * converted preallocated blocks. The first should stay at zero. */
    seq_printf(m, "dio_fallbacks: %llu\n", atomic64_read(&cetrafs_dio_fallbacks));
    seq_printf(m, "dio_converts: %llu\n", atomic64_read(&cetrafs_dio_converts));
    seq_printf(m, "cv_batches: %llu\n", atomic64_read(&cetrafs_cv_batches));
    seq_printf(m, "cv_batched: %llu\n", atomic64_read(&cetrafs_cv_batched));
    seq_printf(m, "cv_planned: %llu\n", atomic64_read(&cetrafs_cv_planned));
    seq_printf(m, "deferred_dev_read_batches: %llu\n", atomic64_read(&cetrafs_deferred_dev_read_batches));
    seq_printf(m, "deferred_exclusive_sets: %llu\n", atomic64_read(&cetrafs_deferred_exclusive_sets));
    seq_printf(m, "dio_shared_reads: %llu\n", atomic64_read(&cetrafs_dio_shared_reads));
    /* O_DIRECT overwrites of written blocks that ran under the SHARED
     * inode_lock (file.c, cetrafs_dio_overwrite_write()). */
    seq_printf(m, "dio_overwrites: %llu\n", atomic64_read(&cetrafs_dio_overwrites));
    seq_printf(m, "bmap_gate_walks: %llu\n", atomic64_read(&cetrafs_bmap_gate_walks));
    seq_printf(m, "bmap_gate_entries: %llu\n", atomic64_read(&cetrafs_bmap_gate_entries));
    seq_printf(m, "dio_privs_xattr_reads: %llu\n", atomic64_read(&cetrafs_dio_privs_xattr_reads));
    seq_printf(m, "zg_pending_deltas: %u\n", cetrafs_sb_pending_zg_deltas(sb));
    seq_printf(m, "journal_replays: %llu\n", atomic64_read(&cetrafs_journal_replays));
    seq_printf(m, "journal_replay_declines: %llu\n", atomic64_read(&cetrafs_journal_replay_declines));
    seq_printf(m, "file_cache_drops: %llu\n", (u64) atomic64_read(&cetrafs_file_cache_drops));
    seq_printf(m, "verdict_fills: %llu\n", atomic64_read(&cetrafs_verdict_fills));
    seq_printf(m, "settled_fills: %llu\n", atomic64_read(&cetrafs_settled_fills));
    seq_printf(m, "read_stamp_fills: %llu\n", atomic64_read(&cetrafs_read_stamp_fills));
    seq_printf(m, "verdict_fill_fences: %llu\n", atomic64_read(&cetrafs_verdict_fill_fences));
    seq_printf(m, "reader_reclaims_deferred: %llu\n", atomic64_read(&cetrafs_reader_reclaims_deferred));
    seq_printf(m, "journal_writes: %llu\n", atomic64_read(&cetrafs_journal_writes));
    seq_printf(m, "journal_op_refusals: %llu\n", atomic64_read(&cetrafs_journal_op_refusals));
    seq_printf(m, "record_op_refusals: %llu\n", atomic64_read(&cetrafs_record_op_refusals));
    seq_printf(m, "bmap_refusals: %llu\n", cetrafs_bmap_refusal_count());
    seq_printf(m, "held_refusals: %llu\n", cetrafs_held_refusal_count());
    seq_printf(m, "space_waits: %llu\n", atomic64_read(&cetrafs_space_waits));
    seq_printf(m, "close_space_waits: %llu\n", atomic64_read(&cetrafs_close_space_waits));
    seq_printf(m, "tree_refusals: %llu\n", cetrafs_tree_refusal_count());
    seq_printf(m, "alloc_damaged_skips: %llu\n", atomic64_read(&cetrafs_alloc_damaged_skips));
    seq_printf(m, "label_invalidations: %llu\n", atomic64_read(&cetrafs_label_invalidations));
    seq_printf(m, "refresh_ns_rereads: %llu\n", atomic64_read(&cetrafs_refresh_ns_rereads));
    seq_printf(m, "ext_cache_stale_refused: %llu\n", atomic64_read(&cetrafs_ext_cache_stale_refused));
    seq_printf(m, "late_claims_cleared: %llu\n", atomic64_read(&cetrafs_late_claims_cleared));
    seq_printf(m, "ns_recounts: %llu\n", atomic64_read(&cetrafs_ns_recounts));
    seq_printf(m, "layout_refreshes: %llu\n", atomic64_read(&cetrafs_layout_refreshes));
    seq_printf(m, "layout_refresh_calls: %llu\n", atomic64_read(&cetrafs_layout_refresh_calls));
    seq_printf(m, "tree_lock_violations: %llu\n", atomic64_read(&cetrafs_tree_lock_violations));
    seq_printf(m, "layout_refresh_refused: %llu\n", atomic64_read(&cetrafs_layout_refresh_refused));
    {
        u32 stray, missing;

        cetrafs_sb_owned_bgs_check(sb, &stray, &missing);
        seq_printf(m, "owned_bgs_stray: %u\n", stray);
        seq_printf(m, "owned_bgs_missing: %u\n", missing);
    }
    seq_printf(m, "owned_derive_overlaps: %llu\n", atomic64_read(&cetrafs_owned_derive_overlaps));
    seq_printf(m, "deferred_orphaned: %llu\n", atomic64_read(&cetrafs_deferred_orphaned));
    seq_printf(m, "deferred_adopted: %llu\n", atomic64_read(&cetrafs_deferred_adopted));
    seq_printf(m, "deferred_holds: %llu\n", atomic64_read(&cetrafs_deferred_holds));
    seq_printf(m, "tree_allocs: %llu\n", atomic64_read(&cetrafs_tree_allocs));
    seq_printf(m, "deferred_batches: %llu\n", atomic64_read(&cetrafs_batch_count));
    seq_printf(m, "deferred_batch_flushes: %llu\n", atomic64_read(&cetrafs_batch_flush_count));
    {
        int i;

        for (i = 0; i < CETRAFS_FL_NR; i++)
            seq_printf(m, "flushes_%s: %llu\n", cetrafs_flush_site_names[i],
                       atomic64_read(&cetrafs_flush_sites[i]));
    }
    seq_printf(m, "deferred_list_steps: %llu\n", atomic64_read(&cetrafs_deferred_list_steps));
    seq_printf(m, "update_crcs: %llu\n", atomic64_read(&cetrafs_update_crcs));
    seq_printf(m, "tail_lazy: %llu\n", atomic64_read(&cetrafs_tail_lazy));
    seq_printf(m, "reconcile_epoch_kept: %llu\n", atomic64_read(&cetrafs_reconcile_epoch_kept));
    seq_printf(m, "release_held_delta: %llu\n", atomic64_read(&cetrafs_release_held_delta));
    seq_printf(m, "release_journal_drains: %llu\n", atomic64_read(&cetrafs_release_journal_drains));
    seq_printf(m, "journal_aged_drains: %llu\n", atomic64_read(&cetrafs_journal_aged_drains));
    seq_printf(m, "journal_batch_nomem: %llu\n", atomic64_read(&cetrafs_journal_batch_nomems));
    /* Slots held by entries a failed write kept for replay. Nonzero is a
     * device that refused writes; at the slot count, journaled writes
     * fail until a rewrite of those blocks (or a remount) frees them. */
    seq_printf(m, "journal_slots_stuck: %llu\n", cetrafs_journal_held_slots(sb));
    seq_printf(m, "bg_geom_reads: %llu\n", atomic64_read(&cetrafs_bg_geom_reads));
    seq_printf(m, "pf_drains: %llu\n", atomic64_read(&cetrafs_pf_drains));
    seq_printf(m, "pf_whole_sweeps: %llu\n", atomic64_read(&cetrafs_pf_whole_sweeps));
    seq_printf(m, "pf_full_scans: %llu\n", atomic64_read(&cetrafs_pf_full_scans));
    seq_printf(m, "alloc_drain_waits: %llu\n", atomic64_read(&cetrafs_alloc_drain_waits));
    seq_printf(m, "pf_drain_holding: %d\n", cetrafs_pf_drain_holding_now());
    seq_printf(m, "pf_drain_blocks: %llu\n", atomic64_read(&cetrafs_pf_drain_blocks));
    seq_printf(m, "pf_drain_sweeps: %llu\n", atomic64_read(&cetrafs_pf_drain_sweeps));
    seq_printf(m, "pf_drain_held: %llu\n", atomic64_read(&cetrafs_pf_drain_held));
    seq_printf(m, "pf_drain_busy_waits: %llu\n", atomic64_read(&cetrafs_pf_drain_busy_waits));
    /* The device's cache mode, as the block layer has it now (an
     * operator may change it while mounted): "write back" means every
     * durability point is a device cache flush. */
    seq_printf(m, "write_cache: %s\n", bdev_write_cache(sb->s_bdev) ? "write back" : "write through");
    seq_printf(m, "discard_cmds: %llu\n", atomic64_read(&cetrafs_discard_cmds));
    seq_printf(m, "discard_blocks: %llu\n", atomic64_read(&cetrafs_discard_blocks));
    seq_printf(m, "discard_errors: %llu\n", atomic64_read(&cetrafs_discard_errors));
    seq_printf(m, "discard_refused: %llu\n", atomic64_read(&cetrafs_discard_refused));
    seq_printf(m, "discard_handback_bgs: %llu\n", atomic64_read(&cetrafs_discard_handback_bgs));
    seq_printf(m, "discard_handback_deferred: %llu\n", atomic64_read(&cetrafs_discard_handback_deferred));
    seq_printf(m, "discard_handback_unknown: %llu\n", atomic64_read(&cetrafs_discard_handback_unknown));
    seq_printf(m, "discard_handback_capped: %llu\n", atomic64_read(&cetrafs_discard_handback_capped));
    seq_printf(m, "discard_pending_bgs: %u\n", cetrafs_sb_discard_pending_count(sb));
    seq_printf(m, "trim_leaked_blocks: %llu\n", atomic64_read(&cetrafs_trim_leaked_blocks));
    seq_printf(m, "trim_quarantined: %llu\n", (unsigned long long) cetrafs_trim_quarantined_count(sb));
    seq_printf(m, "resv_span_blocks: %llu\n", (unsigned long long) cetrafs_resv_span_blocks(sb));
    seq_printf(m, "trim_held_zone_groups: %u\n", cetrafs_sb_zg_scrub_held_count(sb));
    {
        u64 q, dr, gu, c, bl;

        /* Inline discard (discard.c), this mount's: ranges noted by the
         * free paths, dropped for a full queue, dropped by the worker
         * giving up (pressure, unmount, off, a failing path), and the
         * discards it issued and the blocks they covered. */
        cetrafs_inline_discard_counts(sb, &q, &dr, &gu, &c, &bl);
        seq_printf(m, "inline_discard_queued: %llu\n", q);
        seq_printf(m, "inline_discard_dropped: %llu\n", dr);
        seq_printf(m, "inline_discard_gave_up: %llu\n", gu);
        seq_printf(m, "inline_discard_cmds: %llu\n", c);
        seq_printf(m, "inline_discard_blocks: %llu\n", bl);
    }
    seq_printf(m, "bg_recounts: %llu\n", atomic64_read(&cetrafs_bg_recounts));
    seq_printf(m, "bmap_crc_bad: %llu\n", atomic64_read(&cetrafs_bmap_crc_bad));
    seq_printf(m, "pf_drop_runs: %llu\n", atomic64_read(&cetrafs_pf_drop_runs));
    seq_printf(m, "pf_drop_blocks: %llu\n", atomic64_read(&cetrafs_pf_drop_blocks));
    /* Pending-free entries dropped for a stale stamp, and the scrub raises of free_gen behind them. */
    seq_printf(m, "pf_stale_drops: %llu\n", atomic64_read(&cetrafs_pf_stale_drops));
    seq_printf(m, "pf_apply_left_drops: %llu\n", (u64) atomic64_read(&cetrafs_pf_apply_left_drops));
    seq_printf(m, "bg_gen_bumps: %llu\n", atomic64_read(&cetrafs_bg_gen_bumps));
    seq_printf(m, "giveback_blocks: %llu\n", atomic64_read(&cetrafs_giveback_blocks));
    seq_printf(m, "meta_nospc: %llu\n", cetrafs_meta_nospc_count());
    seq_printf(m, "tree_half_full: %llu\n", atomic64_read(&cetrafs_tree_half_full));
    seq_printf(m, "close_nospc_drops: %llu\n", atomic64_read(&cetrafs_close_nospc_drops));
    seq_printf(m, "held_flush_batches: %llu\n", atomic64_read(&cetrafs_held_flush_batches));
    seq_printf(m, "held_unlisted: %llu\n", atomic64_read(&cetrafs_held_unlisted));
    seq_printf(m, "keep_lock_deferred: %llu\n", atomic64_read(&cetrafs_keep_lock_deferred));
    seq_printf(m, "dio_nospc_probes: %llu\n", atomic64_read(&cetrafs_dio_nospc_probes));
    seq_printf(m, "dio_nospc_found: %llu\n", atomic64_read(&cetrafs_dio_nospc_found));
    seq_printf(m, "held_listed: %lu\n", cetrafs_held_listed(sb));
    seq_printf(m, "ibmap_abandoned: %llu\n", atomic64_read(&cetrafs_ibmap_abandoned));
    seq_printf(m, "ibmap_busy_skips: %llu\n", atomic64_read(&cetrafs_ibmap_busy_skips));
    seq_printf(m, "convert_leaf_full: %llu\n", atomic64_read(&cetrafs_convert_leaf_full));
    seq_printf(m, "leaf_splits: %llu\n", atomic64_read(&cetrafs_leaf_splits));
    seq_printf(m, "convert_spills: %llu\n", atomic64_read(&cetrafs_convert_spills));
    seq_printf(m, "convert_units_widened: %llu\n", atomic64_read(&cetrafs_convert_widened));
    seq_printf(m, "convert_units_healed: %llu\n", atomic64_read(&cetrafs_convert_healed));
    seq_printf(m, "sparse_units: %llu\n", atomic64_read(&cetrafs_sparse_units));
    seq_printf(m, "sparse_unit_zero_failed: %llu\n", atomic64_read(&cetrafs_sparse_unit_zero_failed));
    seq_printf(m, "sparse_unit_elsewhere: %llu\n", atomic64_read(&cetrafs_sparse_unit_elsewhere));
    seq_printf(m, "alloc_run_claims: %llu\n", atomic64_read(&cetrafs_alloc_run_claims));
    seq_printf(m, "prezero_held: %u\n", cetrafs_prezero_held(sb));
    /* Data placement on the device's I/O boundary (alloc.c): this
     * mount's alignment, runs placed on it, and runs that found none
     * and were placed anyway. */
    seq_printf(m, "alloc_align_blocks: %u\n", cetrafs_sb_alloc_align(sb));
    seq_printf(m, "sparse_unit_blocks: %u\n", cetrafs_sb_unit_blocks(sb));
    seq_printf(m, "sparse_unit_source: %s\n", cetrafs_sb_unit_source(sb));
    seq_printf(m, "sparse_unit_volume_blocks: %u\n", cetrafs_sb_unit_volume(sb));
    seq_printf(m, "alloc_aligned: %llu\n", atomic64_read(&cetrafs_alloc_aligned));
    seq_printf(m, "alloc_align_fallbacks: %llu\n", atomic64_read(&cetrafs_alloc_align_fallbacks));
    seq_printf(m, "alloc_resv_last_resort: %llu\n", atomic64_read(&cetrafs_alloc_resv_last_resort));
    seq_printf(m, "place_hits: %llu\n", atomic64_read(&cetrafs_place_hits));
    seq_printf(m, "place_new: %llu\n", atomic64_read(&cetrafs_place_new));
    seq_printf(m, "place_taken: %llu\n", atomic64_read(&cetrafs_place_taken));
    seq_printf(m, "place_nostretch: %llu\n", atomic64_read(&cetrafs_place_nostretch));
    seq_printf(m, "place_claims: %llu\n", atomic64_read(&cetrafs_place_claims));
    seq_printf(m, "prezero_taken: %llu\n", atomic64_read(&cetrafs_prezero_taken));
    seq_printf(m, "prezero_misses: %llu\n", atomic64_read(&cetrafs_prezero_misses));
    seq_printf(m, "prezero_refilled: %llu\n", atomic64_read(&cetrafs_prezero_refilled));
    seq_printf(m, "prezero_zero_failed: %llu\n", atomic64_read(&cetrafs_prezero_zero_failed));
    seq_printf(m, "prezero_pressure_freed: %llu\n", atomic64_read(&cetrafs_prezero_pressure_freed));
    seq_printf(m, "prezero_expired: %llu\n", atomic64_read(&cetrafs_prezero_expired));
    seq_printf(m, "prezero_close_freed: %llu\n", atomic64_read(&cetrafs_prezero_close_freed));
    seq_printf(m, "prezero_left: %llu\n", atomic64_read(&cetrafs_prezero_left));
    seq_printf(m, "dio_hole_runs: %llu\n", atomic64_read(&cetrafs_dio_hole_runs));
    seq_printf(m, "dio_hole_run_blocks: %llu\n", atomic64_read(&cetrafs_dio_hole_run_blocks));
    seq_printf(m, "hole_cache_hits: %llu\n", atomic64_read(&cetrafs_hole_cache_hits));
    seq_printf(m, "tree_patches: %llu\n", atomic64_read(&cetrafs_tree_patches));
    seq_printf(m, "defrag_segments: %llu\n", atomic64_read(&cetrafs_defrag_segments));
    seq_printf(m, "defrag_claims: %llu\n", atomic64_read(&cetrafs_defrag_claims));
    seq_printf(m, "tree_patch_writes: %llu\n", atomic64_read(&cetrafs_tree_patch_writes));
    seq_printf(m, "convert_units_busy: %llu\n", atomic64_read(&cetrafs_convert_unit_busy));
    seq_printf(m, "tree_any_leaf_inserts: %llu\n", atomic64_read(&cetrafs_tree_any_leaf_inserts));
    seq_printf(m, "tree_move_reruns: %llu\n", atomic64_read(&cetrafs_tree_move_reruns));
    seq_printf(m, "zero_inplace_blocks: %llu\n", atomic64_read(&cetrafs_zero_inplace_blocks));
    seq_printf(m, "tree_blocks: %llu\n", atomic64_read(&cetrafs_tree_blocks));
    seq_printf(m, "tree_reads: %llu\n", atomic64_read(&cetrafs_tree_reads));
    seq_printf(m, "tree_reads_fresh: %llu\n", (u64) atomic64_read(&cetrafs_tree_reads_fresh));
    seq_printf(m, "tree_cold_marks: %llu\n", atomic64_read(&cetrafs_tree_cold_marks));
    seq_printf(m, "smap_hits: %llu\n", atomic64_read(&cetrafs_smap_hits));
    seq_printf(m, "smap_builds: %llu\n", atomic64_read(&cetrafs_smap_builds));
    seq_printf(m, "smap_windows: %llu\n", atomic64_read(&cetrafs_smap_windows));
    seq_printf(m, "tree_shared_skips: %llu\n", atomic64_read(&cetrafs_tree_shared_skips));
    /* The remembered-extent hit rate. Exposed because throughput alone
     * cannot tell a cache that works from one that silently never hits:
     * both look like SAN noise until the file is big enough. */
    seq_printf(m, "ext_cache_hits: %llu\n", atomic64_read(&cetrafs_ext_cache_hits));
    seq_printf(m, "ext_cache_misses: %llu\n", atomic64_read(&cetrafs_ext_cache_misses));
    seq_printf(m, "xmap_hits: %llu\n", atomic64_read(&cetrafs_xmap_hits));
    seq_printf(m, "xmap_builds: %llu\n", atomic64_read(&cetrafs_xmap_builds));
    seq_printf(m, "xmap_refused: %llu\n", atomic64_read(&cetrafs_xmap_refused));
    seq_printf(m, "xmap_build_fails: %llu\n", atomic64_read(&cetrafs_xmap_build_fails));
    seq_printf(m, "xmap_carried: %llu\n", atomic64_read(&cetrafs_xmap_carried));
    seq_printf(m, "xmap_carry_refused: %llu\n", atomic64_read(&cetrafs_xmap_carry_refused));
    seq_printf(m, "xmap_carry_refused_why: nomap=%llu retired=%llu drop=%llu stamp=%llu shape=%llu full=%llu overlap=%llu\n",
               atomic64_read(&cetrafs_xmap_carry_why[0]), atomic64_read(&cetrafs_xmap_carry_why[1]),
               atomic64_read(&cetrafs_xmap_carry_why[2]), atomic64_read(&cetrafs_xmap_carry_why[3]),
               atomic64_read(&cetrafs_xmap_carry_why[4]), atomic64_read(&cetrafs_xmap_carry_why[5]),
               atomic64_read(&cetrafs_xmap_carry_why[6]));
    seq_printf(m, "file_cache_reconciles: %llu\n", atomic64_read(&cetrafs_file_cache_reconciles));
    seq_printf(m, "file_cache_cold_parked: %u\n", cetrafs_sb_cold_parked_count(sb));
    seq_printf(m, "lock_suspends: %llu\n", atomic64_read(&cetrafs_lock_suspends));
    seq_printf(m, "lock_resumes: %llu\n", atomic64_read(&cetrafs_lock_resumes));
    seq_printf(m, "open_peer_settled: %llu\n", atomic64_read(&cetrafs_open_peer_settled));
    seq_printf(m, "open_peer_waits: %llu\n", atomic64_read(&cetrafs_open_peer_waits));
    seq_printf(m, "alloc_trust_cold: %llu\n", atomic64_read(&cetrafs_alloc_trust_cold));
    seq_printf(m, "peer_zeroed: %llu\n", atomic64_read(&cetrafs_peer_zeroed));
    seq_printf(m, "punch_early_refusals: %llu\n", atomic64_read(&cetrafs_punch_early_refusals));
    seq_printf(m, "punch_replans: %llu\n", atomic64_read(&cetrafs_punch_replans));
    seq_printf(m, "zero_grows: %llu\n", atomic64_read(&cetrafs_zero_grows));
    seq_printf(m, "zscan_marks: %llu\n", atomic64_read(&cetrafs_zscan_marks));
    seq_printf(m, "zscan_mark_fails: %llu\n", atomic64_read(&cetrafs_zscan_mark_fails));
    seq_printf(m, "zscan_passes: %llu\n", atomic64_read(&cetrafs_zscan_passes));
    seq_printf(m, "zscan_done: %llu\n", atomic64_read(&cetrafs_zscan_done));
    seq_printf(m, "zscan_stopped: %llu\n", atomic64_read(&cetrafs_zscan_stopped));
    seq_printf(m, "zscan_freed_blocks: %llu\n", atomic64_read(&cetrafs_zscan_freed));
    seq_printf(m, "zscan_kept_blocks: %llu\n", atomic64_read(&cetrafs_zscan_kept));
    seq_printf(m, "journal_replay_applied: %llu\n", atomic64_read(&cetrafs_journal_replay_applied));
    seq_printf(m, "journal_replay_skipped: %llu\n", atomic64_read(&cetrafs_journal_replay_skipped));
    /* Nonzero means replay caught an entry whose target another node had
     * already rewritten and refused to roll it back: a cross-node
     * corruption prevented. Worth alerting on. */
    seq_printf(m, "journal_replay_refused: %llu\n", atomic64_read(&cetrafs_journal_replay_refused));
    seq_printf(m, "journal_replay_torn: %llu\n", atomic64_read(&cetrafs_journal_replay_torn));
    seq_printf(m, "journal_replay_live_kept: %llu\n", atomic64_read(&cetrafs_journal_replay_live_kept));
    seq_printf(m, "journal_reused_kept: %llu\n", (u64) atomic64_read(&cetrafs_journal_reused_kept));
    seq_printf(m, "journal_replay_own_opener: %llu\n", atomic64_read(&cetrafs_journal_replay_own_opener));
    seq_printf(m, "journal_replay_scoped_ok: %llu\n", atomic64_read(&cetrafs_journal_replay_scoped_ok));
    seq_printf(m, "journal_replay_kept: %llu\n", atomic64_read(&cetrafs_journal_replay_kept));
    seq_printf(m, "evict_rereads_changed: %llu\n", atomic64_read(&cetrafs_evict_rereads_changed));
    seq_printf(m, "bmap_flush_batches: %llu\n", atomic64_read(&cetrafs_bmap_flush_batches));
    seq_printf(m, "flock_backouts: %llu\n", atomic64_read(&cetrafs_flock_backouts));
    seq_printf(m, "xattr_inplace_fallbacks: %llu\n", atomic64_read(&cetrafs_xattr_inplace_fallbacks));
    seq_printf(m, "defrag_stale_requests: %llu\n", atomic64_read(&cetrafs_defrag_stale_reqs));
    seq_printf(m, "defrag_pinned: %u\n", cetrafs_defrag_pin_count());
    seq_printf(m, "defrag_yields: %llu\n", atomic64_read(&cetrafs_defrag_yields));
    seq_printf(m, "bmap_flush_visits: %llu\n", atomic64_read(&cetrafs_bmap_flush_visits));
    seq_printf(m, "free_bmap_lookups: %llu\n", atomic64_read(&cetrafs_free_bmap_lookups));
    seq_printf(m, "pf_apply_bmap_lookups: %llu\n", atomic64_read(&cetrafs_pf_apply_bmap_lookups));
    seq_printf(m, "pf_apply_already_free: %llu\n", atomic64_read(&cetrafs_pf_apply_already_free));
    seq_printf(m, "pf_apply_deferred_dropped: %llu\n", atomic64_read(&cetrafs_pf_apply_deferred_dropped));
    seq_printf(m, "run_claim_bmap_lookups: %llu\n", atomic64_read(&cetrafs_run_claim_bmap_lookups));
    seq_printf(m, "defrag_run_bmap_lookups: %llu\n", atomic64_read(&cetrafs_defrag_run_bmap_lookups));
    seq_printf(m, "map_yields: %llu\n", atomic64_read(&cetrafs_map_yields));
    seq_printf(m, "enospc_rescans: %llu\n", atomic64_read(&cetrafs_enospc_rescans));
    seq_printf(m, "enospc_drain_rescans: %llu\n", atomic64_read(&cetrafs_enospc_drain_rescans));
    seq_printf(m, "alloc_adopt_skips: %llu\n", atomic64_read(&cetrafs_alloc_adopt_skips));
    seq_printf(m, "sweep_name_walks: %llu\n", atomic64_read(&cetrafs_sweep_name_walks));
    seq_printf(m, "release_visits: %llu\n", atomic64_read(&cetrafs_release_visits));
    seq_printf(m, "scrub_set_bytes_peak: %llu\n", atomic64_read(&cetrafs_scrub_set_bytes_peak));
    seq_printf(m, "scrub_cand_deferred: %llu\n", atomic64_read(&cetrafs_scrub_cand_deferred));
    seq_printf(m, "scrub_bmap_damaged: %llu\n", atomic64_read(&cetrafs_scrub_bmap_damaged));
    seq_printf(m, "scrub_free_calls: %llu\n", atomic64_read(&cetrafs_scrub_free_calls));
    seq_printf(m, "scrub_unknown_records: %llu\n", atomic64_read(&cetrafs_scrub_unknown_records));
    seq_printf(m, "scrub_shadow_foreign: %llu\n", atomic64_read(&cetrafs_scrub_shadow_foreign));
    seq_printf(m, "half_born_settled: %llu\n", atomic64_read(&cetrafs_half_born_settled));
    seq_printf(m, "scrub_inode_readahead: %llu\n", atomic64_read(&cetrafs_scrub_inode_ra));
    seq_printf(m, "defrag_passes: %llu\n", atomic64_read(&cetrafs_defrag_passes));
    seq_printf(m, "defrag_growth_cancels: %llu\n", atomic64_read(&cetrafs_defrag_growth_cancels));
    seq_printf(m, "defrag_step_us: %llu\n", atomic64_read(&cetrafs_defrag_step_us));
    seq_printf(m, "defrag_throttle_us: %llu\n", atomic64_read(&cetrafs_defrag_throttle_us));
    seq_printf(m, "defrag_backoffs: %llu\n", atomic64_read(&cetrafs_defrag_backoffs));
    seq_printf(m, "defrag_busy_us: %llu\n", atomic64_read(&cetrafs_defrag_busy_us));
    seq_printf(m, "defrag_steps: %llu\n", atomic64_read(&cetrafs_defrag_steps));
    seq_printf(m, "defrag_peak_iops: %llu\n", cetrafs_defrag_peak_iops(sb));
    seq_printf(m, "defrag_budget_iops: %llu\n", cetrafs_defrag_budget_iops(sb));
    seq_printf(m, "defrag_floor_iops: %llu\n", cetrafs_defrag_floor_iops(sb));
    seq_printf(m, "lock_yield_asks: %llu\n", atomic64_read(&cetrafs_lock_yield_asks));
    seq_printf(m, "defrag_max_step_blocks: %llu\n", atomic64_read(&cetrafs_defrag_max_step));

    /* Each Block Group's owner, counted in one pass rather than one per
     * Zone Group: 64 x 2047 lookups a read, a whole-table walk per line.
     * Without the memory, the per-line count below. */
    members = kvcalloc(zg_count ? zg_count : 1, sizeof(*members), GFP_KERNEL);
    if (members) {
        u32 b, nbg = le32_to_cpu(raw_sb->block_group_count);

        for (b = 0; b < nbg; b++) {
            u32 owner = cetrafs_sb_bg_owner(sb, b);

            if (owner < zg_count)
                members[owner]++;
        }
    }

    seq_puts(m, "\nzone_groups:\n");
    for (z = 0; z < zg_count; z++) {
        struct cetrafs_zg_info info;

        if (cetrafs_proc_sweep_stop(m, sb))
            break;
        /* Unmarked: a record repaired a moment ago shows as repaired,
         * not as the allocator's 30 s mark of it (zonegroup.c). */
        ret = cetrafs_zg_get_info_unmarked(sb, z, &info);
        if (ret) {
            /* Degrade, do not abort: the fields above this point are
             * answerable from memory and must survive a device that has
             * gone away. */
            seq_printf(m, "  zg %u: unavailable (%d)\n", z, ret);
            continue;
        }

        seq_printf(m, "  zg %u: owner=", z);
        if (info.owner_node_id == CETRAFS_NODE_ID_NONE)
            seq_puts(m, "none");
        else
            seq_printf(m, "%u%s", info.owner_node_id, info.owner_node_id == my_node_id ? " (this node)" : "");
        /* No per-ZG journal size anymore -- journals are per-node since
         * the per-node journal design (see the superblock's
         * node_journal_start/node_journal_blocks). */
        /* Membership is no longer a contiguous range the Zone Group
         * knows about, so this counts the Block Groups that name this
         * Zone Group as their owner. In memory, no device read -- and
         * it is the number an operator actually wants now that the
         * count changes over the volume's life. */
        {
            u32 b, n = 0, nbg = le32_to_cpu(raw_sb->block_group_count);

            if (members)
                n = members[z];
            else
                for (b = 0; b < nbg; b++)
                    if (cetrafs_sb_bg_owner(sb, b) == z)
                        n++;
            seq_printf(m, " block_groups=%u free_data_blocks=%llu\n", n, (unsigned long long) info.free_data_blocks);
        }
    }

    kvfree(members);
    return 0;
}

/* TEST ONLY: open info with seq_file's default buffer, as before -- the
 * control of tests/kernel/procfs_info_one_run.sh. */
static bool cetrafs_proc_info_unsized;
cetrafs_test_param(proc_info_unsized, cetrafs_proc_info_unsized, bool, 0644);
MODULE_PARM_DESC(proc_info_unsized, "TEST ONLY: info is opened with the default seq_file buffer (re-run on overflow)");

/*
 * The buffer sized for the whole file up front: seq_file runs ->show
 * again with a doubled buffer each time it overflows, and info is ~9 KiB
 * on a 64-Zone-Group volume -- three runs of every counter, ZG record
 * read and descriptor sweep for each read of the file, measured at
 * ~90 ms a read on a SAN LUN, ~30 ms of it per run. ~140 bytes a Zone
 * Group line, the fixed part well under 16 KiB; a guess too small only
 * costs the old retry.
 */
static int cetrafs_proc_info_open(struct inode *inode, struct file *file)
{
    struct super_block *sb = pde_data(inode);
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    size_t zgs = raw_sb ? le32_to_cpu(raw_sb->zone_group_count) : 0;

    if (READ_ONCE(cetrafs_proc_info_unsized))
        return single_open(file, cetrafs_proc_info_show, sb);
    return single_open_size(file, cetrafs_proc_info_show, sb, 16384 + zgs * 140);
}

static const struct proc_ops cetrafs_proc_info_ops = {
    .proc_open = cetrafs_proc_info_open,
    .proc_read = seq_read,
    .proc_lseek = seq_lseek,
    .proc_release = single_release,
};

static int cetrafs_proc_properties_show(struct seq_file *m, void *v)
{
    struct super_block *sb = m->private;
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    u64 incompat;
    bool first = true;

    if (!raw_sb)
        return -EINVAL;

    incompat = le64_to_cpu(raw_sb->features_incompat);

    seq_printf(m, "version: 0x%04x\n", le16_to_cpu(raw_sb->version));
    seq_printf(m, "block_size: %u\n", le32_to_cpu(raw_sb->block_size));
    /* The kernel's PAGE size, not the filesystem's block size, and the
     * reason it is worth reporting: where a page is one block the two
     * indices coincide and mixing them is invisible. A result -- a test
     * run, a bug report -- should say which of those worlds it came
     * from. arm64 can be built at 16K or 64K; everything here has been
     * exercised at 4K. */
    seq_printf(m, "kernel_page_size: %lu\n", PAGE_SIZE);
    /* settable: a developer build, whose TEST ONLY knobs can bend safety
     * checks; locked: a release build, which refuses them (M-30). */
#ifdef CETRAFS_TESTING
    seq_puts(m, "test_params: settable\n");
#else
    seq_puts(m, "test_params: locked\n");
#endif
    seq_printf(m, "blocks_per_page: %lu\n", PAGE_SIZE / CETRAFS_BLOCK_SIZE);
    seq_printf(m, "cluster_id (reserved): %u\n", le32_to_cpu(raw_sb->cluster_id));
    seq_printf(m, "features_compat: 0x%llx\n", (unsigned long long) le64_to_cpu(raw_sb->features_compat));
    seq_printf(m, "features_ro_compat: 0x%llx\n", (unsigned long long) le64_to_cpu(raw_sb->features_ro_compat));

    seq_printf(m, "features_incompat: 0x%llx (", (unsigned long long) incompat);
#define SHOW_FEAT(bit, name)                               \
    do {                                                   \
        if (incompat & (bit)) {                            \
            seq_printf(m, "%s%s", first ? "" : ",", name); \
            first = false;                                 \
        }                                                  \
    } while (0)
    SHOW_FEAT(CETRAFS_FEAT_INCOMPAT_EXTENTS, "EXTENTS");
    SHOW_FEAT(CETRAFS_FEAT_INCOMPAT_GLOBAL_ITBL, "GLOBAL_ITBL");
    SHOW_FEAT(CETRAFS_FEAT_INCOMPAT_NODE_REGISTRY, "NODE_REGISTRY");
#undef SHOW_FEAT
    seq_puts(m, ")\n");

    /* Atomic compare-and-swap capability of the backing device -- the
     * ONLY cross-node mutual exclusion this filesystem has. A device
     * reporting available=no can only ever be mounted by one node at a
     * time, which fs.c's foreign-claim mount gate enforces. */
    {
        const struct cetrafs_caw_info *caw = cetrafs_sb_caw(sb);

        if (caw)
            seq_printf(m, "caw: class=%s logical_block_size=%u max_caw_blocks=%u available=%s\n",
                       cetrafs_caw_class_name(caw->klass), caw->logical_block_size, caw->max_caw_blocks,
                       cetrafs_sb_caw_available(sb) ? "yes" : "no");
    }

    /* The one dynamic fact here: whether *this* device supports atomic
     * COMPARE AND WRITE. Every cross-node claim is a CAW on one record
     * (see caw.c), and without it the no-CAW fallback applies. */

    return 0;
}

static int cetrafs_proc_cluster_show(struct seq_file *m, void *v)
{
    struct super_block *sb = m->private;
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    u32 count, idx, my_node_id;
    int ret;

    if (!raw_sb)
        return -EINVAL;

    count = le32_to_cpu(raw_sb->node_table_count);

    ret = cetrafs_sb_get_node_id(sb, &my_node_id);
    if (ret)
        return ret;

    for (idx = 0; idx < count; idx++) {
        cetrafs_node_entry_t ne;
        bool stale = false;
        const u8 *u;

        if (cetrafs_proc_sweep_stop(m, sb))
            break;
        ret = cetrafs_node_get_entry(sb, idx, &ne);
        if (ret) {
            /* Degrade per row rather than failing the file: a device
             * that has gone away must not make the cluster view
             * unreadable, and an unreadable row IS information. -EIO
             * means every remaining row will fail the same way. */
            seq_printf(m, "node %u: unreadable (%d)\n", idx, ret);
            if (ret == -EIO)
                break;
            continue;
        }
        if (cetrafs_le32(ne.state) == CETRAFS_NODE_STATE_FREE)
            continue;
        if (cetrafs_le32(ne.state) == CETRAFS_NODE_STATE_REPAIR) {
            /* Not a node: an offline repairer holding the volume. Shown
             * because it is why mounts are being refused, and an
             * operator reading this file is usually asking exactly
             * that. */
            seq_printf(m, "row=%u REPAIR-IN-PROGRESS last_seen=%llu label=%*pE\n", idx,
                       (unsigned long long) cetrafs_le64(ne.last_seen), (int) strnlen(ne.label, sizeof(ne.label)),
                       ne.label);
            continue;
        }

        /* Per row, like the read above: one row whose staleness cannot
         * be judged cost the operator every row after it, the file
         * ending in an error (audit 2026-11-11 P2). */
        ret = READ_ONCE(cetrafs_cluster_stale_fail_row) == idx + 1 ? -EIO : cetrafs_node_is_stale(sb, idx, &stale);

        u = ne.node_uuid;
        seq_printf(m,
                   "node %u: state=%s uuid=%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x "
                   "hb_seq=%llu last_seen=%llu label=%*pE caps=0x%x stale_secs=%u departure=%s stale=%s "
                   "incarnation=%u%s\n",
                   idx, cetrafs_le32(ne.state) == CETRAFS_NODE_STATE_REGISTERED ? "REGISTERED" : "UNKNOWN", u[0], u[1], u[2], u[3],
                   u[4], u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15],
                   (unsigned long long) cetrafs_le64(ne.hb_seq), (unsigned long long) cetrafs_le64(ne.last_seen), (int) strnlen(ne.label, sizeof(ne.label)), ne.label,
                   cetrafs_le32(ne.caps), cetrafs_le32(ne.stale_secs),
                   cetrafs_le32(ne.departure) == CETRAFS_NODE_DEPART_CLEAN  ? "clean"
                   : cetrafs_le32(ne.departure) == CETRAFS_NODE_DEPART_DEAD ? "dead"
                   : cetrafs_le32(ne.departure) == CETRAFS_NODE_DEPART_NONE ? "none"
                                                                            : "invalid",
                   ret ? "unknown" : stale ? "yes" : "no", cetrafs_le32(ne.incarnation),
                   idx == my_node_id ? " (this node)" : "");
    }
    ret = 0;

    /* The grow gate, surfaced: yes iff every REGISTERED row advertises
     * live-grow support. An operator reads it to know whether a live
     * grow would be accepted now; the test reads it to prove the gate
     * flips when an old-style row (caps=0) is present. */
    seq_printf(m, "live_grow_ready: %s\n",
               cetrafs_cluster_all_advertise(sb, CETRAFS_NODE_CAP_LIVE_GROW) ? "yes" : "no");

    return 0;
}

/*
 * controls -- the one writable file. Reads back as "key: value" lines;
 * accepts "key=value" or "key value", one setting per write.
 *
 * Both switches exist for the same reason: the defragmenter pins a
 * file's cross-node EXCLUSIVE lock while it relocates, so a peer is
 * refused ANY open -- reads included -- for the duration. That is
 * accepted for a VM datastore, where one node owns an image anyway, and
 * wrong for a volume where it is not, so it has to be switchable on a
 * live mount rather than at build or mount time.
 *
 * All four defrag lines share the prefix; the two "_enabled" ones are
 * switches, the two others say what actually runs:
 *   defrag_enabled       off stops defragmentation entirely, the ioctl
 *                        included -- the only setting under which nothing
 *                        on this mount pins that lock for an optimisation.
 *   defrag_available     read-only: "no" on a nofilelock mount, where
 *                        every defrag is refused whatever the switches say.
 *   defrag_auto_enabled  off stops the background janitor alone; a
 *                        deliberate defrag.cetra run still works.
 *   defrag_auto_active   read-only: whether the janitor runs here -- the
 *                        module's auto_defrag gates every volume first.
 *   dead=<row>:<incarnation>  write-only: declare a power-fenced peer's
 *                row dead (cetrafs_node_declare_dead()).
 *
 * Per MOUNT, deliberately: the module params are module-wide, and one
 * node may own the images on this volume while another only reads them.
 * Not persisted -- a switch that survived a remount would be a mount
 * option or an on-disk flag, and this is neither.
 */
static int cetrafs_proc_controls_show(struct seq_file *m, void *v)
{
    struct super_block *sb = m->private;

    seq_printf(m, "defrag_enabled: %s\n", cetrafs_sb_defrag_enabled(sb) ? "on" : "off");
    /* Read-only, beside the switch: under nofilelock defrag is refused
     * (cetrafs_sb_defrag_allowed(), issue 13), whatever the switch says.
     * The switch alone told an operator it would run (audit 2026-11-06
     * L26). */
    seq_printf(m, "defrag_available: %s\n",
               cetrafs_sb_file_lock_enabled(sb) ? "yes"
               : cetrafs_defrag_nofilelock_refused() ? "no (nofilelock: no file lock to pin)"
                                                     : "yes (nofilelock: a file no peer has open)");
    seq_printf(m, "defrag_auto_enabled: %s\n", cetrafs_sb_auto_defrag_enabled(sb) ? "on" : "off");
    /* Read-only: the switch above is this volume's; the module's
     * auto_defrag (off by default) gates every volume, and the switch
     * alone would claim a janitor that never runs. */
    seq_printf(m, "defrag_auto_active: %s\n",
               !READ_ONCE(cetrafs_auto_defrag)        ? "no (module parameter auto_defrag=0)"
               : !cetrafs_sb_auto_defrag_enabled(sb) ? "no (switched off here)"
               : !cetrafs_sb_defrag_allowed(sb)      ? "no (defrag not available on this mount)"
                                                     : "yes");
    seq_printf(m, "hb_interval_secs: %u\n", cetrafs_sb_hb_interval_secs(sb));
    seq_printf(m, "stale_secs: %u\n", cetrafs_sb_stale_secs(sb));
    /* How long a Zone Group this node claimed or allocated in keeps its
     * empty Block Groups before the heartbeat hands them back (and
     * UNMAPs them): handback_grace=<secs>, 30 .. 1800. */
    seq_printf(m, "handback_grace_secs: %u\n", cetrafs_sb_handback_grace_secs(sb));
    /* MiB one beat's hand-back may UNMAP, the rest on later beats:
     * handback_discard_mib=<MiB>, 0 = no cap. */
    seq_printf(m, "handback_discard_mib: %u\n", cetrafs_sb_handback_discard_mib(sb));
    seq_printf(m, "shutdown: %s\n", cetrafs_sb_is_fenced(sb) ? "yes" : "no");
    /* The automatic UNMAP at Block Group hand-back (discard.c), and
     * whether the device takes discards at all -- "on" over a device
     * that does not is a switch with nothing behind it. */
    seq_printf(m, "discard: %s\n", cetrafs_sb_discard_enabled(sb) ? "on" : "off");
    seq_printf(m, "discard_supported: %s\n", cetrafs_discard_supported(sb) ? "yes" : "no");
    /* Inline discard (`-o discard`); in force only while `discard` is
     * on too. */
    seq_printf(m, "inline_discard: %s\n", cetrafs_inline_discard_on(sb) ? "on" : "off");
    return 0;
}

/* Serialises the timing pair; see the comment at its only user. */
static DEFINE_MUTEX(cetrafs_controls_lock);

/*
 * TEST ONLY: hold the timing pair's critical section open.
 *
 * The window between reading the other knob and writing this one is a
 * few instructions wide in production, which is why a cross-field
 * invariant could be broken by two concurrent writers for as long as it
 * was. See tests/kernel/controls_timing_race.sh.
 */
static unsigned int cetrafs_controls_delay_ms;
cetrafs_test_param(controls_delay_ms, cetrafs_controls_delay_ms, uint, 0644);
MODULE_PARM_DESC(controls_delay_ms, "TEST ONLY: pause inside a controls timing write");

static int cetrafs_proc_controls_open(struct inode *inode, struct file *file)
{
    return single_open(file, cetrafs_proc_controls_show, pde_data(inode));
}

static int cetrafs_proc_parse_bool(const char *val, bool *out)
{
    if (!strcmp(val, "on") || !strcmp(val, "1") || !strcmp(val, "yes") || !strcmp(val, "true")) {
        *out = true;
        return 0;
    }
    if (!strcmp(val, "off") || !strcmp(val, "0") || !strcmp(val, "no") || !strcmp(val, "false")) {
        *out = false;
        return 0;
    }
    return -EINVAL;
}

static ssize_t cetrafs_proc_controls_write(struct file *file, const char __user *ubuf, size_t len, loff_t *ppos)
{
    struct super_block *sb = pde_data(file_inode(file));
    char buf[64];
    char *key, *val;
    bool on;

    /* Every setting here changes how this node behaves in the cluster --
     * a shutdown fences it, the timing pair moves its lease -- so every
     * write needs CAP_SYS_ADMIN, not only write access to the file: a
     * root process with its capabilities dropped (a container) got
     * shutdown= and the timing through the file mode alone (N-234). */
    if (!capable(CAP_SYS_ADMIN))
        return -EPERM;

    /* An unparseable write changes NOTHING: the value is decoded and the
     * key recognised before anything is set, so a typo cannot leave half
     * a setting applied. */
    if (len == 0 || len >= sizeof(buf))
        return -EINVAL;
    if (copy_from_user(buf, ubuf, len))
        return -EFAULT;
    buf[len] = '\0';
    key = strim(buf);

    val = strpbrk(key, "= \t");
    if (!val)
        return -EINVAL;
    *val++ = '\0';
    val = strim(val);
    key = strim(key);

    /* The integer settings first: cluster TIMING, where a bool parse
     * would be nonsense.
     *
     * Bounded on both sides. Zero would mean "beat never" or "nothing
     * is ever stale", and a staleness window shorter than a couple of
     * beats declares a healthy peer dead on ordinary jitter -- the very
     * failure the peer-advertised floor exists to prevent, which is
     * still applied on top of whatever is set here. */
    if (!strcmp(key, "hb_interval_secs") || !strcmp(key, "stale_secs")) {
        unsigned int v;
        int trc = (int) len;

        if (kstrtouint(val, 10, &v))
            return -EINVAL;

        /*
         * The two knobs constrain EACH OTHER, so the pair is read,
         * checked and written under one lock.
         *
         * Each arm below reads the other value and then sets its own.
         * Two writers interleaving between those steps both pass their
         * own check and leave the pair violating the invariant: from
         * hb=10/stale=60, one setting hb=20 (60 >= 3x20, fine) and one
         * setting stale=30 (30 >= 3x10 against the OLD hb, fine) ends
         * at hb=20/stale=30 -- a staleness window shorter than the
         * minimum beats, which declares healthy peers dead. That is
         * precisely the failure the floor exists to prevent.
         *
         * One mutex for the module: writing this file is an operator
         * action, never a hot path.
         */
        mutex_lock(&cetrafs_controls_lock);

        if (!strcmp(key, "hb_interval_secs")) {
            /* Range, then the ratio against the CURRENT stale_secs. The
             * cross-field check is order-dependent on purpose: to widen
             * the beat, raise stale_secs first; to narrow it, narrow the
             * beat first. A one-knob interface would avoid that, but two
             * knobs match what ctest and the info file already use. */
            if (v < CETRAFS_HB_INTERVAL_MIN_SECS || v > CETRAFS_HB_INTERVAL_MAX_SECS) {
                pr_warn("%s: controls: hb_interval_secs=%u out of range [%u,%u]\n", sb->s_id, v,
                        CETRAFS_HB_INTERVAL_MIN_SECS, CETRAFS_HB_INTERVAL_MAX_SECS);
                { trc = -EINVAL; goto timing_out; }
            }
            if (cetrafs_sb_stale_secs(sb) < (unsigned int) CETRAFS_STALE_MIN_BEATS * v) {
                pr_warn("%s: controls: hb_interval_secs=%u would leave stale_secs=%u below %u beats; "
                        "raise stale_secs first\n",
                        sb->s_id, v, cetrafs_sb_stale_secs(sb), CETRAFS_STALE_MIN_BEATS);
                { trc = -EINVAL; goto timing_out; }
            }
            if (cetrafs_controls_delay_ms)
                msleep(cetrafs_controls_delay_ms); /* test-only: the gap between the cross-check and this write */
            cetrafs_sb_set_hb_interval_secs(sb, v);
        } else {
            if (v < CETRAFS_STALE_MIN_SECS || v > CETRAFS_STALE_MAX_SECS) {
                pr_warn("%s: controls: stale_secs=%u out of range [%u,%u]\n", sb->s_id, v, CETRAFS_STALE_MIN_SECS,
                        CETRAFS_STALE_MAX_SECS);
                { trc = -EINVAL; goto timing_out; }
            }
            if (v < (unsigned int) CETRAFS_STALE_MIN_BEATS * cetrafs_sb_hb_interval_secs(sb)) {
                pr_warn("%s: controls: stale_secs=%u is below %u x hb_interval_secs=%u\n", sb->s_id, v,
                        CETRAFS_STALE_MIN_BEATS, cetrafs_sb_hb_interval_secs(sb));
                { trc = -EINVAL; goto timing_out; }
            }
            if (cetrafs_controls_delay_ms)
                msleep(cetrafs_controls_delay_ms); /* test-only: the gap between the cross-check and this write */
            cetrafs_sb_set_stale_secs(sb, v);
        }
        pr_info("%s: controls: %s -> %u\n", sb->s_id, key, v);
timing_out:
        mutex_unlock(&cetrafs_controls_lock);
        return trc;
    }

    /* dead=<row>:<incarnation>: a cluster agent that has power-fenced a
     * host declares its row dead (cetrafs_node_declare_dead()). It lets
     * every node take the host's claims at once. */
    if (!strcmp(key, "dead")) {
        unsigned int row, inc;
        char tail;
        int dret;

        if (sscanf(val, "%u:%u%c", &row, &inc, &tail) != 2)
            return -EINVAL;
        dret = cetrafs_node_declare_dead(sb, row, inc);
        if (dret) {
            pr_warn("%s: controls: dead=%u:%u refused (%d)\n", sb->s_id, row, inc, dret);
            return dret;
        }
        pr_warn("%s: controls: row %u (incarnation %u) declared dead\n", sb->s_id, row, inc);
        return len;
    }

    /* retire_journal=<row>:<incarnation>: give up a dead node's journal
     * entries that will not settle -- a decommissioned host's
     * (cetrafs_journal_retire_node()). */
    if (!strcmp(key, "retire_journal")) {
        unsigned int row, inc, n = 0;
        char tail;
        int rret;

        if (sscanf(val, "%u:%u%c", &row, &inc, &tail) != 2)
            return -EINVAL;
        rret = cetrafs_journal_retire_node(sb, row, inc, &n);
        if (rret) {
            pr_warn("%s: controls: retire_journal=%u:%u refused (%d)\n", sb->s_id, row, inc, rret);
            return rret;
        }
        pr_warn("%s: controls: row %u's journal retired (%u entr%s given up)\n", sb->s_id, row, n,
                n == 1 ? "y" : "ies");
        return len;
    }

    /* release_discards=now: the operator's word that no hand-back UNMAP
     * sent before now can still land; groups held only for one are
     * released by the next hand-back pass (BM-48,
     * cetrafs_sb_waive_pending_discards()). Wrong, it lets an UNMAP
     * land on the next owner's data. */
    if (!strcmp(key, "release_discards")) {
        unsigned int n;

        if (strcmp(val, "now"))
            return -EINVAL;
        n = cetrafs_sb_waive_pending_discards(sb);
        pr_warn("%s: controls: %u Block Group(s) held for an outstanding discard released on the operator's word\n",
                sb->s_id, n);
        return len;
    }

    /* handback_grace=<secs>: how long a Zone Group this node claimed or
     * allocated in keeps its empty Block Groups before they are handed
     * back (cetrafs_sb_zg_in_handback_grace()). 30 s .. 30 min: below,
     * a fast writer churns again; above, an idle node parks capacity its
     * peers need. Space only, never safety: a kept group is this node's
     * either way. */
    if (!strcmp(key, "handback_grace")) {
        unsigned int v;

        if (kstrtouint(val, 10, &v) || v < CETRAFS_HANDBACK_GRACE_MIN_SECS ||
            v > CETRAFS_HANDBACK_GRACE_MAX_SECS)
            return -EINVAL;
        cetrafs_sb_set_handback_grace_secs(sb, v);
        pr_info("%s: controls: handback_grace -> %u s\n", sb->s_id, v);
        return len;
    }

    /* handback_discard_mib=<MiB>: how much one heartbeat's hand-back may
     * UNMAP (discard.c); the groups past it go on the next beats. 0 lifts
     * the cap. Pacing only: a kept group is this node's either way. */
    if (!strcmp(key, "handback_discard_mib")) {
        unsigned int v;

        if (kstrtouint(val, 10, &v) || v > (1U << 30))
            return -EINVAL;
        cetrafs_sb_set_handback_discard_mib(sb, v);
        pr_info("%s: controls: handback_discard_mib -> %u MiB\n", sb->s_id, v);
        return len;
    }

    /* shutdown=now: stop this mount at once, as a crash would
     * (cetrafs_sb_stop()) -- the software fence a cluster manager uses
     * before it reaches for power. Same as FS_IOC_SHUTDOWN with
     * NOLOGFLUSH, for whoever has a shell and no ioctl tool. One way:
     * the only way back is unmount and mount. */
    if (!strcmp(key, "shutdown")) {
        if (strcmp(val, "now"))
            return -EINVAL;
        cetrafs_sb_stop(sb, CETRAFS_STOP_MANUAL, "shutdown requested through procfs");
        return len;
    }

    if (cetrafs_proc_parse_bool(val, &on))
        return -EINVAL;

    if (!strcmp(key, "defrag_enabled"))
        cetrafs_sb_set_defrag_enabled(sb, on);
    else if (!strcmp(key, "defrag_auto_enabled"))
        cetrafs_sb_set_auto_defrag_enabled(sb, on);
    else if (!strcmp(key, "discard"))
        cetrafs_sb_set_discard_enabled(sb, on);
    else if (!strcmp(key, "inline_discard"))
        cetrafs_inline_discard_set(sb, on);
    else
        return -EINVAL;

    pr_info("%s: controls: %s -> %s\n", sb->s_id, key, on ? "on" : "off");
    return len;
}

static const struct proc_ops cetrafs_proc_controls_ops = {
    .proc_open = cetrafs_proc_controls_open,
    .proc_read = seq_read,
    .proc_lseek = seq_lseek,
    .proc_release = single_release,
    .proc_write = cetrafs_proc_controls_write,
};

/*
 * One subdirectory per mounted instance, named after sb->s_id (the
 * device's informational name -- already set by the VFS by the time
 * fill_super() runs, for a single-device filesystem like this one).
 * Called from fs.c's fill_super() once this node's identity/ZG
 * ownership/journal state are all established, since every show()
 * function above depends on them; torn down from cetrafs_free_sb_info(),
 * before anything else, so no reader can be mid-read against state
 * that's about to be freed.
 */
int cetrafs_proc_mount_init(struct super_block *sb, struct cetrafs_proc_mount **out_pm)
{
    struct cetrafs_proc_mount *pm;

    pm = kzalloc(sizeof(*pm), GFP_KERNEL);
    if (!pm)
        return -ENOMEM;

    pm->dir = proc_mkdir(sb->s_id, cetrafs_proc_root);
    if (!pm->dir) {
        kfree(pm);
        return -ENOMEM;
    }

    /* info and cluster read the device uncached on every read: root
     * only, or an unprivileged loop generates steady SAN I/O (audit
     * 2026-11-14 L6). properties is computed in memory. */
    if (!proc_create_data("info", 0400, pm->dir, &cetrafs_proc_info_ops, sb) ||
        !proc_create_single_data("properties", 0444, pm->dir, cetrafs_proc_properties_show, sb) ||
        !proc_create_single_data("cluster", 0400, pm->dir, cetrafs_proc_cluster_show, sb) ||
        !proc_create_data("controls", 0644, pm->dir, &cetrafs_proc_controls_ops, sb)) {
        proc_remove(pm->dir);
        kfree(pm);
        return -ENOMEM;
    }

    *out_pm = pm;
    return 0;
}

void cetrafs_proc_mount_exit(struct cetrafs_proc_mount *pm)
{
    if (!pm)
        return;

    proc_remove(pm->dir); /* recursive: removes the files under it too */
    kfree(pm);
}
