// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-cetrafs-Proprietary
/*
 * resnap.cetra -- find and resignature copies of a cetrafs volume.
 *
 *   resnap.cetra list
 *   resnap.cetra resignature [-L label] [--force] <device>
 *
 * An array snapshot, clone or replica of a cetrafs LUN is a whole copy of
 * the volume: the same volume UUID, and a Node Registry frozen at the
 * instant it was taken, every row of a node that had it mounted still
 * reading REGISTERED. Presented next to the original, it is a second
 * volume with the first one's identity.
 *
 * `list` shows every cetrafs volume this host sees, by UUID, and marks the
 * UUIDs more than one device carries -- the copies that need a new
 * signature before they can be used next to the original.
 *
 * `resignature` makes a copy a volume of its own, offline:
 *   - the repair claim, then the probe for a node still heartbeating, as
 *     label.cetra, fsck -r and growfs do: a volume some node is using --
 *     a copy, or the production LUN given by mistake while it is mounted
 *     -- is refused, never touched. Nothing on the device tells a copy
 *     from its original, so the production LUN unmounted on every node
 *     IS resignatured if it is named; `list` is how to tell them apart.
 *     --force skips the probe, and with it the one stale window it
 *     takes, for a script that already knows the device is an unused
 *     copy: named wrongly, a volume in use is resignatured under its
 *     nodes, which then fence. The claim and the local checks stay;
 *   - every registry row left by a node that had the original mounted is
 *     recorded DEAD with its fence lease moved, as an operator's
 *     declaration through controls dead= records it (fence reason
 *     DECLARED: the operator, not a watching peer, is vouching that those
 *     hosts no longer write this copy). The first mount of the copy then reclaims
 *     those rows at once -- their journals replayed, their Zone Groups
 *     and pending frees taken back -- by the kernel's own reclaim; nothing
 *     is replayed here. A host that had the original mounted finds its own
 *     row and re-attaches to it as after a crash;
 *   - a new volume UUID and a label naming the origin,
 *     snap-<first 8 hex digits of the old UUID>-<old label>, in block 0
 *     and its copy. The old UUID is printed.
 *
 * The rows are written before block 0: a stop in between leaves a copy
 * with the old identity and dead rows, and running the command again
 * finishes it. A stop between block 0 and its copy leaves block 0 with
 * the new identity and the copy with the old; running the command again
 * sees the two differ and FINISHES that resignature -- block 0's
 * identity written to the copy, no third UUID drawn (fsck.cetra -r does
 * the same). A registration a borrowing claim keeps aside is marked in
 * memory and written by the release: a kill before that leaves it as it
 * was, and a mount watches it one stale window -- slower, not unsafe;
 * running the command again marks it.
 */
#define _GNU_SOURCE /* O_DIRECT, for devutil.h */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <time.h>
#include <unistd.h>

#include "cetrafs.h"
#include "crc32c.h"
#include "devutil.h"
#include "fslabel.h"

/* Exit codes match the other tools: 1 failure, 2 arguments, 3 device
 * inaccessible or in use. */
static void die_with(int code, const char *fmt, va_list ap)
{
    fprintf(stderr, "resnap.cetra: ");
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

static void write_all(int fd, const void *buf, size_t len, off_t off, const char *what)
{
    const uint8_t *p = buf;

    while (len) {
        ssize_t w = pwrite(fd, p, len, off);

        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0)
            die_dev("writing %s: %s", what, w < 0 ? strerror(errno) : "short write");
        p += w;
        len -= (size_t) w;
        off += w;
    }
    if (fsync(fd) != 0)
        die_dev("flushing %s: %s", what, strerror(errno));
}

/* ---------------------------------------------------------------- list */

struct vol {
    char dev[300];
    uint8_t uuid[16];
    char label[CETRAFS_FS_LABEL_LEN + 1];
    char wwid[160]; /* the LUN's SCSI identity, "" when it has none */
    uint64_t bytes;
    unsigned rows_left; /* REGISTERED rows with no recorded departure */
    unsigned rows_dead; /* REGISTERED rows recorded DEAD */
    unsigned rows_bad;  /* rows whose checksum fails */
};

/* A device another block device is stacked on (a multipath path under
 * its dm node, a disk under a partition table's dm) is the same volume
 * seen twice, not a copy: only the top of each stack is listed. */
