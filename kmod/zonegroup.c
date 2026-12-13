// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * zonegroup.c -- Zone Group ownership, and the allocation policy that
 * depends on it.
 *
 * Each node holds only the ZGs it needs: one when it has none (at mount,
 * or lazily from heartbeat.c's tick), and one more only when it actually
 * runs out of space in what it owns (cetrafs_alloc_pick_bg()). Claiming
 * every unowned ZG at mount instead would let the first node to touch a
 * fresh volume own the entire disk and starve every later mounter. With
 * N zone groups at most N nodes can hold write access at once, and that
 * holds only because each takes the minimum.
 *
 * The allocation policy lives here rather than in alloc.c because all it
 * needs is which ZGs this node owns; alloc.c stays ignorant of ZGs and
 * allocates from whatever bg_id it is handed.
 *
 * A claim is one atomic CAS of the ZG's hot sector, not a held lock.
 * Losing the race is normal clustering behaviour, not a mount failure:
 * we simply own fewer ZGs than we tried for. cetrafs_zg_claim_unowned()
 * also steals a ZG whose owner's heartbeat has gone stale, and
 * heartbeat.c calls it every tick, so a dead peer's ZGs come back
 * without anyone remounting.
 *
 * On a device with no atomic CAW, fs.c refuses the mount outright if any
 * peer is live -- see node.c's cetrafs_node_live_peer_exists(). That
 * question goes to the Node Registry, not to ZG ownership: a mounted
 * node may own no Zone Group at all.
 *
 * The ZG record's journal fields are deprecated and always zero;
 * journals are per-node areas owned by journal.c.
 */
#define pr_fmt(fmt) "cetrafs: " fmt

#include <linux/maple_tree.h>
#include <linux/buffer_head.h>
#include <linux/crc32c.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/stddef.h>
#include <linux/timekeeping.h>

#include "kmod.h"

/*
 * CRC32C over one half of a ZG block with that half's own checksum field
 * treated as zero -- processed in three pieces (head, 8 literal zero
 * bytes standing in for the field, tail) rather than copying the 4096-
 * byte struct onto the stack to zero it in place (it is a full block;
 * see alloc.c's comment on why that copy would be unsafe). Read-only.
 *
 * v0x0008 splits the record into an independently-checksummed HOT sector
 * (the CAS unit: ownership, free-block aggregate, lease stamps) and a
 * COLD remainder (mkfs-time BG geometry) -- see cetrafs.h. Two halves,
 * two checksums, so an atomic compare-and-swap of the hot sector alone
 * leaves the cold half's checksum valid.
 *
 * NOTE: simply *skipping* the checksum field's bytes is NOT equivalent
 * to zeroing it -- CRC32C's running state still advances on a zero byte,
 * it just advances differently than on the field's real value. Omitting
 * the explicit zero bytes produced a checksum that could never match
 * mkfs's, surfacing as every ZG read failing -EUCLEAN.
 */
static u32 cetrafs_zg_crc_half(const void *blk, size_t half_off, size_t half_len, size_t csum_off)
{
    static const u8 zero[8] = {0};
    const u8 *p = (const u8 *) blk + half_off;
    size_t rel = csum_off - half_off; /* checksum's offset within its own half */
    u32 crc = ~0U;

    crc = crc32c(crc, p, rel);
    crc = crc32c(crc, zero, sizeof(zero));
    crc = crc32c(crc, p + rel + sizeof(zero), half_len - rel - sizeof(zero));
    return ~crc;
}

static u32 cetrafs_zg_hot_crc(const void *blk)
{
    return cetrafs_zg_crc_half(blk, CETRAFS_ZG_HOT_OFF, CETRAFS_ZG_HOT_LEN,
                               offsetof(cetrafs_zone_group_t, hot_checksum));
}

/* The hot half's CRC over a CAS image of the record (caw.c's G-6 stamp). */
u32 cetrafs_zg_hot_image_crc(const void *blk)
{
    return cetrafs_zg_hot_crc(blk);
}

static u32 cetrafs_zg_cold_crc(const void *blk)
{
    return cetrafs_zg_crc_half(blk, CETRAFS_ZG_COLD_OFF, CETRAFS_ZG_COLD_LEN,
                               offsetof(cetrafs_zone_group_t, cold_checksum));
}


/* TEST ONLY: hold the gap between verifying a ZG record and copying it
 * (ms). The verify and the copy are two steps, and a patch of the cached
 * block landing in that gap is exactly what the buffer lock keeps out. */
static unsigned int cetrafs_zg_read_gap_ms;
cetrafs_test_param(zg_read_gap_ms, cetrafs_zg_read_gap_ms, uint, 0644);
MODULE_PARM_DESC(zg_read_gap_ms, "TEST ONLY: pause between verifying a ZG record and copying it");
/* TEST ONLY: verify and copy without the buffer lock (the pre-fix reader). */
static bool cetrafs_zg_read_unlocked;
cetrafs_test_param(zg_read_unlocked, cetrafs_zg_read_unlocked, bool, 0644);
MODULE_PARM_DESC(zg_read_unlocked, "TEST ONLY: copy a ZG record without the buffer lock");

/* Copies that failed their own checksum re-check after the memcpy: a torn
 * copy, which the reader discards and re-reads. Zero under the lock. */
atomic64_t cetrafs_zg_copy_torn = ATOMIC64_INIT(0);

static int __cetrafs_read_zg(struct super_block *sb, u32 zg_id, cetrafs_zone_group_t *out, bool first_cached,
                             bool use_mark);

static int cetrafs_read_zg(struct super_block *sb, u32 zg_id, cetrafs_zone_group_t *out)
{
    return __cetrafs_read_zg(sb, zg_id, out, false, true);
}

/* TEST ONLY: whole-table sweeps read each Zone Group record (statfs, the
 * claim scan) and each Block Group descriptor (the free-group claim) on
 * its own, as before audit 2026-11-14 P13/A4 -- the control of
 * tests/kernel/statfs_zg_batched.sh and enospc_scan_batched.sh. */
bool cetrafs_zg_prefetch_off;
cetrafs_test_param(zg_prefetch_off, cetrafs_zg_prefetch_off, bool, 0644);
MODULE_PARM_DESC(zg_prefetch_off, "TEST ONLY: table sweeps read each record on its own");

/*
 * Read every Zone Group record forced-fresh as ONE batch, for a sweep
 * that then reads each (cetrafs_zg_get_info_prefetched()): statfs, which
 * pvestatd polls every ~10 s, paid one serial round trip per record
 * (audit 2026-11-14 P13). Returns true when the batch landed.
 */
bool cetrafs_zg_prefetch_all(struct super_block *sb)
{
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    struct buffer_head **bhs;
    u32 n, i;
    bool ok;

    if (!raw_sb || READ_ONCE(cetrafs_zg_prefetch_off))
        return false;
    n = le32_to_cpu(raw_sb->zone_group_count);
    bhs = kcalloc(n, sizeof(*bhs), GFP_NOFS);
    if (!bhs)
        return false;
    ok = cetrafs_bread_uncached_batch(sb, le64_to_cpu(raw_sb->zg_table_start), n, bhs) == 0;
    if (ok)
        for (i = 0; i < n; i++)
            brelse(bhs[i]);
    kfree(bhs);
    return ok;
}

/* cetrafs_zg_get_info() whose first read takes the image a
 * cetrafs_zg_prefetch_all() just fetched; a tear is retried fresh. */
int cetrafs_zg_get_info_prefetched(struct super_block *sb, u32 zg_id, struct cetrafs_zg_info *out)
{
    cetrafs_zone_group_t *zg = kmalloc(sizeof(*zg), GFP_NOFS);
    int ret;

    if (!zg)
        return -ENOMEM;
    ret = __cetrafs_read_zg(sb, zg_id, zg, true, true);
    if (!ret) {
        out->owner_node_id = le16_to_cpu(zg->owner_node_id);
        out->free_data_blocks = le64_to_cpu(zg->free_data_blocks);
        out->pool_free_blocks = le64_to_cpu(zg->pool_free_blocks);
    }
    kfree(zg);
    return ret;
}

struct cetrafs_sr_zg_ctx {
    cetrafs_zone_group_t *out;
    u32 zg_id;
    bool unlocked;    /* read once: the lock and its unlock are paired on it */
    bool misdirected; /* out: a valid record of another group */
};

/* cetrafs_read_stable()'s judge for a Zone Group record: copied to c->out. */
static int cetrafs_sr_zg(struct buffer_head *bh, void *ctx)
{
    struct cetrafs_sr_zg_ctx *c = ctx;
    const cetrafs_zone_group_t *zg = (const cetrafs_zone_group_t *) bh->b_data;
    cetrafs_zone_group_t *out = c->out;
    bool ok;

    /* Verified and copied under the buffer lock, which every
     * in-place patch of a cached block takes: checked on the
     * live buffer and copied after, a patch landing in between
     * handed out an image the checksum never saw (audit L15).
     * The copy is then checked against its own checksum too: a
     * copy that fails it was torn, and is read again. */
    if (!c->unlocked)
        cetrafs_bh_read_lock(bh);
    ok = !cetrafs_record_tear_injected("ZG record") &&
         cetrafs_zg_hot_crc(bh->b_data) == (u32) le64_to_cpu(zg->hot_checksum) &&
         (u32) le64_to_cpu(zg->cold_checksum) == cetrafs_zg_cold_crc(bh->b_data);
    if (ok) {
        unsigned int gap = READ_ONCE(cetrafs_zg_read_gap_ms);

        if (gap)
            msleep(gap);
        memcpy(out, zg, sizeof(*out));
    }
    if (!c->unlocked)
        cetrafs_bh_read_unlock(bh);
    if (!ok)
        return CETRAFS_SR_TORN;
    /* Valid checksum, another group's id: a misdirected write or a
     * copied sector. Persistent, so not retried, and damage like a
     * record that never verifies -- not -EINVAL, which no sweep skips
     * and which took the mount, every claim scan and statfs down with
     * it (N-17). */
    if (le16_to_cpu(out->zg_id) != (u16) c->zg_id) {
        c->misdirected = true;
        return -EUCLEAN;
    }
    if (cetrafs_zg_hot_crc(out) == (u32) le64_to_cpu(out->hot_checksum) &&
        cetrafs_zg_cold_crc(out) == (u32) le64_to_cpu(out->cold_checksum))
        return 0;
    atomic64_inc(&cetrafs_zg_copy_torn);
    return CETRAFS_SR_TORN;
}

static int __cetrafs_read_zg(struct super_block *sb, u32 zg_id, cetrafs_zone_group_t *out, bool first_cached,
                             bool use_mark)
{
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    struct cetrafs_sr_zg_ctx c = {.out = out, .zg_id = zg_id, .unlocked = READ_ONCE(cetrafs_zg_read_unlocked)};
    bool misdirected;
    int ret;

    if (!raw_sb)
        return -EINVAL;
    if (zg_id >= le32_to_cpu(raw_sb->zone_group_count))
        return -EINVAL;
    /* Marked unreadable a moment ago: answered from the mark, not with
     * another quarter second of re-reads (cetrafs_sb_zg_unreadable_skip()). */
    if (use_mark && !READ_ONCE(cetrafs_zg_unreadable_fatal) && !cetrafs_sb_zg_owned_cached(sb, zg_id) &&
        cetrafs_sb_zg_unreadable_skip(sb, zg_id))
        return -EUCLEAN;

    /* Checksum-mismatch retries: ZG records are written
     * by compare-and-swap (claims/releases) or by their owner
     * (counter rollups), but READERS of them -- claim-eligibility scans,
     * procfs, cetrafs_zg_get_info() -- are deliberately lockless, so a
     * reader can observe a peer's in-flight 4 KiB record write torn. A
     * torn observation converges on re-read; only a persistent mismatch
     * is real corruption (cetrafs_read_stable()). */
    ret = cetrafs_read_stable(sb, le64_to_cpu(raw_sb->zg_table_start) + zg_id, CETRAFS_RECORD_READ_RETRIES,
                              CETRAFS_SR_CACHED_FRESH, !first_cached, cetrafs_sr_zg, &c, NULL, NULL);
    if (ret == 0)
        cetrafs_sb_zg_note_readable(sb, zg_id);
    if (ret != -EAGAIN && ret != -EUCLEAN)
        return ret;

    /*
     * Damaged, not torn. A record this node owns is its own metadata and
     * stays the corruption it always was. Any other is a group nobody
     * can claim until fsck rebuilds it -- and nothing more: failing every
     * mount, read-only ones included, and every tick of a node that owns
     * no group, over one record of a group it does not use (audit
     * 2026-11-15 B-14) took the whole volume down for one sector. Each
     * caller leaves it out; reported once.
     */
    misdirected = c.misdirected;
    if (cetrafs_sb_zg_owned_cached(sb, zg_id) || READ_ONCE(cetrafs_zg_unreadable_fatal)) {
        pr_err("ZG %u %s -- corrupted, not just a torn concurrent read\n", zg_id,
               misdirected ? "holds another group's record" : "failed its checksum repeatedly");
        cetrafs_sb_corrupt(sb, 0);
    } else {
        if (cetrafs_sb_zg_note_unreadable(sb, zg_id))
            pr_err("ZG %u: its record %s -- damaged; this node leaves the group alone "
                   "(no claim, no release) until `fsck.cetra -r` rebuilds it\n",
                   zg_id, misdirected ? "names another Zone Group" : "failed its checksum repeatedly");
        cetrafs_sb_zg_unreadable_rearm(sb, zg_id);
    }
    return -EUCLEAN;
}

/* TEST ONLY: an unreadable Zone Group record fails the mount, the tick
 * and statfs, as before B-14 (tests/kernel/zg_record_damaged.sh). */
bool cetrafs_zg_unreadable_fatal;
cetrafs_test_param(zg_unreadable_fatal, cetrafs_zg_unreadable_fatal, bool, 0644);
MODULE_PARM_DESC(zg_unreadable_fatal, "TEST ONLY: an unreadable Zone Group record fails whoever reads it");

/* An unreadable record (above) is left out of a sweep, not its end. */
static inline bool cetrafs_zg_skip_unreadable(int ret)
{
    return ret == -EUCLEAN && !READ_ONCE(cetrafs_zg_unreadable_fatal);
}

/* No whole-record ZG writer remains at runtime: ownership
 * changes go through cetrafs_zg_cas() on the hot sector, the free-block
 * aggregate through cetrafs_zg_adjust_free_blocks()'s batched cached
 * update, and the cold half is written only by mkfs. */


/* ---- ZG ownership as an atomic compare-and-swap --------------------
 *
 * owner_node_id lives in the ZG record's HOT sector (v0x0008), so a
 * claim or release is one CAS of that 512-byte region --
 * replacing the PR-mutexed read / decide / write / read-back-to-check
 * dance. The swap only lands if the sector is byte-for-byte what the
 * decision was made against, so losing the race is detected by the
 * device rather than inferred from a verify-read that could itself be
 * stale.
 *
 * Staleness of the current owner needs I/O (Node Registry) and so is
 * decided by the caller before the swap; the mutator is told the exact
 * owner id it may displace and rejects anything else.
 *
 * The free-block aggregate goes through the SAME compare-and-swap, once
 * per durability boundary rather than once per block. It used to be a
 * batched cached read-modify-write, on the reasoning that only a ZG's
 * own owner ever adjusts it -- true of
 * the FIELD, and beside the point: free_data_blocks shares the hot
 * sector with owner_node_id, and a cached update dirties the whole
 * 4096-byte block, so its write-back republishes whatever ownership
 * bytes were there when it was read. A peer that claimed the ZG in
 * between would have its claim reverted by an unrelated counter update,
 * hot checksum correctly recomputed, nothing to detect it, and both
 * nodes then allocating from one Zone Group.
 *
 * Deltas are accrued in memory (cetrafs_sb_accrue_zg_free()) and applied
 * by cetrafs_zg_apply_free_delta() below, so per-block allocation still
 * never touches the wire.
 */
struct cetrafs_zg_cas_ctx {
    u32 my_node_id;
    bool claim; /* true: take ownership; false: give it back */
    bool allow_steal;
    u32 steal_from;  /* meaningful only when allow_steal */
    u64 steal_seq;   /* ...and the hb_seq the stale verdict was made against */
    bool reassert;   /* a mount re-asserting a ZG it still owns: bump hb_seq */
    bool took_unowned; /* claim: the swap found the Zone Group unowned (released by its owner) */
    bool released;     /* release: this pass gave it back (not "it was not ours any more") */
    bool owner_moved;  /* -EBUSY because the owner is not who we expected, not a contended swap */
};

/*
 * The hot half of the image a mutator was handed, verified before any
 * of its fields is believed.
 *
 * The image comes off the device inside the swap, independently of
 * whatever the caller read: a mutator that keeps the fields it does not
 * change, then stamps a fresh checksum, turns a torn or corrupt record
 * into one that passes every check from then on. Same reasoning as
 * inode.c's namespace mutator; this is the Zone Group record's half of
 * it.
 *
 * -EUCLEAN, not a retry: cetrafs_cas_region() already re-reads and
 * re-runs the mutator on a MISCOMPARE, so a tear that settles never
 * reaches here.
 */
static bool cetrafs_zg_image_ok(const void *image)
{
    const cetrafs_zone_group_t *zg = image;

    return cetrafs_zg_hot_crc(image) == (u32) le64_to_cpu(zg->hot_checksum);
}

/* The refusal every Zone Group mutator but the pool's makes, said once
 * (the pool mutator also has to answer for groups it does not own). */
static int cetrafs_zg_image_refuse(const void *image)
{
    if (cetrafs_zg_image_ok(image))
        return 0;
    pr_warn_ratelimited("ZG CAS: the record on the device fails its checksum -- refusing to stamp a fresh one\n");
    return -EUCLEAN;
}

/* Only the hot half changes in any Zone Group swap; the cold half (and
 * its checksum) is outside the CAS region and still valid. */
static void cetrafs_zg_restamp(void *image)
{
    cetrafs_zone_group_t *zg = image;

    zg->hot_checksum = cpu_to_le64(0);
    zg->hot_checksum = cpu_to_le64((u64) cetrafs_zg_hot_crc(image));
}

static int cetrafs_zg_cas_mutate(void *image, unsigned int len, void *priv)
{
    int ret = cetrafs_zg_image_refuse(image);

    if (ret)
        return ret;

    struct cetrafs_zg_cas_ctx *ctx = priv;
    cetrafs_zone_group_t *zg = (cetrafs_zone_group_t *) image; /* hot fields only */
    u16 owner = le16_to_cpu(zg->owner_node_id);

    (void) len;

    ctx->took_unowned = false; /* this pass's, not a lost compare's */
    ctx->released = false;
    ctx->owner_moved = false;
    if (ctx->reassert) {
        if (owner != (u16) ctx->my_node_id) {
            ctx->owner_moved = true;
            return -EBUSY; /* a peer took it while we were away */
        }
    } else if (ctx->claim) {
        bool unowned = (owner == CETRAFS_NODE_ID_NONE);
        /* The owner id alone names a ROW, not an incarnation: the owner
         * remounting after the stale verdict re-asserts its ownership by
         * bumping hb_seq, and a steal must not land on top of that. */
        bool stealable =
            ctx->allow_steal && owner == (u16) ctx->steal_from && le64_to_cpu(zg->hb_seq) == ctx->steal_seq;

        if (owner == (u16) ctx->my_node_id)
            return 1; /* already ours -- nothing to swap */
        if (!unowned && !stealable) {
            ctx->owner_moved = true;
            return -EBUSY; /* a live peer owns it (or took it since we looked) */
        }

        ctx->took_unowned = unowned;
        zg->owner_node_id = cpu_to_le16((u16) ctx->my_node_id);
    } else {
        if (owner != (u16) ctx->my_node_id)
            return 1; /* not ours any more -- nothing to release */
        zg->owner_node_id = cpu_to_le16(CETRAFS_NODE_ID_NONE);
        ctx->released = true;
    }

    zg->hb_seq = cpu_to_le64(le64_to_cpu(zg->hb_seq) + 1);
    cetrafs_zg_restamp(image);
    return 0;
}

/* TEST ONLY, one-shot: the next Zone Group swap gives up as a contended
 * one does after its retries (-EBUSY, the mutator never run) -- the
 * control of tests/kernel/zg_reassert_contended.sh. */
static bool cetrafs_zg_cas_contended_once;
cetrafs_test_param(zg_cas_contended_once, cetrafs_zg_cas_contended_once, bool, 0644);
MODULE_PARM_DESC(zg_cas_contended_once, "TEST ONLY: the next Zone Group swap runs out of retries");
/* TEST ONLY: the next mount re-assert reads as beaten by a peer's steal
 * (the swap's answer when the owner moved), without running it; and the
 * old pass-1 count, which counted the group before the re-assert --
 * tests/kernel/zg_reassert_lost_claims.sh and its control (N-118). */
static bool cetrafs_zg_reassert_lost_once;
cetrafs_test_param(zg_reassert_lost_once, cetrafs_zg_reassert_lost_once, bool, 0644);
MODULE_PARM_DESC(zg_reassert_lost_once, "TEST ONLY: the next mount re-assert of a Zone Group reads as taken by a peer");
static bool cetrafs_zg_count_before_reattach;
cetrafs_test_param(zg_count_before_reattach, cetrafs_zg_count_before_reattach, bool, 0644);
MODULE_PARM_DESC(zg_count_before_reattach, "TEST ONLY: a mount counts a Zone Group as owned before re-asserting it");

static int cetrafs_zg_cas(struct super_block *sb, u32 zg_id, struct cetrafs_zg_cas_ctx *ctx)
{
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);

    if (!raw_sb)
        return -EINVAL;
    if (unlikely(READ_ONCE(cetrafs_zg_cas_contended_once)) && cetrafs_test_take(cetrafs_zg_cas_contended_once)) {
        ctx->owner_moved = false;
        return -EBUSY; /* test-only, see the knob */
    }
    return cetrafs_cas_record(sb, le64_to_cpu(raw_sb->zg_table_start) + zg_id, cetrafs_zg_cas_mutate, ctx);
}

/*
 * Read-only ZG summary for procfs.c's "info" dump: ownership, BG span,
 * cached free-block aggregate, and journal span, all converted out of
 * their on-disk __le* form. Not used by any claiming/allocation logic
 * above -- those read cetrafs_zone_group_t fields directly, each for
 * its own narrow purpose.
 */
static int __cetrafs_zg_get_info(struct super_block *sb, u32 zg_id, struct cetrafs_zg_info *out, bool use_mark)
{
    cetrafs_zone_group_t *zg = kmalloc(sizeof(*zg), GFP_KERNEL); /* heap, not stack -- see above */
    int ret;

    if (!zg)
        return -ENOMEM;

    ret = __cetrafs_read_zg(sb, zg_id, zg, false, use_mark);
    if (!ret) {
        out->owner_node_id = le16_to_cpu(zg->owner_node_id);
        out->free_data_blocks = le64_to_cpu(zg->free_data_blocks);
        out->pool_free_blocks = le64_to_cpu(zg->pool_free_blocks);
    }

    kfree(zg);
    return ret;
}

int cetrafs_zg_get_info(struct super_block *sb, u32 zg_id, struct cetrafs_zg_info *out)
{
    return __cetrafs_zg_get_info(sb, zg_id, out, true);
}

/*
 * The same, always from the device: a record marked unreadable is read
 * again rather than answered from the mark. For the procfs view, whose
 * reader has just repaired the record or is checking whether it is
 * damaged; the mark exists for the allocator's ENOSPC scans, which ask
 * for every record per failed block (cetrafs_sb_zg_unreadable_skip()).
 */
int cetrafs_zg_get_info_unmarked(struct super_block *sb, u32 zg_id, struct cetrafs_zg_info *out)
{
    return __cetrafs_zg_get_info(sb, zg_id, out, false);
}

/*
 * Adjust ZG #zg_id's free_data_blocks aggregate by 'delta' -- the
 * ZG-level counterpart to alloc.c's cetrafs_bg_adjust_free_blocks(),
 * called from there every time a BG's own free count changes, so fsck's
 * "ZG free_data_blocks == sum of its BGs'" cross-check holds. In memory
 * only: the delta is accrued (cetrafs_sb_accrue_zg_free()) and applied
 * to the record by cetrafs_flush_dirty_free_counts() at the next
 * durability boundary, one CAS per dirty Zone Group. Writing the record
 * per change would cost a device round trip per allocated block.
 */
int cetrafs_zg_adjust_free_blocks(struct super_block *sb, u32 zg_id, s64 delta)
{
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);

    if (!raw_sb)
        return -EINVAL;
    if (zg_id >= le32_to_cpu(raw_sb->zone_group_count))
        return -EINVAL;

    /* In memory only -- see the CAS design note above for why this must
     * not dirty the ZG block. cetrafs_flush_dirty_free_counts() applies
     * the accrued total at the next durability boundary. */
    cetrafs_sb_accrue_zg_free(sb, zg_id, delta);
    return 0;
}

struct cetrafs_zg_delta_ctx {
    s64 delta;
    u32 my_node_id;
    bool refused; /* the aggregate cannot take it (underflow) */
    struct super_block *sb;
    u32 zg_id;
    bool flight; /* a flush's: publish the count this swap writes */
};

static int cetrafs_zg_delta_mutate(void *image, unsigned int len, void *priv)
{
    struct cetrafs_zg_delta_ctx *ctx = priv;
    cetrafs_zone_group_t *zg = (cetrafs_zone_group_t *) image; /* hot fields only */
    s64 cur, want;
    int ret;

    (void) len;
    ret = cetrafs_zg_image_refuse(image);
    if (ret)
        return ret;
    cur = (s64) le64_to_cpu(zg->free_data_blocks);
    want = cur + ctx->delta;

    ctx->refused = false;
    if (!ctx->delta)
        return 1; /* nothing to do */
    /* Before this attempt's write is sent: statfs takes the count from
     * here on (cetrafs_sb_info.zg_flight_gen). */
    if (ctx->flight)
        cetrafs_sb_zg_flight_image(ctx->sb, ctx->zg_id, cur);

    /*
     * Ownership, checked against the IMAGE rather than this node's
     * cached belief, and inside the compare-and-swap so the answer
     * cannot go stale between the check and the write.
     *
     * The cached check in cetrafs_flush_dirty_free_counts() catches a
     * zone group we gave up ourselves. It cannot catch one a peer TOOK:
     * a node that was declared stale still has its own ownership bit
     * set locally and has no idea the ZG has moved. Applying the delta
     * then lands on an aggregate the new owner has just reconciled from
     * the bitmaps -- which already includes these frees, because the
     * bitmaps were updated while we still owned them -- so it double
     * counts the lot.
     *
     * Dropping it is correct rather than lossy, for that same reason:
     * the member Block Groups' counters and bitmaps are durable, and
     * the new owner's reconciliation is derived from them.
     */
    if (le16_to_cpu(zg->owner_node_id) != ctx->my_node_id) {
        pr_warn("ZG free delta %lld dropped: this zone group now belongs to node %u\n", (long long) ctx->delta,
                (unsigned) le16_to_cpu(zg->owner_node_id));
        return 1;
    }
    /* class 34: the owner check above makes this node the only writer
     * of deltas -- a peer's frees are queued, not credited here. Its
     * own two inverse moves are ordered: a Block Group claim credits
     * the aggregate BEFORE the group is allocatable, so no debit for it
     * can land first (cetrafs_bg_claim_free(); M4 found it after), and
     * a Zone Group claim recounts before anything can allocate. */
    if (want < 0) {
        /* The aggregate is a count, never negative. Getting here means
         * the deltas and the member BGs have already diverged, which
         * fsck cross-checks -- refuse rather than write a wrapped
         * u64 that would read as ~16 exabytes free. */
        pr_err("ZG free delta %lld would take the aggregate below zero (%lld)\n", (long long) ctx->delta,
               (long long) cur);
        ctx->refused = true;
        return -EINVAL;
    }

    zg->free_data_blocks = cpu_to_le64((u64) want);
    cetrafs_zg_restamp(image);
    return 0;
}

