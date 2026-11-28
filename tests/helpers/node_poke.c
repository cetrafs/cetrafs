// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * node_poke.c -- test-only helper: set (or read back) a Node Registry
 * row's state/hb_seq/last_seen/node_uuid on a raw cetrafs image,
 * correctly recomputing its checksum so the kernel module accepts the
 * result.
 *
 * Exists solely so tests/mount_test.sh can simulate "a different node
 * registered here, but its heartbeat has gone stale" (timeout-based ZG/lock reclaim)
 * without hand-deriving cetrafs_node_entry_t's on-disk offsets -- same approach as
 * zg_poke.c/inode_lock_poke.c. Not part of the normal build; compiled
 * ad hoc by the test script.
 *
 * Usage:
 *   node_poke <image> <row> <state> <uuid_byte_hex> <last_seen_unix>  -- write
 *   node_poke <image> <row>                                           -- dump
 *
 * The dump form is read-only (no checksum rewrite) and prints
 * "state=X hb_seq=Y last_seen=Z" -- used to confirm this node's own row
 * actually gets a periodic heartbeat renewal (hb_seq/last_seen
 * advancing across a sleep) rather than being written once and never
 * touched again. Safe to call while mounted for the same reason as
 * inode_lock_poke.c's dump mode: the kernel writes this row through
 * sync_dirty_buffer(), so a direct read of the backing device always
 * sees the latest value.
 */
