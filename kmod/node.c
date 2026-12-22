// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * node.c -- Node Registry row management.
 *
 * At mount, a node finds its own row in the global Node Registry by its
 * stable machine UUID (uuid.c) -- a re-attach across reboots -- or claims
 * a free row on a first-ever mount (or after a deliberately wiped node).
 * Either way the row is left CETRAFS_NODE_STATE_REGISTERED with a fresh
 * heartbeat, and the caller (fs.c) stashes the claimed row index in
 * cetrafs_sb_info for later phases (ZG claiming stamps it into
 * cetrafs_zone_group_t.owner_node_id).
 *
 * The free-row claim is one atomic compare-and-swap of the row: the
 * mutator runs only on a FREE row, and the swap lands only if the sector
 * is still byte-for-byte what the mutator was shown. A lost race is
 * detected by the CAS itself (MISCOMPARE, re-read, the next free row is
 * tried), so two nodes cannot share one row. There is no separate
 * write-then-read-back. After the claim, cetrafs_node_twin_row() scans
 * the other rows for this machine's UUID, so a clone that claimed a row
 * at the same moment is refused rather than silently sharing identity.
 *
 * Also implements the node-liveness half: periodic
 * self-renewal (cetrafs_node_renew_heartbeat(), driven by heartbeat.c's
 * delayed_work) and the staleness test everything else's reclaim logic
 * is built on (cetrafs_node_is_stale()).
 */
#define pr_fmt(fmt) "cetrafs: " fmt

#include <linux/blkdev.h>
#include <linux/buffer_head.h>
#include <linux/crc32c.h>
#include <linux/random.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/minmax.h>
#include <linux/string.h>
#include <linux/timekeeping.h>
#include <linux/utsname.h>
#include <linux/uuid.h>

#include "kmod.h"

/* checksum is plain-native, same convention as the inode/BG checksums:
 * CRC32C over the whole record with the checksum field zeroed. */
static u32 cetrafs_node_crc(const cetrafs_node_entry_t *ne)
{
    cetrafs_node_entry_t tmp = *ne;

    tmp.checksum = cetrafs_cpu_to_le64(0);
    return ~crc32c(~0U, &tmp, sizeof(tmp));
}

/* Does the row verify? The whole 64-bit field: every writer stores the
 * 32-bit CRC zero-extended, so a row whose high half is not zero was not
 * written by one -- comparing only the low half let it pass (audit N-200). */
static bool cetrafs_node_crc_ok(const cetrafs_node_entry_t *ne)
{
    return cetrafs_le64(ne->checksum) == (u64) cetrafs_node_crc(ne);
}

/* The row's CRC over a CAS image of its block (caw.c's G-6 stamp). */
u32 cetrafs_node_image_crc(const void *img)
{
    return cetrafs_node_crc((const cetrafs_node_entry_t *) img);
}

/*
 * Read node registry row #idx (one whole block per row as of v0x0007).
 *
 * Like fsck's validation pass, a FREE row's checksum is never stamped by
 * mkfs (the whole table starts zero-filled) -- only REGISTERED rows are
 * checksum-verified.
 */
static int __cetrafs_read_node_entry(struct super_block *sb, u32 idx, cetrafs_node_entry_t *out, bool first_cached);

/* TEST ONLY: a row reading FREE is free whatever else it holds, as
 * before BM-36 -- the negative control of
 * tests/kernel/node_row_free_bitflip.sh. */
static bool cetrafs_node_free_any;
cetrafs_test_param(node_free_any, cetrafs_node_free_any, bool, 0644);

static int cetrafs_read_node_entry(struct super_block *sb, u32 idx, cetrafs_node_entry_t *out)
{
    return __cetrafs_read_node_entry(sb, idx, out, false);
}

/*
 * The whole Node Registry, forced-fresh, as one batch -- for the
 * heartbeat's per-tick sweep, which read every row with its own round
 * trip and then each registered row again to judge it (audit
 * P13, C10). Rows are then taken with cetrafs_node_get_entry_prefetched().
 */
bool cetrafs_node_prefetch_rows(struct super_block *sb)
{
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    struct buffer_head **bhs;
    u32 n, i;
    bool ok;

    if (!raw_sb)
        return false;
    n = le32_to_cpu(raw_sb->node_table_count);
    bhs = kcalloc(n, sizeof(*bhs), GFP_NOFS);
    if (!bhs)
        return false;
    ok = cetrafs_bread_uncached_batch(sb, le64_to_cpu(raw_sb->node_table_start), n, bhs) == 0;
    if (ok)
        for (i = 0; i < n; i++)
            brelse(bhs[i]);
    kfree(bhs);
    return ok;
}

/* A row as cetrafs_node_prefetch_rows() fetched it; a tear is re-read fresh. */
int cetrafs_node_get_entry_prefetched(struct super_block *sb, u32 idx, cetrafs_node_entry_t *out)
{
    return __cetrafs_read_node_entry(sb, idx, out, true);
}

/* cetrafs_read_stable()'s judge for a node row: copied to 'ctx'. */
static int cetrafs_sr_node_row(struct buffer_head *bh, void *ctx)
{
    cetrafs_node_entry_t *out = ctx;

    memcpy(out, bh->b_data, sizeof(*out));
    if (!cetrafs_record_tear_injected("node row") &&
        ((cetrafs_le32(out->state) == CETRAFS_NODE_STATE_FREE &&
          (cetrafs_node_entry_blank(out) || READ_ONCE(cetrafs_node_free_any))) ||
         cetrafs_node_crc_ok(out)))
        return 0;
    return CETRAFS_SR_TORN;
}

static int __cetrafs_read_node_entry(struct super_block *sb, u32 idx, cetrafs_node_entry_t *out, bool first_cached)
{
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    int ret;

    if (!raw_sb)
        return -EINVAL;
    if (idx >= le32_to_cpu(raw_sb->node_table_count))
        return -EINVAL;

    /* One row per block: rows sharing a block let one row's write
     * revert a block-mate's concurrent update. Uncached: this row may
     * have been written by any peer at any moment (a renewal, a fence
     * bump, a reclaim, a declaration).
     *
     * Checksum-mismatch retries: every writer of a row swaps its sector
     * (cetrafs_cas_record(): the renewal, the fence bump, a re-attach),
     * and readers (staleness checks, procfs's cluster dump, this very
     * function) are deliberately lockless. On a device without atomic
     * compare-and-write the swap is a read and a plain write, which a
     * reader can observe torn; the writer always syncs, so a torn
     * observation converges on re-read and only a persistent mismatch
     * is real corruption (cetrafs_read_stable(), the loop every such
     * reader shares).
     *
     * Retrying read: a NULL is usually not an I/O error but a
     * concurrent forced-fresh read of the same block clearing uptodate
     * under us. Bailing out turned that into a hard -EIO -- and this
     * function is on the namespace-lock path (cetrafs_node_is_stale() of
     * a foreign holder), so it failed a plain create() on whichever node
     * LOST the lock race, which is exactly the asymmetry seen on real
     * two-node hardware. A tear is a peer's in-flight write, which takes
     * milliseconds (E2). */
    ret = cetrafs_read_stable(sb, le64_to_cpu(raw_sb->node_table_start) + idx, CETRAFS_RECORD_READ_RETRIES,
                              CETRAFS_SR_CACHED_FRESH, !first_cached, cetrafs_sr_node_row, out, NULL, NULL);
    if (ret != -EAGAIN)
        return ret;

    pr_err("node row %u failed its checksum repeatedly -- corrupted, not just a torn concurrent read\n", idx);
    cetrafs_sb_corrupt(sb, 0);
    return -EUCLEAN;
}

/* There is no blind row writer any more, and that is the point: a Node
 * Registry row is only ever changed by one compare-and-swap of its own
 * sector (cetrafs_cas_record). The last blind full-row write was
 * mark-offline's, and it could revert a peer's fence_epoch bump -- see
 * cetrafs_node_depart_mutate(). */

/*
 * Read-only passthrough for procfs.c's "cluster" dump -- every other file in this codebase that needs a specific row
 * already lives in this file, so this is the one place that needed a
 * public door into the private, static cetrafs_read_node_entry() above.
 */
int cetrafs_node_get_entry(struct super_block *sb, u32 idx, cetrafs_node_entry_t *out)
{
    return cetrafs_read_node_entry(sb, idx, out);
}

/* LBA of the block holding Node Registry row #idx (one row per block
 * since v0x0007). Exposed for caw.c's CAS self-test, which needs a block
 * this node exclusively owns to exercise the primitive against. */
u64 cetrafs_node_row_lba(struct super_block *sb, u32 idx)
{
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);

    if (!raw_sb || idx >= le32_to_cpu(raw_sb->node_table_count))
        return 0;
    return le64_to_cpu(raw_sb->node_table_start) + idx;
}

/* Stamp 'ne' and write it back as the CAS image: checksum, copy, and
 * zero-fill the rest of the region, so every row writer produces the
 * byte-identical image -- which is what lets any one writer's output
 * serve as another's compare image. */
static void cetrafs_node_image_commit(void *image, unsigned int len, cetrafs_node_entry_t *ne)
{
    ne->checksum = cetrafs_cpu_to_le64(cetrafs_node_crc(ne));
    memcpy(image, ne, sizeof(*ne));
    if (len > sizeof(*ne))
        memset((u8 *) image + sizeof(*ne), 0, len - sizeof(*ne));
}

/* Context + mutator for the CAS-based free-row claim below. */
/*
 * What this mount advertises in its row's caps: LIVE_GROW for any node on
 * this code, and NO_CAW when it runs the no-CAW single-mounter fallback --
 * which is what lets a CAW node joining later refuse instead of forming a
 * cluster whose two halves exclude nothing from each other
 * (cetrafs_node_nocaw_peer_exists()).
 */
static u32 cetrafs_node_my_caps(struct super_block *sb)
{
    return CETRAFS_NODE_CAP_LIVE_GROW | (cetrafs_sb_mount_has_caw(sb) ? 0 : CETRAFS_NODE_CAP_NO_CAW);
}

struct cetrafs_node_claim_ctx {
    const u8 *uuid;
    /* The mutator runs inside the compare-and-swap and has no super_block
     * to ask, so this mount's advertised beat rate is passed in. */
    unsigned int hb_interval;
    unsigned int stale_secs;
    /* The cluster file-lock mode to advertise in our row (already resolved
     * by fill_super: adopted from the lead, or our own if we ARE the lead). */
    u32 file_lock_mode;
    u32 caps; /* CETRAFS_NODE_CAP_* this mount advertises */
    u32 incarnation; /* this mount's (cetrafs_node_new_incarnation()) */
    /* Registration's last resort, with no FREE row left: a row whose machine
     * departed CLEANLY may be taken over. Set only then (audit O11). */
    bool recycle;
};

/*
 * A new incarnation for a row (cetrafs_node_entry_t.incarnation): random,
 * nonzero, and never the value the row held before -- a claim stamped by
 * the previous mount must never read as this one's.
 */
static u32 cetrafs_node_new_incarnation(u32 prev)
{
    u32 v;

    do {
        v = get_random_u32();
    } while (!v || v == prev);
    return v;
}

/* TEST ONLY: the node row mutators restamp a row that fails its checksum
 * (the negative control of tests/kernel/cas_refuses_bad_image_mutators.sh). */
static bool cetrafs_node_cas_skip_crc;
cetrafs_test_param(node_cas_skip_crc, cetrafs_node_cas_skip_crc, bool, 0644);
MODULE_PARM_DESC(node_cas_skip_crc, "TEST ONLY: the node row mutators do not refuse a row failing its checksum");

/*
 * Every mutator below except the claim (which takes only a FREE row and
 * rewrites all of it) and the unclaim (which zeroes it) keeps fields from
 * the image and stamps a fresh checksum over them. Over a row that fails
 * its own, that blesses a tear or damage as a valid row -- a revoked
 * lease's fence_epoch, say, rewritten as whatever the bad bytes say.
 * Checked after each mutator's state test, so a FREE row (never stamped)
 * still answers "nothing to do".
 */
static bool cetrafs_node_image_ok(const cetrafs_node_entry_t *ne)
{
    if (cetrafs_node_crc_ok(ne) || READ_ONCE(cetrafs_node_cas_skip_crc))
        return true;
    pr_warn_ratelimited("node registry: a row on the device fails its checksum -- refusing to stamp a fresh one\n");
    return false;
}

static int cetrafs_node_claim_mutate(void *image, unsigned int len, void *priv)
{
    struct cetrafs_node_claim_ctx *ctx = priv;
    cetrafs_node_entry_t ne;

    memcpy(&ne, image, sizeof(ne));

    /* A row reading FREE that is not blank is a damaged live row, not a
     * free one (BM-36): never claimed. */
    if (cetrafs_le32(ne.state) == CETRAFS_NODE_STATE_FREE && !cetrafs_node_entry_blank(&ne) &&
        !READ_ONCE(cetrafs_node_free_any) && !cetrafs_node_crc_ok(&ne))
        return -EEXIST;
    /* Only FREE rows are claimable. mkfs leaves the whole table
     * zero-filled and never stamps a FREE row's checksum, so a blank
     * row is free without one -- exactly as
     * cetrafs_read_node_entry() documents. The one exception is a row
     * whose machine left CLEANLY (departure == CLEAN): its claims were
     * released and its journal parked, and with no FREE row the volume
     * would otherwise refuse every new machine for good (audit O11). */
    if (cetrafs_le32(ne.state) != CETRAFS_NODE_STATE_FREE &&
        !(ctx->recycle && cetrafs_le32(ne.state) == CETRAFS_NODE_STATE_REGISTERED &&
          cetrafs_le32(ne.departure) == CETRAFS_NODE_DEPART_CLEAN))
        return -EEXIST;

    memset(&ne, 0, sizeof(ne));
    memcpy(ne.node_uuid, ctx->uuid, CETRAFS_NODE_UUID_LEN);
    ne.state = cetrafs_cpu_to_le32(CETRAFS_NODE_STATE_REGISTERED);
    ne.hb_seq = cetrafs_cpu_to_le64(1);
    ne.last_seen = cetrafs_cpu_to_le64(ktime_get_real_seconds());
    ne.departure = cetrafs_cpu_to_le32(CETRAFS_NODE_DEPART_NONE);
    ne.incarnation = cetrafs_cpu_to_le32(ctx->incarnation);
    /* Advertise our tick rate so peers can floor their staleness window
     * at several of OUR beats, rather than at whatever they happen to be
     * configured with. */
    ne.hb_interval_secs = cetrafs_cpu_to_le32(ctx->hb_interval);
    ne.stale_secs = cetrafs_cpu_to_le32(ctx->stale_secs);
    ne.file_lock_mode = cetrafs_cpu_to_le32(ctx->file_lock_mode);
    /* Advertise what this build understands. A constant for the running
     * module -- any node on this code is live-grow-safe; a node without
     * it leaves 0 here and a grow excludes it. */
    ne.caps = cetrafs_cpu_to_le32(ctx->caps);
    strscpy(ne.label, init_utsname()->nodename, sizeof(ne.label));

    cetrafs_node_image_commit(image, len, &ne);
    return 0;
}

/*
 * Context + mutator for the CAS-based re-attach (registration pass 1): a
 * row already carries our UUID from a previous incarnation of this node,
 * and we take it back -- preserving everything that happened to it while
 * we were away, fence_epoch above all.
 *
 * A CAS, not a blind write of a row read moments earlier: a blind write
 * races the one legitimate foreign writer of our row -- a peer's
 * fence_epoch bump, which is a CAS -- and a bump landing between our read
 * and our write is silently REVERTED, with the local lease then
 * baselined from the same stale read. The peer goes on replaying our
 * journal and stealing our ZGs believing us fenced, while we come up
 * live, unfenced, and writing: its blind redo of our old block images
 * racing our new writes. The CAS makes the bump un-losable:
 * it either lands before us (the retry re-reads and PRESERVES it, and we
 * baseline it as a pre-join bump) or after us (our next heartbeat check
 * sees the epoch move and self-fences).
 */
struct cetrafs_node_reattach_ctx {
    const u8 *uuid;
    unsigned int hb_interval;
    unsigned int stale_secs;
    u32 file_lock_mode;
    u32 caps;          /* CETRAFS_NODE_CAP_* this mount advertises */
    struct cetrafs_row_mark expect; /* the row as it was judged ours: beat, machine, session */
    bool twin;         /* out: the row beat since -- another machine took it */
    u64 fence_epoch;   /* out: the epoch in the image the swap committed */
    u64 hb_seq;        /* out: for the caller's log line */
    u32 incarnation;   /* the one this re-attach writes, drawn before the swap */
    /* A TAKEOVER: the row is another machine's, recorded DEAD, and this
     * one moves in as that row's next incarnation (no FREE or cleanly
     * left row was there to claim). */
    bool takeover;
};

static int cetrafs_node_reattach_mutate(void *image, unsigned int len, void *priv)
{
    struct cetrafs_node_reattach_ctx *ctx = priv;
    cetrafs_node_entry_t ne;

    memcpy(&ne, image, sizeof(ne));

    /* The row must still be OURS at the moment the swap lands: one freed
     * or re-claimed by someone else between the scan that found it and
     * this CAS is not re-attachable, and the caller moves on. A takeover
     * instead needs it still recorded DEAD (the mark below then proves
     * it is the very incarnation that was judged). */
    if (cetrafs_le32(ne.state) != CETRAFS_NODE_STATE_REGISTERED ||
        (ctx->takeover ? cetrafs_le32(ne.departure) != CETRAFS_NODE_DEPART_DEAD
                       : memcmp(ne.node_uuid, ctx->uuid, CETRAFS_NODE_UUID_LEN) != 0))
        return -EEXIST;
    if (!cetrafs_node_image_ok(&ne))
        return -EUCLEAN;

    /* And it must not have beaten since it was judged ours. Only the
     * row's owner moves hb_seq (a peer's fence bump touches fence_epoch),
     * and our previous incarnation is gone -- so a beat in between is a
     * machine with our identity re-attaching or renewing first. Two
     * clones of a cleanly unmounted VM both skip the watch (departure CLEAN)
     * and would otherwise both land here, on one row. */
    if (!cetrafs_row_mark_same(&ctx->expect, &ne)) {
        ctx->twin = true;
        return -EEXIST;
    }

    if (ctx->takeover) {
        /* This machine's identity from now on. The departed machine, if
         * it ever runs again, finds a row that is not its own: its
         * renewal refuses (cetrafs_node_renew_mutate()) and it fences. */
        memcpy(ne.node_uuid, ctx->uuid, CETRAFS_NODE_UUID_LEN);
        memset(ne.label, 0, sizeof(ne.label));
        strscpy(ne.label, init_utsname()->nodename, sizeof(ne.label));
    }
    ne.hb_seq = cetrafs_cpu_to_le64(cetrafs_le64(ne.hb_seq) + 1);
    ne.last_seen = cetrafs_cpu_to_le64(ktime_get_real_seconds());
    ne.departure = cetrafs_cpu_to_le32(CETRAFS_NODE_DEPART_NONE); /* mounted again */
    /* A new mount is a new incarnation: claims the previous one left
     * carry the old value, and a reclaim may take them while this one's
     * own claims stay out of its reach (F10). Drawn once by the caller,
     * from the incarnation the row was judged with -- the mark above
     * proves it is still the row's -- so every attempt of this swap
     * writes the same value, the one the caller records. */
    ne.incarnation = cetrafs_cpu_to_le32(ctx->incarnation);
    ne.hb_interval_secs = cetrafs_cpu_to_le32(ctx->hb_interval);
    ne.stale_secs = cetrafs_cpu_to_le32(ctx->stale_secs);
    /* Re-stamp the cluster file-lock mode: a returning node conforms to
     * whatever the cluster is now, not whatever it ran last time. */
    ne.file_lock_mode = cetrafs_cpu_to_le32(ctx->file_lock_mode);
    /* And re-advertise this build's capabilities: an upgraded module
     * re-attaching to its old row must publish what it now supports. */
    ne.caps = cetrafs_cpu_to_le32(ctx->caps);
    /* No frees of ours are in flight: the incarnation that set the flag
     * is gone, and so is anything it was going to free. frees_seq keeps
     * counting, so a scrub that saw the old value still sees a change. */
    ne.frees_inflight = cetrafs_cpu_to_le32(0);

    /* fence_epoch (and everything else) rides through untouched, and the
     * value reported back to the caller is the one in the image this swap
     * actually commits -- never an earlier read's. */
    ctx->fence_epoch = cetrafs_le64(ne.fence_epoch);
    ctx->hb_seq = cetrafs_le64(ne.hb_seq);

    cetrafs_node_image_commit(image, len, &ne);
    return 0;
}