static int has_holders(const char *name)
{
    char path[512];
    DIR *d;
    struct dirent *e;
    int n = 0;

    snprintf(path, sizeof(path), "/sys/class/block/%s/holders", name);
    d = opendir(path);
    if (!d)
        return 0;
    while ((e = readdir(d)))
        if (e->d_name[0] != '.')
            n++;
    closedir(d);
    return n > 0;
}

/* The SCSI WWID of the LUN under 'name' (a disk, or a partition of
 * one); "" for a device that has none (a loop device, a dm node). Two
 * paths to one LUN with no multipath device on top share it, and are not
 * copies; an array snapshot or clone is a LUN of its own and does not. */
static void read_wwid(const char *name, char *out, size_t sz)
{
    char path[PATH_MAX + 32], real[PATH_MAX];
    FILE *f;

    out[0] = '\0';
    snprintf(path, sizeof(path), "/sys/class/block/%s/device/wwid", name);
    f = fopen(path, "r");
    if (!f) {
        snprintf(path, sizeof(path), "/sys/class/block/%s", name);
        if (!realpath(path, real))
            return;
        snprintf(path, sizeof(path), "%s/../device/wwid", real); /* a partition: its disk's */
        f = fopen(path, "r");
        if (!f)
            return;
    }
    if (fgets(out, (int) sz, f))
        out[strcspn(out, "\n")] = '\0';
    else
        out[0] = '\0';
    fclose(f);
}

static void count_rows(int fd, const cetrafs_superblock_t *sb, struct vol *v)
{
    uint32_t count = cetrafs_le32(sb->node_table_count), idx;
    uint8_t blk[CETRAFS_BLOCK_SIZE];
    cetrafs_node_entry_t ne;

    for (idx = 0; idx < count; idx++) {
        off_t off = cetrafs_node_row_off(sb, idx);

        if (off < 0 || cetrafs_pread_device(fd, blk, sizeof(blk), off) != (ssize_t) sizeof(blk))
            return; /* as the device has it: a peer's write is not in this host's cache */
        memcpy(&ne, blk, sizeof(ne));
        if (cetrafs_le32(ne.state) != CETRAFS_NODE_STATE_REGISTERED)
            continue;
        if (!cetrafs_node_row_crc_ok(&ne))
            v->rows_bad++;
        else if (cetrafs_le32(ne.departure) == CETRAFS_NODE_DEPART_NONE)
            v->rows_left++;
        else if (cetrafs_le32(ne.departure) == CETRAFS_NODE_DEPART_DEAD)
            v->rows_dead++;
    }
}

