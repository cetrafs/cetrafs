// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-cetrafs-Proprietary
/*
 * label.cetra -- show or change a cetrafs volume's label.
 *
 *   label.cetra <device>           print the label (an empty line: none)
 *   label.cetra <device> <label>   set it; "" clears it
 *
 * The label (cetrafs_superblock_t.label) lives in block 0 and in its
 * copy at CETRAFS_SB_REPLICA_NR, which fsck and the mount compare field
 * by field -- so a change writes both, block 0 first.
 *
 * A change is OFFLINE only. Block 0 is a record the mounted nodes swap
 * (the needs-fsck mark, a live grow's publish): a blind write while one
 * is mounted could undo what it swapped in. So it runs exactly as fsck -r
 * and an offline grow do: the repair claim first (a Node Registry row
 * no mount goes past), then the probe for a node still heartbeating,
 * then block 0 read fresh and only its label changed -- every other byte,
 * the status fields included, is written back as the device had it.
 *
 * A stop between the two writes leaves the copy with the old label:
 * the mount reports it and fsck.cetra -r rewrites the copy from block 0,
 * as running label.cetra again does.
 */
#define _GNU_SOURCE /* O_DIRECT, for devutil.h */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "cetrafs.h"
#include "crc32c.h"
#include "devutil.h"
#include "fslabel.h"

/* Exit codes match the other tools: 1 failure, 2 arguments, 3 device
 * inaccessible or in use. */
static void die_with(int code, const char *fmt, va_list ap)
{
    fprintf(stderr, "label.cetra: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    exit(code);
}

static void die(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    die_with(1, fmt, ap);
}

static void die_arg(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    die_with(2, fmt, ap);
}

static void die_dev(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    die_with(3, fmt, ap);
}

static int sb_verifies(const cetrafs_superblock_t *s)
{
    return cetrafs_le32(s->magic) == (uint32_t) CETRAFS_MAGIC && cetrafs_le16(s->sb_bytes) == sizeof(*s) &&
           (uint32_t) cetrafs_le64(s->checksum) ==
               crc32c_struct(s, sizeof(*s), offsetof(cetrafs_superblock_t, checksum), sizeof(s->checksum));
}

/* The whole block at 'lba', past this host's cache. */
static void dev_read_block(int fd, uint64_t lba, uint8_t *blk)
{
    if (cetrafs_pread_device(fd, blk, CETRAFS_BLOCK_SIZE, (off_t) lba * CETRAFS_BLOCK_SIZE) !=
        (ssize_t) CETRAFS_BLOCK_SIZE)
        die_dev("cannot read block %" PRIu64 ": %s", lba, strerror(errno));
}

/* 'blk' with its superblock's label set to 'label' and restamped, the
 * rest of the block as it was; written and flushed. */
static void write_label(int fd, uint64_t lba, uint8_t *blk, const char *label)
{
    cetrafs_superblock_t s;
    const uint8_t *p = blk;
    size_t left = CETRAFS_BLOCK_SIZE;
    off_t off = (off_t) lba * CETRAFS_BLOCK_SIZE;
    int why = cetrafs_repair_write_gate();

    if (why)
        die("the repair claim was lost or lapsed (%d) before block %" PRIu64 " was written -- nothing more "
            "written; run label.cetra again",
            why, lba);
    memcpy(&s, blk, sizeof(s));
    cetrafs_fs_label_set(&s, label);
    /* The G-6 stamp is written as 0, as fsck's offline writes do
     * (fsck_write_sb_at()): no node is mounted, so no swap is undecided
     * across this write, and the next mount's first undecided swap is
     * then undecidable rather than judged against a stamp this write
     * left standing over different bytes. */
    s.cas_stamp = cetrafs_cpu_to_le64(0);
    s.checksum = cetrafs_cpu_to_le64(
        crc32c_struct(&s, sizeof(s), offsetof(cetrafs_superblock_t, checksum), sizeof(s.checksum)));
    memcpy(blk, &s, sizeof(s));
    while (left) {
        ssize_t w = pwrite(fd, p, left, off);

        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0)
            die_dev("writing block %" PRIu64 ": %s", lba, w < 0 ? strerror(errno) : "short write");
        p += w;
        left -= (size_t) w;
        off += w;
    }
    if (fsync(fd) != 0)
        die_dev("flushing block %" PRIu64 ": %s", lba, strerror(errno));
}

/* The registry row this run holds, released on every exit (die()
 * included) while the descriptor is still open. */
static int claim_row = -1, claim_fd = -1;
static cetrafs_superblock_t claim_sb;

static void release_claim(void)
{
    if (claim_row >= 0 && claim_fd >= 0)
        cetrafs_repair_release(claim_fd, &claim_sb, (uint32_t) claim_row);
    claim_row = -1;
}

static void usage(const char *argv0)
{
    fprintf(stderr,
            "Usage: %s <device> [label]\n"
            "  with no label, prints the volume's label (an empty line if it has none)\n"
            "  with one, sets it: up to 32 bytes of UTF-8, \"\" to clear it. The\n"
            "  volume must be unmounted on every node; udev links it as\n"
            "  /dev/disk/by-label/<label>\n",
            argv0);
}