/*
 * Apply an accrued free-block delta to a ZG record with one
 * compare-and-swap of its hot sector. Called only from
 * cetrafs_flush_dirty_free_counts().
 *
 * A CAS rather than a write because the hot sector is also where
 * ownership lives: the swap is rejected if anything (a peer's claim, a
 * concurrent release) changed the sector since the read, and the retry
 * re-applies the delta to the new image -- so a counter update can never
 * republish stale ownership.
 */
/* ---- unowned-BG pool shard ------------------------------------------
 * pool_free_blocks counts the capacity of UNOWNED Block Groups sharded
 * to this ZG record (shard key: cetrafs_sb_zg_shard()). Unlike the
 * free aggregate above, a pool adjustment is NOT gated on owning the
 * ZG: the shard is a geometric bucket, and whoever wins the BG
 * descriptor's claim/release CAS owns the matching pool update -- that
 * CAS is what serializes adjusters, this one only has to apply the
 * delta atomically. */
struct cetrafs_zg_pool_ctx {
    s64 delta;
    struct super_block *sb;
    u32 zg_id;
};

static int cetrafs_zg_pool_mutate(void *image, unsigned int len, void *priv)
{
    struct cetrafs_zg_pool_ctx *ctx = priv;

    /*
     * The shard is any Zone Group's record, owned by us or not. A damaged
     * record of a group this node owns stays the corruption it is
     * (-EUCLEAN: the swap marks the volume). Any other is what a read
     * already treats as a group to leave alone until fsck rebuilds it
     * (cetrafs_read_zg(), B-14): this pool move fails like any other the
     * caller cannot land -- df off until fsck -- instead of marking the
     * whole volume corrupt, which under corruption=stop stopped the
     * mount over a record of a group it does not use (audit N-180).
     */
    if (!cetrafs_zg_image_ok(image)) {
        if (cetrafs_sb_zg_owned_cached(ctx->sb, ctx->zg_id) || READ_ONCE(cetrafs_zg_unreadable_fatal)) {
            pr_warn_ratelimited("ZG CAS: the record on the device fails its checksum -- refusing to stamp a fresh "
                                "one\n");
            return -EUCLEAN;
        }
        if (cetrafs_sb_zg_note_unreadable(ctx->sb, ctx->zg_id))
            pr_err("ZG %u: its record failed its checksum on a pool update -- damaged; this node leaves the group "
                   "alone until `fsck.cetra -r` rebuilds it\n",
                   ctx->zg_id);
        return -EBADMSG;
    }

    cetrafs_zone_group_t *zg = (cetrafs_zone_group_t *) image;
    s64 cur = (s64) le64_to_cpu(zg->pool_free_blocks);
    s64 want = cur + ctx->delta;

    (void) len;

    if (!ctx->delta)
        return 1; /* nothing to do */
    /* class 34: the pool is credited by a BG release and debited by a
     * claim, on different nodes. The release credits BEFORE the group
     * reads FREE and a claim debits only AFTER it read the group FREE
     * (cetrafs_bg_release_one() via cetrafs_bg_release_counters(),
     * bg_release_pool_order.sh), so a debit
     * always follows the credit it consumes. Two claims of one group
     * both read it FREE, and the second debit is refused here: if that
     * claim wins, it OWES the debit and lands it once the loser's
     * give-back is in (cetrafs_pool_owed_settle(),
     * bg_claim_racing_debit.sh), so the shard never passes through
     * zero. */
    if (want < 0) {
        /* A count, never negative: refuse rather than write a wrapped
         * u64. A racing claim lands here by design; every caller says
         * what a refusal means for it. */
        pr_info_ratelimited("ZG pool delta %lld would take the shard below zero (%lld) -- refused\n",
                            (long long) ctx->delta, (long long) cur);
        return -EINVAL;
    }
    zg->pool_free_blocks = cpu_to_le64((u64) want);
    cetrafs_zg_restamp(image);
    return 0;
}

int cetrafs_zg_adjust_pool_blocks(struct super_block *sb, u32 bg_id, s64 delta)
{
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    struct cetrafs_zg_pool_ctx ctx = {.delta = delta, .sb = sb};
    u32 zg_id;

    if (!raw_sb)
        return -EINVAL;
    zg_id = cetrafs_sb_zg_shard(raw_sb, bg_id);
    ctx.zg_id = zg_id;
    return cetrafs_cas_record(sb, le64_to_cpu(raw_sb->zg_table_start) + zg_id, cetrafs_zg_pool_mutate, &ctx);
}

/* ---- a live grow's pool credit, named (cetrafs_zone_group_t) --------
 * A grow credits each shard before it publishes the superblock; the
 * marker beside the count names the grow, so a credit whose grow never
 * published is taken back exactly once and a re-run never stacks a
 * second one on it (kmod/grow.c). */
struct cetrafs_zg_grow_ctx {
    u64 published_gen; /* credit: the layout_gen on the device, read under the growfs claim */
    u64 gen, id;       /* the grow: what it publishes, and its random id */
    u64 credit;        /* credit: what this shard gains; 0 = only heal */
    u64 took;          /* out: a dead grow's credit taken back */
};

/* Remove 'c' from the pool, at zero rather than below it: a pool that
 * cannot give back what a grow added was already wrong, fsck's to
 * report -- and understating is the direction that never hands out a
 * block twice. */
static void cetrafs_zg_grow_debit(cetrafs_zone_group_t *zg, u64 c)
{
    u64 cur = le64_to_cpu(zg->pool_free_blocks);

    if (c > cur)
        pr_err("ZG %u: a dead grow's pool credit (%llu) exceeds the shard (%llu) -- taking it to 0\n",
               le16_to_cpu(zg->zg_id), (unsigned long long) c, (unsigned long long) cur);
    zg->pool_free_blocks = cpu_to_le64(c > cur ? 0 : cur - c);
}

/* Step 1 of a grow, under its growfs claim: no other grow is live, so a
 * marker above the published layout_gen is a dead grow's -- take its
 * credit back in the same swap that records this one. */
static int cetrafs_zg_grow_credit_mutate(void *image, unsigned int len, void *priv)
{
    struct cetrafs_zg_grow_ctx *ctx = priv;
    cetrafs_zone_group_t *zg = image;
    u64 p, x;

    (void) len;
    ctx->took = 0;
    if (cetrafs_zg_image_refuse(image))
        return -EUCLEAN;
    p = le64_to_cpu(zg->pool_grow_gen);
    x = le64_to_cpu(zg->pool_grow_id);
    if (p == ctx->gen && x == ctx->id)
        return 1; /* this grow's credit is already here: an earlier attempt landed */
    if (p > ctx->published_gen) {
        ctx->took = le64_to_cpu(zg->pool_grow_credit);
        cetrafs_zg_grow_debit(zg, ctx->took);
        zg->pool_grow_gen = zg->pool_grow_id = zg->pool_grow_credit = cpu_to_le64(0);
    } else if (!ctx->credit) {
        return 1; /* settled or none, and nothing to add */
    }
    if (ctx->credit) {
        zg->pool_free_blocks = cpu_to_le64(le64_to_cpu(zg->pool_free_blocks) + ctx->credit);
        zg->pool_grow_gen = cpu_to_le64(ctx->gen);
        zg->pool_grow_id = cpu_to_le64(ctx->id);
        zg->pool_grow_credit = cpu_to_le64(ctx->credit);
    }
    cetrafs_zg_restamp(image);
    return 0;
}

/* Take back the credit of exactly the grow (gen, id), if it is still
 * the one the shard names; anything else is left alone. */
static int cetrafs_zg_grow_takeback_mutate(void *image, unsigned int len, void *priv)
{
    struct cetrafs_zg_grow_ctx *ctx = priv;
    cetrafs_zone_group_t *zg = image;

    (void) len;
    ctx->took = 0;
    if (cetrafs_zg_image_refuse(image))
        return -EUCLEAN;
    if (le64_to_cpu(zg->pool_grow_gen) != ctx->gen || le64_to_cpu(zg->pool_grow_id) != ctx->id)
        return 1; /* taken back already, or replaced by a later grow */
    ctx->took = le64_to_cpu(zg->pool_grow_credit);
    cetrafs_zg_grow_debit(zg, ctx->took);
    zg->pool_grow_gen = zg->pool_grow_id = zg->pool_grow_credit = cpu_to_le64(0);
    cetrafs_zg_restamp(image);
    return 0;
}

int cetrafs_zg_pool_grow_credit(struct super_block *sb, u32 zg_id, u64 published_gen, u64 gen, u64 id, u64 credit,
                                u64 *took)
{
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    struct cetrafs_zg_grow_ctx ctx = {.published_gen = published_gen, .gen = gen, .id = id, .credit = credit};
    int rc;

    *took = 0;
    if (!raw_sb || zg_id >= le32_to_cpu(raw_sb->zone_group_count))
        return -EINVAL;
    rc = cetrafs_cas_record(sb, le64_to_cpu(raw_sb->zg_table_start) + zg_id, cetrafs_zg_grow_credit_mutate, &ctx);
    if (rc == 1)
        rc = 0;
    if (!rc)
        *took = ctx.took;
    return rc;
}

int cetrafs_zg_pool_grow_takeback(struct super_block *sb, u32 zg_id, u64 gen, u64 id, u64 *took)
{
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    struct cetrafs_zg_grow_ctx ctx = {.gen = gen, .id = id};
    int rc;

    *took = 0;
    if (!raw_sb || zg_id >= le32_to_cpu(raw_sb->zone_group_count))
        return -EINVAL;
    rc = cetrafs_cas_record(sb, le64_to_cpu(raw_sb->zg_table_start) + zg_id, cetrafs_zg_grow_takeback_mutate, &ctx);
    if (rc == 1)
        rc = 0;
    if (!rc)
        *took = ctx.took;
    return rc;
}

/* The grow a shard names, read fresh: *gen 0 when none. */
int cetrafs_zg_pool_grow_marker(struct super_block *sb, u32 zg_id, u64 *gen, u64 *id)
{
    cetrafs_zone_group_t *zg = kmalloc(sizeof(*zg), GFP_KERNEL);
    int ret;

    if (!zg)
        return -ENOMEM;
    ret = cetrafs_read_zg(sb, zg_id, zg);
    if (!ret) {
        *gen = le64_to_cpu(zg->pool_grow_gen);
        *id = le64_to_cpu(zg->pool_grow_id);
    }
    kfree(zg);
    return ret;
}

static int __cetrafs_zg_apply_free_delta(struct super_block *sb, u32 zg_id, s64 delta, bool flight);

/* A delta that was never accrued (a claim's credit, a release's debit, a
 * reconcile's correction): under the aggregate's write right, so it never
 * lands under a flush in flight (cetrafs_sb_info.zg_flight_gen). */
int cetrafs_zg_apply_free_delta(struct super_block *sb, u32 zg_id, s64 delta)
{
    int ret = cetrafs_sb_zg_write_lock(sb, zg_id);

    if (ret)
        return ret;
    ret = __cetrafs_zg_apply_free_delta(sb, zg_id, delta, false);
    cetrafs_sb_zg_write_unlock(sb, zg_id);
    return ret;
}

/* The flush's apply: the caller holds the write right and the flight. */
int cetrafs_zg_flush_free_delta(struct super_block *sb, u32 zg_id, s64 delta)
{
    return __cetrafs_zg_apply_free_delta(sb, zg_id, delta, true);
}

static int __cetrafs_zg_apply_free_delta(struct super_block *sb, u32 zg_id, s64 delta, bool flight)
{
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    struct cetrafs_zg_delta_ctx ctx = {.delta = delta, .sb = sb, .zg_id = zg_id, .flight = flight};
    int ret;

    if (!raw_sb)
        return -EINVAL;
    if (zg_id >= le32_to_cpu(raw_sb->zone_group_count))
        return -EINVAL;
    ret = cetrafs_sb_get_node_id(sb, &ctx.my_node_id);
    if (ret)
        return ret;

    ret = cetrafs_cas_record(sb, le64_to_cpu(raw_sb->zg_table_start) + zg_id, cetrafs_zg_delta_mutate, &ctx);
    /* A delta the aggregate cannot take is CONSUMED, as the Block Group
     * side does (cetrafs_bg_apply_free_delta()): no retry turns it into
     * a fit, and every caller re-accrues a failed delta, so returning
     * the error made the flush fail on every tick for good -- sync_fs
     * erroring, the flock suspend refused, the surplus release never
     * completing (audit 2026-11-06 M4). The aggregate is out of step
     * with its members; the next claim of this Zone Group recounts it
     * from them, and fsck reports it meanwhile. */
    if (ctx.refused) {
        pr_err("ZG %u: dropping the delta -- the aggregate is out of step with its Block Groups, which the next "
               "claim (or fsck) repairs\n",
               zg_id);
        return 0;
    }
    return ret;
}

/*
 * The largest size any *single* file can ever grow to (via a sparse
 * ftruncate/truncate, before a single byte of real data backs most of
 * it) -- min(MAX_LFS_FILESIZE, the 2^32-block extent ceiling, the total
 * data capacity of every Block Group on the volume).
 *
 * design correction: this used to be a deliberately
 * pessimistic *per-node* worst case -- assume the Node Registry is
 * completely full and every other possible node holds only its minimum
 * one-ZG claim, so this node is guaranteed at most the smallest
 * leftover `k` ZGs. Found, by direct report against a real two-node
 * volume (9 ZGs, 2 live nodes, the mkfs default node_table_count=64
 * registry capacity), to be not just pessimistic but *wrong*: `k`
 * collapsed to 1 regardless of how many ZGs actually existed, so a
 * 9-ZG volume with only two real nodes using it reported the same
 * max_file_size_bytes as if it had only ever had room for one. That
 * per-node "worst case" was never actually a safety requirement --
 * cetrafs_zg_claim_unowned()/cetrafs_alloc_pick_bg()'s "claim one more
 * ZG on demand, only once the ones you own are full" policy means any
 * single node really can end up owning every ZG on the volume over its
 * own mount lifetime, if no peer needs them (the single-node case is
 * the clearest example: nothing stops it from eventually claiming
 * all of them). s_maxbytes's actual job is a structural ceiling on
 * what this volume's format could ever represent, not a per-node
 * fairness guarantee -- real allocation failure when ZGs are
 * genuinely owned elsewhere is already correctly handled by the
 * ordinary block allocator returning -ENOSPC, the same as any other
 * out-of-space condition, not by this value. Total ZG capacity is also
 * simply a more honest answer to "what's the biggest this file could
 * ever become": a node that never reaches that size isn't being lied
 * to by this ceiling, it's just not needed to grow that far.
 *
 * A function of the published layout's capacity and nothing else --
 * never of ownership or free space -- so every node holding the same
 * layout answers the same. It is NOT fixed for the life of the mount: a
 * live grow raises it. It used to be stamped into sb->s_maxbytes once
 * at mount, from fields its comment called "fixed at mkfs time and
 * never change at runtime" -- true until live grow, and after one a file
 * stopped at the size the volume had at mount: EFBIG at 3.5 GiB into a
 * VM image on a volume grown to 8 GiB, measured by ctest grow-twice
 * (2026-11-12). s_maxbytes is now the format ceiling alone
 * (data_blocks = U64_MAX) and the capacity is checked against the
 * current layout by cetrafs_sb_capacity_for() (fs.c).
 */
loff_t cetrafs_max_file_size_for(u64 data_blocks)
{
    u64 max_blocks;

    /* Clamp in block units before converting to bytes, to avoid
     * overflowing loff_t on the multiply -- real capacities are nowhere
     * near this, but MAX_LFS_FILESIZE itself is the contract either way.
     *
     * The second ceiling is the format's: an extent's logical block is
     * 48 bits (v0x000A), so the tree cannot address a block past 2^48
     * however much capacity the volume has. When it was 32 bits and
     * this clamp was missing, a 17 TiB volume let a write through at
     * offset 16 TiB, the logical block truncated, and it ALIASED offset
     * 0 of the same file -- measured: bytes written at 16 TiB read back
     * at offset 0. Every logical block is u64 now, with no narrowing
     * casts (M-42). */
    max_blocks = (u64) MAX_LFS_FILESIZE / CETRAFS_BLOCK_SIZE;
    if (max_blocks > CETRAFS_MAX_FILE_BLOCKS)
        max_blocks = CETRAFS_MAX_FILE_BLOCKS;
    if (data_blocks > max_blocks)
        data_blocks = max_blocks;
    return min_t(loff_t, (loff_t) (data_blocks * CETRAFS_BLOCK_SIZE), MAX_LFS_FILESIZE);
}

/*
 * Does any ZG already carry a claim belonging to a *live* node other
 * than 'my_node_id'? Used by fs.c's mount-time gate: on a device with
 * no atomic CAW, a live foreign claim here means there is no cross-node
 * exclusion to coexist with it under, so the caller refuses the whole
 * mount rather than guessing. 'my_node_id' must be this node's real,
 * already-registered row index (not CETRAFS_NODE_ID_NONE).
 *
 * an earlier phase: a foreign claim from a node whose heartbeat has
 * gone stale does *not* count here -- there's no live owner to unsafely
 * coexist with, and treating it as one would mean a no-CAW device could
 * never recover a ZG abandoned by a crashed peer without physically
 * re-partitioning the device, permanently defeating the reclaim path
 * on exactly the devices that need it most. A stale claim here is instead
 * left for cetrafs_zg_claim_unowned() (below) to actually reclaim, right
 * after this gate passes.
 */

/*
 * Try to claim ZG #zg_id for 'my_node_id'. Eligible if it's currently
 * unowned, or if it's owned by a *different* node whose Node Registry
 * heartbeat has gone stale for what "stale" means and its caveats).
 * Not an error if it's ineligible (owned by a node that's still alive)
 * -- *out_claimed just stays false, and this ZG's BG-data content is
 * never touched.
 *
 * Journal interaction: journals are
 * per-NODE now, so there is no per-ZG journal to replay at claim time
 * anymore. What remains is the ordering obligation on the stale-steal
 * branch: before claiming a ZG away from a stale node, that node's own
 * per-node journal is replayed (cetrafs_journal_replay_node()) before
 * the claim -- a surviving entry means it crashed
 * mid-operation, possibly mid-write of a metadata block in this very
 * ZG's data region, and that must be repaired before anyone builds on
 * those blocks. One-shot in practice: the dead node's journal flag goes
 * clean after the first successful replay, so stealing several of its
 * ZGs in a row pays for the scan once.
 *
 * Race safety of the claim itself: one compare-and-write of the ZG
 * record, as node.c's row claim -- only a swap that lands sets
 * *out_claimed.
 */
/*
 * Reconcile a Zone Group's free-space accounting against the bitmaps
 * that are the actual truth: every member Block Group's
 * cached count, then the ZG's own aggregate.
 *
 * WHEN this runs is the whole design. It is only correct at a moment
 * when this node provably owns the ZG and no peer can be mutating its
 * bitmaps -- which is exactly the instant ownership transfers to us,
 * and nowhere else. So it is called from cetrafs_zg_try_claim_one() on
 * a fresh claim or a steal from a stale peer, and on the re-attach path
 * ONLY at mount (a node re-attaching to its own ZG after its own crash
 * is precisely the case that needs it). It deliberately does NOT run on
 * the heartbeat tick's re-attach: that would scan every owned bitmap
 * every 15 seconds to repair something that cannot change while we hold
 * the ZG.
 *
 * The aggregate is corrected through cetrafs_zg_apply_free_delta(), a
 * compare-and-swap -- never a cached read-modify-write of the record.
 * The ZG's hot sector holds owner_node_id, maintained by CAS, and P1
 * showed that a cached update of any field in that block republishes
 * the ownership bytes as of its own read, silently reverting a peer's
 * steal with a correctly recomputed checksum.
 *
 * The accrued in-memory delta for this ZG was once described here as
 * "zero by construction (we have not allocated from a ZG we have only
 * just acquired)". That is false for a ZG this node owned BEFORE: lost
 * to a peer (or given back) and acquired again, it comes back with
 * whatever this node accrued the first time around and never flushed --
 * and a long-lived writer holds its delta for as long as it stays open,
 * which for a VM image is days. Those deltas describe effects the
 * recount below has just read out of the bitmaps, so they are DROPPED
 * here rather than applied on top of it. The BG half of the same
 * discard lives in cetrafs_sb_set_bg_epoch().
 */
/* TEST ONLY: one Zone Group reconcile pauses between dropping the
 * accrued delta and the recount (tests/kernel/zg_aggregate_drift.sh). */
static unsigned int cetrafs_zg_reconcile_stall_ms;
cetrafs_test_param(zg_reconcile_stall_ms, cetrafs_zg_reconcile_stall_ms, uint, 0644);
MODULE_PARM_DESC(zg_reconcile_stall_ms, "test-only: pause one Zone Group reconcile before its recount");

/* TEST ONLY: every ownership entry moves every member count's epoch with
 * its own swap, as before P3 -- the control of
 * tests/kernel/reattach_epoch_writes.sh. */
static bool cetrafs_reconcile_epoch_always;
cetrafs_test_param(reconcile_epoch_always, cetrafs_reconcile_epoch_always, bool, 0644);
MODULE_PARM_DESC(reconcile_epoch_always, "TEST ONLY: a clean re-attach or an unowned claim still rewrites every member count");

/* TEST ONLY: the recount of Block Group (this - 1) fails once with -EIO
 * (tests/kernel/zg_reconcile_member_fails.sh). 0 = off. */
static unsigned int cetrafs_reconcile_fail_bg;
cetrafs_test_param(reconcile_fail_bg, cetrafs_reconcile_fail_bg, uint, 0644);
MODULE_PARM_DESC(reconcile_fail_bg, "TEST ONLY: fail the next recount of Block Group (value - 1) with -EIO");

/* TEST ONLY: a Zone Group recount stops at its first failed member, as
 * before audit 2026-11-22 N-8 -- the control of the same suite. */
static bool cetrafs_reconcile_stop_on_fail;
cetrafs_test_param(reconcile_stop_on_fail, cetrafs_reconcile_stop_on_fail, bool, 0644);
MODULE_PARM_DESC(reconcile_stop_on_fail, "TEST ONLY: a Zone Group recount returns at its first failed member");

/* keep_epoch: the previous owner flushed every delta before giving the
 * Zone Group up (a clean departure, or a release), so no late delta can
 * arrive: a member whose count matches its bitmap keeps its epoch and is
 * not rewritten. Otherwise every member's epoch moves (P3). */
static int cetrafs_zg_reconcile_free_counts(struct super_block *sb, u32 zg_id, bool keep_epoch)
{
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    u64 truth = 0;
    u32 b, nbg;
    s64 stale = 0;
    bool truth_short = false;
    int ret, first_err = 0;

    if (!raw_sb)
        return -EINVAL;
    nbg = le32_to_cpu(raw_sb->block_group_count);

    /* Before the recount, not after: a delta taken afterwards could
     * include an allocation made while the scan ran, whose effect the
     * truth below already carries. */
    stale = cetrafs_sb_take_zg_free_delta(sb, zg_id);
    if (stale)
        pr_warn("ZG %u: dropping an accrued aggregate delta of %lld -- this claim recounts the members\n", zg_id,
                (long long) stale);
    {
        unsigned int pause = cetrafs_test_take(cetrafs_zg_reconcile_stall_ms);

        if (pause) {
            pr_info("ZG %u reconcile: delta dropped, pausing %u ms (test), claim mutex held=%d\n", zg_id, pause,
                    cetrafs_sb_zg_claim_busy(sb));
            msleep(pause); /* test-only; see the parameter */
        }
    }

    /* The members are asked of the Block Groups, not of a range
     * (docs/internal/BG-OWNERSHIP-DESIGN.md). Mount and claim only. */
    for (b = 0; b < nbg; b++) {
        u64 total, free;
        s64 delta;

        if (cetrafs_sb_bg_owner(sb, b) != zg_id)
            continue;
        /* A recount at mount scales with the volume: keep beating
         * (audit 2026-11-14 F1). A no-op once the heartbeat runs. */
        ret = cetrafs_sb_mount_beat(sb);
        if (ret)
            return ret;

        cetrafs_bg_prefetch_bitmap(sb, b);
        if (READ_ONCE(cetrafs_reconcile_fail_bg) == b + 1 &&
            cmpxchg(&cetrafs_reconcile_fail_bg, b + 1, 0) == b + 1)
            ret = -EIO; /* test-only; see the parameter */
        else
            ret = cetrafs_sb_zg_owned_cached(sb, zg_id)
                      ? cetrafs_bg_reconcile_free_count(sb, b, &delta, keep_epoch)
                      : cetrafs_bg_reconcile_free_count_uncached(sb, b, zg_id, &delta, keep_epoch);
        if (ret) {
            /* Never fails the claim: a ZG with an unreadable BG is
             * still better owned than left to nobody, and the ordinary
             * allocator reports the real error when it gets there. Nor
             * does it end the recount: returning here left every member
             * after this one with no count epoch, so each delta this
             * node flushed for them was refused and their counts drifted
             * from their bitmaps (N-8). The member's own count stands in
             * for its bitmap in the truth -- the best figure there is. */
            pr_err("ZG %u reconcile: BG %u could not be reconciled (%d)\n", zg_id, b, ret);
            if (!first_err)
                first_err = ret;
            if (READ_ONCE(cetrafs_reconcile_stop_on_fail))
                return ret; /* test-only; see the parameter (the delta stays dropped, as before) */
        }
        if (cetrafs_bg_data_block_stats(sb, b, &total, &free)) {
            truth_short = true;
            continue;
        }
        truth += free;
    }

    /* A member with no count at all leaves the truth short: the
     * aggregate stays as it was, and the delta taken for it goes back,
     * still the best account of what this node did to it. */
    if (truth_short) {
        if (stale)
            cetrafs_sb_accrue_zg_free(sb, zg_id, stale);
        return first_err ?: -EIO;
    }

    {
        struct cetrafs_zg_info info;
        s64 delta;

        ret = cetrafs_zg_get_info(sb, zg_id, &info);
        if (ret) {
            if (stale)
                cetrafs_sb_accrue_zg_free(sb, zg_id, stale); /* nothing corrected: as above */
            return ret;
        }

        delta = (s64) truth - (s64) info.free_data_blocks;
        if (delta == 0)
            return first_err;

        pr_warn("ZG %u: aggregate free_data_blocks=%llu but its Block Groups hold %llu -- correcting (drift %lld)\n",
                zg_id, info.free_data_blocks, truth, delta);
        ret = cetrafs_zg_apply_free_delta(sb, zg_id, delta);
        return ret ?: first_err;
    }
}

