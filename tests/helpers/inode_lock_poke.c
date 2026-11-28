// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * inode_lock_poke.c -- test-only helper: set (or read back) an inode's
 * lock_owner_node/lock_mode on a raw cetrafs image, correctly
 * recomputing the record checksums so the kernel module accepts the result.
 *
 * Exists solely so tests/mount_test.sh can simulate "this file is
 * already open for write on a different node" (the cross-node exclusive open lock)
 * without hand-deriving
 * cetrafs_inode_t's on-disk offsets -- same approach as zg_poke.c for
 * phase 10's ZG ownership gate. Not part of the normal build; compiled
 * ad hoc by the test script.
 *
 * Usage:
 *   inode_lock_poke <image> <ino> <owner_node_id> <lock_mode>   -- write
 *   inode_lock_poke <image> <ino> --ns <ns_lock_owner>           -- write
 *   inode_lock_poke <image> <ino>                               -- dump

 * The --ns form pokes the per-inode NAMESPACE lock (nslock.c) instead
 * of the open-file lock, so the suite can simulate a peer node holding
 * a directory mid-create.
 *
 * The dump form is read-only (no checksum rewrite) -- used to verify
 * this node's own local open/close refcounting (lock.c's
 * lock_writer_count) actually keeps the on-disk claim held until the
 * *last* local write-opener closes, not the first. Safe to call while
 * mounted: lock.c's open/release path writes the lock fields via
 * sync_dirty_buffer(), so a direct read of the backing device sees the
 * latest value immediately.
 */
#include <fcntl.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

#include "cetrafs.h"
#include "crc32c.h"

static void pread_all(int fd, void *buf, size_t len, off_t off)
{
    if (pread(fd, buf, len, off) != (ssize_t) len) {
        perror("pread");
        exit(1);
    }
}

static void pwrite_all(int fd, const void *buf, size_t len, off_t off)
{
    if (pwrite(fd, buf, len, off) != (ssize_t) len) {
        perror("pwrite");
        exit(1);
    }
}