int main(int argc, char **argv)
{
    uint8_t blk0[CETRAFS_BLOCK_SIZE], copyblk[CETRAFS_BLOCK_SIZE];
    cetrafs_superblock_t sb, copy;
    char cur[CETRAFS_FS_LABEL_LEN + 1], where[4096] = {0};
    const char *dev, *want, *why;
    uint32_t row = 0;
    long long age = 0;
    int fd, busy, lp;

    if (argc < 2 || argc > 3 || argv[1][0] == '-') {
        usage(argv[0]);
        return 2;
    }
    dev = argv[1];

    if (argc == 2) {
        fd = open(dev, O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            die_dev("open(%s): %s", dev, strerror(errno));
        dev_read_block(fd, 0, blk0);
        close(fd);
        memcpy(&sb, blk0, sizeof(sb));
        if (!sb_verifies(&sb))
            die("%s: block 0 holds no cetrafs superblock that verifies", dev);
        cetrafs_fs_label_get(&sb, cur);
        printf("%s\n", cur);
        return 0;
    }

    want = argv[2];
    why = cetrafs_fs_label_invalid(want, strlen(want));
    if (why)
        die_arg("the label %s", why);

    /* This host first, then the device: neither half covers the other. */
    if (cetrafs_device_mounted(dev, where, sizeof(where)))
        die_dev("%s is mounted on %s -- the label changes only with the volume unmounted on every node", dev,
                where);
    fd = cetrafs_open_excl(dev, O_RDWR | O_CLOEXEC);
    if (fd < 0 && errno == EBUSY)
        die_dev(CETRAFS_EXCL_BUSY_FMT, dev);
    if (fd < 0)
        die_dev("open(%s): %s", dev, strerror(errno));

    dev_read_block(fd, 0, blk0);
    memcpy(&sb, blk0, sizeof(sb));
    if (!sb_verifies(&sb))
        die("%s: block 0 holds no cetrafs superblock that verifies -- fsck.cetra first", dev);
    if (cetrafs_le16(sb.version) != CETRAFS_VERSION)
        die("%s: format version 0x%04X, this build writes 0x%04X", dev, (unsigned) cetrafs_le16(sb.version),
            (unsigned) CETRAFS_VERSION);

    /* The claim, then the look for a live node -- the other order lets a
     * node mount in the gap between them (as mkfs, fsck -r, growfs). */
    {
        char other[CETRAFS_NODE_LABEL_LEN + 1] = {0};

        busy = cetrafs_find_repair_claim(fd, &sb, &row, other, sizeof(other));
        if (busy < 0)
            die_dev("%s: cannot read its Node Registry -- refusing to write blind", dev);
        if (busy)
            die_dev("%s is being repaired or grown right now (registry row %u%s%s) -- wait for it to finish", dev,
                    row, other[0] ? ", " : "", other[0] ? other : "");
    }
    claim_row = cetrafs_repair_claim(fd, &sb, "label.cetra");
    if (claim_row == -2)
        die_dev("%s: another repair or grow claimed this volume at the same time -- stopping", dev);
    if (claim_row == -3)
        die_dev("%s: the superblock changed while this run claimed the volume -- run it again", dev);
    if (claim_row < 0)
        die_dev("%s: no free Node Registry row to claim -- refusing to write while a node could still mount it",
                dev);
    claim_fd = fd;
    claim_sb = sb;
    atexit(release_claim);
    cetrafs_test_hold("CETRAFS_TEST_REPAIR_HOLD_SECS");
    {
        char node[CETRAFS_NODE_LABEL_LEN + 1] = {0};

        lp = cetrafs_find_live_peer_on(fd, dev, &sb, &row, node, sizeof(node), &age);
        if (lp < 0)
            die_dev("%s: cannot read its Node Registry (I/O error) -- so it is impossible to prove no node has it "
                    "mounted",
                    dev);
        if (lp)
            die_dev("%s is mounted by another node (registry row %u%s%s) -- it is still heartbeating. Unmount it "
                    "on every node first.",
                    dev, row, node[0] ? ", " : "", node[0] ? node : "");
    }

    /* Read again, right before the write: what is written back is what
     * the device holds now, with the label changed and nothing else. */
    dev_read_block(fd, 0, blk0);
    memcpy(&sb, blk0, sizeof(sb));
    if (!sb_verifies(&sb) || cetrafs_le16(sb.version) != CETRAFS_VERSION ||
        memcmp(sb.uuid, claim_sb.uuid, sizeof(sb.uuid)))
        die_dev("%s: block 0 changed under the claim -- nothing written; run label.cetra again", dev);
    cetrafs_fs_label_get(&sb, cur);
    if (strcmp(cur, want))
        write_label(fd, 0, blk0, want);

    /* The copy: its label only, whatever else it says -- a copy that
     * predates a grow, or does not verify, is fsck's to judge and stays
     * exactly that. */
    if (cetrafs_le64(sb.total_blocks) > CETRAFS_SB_REPLICA_NR) {
        dev_read_block(fd, CETRAFS_SB_REPLICA_NR, copyblk);
        memcpy(&copy, copyblk, sizeof(copy));
        if (sb_verifies(&copy) && !memcmp(copy.uuid, sb.uuid, sizeof(copy.uuid))) {
            cetrafs_fs_label_get(&copy, cur);
            if (strcmp(cur, want))
                write_label(fd, CETRAFS_SB_REPLICA_NR, copyblk, want);
        } else {
            fprintf(stderr,
                    "label.cetra: note: the copy of block 0 at block %llu does not verify -- left as it is; "
                    "fsck.cetra -r rewrites it from block 0\n",
                    (unsigned long long) CETRAFS_SB_REPLICA_NR);
        }
    }

    release_claim();
    if (close(fd) != 0)
        die_dev("close: %s", strerror(errno));
    cetrafs_udev_announce(dev); /* relinked under the new label on this host now */
    if (want[0])
        printf("%s: label set to \"%s\"\n", dev, want);
    else
        printf("%s: label cleared\n", dev);
    return 0;
}