/* TEST ONLY: pause between a stale-owner verdict and the steal's swap
 * (tests/kernel/zg_steal_vs_reattach.sh). */
static unsigned int cetrafs_zg_steal_stall_ms;
cetrafs_test_param(zg_steal_stall_ms, cetrafs_zg_steal_stall_ms, uint, 0644);
MODULE_PARM_DESC(zg_steal_stall_ms, "TEST ONLY: pause before stealing a stale owner's zone group");

/* TEST ONLY: every Zone Group takeover waits for a peer's replay, the
 * heartbeat's too -- the control of ctest zg-claim-vs-replay. */
static bool cetrafs_zg_claim_always_waits;
cetrafs_test_param(zg_claim_always_waits, cetrafs_zg_claim_always_waits, bool, 0644);
MODULE_PARM_DESC(zg_claim_always_waits, "TEST ONLY: the heartbeat's Zone Group takeover waits for a peer's replay");

atomic64_t cetrafs_zg_claim_replay_deferrals = ATOMIC64_INIT(0);
/* Claims that did not replay a dead owner's journal a second time under
 * the claim mutex (F-43). */
atomic64_t cetrafs_zg_claim_replay_skips = ATOMIC64_INIT(0);
/* TEST ONLY: a claim recounts over the layout it has, without catching
 * up with the device first -- the control of
 * tests/kernel/zg_claim_behind_grow.sh. */
static bool cetrafs_zg_claim_layout_stale;
cetrafs_test_param(zg_claim_layout_stale, cetrafs_zg_claim_layout_stale, bool, 0644);
MODULE_PARM_DESC(zg_claim_layout_stale, "TEST ONLY: a Zone Group claim recounts without refreshing the layout");

struct cetrafs_zg_finish;
static bool cetrafs_zg_settle_locked; /* the parameter, declared further down */
static int __cetrafs_zg_try_claim_one(struct super_block *sb,
                                      u32 zg_id,
                                      u32 my_node_id,
                                      bool at_mount,
                                      bool may_wait,
                                      bool *out_claimed,
                                      struct cetrafs_zg_finish *fin,
                                      u32 replayed);

/* Under the node's claim mutex: a claim recounts the Zone Group before
 * caching it as ours, and a concurrent tick's re-attach -- which sees
 * the device already naming this node -- would otherwise cache it in
 * the middle of that recount (audit 2026-11-06 M4). */
/* may_wait: taking a dead owner's Zone Group waits for a live peer
 * already replaying that owner's journal. The heartbeat passes false:
 * it leaves the Zone Group for its next tick instead -- a wait here holds
 * the claim mutex, so every writer of this node that needs a Zone Group
 * would wait behind it, and the maintenance pass with it. */
static int cetrafs_zg_settle_owner(struct super_block *sb, u32 zg_id, u32 my_node_id, bool may_wait, u32 *replayed);
static void cetrafs_zg_settle_test_stall(struct super_block *sb);

/*
 * A claim's work after its swap -- the layout catch-up, the members'
 * cache drops and the free-count recount, which reads every member's
 * bitmap -- ran under the claim mutex, and every writer of this node
 * needing a Zone Group, the heartbeat's claims and a DIO completion's
 * conversion waited behind it (audit 2026-11-15 BM-39, BM-40). It now
 * runs with the mutex dropped: the group is marked CLAIMING, which keeps
 * a tick's re-attach from caching it mid-recount (the M4 race the mutex
 * was there for) and sends a pick that finds it to wait for it, outside
 * the mutex, instead of claiming another. Cached, and the mark dropped,
 * with the mutex retaken.
 */
struct cetrafs_zg_finish {
    bool pending;
    bool took_unowned, epoch_always;
    u32 zg_id;
};

/* TEST ONLY: the recount after a claim runs under the claim mutex, as
 * before audit 2026-11-15 BM-39 (tests/kernel/zg_claim_recount_unlocked.sh). */
static bool cetrafs_zg_recount_locked;
cetrafs_test_param(zg_recount_locked, cetrafs_zg_recount_locked, bool, 0644);
MODULE_PARM_DESC(zg_recount_locked, "TEST ONLY: a Zone Group claim recounts under the claim mutex");

static void cetrafs_zg_claim_post(struct super_block *sb, u32 zg_id, bool took_unowned, bool epoch_always);

/* TEST ONLY: a writer out of space does not wait for a claim of ours in
 * flight -- the control of tests/kernel/zg_claim_inflight_writer.sh. */
static bool cetrafs_zg_claim_wait_off;
cetrafs_test_param(zg_claim_wait_off, cetrafs_zg_claim_wait_off, bool, 0644);
MODULE_PARM_DESC(zg_claim_wait_off, "TEST ONLY: a writer out of space does not wait for a Zone Group claim in flight");

static void cetrafs_zg_claim_finish(struct super_block *sb, struct cetrafs_zg_finish *f)
{
    unsigned int nofs;
    bool locked;

    if (!f->pending)
        return;
    f->pending = false;
    /* NOFS: reclaim here may evict an inode of this volume, whose free
     * may want a Zone Group -- and wait for the mark this claim holds. */
    nofs = memalloc_nofs_save();
    cetrafs_zg_claim_post(sb, f->zg_id, f->took_unowned, f->epoch_always);
    memalloc_nofs_restore(nofs);
    locked = cetrafs_sb_zg_claim_lock(sb, &nofs);
    cetrafs_sb_cache_zg_ownership(sb, f->zg_id);
    cetrafs_sb_zg_claiming_set(sb, f->zg_id, false);
    if (locked)
        cetrafs_sb_zg_claim_unlock(sb, nofs);
}

/* A test stall inside a steal, renewing this node's lease as it sleeps
 * the way the steal's own long steps do (cetrafs_sb_mount_beat(), a
 * no-op once the heartbeat runs): one long msleep at mount outlived a
 * compressed lease, and the stall then tested the lease, not the steal. */
static void cetrafs_zg_test_sleep(struct super_block *sb, unsigned int ms)
{
    while (ms) {
        unsigned int step = min(ms, 200u);

        msleep(step);
        ms -= step;
        (void) cetrafs_sb_mount_beat(sb);
    }
}

/* TEST ONLY: an unowned claim takes no scrub hold, as before the fsck -r
 * case was closed (tests/kernel/trim_quarantine_takeover.sh, 3). */
static bool cetrafs_zg_hold_owned_only;
cetrafs_test_param(zg_hold_owned_only, cetrafs_zg_hold_owned_only, bool, 0644);
MODULE_PARM_DESC(zg_hold_owned_only, "TEST ONLY: a claim of an unowned Zone Group takes no scrub hold");

/* fin_out: a caller holding the claim mutex itself finishes the claim
 * once it has dropped it (cetrafs_zg_claim_finish()); NULL here finishes
 * it after this call's own unlock. replayed: an owner whose journal the
 * caller already replayed outside the mutex (U32_MAX: none). */
static int cetrafs_zg_try_claim_one_hint(struct super_block *sb, u32 zg_id, u32 my_node_id, bool at_mount,
                                         bool may_wait, bool *out_claimed, struct cetrafs_zg_finish *fin_out,
                                         u32 replayed)
{
    struct cetrafs_zg_finish local = {0}, *f;
    unsigned int nofs = 0;
    bool locked;
    int ret;

    *out_claimed = false;
    ret = cetrafs_zg_settle_owner(sb, zg_id, my_node_id, may_wait, &replayed);
    if (ret)
        return ret;
    locked = cetrafs_sb_zg_claim_lock(sb, &nofs);
    /* No finish to hand anyone: a caller holding the mutex without one
     * keeps the old shape, everything under it. */
    f = fin_out ? fin_out : locked ? &local : NULL;
    ret = __cetrafs_zg_try_claim_one(sb, zg_id, my_node_id, at_mount, may_wait, out_claimed, f, replayed);
    if (locked)
        cetrafs_sb_zg_claim_unlock(sb, nofs);
    if (f == &local)
        cetrafs_zg_claim_finish(sb, &local);
    return ret;
}

static int cetrafs_zg_try_claim_one(struct super_block *sb, u32 zg_id, u32 my_node_id, bool at_mount, bool may_wait,
                                    bool *out_claimed)
{
    return cetrafs_zg_try_claim_one_hint(sb, zg_id, my_node_id, at_mount, may_wait, out_claimed, NULL, U32_MAX);
}

static int __cetrafs_zg_try_claim_one(struct super_block *sb,
                                      u32 zg_id,
                                      u32 my_node_id,
                                      bool at_mount,
                                      bool may_wait,
                                      bool *out_claimed,
                                      struct cetrafs_zg_finish *fin,
                                      u32 replayed)
{
    cetrafs_zone_group_t *zg; /* heap, not stack -- see the comment above */
    bool took_unowned = false, epoch_always;
    u16 owner;
    int ret;

    *out_claimed = false;

    zg = kmalloc(sizeof(*zg), GFP_KERNEL);
    if (!zg)
        return -ENOMEM;

    /* The claim below is a single atomic compare-and-swap of the ZG's
     * hot sector, which supplies its own cross-node atomicity. The reads
     * and the staleness verdict leading up to it are advisory -- a wrong
     * guess simply makes the swap fail, never corrupt. On no-CAW hardware
     * cetrafs_cas_record() takes the node-local cas_mutex. */

    ret = cetrafs_read_zg(sb, zg_id, zg);
    if (ret)
        goto out_unlock;

    owner = le16_to_cpu(zg->owner_node_id);
    if (owner == (u16) my_node_id && cetrafs_sb_zg_claiming(sb, zg_id)) {
        ret = 0; /* our claim is finishing it outside the mutex: it caches it */
        goto out_unlock;
    }
    if (owner == (u16) my_node_id && at_mount) {
        /*
         * Still ours on the device -- but this node was away, and a peer
         * may have judged it stale and be about to steal this ZG: its
         * swap compares the owner id, which is ours again the moment we
         * re-attach. Re-assert the ownership with a swap of our own that
         * moves hb_seq on, so a steal judged before it cannot land after
         * it (cetrafs_zg_cas_mutate()); one that landed first makes this
         * fail, and the ZG is not ours.
         */
        struct cetrafs_zg_cas_ctx rctx = {.my_node_id = my_node_id, .claim = true, .reassert = true};

        if (cetrafs_test_take(cetrafs_zg_reassert_lost_once)) {
            ret = -EBUSY; /* TEST ONLY: as a steal that landed first answers */
            rctx.owner_moved = true;
        } else {
            ret = cetrafs_zg_cas(sb, zg_id, &rctx);
        }
        if (ret == -EBUSY && rctx.owner_moved) {
            pr_warn("ZG claim: ZG %u was taken by a peer while this node was away\n", zg_id);
            ret = 0;
            goto out_unlock;
        }
        /* -EBUSY with the owner still us is the swap running out of
         * retries on a contended record: nobody took the Zone Group, and
         * reading it as taken left this node not using a group the
         * device still says is its own (audit N-179). Fail instead. */
        if (ret == -EBUSY) {
            pr_err("ZG claim: ZG %u is still this node's, but re-asserting it did not land (record contended)\n",
                   zg_id);
            ret = -EAGAIN;
        }
        if (ret)
            goto out_unlock;
        /* Re-attached after being away: what this node held in memory
         * for it -- a trimmed run's hold -- is gone. */
        cetrafs_sb_zg_scrub_hold(sb, zg_id);
    }
    if (owner == (u16) my_node_id) {
        /* re-attaching to a ZG we already owned */
        bool was_cached = cetrafs_sb_zg_owned_cached(sb, zg_id);

        /* At mount, cached only after the recount below, as a claim
         * does: nothing allocates from the group while it is recounted
         * (cetrafs_bg_reconcile_free_count_uncached()). */
        if (!at_mount)
            cetrafs_sb_cache_zg_ownership(sb, zg_id);
        ret = 0;
        /* At MOUNT this is the "our own crash" case: whatever deltas
         * this node had accrued but not applied died with it, so the
         * cached counts are the thing that needs repairing.
         * On a heartbeat tick it is just our own ZG, which nobody
         * else can have touched -- scanning every owned bitmap every
         * 15s to find nothing would be pure waste.
         *
         * The count EPOCHS need seeding when ownership ENTERS this
         * node's cache (a ZG the tick claims lazily, or one re-cached
         * after an uncache): a delta accrued under an unseeded epoch
         * would be dropped at its first flush. Only then, though --
         * exactly the argument above. Seeding on EVERY tick invalidated
         * and re-read every BG descriptor of every owned ZG, which on a
         * 2 TB volume is ~128 synchronous device reads per tick AND
         * throws away the descriptor cache that
         * cetrafs_alloc_pick_bg()/cetrafs_bg_adjust_free_blocks() read
         * on every single block allocation. Measured as a ~40% loss of
         * streaming write bandwidth on a real LUN. */
        /* PERF(5): this branch runs every heartbeat tick -- neither call
         * may become unconditional. docs/PERFORMANCE.md */
        if (at_mount) {
            /* After a clean departure the previous incarnation flushed
             * every delta before it marked its row departed, so nothing
             * can arrive late: only a drifted count is rewritten (P3). */
            cetrafs_zg_reconcile_free_counts(sb, zg_id, !cetrafs_sb_unclean_reattach(sb) &&
                                                            !READ_ONCE(cetrafs_reconcile_epoch_always));
            cetrafs_sb_cache_zg_ownership(sb, zg_id);
        } else if (!was_cached)
            cetrafs_bg_seed_count_epochs(sb, zg_id);
        goto out_unlock;
    }
    if (owner != CETRAFS_NODE_ID_NONE) {
        bool stale = false, wait;

        ret = cetrafs_node_is_stale(sb, owner, &stale);
        if (ret)
            goto out_unlock;
        if (!stale) {
            ret = 0; /* owned by a node that's still alive: leave it alone */
            goto out_unlock;
        }
        pr_warn("ZG claim: reclaiming ZG %u from stale node %u\n", zg_id, owner);

        /* Before building anything on this ZG's blocks, replay the stale
         * owner's per-node journal: a surviving entry may be a write it
         * crashed in the middle of, possibly of a metadata block in this
         * very ZG's data region (or a completed held-back batch not yet
         * retired, which the replay judge skips or refuses) -- repair that
         * first (the replay claims the area itself, which serializes
         * every replayer). Idempotent and one-shot (the area's own flag
         * goes clean after the first successful replay), so reclaiming
         * several of its ZGs in a row only ever pays for this once. */
        /* Revoke the stale owner's lease first: from here on we are
         * taking its state, so if it is merely slow rather than dead it
         * must fence itself the moment it notices (node.c). */
        ret = cetrafs_node_fence_peer(sb, owner, "a zone group");
        if (ret == -EBUSY) {
            ret = 0; /* it came back: owned by a live node, left alone as above (N-16) */
            goto out_unlock;
        }
        if (ret)
            goto out_unlock;
        cetrafs_zg_settle_test_stall(sb); /* one-shot: the settle outside the mutex took it */

        /* The replay claims the area itself, which is what serializes
         * concurrent replayers. */
        wait = may_wait || READ_ONCE(cetrafs_zg_claim_always_waits); /* test-only; see the parameter */
        /* Replayed outside the mutex by this very claim a moment ago
         * (cetrafs_zg_settle_owner()): a second whole pass, under the
         * mutex, only re-keeps the entries the first kept for live
         * openers (audit 2026-11-15 F-43). A fenced owner adds none. */
        if (owner == replayed && !READ_ONCE(cetrafs_zg_settle_locked)) {
            atomic64_inc(&cetrafs_zg_claim_replay_skips);
            ret = 0;
        } else {
            ret = cetrafs_journal_replay_node_scoped(sb, owner, wait, 0); /* see scrub.c on kept entries */
        }
        if (ret == -EEXIST && !wait) {
            /* A peer is replaying it right now: next tick. -EAGAIN, not
             * 0: an allocator may be waiting for exactly this group
             * (cetrafs_zg_adopt_wanted() keeps it wanted). */
            atomic64_inc(&cetrafs_zg_claim_replay_deferrals);
            ret = -EAGAIN;
            goto out_unlock;
        }
        /* Came back while the replay waited behind another replayer:
         * live after all, as for the fence above -- not a failure. The
         * replay's -EBUSY also means a kept entry or a claim held too
         * long, so the row is asked, not the errno. */
        if (ret == -EBUSY && cetrafs_node_reattached_since_fence(sb, owner)) {
            ret = 0;
            goto out_unlock;
        }
        if (ret) {
            pr_err("ZG claim: replaying stale node %u's journal failed (%d), not claiming ZG %u\n", owner, ret, zg_id);
            goto out_unlock;
        }
    }

    if (owner != CETRAFS_NODE_ID_NONE && READ_ONCE(cetrafs_zg_steal_stall_ms))
        cetrafs_zg_test_sleep(sb, READ_ONCE(cetrafs_zg_steal_stall_ms)); /* TEST ONLY */
    {
        struct cetrafs_zg_cas_ctx ctx = {
            .my_node_id = my_node_id,
            .claim = true,
            .allow_steal = (owner != CETRAFS_NODE_ID_NONE),
            .steal_from = owner,
            .steal_seq = le64_to_cpu(zg->hb_seq),
        };

        ret = cetrafs_zg_cas(sb, zg_id, &ctx);
        if (ret == -EBUSY) {
            pr_warn("ZG claim: lost race for ZG %u\n", zg_id);
            ret = 0;
            goto out_unlock;
        }
        if (ret)
            goto out_unlock;
        took_unowned = ctx.took_unowned;
    }
    /* Taken from an owner -- crashed, fenced or departed: any trimmed run
     * it was holding from the scrub is in this group with no hold
     * (struct cetrafs_trim_quarantined). Before the group is cached.
     * An unowned one too: a group released alive is empty, but one
     * whose record fsck -r rebuilt comes back unowned with whatever its
     * crashed owner was holding still allocated in it. The hold costs a
     * delayed scrub; its absence, a run the UNMAP may still land on. */
    if (!took_unowned || !READ_ONCE(cetrafs_zg_hold_owned_only))
        cetrafs_sb_zg_scrub_hold(sb, zg_id);

    *out_claimed = true;
    epoch_always = READ_ONCE(cetrafs_reconcile_epoch_always);

    if (fin && !READ_ONCE(cetrafs_zg_recount_locked)) {
        /* Finished with the mutex dropped (struct cetrafs_zg_finish). */
        cetrafs_sb_zg_claiming_set(sb, zg_id, true);
        fin->pending = true;
        fin->zg_id = zg_id;
        fin->took_unowned = took_unowned;
        fin->epoch_always = epoch_always;
        goto out_unlock;
    }
    cetrafs_zg_claim_post(sb, zg_id, took_unowned, epoch_always);
    /* Only now allocatable. Cached first, an allocation could land
     * while the recount ran: its aggregate delta accrued before the
     * reconcile dropped the accrued total and its bit set after a
     * member was counted, so it was in neither -- or accrued after the
     * drop on top of a recount that already held it (audit 2026-11-06
     * M4). Nothing allocates from a Zone Group this node has not cached,
     * so the recount runs quiet. */
    cetrafs_sb_cache_zg_ownership(sb, zg_id);

out_unlock:
    kfree(zg);

    /* No per-ZG journal replay here anymore:
     * journals are per-NODE now. This node's own area was replayed once
     * at mount (fs.c -> cetrafs_journal_attach_node()); a stale previous
     * owner's area was replayed above, before the claim write. The
     * `already_ours` re-attach path needs nothing at all -- which also
     * removes the old design's every-15s replay-and-set-clean tick that
     * silently defeated the dirty-flag protocol for the rest of the
     * session. */
    return ret;
}

/* A claim's work after its swap: everything but the caching
 * (struct cetrafs_zg_finish). */
static void cetrafs_zg_claim_post(struct super_block *sb, u32 zg_id, bool took_unowned, bool epoch_always)
{
    /* Ownership just changed hands (freshly claimed, or reclaimed from a
     * stale peer): drop any cached view this node had of this ZG's BGs
     * before trusting cetrafs_alloc_pick_bg()/alloc.c's normal cached
     * reads of them -- see cetrafs_bg_invalidate_cache()'s own comment.
     * Never reached on the "already_ours" re-attach path, where nothing
     * could have changed since this node's own last write. */
    {
        const cetrafs_superblock_t *rsb;
        u32 b, nbg;
        int lret = 0;

        /* The members are counted over the layout this node has
         * published, and that layout can be behind the device: a peer's
         * grow not caught up with yet, or a publish of it in progress.
         * A Block Group that grow added and the previous owner claimed
         * into this Zone Group is then not counted, and the recount
         * below "corrects" the aggregate by its whole free count. So
         * catch up first: the swap above made the Zone Group ours, so
         * from here nobody else adds a member, and every member it has
         * is in the layout on the device now. layout_mutex waits out a
         * publish in progress. If the layout cannot be brought up to
         * date, the recount is skipped: the aggregate keeps its value,
         * fsck reports any drift and the next mount recounts it. */
        if (likely(!READ_ONCE(cetrafs_zg_claim_layout_stale)))
            lret = cetrafs_sb_layout_refresh(sb);
        rsb = cetrafs_sb_raw(sb);
        nbg = rsb ? le32_to_cpu(rsb->block_group_count) : 0;

        /* Which Block Groups this Zone Group has NOW: the map is from
         * this node's mount, and the previous owner may have handed
         * some back since -- to be claimed by other nodes. Everything
         * below derives the members from the map. */
        cetrafs_bg_refresh_owner_map(sb);

        /* A member whose bitmap could not be dropped is left out of
         * the map's reach: allocating from it would trust an earlier
         * look, which can read the previous owner's allocations as
         * free (audit 2026-11-14 A7). The next owner-map refresh
         * retries it. */
        for (b = 0; b < nbg; b++) {
            int iret;

            if (cetrafs_sb_bg_owner(sb, b) != zg_id)
                continue;
            iret = cetrafs_bg_invalidate_cache(sb, b);
            if (iret && !cetrafs_bg_invalidate_fail_ignored) {
                pr_warn("ZG %u claim: BG %u's cached bitmap could not be dropped (%d) -- left out of reach\n",
                        zg_id, b, iret);
                cetrafs_sb_set_bg_owner(sb, b, CETRAFS_BG_OWNER_FREE);
            }
        }

        /* Ownership has just transferred, which is the one moment this
         * ZG's bitmaps are provably ours and provably quiet -- so it is
         * the only correct moment to check the cached free counts
         * against them. Doubly so when it was STOLEN from
         * a stale peer: that peer died with accrued deltas unapplied,
         * so its numbers are exactly the ones expected to be wrong.
         * After the invalidate above, deliberately, so the scan reads
         * the device rather than this node's stale cache. */
        if (lret < 0)
            pr_err("ZG %u claim: the layout could not be brought up to date (%d) -- the free-count recount is "
                   "skipped\n",
                   zg_id, lret);
        else
            /* Released by its owner, the Zone Group carries no delta that
             * can arrive late (cetrafs_zg_try_release_one() refuses while
             * one is outstanding); stolen, it can, and every count's epoch
             * moves (P3). */
            cetrafs_zg_reconcile_free_counts(sb, zg_id, took_unowned && !epoch_always);

    }
}

/*
 * Try to claim exactly one *additional* ZG for this node -- any ZG that's
 * currently unowned or owned by a now-stale node -- stopping at the
 * first successful claim rather than taking every eligible one. This is
 * the "ask for one more only when actually needed" building block both
 * callers below are built from: a node should only ever hold as many ZGs
 * as it actually needs, so that at most zone_group_count nodes can ever
 * have write access to the volume at once, however many of them mount.
 */
/*
 * picks the *best* eligible candidate (unowned, or owned by
 * a now-stale node) to claim -- the one with the LEAST free_data_blocks,
 * i.e. already the most used-up -- rather than just the first eligible
 * one by id. This is the claim-side half of a deliberate "pack tight,
 * don't spread" policy requested alongside cetrafs_zg_release_surplus()
 * below: claiming an already-mostly-full ZG drives it to completely
 * full sooner, while any other eligible-but-emptier ZG is left alone
 * for a peer (or this same node, later) to claim instead -- the
 * opposite choice would spread this node's usage across more ZGs,
 * working directly against "keep usage concentrated, keep the rest
 * releasable." A plain read of each candidate's own cached
 * free_data_blocks (cetrafs_zg_get_info(), kept in sync by alloc.c's
 * rollup) is all this costs -- no extra writes, and only one real claim
 * attempt (the mutex-protected read-decide-write-verify in
 * cetrafs_zg_try_claim_one()) is ever made, against the chosen best
 * candidate only.
 *
 * Excludes a candidate with free_data_blocks == 0 entirely, rather
 * than treating "least free" as "most preferred" unconditionally:
 * claiming an already-completely-exhausted ZG would give this node no
 * actual capacity at all, just a wasted ownership slot and an
 * immediate repeat trip through this same on-demand-claim path for
 * nothing. Only arises from a stale node's ZG that it filled
 * completely before going stale (this policy's own release side,
 * cetrafs_zg_release_surplus(), never gives back anything but a
 * genuinely empty ZG, so a 0-free *unowned* ZG can't come from a
 * voluntary release). If literally every eligible candidate is at 0,
 * *out_claimed correctly stays false, which is what lets the caller
 * (cetrafs_alloc_pick_bg()) fall through to the real -ENOSPC this
 * cluster-wide exhaustion actually is, instead of "succeeding" at a
 * claim that solves nothing.
 */