/* --- the fence lease --------------------------------
 *
 * The signal "a peer has declared me dead". Any node that reclaims something from a stale peer bumps that
 * peer's fence_epoch; the peer notices on its next heartbeat tick and
 * fences itself. See cetrafs_node_entry_t.fence_epoch.
 */
/* One row of a bounded watch (the no-CAW mount gate, the repair-claim
 * watch): whether it is being watched, and as what. */
struct cetrafs_row_watch {
    bool watched;
    struct cetrafs_row_mark mark;
};

struct cetrafs_node_fence_ctx {
    u64 seen_epoch;     /* out: the epoch after the bump */
    bool mark_departed; /* also stamp the clean-departure sentinel */
    /* The reclaim paths: the verdict must still hold for THIS
     * incarnation of the row (cetrafs_node_fence_peer()). */
    bool check_verdict;
    bool have_mark;                 /* the watch sampled the row: mark is what it judged */
    struct cetrafs_row_mark mark;
    bool reattached;                /* out: refused, the row's owner came back */
    struct cetrafs_row_mark landed; /* out: the row as the fence committed it */
    u32 fencer;                     /* the row doing the fencing, or CETRAFS_NODE_ID_NONE */
    u32 reason;                     /* CETRAFS_FENCE_*, stamped into the victim's row */
    char victim_label[CETRAFS_NODE_LABEL_LEN]; /* out: the victim's label as read by the fence */
    /* A declaration (controls dead=): only this incarnation of the row,
     * and only while it has recorded no departure. 0 = not one. */
    u32 declare_incarnation;
    bool declared_moved; /* out: the row is another incarnation, or already departed */
};

/* TEST ONLY: the fence bumps the epoch and nothing else -- the row keeps
 * no trace of who fenced it (fence_trace.sh's negative control). */
static bool cetrafs_fence_trace_off;
cetrafs_test_param(fence_trace_off, cetrafs_fence_trace_off, bool, 0644);
MODULE_PARM_DESC(fence_trace_off, "TEST ONLY: a fence stamps no fenced_by, reason or time into the victim's row");

static const char *cetrafs_fence_reason_name(u32 r)
{
    switch (r) {
    case CETRAFS_FENCE_NONE:
        return "none";
    case CETRAFS_FENCE_RECLAIM:
        return "reclaim";
    case CETRAFS_FENCE_NOCAW_MOUNT:
        return "mount watch (no atomic CAW)";
    case CETRAFS_FENCE_DECLARED:
        return "declared dead (controls)";
    default:
        return "unknown";
    }
}

/* Row idx's label, read fresh, for a log line: "row N (label L)", or
 * "none" for no row. The label is informational; it is the operator's
 * host name, not an identity (the row index is). */
static void cetrafs_node_who(struct super_block *sb, u32 idx, char *out, size_t sz)
{
    cetrafs_node_entry_t ne;

    if (idx == CETRAFS_NODE_ID_NONE) {
        snprintf(out, sz, "none (a fencer with no row of its own: a mount gate, or an offline repair's claim)");
        return;
    }
    if (cetrafs_node_get_entry(sb, idx, &ne)) {
        snprintf(out, sz, "%u (label unreadable)", idx);
        return;
    }
    /* Escaped like procfs: a label is whatever the registering node (or
     * a damaged row) wrote, and printed raw it could forge log lines. */
    snprintf(out, sz, "%u (label %*pE)", idx, (int) strnlen(ne.label, sizeof(ne.label)), ne.label);
}

/* The fencer's log. The first sentence is the one suites grep for; the
 * rest names both rows and both labels (audit O8). */
static void cetrafs_node_log_fence(struct super_block *sb, u32 victim, const char *victim_label, u32 fencer,
                                   u32 reason, u64 epoch, const char *what)
{
    char who[96];

    cetrafs_node_who(sb, fencer, who, sizeof(who));
    pr_info("fence: revoked stale node %u's lease (epoch %llu) while reclaiming %s -- victim row %u (label %*pE), "
            "fenced by row %s, reason %s\n",
            victim, (unsigned long long) epoch, what, victim, (int) strnlen(victim_label, CETRAFS_NODE_LABEL_LEN),
            victim_label, who,
            cetrafs_fence_reason_name(reason));
}

/* The victim's log, from its own row: who revoked this node's lease, and
 * why. Read fresh; the fencer's label is read from the fencer's row. */
void cetrafs_node_log_fencer(struct super_block *sb, u32 my_node_id)
{
    cetrafs_node_entry_t ne;
    char who[96];

    if (cetrafs_node_get_entry(sb, my_node_id, &ne)) {
        pr_err("this node's lease was revoked, and its own row cannot be read to say by whom\n");
        return;
    }
    if (cetrafs_le32(ne.fence_reason) == CETRAFS_FENCE_NONE) {
        pr_err("this node's lease was revoked, but its row records no fence (fence_epoch %llu)\n",
               (unsigned long long) cetrafs_le64(ne.fence_epoch));
        return;
    }
    cetrafs_node_who(sb, cetrafs_le32(ne.fenced_by), who, sizeof(who));
    pr_err("this node's lease was revoked: fenced by row %s, reason %s, at %llu -- stopping writes\n", who,
           cetrafs_fence_reason_name(cetrafs_le32(ne.fence_reason)),
           (unsigned long long) cetrafs_le64(ne.fenced_at));
}

static int cetrafs_node_fence_mutate(void *image, unsigned int len, void *priv)
{
    struct cetrafs_node_fence_ctx *ctx = priv;
    cetrafs_node_entry_t ne;

    /* The CAS calls this again after a compare that lost: every out
     * field is this pass's, or an earlier pass's bump survived a retry
     * that found nothing to fence, and the caller logged and parked a
     * fence that was never written. */
    ctx->seen_epoch = 0;
    ctx->reattached = false;
    ctx->declared_moved = false;
    memset(&ctx->landed, 0, sizeof(ctx->landed));
    memset(ctx->victim_label, 0, sizeof(ctx->victim_label));

    memcpy(&ne, image, sizeof(ne));

    /* Only a REGISTERED row carries a lease worth revoking. A row that
     * has already gone FREE has no owner left to fence -- if it is
     * blank: a live row with its state bit flipped reads FREE too, and
     * "nothing to fence" then let the caller take a live node's claims
     * (BM-36). */
    if (cetrafs_le32(ne.state) == CETRAFS_NODE_STATE_FREE && !cetrafs_node_entry_blank(&ne) &&
        !READ_ONCE(cetrafs_node_free_any) && !cetrafs_node_crc_ok(&ne)) {
        pr_err_ratelimited("fence: the row reads FREE but is not blank and fails its checksum -- damaged, not "
                           "free; refusing\n");
        return -EUCLEAN;
    }
    if (cetrafs_le32(ne.state) != CETRAFS_NODE_STATE_REGISTERED) {
        ctx->declared_moved = ctx->declare_incarnation != 0;
        return 1; /* nothing to do -- not an error */
    }
    if (!cetrafs_node_image_ok(&ne))
        return -EUCLEAN;

    /* A declaration names the machine the agent power-fenced by the
     * incarnation it read: a row re-attached since is a node booted
     * again, and alive. */
    if (ctx->declare_incarnation && (cetrafs_le32(ne.incarnation) != ctx->declare_incarnation ||
                                     cetrafs_le32(ne.departure) != CETRAFS_NODE_DEPART_NONE)) {
        ctx->declared_moved = true;
        return 1; /* write nothing */
    }

    /*
     * Is the verdict still about this row's CURRENT incarnation? A
     * stale verdict rests on one of two things: a recorded departure
     * (departure != NONE), or the watch seeing hb_seq stand still. A node
     * that remounted between the verdict and here re-attached to the
     * same row -- same id -- set departure back to NONE and moved
     * hb_seq on.
     * Fencing it then revoked a LIVE node's lease, and the caller went
     * on to take what the new incarnation holds. The row is the
     * judge: departed still means departed (the watch is not updated
     * for a departed row, so its mark says nothing then); otherwise the
     * row must still be the one judged -- the same beat by the same
     * machine in the same mount session (cetrafs_row_mark): a row
     * registered afresh restarts hb_seq and can reach the judged value
     * again.
     */
    if (ctx->check_verdict && cetrafs_le32(ne.departure) == CETRAFS_NODE_DEPART_NONE &&
        (!ctx->have_mark || !cetrafs_row_mark_same(&ctx->mark, &ne))) {
        ctx->reattached = true;
        return 1; /* write nothing */
    }

    ne.fence_epoch = cetrafs_cpu_to_le64(cetrafs_le64(ne.fence_epoch) + 1);
    ctx->seen_epoch = cetrafs_le64(ne.fence_epoch);
    cetrafs_row_mark_of(&ctx->landed, &ne); /* the fence moves neither hb_seq nor the incarnation */
    /* Who fenced it, why and when, in the same write (audit O8): the victim
     * reads its own row to say so, and the row keeps it after the fencer's
     * log has scrolled away. */
    if (!READ_ONCE(cetrafs_fence_trace_off)) {
        ne.fenced_by = cetrafs_cpu_to_le32(ctx->fencer);
        ne.fence_reason = cetrafs_cpu_to_le32(ctx->reason);
        ne.fenced_at = cetrafs_cpu_to_le64((u64) ktime_get_real_seconds());
    }
    memcpy(ctx->victim_label, ne.label, sizeof(ctx->victim_label));
    /* Record the verdict as well as revoking the lease: departure = DEAD
     * means the next observer costs one block read instead of another
     * full watch window (the mount gate, and a reclaim: G-25). DEAD,
     * never CLEAN: the node did not leave, its claims are still on the
     * device, and when it comes back it must re-attach as after a crash
     * and sweep them (L3). (The row stays REGISTERED so the owner can
     * still re-attach by UUID on its next mount -- freeing it would cost
     * that node its own identity, which is the bug
     * cetrafs_node_mark_offline() was written around.)
     *
     * Only over NONE. A node that departed CLEAN said all of that itself
     * and left nothing to sweep; DEAD over it made its next mount watch a
     * stale window and the row stop being recyclable as a clean one,
     * because a Zone Group it still owned was taken (N-57). */
    if (ctx->mark_departed && cetrafs_le32(ne.departure) == CETRAFS_NODE_DEPART_NONE)
        ne.departure = cetrafs_cpu_to_le32(CETRAFS_NODE_DEPART_DEAD);

    cetrafs_node_image_commit(image, len, &ne);
    return 0;
}

/*
 * Leave: record our own departure as CLEAN,
 * and touch nothing else.
 *
 * As a CAS, not a read-modify-write. The blind write this replaces
 * carried a comment claiming "a concurrent fence_epoch bump is carried
 * through rather than reverted" -- which is exactly backwards: the
 * whole row goes back from a copy read before the bump, so the bump is
 * what gets reverted. A peer that fenced us while we were unmounting
 * had its revocation quietly undone, and this node's next incarnation
 * re-attached by UUID and cached an epoch that no longer reflected
 * reality.
 *
 * CLAUDE.md rule 7: a comment asserting a safety property is a claim,
 * not a premise. This one named its own hazard and got the direction
 * wrong.
 */
struct cetrafs_node_depart_ctx {
    u8 my_uuid[CETRAFS_NODE_UUID_LEN];
    u32 my_incarnation;
    u64 expect_epoch; /* the lease epoch this node last renewed under */
    bool fenced;      /* out: a peer moved the lease; nothing was written */
};

static int cetrafs_node_depart_mutate(void *image, unsigned int len, void *priv)
{
    struct cetrafs_node_depart_ctx *ctx = priv;
    cetrafs_node_entry_t ne;

    memcpy(&ne, image, sizeof(ne));

    if (cetrafs_le32(ne.state) != CETRAFS_NODE_STATE_REGISTERED)
        return 1; /* already gone: nothing to do, and not an error */
    /* Another holder of the row -- a node with our UUID that took it
     * over while this one stalled: its row, not ours to mark departed
     * (audit N2). */
    if (memcmp(ne.node_uuid, ctx->my_uuid, CETRAFS_NODE_UUID_LEN) != 0 ||
        cetrafs_le32(ne.incarnation) != ctx->my_incarnation)
        return 1;
    /* A peer fenced us after our last renewal. The heartbeat may not have
     * noticed yet (it looks once a tick), so the in-core flag cannot be
     * trusted here: the row is the judge. A fenced node has no clean
     * departure to announce -- its claims are not released, and the row
     * must go stale and be reclaimed as a crashed node's (audit C8).
     * Before the departure check: a reclaiming peer's fence stamps DEAD
     * in the same write, and returning on "already recorded" first took
     * that verdict for our own departure (audit N-140,
     * node_offline_fence.sh). */
    if (cetrafs_le64(ne.fence_epoch) != ctx->expect_epoch) {
        ctx->fenced = true;
        return 1;
    }
    if (cetrafs_le32(ne.departure) != CETRAFS_NODE_DEPART_NONE)
        return 1; /* already recorded, by us: nothing to do */
    if (!cetrafs_node_image_ok(&ne))
        return -EUCLEAN;

    ne.departure = cetrafs_cpu_to_le32(CETRAFS_NODE_DEPART_CLEAN);
    cetrafs_node_image_commit(image, len, &ne);
    return 0;
}

/*
 * TEST ONLY: make revoking a peer's lease fail, as a device error on its
 * registry row would. Nothing a single-node test can arrange makes that
 * CAS fail on its own.
 */
/* TEST ONLY: one-shot stall between a reclaim's stale verdict and its
 * fence, the window a node remounting inside it re-attaches in
 * (tests/kernel/fence_vs_reattach.sh). 0 = off. */
static unsigned int cetrafs_fence_stall_ms;
cetrafs_test_param(fence_stall_ms, cetrafs_fence_stall_ms, uint, 0644);
MODULE_PARM_DESC(fence_stall_ms, "TEST ONLY: one-shot stall before a reclaim's fence (0 = off)");

static bool cetrafs_fence_peer_fail;
cetrafs_test_param(fence_peer_fail, cetrafs_fence_peer_fail, bool, 0644);
MODULE_PARM_DESC(fence_peer_fail, "TEST ONLY: revoking a stale peer's lease fails");

/*
 * Revoke a stale peer's lease, because we are about to take something
 * that was his. Call this at the moment of reclaim, not merely on
 * noticing staleness -- a staleness CHECK is not a reclaim, and fencing
 * a node nobody has actually taken anything from would be wrong.
 *
 * NOT best-effort. It used to be: the error was logged and swallowed and
 * the caller went on to replay the peer's journal or take its lock or
 * Zone Group -- the one moment the revocation exists for. A peer that is
 * slow rather than dead then never learns it was declared dead, keeps
 * writing, and the replay blind-writes its recorded images over blocks
 * it is still working. Staleness alone is a guess; the lease is what
 * makes it safe to act on. So a caller that is about to take something
 * must stop when this fails, and try again later.
 *
 * 0 also when there is no lease left to revoke (the row is no longer
 * REGISTERED: nobody holds it to keep writing under).
 */
/* 'judged': the row the caller itself watched stand still, when it has
 * one (the no-CAW mount gate); NULL takes the peer watch's. */
static int cetrafs_node_fence_peer_full(struct super_block *sb, u32 node_id, const char *what, u32 reason,
                                        bool mark_departed, bool check_verdict,
                                        const struct cetrafs_row_mark *judged, u32 declare_incarnation)
{
    struct cetrafs_node_fence_ctx ctx = {.mark_departed = mark_departed, .check_verdict = check_verdict,
                                         .fencer = CETRAFS_NODE_ID_NONE, .reason = reason,
                                         .declare_incarnation = declare_incarnation};
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    int ret;

    if (!raw_sb)
        return -EINVAL;
    /* A mount gate fences before this node has a row: it is then no fencer
     * row at all, and the victim's row says so (CETRAFS_NODE_ID_NONE). */
    if (cetrafs_sb_node_registered(sb))
        (void) cetrafs_sb_get_node_id(sb, &ctx.fencer);
    /* An id past the registry was never handed out (cetrafs_node_is_stale()
     * already calls it stale): there is no lease to revoke, and nothing
     * that could still be using what it names. Refusing here made every
     * caller read "not revoked" and keep the claim for good -- a lock, a
     * presence bit, a ZG nothing could ever take back. */
    if (node_id >= le32_to_cpu(raw_sb->node_table_count)) {
        pr_warn_ratelimited("fence: a claim names node %u, outside the registry (%u rows) -- nothing to revoke, "
                            "reclaiming %s\n",
                            node_id, le32_to_cpu(raw_sb->node_table_count), what);
        return 0;
    }

    if (check_verdict && judged) {
        ctx.have_mark = true;
        ctx.mark = *judged;
    } else if (check_verdict) {
        ctx.have_mark = cetrafs_sb_peer_judged_mark(sb, node_id, &ctx.mark);
    }
    ret = cetrafs_cas_record(sb, cetrafs_node_row_lba(sb, node_id), cetrafs_node_fence_mutate, &ctx);
    if (ret == 0 && ctx.declared_moved)
        return -ESTALE; /* not the incarnation declared, or already departed */
    if (ret == 0 && ctx.reattached) {
        pr_info("fence: node %u came back since it was judged stale -- not revoking, not reclaiming %s\n", node_id,
                what);
        return -EBUSY; /* held by a live node after all */
    }
    if (ret < 0) {
        pr_err_ratelimited("fence: could not revoke stale node %u's lease (%d) -- not reclaiming %s\n", node_id, ret,
                           what);
        return ret;
    }
    if (ctx.seen_epoch) {
        cetrafs_node_log_fence(sb, node_id, ctx.victim_label, ctx.fencer, ctx.reason, ctx.seen_epoch, what);
        cetrafs_sb_peer_note_fenced(sb, node_id, &ctx.landed);
        /* And close its journal session, so a DIRTY flip or an entry it
         * had queued past the fence is from before a park (M10). Not
         * parked, the reclaim waits: what it is about to take could be
         * repaired backwards by that entry later. */
        ret = cetrafs_journal_fence_park(sb, node_id);
        if (ret)
            return ret;
    }
    return 0;
}