int main(int argc, char **argv)
{
    /* --rec may arrive in either position: the ctest slave prepends
     * its fixed prefix before the caller's argument. */
    bool has_rec = false, has_incs = false;
    for (int ai = 2; ai < argc; ai++) {
        if (strcmp(argv[ai], "--rec") == 0)
            has_rec = true;
        if (strcmp(argv[ai], "--incs") == 0)
            has_incs = true;
    }
    /* Incarnation a write stamps on the claim it plants (lock owner, or a
     * presence bit), format 0x000A: INODE_LOCK_POKE_INC=<n>, default 0. */
    uint32_t plant_inc = getenv("INODE_LOCK_POKE_INC") ? (uint32_t) strtoul(getenv("INODE_LOCK_POKE_INC"), NULL, 0) : 0;

    /* --sw <ino>: print suspended_writer_nodes alone (access_rule.sh);
     * --wo <ino>: write_open_nodes (journal_replay_writers_only.sh). */
    if (argc == 4 && (strcmp(argv[2], "--sw") == 0 || strcmp(argv[2], "--wo") == 0)) {
        int sfd = open(argv[1], O_RDONLY);
        cetrafs_superblock_t ssb;
        cetrafs_inode_t sin;

        if (sfd < 0) {
            perror("open");
            return 1;
        }
        pread_all(sfd, &ssb, sizeof(ssb), 0);
        pread_all(sfd, &sin, sizeof(sin),
                  (off_t) cetrafs_u_ino_lba(sfd, &ssb, strtoull(argv[3], NULL, 0), NULL, NULL) * CETRAFS_BLOCK_SIZE);
        if (strcmp(argv[2], "--wo") == 0)
            printf("writers=0x%" PRIx64 " readers=0x%" PRIx64 "\n", (uint64_t) cetrafs_le64(sin.write_open_nodes),
                   (uint64_t) cetrafs_le64(sin.read_open_nodes));
        else
            printf("suspended=0x%" PRIx64 " readers=0x%" PRIx64 "\n", (uint64_t) cetrafs_le64(sin.suspended_writer_nodes),
                   (uint64_t) cetrafs_le64(sin.read_open_nodes));
        close(sfd);
        return 0;
    }

    /* --regen <ino>: the number re-created as another file -- the same
     * record under the next generation, its locks as they were (a create
     * born holding the namespace lock of the node that made it;
     * tests/kernel/nslock_release_identity.sh).
     * --clone <dst> <src>: <dst>'s number re-created as a copy of <src>'s
     * record -- its extents, size and blocks -- under <dst>'s next
     * generation, no lock or presence (tests/kernel/scrub_shadow_identity.sh). */
    if ((argc == 4 && strcmp(argv[2], "--regen") == 0) || (argc == 5 && strcmp(argv[2], "--clone") == 0)) {
        bool clone = (argc == 5);
        int pfd = open(argv[1], O_RDWR);
        cetrafs_superblock_t psb;
        cetrafs_inode_t pin, src;
        off_t poff;
        uint64_t gen;

        if (pfd < 0) {
            perror("open");
            return 1;
        }
        pread_all(pfd, &psb, sizeof(psb), 0);
        poff = (off_t) cetrafs_u_ino_lba(pfd, &psb, strtoull(argv[3], NULL, 0), NULL, NULL) * CETRAFS_BLOCK_SIZE;
        pread_all(pfd, &pin, sizeof(pin), poff);
        gen = cetrafs_le64(pin.generation) + 1;
        if (clone) {
            off_t soff = (off_t) cetrafs_u_ino_lba(pfd, &psb, strtoull(argv[4], NULL, 0), NULL, NULL) *
                         CETRAFS_BLOCK_SIZE;
            uint64_t ino = cetrafs_le64(pin.ino);

            pread_all(pfd, &src, sizeof(src), soff);
            pin = src;
            pin.ino = cetrafs_cpu_to_le64(ino);
            pin.lock_owner_node = cetrafs_cpu_to_le32(0);
            pin.lock_mode = cetrafs_cpu_to_le32(0);
            pin.lock_owner_incarnation = cetrafs_cpu_to_le32(0);
            pin.ns_lock_owner = cetrafs_cpu_to_le32(CETRAFS_NODE_ID_NONE);
            pin.ns_lock_incarnation = cetrafs_cpu_to_le32(0);
            pin.read_open_nodes = cetrafs_cpu_to_le64(0);
            pin.write_open_nodes = cetrafs_cpu_to_le64(0);
            pin.suspended_writer_nodes = cetrafs_cpu_to_le64(0);
            memset(pin.read_open_incarnation, 0, sizeof(pin.read_open_incarnation));
        }
        pin.generation = cetrafs_cpu_to_le64(gen);
        cetrafs_inode_stamp_crcs_us(&pin);
        pwrite_all(pfd, &pin, sizeof(pin), poff);
        fsync(pfd);
        close(pfd);
        printf("inode_lock_poke: ino=%s generation -> %" PRIu64 "%s\n", argv[3], gen, clone ? " (cloned)" : "");
        return 0;
    }

    /* --peer-size <ino> <size> <node_id>: a peer's publish as the record
     * shows it -- the size it left and its row in file_seq's top bits,
     * the counter advanced (tests/kernel/cold_reconcile_size.sh). */
    if (argc == 6 && strcmp(argv[2], "--peer-size") == 0) {
        int pfd = open(argv[1], O_RDWR);
        cetrafs_superblock_t psb;
        cetrafs_inode_t pin;
        off_t poff;
        uint64_t seq;

        if (pfd < 0) {
            perror("open");
            return 1;
        }
        pread_all(pfd, &psb, sizeof(psb), 0);
        poff = (off_t) cetrafs_u_ino_lba(pfd, &psb, strtoull(argv[3], NULL, 0), NULL, NULL) * CETRAFS_BLOCK_SIZE;
        pread_all(pfd, &pin, sizeof(pin), poff);
        seq = ((cetrafs_le64(pin.file_seq) & CETRAFS_FILE_SEQ_VAL_MASK) + 1) |
              ((uint64_t) strtoul(argv[5], NULL, 0) << CETRAFS_FILE_SEQ_NODE_SHIFT);
        pin.size = cetrafs_cpu_to_le64(strtoull(argv[4], NULL, 0));
        pin.file_seq = cetrafs_cpu_to_le64(seq);
        cetrafs_inode_stamp_crcs_us(&pin);
        pwrite_all(pfd, &pin, sizeof(pin), poff);
        fsync(pfd);
        close(pfd);
        printf("inode_lock_poke: ino=%s size -> %s file_seq -> 0x%" PRIx64 "\n", argv[3], argv[4], seq);
        return 0;
    }

    /* --peer-strip <ino> <node_id>: a peer's truncate to 0 and removexattr
     * on the record as it leaves it -- no extents, no xattr block, both
     * stamps moved; nothing freed (tests/kernel/evict_claim_reread.sh). */
    if (argc == 5 && strcmp(argv[2], "--peer-strip") == 0) {
        int pfd = open(argv[1], O_RDWR);
        cetrafs_superblock_t psb;
        cetrafs_inode_t pin;
        off_t poff;

        if (pfd < 0) {
            perror("open");
            return 1;
        }
        pread_all(pfd, &psb, sizeof(psb), 0);
        poff = (off_t) cetrafs_u_ino_lba(pfd, &psb, strtoull(argv[3], NULL, 0), NULL, NULL) * CETRAFS_BLOCK_SIZE;
        pread_all(pfd, &pin, sizeof(pin), poff);
        pin.size = cetrafs_cpu_to_le64(0);
        pin.blocks = cetrafs_cpu_to_le64(0);
        pin.eh.eh_entries = cetrafs_cpu_to_le16(0);
        pin.eh.eh_depth = cetrafs_cpu_to_le16(0);
        memset(&pin.et, 0, sizeof(pin.et));
        pin.file_seq = cetrafs_cpu_to_le64(((cetrafs_le64(pin.file_seq) & CETRAFS_FILE_SEQ_VAL_MASK) + 1) |
                                           ((uint64_t) strtoul(argv[4], NULL, 0) << CETRAFS_FILE_SEQ_NODE_SHIFT));
        pin.xattr_block = cetrafs_cpu_to_le64(0);
        pin.xattr_seq = cetrafs_cpu_to_le64(cetrafs_le64(pin.xattr_seq) + 1);
        cetrafs_inode_stamp_crcs_us(&pin);
        pwrite_all(pfd, &pin, sizeof(pin), poff);
        fsync(pfd);
        close(pfd);
        printf("inode_lock_poke: ino=%s stripped\n", argv[3]);
        return 0;
    }

    if (argc != 3 && argc != 5 && !(argc == 4 && (has_rec || has_incs))) {
        fprintf(stderr,
                "usage: %s <image> <ino> [<owner_node_id> <lock_mode> | --ns <id> | --reader <node_id> | --unreader <node_id> | --suspended <node_id> | --mark-only <node_id> | --writer <node_id>]\n",
                argv[0]);
        return 2;
    }

    const char *path = argv[1];
    const char *ino_arg = argv[2];

    if (has_rec && strcmp(argv[2], "--rec") == 0)
        ino_arg = argv[3];
    uint64_t ino = strtoull(ino_arg, NULL, 0);
    /* --rec: dump the RECORD's own fields instead of the lock fields,
     * so a scenario can ask the DEVICE what a directory record says
     * rather than comparing two nodes' kernels against each other.
     * Separate from the plain dump because the kernel suites compare
     * that line byte for byte. */
    bool rec_dump = (argc == 4 && has_rec);
    bool incs_dump = (argc == 4 && has_incs);
    bool dump_only = (argc == 3) || rec_dump || incs_dump;

    int fd = open(path, dump_only ? O_RDONLY : O_RDWR);
    if (fd < 0) {
        perror("open");
        return 1;
    }

    cetrafs_superblock_t sb;
    pread_all(fd, &sb, sizeof(sb), 0);

    if (!ino || ino > cetrafs_le32(sb.inodes_count)) {
        fprintf(stderr, "ino %" PRIu64 " out of range (inodes_count=%u)\n", ino, cetrafs_le32(sb.inodes_count));
        return 1;
    }

    /* Same byte-offset math as kmod/inode.c's cetrafs_read_raw_inode():
     * dense table, no per-record block alignment. On a flat image file
     * this collapses to one absolute offset -- no need to replicate the
     * kernel side's per-block straddle loop. */
    off_t ino_off = (off_t) cetrafs_u_ino_lba(fd, &sb, ino, NULL, NULL) * CETRAFS_BLOCK_SIZE /* v0x0007: one record per block */;

    cetrafs_inode_t in;
    pread_all(fd, &in, sizeof(in), ino_off);

    if (incs_dump) {
        /* The incarnation behind each claim: "lock_inc=<n> reader_inc=<bit>:<n>,..." */
        uint64_t m = cetrafs_le64(in.read_open_nodes);

        printf("lock_inc=%u ns_inc=%u reader_inc=", cetrafs_le32(in.lock_owner_incarnation),
               cetrafs_le32(in.ns_lock_incarnation));
        for (unsigned b = 0; b < 64; b++)
            if (m & (1ULL << b))
                printf("%u:%u,", b, cetrafs_le32(in.read_open_incarnation[b]));
        printf("\n");
        close(fd);
        return 0;
    }

    if (rec_dump) {
        /* mtime in whole seconds (floored), as stat %Y prints it;
         * mtime_ns the record's own signed nanoseconds. */
        int64_t mns = (int64_t) cetrafs_le64(in.mtime);
        int64_t msec = mns / CETRAFS_TIME_NS - (mns % CETRAFS_TIME_NS < 0);

        printf("size=%" PRIu64 " nlink=%u dirent_seq=%" PRIu64 " generation=%" PRIu64 " mtime=%" PRId64
               " mtime_ns=%" PRId64 " flags=0x%x blocks=%" PRIu64 "\n",
               (uint64_t) cetrafs_le64(in.size), cetrafs_le32(in.nlink),
               (uint64_t) cetrafs_le64(in.dirent_seq), (uint64_t) cetrafs_le64(in.generation),
               msec, mns, cetrafs_le32(in.flags), (uint64_t) cetrafs_le64(in.blocks));
        close(fd);
        return 0;
    }

    if (dump_only) {
        /* The lock fields, in exactly the shape the kernel suites
         * compare against -- do not extend this line. A scenario that
         * needs the record's own fields asks for them with --rec
         * below. */
        printf("owner=%u mode=%u ns_owner=%u readers=0x%" PRIx64 "\n", cetrafs_le32(in.lock_owner_node), cetrafs_le32(in.lock_mode),
               cetrafs_le32(in.ns_lock_owner), (uint64_t) cetrafs_le64(in.read_open_nodes));
        close(fd);
        return 0;
    }

    bool ns_mode = (strcmp(argv[3], "--ns") == 0);
    bool reader_mode = (strcmp(argv[3], "--reader") == 0);
    bool suspended_mode = (strcmp(argv[3], "--suspended") == 0);
    bool mark_only = (strcmp(argv[3], "--mark-only") == 0);
    bool unreader = (strcmp(argv[3], "--unreader") == 0);
    bool writer_mode = (strcmp(argv[3], "--writer") == 0);
    uint32_t owner = 0, lock_mode = 0;

    if (unreader) {
        /* A peer withdrawing its presence bit (its close, or its
         * re-attach sweep): clear the bit and its writer mark. */
        uint64_t bit = 1ULL << (strtoul(argv[4], NULL, 0) % 64);

        in.read_open_nodes = cetrafs_cpu_to_le64(cetrafs_le64(in.read_open_nodes) & ~bit);
        in.suspended_writer_nodes = cetrafs_cpu_to_le64(cetrafs_le64(in.suspended_writer_nodes) & ~bit);
        in.write_open_nodes = cetrafs_cpu_to_le64(cetrafs_le64(in.write_open_nodes) & ~bit);
        in.read_open_incarnation[strtoul(argv[4], NULL, 0) % 64] = cetrafs_cpu_to_le32(0);
        reader_mode = true; /* same report below */
    } else if (writer_mode) {
        /* A PEER holding the file open for write under nofilelock:
         * presence bit plus its writer bit (write_open_nodes). */
        uint64_t bit = 1ULL << (strtoul(argv[4], NULL, 0) % 64);

        in.read_open_nodes = cetrafs_cpu_to_le64(cetrafs_le64(in.read_open_nodes) | bit);
        in.write_open_nodes = cetrafs_cpu_to_le64(cetrafs_le64(in.write_open_nodes) | bit);
        in.read_open_incarnation[strtoul(argv[4], NULL, 0) % 64] = cetrafs_cpu_to_le32(plant_inc);
        reader_mode = true; /* same report below */
    } else if (mark_only) {
        /* A writer mark with NO presence bit under it: the state fsck
         * must report (the mark is always a subset of the mask). */
        in.suspended_writer_nodes =
            cetrafs_cpu_to_le64(cetrafs_le64(in.suspended_writer_nodes) | (1ULL << (strtoul(argv[4], NULL, 0) % 64)));
        suspended_mode = true; /* same report below */
    } else if (suspended_mode) {
        /* Simulate a PEER that suspended its write lock for a handoff
         * and is still writing: presence bit plus writer mark. */
        uint64_t bit = 1ULL << (strtoul(argv[4], NULL, 0) % 64);

        in.read_open_nodes = cetrafs_cpu_to_le64(cetrafs_le64(in.read_open_nodes) | bit);
        in.suspended_writer_nodes = cetrafs_cpu_to_le64(cetrafs_le64(in.suspended_writer_nodes) | bit);
        in.read_open_incarnation[strtoul(argv[4], NULL, 0) % 64] = cetrafs_cpu_to_le32(plant_inc);
    } else if (reader_mode) {
        /* Simulate a PEER holding this file open for read: set its bit
         * in the presence mask. */
        in.read_open_nodes = cetrafs_cpu_to_le64(cetrafs_le64(in.read_open_nodes) | (1ULL << (strtoul(argv[4], NULL, 0) % 64)));
        in.read_open_incarnation[strtoul(argv[4], NULL, 0) % 64] = cetrafs_cpu_to_le32(plant_inc);
    } else if (ns_mode) {
        in.ns_lock_owner = cetrafs_cpu_to_le32((uint32_t) strtoul(argv[4], NULL, 0));
        in.ns_lock_incarnation =
            cetrafs_cpu_to_le32(cetrafs_le32(in.ns_lock_owner) == CETRAFS_NODE_ID_NONE ? 0 : plant_inc);
    } else {
        owner = (uint32_t) strtoul(argv[3], NULL, 0);
        lock_mode = (uint32_t) strtoul(argv[4], NULL, 0);
        in.lock_owner_node = cetrafs_cpu_to_le32(owner);
        in.lock_mode = cetrafs_cpu_to_le32(lock_mode);
        in.lock_owner_incarnation = cetrafs_cpu_to_le32(lock_mode ? plant_inc : 0);
    }
    cetrafs_inode_stamp_crcs_us(&in); /* v0x0005 */

    pwrite_all(fd, &in, sizeof(in), ino_off);
    close(fd);

    if (reader_mode || suspended_mode)
        printf("inode_lock_poke: ino=%" PRIu64 " read_open_nodes -> 0x%" PRIx64 " suspended_writer_nodes -> 0x%" PRIx64 "\n",
               ino, (uint64_t) cetrafs_le64(in.read_open_nodes), (uint64_t) cetrafs_le64(in.suspended_writer_nodes));
    else if (ns_mode)
        printf("inode_lock_poke: ino=%" PRIu64 " ns_lock_owner -> %u\n", ino, cetrafs_le32(in.ns_lock_owner));
    else
        printf("inode_lock_poke: ino=%" PRIu64 " lock_owner_node -> %u, lock_mode -> %u\n", ino, owner, lock_mode);
    return 0;
}