static int cmd_list(void)
{
    struct vol *vols = NULL;
    size_t n = 0, cap = 0, i, j;
    DIR *d = opendir("/sys/class/block");
    struct dirent *e;
    int dups = 0;

    if (!d)
        die_dev("cannot list block devices: /sys/class/block: %s", strerror(errno));
    while ((e = readdir(d))) {
        uint8_t blk[CETRAFS_BLOCK_SIZE];
        cetrafs_superblock_t sb;
        struct vol v;
        int fd;

        if (e->d_name[0] == '.' || has_holders(e->d_name))
            continue;
        memset(&v, 0, sizeof(v));
        snprintf(v.dev, sizeof(v.dev), "/dev/%s", e->d_name);
        fd = open(v.dev, O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            continue;
        if (cetrafs_pread_device(fd, blk, sizeof(blk), 0) != (ssize_t) sizeof(blk)) {
            close(fd);
            continue;
        }
        memcpy(&sb, blk, sizeof(sb));
        if (!sb_verifies(&sb)) {
            close(fd);
            continue;
        }
        memcpy(v.uuid, sb.uuid, sizeof(v.uuid));
        cetrafs_fs_label_get(&sb, v.label);
        v.bytes = cetrafs_le64(sb.total_blocks) * CETRAFS_BLOCK_SIZE;
        count_rows(fd, &sb, &v);
        close(fd);
        read_wwid(e->d_name, v.wwid, sizeof(v.wwid));
        {
            bool path_of_listed = false;

            for (i = 0; i < n && !path_of_listed; i++)
                path_of_listed = v.wwid[0] && !strcmp(vols[i].wwid, v.wwid) && !memcmp(vols[i].uuid, v.uuid, 16);
            if (path_of_listed)
                continue; /* another path to a LUN already listed */
        }
        if (n == cap) {
            cap = cap ? 2 * cap : 16;
            vols = realloc(vols, cap * sizeof(*vols));
            if (!vols)
                die("out of memory");
        }
        vols[n++] = v;
    }
    closedir(d);

    /* By UUID, so the copies of one volume sit together. */
    for (i = 1; i < n; i++)
        for (j = i; j > 0 && memcmp(vols[j - 1].uuid, vols[j].uuid, 16) > 0; j--) {
            struct vol t = vols[j];

            vols[j] = vols[j - 1];
            vols[j - 1] = t;
        }

    printf("%-36s  %-24s  %9s  %-14s  %s\n", "UUID", "DEVICE", "SIZE", "NODES", "LABEL");
    for (i = 0; i < n; i++) {
        char us[37], where[4096] = {0}, nodes[32];
        bool dup = (i > 0 && !memcmp(vols[i - 1].uuid, vols[i].uuid, 16)) ||
                   (i + 1 < n && !memcmp(vols[i + 1].uuid, vols[i].uuid, 16)); /* paths were merged above */

        cetrafs_uuid_str(vols[i].uuid, us);
        if (cetrafs_device_mounted(vols[i].dev, where, sizeof(where)))
            snprintf(nodes, sizeof(nodes), "mounted here");
        else if (vols[i].rows_bad)
            snprintf(nodes, sizeof(nodes), "%u damaged", vols[i].rows_bad);
        else if (vols[i].rows_left && vols[i].rows_dead)
            snprintf(nodes, sizeof(nodes), "%u in, %u dead", vols[i].rows_left, vols[i].rows_dead);
        else if (vols[i].rows_left)
            snprintf(nodes, sizeof(nodes), "%u in", vols[i].rows_left);
        else if (vols[i].rows_dead)
            snprintf(nodes, sizeof(nodes), "%u dead", vols[i].rows_dead);
        else
            snprintf(nodes, sizeof(nodes), "none");
        printf("%-36s  %-24s  %7.1fG  %-14s  %s%s\n", us, vols[i].dev, (double) vols[i].bytes / (1 << 30), nodes,
               vols[i].label, dup ? "  [same UUID as another device]" : "");
        dups += dup;
    }
    if (dups)
        printf("\nDevices marked [same UUID as another device] hold copies of one volume (an array\n"
               "snapshot, clone or replica). Give each copy its own identity with\n"
               "  resnap.cetra resignature <device>\n"
               "before mounting it on a host that sees the original.\n");
    free(vols);
    return 0;
}

/* --------------------------------------------------------- resignature */

static int claim_row = -1, claim_fd = -1;
static cetrafs_superblock_t claim_sb;

static void release_claim(void)
{
    if (claim_row >= 0 && claim_fd >= 0)
        cetrafs_repair_release(claim_fd, &claim_sb, (uint32_t) claim_row);
    claim_row = -1;
}

/* Record the verdict controls dead= records (kmod/node.c,
 * cetrafs_node_declare_dead() through cetrafs_node_fence_mutate()):
 * departure DEAD, the fence lease moved, who and why. The kernel reads
 * any departure but NONE as gone at once (cetrafs_node_is_stale_entry()).
 * 1 if the row was changed, 0 if it holds no registration that is not
 * already recorded as gone. A row that left CLEAN is left alone: it has
 * nothing to reclaim, and a new host may take it over. */
static int mark_dead(cetrafs_node_entry_t *ne, uint64_t now)
{
    if (cetrafs_le32(ne->state) != CETRAFS_NODE_STATE_REGISTERED || !cetrafs_node_row_crc_ok(ne) ||
        cetrafs_le32(ne->departure) != CETRAFS_NODE_DEPART_NONE)
        return 0;
    ne->departure = cetrafs_cpu_to_le32(CETRAFS_NODE_DEPART_DEAD);
    ne->fence_epoch = cetrafs_cpu_to_le64(cetrafs_le64(ne->fence_epoch) + 1);
    ne->fenced_by = cetrafs_cpu_to_le32(CETRAFS_NODE_ID_NONE);
    ne->fence_reason = cetrafs_cpu_to_le32(CETRAFS_FENCE_DECLARED);
    ne->fenced_at = cetrafs_cpu_to_le64(now);
    return 1;
}

/* Every row but our claim's; the registration a borrowing claim keeps
 * aside is marked too, so the release puts it back as dead. */
static unsigned mark_rows(int fd, const cetrafs_superblock_t *sb, unsigned *bad)
{
    uint32_t count = cetrafs_le32(sb->node_table_count), idx;
    uint64_t now = (uint64_t) time(NULL);
    unsigned marked = 0;
    int caw = cetrafs_caw_probe(fd);

    for (idx = 0; idx < count; idx++) {
        uint8_t blk[CETRAFS_BLOCK_SIZE], out[CETRAFS_BLOCK_SIZE];
        cetrafs_node_entry_t ne;
        char lab[CETRAFS_NODE_LABEL_LEN + 1];
        int why;

        if ((int) idx == claim_row)
            continue;
        cetrafs_row_drop_cache(fd, sb, idx);
        dev_read_block(fd, cetrafs_le64(sb->node_table_start) + idx, blk);
        memcpy(&ne, blk, sizeof(ne));
        if (cetrafs_le32(ne.state) == CETRAFS_NODE_STATE_REGISTERED && !cetrafs_node_row_crc_ok(&ne)) {
            fprintf(stderr,
                    "resnap.cetra: WARNING: registry row %u is registered but its checksum fails -- left as it "
                    "is; fsck.cetra the copy before mounting it\n",
                    idx);
            (*bad)++;
            continue;
        }
        if (!mark_dead(&ne, now))
            continue;
        why = cetrafs_repair_write_gate();
        if (why)
            die("the repair claim was lost or lapsed (%d) before registry row %u was written -- run "
                "resnap.cetra resignature again",
                why, idx);
        memcpy(out, blk, sizeof(out));
        if (caw) {
            sigset_t alrm, old;
            int r;

            memcpy(out, &ne, sizeof(ne));
            /* The claim's renewal timer swaps through the same static
             * buffer (cetrafs_repair_renew() blocks it for the same reason):
             * a tick between our swap and its read-back would judge our
             * swap by the timer's bytes. */
            sigemptyset(&alrm);
            sigaddset(&alrm, SIGALRM);
            sigprocmask(SIG_BLOCK, &alrm, &old);
            r = cetrafs_row_caw(fd, sb, idx, blk, out); /* stamps and checksums */
            sigprocmask(SIG_SETMASK, &old, NULL);
            if (r != 0)
                die_dev("registry row %u changed while it was being recorded -- nothing more written; run "
                        "resnap.cetra resignature again",
                        idx);
        } else {
            ne.cas_stamp = cetrafs_cpu_to_le64(0); /* an offline write, as fsck's */
            cetrafs_node_row_stamp(&ne);
            memcpy(out, &ne, sizeof(ne));
            write_all(fd, out, sizeof(out), cetrafs_node_row_off(sb, idx), "a registry row");
        }
        cetrafs_label_copy(lab, sizeof(lab), ne.label, sizeof(ne.label));
        printf("registry row %u (%s): recorded as gone; the first mount reclaims it\n", idx,
               lab[0] ? lab : "no name");
        marked++;
    }
    if (cetrafs_repair_borrowed) {
        /* No FREE row was left, so the claim borrowed a registration and
         * keeps it aside until the release puts it back: mark that one
         * in the copy the release writes. */
        cetrafs_node_entry_t ne;

        memcpy(&ne, cetrafs_repair_saved, sizeof(ne));
        if (mark_dead(&ne, now)) {
            cetrafs_node_row_stamp(&ne);
            memcpy(cetrafs_repair_saved, &ne, sizeof(ne));
            printf("registry row %u: recorded as gone when this run gives the row back\n", (unsigned) claim_row);
            marked++;
        }
    }
    return marked;
}

/* snap-<first 8 hex digits of the old UUID>[-<old label>], cut to the
 * field at a character boundary, as VMFS names a resignatured copy. */
static void origin_label(const uint8_t *old_uuid, const char *old_label, char *out)
{
    char us[37];
    size_t n, i = 0, room;

    cetrafs_uuid_str(old_uuid, us);
    n = (size_t) snprintf(out, CETRAFS_FS_LABEL_LEN + 1, "snap-%.8s", us);
    if (!old_label[0])
        return;
    room = CETRAFS_FS_LABEL_LEN - n - 1;
    while (old_label[i]) {
        size_t k = cetrafs_utf8_seq((const unsigned char *) old_label + i, strlen(old_label + i));

        if (!k || i + k > room)
            break;
        i += k;
    }
    if (i)
        snprintf(out + n, CETRAFS_FS_LABEL_LEN + 1 - n, "-%.*s", (int) i, old_label);
}

/* 'blk' with its superblock given 'uuid' and 'label', restamped, the
 * rest of the block as it was; written and flushed. */
static void write_identity(int fd, uint64_t lba, uint8_t *blk, const uint8_t *uuid, const char *label)
{
    cetrafs_superblock_t s;
    int why = cetrafs_repair_write_gate();

    if (why)
        die("the repair claim was lost or lapsed (%d) before block %" PRIu64 " was written -- nothing more "
            "written; run resnap.cetra resignature again",
            why, lba);
    memcpy(&s, blk, sizeof(s));
    memcpy(s.uuid, uuid, sizeof(s.uuid));
    cetrafs_fs_label_set(&s, label);
    s.cas_stamp = cetrafs_cpu_to_le64(0); /* an offline write: see label.c */
    s.checksum = cetrafs_cpu_to_le64(
        crc32c_struct(&s, sizeof(s), offsetof(cetrafs_superblock_t, checksum), sizeof(s.checksum)));
    memcpy(blk, &s, sizeof(s));
    write_all(fd, blk, CETRAFS_BLOCK_SIZE, (off_t) lba * CETRAFS_BLOCK_SIZE, "the superblock");
}

static int cmd_resignature(const char *dev, const char *want, bool force)
{
    uint8_t blk0[CETRAFS_BLOCK_SIZE], copyblk[CETRAFS_BLOCK_SIZE], uuid[16];
    cetrafs_superblock_t sb, copy;
    char old_label[CETRAFS_FS_LABEL_LEN + 1], label[CETRAFS_FS_LABEL_LEN + 1], where[4096] = {0};
    char old_us[37], new_us[37];
    uint32_t row = 0;
    long long age = 0;
    unsigned marked, bad = 0;
    bool have_copy = false, finishing = false;
    int fd, busy, lp;

    if (want) {
        const char *why = cetrafs_fs_label_invalid(want, strlen(want));

        if (why)
            die_arg("the label %s", why);
    }
    if (cetrafs_device_mounted(dev, where, sizeof(where)))
        die_dev("%s is mounted on %s -- a copy is resignatured unmounted on every node", dev, where);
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

    /* The claim, then the look for a live node (as label.cetra). The look
     * is what keeps this off a volume in use: on a copy every row is
     * frozen, and proving it takes one stale window. */
    {
        char other[CETRAFS_NODE_LABEL_LEN + 1] = {0};

        busy = cetrafs_find_repair_claim(fd, &sb, &row, other, sizeof(other));
        if (busy < 0)
            die_dev("%s: cannot read its Node Registry -- refusing to write blind", dev);
        if (busy)
            die_dev("%s is being repaired or grown right now (registry row %u%s%s) -- wait for it to finish", dev,
                    row, other[0] ? ", " : "", other[0] ? other : "");
    }
    claim_row = cetrafs_repair_claim(fd, &sb, "resnap.cetra");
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
    if (force) {
        printf("%s: --force: not checking whether a node is using it\n", dev);
        fflush(stdout);
    } else {
        char node[CETRAFS_NODE_LABEL_LEN + 1] = {0};

        printf("%s: checking that no node is using it (this takes up to one stale window)\n", dev);
        fflush(stdout);
        lp = cetrafs_find_live_peer_on(fd, dev, &sb, &row, node, sizeof(node), &age);
        if (lp < 0)
            die_dev("%s: cannot read its Node Registry (I/O error) -- so it is impossible to prove no node uses it",
                    dev);
        if (lp)
            die_dev("%s is in use: a node is still heartbeating in it (registry row %u%s%s). This is a live "
                    "volume, not an unused copy -- nothing was changed.",
                    dev, row, node[0] ? ", " : "", node[0] ? node : "");
    }

    marked = mark_rows(fd, &sb, &bad);

    /* Read again, right before the write: what is written back is what
     * the device holds now, with only the identity changed. */
    dev_read_block(fd, 0, blk0);
    memcpy(&sb, blk0, sizeof(sb));
    if (!sb_verifies(&sb) || cetrafs_le16(sb.version) != CETRAFS_VERSION ||
        memcmp(sb.uuid, claim_sb.uuid, sizeof(sb.uuid)))
        die_dev("%s: block 0 changed under the claim -- nothing more written; run resnap.cetra resignature "
                "again",
                dev);
    /* The copy of block 0, read now: one that verifies and names ANOTHER
     * volume than block 0 is a resignature stopped between its two
     * writes (block 0 is written first), and this run finishes it. */
    if (cetrafs_le64(sb.total_blocks) > CETRAFS_SB_REPLICA_NR) {
        dev_read_block(fd, CETRAFS_SB_REPLICA_NR, copyblk);
        memcpy(&copy, copyblk, sizeof(copy));
        have_copy = sb_verifies(&copy);
        finishing = have_copy && memcmp(copy.uuid, sb.uuid, sizeof(copy.uuid));
    }
    if (finishing) {
        /* The identity block 0 was given is the one; the copy still
         * holds what the volume was. */
        memcpy(uuid, sb.uuid, sizeof(uuid));
        cetrafs_fs_label_get(&sb, label);
        if (want)
            snprintf(label, sizeof(label), "%s", want);
        cetrafs_fs_label_get(&copy, old_label);
        cetrafs_uuid_str(copy.uuid, old_us);
        printf("%s: finishing a resignature that was stopped after block 0 was written\n", dev);
        if (want) /* only the label can change */
            write_identity(fd, 0, blk0, uuid, label);
    } else {
        cetrafs_fs_label_get(&sb, old_label);
        if (want)
            snprintf(label, sizeof(label), "%s", want);
        else
            origin_label(sb.uuid, old_label, label);
        do {
            if (getrandom(uuid, sizeof(uuid), 0) != (ssize_t) sizeof(uuid))
                die("cannot read random bytes for the volume UUID: %s", strerror(errno));
            uuid[6] = (uint8_t) ((uuid[6] & 0x0f) | 0x40);
            uuid[8] = (uint8_t) ((uuid[8] & 0x3f) | 0x80);
        } while (!memcmp(uuid, sb.uuid, sizeof(uuid)));
        cetrafs_uuid_str(sb.uuid, old_us);
        write_identity(fd, 0, blk0, uuid, label);
    }
    cetrafs_uuid_str(uuid, new_us);

    /* The copy of block 0: its identity only -- one that does not verify
     * is fsck's to judge and stays exactly that. */
    if (have_copy)
        write_identity(fd, CETRAFS_SB_REPLICA_NR, copyblk, uuid, label);
    else if (cetrafs_le64(sb.total_blocks) > CETRAFS_SB_REPLICA_NR)
        fprintf(stderr,
                "resnap.cetra: note: the copy of block 0 at block %llu does not verify -- left as it is; "
                "fsck.cetra -r rewrites it from block 0\n",
                (unsigned long long) CETRAFS_SB_REPLICA_NR);

    release_claim();
    if (close(fd) != 0)
        die_dev("close: %s", strerror(errno));
    cetrafs_udev_announce(dev);
    printf("%s: resignatured\n"
           "  was:   UUID %s, label \"%s\"\n"
           "  now:   UUID %s, label \"%s\"\n"
           "  nodes: %u registration(s) of the original recorded as gone; the first mount reclaims them\n",
           dev, old_us, old_label, new_us, label, marked);
    if (bad)
        printf("  WARNING: %u registry row(s) failed their checksum and were left as they are: run fsck.cetra "
               "on the copy before mounting it\n",
               bad);
    return 0;
}

static void usage(const char *argv0)
{
    fprintf(stderr,
            "Usage: %s list\n"
            "       %s resignature [-L label] [--force] <device>\n"
            "  list         every cetrafs volume this host sees, by UUID; devices that\n"
            "               share one are copies of one volume (snapshot, clone, replica)\n"
            "  resignature  give an unused copy its own identity: a new UUID, the label\n"
            "               snap-<old uuid>-<old label> (or -L), and the original's nodes\n"
            "               recorded as gone so the first mount reclaims them at once.\n"
            "               Refused if any node is using the device; proving that\n"
            "               takes one stale window (2 minutes by default).\n"
            "  --force      do not check whether a node is using the device. Named\n"
            "               wrongly, a volume in use is resignatured under its nodes.\n",
            argv0, argv0);
}

int main(int argc, char **argv)
{
    const char *label = NULL;
    bool force = false;
    int i = 2;

    if (argc == 2 && !strcmp(argv[1], "list"))
        return cmd_list();
    if (argc >= 3 && !strcmp(argv[1], "resignature")) {
        while (i < argc - 1) {
            if (!strcmp(argv[i], "-L") && !label) {
                label = argv[i + 1];
                i += 2;
            } else if (!strcmp(argv[i], "--force") && !force) {
                force = true;
                i++;
            } else {
                goto bad;
            }
        }
        if (argc != i + 1 || argv[i][0] == '-')
            goto bad;
        return cmd_resignature(argv[i], label, force);
    }
bad:
    usage(argv[0]);
    return 2;
}