/* TEST ONLY: report every reclaim as racing a re-attach (the steal is
 * given back), or never (the pre-fix behaviour). -1 = off. */
static int cetrafs_reattach_after_fence_force = -1;
cetrafs_test_param(reattach_after_fence_force, cetrafs_reattach_after_fence_force, int, 0644);
MODULE_PARM_DESC(reattach_after_fence_force, "TEST ONLY: 1 = every reclaim sees a re-attach, 0 = none, -1 = real");

/*
 * After a reclaim CAS on a claim 'node_id' held -- a lock steal, a
 * reader bit cleared, a namespace lock broken: was the row still the
 * incarnation the fence revoked when the CAS landed?
 *
 * The fence is the reclaim's first act and is bound to the incarnation
 * judged stale; the CAS comes after a journal replay and more reads, and
 * compares only the row NUMBER on the claim. A node that re-attached in
 * between, swept its own leftover claims and took the same one again
 * wrote the very bytes the CAS compares -- so the CAS took a live
 * node's lock, or its reader bit, and neither side could tell.
 *
 * Re-attaching moves hb_seq and draws a new incarnation, and a re-attach
 * always precedes the re-claim it would take; so a row that is still the
 * one the fence landed on (cetrafs_row_mark: beat, machine, session),
 * read AFTER the CAS, proves the CAS took nothing live. hb_seq alone was
 * not enough: a row registered afresh restarts it and can reach the
 * fenced value again. Anything
 * else -- moved, unreadable, never fenced -- answers true, and the
 * caller gives the claim back.
 */
bool cetrafs_node_reattached_since_fence(struct super_block *sb, u32 node_id)
{
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    cetrafs_node_entry_t ne;
    struct cetrafs_row_mark fenced;

    if (cetrafs_reattach_after_fence_force >= 0)
        return cetrafs_reattach_after_fence_force > 0;
    if (!raw_sb || node_id >= le32_to_cpu(raw_sb->node_table_count))
        return false; /* never handed out: nobody to come back */
    if (cetrafs_read_node_entry(sb, node_id, &ne))
        return true;
    if (cetrafs_le32(ne.state) != CETRAFS_NODE_STATE_REGISTERED)
        return false; /* nobody holds the row: nothing live to have taken */
    if (!cetrafs_sb_peer_fenced_mark(sb, node_id, &fenced))
        return true;
    return !cetrafs_row_mark_same(&fenced, &ne);
}

/* TEST ONLY, one-shot: hold the gap between a reclaim's fence and the
 * CAS that takes the claim, where the holder re-attaching is the race
 * cetrafs_node_reattached_since_fence() settles
 * (tests/kernel/reclaim_vs_reattach.sh). */
static unsigned int cetrafs_reclaim_stall_after_fence_ms;
cetrafs_test_param(reclaim_stall_after_fence_ms, cetrafs_reclaim_stall_after_fence_ms, uint, 0644);
MODULE_PARM_DESC(reclaim_stall_after_fence_ms, "TEST ONLY: pause once between a reclaim's fence and its CAS");

/* TEST ONLY, one-shot: hold the gap between a reclaim's journal replay
 * and the swap that takes the claim -- after the replay's own re-attach
 * check, so a holder that re-attaches and sweeps here reaches the swap
 * (tests/kernel/reclaim_reattach_swept.sh). */
static unsigned int cetrafs_reclaim_stall_before_swap_ms;
cetrafs_test_param(reclaim_stall_before_swap_ms, cetrafs_reclaim_stall_before_swap_ms, uint, 0644);
MODULE_PARM_DESC(reclaim_stall_before_swap_ms, "TEST ONLY: pause once between a reclaim's replay and its CAS");

void cetrafs_node_test_stall_before_swap(void)
{
    unsigned int stall = cetrafs_test_take(cetrafs_reclaim_stall_before_swap_ms);

    if (unlikely(stall))
        msleep(stall); /* TEST ONLY: see the parameter */
}

/* TEST ONLY: a reclaim fence revokes the lease and leaves departure NONE,
 * as before audit G-25 (tests/kernel/declare_dead.sh). */
static bool cetrafs_reclaim_fence_no_dead;
cetrafs_test_param(reclaim_fence_no_dead, cetrafs_reclaim_fence_no_dead, bool, 0644);
MODULE_PARM_DESC(reclaim_fence_no_dead, "TEST ONLY: a reclaim fence does not record departure DEAD");

/*
 * controls dead=<row>:<incarnation> -- a cluster agent that has
 * power-fenced a host declares its row dead, so the next open of that
 * host's VMs need not wait out the stale window (M-48, G-25). The same
 * fence CAS a reclaim runs, plus departure = DEAD, so every node reads
 * the row stale at once (cetrafs_node_is_stale_entry()). Bound to the
 * incarnation the agent read from the cluster file: a host that booted
 * and mounted again since is alive and is not touched (-ESTALE). Never
 * this node's own row (-EINVAL). The declaration is the agent's
 * promise that the host can no longer write: like the fence itself it
 * is advisory, and I/O the host already queued still lands.
 */
static int __cetrafs_node_peer_beating(struct super_block *sb, u32 node_id, bool *beating, bool during,
                                       struct cetrafs_row_mark *still);

/* TEST ONLY: a declaration needs one of the row's beats of silence plus
 * a margin, as 3fbf50d did (tests/kernel/declare_dead_beating.sh). */
static bool cetrafs_declare_silence_one_beat;
cetrafs_test_param(declare_silence_one_beat, cetrafs_declare_silence_one_beat, bool, 0644);
MODULE_PARM_DESC(declare_silence_one_beat, "TEST ONLY: a declare-dead needs one beat of silence, not the lease");

/* TEST ONLY: declare a row dead without watching it stand still, as
 * before audit F-38 (tests/kernel/declare_dead_beating.sh). */
static bool cetrafs_declare_dead_unguarded;
cetrafs_test_param(declare_dead_unguarded, cetrafs_declare_dead_unguarded, bool, 0644);
MODULE_PARM_DESC(declare_dead_unguarded, "TEST ONLY: a declare-dead does not check the row stands still");

int cetrafs_node_declare_dead(struct super_block *sb, u32 node_id, u32 incarnation)
{
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    u32 me;

    if (!incarnation || !raw_sb || node_id >= le32_to_cpu(raw_sb->node_table_count))
        return -EINVAL;
    if (cetrafs_sb_is_fenced(sb))
        return -EIO;
    /* Not "no error and it is me": an error skipped the guard, and this
     * node could declare itself (fail closed, class 36). */
    if (cetrafs_sb_get_node_id(sb, &me) || me == node_id)
        return -EINVAL;
    if (READ_ONCE(cetrafs_declare_dead_unguarded))
        return cetrafs_node_fence_peer_full(sb, node_id, "nothing: declared dead through controls",
                                            CETRAFS_FENCE_DECLARED, true, false, NULL, incarnation);
    /*
     * The agent's word is not enough on its own: one that names the wrong
     * row, or declares before its power-off has taken effect, would have
     * every peer replay and take over from a node still writing -- which
     * only notices at its next fence check, up to a heartbeat later
     * (audit F-38). So the row must be SEEN to stand still --
     * watched until it moves during this call (refused) or stays put for
     * its whole lease, three of its beats, plus a margin
     * (cetrafs_node_peer_beating()) -- and
     * the fence CAS is
     * bound to the very mark that stood still (check_verdict): a beat
     * landing after the watch makes it write nothing.
     */
    {
        struct cetrafs_row_mark still = {0}; /* unset: a row with no live claim, which the fence refuses */
        bool beating = false;
        int ret = __cetrafs_node_peer_beating(sb, node_id, &beating, true, &still);

        if (ret)
            return ret;
        if (beating) {
            pr_warn("%s: controls: row %u is still beating -- not declaring it dead\n", sb->s_id, node_id);
            return -EBUSY;
        }
        ret = cetrafs_node_fence_peer_full(sb, node_id, "nothing: declared dead through controls",
                                           CETRAFS_FENCE_DECLARED, true, true, &still, incarnation);
        if (ret == -EBUSY)
            pr_warn("%s: controls: row %u beat during the declaration -- not declaring it dead\n", sb->s_id,
                    node_id);
        return ret;
    }
}

int cetrafs_node_fence_peer(struct super_block *sb, u32 node_id, const char *what)
{
    /*
     * A node whose own lease was revoked takes nothing from anybody:
     * its peers have declared it dead and are reclaiming from it. Every
     * caller is about to reclaim, and several are reachable without a
     * write (a read-only open past a stale lock), which is where the
     * per-path fence checks did not look.
     */
    if (cetrafs_sb_is_fenced(sb))
        return -EIO;
    /* The reclaim paths only: the no-CAW mount gate's own verdict goes
     * through _full() and is not what the knob is for. */
    if (unlikely(cetrafs_fence_peer_fail)) {
        pr_err_ratelimited("fence: could not revoke stale node %u's lease (%d) -- not reclaiming %s\n", node_id, -EIO,
                           what);
        return -EIO;
    }
    {
        unsigned int stall = cetrafs_test_take(cetrafs_fence_stall_ms);

        if (stall)
            msleep(stall); /* TEST ONLY: see the parameter */
    }
    {
        /* departure = DEAD with it: the lease is revoked, so the next
         * observer -- a mount, a tick, a grow -- reads the verdict in one
         * block instead of watching the row for another window (G-25). */
        int ret = cetrafs_node_fence_peer_full(sb, node_id, what, CETRAFS_FENCE_RECLAIM,
                                               !READ_ONCE(cetrafs_reclaim_fence_no_dead), true, NULL, 0);
        unsigned int stall = ret ? 0 : cetrafs_test_take(cetrafs_reclaim_stall_after_fence_ms);

        if (stall)
            msleep(stall); /* TEST ONLY: see the parameter */
        return ret;
    }
}

/*
 * Has a peer declared US dead? Reads this node's own row fresh and
 * compares it against what we registered with.
 *
 * Three ways to fail, all meaning the same thing -- our claim on this
 * row is no longer ours:
 *   - the epoch moved: a peer reclaimed something of ours;
 *   - the row is no longer REGISTERED: someone released it;
 *   - the UUID changed: the row was freed and handed to another node;
 *   - the incarnation changed: a node with our UUID took the row over.
 */
int cetrafs_node_self_fence_check(struct super_block *sb, u32 my_node_id, bool *out_fenced)
{
    cetrafs_node_entry_t ne;
    u8 my_uuid[CETRAFS_NODE_UUID_LEN];
    int ret;

    *out_fenced = false;

    ret = cetrafs_sb_get_node_uuid(sb, my_uuid);
    if (ret)
        return ret;

    ret = cetrafs_read_node_entry(sb, my_node_id, &ne);
    if (ret)
        return ret; /* transient read trouble is not evidence of a fence */

    if (cetrafs_le32(ne.state) != CETRAFS_NODE_STATE_REGISTERED ||
        memcmp(ne.node_uuid, my_uuid, CETRAFS_NODE_UUID_LEN) != 0 ||
        cetrafs_le32(ne.incarnation) != cetrafs_sb_incarnation(sb) ||
        cetrafs_le64(ne.fence_epoch) != cetrafs_sb_get_fence_epoch(sb))
        *out_fenced = true;

    return 0;
}

/*
 * Find or claim this node's row. On success, *out_node_id is the row
 * index (what owner_node_id and the inode lock fields will reference in
 * later phases), the row is REGISTERED with a bumped heartbeat, and
 * out_uuid carries this node's parsed 16-byte UUID (so callers like
 * fs.c don't need to re-parse get_stable_machine_uuid() themselves --
 * the mount's peer checks and the heartbeat's renewal compare it).
 */
/* TEST ONLY: just before the re-attach swap, bump this node's OWN
 * fence_epoch the way a concurrently-reclaiming peer would -- i.e. inject
 * the peer's CAS into the exact window between the registration scan's
 * read and the re-attach write. With the CAS re-attach the bump survives
 * (preserved and baselined); with the blind write it reverted to the
 * stale read's value, silently un-fencing a node a peer was mid-reclaim
 * of. A real peer cannot be timed into a window this narrow from a test
 * script, same reasoning as every other force knob here. Off in
 * production. */
static bool cetrafs_reattach_race_bump;
cetrafs_test_param(reattach_race_bump, cetrafs_reattach_race_bump, bool, 0644);
MODULE_PARM_DESC(reattach_race_bump, "TEST ONLY: bump our own fence_epoch mid re-attach, as a racing reclaimer would");

/* TEST ONLY: play a second machine with this machine's identity mounting
 * at the same instant -- its re-attach landing between our scan and our
 * re-attach swap, or its claim of another free row landing just after
 * ours. Two clones booting together cannot be timed from a script on one
 * machine. Off in production. */
static bool cetrafs_register_twin_race;
cetrafs_test_param(register_twin_race, cetrafs_register_twin_race, bool, 0644);
MODULE_PARM_DESC(register_twin_race, "TEST ONLY: a machine with our identity registers in the middle of our registration");

static int cetrafs_node_test_beat_mutate(void *image, unsigned int len, void *priv)
{
    cetrafs_node_entry_t ne;

    memcpy(&ne, image, sizeof(ne));
    if (!cetrafs_node_image_ok(&ne))
        return -EUCLEAN;
    ne.hb_seq = cetrafs_cpu_to_le64(cetrafs_le64(ne.hb_seq) + 1);
    ne.last_seen = cetrafs_cpu_to_le64(ktime_get_real_seconds());
    cetrafs_node_image_commit(image, len, &ne);
    return 0;
}

/* Give back a row this mount claimed moments ago and must not keep:
 * only while it is still exactly the fresh claim (ours, never beaten). */
static int cetrafs_node_unclaim_mutate(void *image, unsigned int len, void *priv)
{
    const u8 *uuid = priv;
    cetrafs_node_entry_t ne;

    memcpy(&ne, image, sizeof(ne));
    if (cetrafs_le32(ne.state) != CETRAFS_NODE_STATE_REGISTERED ||
        memcmp(ne.node_uuid, uuid, CETRAFS_NODE_UUID_LEN) != 0 || cetrafs_le64(ne.hb_seq) != 1)
        return -EEXIST;
    memset(image, 0, len);
    return 0;
}

static void cetrafs_node_refuse_twin(u32 idx)
{
    pr_err("node registration: row %u carries this machine's identity and another machine is registering with "
           "it -- a node with the same node UUID (a cloned VM, or firmware without a unique one). Refusing to "
           "mount as the same node; give one of them its own with cetrafs.node_uuid=<uuid>\n",
           idx);
}

/*
 * After claiming a fresh row: is any OTHER row registered with our
 * identity? Pass 1 re-attaches every such row it can see, so one found
 * now appeared during this registration -- a twin that claimed its own
 * row at the same time. Both claims are durable CASes before either scan,
 * so of two twins at least the later scanner sees the other and refuses;
 * if both see each other, both refuse. Loud and safe either way.
 */
static int cetrafs_node_twin_row(struct super_block *sb, u32 mine, const u8 *uuid, u32 *out_idx)
{
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    u32 count = le32_to_cpu(raw_sb->node_table_count), idx;
    cetrafs_node_entry_t ne;
    int ret;

    for (idx = 0; idx < count; idx++) {
        if (idx == mine)
            continue;
        ret = cetrafs_read_node_entry(sb, idx, &ne);
        if (ret)
            return ret;
        if (cetrafs_le32(ne.state) == CETRAFS_NODE_STATE_REGISTERED &&
            !memcmp(ne.node_uuid, uuid, CETRAFS_NODE_UUID_LEN)) {
            *out_idx = idx;
            return 1;
        }
    }
    return 0;
}

/*
 * The longest a live node could take to call a silent peer dead: the
 * window to watch a row for before judging its node gone. That is the
 * PEER's stale window, not ours -- a peer running 240 s must not be
 * declared dead by a mounter running 15 s (review F2; the tools already
 * do this, cetrafs_row_stale_secs()). So: the longer of ours and what
 * the row advertises, floored at four of the row's own beats. An
 * advertised window outside the legal range counts as the maximum, so
 * a garbage row makes us wait longer, never act sooner -- except on a
 * node whose own window is below the legal range, which only the
 * unbounded module parameter can set: a loop suite compressing time,
 * whose planted rows advertise nothing.
 */
static u32 cetrafs_row_stale_window(struct super_block *sb, const cetrafs_node_entry_t *ne, u32 window)
{
    u32 adv_stale = cetrafs_le32(ne->stale_secs);
    /* Clamp the peer's advertised interval before flooring the wait on
     * it -- a hostile/corrupt (checksum-valid) row with a huge
     * hb_interval_secs would otherwise sleep for days (and *4 can
     * overflow). Bounded by the operator-enforced max. */
    u32 pi = min_t(u32, cetrafs_le32(ne->hb_interval_secs), CETRAFS_HB_INTERVAL_MAX_SECS);

    if (adv_stale < CETRAFS_STALE_MIN_SECS || adv_stale > CETRAFS_STALE_MAX_SECS)
        adv_stale = cetrafs_sb_stale_secs(sb) < CETRAFS_STALE_MIN_SECS ? 0 : CETRAFS_STALE_MAX_SECS;
    window = max(window, adv_stale);
    if (pi && pi * 4 > window)
        window = pi * 4;
    return window;
}

/* TEST ONLY: the watch is two advertised beats plus 5 s, as before
 * a2c53e3 -- the control of ctest twin-watch. */
static bool cetrafs_twin_watch_short;
cetrafs_test_param(twin_watch_short, cetrafs_twin_watch_short, bool, 0644);
MODULE_PARM_DESC(twin_watch_short, "TEST ONLY: watch a row with our identity for two beats + 5 s only");

/* TEST ONLY: watch a row with our identity for this many seconds instead
 * of the stale window (0 = the real window). The suites set it by default
 * (tests/lib/harness.sh, CT_ROW_WATCH_SECS): every suite that stops or
 * crashes a mount and mounts again otherwise sleeps out the full window,
 * up to 240 s, for a twin it is not testing. A suite whose subject IS the
 * watch opts out (ct_real_watch). Not a window of its own -- the source
 * check on liveness windows still sees only the real one. */
static unsigned int cetrafs_row_watch_secs;
cetrafs_test_param(row_watch_secs, cetrafs_row_watch_secs, uint, 0644);
MODULE_PARM_DESC(row_watch_secs, "TEST ONLY: watch a row with our identity this many seconds, not the stale window");

/*
 * Sleep 'ms' for a mount-time registry watch, ending early only for a
 * FATAL signal (-EINTR). msleep_interruptible() returned on any pending
 * signal, so a mount from a process that merely caught one -- a
 * SIGCHLD, a SIGWINCH, a handler's SIGUSR1 -- abandoned the watch and
 * failed the mount (audit N-199). A killable sleep is not woken by a
 * non-fatal signal at all, so it does not spin with one pending either.
 */
static int cetrafs_node_watch_sleep(unsigned int ms)
{
    unsigned long until = jiffies + msecs_to_jiffies(ms);

    while (time_before(jiffies, until)) {
        if (fatal_signal_pending(current))
            return -EINTR;
        schedule_timeout_killable(until - jiffies);
    }
    return fatal_signal_pending(current) ? -EINTR : 0;
}

/*
 * Watch row 'idx' (as read into 'ne') for as long as a peer would wait
 * before calling it dead: 0 if it did not beat, -EBUSY if it did. The
 * advertised interval is clamped so a corrupt row cannot park the mount
 * for days.
 */
