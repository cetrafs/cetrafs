// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-cetrafs-Proprietary
/*
 * cetrafs_id -- tell udev that a block device holds a cetrafs volume.
 *
 * libblkid has no cetrafs probe, so udev's own (60-persistent-storage)
 * leaves a cetrafs volume with no ID_FS_TYPE, no UUID and no
 * /dev/disk/by-uuid or by-label link. 61-cetrafs.rules runs this on
 * the devices libblkid did not recognise, and it prints the same
 * properties libblkid would:
 *
 *   ID_FS_TYPE=cetrafs  ID_FS_USAGE=filesystem  ID_FS_VERSION
 *   ID_FS_UUID[_ENC]    ID_FS_LABEL[_ENC]       ID_FS_BLOCKSIZE  ID_FS_SIZE
 *
 * It runs on every block device of every host at every event, so it
 * reads one block, writes nothing, and takes no lock or exclusive open:
 * the device may be a mounted volume, a multipath member or busy. The
 * read goes past this host's page cache (cetrafs_pread_device()): block
 * 0 is written by other hosts -- mkfs, label.cetra, a grow -- and a
 * cached copy would link the volume under a label it no longer has.
 *
 * Only a superblock that verifies is named -- magic, size and CRC32C:
 * four bytes of magic at offset 0 alone would sooner or later name a
 * stranger's disk. A block 0 that does not verify prints nothing; the
 * volume's copy at block 2048 is for fsck to restore from, not for udev
 * to link to.
 *
 * Exit 0 always but on a usage error (2): the properties on stdout when
 * the device is a cetrafs volume, nothing when it is not or cannot be
 * read (the reason on stderr, which udev keeps at debug level). udev
 * reports a helper that exits nonzero, and this one runs on every disk
 * that is not ours.
 */
#define _GNU_SOURCE /* O_DIRECT, for devutil.h */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "cetrafs.h"
#include "crc32c.h"
#include "devutil.h"
#include "fslabel.h"

/* udev's whitelist for an _ENC value (blkid_encode_string()): ASCII
 * letters, digits and these; every other byte of a valid UTF-8 sequence
 * is kept, anything else becomes \xNN. */
static int id_plain(unsigned char c)
{
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || strchr("#+-.:=@_", c);
}

static void id_print_enc(const char *key, const char *v)
{
    const unsigned char *s = (const unsigned char *) v;
    size_t len = strlen(v), i = 0, n;

    printf("%s=", key);
    while (i < len) {
        if (s[i] && id_plain(s[i])) {
            putchar(s[i++]);
            continue;
        }
        n = s[i] >= 0x80 ? cetrafs_utf8_seq(s + i, len - i) : 0;
        if (n > 1) {
            fwrite(s + i, 1, n, stdout);
            i += n;
            continue;
        }
        printf("\\x%02x", s[i++]);
    }
    putchar('\n');
}

/* ID_FS_LABEL as udev's blkid builtin gives it (blkid_safe_string()):
 * trailing white space dropped, other white space and anything outside
 * printable ASCII or valid UTF-8 replaced by '_'. */
static void id_print_safe(const char *key, const char *v)
{
    const unsigned char *s = (const unsigned char *) v;
    size_t len = strlen(v), i = 0, n;

    while (len && (s[len - 1] == ' ' || s[len - 1] == '\t'))
        len--;
    printf("%s=", key);
    while (i < len) {
        if (s[i] > 0x20 && s[i] < 0x7f) {
            putchar(s[i++]);
            continue;
        }
        n = s[i] >= 0x80 ? cetrafs_utf8_seq(s + i, len - i) : 0;
        if (n > 1) {
            fwrite(s + i, 1, n, stdout);
            i += n;
            continue;
        }
        putchar('_');
        i++;
    }
    putchar('\n');
}

int main(int argc, char **argv)
{
    unsigned char blk[CETRAFS_BLOCK_SIZE];
    cetrafs_superblock_t sb;
    char uuid[37], label[CETRAFS_FS_LABEL_LEN + 1];
    ssize_t got;
    int fd;

    if (argc != 2 || argv[1][0] == '-') {
        fprintf(stderr, "Usage: %s <device>\n", argv[0]);
        return 2;
    }
    fd = open(argv[1], O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
        fprintf(stderr, "%s: %s\n", argv[1], strerror(errno));
        return 0;
    }
    got = cetrafs_pread_device(fd, blk, sizeof(blk), 0);
    close(fd);
    if (got < 0) {
        fprintf(stderr, "%s: %s\n", argv[1], strerror(errno));
        return 0;
    }
    if ((size_t) got < sizeof(sb))
        return 0; /* too small to hold one */
    memcpy(&sb, blk, sizeof(sb));
    if (cetrafs_le32(sb.magic) != (uint32_t) CETRAFS_MAGIC || cetrafs_le16(sb.sb_bytes) != sizeof(sb) ||
        (uint32_t) cetrafs_le64(sb.checksum) !=
            crc32c_struct(&sb, sizeof(sb), offsetof(cetrafs_superblock_t, checksum), sizeof(sb.checksum)))
        return 0;

    cetrafs_uuid_str(sb.uuid, uuid);
    cetrafs_fs_label_get(&sb, label);
    printf("ID_FS_TYPE=cetrafs\n");
    printf("ID_FS_USAGE=filesystem\n");
    printf("ID_FS_VERSION=0x%04X\n", (unsigned) cetrafs_le16(sb.version));
    printf("ID_FS_UUID=%s\nID_FS_UUID_ENC=%s\n", uuid, uuid);
    if (label[0] && !cetrafs_fs_label_invalid(label, strlen(label))) {
        id_print_safe("ID_FS_LABEL", label);
        id_print_enc("ID_FS_LABEL_ENC", label);
    }
    printf("ID_FS_BLOCKSIZE=%" PRIu32 "\n", cetrafs_le32(sb.block_size));
    printf("ID_FS_SIZE=%" PRIu64 "\n", cetrafs_le64(sb.total_blocks) * (uint64_t) cetrafs_le32(sb.block_size));
    return 0;
}