static int cetrafs_zg_claim_one_more_locked(struct super_block *sb, u32 count, u32 my_node_id, bool may_steal,
                                            bool may_wait, bool *out_claimed, s64 *out_defer, u32 *settle_z,
                                            u32 settled, struct cetrafs_zg_finish *fin, u32 settled_owner);

/* TEST ONLY: a claim fences and replays a stale owner under the claim
 * mutex, as before audit 2026-11-15 BM-39 (tests/kernel/zg_claim_settle_unlocked.sh). */
static bool cetrafs_zg_settle_locked;
cetrafs_test_param(zg_settle_locked, cetrafs_zg_settle_locked, bool, 0644);
MODULE_PARM_DESC(zg_settle_locked, "TEST ONLY: a Zone Group steal fences and replays under the claim mutex");

/* TEST ONLY: pause once inside the settle of a stale owner, after its
 * fence (tests/kernel/zg_claim_settle_unlocked.sh). */
static unsigned int cetrafs_zg_settle_stall_ms;
cetrafs_test_param(zg_settle_stall_ms, cetrafs_zg_settle_stall_ms, uint, 0644);
MODULE_PARM_DESC(zg_settle_stall_ms, "TEST ONLY: pause once in a Zone Group steal, after the owner's fence");

/* The test stall, after a steal's fence: says whether the claim mutex is
 * held across it. */
static void cetrafs_zg_settle_test_stall(struct super_block *sb)
{
    unsigned int stall = cetrafs_test_take(cetrafs_zg_settle_stall_ms);

    if (stall) {
        pr_info("ZG claim: settle stall, claim mutex held=%d\n", cetrafs_sb_zg_claim_busy(sb));
        cetrafs_zg_test_sleep(sb, stall); /* TEST ONLY: see the parameter */
    }
}

/*
 * The slow half of taking a dead owner's Zone Group -- its fence and the
 * replay of its whole journal, with the claim wait -- run BEFORE the
 * claim mutex, which every writer of this node that needs a Zone Group
 * takes. Held across them, a heartbeat steal stalled every such writer,
 * uninterruptibly, for as long as the replay ran (audit 2026-11-15
 * BM-39). The claim under the mutex then fences again (one CAS) and
 * finds the journal replayed. 0: settled, or nothing to settle;
 * -EAGAIN: a peer is replaying it (no wait asked); else the error.
 */
static int cetrafs_zg_settle_owner(struct super_block *sb, u32 zg_id, u32 my_node_id, bool may_wait, u32 *replayed)
{
    cetrafs_zone_group_t *zg;
    bool stale = false;
    u16 owner;
    int ret;

    if (READ_ONCE(cetrafs_zg_settle_locked) || cetrafs_sb_zg_claim_held(sb))
        return 0; /* the claim does it, as before */
    zg = kmalloc(sizeof(*zg), GFP_KERNEL);
    if (!zg)
        return -ENOMEM;
    ret = cetrafs_read_zg(sb, zg_id, zg);
    owner = ret ? CETRAFS_NODE_ID_NONE : le16_to_cpu(zg->owner_node_id);
    kfree(zg);
    if (ret || owner == CETRAFS_NODE_ID_NONE || owner == (u16) my_node_id)
        return ret;
    ret = cetrafs_node_is_stale(sb, owner, &stale);
    if (ret || !stale)
        return ret;
    ret = cetrafs_node_fence_peer(sb, owner, "a zone group");
    if (ret)
        return ret == -EBUSY ? 0 : ret; /* came back: the claim judges it again */
    cetrafs_zg_settle_test_stall(sb);
    ret = cetrafs_journal_replay_node_scoped(sb, owner, may_wait || READ_ONCE(cetrafs_zg_claim_always_waits), 0);
    if (ret == -EBUSY && cetrafs_node_reattached_since_fence(sb, owner))
        return 0; /* came back while the replay waited: the claim judges it again */
    if (ret == -EEXIST && !may_wait) {
        atomic64_inc(&cetrafs_zg_claim_replay_deferrals);
        return -EAGAIN;
    }
    if (!ret && replayed)
        *replayed = owner; /* the claim need not replay it again (F-43) */
    return ret;
}

/*
 * may_steal: whether this caller may take a dead owner's Zone Group
 * itself. The mount and the heartbeat may. An allocator may not: it
 * runs inside write(2), fallocate or a page fault, holding inode_lock,
 * invalidate_lock or mmap_lock, and a steal fences the dead node,
 * replays its whole journal with its claim wait and recounts every
 * member bitmap -- the same stall audit M6 moved off the free path,
 * reached through a write. Such a caller claims an UNOWNED group only;
 * if a dead owner's group is all there is, it is flagged for the
 * heartbeat and returned in *out_defer (-1: nothing deferred) for the
 * caller to wait on (cetrafs_sb_zg_adopt_wait()).
 */
static int cetrafs_zg_claim_one_more(struct super_block *sb,
                                     const cetrafs_superblock_t *raw_sb,
                                     u32 my_node_id,
                                     bool may_steal,
                                     bool may_wait,
                                     bool *out_claimed,
                                     s64 *out_defer)
{
    u32 count, settled = U32_MAX, settled_owner = U32_MAX;
    unsigned int nofs = 0;
    int locked, ret, round;

    *out_claimed = false;
    *out_defer = -1;
    count = le32_to_cpu(raw_sb->zone_group_count);

    /* The whole pick under the claim mutex, not only the claim: a writer
     * that ran out while another thread's claim is still recounting
     * waits for it here, then finds the result in the cache and passes
     * over it as "already ours" -- the caller rescans either way.
     * Killable: an allocator waits here inside write(2) or a fault. */
    for (round = 0;; round++) {
        struct cetrafs_zg_finish fin = {0};
        u32 settle = U32_MAX;

        locked = cetrafs_sb_zg_claim_lock_killable(sb, &nofs);
        if (locked < 0)
            return locked;
        /* A pick that lands on a dead owner's group hands it back to be
         * settled outside the mutex (cetrafs_zg_settle_owner()) -- once,
         * and only by the task that took the mutex here. */
        /* A claim of ours finishing outside the mutex (struct
         * cetrafs_zg_finish): its group is ours, not cached yet. Picking
         * past it would claim a second one; wait for it instead, outside
         * the mutex, and let the caller look again. Bounded by that one
         * recount -- no dead peer in it -- so a worker waits too: a DIO
         * completion failing ENOSPC with space seconds away is worse. */
        if (cetrafs_sb_zg_any_claiming(sb) && !READ_ONCE(cetrafs_zg_recount_locked) &&
            !READ_ONCE(cetrafs_zg_claim_wait_off)) {
            if (locked)
                cetrafs_sb_zg_claim_unlock(sb, nofs);
            ret = cetrafs_sb_zg_claiming_wait(sb);
            if (ret)
                return ret;
            *out_claimed = true; /* there is more of ours to look at now */
            return 0;
        }
        ret = cetrafs_zg_claim_one_more_locked(sb, count, my_node_id, may_steal, may_wait, out_claimed, out_defer,
                                               locked && round < 3 ? &settle : NULL, settled, &fin, settled_owner);
        if (locked)
            cetrafs_sb_zg_claim_unlock(sb, nofs);
        cetrafs_zg_claim_finish(sb, &fin);
        if (ret != -EINPROGRESS)
            return ret;
        settled = settle;
        settled_owner = U32_MAX;
        ret = cetrafs_zg_settle_owner(sb, settle, my_node_id, may_wait, &settled_owner);
        if (ret)
            return ret;
    }
}

static int cetrafs_zg_claim_one_more_locked(struct super_block *sb, u32 count, u32 my_node_id, bool may_steal,
                                            bool may_wait, bool *out_claimed, s64 *out_defer, u32 *settle_z,
                                            u32 settled, struct cetrafs_zg_finish *fin, u32 settled_owner)
{
    bool best_foreign = false;
    u32 z, best_z = 0, stale_z = 0;
    u64 best_free = 0, stale_free = 0;
    bool have_best = false, have_stale = false;
    /* One batch for the scan (A4): the claim's swap decides, this only
     * picks the candidate. */
    bool prefetched = cetrafs_zg_prefetch_all(sb);
    int ret;

    for (z = 0; z < count; z++) {
        struct cetrafs_zg_info info;
        bool stale;

        ret = prefetched ? cetrafs_zg_get_info_prefetched(sb, z, &info) : cetrafs_zg_get_info(sb, z, &info);
        if (cetrafs_zg_skip_unreadable(ret))
            continue; /* damaged: nobody's to claim */
        if (ret)
            return ret;

        /* Already ours -- not a claim candidate. Ours on disk is cached
         * as ours on a live mount except while a claim of ours finishes:
         * the claim marks it CLAIMING before the claim mutex drops, and
         * cetrafs_zg_claim_finish() caches it before clearing the mark,
         * under the mutex again -- and the caller above waits for any
         * CLAIMING group before this scan. The cache is dropped only by a
         * release or hand-back whose swap landed (the record no longer
         * names us), and an undecided swap stops the mount rather than
         * return (caw.c). So skipping it never leaves a writer ENOSPC
         * beside a group of its own. tests/image/source_invariants.sh
         * holds the orders this rests on. */
        if (info.owner_node_id == my_node_id)
            continue;

        if (info.owner_node_id != CETRAFS_NODE_ID_NONE) {
            /* An owner row we cannot read is one we cannot call stale:
             * not eligible, like a live one -- and the scan goes on, as
             * it does past an unreadable Zone Group record. Returning
             * the error failed the whole claim over one peer's row
             * while unowned groups sat further down the table (N-30). */
            if (cetrafs_node_is_stale(sb, info.owner_node_id, &stale) || !stale)
                continue; /* live foreign owner, or unknown: not eligible */
            if (!may_steal) {
                /* Not ours to take here: remember the roomiest, for
                 * the heartbeat, in case nothing unowned turns up. */
                if (!have_stale || info.free_data_blocks > stale_free) {
                    stale_z = z;
                    stale_free = info.free_data_blocks;
                    have_stale = true;
                }
                continue;
            }
        }

        /*
         * Prefer the candidate with the least free space -- concentrating
         * usage is what lets cetrafs_zg_release_surplus() ever find a ZG
         * that has drained completely empty.
         *
         * A candidate whose aggregate reads ZERO used to be skipped
         * outright, on the grounds that claiming it would gain nothing.
         * That aggregate is not authoritative enough to exclude on: it is
         * accrued and flushed at durability boundaries, so a node that
         * freed blocks and then crashed leaves it understating the ZG's
         * real free space -- possibly as 0 while every member BG is in
         * fact empty. Excluded forever, that space becomes permanently
         * unreachable by any node. It is now ranked LAST instead, so it
         * is still avoided whenever anything better exists, and
         * cetrafs_alloc_pick_bg()'s own BG scan after the claim settles
         * what is really there.
         */
        if (!have_best || (info.free_data_blocks > 0 && best_free == 0) ||
            (info.free_data_blocks < best_free && !(best_free > 0 && info.free_data_blocks == 0))) {
            best_z = z;
            best_free = info.free_data_blocks;
            best_foreign = info.owner_node_id != CETRAFS_NODE_ID_NONE;
            have_best = true;
        }
    }

    if (!have_best) {
        if (have_stale) {
            cetrafs_sb_zg_want_adopt(sb, stale_z);
            *out_defer = stale_z;
        }
        return 0;
    }

    /* A dead owner's: settled first, with the mutex dropped. */
    if (best_foreign && settle_z && best_z != settled && !READ_ONCE(cetrafs_zg_settle_locked)) {
        *settle_z = best_z;
        return -EINPROGRESS;
    }
    return cetrafs_zg_try_claim_one_hint(sb, best_z, my_node_id, /*at_mount=*/false, may_wait, out_claimed, fin,
                                         best_z == settled ? settled_owner : U32_MAX);
}

/*
 * this used to eagerly claim *every* ZG this
 * node was eligible for (unowned, or stale-owned) in one pass -- correct
 * in isolation, but wrong for the actual clustering model this project
 * targets. The intent (per CLAUDE.md) is that each node holds only the
 * ZG(s) it actually needs as its own write-allocation pool, claiming one
 * more only once it runs low -- not however many happen to be unclaimed
 * the instant it first mounts. The old behavior meant the very first
 * node to ever mount a fresh volume (or the first to remount after every
 * ZG went stale) walked away owning the *entire* disk, permanently
 * starving every node that mounted after it of any write-allocation
 * capacity at all -- observed directly via /proc/fs/cetrafs/<dev>/info
 * showing one node owning 100% of a multi-ZG volume.
 *
 * Fixed with two passes:
 *
 *   1. Re-attach to every ZG this node *already* owns (unconditional,
 *      every call) -- this never claims anything new, but still has to
 *      run cetrafs_zg_try_claim_one()'s "already_ours" branch for each,
 *      since that's what triggers journal replay for a ZG this node
 *      owned across its own crash/remount. Skipping
 *      this pass would silently stop recovering an already-owned ZG's
 *      outstanding journal entries on remount.
 *
 *   2. Only if this node ends pass 1 owning *zero* ZGs -- a brand-new
 *      node joining the cluster, or one that mounted when every ZG
 *      happened to be live-owned by others -- claim exactly *one* more
 *      via cetrafs_zg_claim_one_more() above. Never more than one here,
 *      and never attempted at all if this node already owns at least
 *      one: holding more than the current minimum is now exclusively an
 *      on-demand decision, made by cetrafs_alloc_pick_bg() below when it
 *      actually runs out of space in what this node already owns, not a
 *      speculative land-grab at mount/heartbeat time.
 *
 * Called once at mount (fs.c) and again on every heartbeat.c tick while
 * mounted -- the repeated calls are what let a node that joined owning
 * zero ZGs eventually pick one up once a peer's abandoned ZG goes stale,
 * without needing to remount to retry. Never fails over a lost per-ZG
 * race or an ineligible ZG -- that's all normal clustering behavior --
 * only a hard I/O/CRC error propagates.
 */
/*
 * For the background scrub (scrub.c): find ONE ZG owned by a STALE (dead)
 * peer and adopt it, so the next owned-ZG scrub pass covers it. Such ZGs are
 * where dropped-free leaks accumulate yet nobody is scrubbing -- the normal
 * reclaim (cetrafs_zg_claim_unowned) only takes a stale ZG when this node
 * owns zero, so a node with its own ZG never touches a dead peer's.
 *
 * UNOWNED (owner=none) ZGs are deliberately skipped: a ZG carrying a leak is
 * never empty, so it is never released to unowned -- unowned ZGs are leak-
 * free, and claiming one would just hoard capacity for nothing.
 *
 * One per call bounds churn and, more importantly, spurious fencing: adopting
 * a stale ZG fences its owner (cetrafs_zg_try_claim_one), and a merely-slow
 * (not dead) peer looks stale -- the same split-brain caveat every reclaim
 * here carries. Doing at most one per scrub cycle (30 min apart by default)
 * keeps the scrub from aggressively fencing a peer that is just slow.
 */
/*
 * Adopt the Zone Groups a free found full (cetrafs_zg_queue_foreign_frees()'s
 * queue-full path) or an allocator found to be its only space
 * (cetrafs_zg_claim_one_more()), from the heartbeat tick. cetrafs_zg_try_claim_one()
 * only steals from a stale or absent owner, so a full queue whose owner
 * is alive and merely behind is left alone here too.
 */
void cetrafs_zg_adopt_wanted(struct super_block *sb, u32 my_node_id)
{
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    u32 z, count;

    if (!raw_sb)
        return;
    count = min_t(u32, le32_to_cpu(raw_sb->zone_group_count), CETRAFS_MAX_ZONE_GROUPS);
    for (z = 0; z < count; z++) {
        bool claimed = false;

        if (!cetrafs_sb_zg_adopt_is_wanted(sb, z))
            continue;
        if (!cetrafs_sb_zg_owned_cached(sb, z)) {
            int r = cetrafs_zg_try_claim_one(sb, z, my_node_id, /*at_mount=*/false, /*may_wait=*/false, &claimed);

            if (r == -EAGAIN)
                continue; /* a peer is replaying its owner: still wanted, next tick */
            if (!r && claimed)
                pr_info("ZG %u: adopted from its stale owner\n", z);
        }
        /* Cleared only now, after the attempt: an allocator waiting on
         * it (cetrafs_sb_zg_adopt_wait()) rescans when it wakes. */
        cetrafs_sb_zg_adopt_done(sb, z);
    }
}

int cetrafs_zg_scrub_adopt_one_stale(struct super_block *sb, bool *out_adopted)
{
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    u32 zg_count, z, my_id;

    *out_adopted = false;
    if (!raw_sb)
        return -EINVAL;
    if (cetrafs_sb_get_node_id(sb, &my_id) != 0)
        return -EINVAL;
    zg_count = le32_to_cpu(raw_sb->zone_group_count);

    for (z = 0; z < zg_count; z++) {
        struct cetrafs_zg_info info;
        bool stale = false, claimed = false;

        if (cetrafs_sb_zg_owned_cached(sb, z))
            continue; /* already ours -- the owned-ZG pass covers it */
        if (cetrafs_zg_get_info(sb, z, &info) != 0)
            continue;
        if (info.owner_node_id == CETRAFS_NODE_ID_NONE || info.owner_node_id == my_id)
            continue; /* unowned (leak-free) or us */
        if (cetrafs_node_is_stale(sb, info.owner_node_id, &stale) != 0 || !stale)
            continue; /* a LIVE peer owns it -- its own scrub covers it */

        if (cetrafs_zg_try_claim_one(sb, z, my_id, /*at_mount=*/false, /*may_wait=*/true, &claimed) == 0 && claimed) {
            *out_adopted = true;
            return 0;
        }
    }
    return 0;
}

int cetrafs_zg_claim_unowned(struct super_block *sb,
                             u32 my_node_id,
                             const u8 my_uuid[CETRAFS_NODE_UUID_LEN],
                             bool at_mount)
{
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    cetrafs_zone_group_t *zg;
    u32 count, z, owned = 0, claimed_new = 0;
    int ret;

    (void) my_uuid; /* no cluster-mutex key needed: claims are CAS now */

    if (!raw_sb)
        return -EINVAL;

    count = le32_to_cpu(raw_sb->zone_group_count);

    zg = kmalloc(sizeof(*zg), GFP_KERNEL); /* heap, not stack -- see above */
    if (!zg)
        return -ENOMEM;

    /* Pass 1: re-attach to (and replay) every ZG we already own; claims
     * nothing new.
     *
     * skip the real disk read + cluster-mutex dance entirely
     * for a ZG this node's in-memory cache already confirms it owns --
     * found via real two-node testing, timing instrumentation showing
     * heartbeat.c's periodic tick (every CETRAFS_HEARTBEAT_INTERVAL_SECS,
     * calling this same function) paying for a device round trip per
     * owned ZG, every single tick, purely to reconfirm something that
     * cannot have changed: a live node's ZG ownership cannot be taken by
     * a peer (only a *stale* node's can), so there is nothing to
     * discover for a ZG already in the cache. Only a ZG *not yet* in the
     * cache (first call ever, after a crash/remount, or genuinely
     * unowned/stale) still needs the real read -- that path is
     * unchanged, and still populates the cache on success so every
     * later tick for that same ZG takes this fast path too. */
    for (z = 0; z < count; z++) {
        bool did_claim;

        if (cetrafs_sb_zg_owned_cached(sb, z)) {
            owned++;
            continue;
        }

        ret = cetrafs_read_zg(sb, z, zg);
        if (cetrafs_zg_skip_unreadable(ret))
            continue; /* damaged: whoever owned it, nobody claims it now */
        if (ret)
            goto out;

        if (le16_to_cpu(zg->owner_node_id) != (u16) my_node_id)
            continue;

        ret = cetrafs_zg_try_claim_one(sb, z, my_node_id, at_mount, /*may_wait=*/true, &did_claim);
        if (cetrafs_zg_skip_unreadable(ret))
            continue; /* damaged: left alone */
        if (ret)
            goto out;
        /* did_claim is always false here (already ours); replay already
         * ran inside cetrafs_zg_try_claim_one()'s already_ours branch.
         * Counted only once it is ours in the cache (or a claim of ours
         * is finishing it): a mount's re-assert that a peer's steal beat
         * leaves the record's word behind and the group not ours, and
         * counting it skipped pass 2 -- the mount owned nothing and said
         * it owned one (audit 2026-11-22 N-118). */
        if (READ_ONCE(cetrafs_zg_count_before_reattach) || cetrafs_sb_zg_owned_cached(sb, z) ||
            cetrafs_sb_zg_claiming(sb, z))
            owned++;
    }

    /* Pass 2: only if we own nothing at all yet, claim exactly one. */
    if (owned == 0) {
        bool did_claim = false;
        s64 defer;

        /* A dead owner's group: the mount waits for a peer replaying
         * that owner, the heartbeat tries again next tick. */
        ret = cetrafs_zg_claim_one_more(sb, raw_sb, my_node_id, /*may_steal=*/true, /*may_wait=*/at_mount, &did_claim,
                                        &defer);
        if (ret == -EAGAIN)
            ret = 0; /* a peer is replaying that group's dead owner: next tick */
        if (ret)
            goto out;
        if (did_claim)
            claimed_new = 1;
    }

    /* Once per mount this is lifecycle information, and a NEW claim is a
     * real cluster event (a steal logs its own fence line besides) -- but
     * repeating the unchanged count on every heartbeat tick was one dmesg
     * line per 15s for the life of every mount. */
    if (at_mount)
        pr_info("ZG claim: own %u of %u zone group(s) (%s)\n", owned + claimed_new, count,
                cetrafs_sb_caw_available(sb) ? "atomic CAS" : "no-CAW fallback");
    else if (claimed_new)
        cetrafs_event("ZG claim: own %u of %u zone group(s) (%s)\n", owned + claimed_new, count,
                      cetrafs_sb_caw_available(sb) ? "atomic CAS" : "no-CAW fallback");
    else
        pr_debug("ZG claim: own %u of %u zone group(s)\n", owned + claimed_new, count);
    ret = 0;

out:
    kfree(zg);
    return ret;
}

/* Is every member BG of a ZG spanning [first_bg, first_bg+bg_count)
 * completely empty (free_data_blocks == data_block_count, i.e. zero
 * live data anywhere in it)? Shared by cetrafs_zg_release_surplus()'s
 * scan and cetrafs_zg_try_release_one()'s own re-check immediately
 * before writing. */
static int cetrafs_zg_is_fully_empty(struct super_block *sb, u32 zg_id, bool *out_empty)
{
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    u32 bg, nbg;

    *out_empty = true;
    if (!raw_sb)
        return -EINVAL;
    nbg = le32_to_cpu(raw_sb->block_group_count);

    /* Members from the Block Groups, not from a range. When membership
     * stops being contiguous this is the only form that still answers
     * the question (docs/internal/BG-OWNERSHIP-DESIGN.md). */
    for (bg = 0; bg < nbg; bg++) {
        if (cetrafs_sb_bg_owner(sb, bg) != zg_id)
            continue;
        u64 total, free;
        int ret = cetrafs_bg_data_block_stats(sb, bg, &total, &free);

        if (ret)
            return ret;
        if (free != total) {
            *out_empty = false;
            return 0;
        }
    }
    return 0;
}

/* TEST ONLY: a release goes ahead with a member's delta still accrued,
 * as before P3 -- the control of tests/kernel/zg_release_held_delta.sh. */
static bool cetrafs_release_delta_guard_off;
cetrafs_test_param(release_delta_guard_off, cetrafs_release_delta_guard_off, bool, 0644);
MODULE_PARM_DESC(release_delta_guard_off, "TEST ONLY: release a Zone Group whose member still holds a free-count delta");

/* Releases kept back because a member still held a delta (procfs info). */
atomic64_t cetrafs_release_held_delta = ATOMIC64_INIT(0);

/* TEST ONLY: hold the next Zone Group release after its members are
 * proven empty and durable, before its CAS, once
 * (tests/kernel/zg_release_vs_pool_claim.sh). */
static unsigned int cetrafs_zg_release_stall_ms;
cetrafs_test_param(zg_release_stall_ms, cetrafs_zg_release_stall_ms, uint, 0644);
MODULE_PARM_DESC(zg_release_stall_ms, "TEST ONLY: stall the next Zone Group release before its CAS, once");

/*
 * Try to release ZG #zg_id -- the release-side mirror of
 * cetrafs_zg_try_claim_one() above. Re-verifies both that it's still
 * owned by 'my_node_id' and still completely empty immediately before
 * writing (the same "decide right before you act" shape the claim path
 * already uses) -- not an error if either has changed since the
 * caller's own check (already released, reclaimed by someone else, or
 * a local allocation landed in it in the meantime); *out_released just
 * stays false.
 */