static int cetrafs_node_row_quiet(struct super_block *sb, u32 idx, const cetrafs_node_entry_t *ne)
{
    u32 pi = min_t(u32, cetrafs_le32(ne->hb_interval_secs), CETRAFS_HB_INTERVAL_MAX_SECS);
    cetrafs_node_entry_t now;
    u32 window, window_test = 0;
    int ret;

    if (!pi)
        pi = CETRAFS_HEARTBEAT_INTERVAL_SECS;
    /* Recorded DEAD: whoever recorded it (a reclaiming peer, the dead=
     * control, resnap.cetra) moved its fence lease in the same write, so
     * a machine still holding it fails its next renewal and fences. The
     * re-attach CAS is bound to the row as read here, so a twin that
     * takes it back first makes ours miscompare and the mount refuse. */
    if (cetrafs_le32(ne->departure) == CETRAFS_NODE_DEPART_DEAD) {
        pr_info("node registration: row %u carries this machine's identity and is recorded dead -- not watching "
                "it\n",
                idx);
        return 0;
    }
    /* Watched stand still already, by this mount's mode walk, and still
     * at that mark: silent for longer than a window (BM-22). */
    if (cetrafs_sb_row_silent(sb, idx, ne)) {
        pr_info("node registration: row %u carries this machine's identity; this mount already watched it stand "
                "still for a whole window -- not watching it again\n",
                idx);
        return 0;
    }
    /* The window every peer waits before it calls a row dead, and the
     * tools' probe uses (devutil.h's cetrafs_probe_window()): a live twin
     * whose paths stall for less than that must not read as gone. Two
     * beats plus margin was 35 s against a 120 s stale window -- a twin
     * stalled in between had its row taken (audit L1). The cost is an
     * unclean re-attach waiting the stale window; a clean one waits not
     * at all. */
    window = max_t(u32, cetrafs_row_stale_window(sb, ne, cetrafs_sb_stale_secs(sb)), 4 * pi);
    /* TEST ONLY: the old, short watch -- not a window of its own, so the
     * source check on liveness windows still sees only the real one. */
    if (READ_ONCE(cetrafs_twin_watch_short))
        window_test = 2 * pi + 5;
    else if (READ_ONCE(cetrafs_row_watch_secs))
        window_test = READ_ONCE(cetrafs_row_watch_secs);
    pr_info(
        "node registration: row %u carries this machine's identity and was not left cleanly -- watching it "
        "%us to be sure no other machine is using it\n",
        idx, window_test ? window_test : window);
    if (cetrafs_node_watch_sleep((window_test ? window_test : window) * 1000))
        return -EINTR;
    ret = cetrafs_read_node_entry(sb, idx, &now);
    if (ret)
        return ret;
    {
        struct cetrafs_row_mark then;

        /* Not hb_seq alone: a twin that re-registered the row restarts
         * it and can stand at the value we sampled (cetrafs_row_mark). */
        cetrafs_row_mark_of(&then, ne);
        if (!cetrafs_row_mark_same(&then, &now))
            return -EBUSY;
        if (!window_test)
            cetrafs_sb_row_silent_note(sb, idx, &now);
        return 0;
    }
}

/*
 * Before re-attaching row 'mine': is any OTHER row registered with our
 * identity, not left cleanly, and still beating? A registration whose
 * give-back failed leaves its fresh row behind with our UUID; pass 1
 * took the first such row and never looked further, so an orphan at a
 * lower index than a live twin's row hid the twin, and the two machines
 * ran as one node (audit N6,
 * tests/kernel/node_uuid_orphan_twin.sh). Paid only when two rows carry
 * our identity at once.
 */
static int cetrafs_node_other_rows_quiet(struct super_block *sb, u32 mine, const u8 *uuid, u32 *out_idx)
{
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    u32 count = le32_to_cpu(raw_sb->node_table_count), idx;
    cetrafs_node_entry_t ne;
    int ret;

    for (idx = 0; idx < count; idx++) {
        if (idx == mine)
            continue;
        ret = cetrafs_read_node_entry(sb, idx, &ne);
        if (ret)
            return ret;
        if (cetrafs_le32(ne.state) != CETRAFS_NODE_STATE_REGISTERED ||
            memcmp(ne.node_uuid, uuid, CETRAFS_NODE_UUID_LEN) != 0 ||
            cetrafs_le32(ne.departure) == CETRAFS_NODE_DEPART_CLEAN)
            continue;
        ret = cetrafs_node_row_quiet(sb, idx, &ne);
        if (ret) {
            *out_idx = idx;
            return ret;
        }
    }
    return 0;
}

/*
 * A row claimed on a volume with no atomic CAW: nothing arbitrates two
 * machines claiming the same FREE row at once. The claim is a fresh read
 * that finds the row free and a write of ours right after it -- and a
 * racer's write, landing a moment after ours, takes the row from under
 * us. The post-registration check excludes our own UUID, so ours ran
 * before the overwrite landed and both mounts went ahead, one of them on
 * a row that was not its own, until a heartbeat noticed (audit
 * N-36).
 *
 * So, as Fischer's mutual exclusion: every claim's read-to-write span is
 * bounded (CETRAFS_NOCAW_CLAIM_BOUND_MS; one over it is given back and
 * the mount refused), and the claimer waits twice the bound after its
 * write, then reads its row again. A racer that read the row FREE did so
 * before our write landed, so its own write landed within the bound of
 * that -- before our re-read -- and the re-read finds the row not ours.
 * One whose read came after our write found the row taken. A racer on
 * ANOTHER row is the post-registration check's (fs.c), which runs after
 * this re-read. Only a claim pays it; a re-attach to our own row does not
 * race another machine.
 */
#define CETRAFS_NOCAW_CLAIM_BOUND_MS 250

/* TEST ONLY: no settle and no re-read after a no-CAW claim, as before
 * N-36 (tests/kernel/nocaw_claim_settle.sh's control). */
static bool cetrafs_nocaw_settle_off;
cetrafs_test_param(nocaw_settle_off, cetrafs_nocaw_settle_off, bool, 0644);
MODULE_PARM_DESC(nocaw_settle_off, "TEST ONLY: a no-CAW row claim is trusted without the settle and re-read");

/* TEST ONLY: the racer's late write, played -- right after our no-CAW
 * claim, our row is rewritten as another machine's. One-shot. */
static bool cetrafs_nocaw_settle_steal;
cetrafs_test_param(nocaw_settle_steal, cetrafs_nocaw_settle_steal, bool, 0644);
MODULE_PARM_DESC(nocaw_settle_steal, "TEST ONLY: the next no-CAW row claim is overwritten as another machine's");

static int cetrafs_node_steal_mutate(void *image, unsigned int len, void *priv)
{
    cetrafs_node_entry_t ne;

    (void) priv;
    memcpy(&ne, image, sizeof(ne));
    memset(ne.node_uuid, 0xee, sizeof(ne.node_uuid));
    ne.incarnation = cetrafs_cpu_to_le32(cetrafs_le32(ne.incarnation) + 1);
    cetrafs_node_image_commit(image, len, &ne);
    return 0;
}

/* 0: the row is ours. -EAGAIN: the claim took too long to tell, and is
 * the caller's to give back. -EBUSY: another machine's write landed on
 * it -- the row is theirs now, and nothing of it is ours to give back. */
static int cetrafs_node_nocaw_settle(struct super_block *sb, u32 idx, const u8 *uuid, u32 incarnation,
                                     ktime_t start, ktime_t done)
{
    const s64 span = ktime_ms_delta(done, start);
    cetrafs_node_entry_t ne;
    s64 left;
    int ret;

    if (cetrafs_sb_caw_available(sb) || READ_ONCE(cetrafs_nocaw_settle_off))
        return 0;
    if (span > CETRAFS_NOCAW_CLAIM_BOUND_MS) {
        pr_err("node registration: claiming row %u took %lld ms, over the %d ms within which a claim on a volume "
               "without atomic CAW can be told from another node's -- giving it back; retry the mount\n",
               idx, (long long) span, CETRAFS_NOCAW_CLAIM_BOUND_MS);
        return -EAGAIN;
    }
    if (READ_ONCE(cetrafs_nocaw_settle_steal) && cetrafs_test_take(cetrafs_nocaw_settle_steal))
        (void) cetrafs_cas_record(sb, cetrafs_node_row_lba(sb, idx), cetrafs_node_steal_mutate, NULL);
    left = 2 * CETRAFS_NOCAW_CLAIM_BOUND_MS - ktime_ms_delta(ktime_get(), done);
    if (left > 0)
        msleep(left);
    ret = cetrafs_read_node_entry(sb, idx, &ne); /* forced-fresh */
    if (ret)
        return ret;
    if (cetrafs_le32(ne.state) != CETRAFS_NODE_STATE_REGISTERED || memcmp(ne.node_uuid, uuid, CETRAFS_NODE_UUID_LEN) ||
        cetrafs_le32(ne.incarnation) != incarnation) {
        pr_err("node registration: another node claimed row %u at the same instant on this volume without atomic "
               "CAW, and only one node may mount it -- refusing; retry the mount\n",
               idx);
        return -EBUSY;
    }
    return 0;
}

/* TEST ONLY: registration never takes over a row recorded DEAD, as before
 * (tests/kernel/node_takeover_dead.sh's negative control). */
static bool cetrafs_takeover_dead_off;
cetrafs_test_param(takeover_dead_off, cetrafs_takeover_dead_off, bool, 0644);
MODULE_PARM_DESC(takeover_dead_off, "TEST ONLY: a mount with no free row does not take over a row recorded dead");

int cetrafs_node_register(struct super_block *sb,
                          u32 file_lock_mode,
                          u32 *out_node_id,
                          u8 out_uuid[CETRAFS_NODE_UUID_LEN])
{
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    uuid_t my_uuid;
    cetrafs_node_entry_t ne;
    u32 count, idx;
    unsigned int pass;
    bool any_free = false, lost_race = false;
    int ret;

    if (!raw_sb)
        return -EINVAL;

    if (!(le64_to_cpu(raw_sb->features_incompat) & CETRAFS_FEAT_INCOMPAT_NODE_REGISTRY))
        return -EOPNOTSUPP;

    ret = cetrafs_node_my_uuid(my_uuid.b);
    if (ret)
        return ret;
    memcpy(out_uuid, my_uuid.b, CETRAFS_NODE_UUID_LEN);

    count = le32_to_cpu(raw_sb->node_table_count);

    /* Pass 1: re-attach if a row already carries our UUID. */
    for (idx = 0; idx < count; idx++) {
        ret = cetrafs_read_node_entry(sb, idx, &ne);
        if (ret)
            return ret;

        if (cetrafs_le32(ne.state) == CETRAFS_NODE_STATE_FREE) {
            any_free = true;
            continue;
        }

        if (cetrafs_le32(ne.state) == CETRAFS_NODE_STATE_REGISTERED &&
            !memcmp(ne.node_uuid, my_uuid.b, CETRAFS_NODE_UUID_LEN)) {
            struct cetrafs_node_reattach_ctx ctx = {.uuid = my_uuid.b,
                                                    .hb_interval = cetrafs_heartbeat_interval_secs(sb),
                                                    .stale_secs = cetrafs_sb_stale_secs(sb),
                                                    .file_lock_mode = file_lock_mode,
                                                    .caps = cetrafs_node_my_caps(sb)};

            cetrafs_row_mark_of(&ctx.expect, &ne);
            ctx.incarnation = cetrafs_node_new_incarnation(ctx.expect.incarnation);

            /* Is the row ours because we LEFT it, or because another
             * machine with our identity is using it right now? A clean
             * departure (departure == CLEAN) answers itself. Otherwise watch
             * it: a previous incarnation of this machine that crashed
             * never beats again, a live twin does. Taking a live twin's
             * row makes two machines one node -- same Zone Groups, same
             * allocations -- which nothing downstream can detect. Paid
             * only on a mount after an unclean shutdown. */
            if (cetrafs_le32(ne.departure) != CETRAFS_NODE_DEPART_CLEAN) {
                ret = cetrafs_node_row_quiet(sb, idx, &ne);
                if (ret == -EBUSY) {
                    pr_err(
                        "node registration: row %u carries this machine's identity and is still heartbeating -- "
                        "another machine has the same node UUID (a cloned VM, or firmware without a unique "
                        "one). Refusing to mount as the same node; give one of them its own with "
                        "cetrafs.node_uuid=<uuid>\n",
                        idx);
                    return ret;
                }
                if (ret)
                    return ret;
            }
            {
                u32 twin = 0;

                ret = cetrafs_node_other_rows_quiet(sb, idx, my_uuid.b, &twin);
                if (ret == -EBUSY)
                    cetrafs_node_refuse_twin(twin);
                if (ret)
                    return ret;
            }

            if (cetrafs_register_twin_race) /* test knob, see its MODULE_PARM_DESC */
                (void) cetrafs_cas_record(sb, cetrafs_node_row_lba(sb, idx), cetrafs_node_test_beat_mutate, NULL);
            if (cetrafs_reattach_race_bump) /* test knob, see its MODULE_PARM_DESC */
                (void) cetrafs_node_fence_peer_full(sb, idx, "a test-forced concurrent reclaim (reattach_race_bump)",
                                                    CETRAFS_FENCE_RECLAIM, false, false, NULL, 0);

            /* The take-back is a CAS, never a blind write of the row read
             * above -- see cetrafs_node_reattach_mutate() for the fence
             * bump that blind write could silently revert. */
            ret = cetrafs_cas_record(sb, cetrafs_node_row_lba(sb, idx), cetrafs_node_reattach_mutate, &ctx);
            if (ret == -EEXIST && ctx.twin) {
                cetrafs_node_refuse_twin(idx);
                return -EBUSY;
            }
            if (ret == -EEXIST)
                continue; /* stopped being ours between the read and the swap */
            if (ret)
                return ret;

            pr_info("node registration: re-attached row %u (hb_seq=%llu)\n", idx, (unsigned long long) ctx.hb_seq);
            /* Left without unmounting: every claim the previous
             * incarnation stamped with this row is still on the device,
             * and re-attaching makes them read as LIVE again -- nobody
             * reclaims from a node that beats. The mount sweeps them
             * (cetrafs_lock_sweep_own_claims()). */
            if (cetrafs_le32(ne.departure) != CETRAFS_NODE_DEPART_CLEAN)
                cetrafs_sb_note_unclean_reattach(sb); /* crashed, or declared DEAD (L3) */
            /* Baseline the fence lease at the epoch in the image the swap
             * COMMITTED -- including epochs bumped while we were away (a
             * previous incarnation being fenced must not fence this fresh
             * join) and one bumped during the swap itself (a MISCOMPARE
             * retry re-reads and preserves it). A bump landing after the
             * swap is the ordinary case the next heartbeat check catches. */
            cetrafs_sb_set_fence_epoch(sb, ctx.fence_epoch);
            cetrafs_sb_set_incarnation(sb, ctx.incarnation);
            *out_node_id = idx;
            return 0;
        }
    }

    /* Pass 2: no existing row -- claim a free one, as ONE atomic
     * compare-and-swap of the row's own sector.
     *
     * This replaces the old lock / read / check / write / read-back /
     * unlock dance. The CAS *is* the check-and-claim: the mutator below
     * only produces a new image if it still sees a FREE row, and the
     * swap only lands if the sector is byte-for-byte what the mutator
     * was shown. A peer claiming the same row in between makes the
     * device reject the swap (MISCOMPARE), cetrafs_cas_record() re-reads
     * and re-invokes the mutator, which now sees a taken row and says so
     * -- so a lost race is detected by construction rather than by a
     * verify-read that could itself be stale. On hardware without atomic
     * CAW, cetrafs_cas_record() does a fresh read-modify-write under the
     * node-local cas_mutex.
     *
     * Pass 3 (only when no row is FREE) takes over a row whose machine
     * left cleanly -- see cetrafs_node_claim_mutate(). Every new machine
     * otherwise needed a row of its own for good: 64 identities refused
     * every mount on the volume, and no tool forgets a node (audit O11). */
    for (pass = any_free ? 0 : 1; pass < (any_free ? 1u : 2u); pass++)
    for (idx = 0; idx < count; idx++) {
        struct cetrafs_node_claim_ctx ctx = {
            .uuid = my_uuid.b,
            .hb_interval = cetrafs_heartbeat_interval_secs(sb),
            .stale_secs = cetrafs_sb_stale_secs(sb),
            .file_lock_mode = file_lock_mode,
            .caps = cetrafs_node_my_caps(sb),
            .incarnation = cetrafs_node_new_incarnation(0),
            .recycle = pass == 1,
        };
        const ktime_t start = ktime_get();
        ktime_t done;

        ret = cetrafs_cas_record(sb, cetrafs_node_row_lba(sb, idx), cetrafs_node_claim_mutate, &ctx);
        done = ktime_get();
        if (ret == 0) {
            u32 twin, j;
            int tret;

            if (cetrafs_register_twin_race) { /* test knob, see its MODULE_PARM_DESC */
                for (j = idx + 1; j < count; j++)
                    if (!cetrafs_cas_record(sb, cetrafs_node_row_lba(sb, j), cetrafs_node_claim_mutate, &ctx))
                        break;
            }
            tret = cetrafs_node_twin_row(sb, idx, my_uuid.b, &twin);
            if (tret) {
                if (tret > 0)
                    cetrafs_node_refuse_twin(twin);
                if (cetrafs_cas_record(sb, cetrafs_node_row_lba(sb, idx), cetrafs_node_unclaim_mutate, my_uuid.b))
                    pr_warn("node registration: could not give back row %u\n", idx);
                return tret > 0 ? -EBUSY : tret;
            }
            tret = cetrafs_node_nocaw_settle(sb, idx, my_uuid.b, ctx.incarnation, start, done);
            if (tret == -EAGAIN) {
                if (cetrafs_cas_record(sb, cetrafs_node_row_lba(sb, idx), cetrafs_node_unclaim_mutate, my_uuid.b))
                    pr_warn("node registration: could not give back row %u\n", idx);
                return -EBUSY;
            }
            if (tret)
                return tret;
            pr_info("node registration: claimed row %u (%s)\n", idx,
                    cetrafs_sb_caw_available(sb) ? "atomic CAS" : "no-CAW fallback");
            cetrafs_sb_set_fence_epoch(sb, 0); /* the mutator zeroes the row */
            cetrafs_sb_set_incarnation(sb, ctx.incarnation);
            *out_node_id = idx;
            return 0;
        }
        if (ret == -EEXIST)
            continue; /* row not free (any more) -- try the next one */
        if (ret == -EBUSY) {
            pr_warn("node registration: lost the race for row %u, trying the next free row\n", idx);
            lost_race = true;
            continue;
        }
        return ret; /* real I/O error */
    }

    /*
     * Pass 4: no FREE row and none left cleanly -- move into a row
     * recorded DEAD, as its next incarnation. Without this a machine
     * that dies for good blocks its replacement forever on a registry
     * sized to the cluster (mkfs -M), and an array copy resignatured for
     * disaster recovery (resnap.cetra) admits none of the hosts that
     * will run it.
     *
     * What a dead row leaves behind is keyed by its ROW, never by the
     * machine: its journal area, its claims (lock, presence bit, replay
     * claim: row + incarnation) and its Zone Groups. An unclean
     * re-attach already settles exactly those for the row's own machine
     * (replay the own area, sweep the own claims, reconcile the owned
     * Zone Groups), so a takeover is that re-attach with this machine's
     * UUID written in: the same swap, bound to the row as it was judged
     * (a peer's reclaim, a beat or another taker in between makes it
     * miscompare and we move on), the fence epoch carried through, and
     * the mount's own-row recovery run as after a crash.
     *
     * DEAD is a verdict peers already act on at once
     * (cetrafs_node_is_stale_entry()): a watching peer, the no-CAW gate
     * or an operator (controls dead=, resnap.cetra) wrote it, and every
     * one of them moved the lease, so the departed machine -- if it is in
     * fact still running -- fences at its next renewal, which also
     * refuses a row carrying another machine's UUID.
     */
    if (!lost_race && !READ_ONCE(cetrafs_takeover_dead_off)) {
        for (idx = 0; idx < count; idx++) {
            struct cetrafs_node_reattach_ctx ctx = {.uuid = my_uuid.b,
                                                    .hb_interval = cetrafs_heartbeat_interval_secs(sb),
                                                    .stale_secs = cetrafs_sb_stale_secs(sb),
                                                    .file_lock_mode = file_lock_mode,
                                                    .caps = cetrafs_node_my_caps(sb),
                                                    .takeover = true};
            char was[CETRAFS_NODE_LABEL_LEN + 1];

            ret = cetrafs_read_node_entry(sb, idx, &ne);
            if (ret)
                return ret;
            if (cetrafs_le32(ne.state) != CETRAFS_NODE_STATE_REGISTERED ||
                cetrafs_le32(ne.departure) != CETRAFS_NODE_DEPART_DEAD || !cetrafs_node_image_ok(&ne))
                continue;
            cetrafs_row_mark_of(&ctx.expect, &ne);
            ctx.incarnation = cetrafs_node_new_incarnation(ctx.expect.incarnation);
            memcpy(was, ne.label, sizeof(ne.label)); /* not always terminated (node_label_unterminated.sh) */
            was[sizeof(ne.label)] = '\0';
            ret = cetrafs_cas_record(sb, cetrafs_node_row_lba(sb, idx), cetrafs_node_reattach_mutate, &ctx);
            if (ret == -EEXIST)
                continue; /* reclaimed, re-attached or taken since: not this one */
            if (ret)
                return ret;
            pr_info("node registration: no free row -- took over row %u, recorded dead (was %s); recovering what "
                    "it left as after a crash\n",
                    idx, was[0] ? was : "unnamed");
            cetrafs_sb_note_unclean_reattach(sb);
            cetrafs_sb_set_fence_epoch(sb, ctx.fence_epoch);
            cetrafs_sb_set_incarnation(sb, ctx.incarnation);
            *out_node_id = idx;
            return 0;
        }
    }

    pr_err("node registration: %s claiming a row (%u rows)\n", lost_race ? "lost every race" : "found none free",
           count);
    return lost_race ? -EBUSY : -ENOSPC;
}