#include <fcntl.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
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
    /* The 6-arg form also sets hb_interval_secs, so a test can pose as a
     * peer that beats more slowly than the observer's own window -- the
     * case that used to get a live node declared dead. */
    if (argc != 3 && argc != 4 && argc != 5 && argc != 6 && argc != 7) {
        fprintf(stderr,
                "usage: %s <image> <row> [<state> <uuid_byte_hex> <last_seen_unix>]\n"
                "       %s <image> <row> --bump-fence <n>   (simulate a peer revoking this row's lease)\n"
                "       %s <image> <row> --beat             (advance hb_seq, i.e. impersonate a live node)\n"
                "       %s <image> <row> --beat-keep-time   (same, but leave last_seen alone: a SKEWED live node)\n"
                "       %s <image> <row> --label <text>     (fill the label field with <text>, NO terminating NUL)\n"
                "       %s <image> <row> --caps <bits>      (set the advertised CETRAFS_NODE_CAP_* bits)\n"
                "       %s <image> <row> --stale <secs>     (set the advertised stale_secs)\n"
                "       %s <image> <row> --depart <n>       (set the recorded departure: 0 none, 1 clean, 2 dead)\n"
                "       %s <image> <row> --frees <n>        (set frees_inflight)\n"
                "       %s <image> <row> --inc <n>          (set the row's incarnation)\n"
                "       %s <image> <row> --mode <n>         (set the advertised file_lock_mode: 1 on, 2 off)\n"
                "       %s <image> <row> --copy-from <src>  (make this row a copy of row <src>)\n"
                "       %s <image> <row> --flip-free        (state reads FREE, checksum left as it was)\n",
                argv[0], argv[0], argv[0], argv[0], argv[0], argv[0], argv[0], argv[0], argv[0], argv[0], argv[0], argv[0],
                argv[0]);
        return 2;
    }

    const char *path = argv[1];
    uint32_t row = (uint32_t) strtoul(argv[2], NULL, 0);
    bool dump_only = (argc == 3);

    int fd = open(path, dump_only ? O_RDONLY : O_RDWR);
    if (fd < 0) {
        perror("open");
        return 1;
    }

    /* NODE_POKE_SB=<file>: take the geometry from a saved copy of the
     * superblock instead of block 0. A mounted node keeps beating off
     * the geometry it read at mount, block 0 or no block 0 -- and mkfs
     * zeroes block 0 before it watches for exactly such a node. */
    cetrafs_superblock_t sb;
    const char *sbfile = getenv("NODE_POKE_SB");

    if (sbfile) {
        int sfd = open(sbfile, O_RDONLY);

        if (sfd < 0) {
            perror("NODE_POKE_SB");
            return 1;
        }
        pread_all(sfd, &sb, sizeof(sb), 0);
        close(sfd);
    } else {
        pread_all(fd, &sb, sizeof(sb), 0);
    }

    if (row >= cetrafs_le32(sb.node_table_count)) {
        fprintf(stderr, "row %u out of range (node_table_count=%u)\n", row, cetrafs_le32(sb.node_table_count));
        return 1;
    }

    off_t row_off = (off_t) (cetrafs_le64(sb.node_table_start) + row) * CETRAFS_BLOCK_SIZE /* v0x0007: one row per block */;

    cetrafs_node_entry_t ne;
    pread_all(fd, &ne, sizeof(ne), row_off);

    if (dump_only) {
        printf("state=%u hb_seq=%" PRIu64 " last_seen=%" PRIu64 " fence_epoch=%" PRIu64 " hb_interval=%u caps=0x%x mode=%u "
               "departure=%u incarnation=%u stale_secs=%u fenced_by=%u fence_reason=%u fenced_at=%" PRIu64
               " cas_stamp=%" PRIu64 "\n",
               cetrafs_le32(ne.state), cetrafs_le64(ne.hb_seq), cetrafs_le64(ne.last_seen), cetrafs_le64(ne.fence_epoch),
               cetrafs_le32(ne.hb_interval_secs), cetrafs_le32(ne.caps), cetrafs_le32(ne.file_lock_mode),
               cetrafs_le32(ne.departure), cetrafs_le32(ne.incarnation), cetrafs_le32(ne.stale_secs),
               cetrafs_le32(ne.fenced_by), cetrafs_le32(ne.fence_reason), cetrafs_le64(ne.fenced_at),
               cetrafs_le64(ne.cas_stamp));
        close(fd);
        return 0;
    }

    /* --bump-fence: leave the row otherwise untouched and only advance
     * fence_epoch, exactly as a peer reclaiming something from this node
     * would (node.c's cetrafs_node_fence_peer). */
    /* --beat: advance this row's heartbeat counter the way a live node's
     * own tick would. Staleness is decided by watching hb_seq move, so
     * this is the only way a test can impersonate a node that is still
     * alive -- a timestamp no longer proves anything. */
    /* --beat-keep-time: advance hb_seq but leave last_seen exactly as it
     * is. This is a peer whose CLOCK disagrees with ours while it is
     * perfectly healthy -- the shape that used to get such a node
     * declared dead and its claims stolen. */
    /* Both beats also clear the recorded departure: a node that beats is
     * mounted, which is departure NONE (format 0x000A), and a suite that
     * beats a row to make it look crashed or live means exactly that. */
    if (argc == 4 && strcmp(argv[3], "--beat-keep-time") == 0) {
        ne.hb_seq = cetrafs_cpu_to_le64(cetrafs_le64(ne.hb_seq) + 1);
        ne.departure = cetrafs_cpu_to_le32(CETRAFS_NODE_DEPART_NONE);
        ne.checksum = 0;
        ne.checksum = cetrafs_cpu_to_le64(crc32c_struct(&ne, sizeof(ne), offsetof(cetrafs_node_entry_t, checksum), sizeof(cetrafs_le64(ne.checksum))));
        pwrite_all(fd, &ne, sizeof(ne), row_off);
        close(fd);
        printf("node_poke: row %u hb_seq -> %" PRIu64 " (last_seen untouched)\n", row, cetrafs_le64(ne.hb_seq));
        return 0;
    }

    if (argc == 4 && strcmp(argv[3], "--beat") == 0) {
        ne.hb_seq = cetrafs_cpu_to_le64(cetrafs_le64(ne.hb_seq) + 1);
        ne.last_seen = cetrafs_cpu_to_le64((uint64_t) time(NULL));
        ne.departure = cetrafs_cpu_to_le32(CETRAFS_NODE_DEPART_NONE);
        ne.checksum = 0;
        ne.checksum = cetrafs_cpu_to_le64(crc32c_struct(&ne, sizeof(ne), offsetof(cetrafs_node_entry_t, checksum), sizeof(cetrafs_le64(ne.checksum))));
        pwrite_all(fd, &ne, sizeof(ne), row_off);
        close(fd);
        printf("node_poke: row %u hb_seq -> %" PRIu64 "\n", row, cetrafs_le64(ne.hb_seq));
        return 0;
    }

    /* --copy-from <src>: this row becomes a copy of row <src>, checksum
     * restamped -- the only way to give a row THIS machine's identity,
     * which a test cannot spell (node_uuid is a load-time parameter). */
    if (argc == 5 && strcmp(argv[3], "--copy-from") == 0) {
        uint32_t src = (uint32_t) strtoul(argv[4], NULL, 0);

        if (src >= cetrafs_le32(sb.node_table_count))
            return 2;
        pread_all(fd, &ne, sizeof(ne), (off_t) (cetrafs_le64(sb.node_table_start) + src) * CETRAFS_BLOCK_SIZE);
        ne.checksum = 0;
        ne.checksum = cetrafs_cpu_to_le64(crc32c_struct(&ne, sizeof(ne), offsetof(cetrafs_node_entry_t, checksum), sizeof(cetrafs_le64(ne.checksum))));
        pwrite_all(fd, &ne, sizeof(ne), row_off);
        close(fd);
        printf("node_poke: row %u copied from row %u\n", row, src);
        return 0;
    }

    /* --badsum: flip the row's checksum and NOTHING else. The fields
     * stay plausible, so only the reader's checksum verification can
     * catch it -- the same discrimination argument as inode_block_poke's
     * `corrupt` mode. Restoring is any ordinary write of the row (every
     * other mode restamps a correct checksum). */
    /* --flip-free: the state field reads FREE, nothing else changes and
     * the checksum is not restamped -- one flipped field of a live row
     * (audit 2026-11-15 BM-36). */
    if (argc == 4 && strcmp(argv[3], "--flip-free") == 0) {
        ne.state = cetrafs_cpu_to_le32(CETRAFS_NODE_STATE_FREE);
        pwrite_all(fd, &ne, sizeof(ne), row_off);
        close(fd);
        printf("node_poke: row %u state -> FREE, checksum left\n", row);
        return 0;
    }
    /* --highsum: the same, in the high half only -- the low 32 bits still
     * match the CRC, which is all a verifier that truncates compares. */
    if (argc == 4 && (strcmp(argv[3], "--badsum") == 0 || strcmp(argv[3], "--highsum") == 0)) {
        ne.checksum = cetrafs_cpu_to_le64(cetrafs_le64(ne.checksum) ^
                                          (strcmp(argv[3], "--highsum") == 0 ? 0xFFFF00000000ULL : 0xFFFFFFFFULL));
        pwrite_all(fd, &ne, sizeof(ne), row_off);
        close(fd);
        printf("node_poke: row %u checksum invalidated\n", row);
        return 0;
    }

    /* --label: the field's bytes exactly as given, repeated to fill all
     * of it, with no terminating NUL -- a row a reader must not trust to
     * end inside its field. Checksum restamped: the row is VALID. */
    if (argc == 5 && strcmp(argv[3], "--label") == 0) {
        size_t n = strlen(argv[4]);

        if (n == 0)
            return 2;
        for (size_t i = 0; i < sizeof(ne.label); i++)
            ne.label[i] = argv[4][i % n];
        ne.checksum = 0;
        ne.checksum = cetrafs_cpu_to_le64(crc32c_struct(&ne, sizeof(ne), offsetof(cetrafs_node_entry_t, checksum), sizeof(cetrafs_le64(ne.checksum))));
        pwrite_all(fd, &ne, sizeof(ne), row_off);
        close(fd);
        printf("node_poke: row %u label filled, unterminated\n", row);
        return 0;
    }

    /* --label0 <text>: the label as a claim writes it (snprintf into the
     * field): the text, NUL-terminated, the rest of the field zero. */
    if (argc == 5 && strcmp(argv[3], "--label0") == 0) {
        if (strlen(argv[4]) >= sizeof(ne.label))
            return 2;
        memset(ne.label, 0, sizeof(ne.label));
        memcpy(ne.label, argv[4], strlen(argv[4]));
        ne.checksum = 0;
        ne.checksum = cetrafs_cpu_to_le64(crc32c_struct(&ne, sizeof(ne), offsetof(cetrafs_node_entry_t, checksum), sizeof(cetrafs_le64(ne.checksum))));
        pwrite_all(fd, &ne, sizeof(ne), row_off);
        close(fd);
        printf("node_poke: row %u label set\n", row);
        return 0;
    }

    /* --fence <by> <reason>: a peer's fence as the fencer writes it -- the
     * epoch moves, and the row says who, why and when (fenced_by,
     * fence_reason, fenced_at). Checksum restamped: the row is VALID. */
    if (argc == 6 && strcmp(argv[3], "--fence") == 0) {
        ne.fence_epoch = cetrafs_cpu_to_le64(cetrafs_le64(ne.fence_epoch) + 1);
        ne.fenced_by = cetrafs_cpu_to_le32((uint32_t) strtoul(argv[4], NULL, 0));
        ne.fence_reason = cetrafs_cpu_to_le32((uint32_t) strtoul(argv[5], NULL, 0));
        ne.fenced_at = cetrafs_cpu_to_le64((uint64_t) time(NULL));
        ne.checksum = 0;
        ne.checksum = cetrafs_cpu_to_le64(crc32c_struct(&ne, sizeof(ne), offsetof(cetrafs_node_entry_t, checksum), sizeof(cetrafs_le64(ne.checksum))));
        pwrite_all(fd, &ne, sizeof(ne), row_off);
        close(fd);
        printf("node_poke: row %u fenced by row %s, reason %s, epoch -> %" PRIu64 "\n", row, argv[4], argv[5],
               cetrafs_le64(ne.fence_epoch));
        return 0;
    }

    /* --uuid <32 hex>: the row's node_uuid exactly as given (a claim's
     * nonce, a machine id). Checksum restamped: the row is VALID. */
    if (argc == 5 && strcmp(argv[3], "--uuid") == 0) {
        if (strlen(argv[4]) != 2 * sizeof(ne.node_uuid))
            return 2;
        for (size_t i = 0; i < sizeof(ne.node_uuid); i++) {
            unsigned int b;

            if (sscanf(argv[4] + 2 * i, "%2x", &b) != 1)
                return 2;
            ne.node_uuid[i] = (uint8_t) b;
        }
        ne.checksum = 0;
        ne.checksum = cetrafs_cpu_to_le64(crc32c_struct(&ne, sizeof(ne), offsetof(cetrafs_node_entry_t, checksum), sizeof(cetrafs_le64(ne.checksum))));
        pwrite_all(fd, &ne, sizeof(ne), row_off);
        close(fd);
        printf("node_poke: row %u uuid set\n", row);
        return 0;
    }

    /* --caps: set the row's advertised capability bits (a peer mounted
     * without atomic CAW advertises CETRAFS_NODE_CAP_NO_CAW). */
    if (argc == 5 && strcmp(argv[3], "--caps") == 0) {
        ne.caps = cetrafs_cpu_to_le32((uint32_t) strtoul(argv[4], NULL, 0));
        ne.checksum = 0;
        ne.checksum = cetrafs_cpu_to_le64(crc32c_struct(&ne, sizeof(ne), offsetof(cetrafs_node_entry_t, checksum), sizeof(cetrafs_le64(ne.checksum))));
        pwrite_all(fd, &ne, sizeof(ne), row_off);
        close(fd);
        printf("node_poke: row %u caps -> 0x%x\n", row, cetrafs_le32(ne.caps));
        return 0;
    }

    /* --frees: set the row's frees_inflight (a node between a publish
     * and the frees it owes, tests/kernel/scrub_stale_row_frees.sh). */
    if (argc == 5 && strcmp(argv[3], "--frees") == 0) {
        ne.frees_inflight = cetrafs_cpu_to_le32((uint32_t) strtoul(argv[4], NULL, 0));
        ne.checksum = 0;
        ne.checksum = cetrafs_cpu_to_le64(crc32c_struct(&ne, sizeof(ne), offsetof(cetrafs_node_entry_t, checksum), sizeof(cetrafs_le64(ne.checksum))));
        pwrite_all(fd, &ne, sizeof(ne), row_off);
        close(fd);
        printf("node_poke: row %u frees_inflight -> %u\n", row, cetrafs_le32(ne.frees_inflight));
        return 0;
    }

    /* --inc: set the row's incarnation (a new mount of that node). */
    if (argc == 5 && strcmp(argv[3], "--inc") == 0) {
        ne.incarnation = cetrafs_cpu_to_le32((uint32_t) strtoul(argv[4], NULL, 0));
        ne.checksum = 0;
        ne.checksum = cetrafs_cpu_to_le64(crc32c_struct(&ne, sizeof(ne), offsetof(cetrafs_node_entry_t, checksum), sizeof(cetrafs_le64(ne.checksum))));
        pwrite_all(fd, &ne, sizeof(ne), row_off);
        close(fd);
        printf("node_poke: row %u incarnation -> %u\n", row, cetrafs_le32(ne.incarnation));
        return 0;
    }

    /* --depart: set the row's recorded departure (CETRAFS_NODE_DEPART_*). */
    if (argc == 5 && strcmp(argv[3], "--depart") == 0) {
        ne.departure = cetrafs_cpu_to_le32((uint32_t) strtoul(argv[4], NULL, 0));
        ne.checksum = 0;
        ne.checksum = cetrafs_cpu_to_le64(crc32c_struct(&ne, sizeof(ne), offsetof(cetrafs_node_entry_t, checksum), sizeof(cetrafs_le64(ne.checksum))));
        pwrite_all(fd, &ne, sizeof(ne), row_off);
        close(fd);
        printf("node_poke: row %u departure -> %u\n", row, cetrafs_le32(ne.departure));
        return 0;
    }

    /* --stale: set the row's advertised stale window (what a node
     * running with that stale_secs writes on every beat). */
    if (argc == 5 && strcmp(argv[3], "--stale") == 0) {
        ne.stale_secs = cetrafs_cpu_to_le32((uint32_t) strtoul(argv[4], NULL, 0));
        ne.checksum = 0;
        ne.checksum = cetrafs_cpu_to_le64(crc32c_struct(&ne, sizeof(ne), offsetof(cetrafs_node_entry_t, checksum), sizeof(cetrafs_le64(ne.checksum))));
        pwrite_all(fd, &ne, sizeof(ne), row_off);
        close(fd);
        printf("node_poke: row %u stale_secs -> %u\n", row, cetrafs_le32(ne.stale_secs));
        return 0;
    }

    /* --mode: set the row's advertised cluster file-lock mode (what a
     * node mounted with or without nofilelock writes). */
    if (argc == 5 && strcmp(argv[3], "--mode") == 0) {
        ne.file_lock_mode = cetrafs_cpu_to_le32((uint32_t) strtoul(argv[4], NULL, 0));
        ne.checksum = 0;
        ne.checksum = cetrafs_cpu_to_le64(crc32c_struct(&ne, sizeof(ne), offsetof(cetrafs_node_entry_t, checksum), sizeof(cetrafs_le64(ne.checksum))));
        pwrite_all(fd, &ne, sizeof(ne), row_off);
        close(fd);
        printf("node_poke: row %u file_lock_mode -> %u\n", row, cetrafs_le32(ne.file_lock_mode));
        return 0;
    }

    if (argc == 5 && strcmp(argv[3], "--bump-fence") == 0) {
        ne.fence_epoch = cetrafs_cpu_to_le64(cetrafs_le64(ne.fence_epoch) + (strtoull(argv[4], NULL, 0)));
        ne.checksum = 0;
        ne.checksum = cetrafs_cpu_to_le64(crc32c_struct(&ne, sizeof(ne), offsetof(cetrafs_node_entry_t, checksum), sizeof(cetrafs_le64(ne.checksum))));
        pwrite_all(fd, &ne, sizeof(ne), row_off);
        close(fd);
        printf("node_poke: row %u fence_epoch -> %" PRIu64 "\n", row, cetrafs_le64(ne.fence_epoch));
        return 0;
    }

    uint32_t state = (uint32_t) strtoul(argv[3], NULL, 0);
    uint8_t uuid_byte = (uint8_t) strtoul(argv[4], NULL, 16);
    uint64_t last_seen = strtoull(argv[5], NULL, 0);

    memset(&ne, 0, sizeof(ne));
    /* FREE is written as every writer that gives a row back writes it:
     * all zeros, no checksum. A FREE row with anything in it is a
     * damaged live row (fsck says so, audit 2026-11-22 N-165); plant
     * one with NODE_POKE_FREE_DIRTY=1 in the environment. */
    if (state == CETRAFS_NODE_STATE_FREE && !getenv("NODE_POKE_FREE_DIRTY")) {
        pwrite_all(fd, &ne, sizeof(ne), row_off);
        close(fd);
        printf("node_poke: row=%u state=0 (blank)\n", row);
        return 0;
    }
    memset(ne.node_uuid, uuid_byte, sizeof(ne.node_uuid));
    ne.state = cetrafs_cpu_to_le32(state);
    ne.hb_seq = cetrafs_cpu_to_le64(1);
    ne.last_seen = cetrafs_cpu_to_le64(last_seen);
    /* A last_seen of 0 plants a node that left cleanly: since format
     * 0x000A that is departure = CLEAN, not the timestamp itself, and
     * every suite that plants a departed row says it this way. */
    if (!last_seen)
        ne.departure = cetrafs_cpu_to_le32(CETRAFS_NODE_DEPART_CLEAN);
    if (argc == 7)
        ne.hb_interval_secs = cetrafs_cpu_to_le32((uint32_t) strtoul(argv[6], NULL, 0));
    ne.checksum = 0;
    ne.checksum = cetrafs_cpu_to_le64(crc32c_struct(&ne, sizeof(ne), offsetof(cetrafs_node_entry_t, checksum), sizeof(cetrafs_le64(ne.checksum))));

    pwrite_all(fd, &ne, sizeof(ne), row_off);
    close(fd);

    printf("node_poke: row=%u state=%u uuid_byte=%02x last_seen=%" PRIu64 " hb_interval=%u\n", row, state,
           uuid_byte, last_seen, cetrafs_le32(ne.hb_interval_secs));
    return 0;
}