static int cetrafs_zg_try_release_one(struct super_block *sb, u32 zg_id, u32 my_node_id, bool *out_released)
{
    cetrafs_zone_group_t *zg; /* heap, not stack: a whole record */
    bool ctx_released = false;
    bool empty;
    u32 b, nbg = 0;
    int ret;

    *out_released = false;

    zg = kmalloc(sizeof(*zg), GFP_KERNEL);
    if (!zg)
        return -ENOMEM;

    /* The release below is a single compare-and-swap of the ZG's hot
     * sector, which only lands while the record still names this node:
     * the read of the owner here is advisory, and a wrong one makes the
     * swap refuse. On no-CAW hardware cetrafs_cas_record() takes the
     * node-local cas_mutex. */

    ret = cetrafs_read_zg(sb, zg_id, zg);
    if (ret)
        goto out_unlock;

    if (le16_to_cpu(zg->owner_node_id) != (u16) my_node_id) {
        ret = 0; /* no longer ours -- nothing to release */
        goto out_unlock;
    }

    /*
     * Everything the per-Block-Group release does, for every member:
     * take them out of the allocator's reach FIRST (the drain clears
     * owned_bgs under alloc_mutex, and every allocator re-tests that bit
     * under the same mutex before it sets one -- an allocation that
     * chose a member before the drain gets -EAGAIN and chooses again;
     * see cetrafs_alloc_bg_gone()), then let the counts -- now
     * including our own deltas -- and then the bitmaps decide, and make
     * those bitmaps durable before
     * the CAS hands them to the next owner, who reconciles from the
     * device. Without the drain an allocation could land between the
     * emptiness check and the CAS, in a Zone Group we no longer own;
     * without the sync, our later writeback put a stale bitmap over the
     * new owner's allocations. See cetrafs_bg_release_bitmap_ready().
     */
    nbg = le32_to_cpu(cetrafs_sb_raw(sb)->block_group_count);
    /* A member with a discard of unknown outcome outstanding is empty and
     * drained, and would pass every check below -- and the Zone Group,
     * given away, takes it to a node that writes where the UNMAP may
     * still land (review U1). */
    for (b = 0; b < nbg; b++)
        if (cetrafs_sb_bg_owner(sb, b) == zg_id && cetrafs_sb_bg_discard_pending(sb, b)) {
            ret = 0;
            goto out_unlock;
        }
    for (b = 0; b < nbg; b++)
        if (cetrafs_sb_bg_owner(sb, b) == zg_id && !cetrafs_sb_drain_bg(sb, b)) {
            ret = 0; /* a FITRIM holds a run in a member: not empty */
            goto out_undrain;
        }
    cetrafs_flush_dirty_free_counts(sb);
    /* A release promises the next owner that no delta of ours can land
     * after it (its claim keeps the members' epochs, P3). The flush above
     * skips a member another flusher -- a sync -- has already taken into
     * a flight, and a delta in flight reads as none: so each member's
     * flush right is taken, which waits that write out, before asking.
     * A member still holding a delta (its flush did not take) is kept. */
    for (b = 0; b < nbg && !READ_ONCE(cetrafs_release_delta_guard_off); b++) {
        bool pending;

        if (cetrafs_sb_bg_owner(sb, b) != zg_id)
            continue;
        cetrafs_sb_bg_flush_lock(sb, b);
        pending = cetrafs_sb_bg_delta_pending(sb, b);
        cetrafs_sb_bg_flush_unlock(sb, b);
        if (pending) {
            atomic64_inc(&cetrafs_release_held_delta);
            ret = 0;
            goto out_undrain;
        }
    }

    ret = cetrafs_zg_is_fully_empty(sb, zg_id, &empty);
    if (ret || !empty) {
        ret = 0; /* a local allocation landed here since the caller checked */
        goto out_undrain;
    }
    for (b = 0; b < nbg; b++)
        if (cetrafs_sb_bg_owner(sb, b) == zg_id && cetrafs_bg_release_bitmap_ready(sb, b))
            goto out_undrain; /* not provably empty, or not durable: keep it */
    {
        unsigned int pause = cetrafs_test_take(cetrafs_zg_release_stall_ms);

        if (pause) {
            pr_info("ZG %u release: members ready, pausing %u ms before the CAS (test)\n", zg_id, pause);
            msleep(pause); /* test-only; see the parameter */
        }
    }

    {
        /* One CAS gives it back: it only lands while the record still
         * shows OUR ownership, so a ZG reclaimed from us meanwhile (a
         * stale-peer steal) is left alone rather than blindly cleared. */
        struct cetrafs_zg_cas_ctx ctx = {.my_node_id = my_node_id, .claim = false};

        ret = cetrafs_zg_cas(sb, zg_id, &ctx);
        if (ret) {
            pr_warn("ZG release: ZG %u not released (%d)\n", zg_id, ret);
            ret = 0;
            goto out_undrain;
        }
        ctx_released = ctx.released;
    }

    /* Landed either way: it is not ours now. But a swap that found it
     * already someone else's (reclaimed from us meanwhile) gave nothing
     * back, and used to be reported -- and counted -- as a release
     * (audit N-121).
     * Out of the cache FIRST, drained marks cleared after: the drained
     * mark is what keeps a member out of owned_bgs while the Zone Group
     * is still cached, and an owner-map refresh (a claim's
     * cetrafs_bg_refresh_owner_map(), which does not take release_rwsem)
     * re-marks any member of a cached Zone Group that is not drained.
     * Cleared first, that refresh made allocatable a group whose swap
     * to FREE had landed. */
    cetrafs_sb_uncache_zg_ownership(sb, zg_id);
    for (b = 0; b < nbg; b++)
        if (cetrafs_sb_bg_owner(sb, b) == zg_id) {
            cetrafs_bg_release_drop_bitmap(sb, b);
            cetrafs_sb_bg_drain_clear(sb, b); /* drained for this release, which landed */
        }
    *out_released = ctx_released;
    if (ctx_released)
        cetrafs_event("ZG release: gave back ZG %u (empty, surplus to this node's needs)\n", zg_id);
    else
        pr_warn("ZG release: ZG %u was no longer ours at the swap -- nothing given back\n", zg_id);
    goto out_unlock;

out_undrain:
    for (b = 0; b < nbg; b++)
        if (cetrafs_sb_bg_owner(sb, b) == zg_id)
            cetrafs_sb_undrain_bg(sb, b);
out_unlock:
    kfree(zg);
    return ret;
}

static int cetrafs_zg_release_surplus_locked(struct super_block *sb, u32 my_node_id);

/* TEST ONLY: the surplus release pass does nothing while set, so a
 * suite can choose the moment it runs (grow_live_owned_race.sh). */
static bool cetrafs_zg_release_hold;
cetrafs_test_param(zg_release_hold, cetrafs_zg_release_hold, bool, 0644);
MODULE_PARM_DESC(zg_release_hold, "TEST ONLY: skip the surplus release pass");

/*
 * The release-side counterpart to cetrafs_zg_claim_one_more(): under
 * "claim the minimum, grow on demand" a node can end up holding more ZGs
 * than it still needs -- e.g. after deleting whatever made it claim
 * extra capacity in the first place. Gives back every
 * currently-owned ZG that's completely empty, down to but never below
 * one: a node must never voluntarily end up owning zero ZGs.
 *
 * Reachable in practice because allocation packs tight rather than
 * spreading: cetrafs_alloc_pick_bg() prefers the owned BG with the LEAST
 * free space (not the first with any), and cetrafs_zg_claim_one_more()
 * prefers the eligible claim candidate with the LEAST free space too. Both exist
 * so a node's own usage concentrates into as few ZGs as possible --
 * without that, ordinary even spreading across every owned ZG would
 * mean none of them ever goes back to fully empty after its first use,
 * and this function would have nothing to do.
 *
 * Releasing doesn't endanger any data: ownership only gates which ZG a
 * node may allocate *new* blocks from -- reading or writing an existing
 * block never checks it, and a free resolves the block's BG from its LBA
 * and goes to whoever owns that BG's ZG now (freed directly when ours,
 * queued for the owner otherwise: __cetrafs_free_data_extent()). This only ever releases a ZG with zero live data anyway, both
 * because that's the only state this policy is confident is truly
 * surplus and because it sidesteps the question of "is releasing a ZG
 * with live data in it actually safe" entirely.
 *
 * Called from heartbeat.c's tick, after the claim pass
 * (cetrafs_zg_claim_unowned()) and the pending-free drain, so a Zone
 * Group those frees just emptied can go back on the same tick -- same
 * cadence as the claim side. Unlike the claim side's
 * "at most one new ZG per call" (claiming speculatively was the actual
 * bug cetrafs_zg_claim_unowned()'s own design-correction fixed --
 * starving other nodes of scarce shared capacity), this may release
 * more than one ZG per call: giving back everything genuinely surplus
 * has no equivalent fairness risk, and releasing sooner is strictly
 * better for a peer that actually needs the capacity.
 *
 * Under release_rwsem for write: every drain this pass makes is undone
 * or completed before the allocator is told to look again. */
int cetrafs_zg_release_surplus(struct super_block *sb, u32 my_node_id)
{
    int ret;

    if (READ_ONCE(cetrafs_zg_release_hold))
        return 0; /* test-only; see the parameter */

    cetrafs_sb_release_lock(sb);
    ret = cetrafs_zg_release_surplus_locked(sb, my_node_id);
    cetrafs_sb_release_unlock(sb);
    return ret;
}

/*
 * Does the volume still have room a peer can claim without this node's
 * help: unowned Block Groups (the pool shards) plus the free space of
 * Zone Groups nobody owns, at least 1/CETRAFS_HANDBACK_GRACE_POOL_FRAC
 * of the data capacity? The hand-back grace keeps empty groups parked on
 * this node, and on a nearly full volume those are exactly what a peer
 * runs out of: there the grace is waived and the space goes back at the
 * next beat, as it did before the grace existed.
 *
 * One batched fresh read of the Zone Group table, and only on a pass
 * that has a Zone Group in its grace. Anything unreadable answers "no
 * room": a wrong "no room" costs one early hand-back, a wrong "room"
 * costs a peer an ENOSPC.
 */
#define CETRAFS_HANDBACK_GRACE_POOL_FRAC 20U /* 5% */
static bool cetrafs_zg_pool_has_room(struct super_block *sb)
{
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    u64 total = cetrafs_sb_total_data_blocks(sb), room = 0;
    bool prefetched;
    u32 zg_count, z;

    if (!raw_sb || !total)
        return false;
    zg_count = le32_to_cpu(raw_sb->zone_group_count);
    prefetched = cetrafs_zg_prefetch_all(sb);
    for (z = 0; z < zg_count; z++) {
        struct cetrafs_zg_info zi;
        int ret = prefetched ? cetrafs_zg_get_info_prefetched(sb, z, &zi) : cetrafs_zg_get_info(sb, z, &zi);

        if (ret == -EUCLEAN)
            continue; /* a damaged record: nobody can claim its space */
        if (ret)
            return false;
        room += zi.pool_free_blocks;
        if (zi.owner_node_id == CETRAFS_NODE_ID_NONE)
            room += zi.free_data_blocks;
        cond_resched();
    }
    return room >= div_u64(total, CETRAFS_HANDBACK_GRACE_POOL_FRAC);
}

/* The grace for one pass: in it, and the volume has room (above); the
 * room is read once per pass and only when some Zone Group asks. */
static bool cetrafs_zg_keep_for_grace(struct super_block *sb, u32 zg_id, int *room)
{
    if (!cetrafs_sb_zg_in_handback_grace(sb, zg_id))
        return false;
    if (*room < 0)
        *room = cetrafs_zg_pool_has_room(sb);
    return *room > 0;
}

static int cetrafs_zg_release_surplus_locked(struct super_block *sb, u32 my_node_id)
{
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    u32 zg_count, z, owned_count = 0, deferred = 0;
    struct cetrafs_handback_pass pass = {};
    int room = -1; /* cetrafs_zg_keep_for_grace(): not read yet */
    int ret;

    if (!raw_sb)
        return -EINVAL;

    zg_count = le32_to_cpu(raw_sb->zone_group_count);

    for (z = 0; z < zg_count; z++) {

        if (cetrafs_sb_zg_owned_cached(sb, z))
            owned_count++;
    }

    /*
     * Before considering whole Zone Groups, hand back the empty BLOCK
     * GROUPS inside the ones we are keeping.
     *
     * This is the hoarding case: the whole-Zone-Group test below is
     * all-or-nothing, so a Zone Group with two used Block Groups out of
     * a hundred gives back nothing and the other ninety-eight stay out
     * of everyone's reach. Runs even when this node owns a single Zone
     * Group -- that is precisely when the old test can never fire, and
     * when a node that deleted most of its data would otherwise sit on
     * all of it. docs/internal/BG-OWNERSHIP-DESIGN.md
     */
    for (z = 0; z < zg_count; z++) {
        u32 freed = 0, held = 0;

        if (!cetrafs_sb_zg_owned_cached(sb, z))
            continue;
        /* In its hand-back grace (claimed or allocated in lately) on a
         * volume with room: its empty groups stay, its outstanding
         * discards are still seen to (cetrafs_sb_zg_in_handback_grace()). */
        if (cetrafs_bg_release_empty(sb, z, cetrafs_zg_keep_for_grace(sb, z, &room), &freed, &held, &pass) ==
                0 &&
            freed)
            cetrafs_event("ZG %u: handed back %u empty Block Group(s)\n", z, freed);
        deferred += held;
    }

    if (owned_count <= 1)
        return 0; /* nothing surplus to give back at Zone Group level */
    /* Empty Block Groups kept for a later tick's discard budget: a whole
     * Zone Group given back now would take them to the pool untrimmed. */
    if (deferred)
        return 0;

    /*
     * Flush before giving anything back.
     *
     * Emptiness is judged from the member Block Groups' counters, which
     * are updated in the buffer the moment blocks are freed -- so a ZG
     * reads fully empty while its own aggregate delta is still accrued
     * in memory. Releasing there leaves that delta to be applied later,
     * by cetrafs_flush_dirty_free_counts(), to a Zone Group this node no
     * longer owns: harmless on one node, and on a cluster a double
     * count, because whoever claimed it in the meantime reconciled the
     * aggregate from the bitmaps -- which already include these frees.
     */
    ret = cetrafs_flush_dirty_free_counts(sb);
    if (ret)
        return ret;

    for (z = 0; z < zg_count && owned_count > 1; z++) {
        bool empty, did_release;

        if (!cetrafs_sb_zg_owned_cached(sb, z))
            continue;
        /* Claimed or allocated in lately: kept, empty or not -- the
         * stop-and-go of issue 13 gave back whole Zone Groups too. */
        if (cetrafs_zg_keep_for_grace(sb, z, &room))
            continue;

        ret = cetrafs_zg_is_fully_empty(sb, z, &empty);
        if (ret)
            return ret;
        if (!empty)
            continue;

        /* A delta accrued since the flush above: another thread freed
         * into this ZG while we were looking at it. Leave it owned and
         * release it on a later tick, rather than stranding the delta. */
        if (cetrafs_sb_zg_delta_pending(sb, z))
            continue;

        ret = cetrafs_zg_try_release_one(sb, z, my_node_id, &did_release);
        if (cetrafs_zg_skip_unreadable(ret))
            continue;
        if (ret)
            return ret;

        if (did_release)
            owned_count--;
    }

    return 0;
}

/*
 * A READ-ONLY mount hands back every Zone Group its row still owns.
 *
 * Unmount leaves a node's Zone Groups owned by its departed row, for a
 * peer to take; a crash leaves them owned by a dead one. Either way the
 * row comes back live when this node registers again -- and a read-only
 * mount then neither allocates from them nor drains the frees peers
 * queue against them, while no peer can take them from a live row. The
 * capacity was gone from the cluster for as long as the observer stayed
 * mounted, and the queues only filled (audit L35).
 *
 * Safe to give back as they stand: this node's own journal was replayed
 * above, it allocated nothing in this incarnation, and whoever claims an
 * unowned Zone Group reconciles its counts from the bitmaps and drains
 * its queue. Each release is the ordinary owner-guarded CAS, so a Zone
 * Group a peer reclaimed meanwhile is left alone.
 *
 * The claimer keeps each matching count's epoch (P3): no delta can land
 * late. This incarnation accrued none, and the previous one was this
 * host -- unmounted or rebooted, so nothing of it is still issuing
 * writes. A late delta needs a previous owner that may still be ALIVE,
 * which is a steal from a peer, and a steal moves every epoch.
 */
int cetrafs_zg_release_all_rdonly(struct super_block *sb, u32 my_node_id)
{
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    cetrafs_zone_group_t *zg;
    u32 z, n = 0;
    int ret = 0;

    if (!raw_sb)
        return -EINVAL;
    zg = kmalloc(sizeof(*zg), GFP_KERNEL);
    if (!zg)
        return -ENOMEM;
    for (z = 0; z < le32_to_cpu(raw_sb->zone_group_count); z++) {
        struct cetrafs_zg_cas_ctx ctx = {.my_node_id = my_node_id, .claim = false};

        ret = cetrafs_read_zg(sb, z, zg);
        if (cetrafs_zg_skip_unreadable(ret)) {
            ret = 0;
            continue;
        }
        if (ret)
            break;
        if (le16_to_cpu(zg->owner_node_id) != (u16) my_node_id)
            continue;
        ret = cetrafs_zg_cas(sb, z, &ctx);
        if (ret) {
            pr_err("read-only mount: could not hand back Zone Group %u (%d)\n", z, ret);
            break;
        }
        cetrafs_sb_uncache_zg_ownership(sb, z);
        n++;
    }
    kfree(zg);
    if (n)
        pr_info("read-only mount: handed back %u Zone Group(s) this node owned before\n", n);
    return ret;
}

/* --- Pending-free queues ---------------------
 *
 * A node freeing a data block whose BG belongs to someone else's ZG (or
 * to no one) must never RMW that BG's bitmap/counters itself -- the
 * owner may be concurrently allocating from the very same bitmap block,
 * and whichever node's write-back lands last silently reverts the
 * other's bit flips (the owner's lost allocations then get handed out
 * AGAIN to a different file later: silent cross-file corruption; see
 * see alloc.c for the full analysis). Instead the freeing node appends
 * a {lba, count} entry to the owning ZG's small on-disk queue
 * (sb.pending_free_start, CETRAFS_PENDING_FREE_BLOCKS_PER_ZG blocks per
 * ZG, zero-filled by mkfs) by compare-and-swap, and the owner
 * applies it to its own bitmaps -- at mount, at claim, and on every
 * heartbeat tick. The queue block itself is only ever changed by
 * compare-and-swap (appenders and the draining owner alike), so it has no
 * concurrent-writer problem of its own; reads of it are always uncached
 * for the same reason as every other cross-node-shared structure.
 *
 * Crash safety: an appender syncs the entry before returning (a crash
 * before that loses the free -- a bounded leak, same class as crashing
 * before evict ever ran). The drain CONSUMES an entry (zeroes it, by
 * CAS) before it applies it, so a crash between the two loses the free
 * -- a leak the scrub reclaims -- and never applies one twice. Applying
 * twice would NOT be harmless: cetrafs_apply_pending_free() clears any
 * bit that is set, and by the second time the block may belong to a new
 * file. The same ordering is why an entry still in the queue has never
 * been applied, and why fsck refuses one that names a block in use.
 */

static int cetrafs_zg_queue_span(struct super_block *sb, u32 zg_id, u64 *out_start, u32 *out_blocks)
{
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);

    if (!raw_sb)
        return -EINVAL;
    if (zg_id >= le32_to_cpu(raw_sb->zone_group_count))
        return -EINVAL;

    *out_blocks = le32_to_cpu(raw_sb->pending_free_blocks_per_zg);
    *out_start = le64_to_cpu(raw_sb->pending_free_start) + (u64) zg_id * *out_blocks;
    return 0;
}

/* --- the queue as CAS-able slot arrays --------------------------------
 *
 * A pending-free entry is a fixed-size {lba, count, magic} record in a
 * fixed slot array, which is precisely the shape a compare-and-swap
 * wants: appending is "swap an empty slot for a filled one" and
 * consuming is "swap a filled slot back to empty". So neither side takes
 * a lock: a foreign free -- every free of a peer's file, whose blocks
 * live in the peer's Zone Group -- costs one swap, not a device-wide
 * exclusion.
 *
 * A CAS covers one region (cetrafs_cas_region_size(), a logical block --
 * 512 B on a LUN with 512-byte logical blocks, so 16 slots of 32 bytes,
 * the last a trailer), not the whole 4 KiB block, so the
 * queue is walked region by region.
 */
#define CETRAFS_PF_PER_REGION(sb) (cetrafs_cas_region_size(sb) / sizeof(cetrafs_pending_free_t))

struct cetrafs_pf_append_ctx {
    const struct cetrafs_pf_ent *ents; /* the entries still to place, in order */
    u32 n;                             /* how many */
    u32 placed;                        /* placed by the LAST mutate run */
};

/* Is this slot's entry one a drain can apply? A non-zero lba without
 * the magic, or with no count, is garbage: the drain reports and clears
 * it, and nothing else vouches for its blocks. */
static bool cetrafs_pf_entry_valid(const cetrafs_pending_free_t *pe)
{
    return cetrafs_le32(pe->magic) == CETRAFS_PENDING_FREE_MAGIC && cetrafs_le32(pe->count) != 0;
}

/* Does this region image have a free slot? The append path's snapshot uses
 * it to skip a full region without a swap. A snapshot only chooses where to
 * try -- the swap's own compare decides -- so a wrong answer costs a swap. */
static bool cetrafs_pf_region_has_room(const cetrafs_pending_free_t *ent, unsigned int region)
{
    unsigned int e, slots = region / sizeof(*ent);

    for (e = 0; e < slots; e++)
        if (cetrafs_pf_slot_is_entry(e) && !ent[e].lba)
            return true;
    return false;
}

/* Fill the free slots of one region with the head of ents[], in order, as
 * many as fit. The CAS runs this on a fresh image on every attempt, so
 * 'placed' always describes the swap that lands: an attempt that loses
 * resets it, and the run that wins counts again. Nothing placed is "region
 * full" (-EEXIST), which is no swap at all -- and a lost race lands the
 * same entries in whatever slots the new image has free. */
static int cetrafs_pf_append_mutate(void *image, unsigned int len, void *priv)
{
    struct cetrafs_pf_append_ctx *ctx = priv;
    cetrafs_pending_free_t *ent = image;
    unsigned int slots = len / sizeof(*ent);
    unsigned int e;

    ctx->placed = 0;
    for (e = 0; e < slots && ctx->placed < ctx->n; e++) {
        const struct cetrafs_pf_ent *src = &ctx->ents[ctx->placed];

        if (!cetrafs_pf_slot_is_entry(e) || cetrafs_le64(ent[e].lba) != 0)
            continue;
        ent[e].lba = cetrafs_cpu_to_le64(src->lba);
        ent[e].count = cetrafs_cpu_to_le32(src->count);
        ent[e].magic = cetrafs_cpu_to_le32(CETRAFS_PENDING_FREE_MAGIC);
        ent[e].free_gen = cetrafs_cpu_to_le64(src->stamp);
        ent[e].pad = cetrafs_cpu_to_le64(0);
        ctx->placed++;
    }
    return ctx->placed ? 0 : -EEXIST; /* this region is full; the caller tries the next */
}

/* How many times a foreign free was appended to a peer's pending-free
 * queue. This path is UNREACHABLE on the single-node loop harness by
 * construction (a volume with no atomic CAW admits one mounter, so there is
 * no foreign owner to queue for -- every free takes the direct fast path),
 * so this counter is the only thing that confirms the append path runs at
 * all: it rises only on a real multi-node volume. ctest's dir-storm, where
 * each node unlinks the files the OTHER node created, drives it. Exposed in
 * procfs 'info' so a two-node run can assert it moved. */
atomic64_t cetrafs_pending_appends = ATOMIC64_INIT(0);
/* Entries those appends carried: one per extent appended, however many a
 * single compare-and-swap placed (pending_free_appends counts swaps). */
atomic64_t cetrafs_pending_entries = ATOMIC64_INIT(0);
/*
 * Freeze the forensic state of a foreign-free leak in the log. By the time
 * anyone inspects a recovered cluster, the owner that was not draining may
 * be back online and look perfectly healthy -- so capture, at THIS instant,
 * who owns the ZG, whether it was stale, its last heartbeat, and how long
 * ago that was. Without this the only evidence is "owner not draining?" and
 * a node that has since recovered.
 */
static void cetrafs_zg_log_foreign_free_leak(struct super_block *sb, u32 zg_id, u64 lba, u32 count)
{
    struct cetrafs_zg_info zi;
    cetrafs_node_entry_t row;
    bool stale = false;
    u32 my_id = CETRAFS_NODE_ID_NONE, owner = CETRAFS_NODE_ID_NONE;
    s64 now = ktime_get_real_seconds();

    cetrafs_sb_get_node_id(sb, &my_id);
    if (cetrafs_zg_get_info(sb, zg_id, &zi) == 0)
        owner = zi.owner_node_id;
    cetrafs_node_is_stale(sb, owner, &stale);

    if (owner != CETRAFS_NODE_ID_NONE && cetrafs_node_get_entry(sb, owner, &row) == 0)
        pr_err(
            "pending free LEAK: ZG %u queue full, DROPPING [%llu +%u). owner=node %u "
            "state=%u hb_seq=%llu last_seen=%lld (%llds ago, now=%lld) stale=%s; this=node %u. "
            "Blocks stay allocated until the owner drains or fsck -r reclaims them.\n",
            zg_id, (unsigned long long) lba, count, owner, cetrafs_le32(row.state),
            (unsigned long long) cetrafs_le64(row.hb_seq), (long long) cetrafs_le64(row.last_seen),
            (long long) (now - (s64) cetrafs_le64(row.last_seen)), (long long) now, stale ? "YES" : "no", my_id);
    else
        pr_err(
            "pending free LEAK: ZG %u queue full, DROPPING [%llu +%u). owner=node %u (row unreadable) "
            "stale=%s; this=node %u.\n",
            zg_id, (unsigned long long) lba, count, owner, stale ? "YES" : "no", my_id);
}

/* How long a ZG's queue is remembered as full before another append is
 * allowed to scan it. The owner drains on its own heartbeat tick, so
 * nothing is lost by not looking in between -- and looking costs
 * qblocks * regions device round trips per extent. 0 disables the
 * memory entirely, which is the negative control the test uses. */
static unsigned int cetrafs_pf_full_backoff_ms = 1000;
module_param_named(pf_full_backoff_ms, cetrafs_pf_full_backoff_ms, uint, 0644);
MODULE_PARM_DESC(pf_full_backoff_ms, "ms to skip scanning a pending-free queue known to be full (0 = always scan)");

/* Test-only: behave as if every foreign queue were full, so the drop
 * path can be exercised without a second node filling the queue. */
static bool cetrafs_pf_force_queue_full;
cetrafs_test_param(pf_force_queue_full, cetrafs_pf_force_queue_full, bool, 0644);
MODULE_PARM_DESC(pf_force_queue_full, "test-only: treat every pending-free queue as full");

atomic64_t cetrafs_pf_full_scans = ATOMIC64_INIT(0);
/* Queue blocks actually read by drain passes. The drain runs on every
 * heartbeat tick for every owned ZG, so this is the number that must
 * stay proportional to how full the queue is, not to how big it is. */
atomic64_t cetrafs_pf_drain_blocks = ATOMIC64_INIT(0);
/* Pending-free entries whose blocks a drain applied: what a drain gave
 * back, where pf_drain_blocks counts what it read. */
static atomic64_t cetrafs_pf_applied = ATOMIC64_INIT(0);
atomic64_t cetrafs_pf_drop_runs = ATOMIC64_INIT(0);
atomic64_t cetrafs_pf_drop_blocks = ATOMIC64_INIT(0);

/* TEST ONLY: every foreign-free queue append waits this long first, so
 * a truncate of a fragmented file keeps its frees in flight for as long
 * as a peer's scrub needs to meet them (ctest frees-in-flight). */
static unsigned int cetrafs_pf_append_stall_ms;
cetrafs_test_param(pf_append_stall_ms, cetrafs_pf_append_stall_ms, uint, 0644);
MODULE_PARM_DESC(pf_append_stall_ms, "TEST ONLY: delay every foreign-free queue append (ms)");

/* TEST ONLY: the append's planning read takes one round trip per queue
 * block, as before P10's batch -- the control of
 * tests/kernel/pf_append_one_read.sh. */
static bool cetrafs_pf_append_serial;
cetrafs_test_param(pf_append_serial, cetrafs_pf_append_serial, bool, 0644);
MODULE_PARM_DESC(pf_append_serial, "TEST ONLY: a foreign-free append reads its queue one block per round trip");