/*
 * Periodic self-renewal (called from heartbeat.c's
 * delayed_work): bump our own row's hb_seq/last_seen so other nodes
 * watching it don't mistake a merely-slow node for a dead one.
 *
 * No separate lock here: the renewal is one CAS of the row's sector, and
 * that is what arbitrates the peers that DO write our row while we hold
 * it -- a reclaim bumps its fence_epoch, a node with our UUID may have
 * re-attached to it. The mutator then writes nothing and reports why
 * (fenced, lost); there is no read-back after it.
 */
struct cetrafs_node_renew_ctx {
    u64 expect_epoch; /* the lease we registered with */
    bool fenced;      /* out: the epoch moved -- a peer revoked us */
    u8 my_uuid[CETRAFS_NODE_UUID_LEN];
    bool lost;        /* out: the row is not ours any more (freed, a repairer's, another node's) */
    /* This mount's advertised beat rate: the mutator runs inside the
     * compare-and-swap and has no super_block to ask. */
    unsigned int hb_interval;
    unsigned int stale_secs;
    u32 my_incarnation;
};

static int cetrafs_node_renew_mutate(void *image, unsigned int len, void *priv)
{
    struct cetrafs_node_renew_ctx *ctx = priv;
    cetrafs_node_entry_t ne;

    memcpy(&ne, image, sizeof(ne));

    /* Not REGISTERED, or registered to someone else: whoever changed it
     * decided this row is no longer ours -- a peer that freed it, an
     * offline repairer that took it, a node that registered into it.
     * That is a revoked lease in every way that matters, and writing
     * our heartbeat into it would fight whoever holds it now. It used to
     * be -EINVAL, which the tick only logged before going on to claim,
     * drain and replay as a node nobody believes exists. */
    if (cetrafs_le32(ne.state) != CETRAFS_NODE_STATE_REGISTERED ||
        memcmp(ne.node_uuid, ctx->my_uuid, CETRAFS_NODE_UUID_LEN) != 0 ||
        cetrafs_le32(ne.incarnation) != ctx->my_incarnation) {
        /* (The incarnation too: a node with our UUID -- a clone, a
         * reinstalled host -- that re-attached to this row while we
         * stalled keeps the epoch we registered with, so only the
         * incarnation tells its row from ours. On a volume with no
         * atomic CAW no lease runs out for us either; this is the one
         * thing that stops us (audit N2).) */
        ctx->lost = true;
        return 1; /* write nothing */
    }
    /* Our own row, damaged: renewing would bless the bad bytes, the
     * fence_epoch below among them. A failed renewal is the honest
     * answer -- the lease then runs out and this node stops. */
    if (!cetrafs_node_image_ok(&ne))
        return -EUCLEAN;

    /* The whole point of doing this as a compare-and-swap: renewing used
     * to be read / modify / blind-write-the-whole-row, so a peer that
     * revoked our lease between the read and the write had its
     * fence_epoch bump REVERTED by us -- silently, since the read-back
     * only compared hb_seq. The node then kept renewing, kept comparing
     * against a rolled-back epoch, and never fenced: exactly the
     * split-brain the lease exists to prevent, on a path that runs every
     * 15 seconds. Inside the CAS the test and the renewal are one
     * operation, and the image is whatever the peer actually left. */
    if (cetrafs_le64(ne.fence_epoch) != ctx->expect_epoch) {
        ctx->fenced = true;
        return 1; /* do not renew: write nothing at all */
    }

    ne.hb_seq = cetrafs_cpu_to_le64(cetrafs_le64(ne.hb_seq) + 1);
    ne.last_seen = cetrafs_cpu_to_le64((u64) ktime_get_real_seconds());
    /* Re-published every tick: the rate is a runtime-writable module
     * parameter, so a peer must see the value we are ACTUALLY running
     * at, not the one we registered with. */
    ne.hb_interval_secs = cetrafs_cpu_to_le32(ctx->hb_interval);
    ne.stale_secs = cetrafs_cpu_to_le32(ctx->stale_secs);
    ne.checksum = cetrafs_cpu_to_le64(cetrafs_node_crc(&ne));

    memcpy(image, &ne, sizeof(ne));
    if (len > sizeof(ne))
        memset((u8 *) image + sizeof(ne), 0, len - sizeof(ne));
    return 0;
}

/*
 * Renew this node's own row. Returns -EPERM if a peer has revoked our
 * lease, -EOWNERDEAD if the row is no longer ours at all; the caller
 * must treat both as "fence yourself", never as a transient error.
 */
int cetrafs_node_renew_heartbeat(struct super_block *sb, u32 my_node_id)
{
    struct cetrafs_node_renew_ctx ctx = {.expect_epoch = cetrafs_sb_get_fence_epoch(sb),
                                         .hb_interval = cetrafs_heartbeat_interval_secs(sb),
                                         .stale_secs = cetrafs_sb_stale_secs(sb),
                                         .my_incarnation = cetrafs_sb_incarnation(sb)};
    int ret = cetrafs_sb_get_node_uuid(sb, ctx.my_uuid);

    if (ret)
        return ret;
    ret = cetrafs_cas_record(sb, cetrafs_node_row_lba(sb, my_node_id), cetrafs_node_renew_mutate, &ctx);

    if (ctx.lost)
        return -EOWNERDEAD;
    if (ctx.fenced)
        return -EPERM;
    return ret < 0 ? ret : 0;
}

/*
 * Frees in flight (cetrafs_node_entry_t.frees_inflight): set or clear
 * this node's flag in its own row. Same guards as a renewal -- our row,
 * undamaged, and our lease: a fenced node must not announce anything.
 */
struct cetrafs_node_frees_ctx {
    u64 expect_epoch;
    u8 my_uuid[CETRAFS_NODE_UUID_LEN];
    bool on;
    bool fenced, lost;
    u32 my_incarnation;
};

static int cetrafs_node_frees_mutate(void *image, unsigned int len, void *priv)
{
    struct cetrafs_node_frees_ctx *ctx = priv;
    cetrafs_node_entry_t ne;

    memcpy(&ne, image, sizeof(ne));
    if (cetrafs_le32(ne.state) != CETRAFS_NODE_STATE_REGISTERED ||
        memcmp(ne.node_uuid, ctx->my_uuid, CETRAFS_NODE_UUID_LEN) != 0 ||
        cetrafs_le32(ne.incarnation) != ctx->my_incarnation) {
        ctx->lost = true;
        return 1;
    }
    if (!cetrafs_node_image_ok(&ne))
        return -EUCLEAN;
    if (cetrafs_le64(ne.fence_epoch) != ctx->expect_epoch) {
        ctx->fenced = true;
        return 1;
    }
    if (ctx->on) {
        ne.frees_inflight = cetrafs_cpu_to_le32(1);
        ne.frees_seq = cetrafs_cpu_to_le32(cetrafs_le32(ne.frees_seq) + 1);
    } else {
        ne.frees_inflight = cetrafs_cpu_to_le32(0);
    }
    cetrafs_node_image_commit(image, len, &ne);
    return 0;
}

int cetrafs_node_set_frees(struct super_block *sb, u32 my_node_id, bool on)
{
    struct cetrafs_node_frees_ctx ctx = {
        .expect_epoch = cetrafs_sb_get_fence_epoch(sb), .on = on, .my_incarnation = cetrafs_sb_incarnation(sb)};
    int ret = cetrafs_sb_get_node_uuid(sb, ctx.my_uuid);

    if (ret)
        return ret;
    ret = cetrafs_cas_record(sb, cetrafs_node_row_lba(sb, my_node_id), cetrafs_node_frees_mutate, &ctx);
    if (ctx.lost)
        return -EOWNERDEAD;
    if (ctx.fenced)
        return -EPERM;
    return ret < 0 ? ret : 0;
}

/* TEST ONLY: the scrub's snapshot ignores every peer's frees in flight
 * -- the negative control for ctest frees-in-flight. */
static bool cetrafs_scrub_ignore_peer_frees;
cetrafs_test_param(scrub_ignore_peer_frees, cetrafs_scrub_ignore_peer_frees, bool, 0644);
MODULE_PARM_DESC(scrub_ignore_peer_frees, "TEST ONLY: the scrub does not see a peer's frees in flight");

/*
 * The scrub's half: read every row fresh -- a stale read here says
 * "quiet" about a peer that is not, which is the destructive direction
 * (rule 6) -- and report each row's frees_seq and whether any LIVE row
 * has frees in flight. Our own row counts only when 'self_from_row'
 * (the caller otherwise asks our in-memory count, which is exact).
 * A row judged alive is busy (class 44: the scrub then keeps).
 */
int cetrafs_node_frees_snapshot(struct super_block *sb, u32 my_node_id, bool self_from_row,
                                u32 seqs[CETRAFS_MAX_READER_NODES], bool *busy)
{
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    u32 n, i;

    if (!raw_sb)
        return -EINVAL;
    *busy = false;
    n = min_t(u32, le32_to_cpu(raw_sb->node_table_count), CETRAFS_MAX_READER_NODES);
    for (i = 0; i < CETRAFS_MAX_READER_NODES; i++)
        seqs[i] = 0;
    for (i = 0; i < n; i++) {
        cetrafs_node_entry_t ne;
        bool stale = false;
        int ret = cetrafs_read_node_entry(sb, i, &ne);

        if (ret)
            return ret;
        if (cetrafs_le32(ne.state) != CETRAFS_NODE_STATE_REGISTERED)
            continue;
        if (i != my_node_id && READ_ONCE(cetrafs_scrub_ignore_peer_frees))
            continue; /* TEST ONLY */
        seqs[i] = cetrafs_le32(ne.frees_seq);
        if (!cetrafs_le32(ne.frees_inflight) || (i == my_node_id && !self_from_row))
            continue;
        if (i != my_node_id) {
            ret = cetrafs_node_is_stale(sb, i, &stale);
            if (ret)
                return ret;
        }
        /* A stale row's frees never land: its node stopped writing when
         * its lease ran out, one beat before any peer can judge it
         * stale (cetrafs_sb_lease_secs()), and I/O it had already
         * queued is the advisory fence's known residue. That holds
         * without CAW too, where the peer is a successor the gate
         * admitted once the row looked dead: the lease is armed on every
         * mount (audit N4, review E1 -- which found the row
         * otherwise kept busy for good, since nothing clears it;
         * tests/kernel/scrub_stale_row_frees.sh). */
        if (!stale)
            *busy = true;
    }
    return 0;
}

/*
 * TEST ONLY: pause inside mark-offline, between reading our row and
 * recording the departure.
 *
 * That gap is where a peer's fence_epoch bump used to be lost: the row
 * was written back whole from the copy read before it. The window is
 * microseconds wide in production, which is why the blind write
 * survived review -- and why a test needs it held open. See
 * tests/kernel/node_offline_fence.sh.
 */
static unsigned int cetrafs_node_offline_delay_ms;
cetrafs_test_param(node_offline_delay_ms, cetrafs_node_offline_delay_ms, uint, 0644);
MODULE_PARM_DESC(node_offline_delay_ms, "TEST ONLY: pause inside mark-offline before recording the departure");

/*
 * Clean unmount (or a later-failing mount attempt after registration
 * already succeeded -- see fs.c's cetrafs_free_sb_info()) signals that
 * this node is deliberately leaving, so a peer doesn't have to wait out
 * the full CETRAFS_NODE_STALE_SECS heartbeat timeout before reclaiming
 * this node's ZGs/locks -- caught via a real two-node report: after
 * unmounting one node, its row kept reading state=REGISTERED, stale=no
 * for the whole timeout window, exactly as if it had merely gone quiet
 * rather than actually left.
 *
 * An earlier version of this function freed the row outright (state ->
 * FREE), which is wrong: this node's own re-attach on its *next* mount
 * (cetrafs_node_register()'s pass 1) depends on finding this exact row
 * still REGISTERED under its UUID. Freeing it here would make every
 * ordinary unmount/remount cycle -- not just a genuine departure --
 * cost this node its own identity and (via owner_node_id on every ZG it
 * owns) its own ZG ownership, indistinguishable from a crash. Caught by
 * tests/mount_test.sh's own remount-reattach check before this ever
 * shipped.
 *
 * Instead, this records departure = CLEAN -- which
 * cetrafs_node_is_stale() reads before anything else for a REGISTERED
 * row -- so staleness reads as immediate to every peer without
 * disturbing state/node_uuid/hb_seq at all: zonegroup.c's reclaim and lock.c's
 * lazy reclaim both see this node's former claims as free for the
 * taking right away, no explicit per-ZG/per-lock release needed (the
 * existing stale-owner reclaim path already handles "owner_node_id
 * points at a stale row", and now it fires immediately instead of
 * after a timeout). The next real mount re-attaches to this same row
 * exactly as before and sets departure back to NONE.
 *
 * No PR lock here, matching cetrafs_node_renew_heartbeat()'s reasoning:
 * this is our own row, already confirmed REGISTERED to us, and nobody
 * else should be concurrently writing to it. The read-back afterward is
 * still worth doing (same "never trust a write silently" posture as
 * everywhere else in this codebase), but a mismatch here means real
 * corruption, not a lost race against another node.
 */
int cetrafs_node_mark_offline(struct super_block *sb, u32 my_node_id)
{
    cetrafs_node_entry_t ne, check;
    int ret;

    ret = cetrafs_read_node_entry(sb, my_node_id, &ne);
    if (ret)
        return ret;

    if (cetrafs_le32(ne.state) != CETRAFS_NODE_STATE_REGISTERED) {
        pr_err("node mark-offline: row %u is not REGISTERED (state=%u)\n", my_node_id, cetrafs_le32(ne.state));
        return -EINVAL;
    }

    if (cetrafs_node_offline_delay_ms)
        msleep(cetrafs_node_offline_delay_ms); /* test-only; see the parameter */

    /* One CAS of the row's own sector -- see cetrafs_node_depart_mutate().
     * Renewal has always done it this way; this path blind-wrote the
     * whole row and could revert a peer's fence_epoch bump. */
    {
        struct cetrafs_node_depart_ctx dctx = {.my_incarnation = cetrafs_sb_incarnation(sb),
                                               .expect_epoch = cetrafs_sb_get_fence_epoch(sb)};

        ret = cetrafs_sb_get_node_uuid(sb, dctx.my_uuid);
        if (ret)
            return ret;
        ret = cetrafs_cas_record(sb, cetrafs_node_row_lba(sb, my_node_id), cetrafs_node_depart_mutate, &dctx);
        if (ret < 0)
            return ret;
        if (dctx.fenced) {
            pr_err("node mark-offline: row %u was fenced by a peer -- not recording a clean departure\n",
                   my_node_id);
            return -EIO;
        }
    }

    ret = cetrafs_read_node_entry(sb, my_node_id, &check);
    if (ret)
        return ret;

    if (cetrafs_le32(check.departure) == CETRAFS_NODE_DEPART_NONE) {
        pr_err("node mark-offline: row %u didn't read back with its departure recorded\n", my_node_id);
        return -EIO;
    }

    pr_info("node mark-offline: row %u recorded as departed, now immediately reclaimable by a peer\n", my_node_id);
    return 0;
}

/*
 * Is Node Registry row 'node_id' stale -- either not a live claim at
 * all, or REGISTERED but its heartbeat hasn't been renewed in over
 * CETRAFS_NODE_STALE_SECS? Used by zonegroup.c (periodic ZG reclaim)
 * and lock.c (lazy, at-open-time file-lock reclaim) to tell "this
 * node's claim is just old" apart from "this node is gone, its claims
 * are up for grabs" -- the entire basis for an earlier phase's
 * timeout-based reclaim.
 *
 * This is advisory, not a guarantee: a node that's merely slow (GC
 * pause, scheduling jitter, a saturated disk) rather than actually dead
 * looks identical to a crashed one here, and reclaiming its ZG/lock
 * while it's still alive and still writing is a genuine split-brain
 * risk this function cannot rule out by itself. The atomic
 * compare-and-swap makes the *moment* of reclaiming a ZG safe (same as
 * any other claim), but doesn't fence the original owner's *ongoing*
 * writes to blocks it still believes are its own; true safety against a
 * false-positive stale reading needs real node fencing, which is the
 * cluster manager's job, not the filesystem's (see docs/LOCKING.md).
 */
/*
 * How long a peer's hb_seq may sit unchanged before we call it dead:
 * the default for mounts made after a write, so a site whose multipath
 * queues I/O longer than the default window can raise it persistently
 * (modprobe.d, README). The suites also use it to compress timing. A
 * mount takes it clamped to 3..240 s and to at least three heartbeat
 * intervals (cetrafs_param_stale_secs()). Too small and an ordinarily
 * slow node gets reclaimed out from under itself -- the controls file
 * keeps a live change within 15..240.
 */
unsigned int cetrafs_stale_secs = CETRAFS_NODE_STALE_SECS;

/* TEST ONLY: a stale_secs above CETRAFS_STALE_MAX_SECS is accepted, as
 * before audit BM-41 (tests/kernel/stale_param_bound.sh). */
bool cetrafs_stale_param_unbounded;
cetrafs_test_param(stale_param_unbounded, cetrafs_stale_param_unbounded, bool, 0644);
MODULE_PARM_DESC(stale_param_unbounded, "TEST ONLY: the stale_secs parameter accepts values above 240");

/*
 * Above CETRAFS_STALE_MAX_SECS a window is one no peer honours: a row
 * advertising it reads as illegal and is watched for four of its beats
 * instead, and the lease, sized from what peers will wait, shrinks with
 * it -- 300 configured, 45 s of lease, and "stale_secs: 300" everywhere
 * (audit BM-41). Refused, so a modprobe.d line saying it
 * fails the load rather than the cluster.
 */
static int cetrafs_stale_secs_set(const char *val, const struct kernel_param *kp)
{
    unsigned int v;
    int ret = kstrtouint(val, 0, &v);

    if (ret)
        return ret;
    if (v > CETRAFS_STALE_MAX_SECS && !READ_ONCE(cetrafs_stale_param_unbounded)) {
        pr_err("stale_secs=%u refused: peers honour a window of at most %u s\n", v, CETRAFS_STALE_MAX_SECS);
        return -EINVAL;
    }
    return param_set_uint(val, kp);
}
static const struct kernel_param_ops cetrafs_stale_secs_ops = {.set = cetrafs_stale_secs_set, .get = param_get_uint};
module_param_cb(stale_secs, &cetrafs_stale_secs_ops, &cetrafs_stale_secs, 0644);
MODULE_PARM_DESC(stale_secs,
                 "seconds a peer may stall before it is treated as dead, for mounts made after a write (default 120; "
                 "at most 240, and at least 3 heartbeats). The controls file sets it per mount within 15..240");

/* TEST ONLY: make the no-CAW mount gate's live-peer check report a live
 * foreign peer unconditionally, skipping the heartbeat watch. On the loop
 * harness a userspace beater's writes race the kernel's uncached reads, so
 * "a peer is alive" cannot be simulated reliably through the registry; this
 * forces the verdict so nocaw_mount_gate.sh can assert deterministically
 * that a refused mount claims no row. Off in production. */
static bool cetrafs_nocaw_force_live_peer;
cetrafs_test_param(nocaw_force_live_peer, cetrafs_nocaw_force_live_peer, bool, 0644);
MODULE_PARM_DESC(nocaw_force_live_peer, "TEST ONLY: no-CAW gate always sees a live peer");

/* TEST ONLY: force the observed cluster file-lock mode, -1 = off (real
 * scan). See cetrafs_node_cluster_file_lock_mode(). */
static int cetrafs_force_cluster_flock_mode = -1;
cetrafs_test_param(force_cluster_flock_mode, cetrafs_force_cluster_flock_mode, int, 0644);
MODULE_PARM_DESC(force_cluster_flock_mode,
                 "TEST ONLY: force cluster file-lock mode (0 unset,1 on,2 off; -1 real scan)");

/* TEST ONLY: force the post-registration mode-conflict re-scan to report a
 * conflict, so the simultaneous-mount unwind can be exercised single-node
 * (a real divergent peer cannot be made to appear on a loop device). See
 * cetrafs_node_file_lock_mode_conflict(). */
static bool cetrafs_force_mode_conflict;
cetrafs_test_param(force_mode_conflict, cetrafs_force_mode_conflict, bool, 0644);
MODULE_PARM_DESC(force_mode_conflict, "TEST ONLY: post-registration mode re-scan always reports a conflict");

/* TEST ONLY: make the post-registration no-CAW single-mounter re-check
 * (cetrafs_node_single_mounter_conflict()) report a live foreign row
 * unconditionally. Two nodes genuinely racing one mount cannot be simulated
 * on the single-node loop harness, so this forces the lost-race verdict to
 * prove the re-check refuses, unwinds, and leaves the volume mountable.
 * Off in production. */
static bool cetrafs_nocaw_force_postreg_peer;
cetrafs_test_param(nocaw_force_postreg_peer, cetrafs_nocaw_force_postreg_peer, bool, 0644);
MODULE_PARM_DESC(nocaw_force_postreg_peer, "TEST ONLY: no-CAW post-registration re-check always sees a live peer");

/*
 * Is any OTHER node currently mounted on this volume?
 *
 * This is the no-CAW mount gate's question (fs.c). A device with no
 * atomic COMPARE AND WRITE has no cross-node mutual exclusion at all,
 * so it can only ever have one mounter, and the mount is refused if
 * there already is one.
 *
 * It replaced "does any other node own a Zone Group?", which was the
 * wrong question in three separate ways:
 *
 *   1. A mounted node need own no Zone Group at all. A read-only mount
 *      claims none by design (it still registers, heartbeats and
 *      publishes read-presence bits -- all writes, all needing the
 *      atomicity this device does not have), and was therefore
 *      completely invisible to a ZG scan.
 *   2. The window it waited was the OBSERVER's stale_secs, which says
 *      how long we are willing to wait and nothing about how often the
 *      peer actually beats -- P17's finding, fixed in
 *      cetrafs_node_is_stale() and not here, because the enumeration
 *      was by function rather than by property. A peer beating slower
 *      than our window reads as dead, and the gate then admits a SECOND
 *      mounter to a volume with no cross-node atomicity: precisely the
 *      catastrophe it exists to prevent.
 *   3. It probed one owner at a time, sleeping a whole window for each,
 *      so a volume whose Zone Groups were owned by several crashed
 *      nodes cost one window per ZG -- minutes of apparently-hung mount,
 *      a failure mode this project has already been bitten by once.
 *
 * So: one snapshot of every row, one sleep, one re-read. The window is
 * floored at four of the slowest candidate's own advertised beats
 * (hb_interval_secs; a row advertising 0 predates the field and
 * contributes nothing, falling back to our stale_secs).
 *
 * BLOCKING, unlike every other staleness check here: it runs during
 * fill_super, before this mount has observed a single peer heartbeat,
 * so the ordinary progress-based test has no history and would have to
 * answer "alive" -- refusing the mount forever after a peer crashed.
 * Every other caller can simply try again on a later heartbeat tick; a
 * mount cannot.
 */
/* Parse this node's stable machine UUID into raw 16-byte form -- the same
 * value cetrafs_node_register() claims a row with. Hoisted so fs.c's no-CAW
 * mount gate can identify a live FOREIGN peer (any UUID but ours) and refuse
 * BEFORE this node writes anything -- a device with no atomic CAW must not
 * register (a cross-node write) only to then discover it may not mount. */
int cetrafs_node_my_uuid(u8 out[CETRAFS_NODE_UUID_LEN])
{
    char buf[UUID_STRING_LEN + 1];
    const char *uuid_str = get_stable_machine_uuid(buf);
    uuid_t my_uuid;
    int ret;

    if (!uuid_str)
        return -EIO;
    ret = uuid_parse(uuid_str, &my_uuid);
    if (ret)
        return ret;
    memcpy(out, my_uuid.b, CETRAFS_NODE_UUID_LEN);
    return 0;
}

/* Excludes this node's own row(s) by UUID, not by row index: the no-CAW
 * mount gate calls this BEFORE registration, when this node has no row index
 * yet, so "self" can only be told by UUID. (The post-registration caller
 * passes its own UUID too, which excludes the row it just claimed just the
 * same.) */
/*
 * Reap the claim of a repairer judged dead: put back the row it
 * borrowed, or free the row. Without this a killed `fsck -r` or growfs
 * left its row in REPAIR for good -- not a claim (it no longer moves),
 * but never anything else either: on a full registry the borrowed
 * node could not mount again, and only mkfs cleared it.
 *
 * Only while the row is still exactly the claim that was watched (REPAIR,
 * same hb_seq, same per-claim nonce in node_uuid): a repairer that came
 * back and renewed keeps its claim, and so does a NEW claim whose
 * counter restarted at the watched value.
 * One that comes back after this finds its row taken and stops
 * (cetrafs_repair_lost in the tools).
 */
struct cetrafs_node_reap_ctx {
    struct cetrafs_row_mark judged; /* the claim as watched: beat and per-claim nonce */
    bool restored;              /* out: the borrowed row was put back */
    cetrafs_node_entry_t saved; /* out: what was put back */
};

/*
 * The displaced row is read from the very image being swapped: it lives
 * inside the CAS sector (CETRAFS_REPAIR_SAVED_OFF), so what is restored
 * is exactly what the claim saved, with nothing between the look and
 * the swap.
 */
static int cetrafs_node_reap_mutate(void *image, unsigned int len, void *priv)
{
    struct cetrafs_node_reap_ctx *ctx = priv;
    cetrafs_node_entry_t ne;

    ctx->restored = false;
    if (len < CETRAFS_REPAIR_SAVED_OFF + sizeof(ctx->saved))
        return -EINVAL;
    memcpy(&ne, image, sizeof(ne));
    if (cetrafs_le32(ne.state) != CETRAFS_NODE_STATE_REPAIR || !cetrafs_row_mark_same(&ctx->judged, &ne))
        return -EEXIST;
    memcpy(&ctx->saved, (u8 *) image + CETRAFS_REPAIR_SAVED_OFF, sizeof(ctx->saved));
    memset(image, 0, len);
    if (cetrafs_le32(ctx->saved.state) == CETRAFS_NODE_STATE_REGISTERED &&
        cetrafs_node_crc_ok(&ctx->saved)) {
        memcpy(image, &ctx->saved, sizeof(ctx->saved)); /* its own checksum, verified just now */
        ctx->restored = true;
    }
    return 0;
}

struct cetrafs_node_repair_renew_ctx {
    const u8 *nonce;
    const char *label;
    bool lost; /* out: the row is not that claim (a >0 mutate return is flattened) */
};

/* Renew a tool's repair claim on its behalf: only the claim with this
 * nonce and label, and only over a row that verifies. The rest of the
 * region -- the borrowed row kept at CETRAFS_REPAIR_SAVED_OFF -- is left
 * exactly as it is, as the tool's own renewal leaves it. */
static int cetrafs_node_repair_renew_mutate(void *image, unsigned int len, void *priv)
{
    struct cetrafs_node_repair_renew_ctx *ctx = priv;
    cetrafs_node_entry_t ne;

    (void) len;
    memcpy(&ne, image, sizeof(ne));
    ctx->lost = false;
    if (cetrafs_le32(ne.state) != CETRAFS_NODE_STATE_REPAIR ||
        strncmp(ne.label, ctx->label, sizeof(ne.label)) || memcmp(ne.node_uuid, ctx->nonce, sizeof(ne.node_uuid))) {
        ctx->lost = true;
        return 1; /* write nothing */
    }
    if (!cetrafs_node_image_ok(&ne))
        return -EUCLEAN;
    ne.hb_seq = cetrafs_cpu_to_le64(cetrafs_le64(ne.hb_seq) + 1);
    ne.last_seen = cetrafs_cpu_to_le64(ktime_get_real_seconds());
    ne.checksum = cetrafs_cpu_to_le64(cetrafs_node_crc(&ne));
    memcpy(image, &ne, sizeof(ne));
    return 0;
}

/*
 * Renew the repair claim on row 'row' -- REPAIR, labelled 'label',
 * carrying 'nonce' -- as its tool's own timer does (hb_seq + 1). For a
 * tool blocked in an ioctl that writes on its behalf: its SIGALRM
 * renewals cannot run until the ioctl returns, so a long one let a
 * watcher call the claim dead and reap it while the kernel went on
 * writing under it. The check and the renewal are one swap, so a 0
 * here means the claim was ours AND no watcher can call it dead for a
 * whole watch window from now. 0 renewed, -EBUSY not that claim,
 * other: the swap failed.
 */
int cetrafs_node_repair_claim_renew(struct super_block *sb, u32 row, const u8 *nonce, const char *label)
{
    struct cetrafs_node_repair_renew_ctx ctx = {.nonce = nonce, .label = label};
    u64 lba = cetrafs_node_row_lba(sb, row);
    int ret;

    if (!lba)
        return -EBUSY;
    ret = cetrafs_cas_record(sb, lba, cetrafs_node_repair_renew_mutate, &ctx);
    if (!ret && ctx.lost)
        return -EBUSY;
    return ret;
}

static void cetrafs_node_reap_repair_claim(struct super_block *sb, u32 idx, const struct cetrafs_row_mark *judged)
{
    u64 lba = cetrafs_node_row_lba(sb, idx);
    struct cetrafs_node_reap_ctx ctx = {.judged = *judged};
    int ret;

    if (!lba)
        return;
    ret = cetrafs_cas_record(sb, lba, cetrafs_node_reap_mutate, &ctx);
    if (ret)
        pr_warn("node registry: the dead repair claim on row %u could not be reaped (%d)\n", idx, ret);
    else if (ctx.restored)
        pr_warn("node registry: reaped the dead repair claim on row %u and gave the row back to the node it "
                "borrowed it from (%*pE)\n",
                idx, (int) strnlen(ctx.saved.label, sizeof(ctx.saved.label)), ctx.saved.label);
    else
        pr_warn("node registry: reaped the dead repair claim on row %u -- the row is free again\n", idx);
}

/*
 * Is an offline repairer holding this volume?
 *
 * `fsck -r` and growfs refuse to touch a volume a node has mounted, but
 * nothing stopped a node mounting halfway through a repair: the
 * repairer claimed nothing a mount could see, and a repair pass is
 * minutes of blind full-block writes to the inode table, the bitmaps
 * and the dirent blocks. The tools now hold a registry row in
 * CETRAFS_NODE_STATE_REPAIR for the duration, which this reports and
 * fill_super() refuses to mount past.
 *
 * A LEASE, not a flag: the repairer renews hb_seq on a timer, so a
 * repairer that was killed stops blocking the volume as soon as a probe
 * sees its row stand still. A row whose checksum does not verify after
 * cetrafs_read_node_entry()'s retries is returned as an error here, and
 * both callers refuse the mount on it: a repairer's row read bad can
 * never let a mount through (tests/kernel/repair_claim_bad_row.sh).
 *
 * Fails CLOSED on every read error, and on a registry size the mount
 * would have refused: not being able to read the registry is not the
 * same as there being no repairer in it.
 */
int cetrafs_node_repair_claim_exists(struct super_block *sb, bool *out_exists, char *out_label, size_t label_sz)
{
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    cetrafs_node_entry_t ne;
    struct cetrafs_row_watch *before;
    u32 count, idx, claims = 0, window, waited;
    int ret = 0;

    *out_exists = false;
    if (!raw_sb)
        return -EIO;
    count = cetrafs_le32(raw_sb->node_table_count);
    if (!count || count > CETRAFS_MAX_READER_NODES)
        return -EUCLEAN; /* the mount refuses this registry; never "no repairer" */
    before = kcalloc(count, sizeof(*before), GFP_KERNEL);
    if (!before)
        return -ENOMEM;

    /*
     * Live is decided by WATCHING hb_seq, which a repairer renews on a
     * timer (CETRAFS_REPAIR_RENEW_SECS), never by comparing last_seen
     * with this node's clock. That comparison let a node whose clock ran
     * ahead of the repairer's by more than the staleness window mount in
     * the middle of a repair, and kept a dead repairer's claim blocking
     * every mount for as long as its last_seen lay in our future. The
     * wait is paid only when a claim exists at all.
     */
    for (idx = 0; idx < count; idx++) {
        int r = cetrafs_node_get_entry(sb, idx, &ne);

        if (r) {
            ret = r;
            goto out; /* cannot verify -- a bad row may be a repairer's: see the contract above */
        }
        if (cetrafs_le32(ne.state) != CETRAFS_NODE_STATE_REPAIR)
            continue;
        before[idx].watched = true;
        cetrafs_row_mark_of(&before[idx].mark, &ne);
        claims++;
    }
    if (!claims)
        goto out;

    /*
     * How long: the NODE stale window, not three renewals. The renewal
     * is a pwrite + fdatasync from a timer in the tool, queued behind
     * the same multipath no_path_retry as a node's heartbeat (see
     * CETRAFS_NODE_STALE_SECS) -- so a repairer whose host lost its
     * paths for 15..90 s used to be judged dead by a mounting node on a
     * healthy host, which then mounted while the repair's blind writes
     * were still queued to land. A claim that moves is live and ends the
     * watch at once; only a dead claim costs the whole window, and only
     * while it is on the device.
     */
    window = max_t(u32, cetrafs_sb_stale_secs(sb), CETRAFS_REPAIR_PROBE_SECS);
    pr_info("a repair claim is registered on this volume -- watching it up to %us to see whether its repairer is "
            "alive\n",
            window);
    for (waited = 0; waited < window && !*out_exists; waited++) {
        if (cetrafs_node_watch_sleep(1000)) {
            ret = -EINTR;
            goto out;
        }
        for (idx = 0; idx < count; idx++) {
            if (!before[idx].watched)
                continue;
            int r = cetrafs_node_get_entry(sb, idx, &ne);

            /* Any error, as above: a claim read bad for the rest of the
             * window must not end it judged dead and the mount let in. */
            if (r) {
                ret = r;
                goto out;
            }
            if (cetrafs_le32(ne.state) != CETRAFS_NODE_STATE_REPAIR) {
                before[idx].watched = false; /* released */
                continue;
            }
            if (cetrafs_row_mark_same(&before[idx].mark, &ne))
                continue; /* not renewed yet, and still the same claim */
            if (out_label && label_sz) {
                strscpy(out_label, ne.label, min(label_sz, sizeof(ne.label)));
                out_label[label_sz - 1] = 0;
            }
            *out_exists = true;
            break;
        }
    }
    /* Watched for the whole window and never moved: dead. Give the row
     * back rather than leave it REPAIR forever. */
    if (!ret && !*out_exists)
        for (idx = 0; idx < count; idx++)
            if (before[idx].watched)
                cetrafs_node_reap_repair_claim(sb, idx, &before[idx].mark);
out:
    kfree(before);
    return ret;
}

/* TEST ONLY: pause between the no-CAW gate's last re-read of a row and
 * its fence (tests/kernel/nocaw_fence_incarnation.sh). */
static unsigned int cetrafs_nocaw_fence_stall_ms;
cetrafs_test_param(nocaw_fence_stall_ms, cetrafs_nocaw_fence_stall_ms, uint, 0644);
MODULE_PARM_DESC(nocaw_fence_stall_ms, "TEST ONLY: pause before the no-CAW mount gate fences a row it judged dead");

/* TEST ONLY: the no-CAW gate's fence of a row it judged dead fails. */
static bool cetrafs_nocaw_gate_fence_fail;
cetrafs_test_param(nocaw_gate_fence_fail, cetrafs_nocaw_gate_fence_fail, bool, 0644);
MODULE_PARM_DESC(nocaw_gate_fence_fail, "TEST ONLY: the no-CAW mount gate cannot revoke a dead row's lease");