/* Read requests the appends' planning reads made: one per batched pass,
 * or one per block read singly (procfs info pf_append_reads). */
atomic64_t cetrafs_pf_append_reads = ATOMIC64_INIT(0);

#define CETRAFS_PF_APPEND_CHUNK 8U

/* Release what a planning read left unconsumed. */
static void cetrafs_pf_put_bhs_keep(struct buffer_head **bhs, u32 n)
{
    u32 i;

    for (i = 0; bhs && i < n; i++) {
        brelse(bhs[i]);
        bhs[i] = NULL;
    }
}

/* ...and free the array. */
static void cetrafs_pf_put_bhs(struct buffer_head **bhs, u32 n)
{
    cetrafs_pf_put_bhs_keep(bhs, n);
    kfree(bhs);
}

int cetrafs_zg_queue_foreign_frees(struct super_block *sb,
                                   u32 zg_id,
                                   const struct cetrafs_pf_ent *ents,
                                   u32 n,
                                   u32 *dropped)
{
    struct cetrafs_pf_append_ctx ctx;
    unsigned int region = cetrafs_cas_region_size(sb);
    unsigned int regions = CETRAFS_BLOCK_SIZE / region;
    unsigned int pass;
    u8 *snap = NULL, *seed = NULL;
    struct buffer_head **bhs = NULL;
    u64 qstart;
    u32 qblocks, qb, next = 0;
    bool scanned = true; /* false: the backoff skipped the scan */
    int ret = 0;

    *dropped = 0;
    if (!n)
        return 0;
    if (READ_ONCE(cetrafs_pf_append_stall_ms))
        msleep(READ_ONCE(cetrafs_pf_append_stall_ms)); /* TEST ONLY */

    ret = cetrafs_zg_queue_span(sb, zg_id, &qstart, &qblocks);
    if (ret)
        goto append_failed;

    /* Known full: do not scan. The scan is qblocks * regions device
     * round trips and it just failed; the owner drains on its own tick,
     * not because we looked again. Deleting one large image is tens of
     * thousands of extents, and paying the full scan for each is what
     * makes the filesystem feel stopped. */
    if (cetrafs_sb_zg_pf_backoff_active(sb, zg_id)) {
        scanned = false;
        goto queue_full;
    }

    /* Where the swaps go. The scan starts at block 0 on every pass: the
     * drain's quiet probe stops at CETRAFS_PF_DRAIN_EMPTY_RUN empty blocks,
     * which is only sound while appends fill from the front, so no cursor
     * may skip the front.
     *
     * Each block is read ONCE per pass, forced fresh, into a snapshot, and
     * the snapshot picks the regions to try: a region it shows full costs no
     * I/O, and a region with room gets one seeded CAS whose first compare is
     * the snapshot's image. A stale snapshot costs only that swap -- the CAS
     * miscompares, re-reads, and the mutator runs on the live image, which
     * is full (-EEXIST: next region) or has room (it places). The CAS decides;
     * the snapshot only chooses where to try. The scan this replaces paid one
     * CAS, one device read, for every full region ahead of the swap, so each
     * swap cost O(full regions) and a delete of N extents cost O(N^2/16). */
    snap = kmalloc(CETRAFS_BLOCK_SIZE, GFP_NOFS);
    seed = kmalloc(region, GFP_NOFS);
    if (!snap || !seed) {
        ret = -ENOMEM;
        goto append_failed_free;
    }

    bhs = kcalloc(CETRAFS_PF_APPEND_CHUNK, sizeof(*bhs), GFP_NOFS);
    if (!bhs) {
        ret = -ENOMEM;
        goto append_failed_free;
    }
    for (pass = 0; pass < 2 && next < n; pass++) {
        bool batched = false;

        for (qb = 0; qb < qblocks && next < n; qb++) {
            u32 k = qb % CETRAFS_PF_APPEND_CHUNK;
            struct buffer_head *bh;
            unsigned int r;

            /* The planning read, a chunk at a time: one wait per
             * CETRAFS_PF_APPEND_CHUNK queue blocks rather than one round
             * trip per block (P10). The scan still stops at the first
             * chunk that places everything, so an append to a queue with
             * room at its front reads one chunk. */
            if (k == 0) {
                u32 c = min_t(u32, CETRAFS_PF_APPEND_CHUNK, qblocks - qb);

                cetrafs_pf_put_bhs_keep(bhs, CETRAFS_PF_APPEND_CHUNK);
                batched = !READ_ONCE(cetrafs_pf_append_serial);
                if (batched) {
                    atomic64_inc(&cetrafs_pf_append_reads);
                    if (cetrafs_bread_uncached_batch(sb, qstart + qb, c, bhs))
                        batched = false; /* the per-block reader below retries each */
                }
            }
            if (batched) {
                bh = bhs[k];
                bhs[k] = NULL;
            } else {
                atomic64_inc(&cetrafs_pf_append_reads);
                bh = cetrafs_bread_uncached_retry(sb, qstart + qb);
            }
            if (!bh) {
                ret = -EIO;
                goto append_failed_free;
            }
            memcpy(snap, bh->b_data, CETRAFS_BLOCK_SIZE);
            brelse(bh);

            for (r = 0; r < regions && next < n; r++) {
                const u8 *img = snap + (size_t) r * region;

                /* Test-only: behave as a full region. Deliberately inside
                 * the loop, so the READ still happens and is counted --
                 * modelling a queue that is full, not one that is skipped.
                 * The CAS is not issued, so the test does not pay for I/O
                 * it is only counting. */
                if (cetrafs_pf_force_queue_full)
                    continue;
                if (!cetrafs_pf_region_has_room((const cetrafs_pending_free_t *) img, region))
                    continue;
                memcpy(seed, img, region);
                ctx.ents = &ents[next];
                ctx.n = n - next;
                ctx.placed = 0;
                ret = cetrafs_cas_region_seeded(sb, qstart + qb, r, seed, region, cetrafs_pf_append_mutate, &ctx);
                if (ret == 0) {
                    u64 runs, blocks;

                    /* ctx.placed is what the winning swap carried: see the mutator. */
                    next += ctx.placed;
                    atomic64_inc(&cetrafs_pending_appends);
                    atomic64_add(ctx.placed, &cetrafs_pending_entries);
                    /* Space again: say what the burst cost, once. */
                    if (cetrafs_sb_zg_pf_take_drops(sb, zg_id, &runs, &blocks))
                        pr_warn("pending free: ZG %u queue drained; %llu run(s)/%llu block(s) "
                                "were dropped while it was full and stay allocated until the "
                                "owner's scrub or fsck -r reclaims them\n",
                                zg_id, (unsigned long long) runs, (unsigned long long) blocks);
                    continue;
                }
                if (ret == -EEXIST || ret == -EBUSY)
                    continue; /* region full, or lost the race too often: move on */
                goto append_failed_free;
            }
        }
    }
    cetrafs_pf_put_bhs(bhs, CETRAFS_PF_APPEND_CHUNK);
    kfree(snap);
    kfree(seed);
    if (next == n)
        return 0;

    /* One scan of every slot in the ZG's queue, completed without finding
     * room for the rest. This is the cost the backoff exists to stop
     * repeating: qblocks * regions device round trips, per burst. */
    atomic64_inc(&cetrafs_pf_full_scans);

queue_full:
    /*
     * Every slot across the ZG's queue is taken. The owner drains every
     * heartbeat tick, so the queue is only full because the owner is
     * STALE (offline/crashed -- its queue will never drain) or a delete
     * burst briefly outran the 15 s drain.
     *
     * A stale owner's Zone Group has to be taken over, or every free
     * past the queue's capacity leaks for the whole outage (a real
     * cluster: an owner powered off, a peer deleted its files). But NOT
     * here. This runs inside the free: truncate and punch hold
     * inode_lock and invalidate_lock, evict can be the inode shrinker,
     * a directory free holds the namespace lock -- and a steal fences,
     * replays the dead node's whole journal with its wait loop, and
     * recounts every member bitmap. A guest discard stalled its VM and
     * every reader of the image behind invalidate_lock for the replay
     * budget (audit 2026-11-06 M6). So this free takes the leak path
     * below and asks the heartbeat to adopt the Zone Group, which it
     * does on its next tick with none of those locks held; the scrub of
     * the adopted Zone Group then reclaims what was dropped here.
     */
    cetrafs_sb_zg_want_adopt(sb, zg_id);

    /*
     * Owner is alive but not draining fast enough (a burst). A loud,
     * bounded leak -- the blocks stay marked allocated, never a silent
     * loss -- with the owner's state frozen in the log, since by the
     * time anyone inspects it the owner may have recovered. Every extent
     * not placed is counted and reported to the caller in *dropped; it is
     * not an error for the caller's operation.
     */
    {
        u64 blocks = 0;
        u32 i;

        for (i = next; i < n; i++)
            blocks += ents[i].count;
        *dropped = n - next;
        /* Count every drop; do the EXPENSIVE diagnostic only on the first of
         * a burst. The full message reads the ZG record and the owner's
         * registry row -- two device round trips -- and is worth it once,
         * to name who was not draining and whether they were alive. Tens of
         * thousands of copies of it are just a console storm on a path that
         * is already failing. The rest are summarised when the queue drains
         * (see the append path above) or at unmount. */
        atomic64_add(n - next, &cetrafs_pf_drop_runs);
        atomic64_add(blocks, &cetrafs_pf_drop_blocks);
        if (cetrafs_sb_zg_pf_note_drop(sb, zg_id, n - next, blocks, cetrafs_pf_full_backoff_ms, scanned))
            cetrafs_zg_log_foreign_free_leak(sb, zg_id, ents[next].lba, ents[next].count);
    }
    return 0;

append_failed_free:
    cetrafs_pf_put_bhs(bhs, CETRAFS_PF_APPEND_CHUNK);
    kfree(snap);
    kfree(seed);
    goto append_failed;

append_failed:
    /* The device refused a swap, or the queue could not be located: nothing
     * more of this batch is queued, and its blocks stay allocated for the
     * scrub. Not a queue drop -- say so, and tell the caller how many. */
    *dropped = n - next;
    pr_err_ratelimited("pending free: ZG %u: %u extent(s) not queued (%d) -- left allocated for the scrub\n", zg_id,
                       n - next, ret);
    return ret;
}

/* What one consume swap of a single region took. Rebuilt from the image
 * on every attempt, so once the CAS lands it is exactly what the WINNING
 * swap removed from the queue -- and that is EVERY valid entry the image
 * held, not only what an earlier read listed: an entry a peer appended
 * between that read and this swap is consumed and applied by this drain
 * rather than left behind for a later one (L19). On -EBUSY it is what the
 * last attempt found still queued. (The CAS impl maps a mutate's "nothing
 * to do" to plain success, so the return value cannot say what was
 * consumed; this can.) */
struct cetrafs_pf_drain_ctx {
    u32 n;
    struct cetrafs_pf_ent seen[CETRAFS_PENDING_FREE_PER_BLOCK];
    /* TEST ONLY (pf_drain_weaken bit 2): the region as the drain's read
     * found it; when set, only entries still equal to it are consumed. */
    const cetrafs_pending_free_t *listed;
    cetrafs_pending_free_t listed_copy[CETRAFS_PENDING_FREE_PER_BLOCK];
};

/* TEST ONLY: switch off one part of the drain's copy rule (L19), so each
 * case of tests/kernel/pf_stale_copy_later_drain.sh has its control in
 * the tree. Bits: 1 = consume stops at an empty run of queue blocks
 * (the old scan); 2 = consume only what the read listed; 4 = apply a
 * range even while a copy is held; 8 = no re-read after consuming. */
/* TEST ONLY: a region holding only garbage waits for a valid entry, as
 * before BM-12 (the control of tests/kernel/pf_garbage_cleared.sh). */
static bool cetrafs_pf_garbage_waits;
cetrafs_test_param(pf_garbage_waits, cetrafs_pf_garbage_waits, bool, 0644);
MODULE_PARM_DESC(pf_garbage_waits, "TEST ONLY: a pending-free region holding only garbage is not swapped");

static unsigned int cetrafs_pf_drain_weaken;
cetrafs_test_param(pf_drain_weaken, cetrafs_pf_drain_weaken, uint, 0644);
MODULE_PARM_DESC(pf_drain_weaken, "TEST ONLY: disable parts of the drain's copy rule (bits: 1 sweep, 2 consume-all, 4 hold, 8 recheck)");

static int cetrafs_pf_drain_mutate(void *image, unsigned int len, void *priv)
{
    struct cetrafs_pf_drain_ctx *ctx = priv;
    cetrafs_pending_free_t *ent = image;
    unsigned int slots = min_t(unsigned int, len / sizeof(*ent), ARRAY_SIZE(ctx->seen));
    unsigned int e;
    bool changed = false;

    /* Reset per attempt: a retry runs on a FRESH image, and what this
     * swap consumes is only what it finds there. */
    ctx->n = 0;
    for (e = 0; e < slots; e++) {
        /* The trailer slot's lba is always 0; asked anyway, so the
         * garbage clear below can never reach a stamp (G-6). */
        if (!cetrafs_pf_slot_is_entry(e) || cetrafs_le64(ent[e].lba) == 0)
            continue;

        /* Garbage is cleared on sight. Nothing can ever apply it, so
         * leaving it would wedge that slot -- a region holding only
         * garbage is swapped for too (BM-12). */
        if (!cetrafs_pf_entry_valid(&ent[e])) {
            memset(&ent[e], 0, sizeof(ent[e]));
            changed = true;
            continue;
        }

        if (ctx->listed && (ctx->listed[e].lba != ent[e].lba || ctx->listed[e].count != ent[e].count))
            continue; /* TEST ONLY: not in the read's list (pf_drain_weaken bit 2) */

        /* Every valid entry, duplicates included: each copy consumes its
         * own slot, and the drain applies a range once however many
         * copies it consumed. */
        ctx->seen[ctx->n].lba = cetrafs_le64(ent[e].lba);
        ctx->seen[ctx->n].count = cetrafs_le32(ent[e].count);
        ctx->seen[ctx->n].stamp = cetrafs_le64(ent[e].free_gen);
        ctx->n++;
        memset(&ent[e], 0, sizeof(ent[e]));
        changed = true;
    }

    return changed ? 0 : 1; /* 1 = nothing to do, not an error */
}

/* TEST ONLY: pause between two applies of one drain batch
 * (tests/kernel/pf_duplicate_applied_once.sh). */
static unsigned int cetrafs_pf_apply_stall_ms;
cetrafs_test_param(pf_apply_stall_ms, cetrafs_pf_apply_stall_ms, uint, 0644);
MODULE_PARM_DESC(pf_apply_stall_ms, "TEST ONLY: pause between the applies of one pending-free drain batch");

/* TEST ONLY: report this queue region's consume as busy, every time
 * (region index = queue block * regions-per-block + region; value is
 * index + 1, 0 = off) -- concurrent appenders winning every race, which
 * one node cannot arrange (tests/kernel/pf_stale_copy_later_drain.sh). */
static unsigned int cetrafs_pf_drain_busy_region;
cetrafs_test_param(pf_drain_busy_region, cetrafs_pf_drain_busy_region, uint, 0644);
MODULE_PARM_DESC(pf_drain_busy_region, "TEST ONLY: a drain finds this queue region (index+1, 0 = off) always busy");

/* TEST ONLY, one-shot: pause between a drain's read of the whole queue
 * and its consume swaps, the window a peer's append lands in
 * (tests/kernel/pf_stale_copy_later_drain.sh). 0 = off. */
static unsigned int cetrafs_pf_drain_consume_stall_ms;
cetrafs_test_param(pf_drain_consume_stall_ms, cetrafs_pf_drain_consume_stall_ms, uint, 0644);
MODULE_PARM_DESC(pf_drain_consume_stall_ms, "TEST ONLY: one-shot pause between a drain's queue read and its consumes");

atomic64_t cetrafs_pf_drain_sweeps = ATOMIC64_INIT(0);
atomic64_t cetrafs_pf_drain_held = ATOMIC64_INIT(0);
atomic64_t cetrafs_pf_drain_busy_waits = ATOMIC64_INIT(0);

/* A busy region's consume is retried this many times, backing off 1, 2,
 * 4 ... ms (about a quarter of a second in all) before the drain gives
 * up on it for this pass. Bounded: a drain runs on the heartbeat, and an
 * unbounded wait on appenders would be a tick that never ends. Only a
 * drain that may wait does: the allocator's runs under a write's
 * inode_lock and invalidate_lock, where each busy region would add a
 * quarter second to a VM's write (review F4). There a busy region is
 * tried once and held -- the hold keeps that correct, and the
 * heartbeat's next drain retries it. */
#define CETRAFS_PF_BUSY_RETRIES 8

/* Does this region hold any entry at all (valid or garbage)? */
static bool cetrafs_pf_region_used(const cetrafs_pending_free_t *ent, unsigned int slots)
{
    unsigned int e;

    for (e = 0; e < slots; e++)
        if (cetrafs_pf_slot_is_entry(e) && ent[e].lba)
            return true;
    return false;
}

/* Grow a drain's list of consumed entries to hold 'need'. */
static int cetrafs_pf_got_reserve(struct cetrafs_pf_ent **got, u32 *cap, u32 need)
{
    struct cetrafs_pf_ent *n;
    u32 ncap;

    if (need <= *cap)
        return 0;
    ncap = max_t(u32, need, *cap ? *cap * 2 : 256);
    n = kvmalloc_array(ncap, sizeof(*n), GFP_NOFS);
    if (!n)
        return -ENOMEM;
    if (*got)
        memcpy(n, *got, (size_t) *cap * sizeof(*n));
    kvfree(*got);
    *got = n;
    *cap = ncap;
    return 0;
}

/* Record a range a region still holds after this drain: no consumed copy
 * of any part of it may be applied (see cetrafs_zg_drain_one()). A store,
 * not an insert, so overlapping ranges keep their union covered. */
static int cetrafs_pf_hold_range(struct maple_tree *mt, u64 lba, u32 count)
{
    if (!count || lba + count - 1 < lba)
        return 0; /* garbage: nothing will ever apply it */
    return mtree_store_range(mt, (unsigned long) lba, (unsigned long) (lba + count - 1), xa_mk_value(1), GFP_NOFS);
}

/* Hold every range a region still has -- garbage included, which holds
 * nothing (cetrafs_pf_hold_range()). True if one could not be held: the
 * caller then holds everything. */
static bool cetrafs_pf_hold_region(struct maple_tree *mt, const cetrafs_pending_free_t *ent, unsigned int slots)
{
    bool failed = false;
    unsigned int e;

    for (e = 0; e < slots; e++)
        if (ent[e].lba && cetrafs_pf_hold_range(mt, cetrafs_le64(ent[e].lba), cetrafs_le32(ent[e].count)))
            failed = true;
    return failed;
}

/*
 * Drain one ZG's queue: consume every entry it holds, then apply what the
 * swaps consumed.
 *
 * The rule that makes this safe against copies (L19): A RANGE IS APPLIED
 * ONLY IF NO COPY OF IT IS STILL QUEUED WHEN THIS DRAIN HAS FINISHED
 * CONSUMING. A free queued twice (a tolerated double free, an append
 * retried after it had in fact landed) was applied by one drain and its
 * other copy by a LATER one -- a copy that drain never reached, because
 * its region was busy or it sat past the empty run where the scan
 * stopped -- after the block had been handed to a new file: a live block
 * freed. Telling a stale copy from a genuine re-free needs the block's
 * history, which nothing records; so instead no drain ever leaves a copy
 * behind a range it applied:
 *
 *  1. On a quiet tick cost follows occupancy: appends fill from the
 *     front, so a scan from block 0 that meets CETRAFS_PF_DRAIN_EMPTY_RUN
 *     empty blocks first has nothing to do (PERFORMANCE.md invariant 5).
 *  2. Otherwise the WHOLE queue is read, in one batched forced-fresh
 *     read (cetrafs_bread_uncached_batch(): about one I/O, not one per
 *     block), so every copy present is seen -- including one past an
 *     empty run.
 *  3. Every region holding an entry is consumed, all of it
 *     (cetrafs_pf_drain_mutate()). A busy region is retried, bounded; one
 *     still busy keeps its entries, and their ranges are HELD.
 *  3b. Once consuming is over, the whole queue is read again and every
 *     range still in it is HELD too: a copy appended meanwhile into a
 *     region the first read found empty was never swapped for.
 *  4. Then the applies: a range already applied by this drain is a copy
 *     and is skipped; a range overlapping a held one is skipped too. Its
 *     blocks stay allocated -- bitmap-set, so nothing can be allocated
 *     there -- and the copy still queued completes the free when a later
 *     drain consumes it. That is the whole point: a held copy can only be
 *     applied to blocks that were never handed out again.
 *
 * Consume before apply, never the reverse: a crash (or a lost CAS)
 * between the two leaves blocks set and unreferenced, a leak the scrub
 * reclaims -- rule 8's safe direction. The reverse rested on the apply
 * being idempotent (it tests each bit before clearing it), which holds
 * within a drain and not across a reallocation: an applied entry whose
 * consume CAS kept losing (appenders rewriting its region) survived into
 * the next drain after the owner had handed the block to a live file,
 * and its re-apply freed that file's block (ns-fuzz on three nodes). A
 * consume that keeps losing therefore applies nothing from its region.
 * And one drain at a time (pf_drain_mutex), or two would split the queue
 * and each apply its half blind to the other's.
 *
 * A copy APPENDED after the re-read in 3b is applied by a later drain.
 * Its sources, enumerated (2026-11-13): an append retried after it had
 * landed is settled inside the CAS (caw.c re-reads an unknown outcome and
 * stops the mount when it cannot tell), so a late entry arrives only
 * (a) from a double free, which is a bug of its own and exactly as
 * harmful on the direct free path, or (b) from an undecided append
 * landing on the device after its node stopped, possibly after the
 * owner's scrub reclaimed its blocks as a leak and handed them out
 * again. (b) is closed by the entry's stamp (format 0x000A): the scrub
 * raises the group's free_gen before that reclaim, and the apply drops
 * an entry whose stamp is not the group's current one
 * (cetrafs_apply_pending_free(); tests/kernel/pf_late_copy_after_reclaim.sh).
 */