int cetrafs_node_live_peer_exists(struct super_block *sb, const u8 *my_uuid, bool *out_exists)
{
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    cetrafs_node_entry_t ne;
    struct cetrafs_row_watch *before;
    u32 count, idx, candidates = 0, window = cetrafs_sb_stale_secs(sb);
    int ret = 0;

    *out_exists = false;
    if (!raw_sb)
        return -EINVAL;

    if (cetrafs_nocaw_force_live_peer) { /* test knob, see its MODULE_PARM_DESC */
        *out_exists = true;
        return 0;
    }

    count = le32_to_cpu(raw_sb->node_table_count);
    before = kcalloc(count, sizeof(*before), GFP_KERNEL);
    if (!before)
        return -ENOMEM;

    /* Snapshot. A row that is FREE, or REGISTERED with a recorded departure
     * (the clean-departure sentinel), is nobody -- no sleep needed for
     * it and no chance of it waking up during one. */
    for (idx = 0; idx < count; idx++) {
        ret = cetrafs_read_node_entry(sb, idx, &ne);
        if (ret)
            goto out;
        if (cetrafs_le32(ne.state) != CETRAFS_NODE_STATE_REGISTERED || cetrafs_le32(ne.departure) != CETRAFS_NODE_DEPART_NONE)
            continue;
        /* Our OWN row (a prior incarnation of this node) is not a peer.
         * A departed own row is already skipped (departure != NONE);
         * this excludes an own row still REGISTERED after our own crash,
         * within the stale window -- which a remount must not refuse
         * itself over. */
        if (my_uuid && !memcmp(ne.node_uuid, my_uuid, CETRAFS_NODE_UUID_LEN))
            continue;
        before[idx].watched = true;
        cetrafs_row_mark_of(&before[idx].mark, &ne);
        candidates++;
        window = cetrafs_row_stale_window(sb, &ne, window);
    }

    if (!candidates)
        goto out;

    pr_info(
        "waiting %us to see whether %u other node(s) are still heartbeating "
        "(this device has no atomic CAW, so only one node may mount it)\n",
        window, candidates);
    /* Killable: an operator giving up on a mount that waits out a dead
     * peer's window must be able to, as every other registry watch
     * allows -- ssleep() held the mount for all of it (audit
     * L6). A mount stopped here concludes nothing about the peers. */
    {
        unsigned long until = jiffies + (unsigned long) window * HZ;

        while (time_before(jiffies, until)) {
            if (fatal_signal_pending(current)) {
                pr_info("mount: interrupted while watching for live peers -- not mounting\n");
                ret = -EINTR;
                goto out;
            }
            /* Killable, not interruptible: a pending NON-fatal signal makes
             * msleep_interruptible() return at once, and with it still
             * pending the loop spins in the kernel, beating on every pass,
             * for the rest of the window (audit C7; journal.c's claim wait
             * is the same fix). The fatal check above is the exit. */
            schedule_timeout_killable(
                msecs_to_jiffies(min_t(unsigned long, 500, jiffies_to_msecs(until - jiffies) + 1)));
            /* Beat while we watch (audit N1): a peer watching
             * US over the same window must see this row move, or two
             * mounters each judge the other dead. A no-op before this
             * mount has a row. */
            ret = cetrafs_sb_mount_beat(sb);
            if (ret)
                goto out;
        }
    }

    for (idx = 0; idx < count; idx++) {
        if (!before[idx].watched)
            continue;
        ret = cetrafs_read_node_entry(sb, idx, &ne);
        if (ret)
            goto out;
        if (cetrafs_le32(ne.state) != CETRAFS_NODE_STATE_REGISTERED || cetrafs_le32(ne.departure) != CETRAFS_NODE_DEPART_NONE)
            continue; /* left, or was freed, while we watched */
        /* Moved, or another holder (a re-registration restarts hb_seq
         * and can reach the watched value again): alive either way. */
        if (!cetrafs_row_mark_same(&before[idx].mark, &ne)) {
            pr_err("node %u is alive and mounted on this volume\n", idx);
            *out_exists = true;
            break;
        }
        /* Concluded dead, after actually watching it for a window --
         * which is a reclaim-grade verdict on a volume only one node may
         * mount, so it fences the peer exactly as every other reclaim
         * path does, and records the verdict so the next mount does not
         * have to watch all over again. Without this a single crashed
         * peer costs every later mount of the volume a full window,
         * forever: nothing else ever clears that row.
         *
         * A fence that fails refuses the mount (audit N3).
         * On a volume with no atomic CAW the revoked lease is the only
         * thing a stalled peer that resumes will see -- no lease of its
         * own runs out on such a volume -- so a mount that went ahead
         * unfenced would write beside it. */
        /* Bound to the row this watch judged: a node re-attaching
         * between the re-read above and this fence moves it on, and
         * marking THAT incarnation departed let it keep writing until
         * its next tick while this mount went ahead (audit
         * L8). The fence then writes nothing, and this mount refuses. */
        {
            struct cetrafs_row_mark judged;
            int fret;

            cetrafs_row_mark_of(&judged, &ne);

            if (READ_ONCE(cetrafs_nocaw_fence_stall_ms))
                msleep(READ_ONCE(cetrafs_nocaw_fence_stall_ms)); /* TEST ONLY */
            fret = READ_ONCE(cetrafs_nocaw_gate_fence_fail)
                       ? -EIO
                       : cetrafs_node_fence_peer_full(sb, idx, "this volume (no atomic CAW: one mounter only)",
                                                      CETRAFS_FENCE_NOCAW_MOUNT, true, true, &judged, 0);
            if (fret == -EBUSY) {
                pr_err("node %u came back while this mount watched it -- it is alive and mounted on this volume\n",
                       idx);
                *out_exists = true;
                break;
            }
            if (fret) {
                pr_err("node %u looks dead but its lease could not be revoked (%d) -- not mounting beside it\n",
                       idx, fret);
                ret = fret;
                goto out;
            }
        }
    }

out:
    kfree(before);
    return ret;
}

/*
 * Call 'visit' for every LIVE foreign Node Registry row that 'wants'
 * selects: REGISTERED, no recorded departure (departure == NONE), not ours
 * (by UUID -- a caller may have no row index yet, and excluding by UUID
 * also skips the row it just claimed), and PROVEN live by its hb_seq
 * moving while we watch.
 *
 * Proven, not assumed (audit M5). These run at mount, where
 * the staleness watch has no history: its first sample of any row
 * answers "alive", and a refused mount frees it, so a row left by a node
 * that crashed read as live on every retry, forever -- a crashed no-CAW
 * node blocked every CAW mount, a crashed lock-on cluster refused
 * nofilelock for good, a crashed nofilelock one silently handed its mode
 * to the next default mount. So each wanted row is watched for the
 * window the mount gate uses (our stale_secs, floored at four of the
 * row's own beats): a live node beats within one interval and is
 * visited then; one that never moves is dead and imposes nothing. Only
 * rows the caller's decision depends on are watched, so a healthy
 * cluster pays at most one peer interval, and usually nothing.
 *
 * 'visit' returns 0 to keep going, >0 to stop (not an error), <0 to
 * abort with that error -- the same contract as dir.c's dirent walker.
 */
/* TEST ONLY: the file-lock-mode election skips a silent peer without
 * fencing it, as before audit N-58. */
static bool cetrafs_election_silent_unfenced;
cetrafs_test_param(election_silent_unfenced, cetrafs_election_silent_unfenced, bool, 0644);
MODULE_PARM_DESC(election_silent_unfenced, "TEST ONLY: the file-lock-mode election skips a silent peer unfenced");

/*
 * The file-lock-mode election's verdict on a peer it judged dead. Skipped
 * and nothing more, a peer that was only stalled -- paused, partitioned --
 * resumed in the mode the cluster had left: lock ON beside a cluster
 * that went OFF, until a reclaim happened to bump its epoch (audit
 * N-58). The verdict is published as the no-CAW gate's is:
 * its lease revoked and its departure recorded DEAD, so it fences itself
 * on its next tick. Bound to the row as judged: one that came back is
 * alive (1). <0: the fence failed, and the election cannot lead.
 */
static int cetrafs_election_fence_silent(struct super_block *sb, u32 idx, const struct cetrafs_row_mark *judged)
{
    int ret;

    if (READ_ONCE(cetrafs_election_silent_unfenced))
        return 0;
    ret = cetrafs_node_fence_peer_full(sb, idx, "nothing: it fell silent while a mount elected the file-lock mode",
                                       CETRAFS_FENCE_RECLAIM, true, true, judged, 0);
    if (ret == -EBUSY)
        return 1;
    if (ret)
        pr_err("node %u looks dead but its lease could not be revoked (%d) -- not electing the file-lock mode "
               "beside it\n",
               idx, ret);
    return ret;
}

/* A read-only mount follows the cluster's mode and never sets it (BM-42):
 * it has no verdict to publish, and writes nothing for one. */
static bool cetrafs_election_publishes(struct super_block *sb)
{
    return !sb_rdonly(sb) && !bdev_read_only(sb->s_bdev);
}

/* fence_silent: a row judged dead is fenced (cetrafs_election_fence_silent())
 * -- the callers whose answer is a verdict the cluster then runs under. */
static int cetrafs_for_each_live_peer(struct super_block *sb,
                                      const u8 *my_uuid,
                                      bool (*wants)(const cetrafs_node_entry_t *ne, void *priv),
                                      int (*visit)(u32 idx, const cetrafs_node_entry_t *ne, void *priv),
                                      void *priv, bool fence_silent)
{
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    cetrafs_node_entry_t ne;
    u32 count, idx, candidates = 0, window = cetrafs_sb_stale_secs(sb);
    unsigned long deadline;
    /* The row as watched, and whether it still is a candidate. The whole
     * mark, not hb_seq alone: a row re-claimed by another machine restarts
     * hb_seq, so an equal hb_seq can read "has not moved" over a row that
     * changed hands (audit C9). */
    struct cetrafs_row_mark *seq;
    bool *watching;
    /* Our own rows left uncleanly, watched for silence alongside: the
     * registration's re-attach then has the verdict and does not watch
     * them a window of its own (BM-22). The window each needs is the
     * re-attach's own, cetrafs_node_row_quiet(). Never visited. */
    u32 *own_need;
    int ret = 0;

    if (!raw_sb)
        return -EINVAL;

    count = le32_to_cpu(raw_sb->node_table_count);
    seq = kcalloc(count, sizeof(*seq), GFP_KERNEL);
    watching = kcalloc(count, sizeof(*watching), GFP_KERNEL);
    own_need = kcalloc(count, sizeof(*own_need), GFP_KERNEL);
    if (!seq || !watching || !own_need) {
        kfree(seq);
        kfree(watching);
        kfree(own_need);
        return -ENOMEM;
    }

    for (idx = 0; idx < count; idx++) {
        ret = cetrafs_read_node_entry(sb, idx, &ne);
        if (ret)
            goto out;
        if (cetrafs_le32(ne.state) != CETRAFS_NODE_STATE_REGISTERED)
            continue; /* FREE */
        if (my_uuid && !memcmp(ne.node_uuid, my_uuid, CETRAFS_NODE_UUID_LEN)) {
            /* our own row / a prior incarnation of us: never a peer */
            if (cetrafs_le32(ne.departure) != CETRAFS_NODE_DEPART_CLEAN && !cetrafs_sb_row_silent(sb, idx, &ne)) {
                u32 pi = min_t(u32, cetrafs_le32(ne.hb_interval_secs), CETRAFS_HB_INTERVAL_MAX_SECS);

                cetrafs_row_mark_of(&seq[idx], &ne);
                own_need[idx] = max_t(u32, cetrafs_row_stale_window(sb, &ne, cetrafs_sb_stale_secs(sb)),
                                      4 * (pi ? pi : CETRAFS_HEARTBEAT_INTERVAL_SECS));
            }
            continue;
        }
        if (cetrafs_le32(ne.departure) != CETRAFS_NODE_DEPART_NONE)
            continue; /* departed */
        if (wants && !wants(&ne, priv))
            continue; /* the caller's answer does not depend on it */
        /* Watched stand still already by this mount, and still at that
         * mark: dead, and not watched again (BM-22) -- fenced first when
         * the caller publishes a verdict. One that came back meanwhile is
         * watched as any other. */
        if (cetrafs_sb_row_silent(sb, idx, &ne)) {
            struct cetrafs_row_mark m;
            int f = 0;

            if (fence_silent) {
                cetrafs_row_mark_of(&m, &ne);
                f = cetrafs_election_fence_silent(sb, idx, &m);
            }
            if (f < 0) {
                ret = f;
                goto out;
            }
            if (!f)
                continue;
            ret = cetrafs_read_node_entry(sb, idx, &ne);
            if (ret)
                goto out;
            if (cetrafs_le32(ne.state) != CETRAFS_NODE_STATE_REGISTERED ||
                cetrafs_le32(ne.departure) != CETRAFS_NODE_DEPART_NONE || (wants && !wants(&ne, priv)))
                continue;
        }
        cetrafs_row_mark_of(&seq[idx], &ne);
        watching[idx] = true;
        candidates++;
        window = cetrafs_row_stale_window(sb, &ne, window);
    }
    if (!candidates)
        goto out;

    pr_info("watching %u registry row(s) for up to %us to tell a live node from a dead one\n", candidates, window);
    deadline = jiffies + (unsigned long) window * HZ;
    while (candidates) {
        bool expired;

        msleep(1000);
        if (fatal_signal_pending(current)) {
            ret = -EINTR;
            goto out;
        }
        /* Our own row moves while we watch theirs (N1): every caller
         * runs at mount, before the heartbeat, and a peer running this
         * same watch over our row would otherwise see it stand still for
         * the whole window and judge us dead -- two simultaneous no-CAW
         * mounters both going ahead, an ON and an OFF file-lock mode both
         * passing. */
        ret = cetrafs_sb_mount_beat(sb);
        if (ret)
            goto out;
        expired = time_after_eq(jiffies, deadline);
        for (idx = 0; idx < count; idx++) {
            if (own_need[idx]) {
                /* Our own row: silence only. Moved: a twin, which the
                 * re-attach watches and refuses. Still at its mark after
                 * a window as long as the re-attach's: its verdict. */
                ret = cetrafs_read_node_entry(sb, idx, &ne);
                if (ret)
                    goto out;
                if (!cetrafs_row_mark_same(&seq[idx], &ne))
                    own_need[idx] = 0;
                else if (expired && window >= own_need[idx]) {
                    cetrafs_sb_row_silent_note(sb, idx, &ne);
                    own_need[idx] = 0;
                }
                continue;
            }
            if (!watching[idx] || !candidates)
                continue;
            ret = cetrafs_read_node_entry(sb, idx, &ne);
            if (ret)
                goto out;
            if (cetrafs_le32(ne.state) != CETRAFS_NODE_STATE_REGISTERED || cetrafs_le32(ne.departure) != CETRAFS_NODE_DEPART_NONE) {
                watching[idx] = false; /* left, or was freed, while we watched */
                candidates--;
                continue;
            }
            if (!cetrafs_row_mark_same(&seq[idx], &ne)) {
                watching[idx] = false;
                candidates--;
                if (wants && !wants(&ne, priv))
                    continue; /* changed its answer while we watched */
                ret = visit(idx, &ne, priv);
                if (ret) {
                    ret = ret < 0 ? ret : 0;
                    goto out;
                }
                continue;
            }
            if (expired) {
                /* Watched for the whole window and never moved: dead,
                 * and skipped. Stamped only for a caller that publishes
                 * a verdict (fence_silent: the file-lock-mode election,
                 * whose answer the cluster runs under); the others answer
                 * one mount's question, and the next mount that depends
                 * on this row watches it again. This mount remembers it,
                 * so its own later watches do not watch it again while it
                 * stays at this mark (BM-22). */
                cetrafs_sb_row_silent_note(sb, idx, &ne);
                watching[idx] = false;
                candidates--;
                if (fence_silent) {
                    int f = cetrafs_election_fence_silent(sb, idx, &seq[idx]);

                    if (f < 0) {
                        ret = f;
                        goto out;
                    }
                    if (f > 0) {
                        /* It beat between our last read and the fence:
                         * alive after all, and its answer counts. */
                        ret = cetrafs_read_node_entry(sb, idx, &ne);
                        if (ret)
                            goto out;
                        if (wants && !wants(&ne, priv))
                            continue;
                        ret = visit(idx, &ne, priv);
                        if (ret) {
                            ret = ret < 0 ? ret : 0;
                            goto out;
                        }
                    }
                }
            }
        }
    }
out:
    kfree(seq);
    kfree(watching);
    kfree(own_need);
    return ret;
}

/*
 * The cluster's file-lock mode, as advertised by a LIVE peer -- i.e. the
 * mode the first mounter (the lead) established. Returns the first live
 * foreign peer's file_lock_mode, or CETRAFS_FLOCK_MODE_UNSET if this node
 * is the only one here (so it leads with its own option). A stale (dead or
 * cleanly-departed) peer imposes nothing -- its mode is skipped -- so an
 * empty or all-dead cluster correctly lets the next mounter lead.
 */
static int cetrafs_cluster_mode_visit(u32 idx, const cetrafs_node_entry_t *ne, void *priv)
{
    u32 *out_mode = priv;
    u32 mode = cetrafs_le32(ne->file_lock_mode);

    (void) idx;
    if (mode != CETRAFS_FLOCK_MODE_ON && mode != CETRAFS_FLOCK_MODE_OFF)
        return 0;     /* row predates this field / no opinion */
    *out_mode = mode; /* a live peer: this is the cluster's mode */
    return 1;
}

/* Only a peer whose mode differs from ours changes this mount's answer:
 * leading with our own mode and inheriting the same one are one outcome. */
static bool cetrafs_mode_differs_wants(const cetrafs_node_entry_t *ne, void *priv)
{
    const u32 *my_mode = priv;
    u32 mode = cetrafs_le32(ne->file_lock_mode);

    return (mode == CETRAFS_FLOCK_MODE_ON || mode == CETRAFS_FLOCK_MODE_OFF) && mode != *my_mode;
}

struct cetrafs_cluster_mode_ctx {
    u32 my_mode; /* first: cetrafs_mode_differs_wants() reads it */
    u32 *out_mode;
};

static int cetrafs_cluster_mode_ctx_visit(u32 idx, const cetrafs_node_entry_t *ne, void *priv)
{
    struct cetrafs_cluster_mode_ctx *ctx = priv;

    return cetrafs_cluster_mode_visit(idx, ne, ctx->out_mode);
}

int cetrafs_node_cluster_file_lock_mode(struct super_block *sb, const u8 *my_uuid, u32 my_mode, u32 *out_mode)
{
    struct cetrafs_cluster_mode_ctx ctx = {.my_mode = my_mode, .out_mode = out_mode};

    *out_mode = CETRAFS_FLOCK_MODE_UNSET;

    /* Test knob: on a no-CAW loop device the mount gate refuses a live
     * foreign peer outright, so the "inherit a live peer's mode" branches
     * are only reachable on real CAW hardware (ctest). This forces an
     * observed cluster mode so the inherit/refuse decision in fs.c can be
     * exercised single-node. Same approach as nocaw_force_live_peer. */
    if (cetrafs_force_cluster_flock_mode >= 0) {
        *out_mode = (u32) cetrafs_force_cluster_flock_mode;
        return 0;
    }

    return cetrafs_for_each_live_peer(sb, my_uuid, cetrafs_mode_differs_wants, cetrafs_cluster_mode_ctx_visit, &ctx,
                                      cetrafs_election_publishes(sb));
}

/*
 * Does any LIVE peer run a DIFFERENT file-lock mode than my_mode?
 *
 * The pre-registration inherit/refuse decision reads committed rows BEFORE
 * this node registers, so two nodes mounting at the same instant can each
 * finish their scan before the other's row exists, both conclude "no peer,
 * I lead", and come up with divergent modes -- exactly the mixed cluster
 * the inherit is meant to prevent. This is the post-REGISTRATION re-check
 * that closes that window: by now our own row is committed, so a peer that
 * raced us is visible, and if it disagrees we lost the race and refuse the
 * mount rather than run divergent. Scans ALL live peers (not just the
 * first), since a 3+-node simultaneous start could have one agree and
 * another disagree. Excludes our own row(s) by UUID.
 */
struct cetrafs_mode_conflict_ctx {
    u32 my_mode; /* first: cetrafs_mode_differs_wants() reads it */
    bool conflict;
};

static int cetrafs_mode_conflict_visit(u32 idx, const cetrafs_node_entry_t *ne, void *priv)
{
    struct cetrafs_mode_conflict_ctx *ctx = priv;
    u32 mode = cetrafs_le32(ne->file_lock_mode);

    (void) idx;
    if (mode != CETRAFS_FLOCK_MODE_ON && mode != CETRAFS_FLOCK_MODE_OFF)
        return 0; /* no opinion */
    if (mode == ctx->my_mode)
        return 0;         /* agrees -- the ordinary case */
    ctx->conflict = true; /* a live peer disagrees: we lost a simultaneous-mount race */
    return 1;
}

int cetrafs_node_file_lock_mode_conflict(struct super_block *sb, const u8 *my_uuid, u32 my_mode, bool *out_conflict)
{
    struct cetrafs_mode_conflict_ctx ctx = {.my_mode = my_mode, .conflict = false};
    int ret;

    *out_conflict = false;

    if (cetrafs_force_mode_conflict) { /* test knob, see its MODULE_PARM_DESC */
        *out_conflict = true;
        return 0;
    }

    ret = cetrafs_for_each_live_peer(sb, my_uuid, cetrafs_mode_differs_wants, cetrafs_mode_conflict_visit, &ctx,
                                     cetrafs_election_publishes(sb));
    *out_conflict = ctx.conflict;
    return ret;
}

/*
 * Is ANY live foreign node registered at all? The no-CAW single-mounter
 * re-check: fs.c's mount gate answers this BEFORE registration (it must --
 * a refused node may not write to the volume), but on a device with no
 * atomic CAW nothing arbitrates two nodes registering at the same instant,
 * so both can pass the gate before either's row exists and both come up
 * writing to a volume with no cross-node mutual exclusion whatsoever. This
 * is the post-REGISTRATION re-check that closes that window, the same shape
 * as cetrafs_node_file_lock_mode_conflict() above: our own row is committed
 * by now, so a racer is visible, and seeing ANY live foreign row means the
 * single-mounter invariant is not provably ours -- refuse and unwind.
 *
 * Both racers may each see the other and both refuse; that is safe (a
 * retried mount finds the registry quiet and wins), whereas any tie-break
 * clever enough to elect a winner in-line can be shown to let BOTH proceed
 * when one node's re-check ran before the other's row landed. Sequential
 * mounts never trip this: the gate already refused a live peer.
 */
static int cetrafs_single_mounter_visit(u32 idx, const cetrafs_node_entry_t *ne, void *priv)
{
    bool *out_conflict = priv;

    (void) ne;
    pr_err("node %u registered on this no-CAW volume while this mount was in flight\n", idx);
    *out_conflict = true;
    return 1;
}

int cetrafs_node_single_mounter_conflict(struct super_block *sb, const u8 *my_uuid, bool *out_conflict)
{
    *out_conflict = false;

    if (cetrafs_nocaw_force_postreg_peer) { /* test knob, see its MODULE_PARM_DESC */
        *out_conflict = true;
        return 0;
    }

    return cetrafs_for_each_live_peer(sb, my_uuid, NULL, cetrafs_single_mounter_visit, out_conflict, false);
}

/*
 * Is a LIVE peer running WITHOUT atomic CAW? Asked by a node that HAS it,
 * before registering and again after (the same two-step as the file-lock
 * mode: a peer mounting at the same instant is visible only to the second
 * look).
 *
 * The no-CAW side refuses any live peer at mount, but only at ITS mount:
 * a no-CAW node that mounted first -- alone, legitimately, or because a
 * transient failure of the Block Limits VPD probe made a CAW-capable LUN
 * look like one without -- was never seen by a CAW node joining later.
 * The joiner swapped with real COMPARE AND WRITE while the first node did
 * read-modify-write under a mutex only it could see, and every lock,
 * claim and bitmap bit could be won by both. The first node advertises
 * CETRAFS_NODE_CAP_NO_CAW in its row; this refuses on it.
 */
static int cetrafs_nocaw_peer_visit(u32 idx, const cetrafs_node_entry_t *ne, void *priv)
{
    bool *out = priv;

    if (!(cetrafs_le32(ne->caps) & CETRAFS_NODE_CAP_NO_CAW))
        return 0;
    pr_err("node %u is mounted on this volume WITHOUT atomic CAW (single-mounter fallback)\n", idx);
    *out = true;
    return 1;
}

static bool cetrafs_nocaw_peer_wants(const cetrafs_node_entry_t *ne, void *priv)
{
    (void) priv;
    return cetrafs_le32(ne->caps) & CETRAFS_NODE_CAP_NO_CAW;
}

int cetrafs_node_nocaw_peer_exists(struct super_block *sb, const u8 *my_uuid, bool *out_exists)
{
    *out_exists = false;
    return cetrafs_for_each_live_peer(sb, my_uuid, cetrafs_nocaw_peer_wants, cetrafs_nocaw_peer_visit, out_exists,
                                      false);
}

/* TEST ONLY: the capability gate counts departed rows too, as before
 * (tests/kernel/grow_gate_departed.sh). */
static bool cetrafs_caps_gate_departed;
cetrafs_test_param(caps_gate_departed, cetrafs_caps_gate_departed, bool, 0644);
MODULE_PARM_DESC(caps_gate_departed, "TEST ONLY: the cluster capability gate counts departed rows");

/*
 * Does EVERY registered node advertise capability bit 'cap'?
 *
 * The gate a live grow stands on (cetrafs_node_entry_t.caps): the layout
 * is about to move under every mounted node's cached, lockless table
 * offsets, and only a node that understands CETRAFS_NODE_CAP_LIVE_GROW
 * re-reads them when layout_gen bumps. A node that does not -- an old
 * build, or any row written before caps existed (caps == 0) -- would
 * keep compare-and-swapping Block Group descriptors at superseded LBAs.
 *
 * Checks every REGISTERED row with no recorded departure, not just the
 * non-stale ones: a stale row
 * is a node that is merely paused (slow, swapped out, mid-reboot), and
 * if it is an OLD build it will resume on the old layout with no idea
 * the tables moved. A crashed node's row keeps counting until a reclaim
 * fence or a declaration records it DEAD; a live old node blocks the
 * grow for as long as it is mounted. Our own row is included and
 * trivially passes
 * (we stamped it). Returns false on any read error -- unknown is unsafe.
 *
 * One record read per row, bounded by the table's mkfs capacity; called
 * only from the grow path, never on a hot path.
 */
bool cetrafs_cluster_all_advertise(struct super_block *sb, u32 cap)
{
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    u32 count, idx;

    if (!raw_sb)
        return false;
    count = le32_to_cpu(raw_sb->node_table_count);

    for (idx = 0; idx < count; idx++) {
        cetrafs_node_entry_t ne;

        if (cetrafs_read_node_entry(sb, idx, &ne) != 0)
            return false; /* cannot read a row -> cannot vouch for the cluster */
        if (cetrafs_le32(ne.state) != CETRAFS_NODE_STATE_REGISTERED)
            continue; /* FREE: not a participant */
        /* Departed: CLEAN re-reads the layout when it mounts again, and
         * DEAD was fenced, so it stops at its next beat before any write.
         * The comment said departed rows were skipped; the predicate
         * skipped only FREE ones, and every dead old-build row blocked
         * every grow (audit M-28). */
        if (cetrafs_le32(ne.departure) != CETRAFS_NODE_DEPART_NONE && !READ_ONCE(cetrafs_caps_gate_departed))
            continue;
        if ((cetrafs_le32(ne.caps) & cap) != cap) {
            pr_warn("cluster capability gate: node row %u advertises caps 0x%x, missing 0x%x\n", idx,
                    cetrafs_le32(ne.caps), cap);
            return false;
        }
    }
    return true;
}

/*
 * Sample every peer's hb_seq once, at mount.
 *
 * Without this the staleness clock for a given peer only starts the
 * first time something happens to ask about it -- so the first open of a
 * file locked by a long-dead node is always refused, and only a second
 * attempt a full window later succeeds. Seeding here starts every
 * peer's clock at mount instead, which is also what an operator expects:
 * "it has been dead since before I mounted" should become actionable a
 * window after mounting, not a window after someone happens to trip
 * over it.
 *
 * Cheap and done once: one record read per registry row, bounded by the
 * table's mkfs-time capacity.
 */
void cetrafs_node_seed_peer_watch(struct super_block *sb)
{
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    u32 count, idx, me;

    if (!raw_sb || cetrafs_sb_get_node_id(sb, &me) != 0)
        return;
    count = le32_to_cpu(raw_sb->node_table_count);

    for (idx = 0; idx < count; idx++) {
        cetrafs_node_entry_t ne;

        if (idx == me || cetrafs_read_node_entry(sb, idx, &ne) != 0)
            continue;
        if (cetrafs_le32(ne.state) != CETRAFS_NODE_STATE_REGISTERED || cetrafs_le32(ne.departure) != CETRAFS_NODE_DEPART_NONE)
            continue;
        /* Discard the verdict: the point is only to record "this is what
         * its counter read at mount time, and this is when we looked". */
        (void) cetrafs_sb_peer_progress_stale(sb, idx, &ne);
    }
}

/*
 * Report how far this node's wall clock is from its peers'.
 *
 * Liveness no longer depends on clock agreement (see
 * cetrafs_node_is_stale), but skew is still worth saying out loud: file
 * timestamps come from whichever node wrote them, so a badly skewed
 * cluster produces files dated in the future, mtime comparisons that
 * disagree between nodes, and `make`-style tools behaving differently
 * depending on which host they run on.
 *
 * Informational only -- it never fails a mount. A node is not entitled
 * to refuse service because a PEER's clock is wrong, and the filesystem
 * is now correct either way.
 */
void cetrafs_node_report_clock_skew(struct super_block *sb)
{
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    time64_t now = ktime_get_real_seconds();
    s64 worst = 0;
    u32 worst_row = 0;
    u32 count, idx, me;

    if (!raw_sb || cetrafs_sb_get_node_id(sb, &me) != 0)
        return;
    count = le32_to_cpu(raw_sb->node_table_count);

    for (idx = 0; idx < count; idx++) {
        cetrafs_node_entry_t ne;
        s64 delta;

        if (idx == me || cetrafs_read_node_entry(sb, idx, &ne) != 0)
            continue;
        if (cetrafs_le32(ne.state) != CETRAFS_NODE_STATE_REGISTERED || cetrafs_le32(ne.departure) != CETRAFS_NODE_DEPART_NONE)
            continue; /* free, or cleanly departed: its stamp is not a clock reading */

        delta = (s64) now - (s64) cetrafs_le64(ne.last_seen);
        if (abs(delta) > abs(worst)) {
            worst = delta;
            worst_row = idx;
        }
    }

    /* A peer's last_seen is at most one heartbeat interval old even with
     * perfect clocks, so only complain well past that. */
    if (abs(worst) > 4 * CETRAFS_HEARTBEAT_INTERVAL_SECS)
        pr_warn_ratelimited(
            "clock skew: our clock is %llds %s node %u's -- file timestamps will disagree across "
            "nodes; run NTP on every host (liveness is unaffected, it no longer uses wall clocks)\n",
            (long long) abs(worst), worst >= 0 ? "AHEAD of" : "BEHIND", worst_row);
}

/* TEST ONLY: how long a silent peer is watched before it is called
 * silent, in place of one of its beats plus 5 s (0: that). */
static unsigned int cetrafs_peer_beating_wait_secs;
cetrafs_test_param(peer_beating_wait_secs, cetrafs_peer_beating_wait_secs, uint, 0644);
MODULE_PARM_DESC(peer_beating_wait_secs, "TEST ONLY: watch a not-yet-stale peer this long before calling it silent");

/* TEST ONLY: a beat is judged against the shared watch's last sample,
 * which the heartbeat tick also takes, as before -- the control of
 * tests/kernel/nofilelock_open_peer_fast.sh round P. */
static bool cetrafs_peer_beating_shared_watch;
cetrafs_test_param(peer_beating_shared_watch, cetrafs_peer_beating_shared_watch, bool, 0644);
MODULE_PARM_DESC(peer_beating_shared_watch, "TEST ONLY: judge a peer's beat against the tick's last sample");

/*
 * Is a peer that is not stale beating, or has it gone silent? Asked
 * where "not stale yet" is not enough to act on (a nofilelock open of a
 * file it had open, cetrafs_lock_open()). Beating is only ever a move
 * this node SAW: a first sample proves nothing, so the row is watched
 * until it moves (beating) or stays put for one of its own beats plus a
 * margin from when its current mark was first seen (silent). A dead
 * node is therefore never taken for a live one; a live one is at worst
 * waited on for one of its intervals. Killable.
 */
/* 'still', when silent: the mark that stood still (a row with no live
 * claim leaves it untouched). */
static int __cetrafs_node_peer_beating(struct super_block *sb, u32 node_id, bool *beating, bool during,
                                       struct cetrafs_row_mark *still)
{
    struct cetrafs_row_mark base;
    unsigned long base_since = 0;
    bool sampled = false;

    *beating = false;
    for (;;) {
        cetrafs_node_entry_t ne;
        unsigned long since, bound;
        bool first, moved;
        u32 pi;
        int ret;

        ret = cetrafs_read_node_entry(sb, node_id, &ne);
        if (ret)
            return ret;
        if (cetrafs_le32(ne.state) != CETRAFS_NODE_STATE_REGISTERED ||
            cetrafs_le32(ne.departure) != CETRAFS_NODE_DEPART_NONE)
            return 0; /* no live claim at all */
        moved = cetrafs_sb_peer_sample(sb, node_id, &ne, &first, &since);
        /*
         * A move is judged against this call's OWN first sample, never
         * against the shared watch's last one: the heartbeat tick
         * samples the same watch, and a beat its tick saw first was a
         * move this loop never saw -- nor a silence, since the tick
         * also moved the watch's 'since'. The wait slipped by whole
         * beats at random: 40 s for a peer beating every 5 s, and 14 s
         * and 31 s opens on a real cluster beating every 15.
         *
         * 'during': only a move seen inside this call counts -- the
         * first sample's comparison is against one taken who knows when
         * (cetrafs_node_declare_dead()).
         */
        if (READ_ONCE(cetrafs_peer_beating_shared_watch)) {
            /* the control: as before */
            if (moved && !first && (!during || sampled)) {
                *beating = true;
                return 0;
            }
            base_since = since;
            sampled = true;
        } else if (!sampled) {
            if (moved && !first && !during) {
                *beating = true;
                return 0;
            }
            cetrafs_row_mark_of(&base, &ne);
            base_since = since;
            sampled = true;
        } else if (!cetrafs_row_mark_same(&base, &ne)) {
            *beating = true;
            return 0;
        }
        pi = min_t(u32, cetrafs_le32(ne.hb_interval_secs), CETRAFS_HB_INTERVAL_MAX_SECS);
        if (!pi)
            pi = CETRAFS_HEARTBEAT_INTERVAL_SECS;
        /* A declaration (during) waits out the declared node's whole
         * lease -- three of its beats (cetrafs_sb_lease_secs()) -- so a
         * node that is merely slow has stopped writing on its own
         * before every peer takes over from it. One beat plus a margin
         * let a node 20 s silent be declared while its 45 s lease still
         * ran (audit F-38). */
        if (during && !READ_ONCE(cetrafs_declare_silence_one_beat))
            pi *= 3;
        bound = (unsigned long) (READ_ONCE(cetrafs_peer_beating_wait_secs) ?: pi + 5) * HZ;
        if (time_after_eq(jiffies, base_since + bound)) {
            if (still)
                cetrafs_row_mark_of(still, &ne);
            return 0; /* silent */
        }
        if (schedule_timeout_killable(HZ))
            return -EINTR;
    }
}

int cetrafs_node_peer_beating(struct super_block *sb, u32 node_id, bool *beating)
{
    return __cetrafs_node_peer_beating(sb, node_id, beating, false, NULL);
}

int cetrafs_node_is_stale(struct super_block *sb, u32 node_id, bool *out_stale)
{
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    cetrafs_node_entry_t ne;
    int ret;

    if (!raw_sb)
        return -EINVAL;

    /* An id outside the Node Registry's current bounds can never have
     * been handed out by cetrafs_node_register() -- not a live claim,
     * so unambiguously reclaimable rather than something to error out
     * over. This also matches how an owner_node_id/lock_owner_node
     * value is already treated everywhere else in this codebase: never
     * bounds-checked against the Node Registry, just compared for
     * equality (CRC32C on the ZG/inode record itself is what actually
     * guards against this field being corrupted, not a range check
     * here). */
    if (node_id >= le32_to_cpu(raw_sb->node_table_count)) {
        *out_stale = true;
        return 0;
    }

    ret = cetrafs_read_node_entry(sb, node_id, &ne);
    if (ret)
        return ret;
    return cetrafs_node_is_stale_entry(sb, node_id, &ne, out_stale);
}

/* cetrafs_node_is_stale() judging a row the caller has already read. */
int cetrafs_node_is_stale_entry(struct super_block *sb, u32 node_id, const cetrafs_node_entry_t *row, bool *out_stale)
{
    cetrafs_node_entry_t ne = *row;

    if (cetrafs_le32(ne.state) != CETRAFS_NODE_STATE_REGISTERED) {
        cetrafs_sb_peer_watch_forget(sb, node_id); /* the next registration is a new watch */
        *out_stale = true;                         /* not a live claim at all */
        return 0;
    }

    /*
     * A recorded departure -- the node's own clean unmount
     * (cetrafs_node_mark_offline()), or a peer's DEAD verdict -- lets a
     * peer reclaim at once instead of waiting out the timeout. An exact
     * value, not a duration, so it needs no clock at all.
     */
    if (cetrafs_le32(ne.departure) != CETRAFS_NODE_DEPART_NONE) {
        *out_stale = true;
        return 0;
    }

    /*
     * Everything else is decided by watching the peer's own hb_seq
     * advance, timed on OUR clock -- never by subtracting a timestamp
     * the peer wrote with ITS clock from the current time on ours.
     *
     * That subtraction is what this line used to do, and it is only a
     * liveness test if every node's clock agrees. Nothing required that,
     * nothing checked it, and two real nodes 1h55m apart turned it into
     * a corruption: the node whose clock was AHEAD saw its live peer as
     * permanently stale, broke that peer's namespace lock on a shared
     * directory, and the resulting unsynchronised dirent writes lost 85
     * of 200 entries in one run. last_seen is still written and still
     * shown in procfs, but nothing decides anything with it any more.
     */
    *out_stale = cetrafs_sb_peer_progress_stale(sb, node_id, &ne);
    return 0;
}