static int cetrafs_zg_drain_one(struct super_block *sb, u32 zg_id, bool may_wait, bool probed, bool whole)
{
    unsigned int region_sz = cetrafs_cas_region_size(sb);
    unsigned int regions = CETRAFS_BLOCK_SIZE / region_sz;
    unsigned int slots = region_sz / sizeof(cetrafs_pending_free_t);
    struct cetrafs_pf_drain_ctx *ctx = NULL;
    struct buffer_head **bhs = NULL;
    struct cetrafs_pf_ent *got = NULL;
    struct maple_tree done_mt, held_mt;
    bool any = false, hold_all = false, stop = false;
    unsigned int weaken = READ_ONCE(cetrafs_pf_drain_weaken);
    u32 qblocks, qb, ngot = 0, capgot = 0, applied = 0, empty_run = 0;
    u64 qstart;
    u32 e;
    int ret;

    ret = cetrafs_zg_queue_span(sb, zg_id, &qstart, &qblocks);
    if (ret)
        return ret;

    /* 1. Anything at all? Already asked when 'probed' (the batched probe
     * of cetrafs_zg_drain_pending_frees() found something). Not asked
     * when 'whole': the head being empty says nothing about the rest. */
    any = probed || whole;
    for (qb = 0; qb < qblocks && !probed; qb++) {
        struct buffer_head *bh = cetrafs_bread_uncached_retry(sb, qstart + qb);
        unsigned int r;

        atomic64_inc(&cetrafs_pf_drain_blocks);
        if (!bh)
            return -EIO;
        for (r = 0; r < regions && !any; r++)
            any = cetrafs_pf_region_used((const cetrafs_pending_free_t *) (bh->b_data + r * region_sz), slots);
        brelse(bh);
        if (any)
            break;
        if (++empty_run >= CETRAFS_PF_DRAIN_EMPTY_RUN)
            break;
    }
    if (!any)
        return 0;

    /* 2. The whole queue. */
    mt_init(&done_mt);
    mt_init(&held_mt);
    ctx = kmalloc(sizeof(*ctx), GFP_NOFS);
    /* Zeroed: the exit releases every slot, and a failed ctx allocation
     * reaches it before the batch read has filled any (audit 2026-11-15
     * BM-5). */
    bhs = kvcalloc(qblocks, sizeof(*bhs), GFP_NOFS);
    if (!ctx || !bhs) {
        ret = -ENOMEM;
        goto out;
    }
    ret = cetrafs_bread_uncached_batch(sb, qstart, qblocks, bhs);
    if (ret)
        goto out;
    atomic64_add(qblocks, &cetrafs_pf_drain_blocks);
    atomic64_inc(&cetrafs_pf_drain_sweeps);
    {
        unsigned int ms = cetrafs_test_take(cetrafs_pf_drain_consume_stall_ms);

        if (ms)
            msleep(ms); /* TEST ONLY: see the parameter */
    }

    /* 3. Consume. */
    empty_run = 0;
    for (qb = 0; qb < qblocks; qb++) {
        unsigned int r;

        if (weaken & 1) { /* TEST ONLY: the old scan's empty-run stop */
            bool used = false;

            for (r = 0; r < regions && !used; r++)
                used = cetrafs_pf_region_used((const cetrafs_pending_free_t *) (bhs[qb]->b_data + r * region_sz),
                                              slots);
            if (used)
                empty_run = 0;
            else if (++empty_run >= CETRAFS_PF_DRAIN_EMPTY_RUN)
                break;
        }

        for (r = 0; r < regions; r++) {
            const cetrafs_pending_free_t *ent = (const cetrafs_pending_free_t *) (bhs[qb]->b_data + r * region_sz);
            unsigned int idx = qb * regions + r, valid = 0, garbage = 0, try;

            for (e = 0; e < slots; e++) {
                if (!cetrafs_pf_slot_is_entry(e) || cetrafs_le64(ent[e].lba) == 0)
                    continue;
                if (!cetrafs_pf_entry_valid(&ent[e])) {
                    pr_err("pending free: ZG %u queue block %u entry %u is garbage (magic=0x%x count=%u) -- dropping\n",
                           zg_id, qb, r * slots + e, cetrafs_le32(ent[e].magic), cetrafs_le32(ent[e].count));
                    cetrafs_sb_corrupt(sb, 0);
                    garbage++;
                    continue; /* the swap clears it */
                }
                valid++;
            }
            /* Garbage alone is swapped for too: the swap clears it and
             * consumes nothing. Left to wait for a valid entry in the
             * same region, it was reported -- and counted as damage --
             * on every drain, for as long as none came (audit 2026-11-15
             * BM-12). */
            if (!valid && (!garbage || READ_ONCE(cetrafs_pf_garbage_waits)))
                continue;

            /* A region this drain will not consume -- it stopped on an
             * error, or cannot track what it consumes -- keeps all of its
             * entries, so every range in it is held. */
            if (!stop && cetrafs_pf_got_reserve(&got, &capgot, ngot + slots))
                stop = true;
            if (stop) {
                if (cetrafs_pf_hold_region(&held_mt, ent, slots))
                    hold_all = true;
                continue;
            }

            ctx->listed = NULL;
            if (weaken & 2) { /* TEST ONLY: consume only what the read listed */
                memcpy(ctx->listed_copy, ent, min_t(size_t, region_sz, sizeof(ctx->listed_copy)));
                ctx->listed = ctx->listed_copy;
            }
            for (try = 0;; try++) {
                if (cetrafs_pf_drain_busy_region && cetrafs_pf_drain_busy_region == idx + 1) {
                    ctx->n = 0; /* TEST ONLY: as if every swap lost */
                    ret = -EBUSY;
                } else {
                    ret = cetrafs_cas_region(sb, qstart + qb, r, cetrafs_pf_drain_mutate, ctx);
                }
                if (ret != -EBUSY || !may_wait || try >= CETRAFS_PF_BUSY_RETRIES)
                    break;
                atomic64_inc(&cetrafs_pf_drain_busy_waits);
                msleep(1u << try);
            }
            if (ret == -EBUSY) {
                /* Still losing to appenders: nothing consumed here. What
                 * the region holds -- as our read found it, and as the
                 * last attempt found it -- is held. */
                if (cetrafs_pf_hold_region(&held_mt, ent, slots))
                    hold_all = true;
                for (e = 0; e < ctx->n; e++)
                    if (cetrafs_pf_hold_range(&held_mt, ctx->seen[e].lba, ctx->seen[e].count))
                        hold_all = true;
                pr_debug("pending free: ZG %u queue block %u region %u busy -- its entries wait for the next pass\n",
                         zg_id, qb, r);
                ret = 0;
                continue;
            }
            if (ret) {
                /* Unknown whether the swap landed. Treated as not having
                 * happened for everything destructive (rule 21): nothing
                 * from it is applied, its entries -- if still there -- are
                 * held, and the rest of the queue is left alone. */
                if (cetrafs_pf_hold_region(&held_mt, ent, slots))
                    hold_all = true;
                stop = true;
                continue;
            }
            memcpy(&got[ngot], ctx->seen, ctx->n * sizeof(ctx->seen[0]));
            ngot += ctx->n;
        }
    }

    /* 3b. Read the whole queue again, now that consuming is over, and hold
     * every range still in it. A region the first read found empty was
     * never swapped, so a copy a peer appended there meanwhile -- and an
     * appender that loses a busy region moves on to the next one, so
     * under contention that is where appends go -- was neither consumed
     * nor held, and a later drain applied it after the block had been
     * handed out again (review F3). Only when something was consumed:
     * a drain with nothing to apply needs no hold. A failed read holds
     * everything (a leak, never a share). */
    if (ngot && !(weaken & 8)) {
        for (qb = 0; qb < qblocks; qb++) {
            brelse(bhs[qb]);
            bhs[qb] = NULL;
        }
        if (cetrafs_bread_uncached_batch(sb, qstart, qblocks, bhs)) {
            pr_warn_ratelimited("pending free: ZG %u could not re-read its queue after consuming -- holding "
                                "everything this drain consumed\n",
                                zg_id);
            hold_all = true;
        } else {
            atomic64_add(qblocks, &cetrafs_pf_drain_blocks);
            for (qb = 0; qb < qblocks && !hold_all; qb++) {
                const cetrafs_pending_free_t *ent = (const cetrafs_pending_free_t *) bhs[qb]->b_data;

                for (e = 0; e < regions * slots; e++)
                    if (cetrafs_pf_slot_is_entry(e) && ent[e].lba && cetrafs_pf_entry_valid(&ent[e]) &&
                        cetrafs_pf_hold_range(&held_mt, cetrafs_le64(ent[e].lba), cetrafs_le32(ent[e].count)))
                        hold_all = true;
            }
        }
    }

    /* 4. Apply. */
    for (e = 0; e < ngot; e++) {
        u64 first = got[e].lba, last = first + got[e].count - 1;
        unsigned long index = (unsigned long) first;
        unsigned int ms;
        int aret, mret;

        ctrace("PFDRAIN zg=%u lba=%llu count=%u\n", zg_id, (unsigned long long) first, got[e].count);
        /* One queue can hold thousands of entries, a bitmap swap each:
         * the mount-time drain renews between them, not only between
         * groups (BM-21). A no-op from the heartbeat; a fence it finds
         * is reported by the next group's beat, and the frees refuse on
         * their own meanwhile. */
        (void) cetrafs_sb_mount_beat(sb);
        if (applied && (ms = cetrafs_test_take(cetrafs_pf_apply_stall_ms)))
            msleep(ms); /* TEST ONLY, one-shot */
        if (last < first) {
            pr_warn_ratelimited("pending free: ZG %u lba=%llu count=%u wraps -- skipping it, left for the scrub\n",
                                zg_id, (unsigned long long) first, got[e].count);
            continue;
        }
        /* Another copy still queued: leave these blocks allocated. The
         * copy completes the free when a later drain consumes it -- and
         * since nothing can be allocated on them meanwhile, that copy
         * can only free what was never handed out again. */
        if (!(weaken & 4) && (hold_all || mt_find(&held_mt, &index, (unsigned long) last))) {
            atomic64_inc(&cetrafs_pf_drain_held);
            pr_info_ratelimited("pending free: ZG %u lba=%llu count=%u has a copy still queued -- left for the drain "
                                "that consumes it\n",
                                zg_id, (unsigned long long) first, got[e].count);
            continue;
        }
        /* A copy this drain already applied (consumed in this or another
         * region): applying it again would clear whatever was allocated
         * there in between (audit 2026-11-06 L19). Skipped WHOLE --
         * errs toward a leak, as does a failure to track the range. */
        mret = mtree_insert_range(&done_mt, (unsigned long) first, (unsigned long) last, xa_mk_value(1), GFP_NOFS);
        if (mret == -EEXIST) {
            pr_warn_ratelimited("pending free: ZG %u lba=%llu count=%u overlaps a free this drain already "
                                "applied (queued twice) -- skipping it\n",
                                zg_id, (unsigned long long) first, got[e].count);
            applied++; /* drained: consumed, its blocks already applied once */
            continue;
        }
        if (mret) {
            pr_warn_ratelimited("pending free: ZG %u could not track lba=%llu count=%u (%d) -- skipping it, "
                                "left for the scrub\n",
                                zg_id, (unsigned long long) first, got[e].count, mret);
            continue;
        }
        aret = cetrafs_apply_pending_free(sb, first, got[e].count, zg_id, got[e].stamp);
        if (aret > 0)
            continue; /* stale stamp: dropped, a leak for the scrub (cetrafs_apply_pending_free()) */
        if (!aret) {
            applied++;
            atomic64_inc(&cetrafs_pf_applied);
        } else
            /* Consumed, so not retried: the blocks stay set and
             * unreferenced, a leak the scrub reclaims. Said, not
             * dropped. */
            pr_warn_ratelimited("pending free: ZG %u could not apply lba=%llu count=%u (%d) -- left for the "
                                "scrub\n",
                                zg_id, (unsigned long long) first, got[e].count, aret);
    }

out:
    /* Anything this drain leaves queued -- a held copy, a busy region, a
     * stop -- is past whatever the next probe reads (BM-3): the next
     * heartbeat drain sweeps the whole queue. An error leaves the same. */
    cetrafs_sb_zg_pf_set_residue(sb, zg_id, ret || stop || hold_all || !mtree_empty(&held_mt));
    if (bhs) {
        for (qb = 0; qb < qblocks; qb++)
            brelse(bhs[qb]);
        kvfree(bhs);
    }
    kvfree(got);
    kfree(ctx);
    mtree_destroy(&done_mt);
    mtree_destroy(&held_mt);

    if (applied) {
        pr_debug("pending free: ZG %u drained %u entr%s\n", zg_id, applied, applied == 1 ? "y" : "ies");
        /* The applies above only marked the BG/ZG free counters dirty --
         * make them durable at this same boundary, so a peer's statfs
         * (and this ZG's own next release-surplus check) see the
         * reclaimed space. */
        cetrafs_flush_dirty_free_counts(sb);
    }

    return ret;
}

/* Drain the pending-free queue of every ZG this node currently owns --
 * called at mount (right after the claim pass), from heartbeat.c's tick,
 * and after an on-demand claim in cetrafs_alloc_pick_bg(). */
/*
 * Walk a ZG's pending-free queue read-only, handing every valid entry to
 * cb(). Nothing is applied and nothing is cleared -- this exists so the
 * background scrub can see frees a peer has QUEUED but that have not
 * been drained yet.
 *
 * Why the scrub needs it: a queued entry names a block whose extent its
 * owner has already dropped, so the block reads as bitmap-set and
 * referenced by nothing -- indistinguishable from a leak. If the scrub
 * frees it, the bit clears early, this node's allocator hands the block
 * to a new file, and the next drain then applies the queued free to a
 * block that is live again. Note the hazard exists ONLY because of the
 * scrub: nothing else can clear that bit before the drain does, so the
 * allocator could never have handed the block out early.
 *
 * Uncached, like the drain: these queues are written by peers.
 */
int cetrafs_zg_pending_free_for_each(struct super_block *sb, u32 zg_id, void (*cb)(void *, u64, u32), void *ctx)
{
    unsigned int region_sz = cetrafs_cas_region_size(sb);
    unsigned int regions = CETRAFS_BLOCK_SIZE / region_sz;
    unsigned int slots = region_sz / sizeof(cetrafs_pending_free_t);
    u64 qstart;
    u32 qblocks, qb;
    int ret;

    ret = cetrafs_zg_queue_span(sb, zg_id, &qstart, &qblocks);
    if (ret)
        return ret;

    for (qb = 0; qb < qblocks; qb++) {
        struct buffer_head *bh = cetrafs_bread_uncached_retry(sb, qstart + qb);
        unsigned int r;

        if (!bh)
            return -EIO;

        for (r = 0; r < regions; r++) {
            const cetrafs_pending_free_t *ent = (const cetrafs_pending_free_t *) (bh->b_data + r * region_sz);
            unsigned int e;

            for (e = 0; e < slots; e++) {
                if (!cetrafs_pf_slot_is_entry(e) || cetrafs_le64(ent[e].lba) == 0)
                    continue;
                /* Garbage is the drain's problem to report and clear; here
                 * it is simply not a block we can vouch for. */
                if (!cetrafs_pf_entry_valid(&ent[e]))
                    continue;
                cb(ctx, cetrafs_le64(ent[e].lba), cetrafs_le32(ent[e].count));
            }
        }
        brelse(bh);
        cond_resched();
    }

    return 0;
}

/* Pending-free DRAIN passes. Draining only on the heartbeat (15s) let a
 * burst of cross-ZG frees overflow the queue and stay overflowed; the
 * allocation path now drains on demand. A test watches this move. */
/* Minimum gap between on-demand drains. Tunable so a test can pin it:
 * at 0 every allocation drains (the assertion that the hook is on the
 * allocation path at all), and at a large value none does (the
 * negative control that proves the assertion can fail). */
static unsigned int cetrafs_pf_drain_min_ms = CETRAFS_PF_DRAIN_MIN_MS;
module_param_named(pf_drain_min_ms, cetrafs_pf_drain_min_ms, uint, 0644);
MODULE_PARM_DESC(pf_drain_min_ms, "minimum ms between on-demand pending-free drains (0 = every allocation)");

atomic64_t cetrafs_pf_drains = ATOMIC64_INIT(0);

/* TEST ONLY: probe each queue on its own, as before audit 2026-11-14
 * A5 -- the control of tests/kernel/pf_probe_batched.sh. */
static bool cetrafs_pf_probe_serial;
cetrafs_test_param(pf_probe_serial, cetrafs_pf_probe_serial, bool, 0644);
MODULE_PARM_DESC(pf_probe_serial, "TEST ONLY: the drain probes each owned queue with its own reads");

/*
 * Which owned Zone Groups' queues have anything in their first
 * CETRAFS_PF_DRAIN_EMPTY_RUN blocks -- the question cetrafs_zg_drain_one()
 * step 1 asks -- read forced-fresh as ONE batch over every owned queue.
 * The inline drain asked it with two serial reads per owned Zone Group,
 * twice a second, inside a write holding inode_lock and invalidate_lock
 * (audit 2026-11-14 A5). NULL when it could not batch: each drain then
 * asks for itself.
 */
static unsigned long *cetrafs_zg_probe_queues(struct super_block *sb, u32 zg_count)
{
    unsigned int region_sz = cetrafs_cas_region_size(sb);
    unsigned int regions = CETRAFS_BLOCK_SIZE / region_sz;
    unsigned int slots = region_sz / sizeof(cetrafs_pending_free_t);
    unsigned long *busy = NULL;
    struct buffer_head **bhs = NULL;
    sector_t *list = NULL;
    u32 *of = NULL, n = 0, z, i;

    if (READ_ONCE(cetrafs_pf_probe_serial))
        return NULL;
    busy = bitmap_zalloc(zg_count, GFP_NOFS);
    list = kmalloc_array(zg_count * CETRAFS_PF_DRAIN_EMPTY_RUN, sizeof(*list), GFP_NOFS);
    of = kmalloc_array(zg_count * CETRAFS_PF_DRAIN_EMPTY_RUN, sizeof(*of), GFP_NOFS);
    bhs = kmalloc_array(zg_count * CETRAFS_PF_DRAIN_EMPTY_RUN, sizeof(*bhs), GFP_NOFS);
    if (!busy || !list || !of || !bhs)
        goto fail;
    for (z = 0; z < zg_count; z++) {
        u64 qstart;
        u32 qblocks, qb;

        if (!cetrafs_sb_zg_owned_cached(sb, z) || cetrafs_zg_queue_span(sb, z, &qstart, &qblocks))
            continue;
        for (qb = 0; qb < qblocks && qb < CETRAFS_PF_DRAIN_EMPTY_RUN; qb++) {
            list[n] = qstart + qb;
            of[n++] = z;
        }
    }
    if (!n)
        goto out;
    if (cetrafs_bread_uncached_list(sb, list, n, bhs))
        goto fail;
    atomic64_add(n, &cetrafs_pf_drain_blocks);
    for (i = 0; i < n; i++) {
        unsigned int r;

        for (r = 0; r < regions && !test_bit(of[i], busy); r++)
            if (cetrafs_pf_region_used((const cetrafs_pending_free_t *) (bhs[i]->b_data + r * region_sz), slots))
                set_bit(of[i], busy);
        brelse(bhs[i]);
    }
out:
    kfree(list);
    kfree(of);
    kfree(bhs);
    return busy;
fail:
    bitmap_free(busy);
    busy = NULL;
    goto out;
}

/* TEST ONLY: drains read only each queue's head, as before BM-3 (the
 * control of tests/kernel/pf_residue_found.sh). */
static bool cetrafs_pf_head_only;
cetrafs_test_param(pf_head_only, cetrafs_pf_head_only, bool, 0644);
MODULE_PARM_DESC(pf_head_only, "TEST ONLY: pending-free drains never sweep a queue past its head");

/* One heartbeat drain in this many sweeps every owned queue whole: at
 * the 15 s beat, an entry nothing else brings a drain back for is
 * applied within five minutes. */
#define CETRAFS_PF_FULL_SWEEP_TICKS 20

atomic64_t cetrafs_pf_whole_sweeps = ATOMIC64_INIT(0);

static int __cetrafs_zg_drain_pending_frees(struct super_block *sb, bool may_wait, bool wait_lock);

int cetrafs_zg_drain_pending_frees(struct super_block *sb, bool may_wait)
{
    return __cetrafs_zg_drain_pending_frees(sb, may_wait, false);
}

/* TEST ONLY: an allocator out of space does not wait for a drain that is
 * running, as before audit 2026-11-22 N-31 -- the control of
 * tests/kernel/alloc_waits_running_drain.sh. */
static bool cetrafs_alloc_drain_nowait;
cetrafs_test_param(alloc_drain_nowait, cetrafs_alloc_drain_nowait, bool, 0644);
MODULE_PARM_DESC(alloc_drain_nowait, "TEST ONLY: an allocator out of space skips the drain when one is running");

/* TEST ONLY: hold a heartbeat drain this long once it has the mutex,
 * before any queue -- so an allocator meets it running. */
static unsigned int cetrafs_pf_drain_hold_ms;
cetrafs_test_param(pf_drain_hold_ms, cetrafs_pf_drain_hold_ms, uint, 0644);
MODULE_PARM_DESC(pf_drain_hold_ms, "TEST ONLY: a heartbeat drain holds its mutex this long before starting");

atomic64_t cetrafs_alloc_drain_waits = ATOMIC64_INIT(0);

/* A drain inside pf_drain_hold_ms right now (procfs; tests only use it). */
static atomic_t cetrafs_pf_drain_holding = ATOMIC_INIT(0);

int cetrafs_pf_drain_holding_now(void)
{
    return atomic_read(&cetrafs_pf_drain_holding);
}

/*
 * The allocator's drain once it is out of space: unlike the per-block
 * one, it WAITS for a drain already running (killable) and then drains
 * itself -- the running one may have started before the Zone Group just
 * claimed was ours, and "someone else is draining" is not "the frees
 * queued for us have been applied". The trylock returned 0 there and
 * the write failed ENOSPC with the space sitting in the queue (audit
 * 2026-11-22 N-31). Returns whether anything was applied, or -EINTR.
 */
int cetrafs_zg_drain_for_space(struct super_block *sb)
{
    /* Applied, not read: the queue probe counts every block it reads in
     * pf_drain_blocks, so that count moved on every call and each ENOSPC
     * rescanned both tables once more for nothing. */
    u64 before = (u64) atomic64_read(&cetrafs_pf_applied);
    int ret;

    if (READ_ONCE(cetrafs_alloc_drain_nowait))
        ret = __cetrafs_zg_drain_pending_frees(sb, false, false);
    else
        ret = __cetrafs_zg_drain_pending_frees(sb, false, true);
    if (ret == -EINTR)
        return ret;
    return (u64) atomic64_read(&cetrafs_pf_applied) != before;
}

static int __cetrafs_zg_drain_pending_frees(struct super_block *sb, bool may_wait, bool wait_lock)
{
    atomic64_inc(&cetrafs_pf_drains);
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    struct mutex *m = cetrafs_sb_pf_drain_mutex(sb);
    unsigned long *busy;
    u32 zg_count, z;
    bool full;
    int ret = 0;

    if (!raw_sb || !m)
        return -EINVAL;
    /* One drain at a time: two would split one batch between them, and
     * each would apply its half without seeing what the other applied
     * (the dedupe above is per drain). One already running does this
     * work; anything it leaves is the next tick's. */
    if (!mutex_trylock(m)) {
        if (!wait_lock)
            return 0;
        atomic64_inc(&cetrafs_alloc_drain_waits);
        if (mutex_lock_killable(m))
            return -EINTR;
    }
    if (may_wait && READ_ONCE(cetrafs_pf_drain_hold_ms)) {
        atomic_set(&cetrafs_pf_drain_holding, 1);
        msleep(READ_ONCE(cetrafs_pf_drain_hold_ms)); /* test-only; see the parameter */
        atomic_set(&cetrafs_pf_drain_holding, 0);
    }

    zg_count = le32_to_cpu(raw_sb->zone_group_count);
    busy = cetrafs_zg_probe_queues(sb, zg_count);
    /* The probe reads each queue's head, which holds everything only
     * while appends fill from the front -- and an entry a drain left
     * behind, or a peer's append landing after the sweep that emptied
     * the head, sits past it with nothing to bring a drain back: its
     * blocks stayed allocated for good (audit 2026-11-15 BM-3). So the
     * drains that may wait (the mount's, the heartbeat's) sweep every
     * owned queue whole on the first pass and then one pass in
     * CETRAFS_PF_FULL_SWEEP_TICKS, and a queue its last drain left
     * something in on every pass. The inline drain, inside a write,
     * never does. */
    full = may_wait && !READ_ONCE(cetrafs_pf_head_only) &&
           cetrafs_sb_pf_full_sweep_due(sb, CETRAFS_PF_FULL_SWEEP_TICKS);
    for (z = 0; z < zg_count; z++) {
        bool whole;
        int rc;

        if (!cetrafs_sb_zg_owned_cached(sb, z))
            continue;
        whole = full || (may_wait && !READ_ONCE(cetrafs_pf_head_only) && cetrafs_sb_zg_pf_residue(sb, z));
        if (whole)
            atomic64_inc(&cetrafs_pf_whole_sweeps);
        else if (busy && !test_bit(z, busy))
            continue; /* the batched probe found its queue head empty */
        rc = cetrafs_sb_mount_beat(sb); /* the mount-time drain (F1); a no-op from the heartbeat */
        if (rc) {
            ret = rc;
            break;
        }

        rc = cetrafs_zg_drain_one(sb, z, may_wait, busy != NULL && test_bit(z, busy), whole);
        if (rc && !ret)
            ret = rc;
    }
    bitmap_free(busy);

    mutex_unlock(m);
    return ret;
}

/*
 * 'count' contiguous blocks from ANY Block Group this node owns, a given
 * 'span' published atomically with the bits (cetrafs_alloc_data_run_resv()):
 * the defrag's destination. It claims nothing: out of the held groups, the
 * caller claims one (cetrafs_defrag_dst_grow(), cetrafs_alloc_claim_for_run()).
 * Defrag used never to claim -- "an optimization pass, not a capacity
 * need" -- and so failed ENOSPC after every random fill, which leaves the
 * held groups full of the very fragments to move (docs/internal/
 * BUG-CLASSES.md class 62).
 */
/*
 * An owned Block Group whose descriptor is damaged (-EUCLEAN: it failed
 * its checksum through every retry, and the mount counted it) is passed
 * over by the allocator, not the end of the allocation: one such group
 * failed every allocation of the node once its cursor group filled, with
 * every other owned group free (audit 2026-11-15 BM-6). fsck.cetra -r
 * rebuilds the descriptor; meanwhile its blocks are simply not used.
 * An I/O error still ends the allocation.
 */
atomic64_t cetrafs_alloc_damaged_skips = ATOMIC64_INIT(0);

/* TEST ONLY: a damaged owned descriptor ends the allocation, as before
 * BM-6 (tests/kernel/alloc_skips_damaged_bg.sh's control). */
static bool cetrafs_alloc_damaged_aborts;
cetrafs_test_param(alloc_damaged_aborts, cetrafs_alloc_damaged_aborts, bool, 0644);
MODULE_PARM_DESC(alloc_damaged_aborts, "TEST ONLY: a damaged owned Block Group descriptor ends the allocation");

static bool cetrafs_alloc_skip_damaged(int ret)
{
    if (ret != -EUCLEAN || READ_ONCE(cetrafs_alloc_damaged_aborts))
        return false;
    atomic64_inc(&cetrafs_alloc_damaged_skips);
    return true;
}

int cetrafs_alloc_pick_run_resv(struct super_block *sb, u64 count, u64 *out_lba, struct cetrafs_resv_span *span)
{
    u32 bgi;

    /* Flat over the Block Groups this node owns. The nested walk this
     * replaces visited the same set only while a Zone Group's members
     * were a contiguous range (docs/internal/BG-OWNERSHIP-DESIGN.md). */
    for (bgi = cetrafs_sb_next_owned_bg(sb, 0); bgi != U32_MAX; bgi = cetrafs_sb_next_owned_bg(sb, bgi + 1)) {
        int ret;

        ret = cetrafs_alloc_data_run_resv(sb, bgi, count, out_lba, span);
        if (ret == 0)
            return 0;
        if (ret != -ENOSPC && ret != -EAGAIN && !cetrafs_alloc_skip_damaged(ret)) /* -EAGAIN: released since we looked */
            return ret;
    }

    return -ENOSPC;
}

/* How often cetrafs_alloc_pick_bg() answered from the allocation cursor
 * vs had to run the full owned-BG scan. Exposed in procfs so a test (and
 * an operator chasing write throughput) can see that the per-block
 * allocation path is NOT scanning every owned BG descriptor. Module-wide
 * like cas_ops, so assert on a delta. */
atomic64_t cetrafs_bg_pick_cursor = ATOMIC64_INIT(0);
atomic64_t cetrafs_bg_pick_scan = ATOMIC64_INIT(0);

/* TEST ONLY: an allocation out of space does not look for a grow -- the
 * negative control for ctest grow-twice. */
/* TEST ONLY: an allocator out of space claims no further Zone Group,
 * only pool Block Groups (tests/kernel/zg_release_vs_pool_claim.sh: an
 * unowned full Zone Group would otherwise be claimed first and take the
 * pool group the suite is about). */
static bool cetrafs_alloc_claim_zg_off;
cetrafs_test_param(alloc_claim_zg_off, cetrafs_alloc_claim_zg_off, bool, 0644);

/* TEST ONLY: an allocator waits for a dead owner's group before trying
 * the pool, as before audit 2026-11-15 L-23 (tests/kernel/alloc_pool_before_adopt.sh). */
static bool cetrafs_alloc_adopt_first;
cetrafs_test_param(alloc_adopt_first, cetrafs_alloc_adopt_first, bool, 0644);
MODULE_PARM_DESC(alloc_adopt_first, "TEST ONLY: an allocator waits for a dead owner's Zone Group before the pool claim");

atomic64_t cetrafs_alloc_adopt_skips = ATOMIC64_INIT(0);

/* TEST ONLY: a workqueue allocator waits for an adoption too, as before
 * audit 2026-11-15 BM-40 (tests/kernel/alloc_pool_before_adopt.sh). */
static bool cetrafs_alloc_adopt_worker_waits;
cetrafs_test_param(alloc_adopt_worker_waits, cetrafs_alloc_adopt_worker_waits, bool, 0644);
MODULE_PARM_DESC(alloc_adopt_worker_waits, "TEST ONLY: a workqueue allocator waits for a Zone Group adoption");

/*
 * Wait for the heartbeat to take over a dead owner's Zone Group for this
 * allocation (cetrafs_sb_zg_adopt_wait()). 0: look again; nonzero: stop
 * (killed, or fenced). Not from a workqueue: an O_DIRECT completion
 * converts there, a kill cannot reach it, and the wait would hold that
 * write's completion -- and truncate and fsync behind it -- for minutes
 * with nothing able to end it (audit 2026-11-15 BM-40). It looks no
 * further, as when the wait finds nothing.
 */
static int cetrafs_alloc_adopt_wait(struct super_block *sb, u32 zg)
{
    if ((current->flags & (PF_WQ_WORKER | PF_KTHREAD)) && !READ_ONCE(cetrafs_alloc_adopt_worker_waits)) {
        atomic64_inc(&cetrafs_alloc_adopt_skips);
        return 0;
    }
    if (fatal_signal_pending(current))
        return -EINTR;
    if (cetrafs_sb_zg_adopt_wait(sb, zg))
        cetrafs_event("alloc: the heartbeat took over zone group %u for this allocation\n", zg);
    if (fatal_signal_pending(current))
        return -EINTR;
    if (cetrafs_sb_is_fenced(sb))
        return -EIO;
    return 0;
}
MODULE_PARM_DESC(alloc_claim_zg_off, "TEST ONLY: an allocator out of space claims pool Block Groups only, no Zone Group");

static bool cetrafs_alloc_enospc_refresh_off;
cetrafs_test_param(alloc_enospc_refresh_off, cetrafs_alloc_enospc_refresh_off, bool, 0644);
MODULE_PARM_DESC(alloc_enospc_refresh_off, "TEST ONLY: ENOSPC does not refresh the layout first");

/* TEST ONLY: ENOSPC looks again after the release wait whether or not a
 * release ran, as before -- the control of tests/kernel/enospc_one_pass.sh. */
static bool cetrafs_enospc_always_rescan;
cetrafs_test_param(enospc_always_rescan, cetrafs_enospc_always_rescan, bool, 0644);
MODULE_PARM_DESC(enospc_always_rescan, "TEST ONLY: ENOSPC rescans after the release wait even with no release");
atomic64_t cetrafs_enospc_rescans = ATOMIC64_INIT(0);
/* Rescans after the drain before ENOSPC found frees it applied. */
atomic64_t cetrafs_enospc_drain_rescans = ATOMIC64_INIT(0);
/*
 * Pick a Block Group to allocate a new data block from -- a BG with free
 * space, drawn only from a ZG this node owns. This is what actually
 * makes "a node only allocates from its own zones" true; every real
 * data-block allocation call site (file growth, a new directory's data
 * block, a lazily-allocated xattr block, ...) goes through this.
 *
 * Scans every owned ZG's member BGs and picks the one with the LEAST
 * free_data_blocks (but > 0) -- i.e. already the most used-up -- rather
 * than just the first with any free space. This "pack
 * tight, don't spread" choice is deliberate, not an arbitrary
 * tiebreak: it drives whichever BG is already fullest towards
 * completely full, leaving any other owned-but-emptier BG/ZG
 * untouched -- which is what makes cetrafs_zg_release_surplus() (below)
 * able to find a genuinely, completely empty ZG to give back at all.
 * Spreading new writes evenly across every owned ZG instead would mean
 * none of them ever goes back to fully empty after its first use. Same
 * I/O cost either way: cetrafs_bg_data_block_stats() already reads
 * every owned BG descriptor up to the first free match; this just
 * keeps going through the rest of them too (the normal, cached, fast
 * path per ioutil.c -- not a new real device round trip).
 *
 * this is now also the *only* place a node ever grows beyond
 * its current minimum ZG holding (see cetrafs_zg_claim_unowned()'s
 * comment above for the mount/heartbeat side of this same policy
 * change). If every BG in every ZG this node owns is full, that's not
 * yet -ENOSPC -- it's "running low," so this claims exactly one more
 * eligible ZG (cetrafs_zg_claim_one_more()) and retries the scan once
 * before actually giving up. This is the on-demand half the design always intended, paired
 * with the mount-time side's "claim just the minimum" fix -- a node
 * should ask for more exactly when it needs more, never speculatively.
 */
/*
 * A Block Group from the pool for an allocation that needs a RUN no
 * group this node holds has -- a sparse unit, a cut of the zeroed stock.
 * cetrafs_alloc_pick_bg() claims only when every held group is full by
 * COUNT, which a fragmented one never is: a fill left the held groups
 * with blocks free in pieces under a unit, 74% of the unit allocations
 * failed, and each of those first writes took the converting block path
 * instead -- 16,421 converts in 23 s, every one retiring the read path's
 * map, the writer CPU-bound in the leaf walk at 4.8k IOPS against 26k
 * (docs/PERFORMANCE.md). The same claim pick_bg makes, one per caller
 * round: 'seen' is cetrafs_alloc_pool_claims() read before the caller
 * looked, and a claim made on this mount since then answers -EAGAIN with
 * the group it took -- so threads failing together take one group, not
 * one each. A pool with none is remembered for a second, so
 * a full volume does not pay a table scan per write.
 */
/* TEST ONLY: every caller claims, as if no claim had landed since it
 * looked (tests/kernel/sparse_unit_pool.sh's parallel control). */
static bool cetrafs_pool_claim_nodedupe;
cetrafs_test_param(pool_claim_nodedupe, cetrafs_pool_claim_nodedupe, bool, 0644);
MODULE_PARM_DESC(pool_claim_nodedupe, "TEST ONLY: concurrent pool claims are not folded into one");
/* TEST ONLY: a claim holds the lock this long before it claims, so
 * writers failing together all reach it -- a claim takes microseconds
 * on a loop device, and the writers behind it usually found its group
 * held before they ever got here. */
static unsigned int cetrafs_pool_claim_delay_ms;
cetrafs_test_param(pool_claim_delay_ms, cetrafs_pool_claim_delay_ms, uint, 0644);
MODULE_PARM_DESC(pool_claim_delay_ms, "TEST ONLY: milliseconds a pool claim waits under its lock before claiming");
atomic64_t cetrafs_alloc_run_claims = ATOMIC64_INIT(0);

/* Lockless: a first write reads it per unit, and the lock is held across
 * a claim's device round trip. A stale read only sends the caller into
 * the lock, which then sees the count moved and hands it that group. */
int cetrafs_alloc_pool_claims(struct super_block *sb)
{
    return READ_ONCE(cetrafs_sb_pool_claim(sb)->count);
}

int cetrafs_alloc_claim_pool_bg(struct super_block *sb, int seen, u32 *out_bg_id)
{
    struct cetrafs_pool_claim *pc = cetrafs_sb_pool_claim(sb);
    u32 mine, got = 0;
    int ret;

    if (time_before(jiffies, READ_ONCE(pc->empty_until)))
        return -ENOSPC;
    mutex_lock(&pc->lock);
    /* Somebody claimed since 'seen': that group, which is recorded with
     * the count under this lock -- a group published only after its
     * claimer's own allocation left a caller here with the one before,
     * and a unit four writers at once should have had went in as a
     * single block. */
    if (!READ_ONCE(cetrafs_pool_claim_nodedupe) && pc->count != seen) {
        *out_bg_id = pc->last_bg;
        mutex_unlock(&pc->lock);
        return -EAGAIN;
    }
    if (READ_ONCE(cetrafs_pool_claim_delay_ms))
        msleep(READ_ONCE(cetrafs_pool_claim_delay_ms)); /* test-only; see the parameter */
    ret = cetrafs_sb_release_read_lock(sb);
    if (ret) {
        mutex_unlock(&pc->lock);
        return ret;
    }
    ret = cetrafs_sb_first_owned_zg(sb, &mine) ? -ENOSPC : cetrafs_bg_claim_free(sb, mine, &got);
    cetrafs_sb_release_read_unlock(sb);
    if (!ret) {
        /* Claimed to be filled: the hand-back grace, as pick_bg's. */
        cetrafs_sb_zg_touch(sb, mine);
        pc->last_bg = got;
        WRITE_ONCE(pc->count, pc->count + 1);
        atomic64_inc(&cetrafs_alloc_run_claims);
        *out_bg_id = got;
    } else if (ret == -ENOSPC) {
        WRITE_ONCE(pc->empty_until, jiffies + HZ);
    }
    mutex_unlock(&pc->lock);
    return ret;
}

/*
 * One more Zone Group for an allocation that needs a RUN no held group
 * has (cetrafs_alloc_claim_for_run(), cetrafs_sparse_unit_pool()).
 * cetrafs_alloc_claim_pool_bg() takes an unowned Block Group into a Zone
 * Group already held, which a volume of one Block Group per Zone Group
 * -- the usual shape -- never has; and pick_bg grows the node only once
 * every held group is full by COUNT, which a fragmented one is not. The
 * same claim pick_bg makes then (cetrafs_zg_claim_one_more()), folded
 * like the pool claim: 'seen' as there, and a claim landed since answers
 * -EAGAIN -- the caller looks at what it holds again, so threads failing
 * together take one group. An unowned group only (no steal), and
 * may_wait false: a group whose owner's journal still needs replaying is
 * passed over, not waited for. What it can still wait on is a claim of
 * ours already recounting its group (cetrafs_zg_claim_one_more(),
 * bounded by that one recount), and the claim mutex -- under pc->lock,
 * as the pool claim holds it across its CAS. 0: a group more is ours (or
 * another thread's claim finished while this one waited for it); the
 * caller rescans. "None" is remembered for a second (zg_empty_until).
 */
int cetrafs_alloc_claim_zg_for_run(struct super_block *sb, int seen)
{
    struct cetrafs_pool_claim *pc = cetrafs_sb_pool_claim(sb);
    bool did_claim = false;
    s64 defer = -1;
    u32 my_node_id;
    int ret;

    if (READ_ONCE(cetrafs_alloc_claim_zg_off))
        return -ENOSPC;
    /* None a moment ago: not a Zone Group table scan per first write on a
     * volume with nothing left to claim. */
    if (time_before(jiffies, READ_ONCE(pc->zg_empty_until)))
        return -ENOSPC;
    ret = cetrafs_sb_get_node_id(sb, &my_node_id);
    if (ret)
        return ret;
    mutex_lock(&pc->lock);
    if (pc->count != seen) {
        mutex_unlock(&pc->lock);
        return -EAGAIN;
    }
    ret = cetrafs_zg_claim_one_more(sb, cetrafs_sb_raw(sb), my_node_id, /*may_steal=*/false, /*may_wait=*/false,
                                    &did_claim, &defer);
    if (!ret && did_claim) {
        WRITE_ONCE(pc->count, pc->count + 1); /* last_bg stays: no Block Group of its own to name */
        atomic64_inc(&cetrafs_alloc_run_claims);
    } else if (!ret) {
        WRITE_ONCE(pc->zg_empty_until, jiffies + HZ);
    }
    mutex_unlock(&pc->lock);
    if (ret)
        return ret;
    if (!did_claim)
        return -ENOSPC;
    cetrafs_event("alloc: no run long enough in owned zone group(s), claimed one more\n");
    /* As pick_bg: frees queued against the group's previous owner may be
     * exactly the run this caller wants. */
    return cetrafs_zg_drain_for_space(sb) == -EINTR ? -EINTR : 0;
}

/*
 * A group more for an allocation that needs a RUN no held group has --
 * a defrag destination (defrag.c), a placed window's stretch (place.c):
 * an unowned Block Group into a Zone Group held
 * (cetrafs_alloc_claim_pool_bg()), else one more Zone Group
 * (cetrafs_alloc_claim_zg_for_run()). 'seen': cetrafs_alloc_pool_claims()
 * read BEFORE the caller's failed scan. 0: something more is ours (a
 * claim of this call's, or another thread's since 'seen') -- the caller
 * scans again; -ENOSPC: nothing to claim; -EINTR.
 */
int cetrafs_alloc_claim_for_run(struct super_block *sb, int seen)
{
    u32 b;
    int ret = cetrafs_alloc_claim_pool_bg(sb, seen, &b);

    if (!ret || ret == -EAGAIN)
        return 0;
    if (ret == -EINTR)
        return ret;
    ret = cetrafs_alloc_claim_zg_for_run(sb, seen);
    if (!ret || ret == -EAGAIN)
        return 0;
    return ret == -EINTR ? ret : -ENOSPC;
}

/* TEST ONLY: the allocator fills a group's crumbs before looking
 * elsewhere, as before (the control of tests/kernel/alloc_skip_crumbs.sh). */
bool cetrafs_alloc_crumbs_first;
cetrafs_test_param(alloc_crumbs_first, cetrafs_alloc_crumbs_first, bool, 0644);
MODULE_PARM_DESC(alloc_crumbs_first, "TEST ONLY: allocate from a group's leftover short free runs before claiming another");
/* Read by procfs info: picks that found only crumbs left anywhere. */
atomic64_t cetrafs_alloc_crumb_picks = ATOMIC64_INIT(0);

int cetrafs_alloc_pick_bg(struct super_block *sb, u32 *out_bg_id)
{
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    u32 my_node_id, zg_count;
    bool tried_claim_more = false, tried_claim_bg = false, waited_release = false, waited_adopt = false;
    s64 adopt_pending = -1; /* a dead owner's group, waited for only after the pool claim */
    bool refreshed_layout = false, waited_drain = false, drained_prezero = false;
    /* Crumbs (cetrafs_sb_bg_crumbs_only()) only once the cheap places
     * have no run: owned groups, a claimed Zone Group, a claimed free
     * group. NOT after the adopt wait or the prezero give-back: see the
     * crumbs step below for why those come later. */
    bool crumbs_ok = READ_ONCE(cetrafs_alloc_crumbs_first) || cetrafs_sb_crumbs_recent(sb), crumbs_seen = false;
    int release_seq = cetrafs_sb_release_seq(sb); /* one plain read; see waited_release */
    int ret;

    if (!raw_sb)
        return -EINVAL;

    ret = cetrafs_sb_get_node_id(sb, &my_node_id);
    if (ret)
        return ret;

    zg_count = le32_to_cpu(raw_sb->zone_group_count);

    /*
     * Drain our own pending-free queues on the way through, at most
     * every CETRAFS_PF_DRAIN_MIN_MS.
     *
     * A peer freeing blocks that live in OUR Zone Group cannot touch
     * our bitmap; it queues them and we apply them. That drain ran only
     * at mount and on the heartbeat tick -- every 15 seconds -- while a
     * bulk delete or a preallocation give-back produces thousands of
     * frees in one second. The queue overflowed immediately and then
     * STAYED overflowed, so every subsequent free was dropped and
     * leaked, each costing a full queue-full retry: measured on the
     * deployment cluster at ~6.5 ms per extent, hundreds in a row,
     * "pending free LEAK: ZG 0 queue full, DROPPING" filling the log
     * while the owner sat one second from its next tick.
     *
     * Here is the right place for it: a node that is allocating is
     * active, and an active node is exactly the one whose peers are
     * filling its queue. The rate limit keeps it off the per-block
     * path's budget -- twice a second, not once per allocation.
     */
    {
        unsigned long now = jiffies;
        unsigned long last = cetrafs_sb_pf_drain_last(sb);

        if (!last || !cetrafs_pf_drain_min_ms ||
            time_after(now, last + msecs_to_jiffies(cetrafs_pf_drain_min_ms))) {
            cetrafs_sb_set_pf_drain_last(sb, now);
            (void) cetrafs_zg_drain_pending_frees(sb, false); /* a write is waiting */
        }
    }

    /*
     * The cursor first: the BG this node is already filling. pick_bg is
     * called ONCE PER 4 KiB BLOCK a write allocates, and the scan below
     * reads every owned BG's descriptor -- each a CRC32C over a full
     * 4096-byte block -- so at a few tens of owned BGs it costs a core's
     * worth of CRC per second of streaming write, growing as a filling
     * node claims more ZGs. This turns the steady state into one
     * descriptor read instead of N.
     *
     * It does not weaken the scan's best-fit rule, it realises it:
     * best-fit exists to keep filling a partly-used BG rather than
     * spread across many, and staying put does exactly that while also
     * keeping cetrafs_alloc_data_block_near()'s contiguity hint landing
     * (a sequential write stays one extent instead of fragmenting into
     * an extent-tree leaf update, and a journalled write, per block).
     *
     * Advisory and unlocked -- a stale cursor can only name a BG the
     * scan would not have chosen. Ownership is re-checked here and again
     * in cetrafs_alloc_check_owned(); a BG that has filled up reports
     * free == 0 and falls through to the scan, which then re-seats it.
     */
    /* PERF(2): the cursor keeps this O(1); without it every 4 KiB block
     * rescans every owned BG descriptor. docs/PERFORMANCE.md */
    {
        u32 cursor = cetrafs_sb_alloc_cursor(sb);
        u64 total, free;

        if (cetrafs_sb_bg_is_ours(sb, cursor) && !cetrafs_bg_data_block_stats(sb, cursor, &total, &free) &&
            free > 0 && (crumbs_ok || !cetrafs_sb_bg_crumbs_only(sb, cursor, free))) {
            atomic64_inc(&cetrafs_bg_pick_cursor);
            *out_bg_id = cursor;
            return 0;
        }
    }

retry_scan:
    /*
     * this used to call cetrafs_read_zg() -- always a
     * forced-uncached, real device round trip by design -- for *every*
     * ZG on *every* call, i.e. once per new block a write needs. On the
     * loop-device test harness an uncached read is nearly free, so this
     * went unnoticed there; on real iSCSI hardware it meant every block
     * of a write paying for zone_group_count real network round trips,
     * reported directly as the whole filesystem being "extremely slow".
     * cetrafs_sb_zg_owned_cached() -- populated at the moment the claim
     * path confirms ownership -- costs zero disk I/O. It is not proof
     * that ownership cannot have moved: a peer that judged this node
     * stale can take a ZG under it, and the lease is what bounds the
     * damage (fs.c, owned_zgs: this node fences no later than its next
     * tick). */
    {
        u32 best_bg = 0;
        u64 best_free = 0;
        bool have_best = false;

        /* PERF(1): one flat walk of the owned-Block-Group bitmap, all in
         * memory, no Zone Group record read and no device I/O -- this
         * runs per allocated block. docs/PERFORMANCE.md
         *
         * It replaces a nested walk over owned Zone Groups and each
         * one's contiguous range, which visited exactly the same Block
         * Groups and did exactly the same per-Block-Group work. The
         * outer loop is gone rather than added to: where that version
         * paid zone_group_count iterations plus a bitmap test each even
         * when it owned nothing, this skips unowned Block Groups a word
         * at a time. */
        {
            u32 bg;

            for (bg = cetrafs_sb_next_owned_bg(sb, 0); bg != U32_MAX; bg = cetrafs_sb_next_owned_bg(sb, bg + 1)) {
                u64 total, free;

                ret = cetrafs_bg_data_block_stats(sb, bg, &total, &free);
                if (ret && cetrafs_alloc_skip_damaged(ret))
                    continue; /* damaged: passed over, the others still serve (BM-6) */
                if (ret)
                    return ret;

                if (free > 0 && !crumbs_ok && cetrafs_sb_bg_crumbs_only(sb, bg, free)) {
                    crumbs_seen = true;
                    continue;
                }
                if (free > 0 && (!have_best || free < best_free)) {
                    best_bg = bg;
                    best_free = free;
                    have_best = true;
                }
            }
        }

        if (have_best) {
            *out_bg_id = best_bg;
            /* Re-seat the cursor, so the next block skips this scan. */
            cetrafs_sb_set_alloc_cursor(sb, best_bg);
            atomic64_inc(&cetrafs_bg_pick_scan);
            return 0;
        }
    }

    if (!tried_claim_more && !READ_ONCE(cetrafs_alloc_claim_zg_off)) {
        bool did_claim = false;
        s64 defer = -1;

        tried_claim_more = true;

        /* A dead owner's group is the heartbeat's to take, not ours from
         * inside the caller's locks; wait for its attempt once, then look
         * again (cetrafs_zg_claim_one_more()). */
        ret = cetrafs_zg_claim_one_more(sb, raw_sb, my_node_id, !cetrafs_sb_has_heartbeat(sb), /*may_wait=*/true,
                                        &did_claim, &defer);
        if (ret)
            return ret;
        if (defer >= 0 && !waited_adopt) {
            /*
             * Not yet: the pool claim below takes a free Block Group in
             * one CAS, with no fence and no replay, and this wait is up
             * to 3 x stale + 60 s with the caller's inode_lock and
             * invalidate_lock held (audit 2026-11-15 L-23). Waited for
             * only if the pool has nothing.
             */
            adopt_pending = defer;
            if (READ_ONCE(cetrafs_alloc_adopt_first)) {
                waited_adopt = true;
                ret = cetrafs_alloc_adopt_wait(sb, (u32) defer);
                if (ret)
                    return ret;
                goto retry_scan;
            }
        }

        if (did_claim) {
            cetrafs_event("alloc: ran out of space in owned zone group(s), claimed one more\n");
            /* The just-claimed ZG may carry pending frees queued against
             * its previous owner (or while unowned) -- apply them now,
             * since they may be exactly the free space this allocation
             * is here looking for. */
            if (cetrafs_zg_drain_for_space(sb) == -EINTR) /* a write is waiting */
                return -EINTR;
        }
        /* Rescan even without a claim of our own: another thread's may
         * have finished while this one waited for the claim mutex. Once
         * per allocation (tried_claim_more). */
        goto retry_scan;
    }

    /*
     * Nothing left to claim at Zone Group granularity -- but there may
     * be Block Groups that belong to NOBODY, left unowned by a grow or
     * handed back by a node that was not using them. Claim one into a
     * Zone Group we already own
     * (docs/internal/BG-OWNERSHIP-DESIGN.md).
     *
     * Only reached once every owned Block Group is full, so the scan
     * inside is paid per exhaustion rather than per block.
     */
    if (!tried_claim_bg) {
        u32 mine;

        tried_claim_bg = true;

        /*
         * Under release_rwsem, read: a Zone Group this node is giving
         * back is still in owned_zgs until its CAS lands, so without it
         * the pick below could name one mid-release and the claimed
         * group -- allocatable at once -- left with it, its new bits
         * only in this node's memory, for the next owner to allocate
         * again (audit 2026-11-14 A-2). Every release holds the lock for
         * write from its drain to its uncache.
         */
        if (cetrafs_sb_release_read_lock(sb))
            return -EINTR;
        if (cetrafs_sb_first_owned_zg(sb, &mine) == 0) {
            u32 got = 0;

            ret = cetrafs_bg_claim_free(sb, mine, &got);
            cetrafs_sb_release_read_unlock(sb);
            if (ret == 0) {
                /* Claimed to be filled: the hand-back grace. Here, not in
                 * the claim itself, which FITRIM's pool pass also uses. */
                cetrafs_sb_zg_touch(sb, mine);
                cetrafs_event("alloc: out of space in owned Block Groups, claimed free BG %u into ZG %u\n", got, mine);
                goto retry_scan;
            }
            if (ret != -ENOSPC)
                return ret;
        } else {
            cetrafs_sb_release_read_unlock(sb);
        }
    }

    /* No run in an owned group or anything the two claims gave: the
     * crumbs, now. Space with runs may still sit behind the steps below,
     * and they are passed over on purpose, for a node that has free
     * blocks: the dead owner's group is waited for up to its owner's
     * staleness (minutes) under the caller's locks, and the prezero stock
     * is zeroed units kept so that sparse first writes need no WRITE
     * ZEROES -- giving it back to place one extent better spends both.
     * They stay what they are for: a node with no free block at all. */
    if (crumbs_seen && !crumbs_ok) {
        crumbs_ok = true;
        cetrafs_sb_note_crumbs(sb);
        atomic64_inc(&cetrafs_alloc_crumb_picks);
        goto retry_scan;
    }

    /* The pool had nothing: now the dead owner's group (above). */
    if (adopt_pending >= 0 && !waited_adopt) {
        waited_adopt = true;
        ret = cetrafs_alloc_adopt_wait(sb, (u32) adopt_pending);
        if (ret)
            return ret;
        goto retry_scan;
    }

    /* Every owned group is full: the stock of zeroed units goes back to
     * the allocator first -- an ENOSPC is never answered with space held
     * ahead of need (prezero.c). It waits out a refill in flight. Once,
     * on its own flag: the steps below run as before after it. */
    if (!drained_prezero) {
        drained_prezero = true;
        if (cetrafs_prezero_pressure(sb)) {
            atomic64_inc(&cetrafs_enospc_rescans);
            tried_claim_more = false;
            tried_claim_bg = false;
            goto retry_scan;
        }
    }

    /* A surplus release may have had the space this needs drained out
     * of reach while it decided (cetrafs_zg_release_surplus()). That is
     * not an answer: wait for it once and look again, claims included,
     * since what it gave back may be claimable now. */
    if (!waited_release) {
        waited_release = true;
        /* Every owned group is full: inline discard stops claiming
         * free runs for a while, so its holds are not what we lack. */
        cetrafs_inline_discard_pressure(sb);
        cetrafs_sb_release_wait(sb);
        /* Look again only if a release ended since this allocation
         * began: with none, the second pass re-read every Zone Group
         * record and Block Group descriptor for an answer it already had
         * (audit 2026-11-14 A4). Every release that overlapped the scans
         * above has ended by now -- this wait saw to it. */
        if (cetrafs_sb_release_ended_since(sb, release_seq) || READ_ONCE(cetrafs_enospc_always_rescan)) {
            atomic64_inc(&cetrafs_enospc_rescans);
            tried_claim_more = false;
            tried_claim_bg = false;
            goto retry_scan;
        }
    }

    /* A peer may have grown the volume since this node's last
     * heartbeat: the Block Groups it added sit in the pool, claimable,
     * and only this node's layout does not have them yet. That is not
     * an answer either (class 43): a writer streaming a VM image hit
     * ENOSPC 124 MiB after a grow it could not see (ctest grow-twice).
     * One read of block 0, on this path only -- never per block. */
    if (!refreshed_layout && !READ_ONCE(cetrafs_alloc_enospc_refresh_off)) {
        refreshed_layout = true;
        /* Not "== 1": a heartbeat that applied the grow under us leaves
         * this call 0, and the new groups are ours to scan all the same. */
        if (cetrafs_sb_layout_refresh(sb) >= 0) {
            tried_claim_more = false;
            tried_claim_bg = false;
            goto retry_scan;
        }
    }

    /* Frees queued for the groups we own, applied before the answer is
     * ENOSPC -- waiting for a drain already running rather than taking
     * "one is running" for "nothing is queued" (cetrafs_zg_drain_for_space()). */
    if (!waited_drain) {
        waited_drain = true;
        ret = cetrafs_zg_drain_for_space(sb);
        if (ret < 0)
            return ret;
        if (ret > 0) {
            atomic64_inc(&cetrafs_enospc_drain_rescans);
            goto retry_scan;
        }
    }

    /* Either this node owns no ZGs and none were claimable just now, or
     * every BG it owns (including anything just claimed above) is full,
     * and there was nothing left to claim. Either way, it genuinely
     * cannot allocate -- not a bug, just out of (its own, now-exhausted)
     * space. */
    return -ENOSPC;
}
