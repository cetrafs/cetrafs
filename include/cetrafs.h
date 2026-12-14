/* SPDX-License-Identifier: GPL-2.0-or-later OR AGPL-3.0-or-later OR LicenseRef-cetrafs-Proprietary */
/*
 * cetrafs.h — on-disk structures & constants.
 *
 * The single source of truth for the on-disk format, shared verbatim by
 * the kernel module and the userspace tools. CETRAFS_VERSION (below) is
 * the format version; it is bumped freely and, as a rule, never
 * migrated (pre-1.0, no backward compatibility -- reformat to move
 * between versions). CETRAFS_VERSION_MIN once opened a window for the
 * 0x0008 -> 0x0009 step; it is closed, see the comment on it.
 *
 * Shape of the format:
 *  - Default Block Group (BG) size 1 GiB (mkfs can override).
 *  - Global inode space: one global inode bitmap + one global inode table.
 *  - Per-NODE journals (one private slice per Node Registry row); BGs and
 *    ZGs do not have their own journals.
 *  - Dense bitmaps (global inode bitmap; per-BG data bitmaps).
 *  - Fixed-size dirents.
 *  - ext4-style extent tree (header + leaves/index, depth 0-3).
 *  - Cross-node mutual exclusion is atomic COMPARE AND WRITE (caw.c); a
 *    device without it can only be mounted single-node (the mount gate
 *    enforces that).
 *
 * ENDIANNESS: the on-disk format is little-endian and PORTABLE across
 * host byte order. Every multi-byte field is __le16/__le32/__le64 and
 * MUST be accessed through the cetrafs_le*()/cetrafs_cpu_to_le*() helpers
 * below -- never read or written raw. `make endian-check` runs sparse
 * (>= 0.6.5) over the kernel module, the userspace tools AND the test
 * poke helpers, flagging any raw __le access or wrong-direction
 * conversion as a type error; it is 0 and must stay 0. (The all-__le
 * migration from the earlier __le/plain-native mix is complete -- see
 * git history.) checksums are stored cpu_to_le of the CRC, so a volume
 * written by a little-endian node verifies identically on a big-endian
 * one and vice versa.
 */

#ifndef CETRAFS_LAYOUT_H
#define CETRAFS_LAYOUT_H

#ifdef __KERNEL__
# include <linux/types.h>
# include <linux/bug.h>    /* WARN_ONCE, for cetrafs_extent_pack_len() */
# include <linux/stddef.h> /* offsetof, for the record-layout asserts */
# define CETRA_PACKED __packed
#else
# include <stddef.h> /* offsetof, for the record-layout asserts */
  /* Userspace: try to use the __le* from the linux headers if available
   * altrimenti fai fallback. */
# ifdef __CHECKER__
   /* sparse does not implement __has_include, and skips the plain
    * fallback typedefs below so raw __le access is flagged -- so it must
    * get the real __bitwise __le* from here. Pull them explicitly (the
    * header has its own include guard, so a file that also includes a
    * linux header is unaffected). */
#  include <linux/types.h>
#  define CETRA_HAVE_LINUX_LE_TYPES 1
# elif defined(__has_include)
#  if __has_include(<linux/types.h>)
#   include <linux/types.h>              /* porta __le16/__le32/__le64 */
#   define CETRA_HAVE_LINUX_LE_TYPES 1
#  endif
# endif
# include <stdint.h>
  typedef uint8_t  u8;
  typedef uint16_t u16;
  typedef uint32_t u32;
  typedef uint64_t u64;
  /* Under sparse (__CHECKER__), <linux/types.h>'s __le* are __bitwise and
   * must be the ones in scope so raw access is flagged; defining our own
   * plain typedefs then would both lose the check and clash. So the
   * fallback is only for a plain compiler that genuinely lacks them. */
# if !defined(CETRA_HAVE_LINUX_LE_TYPES) && !defined(__CHECKER__)
  typedef u16 __le16;
  typedef u32 __le32;
  typedef u64 __le64;
# endif
# define CETRA_PACKED __attribute__((packed))
# include <endian.h>
# include <string.h>   /* the shared inline record helpers below */
#endif

/* Portable little-endian field access, so the shared inline helpers below
 * convert correctly in both the kernel and the userspace tools. */
#ifdef __KERNEL__
# define cetrafs_le16(x)        le16_to_cpu(x)
# define cetrafs_le32(x)        le32_to_cpu(x)
# define cetrafs_le64(x)        le64_to_cpu(x)
# define cetrafs_cpu_to_le16(x) cpu_to_le16(x)
# define cetrafs_cpu_to_le32(x) cpu_to_le32(x)
# define cetrafs_cpu_to_le64(x) cpu_to_le64(x)
#elif defined(__CHECKER__)
/* Under sparse, glibc's le16toh() is a plain-int macro that would neither
 * strip nor require the __le __bitwise type -- so it cannot validate the
 * userspace tools the way le16_to_cpu()'s __force casts validate the
 * kernel. These __force variants give sparse the same checking for
 * userspace (a raw __le access is flagged, a wrong-direction conversion
 * is a type error); the real glibc path below is what actually compiles. */
# ifndef __force
#  define __force __attribute__((force))
# endif
# define cetrafs_le16(x)        ((__force u16) (x))
# define cetrafs_le32(x)        ((__force u32) (x))
# define cetrafs_le64(x)        ((__force u64) (x))
# define cetrafs_cpu_to_le16(x) ((__force __le16) (u16) (x))
# define cetrafs_cpu_to_le32(x) ((__force __le32) (u32) (x))
# define cetrafs_cpu_to_le64(x) ((__force __le64) (u64) (x))
#else
# define cetrafs_le16(x)        le16toh(x)
# define cetrafs_le32(x)        le32toh(x)
# define cetrafs_le64(x)        le64toh(x)
# define cetrafs_cpu_to_le16(x) htole16(x)
# define cetrafs_cpu_to_le32(x) htole32(x)
# define cetrafs_cpu_to_le64(x) htole64(x)
#endif

/* --------------------------- */
/* ---- General constants ---- */
/* --------------------------- */

#define CETRAFS_NAME                 "cetrafs"
#define CETRAFS_MAGIC                0xC4553770
/* Reset to 1: the 0x0001..0x000F run was development
 * churn, every step reformatted per the no-compat policy, so the
 * numbers carried no information worth keeping. Historical write-ups
 * (CLAUDE.md, docs) still say "format v0x000B" etc. about that era. */
#define CETRAFS_VERSION              0x000A

/*
 * The OLDEST on-disk version this build will mount, fsck or grow.
 *
 * Equal to CETRAFS_VERSION: only the current format mounts, and an older
 * volume is refused and must be reformatted (the pre-1.0 policy). It was
 * relaxed once, to 0x0008, so volumes from 0.8.x could be grown in place;
 * that window closed in 0.9.2.
 *
 * 0x000A (0.10.1): one format change landing every fix that needed
 * a field the format did not have -- see the history in
 * docs/ARCHITECTURE.md. growfs stamps CETRAFS_VERSION on what it grows;
 * "has this been grown?" is layout_gen, not the version. 0x000A also
 * carries the pending-free stamp (cetrafs_pending_free_t.free_gen and
 * cetrafs_block_group_t.free_gen; the queue entry is 32 bytes) and the
 * durable pending-discard flag (CETRAFS_BG_FLAG_DISCARD_PENDING).
 */
#define CETRAFS_VERSION_MIN          CETRAFS_VERSION

/*
 * The largest a Block Group may be, in blocks.
 *
 * Not a policy number: the in-core bitmaps that track a BG's blocks are
 * the kernel's `bitmap_*` API, whose indices and lengths are
 * `unsigned int`. A Block Group with more blocks than that cannot be
 * addressed by them at all -- the scrub's reference set cast the offset
 * down and marked the WRONG blocks as referenced, which makes it free
 * live ones. mkfs used to allow 1 PiB per group (2^38 blocks), 64 times
 * past the point where the index stops meaning anything.
 *
 * Enforced by mkfs when the geometry is chosen and again at mount, so a
 * crafted or hand-edited superblock is refused rather than truncated.
 */
#define CETRAFS_MAX_BG_SIZE_BLOCKS   0xFFFFFFFFULL

/* How many un-released namespace locks a node will remember and retry
 * on the heartbeat before giving up on the rest (kmod/fs.c's nsrel). */
#define CETRAFS_NSLOCK_DEFERRED_MAX  32U

#define CETRAFS_BLOCK_SIZE           4096U

/* CAS granularity (v0x0008): the smallest region an
 * atomic COMPARE AND WRITE can cover on any device we support is ONE
 * logical block, and the real deployment target reports 512 bytes with a
 * 1-block maximum (probed: "class=scsi logical_block_size=512
 * max_caw_blocks=1"). So any record that must be atomically
 * compare-and-swapped keeps its mutable ("hot") fields AND the checksum
 * covering them entirely within the first CETRAFS_HOT_SECTOR bytes of
 * its own block -- that whole sector is the CAS unit, supplied verbatim
 * as the compare image.
 *
 * Which records this applies to, and why the others don't need it:
 *  - inode record (1024 B on disk, a 652 B struct) and Node Registry row
 *    (144 B): already alone
 *    at offset 0 of their own block since v0x0007, with a zero-filled
 *    remainder, so their first sector is already a deterministic,
 *    self-checksummed CAS unit. No layout change was needed.
 *  - Zone Group record: multi-writer (ANY node claims/releases a ZG,
 *    and the owner rolls free-block deltas into it), 4096 B with one
 *    whole-struct checksum -- so it IS split below.
 *  - Block Group descriptor: NOT split, but its count writes ARE a CAS
 *    as of v0x0004. "Only the owner writes it" held per instant but not
 *    across an ownership transfer: a node declared stale while alive
 *    still flushed its counts over the counts the stealing peer's
 *    reconcile had just rewritten. All real fields sit inside the first
 *    sector (the CAS unit) and the rest of the block is zero by
 *    construction, which is what lets the whole-block checksum be
 *    recomputed from the sector image alone (alloc.c's
 *    cetrafs_bg_image_crc()).
 */
#define CETRAFS_HOT_SECTOR           512U
#define CETRAFS_FS_LABEL_LEN         32U /* cetrafs_superblock_t.label, in bytes */

#define CETRAFS_FILENAME_MAX         255

#define CETRAFS_XATTR_KEY_MAX        64
#define CETRAFS_XATTR_VALUE_MAX      256

#define CETRAFS_MAX_ZONE_GROUPS      255U
/* The most Block Groups a volume may have. A mount sizes its in-core layout
 * by the count before reading a single descriptor, so a count the format
 * cannot justify is refused first (audit F4). 2^20 is 512 TiB at the default
 * Block Group size. */
#define CETRAFS_MAX_BLOCK_GROUPS     (1U << 20)

/* Default BG sizing (mkfs can override sb.bg_size_blocks) */
#define CETRAFS_DEFAULT_BG_SIZE_BYTES  (1ULL << 30) /* 1 GiB */

/*
 * Bitmap sectors (format 0x000A, audit 2026-11-15 section 8). Every
 * on-disk bitmap -- the inode bitmap and each Block Group's data bitmap
 * -- is a run of 512-byte sectors, each CETRAFS_BMAP_SECTOR_BITS bits
 * followed by a 16-byte trailer (cetrafs_bmap_trailer_t) that carries
 * the sector's own CRC32C. A sector is what a device writes atomically
 * and the inode bitmap's CAS unit, so the checksum always lands WITH the
 * bits it covers: no crash and no concurrent swap can leave a sector
 * whose bits and checksum disagree, and a mismatch is damage. Bit n of a
 * bitmap is bit n % SECTOR_BITS of its sector n / SECTOR_BITS, in
 * little-endian bit order; cetrafs_bmap_blk()/cetrafs_bmap_off() map it
 * to a block and a bit offset inside that block's buffer.
 */
#define CETRAFS_BMAP_SECTOR         512U
#define CETRAFS_BMAP_TRAILER        16U
#define CETRAFS_BMAP_SECTOR_BITS    ((CETRAFS_BMAP_SECTOR - CETRAFS_BMAP_TRAILER) * 8ULL) /* 3968 */
#define CETRAFS_BMAP_SECTORS        (CETRAFS_BLOCK_SIZE / CETRAFS_BMAP_SECTOR)
#define CETRAFS_BMAP_BLOCK_BITS     (CETRAFS_BMAP_SECTORS * CETRAFS_BMAP_SECTOR_BITS)     /* 31744 */
#define CETRAFS_BMAP_CRC_LEN        (CETRAFS_BMAP_SECTOR - 4U) /* the CRC covers all but itself */

/* Derived sizing helpers (mkfs can override policies) */
#define CETRAFS_DIV_ROUND_UP(n,d)   ( ((u64)(n) + (u64)(d) - 1ULL) / (u64)(d) )

/* BG fixed geometry */
#define CETRAFS_BG_HEADER_BLOCKS    1ULL   /* first block is the BG header */

/* mkfs defaults (policy-level, not ABI): bytes-per-inode ratio */
/* One inode slot per 4 MiB of device (v0x0007: each slot is a whole
 * block now -- see cetrafs_calc_inode_table_blocks() -- so the old
 * ext4-ish 1-per-256KiB default would spend ~1.6% of the device on the
 * table; this project's target workload is a handful of huge VM disk
 * images, not many small files). Floor/cap in
 * cetrafs_default_inodes_for_bytes() below; -N overrides as always. */
#define CETRAFS_DEFAULT_INODE_RATIO (4ULL * 1024ULL * 1024ULL)
#define CETRAFS_DEFAULT_INODES_MAX  65536ULL

/* ---- Superblock (block 0) ---- */
typedef struct {
    /* Identity */
    __le32 magic;                 /* CETRAFS_MAGIC */
    __le16 version;               /* structure version */
    __le16 sb_bytes;              /* sizeof(superblock) for sanity */

    /* Geometry */
    __le32 block_size;            /* bytes; 4096 for now */
    __le32 pad0;
    __le64 total_blocks;          /* device size in blocks */

    /* Topology counts */
    __le32 zone_group_count;      /* Z (<= CETRAFS_MAX_ZONE_GROUPS) */
    __le32 block_group_count;     /* B */

    /* Global directory offsets (LBA in filesystem blocks) */
    __le64 zg_table_start;        /* = 1 */
    __le64 bg_table_start;        /* = 1 + Z */

    /* Global inode structures (contiguous ranges) */
    __le64 inode_bmap_start;      /* start block of global inode bitmap (LBA) */
    __le64 inode_bmap_blocks;     /* number of blocks for inode bitmap */
    __le64 inode_table_start;     /* start block of global inode table (LBA) */
    __le64 inode_table_blocks;    /* number of blocks occupied by inode table */

    /* Where BG DATA regions begin (first BG region's start LBA) */
    __le64 bg_regions_start;

    /* Global inode numbering */
    __le64 root_ino;              /* inode # of / */
    __le32 inode_size;            /* sizeof(cetrafs_inode_t) (on‑disk) */
    __le32 inodes_count;          /* total inodes in the global table */

    /* BG geometry policy */
    __le64 bg_size_blocks;        /* default/target BG span in blocks (mkfs‑set) */

    /* Cluster */
    __le32 cluster_id;            /* RESERVED: mkfs writes 0, nothing reads it; cluster membership is the Node Registry's */
    __le32 pad_cluster;           /* alignment */

    /* Node Registry (global table; see cetrafs_node_entry_t below). No
     * backward compatibility is maintained for this format (pre-1.0,
     * mkfs/fsck/kmod are always rebuilt together) -- CETRAFS_VERSION was
     * bumped when this was added instead of trying to make it optional. */
    __le64 node_table_start;      /* LBA */
    __le64 node_table_blocks;     /* block count */
    __le32 node_table_count;      /* capacity (max registered nodes) */
    __le32 node_entry_size;       /* sizeof(cetrafs_node_entry_t) on-disk */

    /* Per-ZG pending-free queues (version 0x0006): a node
     * freeing a data block that lives in a Block Group whose owning ZG
     * belongs to a DIFFERENT node must never touch that BG's bitmap or
     * counters itself (an unsynchronized cross-node read-modify-write of
     * those blocks is exactly how blocks get double-allocated) -- it
     * appends a cetrafs_pending_free_t entry to the owning ZG's queue
     * here instead, by compare-and-swap, and the ZG's owner applies
     * it to its own bitmaps on its next heartbeat tick / at claim time.
     * Region: zone_group_count contiguous slices of
     * pending_free_blocks_per_zg blocks each, zero-filled by mkfs. */
    __le64 pending_free_start;        /* LBA */
    __le32 pending_free_blocks_per_zg;
    __le32 pad1;

    /* Per-NODE journals (version 0x0006): replaces the
     * removed per-ZG journals, whose one journal area was shared by
     * every node that mutated metadata in that ZG's data region --
     * multiple writers with independent in-memory slot/txn counters,
     * which collide. Each Node Registry row index gets its own private
     * slice here: 1 flag block (cetrafs_node_journal_hdr_t) followed by
     * slots of CETRAFS_JOURNAL_SLOT_BLOCKS blocks each. Region:
     * node_table_count contiguous slices of node_journal_blocks blocks
     * each. node_journal_blocks == 0 disables journaling volume-wide
     * (mkfs -J 0). */
    __le64 node_journal_start;        /* LBA */
    __le32 node_journal_blocks;       /* blocks per node, incl. the flag block */
    __le32 pad2;

    /* Features & checksum */
    __le64 features_compat;
    __le64 features_incompat;
    __le64 features_ro_compat;
    __le64 checksum;              /* CRC32C over struct with this field zeroed; low 32 bits used */

    u8  uuid[16];

    /* ---- Grow (extendfs) ----
     *
     * Taken from the zero-filled reserved area below, exactly like the
     * Node Registry's fence_epoch/hb_interval_secs/file_lock_mode: zero
     * is the natural value a volume formatted before this existed
     * already has, sizeof(superblock) and the CRC shape do not move,
     * and fsck never validated `reserved` as zero. So CETRAFS_VERSION
     * is NOT bumped for grow and a volume formatted by an older build
     * grows in place -- see docs/internal/EXTENDFS-DESIGN.md for why
     * relocation (rather than reserved slack) is what makes that
     * possible.
     */

    /* Bumped by every published grow. This is a CHANGE STAMP, not a
     * liveness or presence bit: a node asks "is my cached superblock
     * the current one?" and nothing else answers that question (rule
     * 10 -- the file_seq/dirent_seq lesson, applied before it can be
     * learned the expensive way here). Zero on a volume that has never
     * been grown; a mount caches it and the heartbeat compares. */
    __le64 layout_gen;

    /* The relocated descriptor tables' home, carved at the very END of
     * the device by the grow (never in the gap between the old and new
     * BG regions -- cetrafs_validate_layout() models the BG regions as
     * one contiguous bg_cnt*bg_size_blocks span and would read tables
     * placed there as an overlap). Zero on a never-grown volume, where
     * the tables still sit in the mkfs-time prefix. */
    __le64 tail_reserve_start;   /* LBA, 0 = none (never grown) */
    __le64 tail_reserve_blocks;

    /* Blocks a grow stranded, outside every Block Group and every table.
     * Grows no longer strand any -- nothing moves, the Block Group table
     * grows by an appended segment (userspace/growfs.c) -- so this stays
     * 0; it was the superseded tables back when a grow relocated them. */
    __le64 orphan_blocks;

    /*
     * End (exclusive LBA) of the Block Group DATA area.
     *
     * Needed because a second grow cannot keep the regions contiguous.
     * Each grow puts its relocated tables in a reserve immediately after
     * the BGs; the NEXT grow must place its new BGs past that reserve,
     * which leaves the superseded reserve as a HOLE between the old BGs
     * and the new ones. The validators used to model the data area as
     * exactly bg_regions_start + bg_cnt*bg_size_blocks, which a hole
     * makes false -- and the tables, sitting inside that computed span,
     * read as an overlap at every mount.
     *
     * So the data area is a BOUNDING BOX, not a computed span: the
     * validator checks that no other region falls inside
     * [bg_regions_start, bg_data_end) and says nothing about what is
     * where within it. Individual Block Groups were never validated
     * from the superblock anyway -- descriptors carry their own
     * start_block/length_blocks and are checked when read.
     *
     * Zero on a volume that has never been grown, where the span IS
     * contiguous and bg_regions_start + bg_cnt*bg_size_blocks is exact.
     */
    __le64 bg_data_end;

    /* Block Group table chain (see cetrafs_seg_hdr_t). Both zero on a
     * volume that has never been grown, where the table is exactly the
     * contiguous run at bg_table_start that it has always been. */
    __le64 bg_table_next;        /* LBA of the first appended segment, 0 = none */
    __le64 bg_table_first_count; /* descriptors in the implicit first segment */

    /* The lasting "needs fsck" mark (format 0x000A).
     *
     * A mount that finds damaged metadata counts it, refuses writes to
     * the inode it was found in and says so -- all in memory, which a
     * remount forgets, and a remount is exactly what an operator does
     * next. So the first node to find damage also records it here:
     * when (unix seconds) and which registry row. Set once, by
     * compare-and-write on block 0 from that node's heartbeat
     * (cetrafs_sb_record_damage()); a mark already present is left as
     * it is. Cleared only by fsck -r, at the end of a pass that found
     * the volume clean. 0 = no damage recorded.
     *
     * STATUS, not layout: neither field says where anything is, so the
     * checks that block 0 still describes the volume a node mounted
     * (a grow of it, or the same one) ignore them, and a grow keeps
     * whatever mark is on the device. */
    __le64 fsck_needed_since;
    __le32 fsck_needed_node;
    __le32 fsck_needed_pad;

    /* Where Block Group data starts, in blocks (format 0x000A): every
     * group starts on a multiple of it and its data region on the next
     * multiple past its header and bitmap, so data -- and an emptied
     * group's UNMAP -- lines up with the array's allocation unit or
     * stripe. A power of two, at most CETRAFS_DATA_ALIGN_MAX_BLOCKS,
     * dividing bg_size_blocks (cetrafs_data_align_ok()); 1 is no
     * alignment. Set by mkfs (-A), fixed for the volume's life: a grow
     * keeps it, and places its new groups by it. */
    __le32 data_align_blocks;

    /* The volume's sparse unit, in blocks: what a first write into a hole
     * allocates and zeroes (16 = 64 KiB, 128 = 512 KiB; 0 = each node
     * chooses from its device, cetrafs_unit_auto()). Taken from the
     * zero-filled pad beside data_align_blocks, so every volume already
     * reads 0 and no CETRAFS_VERSION bump is needed: a build that does
     * not know the field never read the pad. Set by mkfs -U, or by a
     * mount or remount with sparse_unit= while no other node is live.
     * STATUS, not layout (cetrafs_sb_copy_status()): nothing is placed by
     * it, and changing it moves nothing that exists. Nodes may run
     * different units; each reads this at mount. */
    __le32 sparse_unit_blocks;

    /* Inode table chain (format 0x000A, audit 2026-11-15 M-36): the
     * table grows the way the Block Group table does, by appended
     * segments (cetrafs_seg_hdr_t, CETRAFS_INOSEG_MAGIC), each a header,
     * its bitmap and its records, with inode numbers carrying on where
     * the one before ends. inodes_count stays the total. Both zero on a
     * table that has never grown, which is exactly the run at
     * inode_bmap_start / inode_table_start mkfs laid down. */
    __le64 inode_seg_next;        /* LBA of the first appended segment, 0 = none */
    __le32 inode_first_count;     /* inodes in the implicit first segment */
    __le32 inode_seg_pad;

    /* Zone Group table chain (format 0x000A, audit 2026-11-15 A-13):
     * ROOM ONLY -- no build appends a Zone Group yet, and the mount and
     * fsck refuse a volume that has one. Laid out like the other two
     * chains so that the code, when it comes, needs no format change:
     * appended segments (cetrafs_seg_hdr_t, CETRAFS_ZGSEG_MAGIC), each a
     * header, `count` Zone Group records one per block, then their
     * pending-free queues, pending_free_blocks_per_zg blocks each; ids
     * carry on where the table before ends, zone_group_count stays the
     * total. zg_first_count is also the SHARD count
     * (cetrafs_sb_zg_shard()): a Block Group's initial owner and the
     * record its unowned capacity is counted in are bg_id modulo it, a
     * key that adding Zone Groups never moves. Both zero on a table
     * that has never grown. */
    __le64 zg_seg_next;           /* LBA of the first appended segment, 0 = none */
    __le32 zg_first_count;        /* Zone Groups in the implicit first table */
    __le32 zg_seg_pad;

    /* Reserved: G-6 stamp of sector 0 (CETRAFS_FEAT_INCOMPAT_CAS_STAMP);
     * 0. A grow's publish compares the whole superblock against its copy
     * (kmod/grow.c), so the code that bumps it must carve it out of that
     * compare, as the fsck mark is. */
    __le64 cas_stamp;

    /* The volume's label (mkfs.cetra -L, label.cetra): the name udev
     * links as /dev/disk/by-label/<label> (cetrafs_id). Up to
     * CETRAFS_FS_LABEL_LEN bytes of UTF-8 with no control characters,
     * zero-padded; a full-length label has no terminating NUL. All zero
     * is "no label".
     *
     * Taken from the zero-filled reserved area below, like the grow
     * fields: a volume formatted before it existed reads as unlabelled,
     * sizeof(superblock) and the CRC shape do not move, and nothing read
     * `reserved` -- so CETRAFS_VERSION is not bumped. Part of the layout
     * as fsck and the mount compare it with block 0's copy: whoever
     * changes it writes both (label.cetra). It moves only with the
     * volume unmounted everywhere, under the repair claim; a grow,
     * which publishes only over the superblock it read, would refuse a
     * label changed under it rather than revert it. */
    u8  label[CETRAFS_FS_LABEL_LEN];

    u8  reserved[48];
} CETRA_PACKED cetrafs_superblock_t;

/* Where the label sits, for readers that do not include this header
 * (a libblkid probe): fixed for this format version. */
typedef char cetrafs_sb_label_offset[(offsetof(cetrafs_superblock_t, label) == 344) ? 1 : -1];
typedef char cetrafs_sb_size_unchanged[(sizeof(cetrafs_superblock_t) == 424) ? 1 : -1];

/* The root directory is inode 1: mkfs puts it there, and the kernel
 * and fsck rely on it in more than one place. root_ino must say 1 --
 * mount and fsck refuse anything else rather than half-honour it. */
#define CETRAFS_ROOT_INO 1ULL

/*
 * The superblock's whole structure, checksum included, must stay inside
 * ONE sector. That is what lets a grow publish its new table offsets
 * with a single cetrafs_cas_region(sb, 0, 0, ...) -- the same atomic
 * primitive every other contested record uses -- instead of needing a
 * new one. It is also what keeps the publish indivisible against peers.
 *
 * Asserted rather than asserted-in-a-comment (rule 7): the structure
 * grows by carving from `reserved`, and the day someone appends a field
 * past the sector instead, this is what says so.
 */
typedef char cetrafs_sb_fits_one_sector[(sizeof(cetrafs_superblock_t) <= CETRAFS_HOT_SECTOR) ? 1 : -1];
typedef char cetrafs_sb_checksum_in_sector[(offsetof(cetrafs_superblock_t, checksum) + 8 <= CETRAFS_HOT_SECTOR) ? 1
                                                                                                                : -1];

/* Pending-free queue entry (see cetrafs_superblock_t.pending_free_start
 * above). Only the kernel module ever writes these (mkfs just
 * zero-fills the region, and lba == 0 -- the superblock's own
 * LBA, never a freeable data block -- already means "empty slot" with no
 * special-casing). magic guards against a torn/garbage block being
 * mistaken for real entries; an entry is only valid when magic matches
 * AND lba is nonzero. */
#define CETRAFS_PENDING_FREE_MAGIC 0x50454646u /* "PEFF" */

typedef struct {
    __le64 lba;   /* first data block to free; 0 = empty slot */
    __le32 count; /* contiguous blocks (an extent never crosses a BG) */
    __le32 magic; /* CETRAFS_PENDING_FREE_MAGIC */
    /* The free_gen of the Block Group holding lba, as the appender read
     * it before its swap (format 0x000A). The drain applies the entry only
     * while the group's free_gen still equals it: the owner's scrub bumps
     * that value before it reclaims a leak in the group, so a copy whose
     * swap landed after such a reclaim -- an append whose outcome stayed
     * undecided, the command arriving after its node stopped -- names a
     * block that may belong to a new file, and is dropped instead of
     * clearing it. A dropped entry leaks its blocks; the scrub reclaims
     * them. */
    __le64 free_gen;
    __le64 pad;   /* zero: 32-byte entries tile a 512-byte CAS region */
} CETRA_PACKED cetrafs_pending_free_t;

typedef char cetrafs_pf_entry_tiles_sector[(512 % sizeof(cetrafs_pending_free_t) == 0) ? 1 : -1];

/*
 * The last slot of every 512-byte queue sector -- the CAS unit -- is not
 * an entry: it is the sector's trailer, reserved for a per-sector CAS
 * stamp (audit 2026-11-15 G-6, room only). Its lba stays 0 for ever, so
 * a reader taking it as an empty slot is never wrong; but no build
 * places an entry in it, clears it as garbage or counts it, so the
 * bytes a later build stamps survive this one. Every walk over queue
 * slots asks cetrafs_pf_slot_is_entry().
 */
typedef struct {
    __le64 lba;   /* always 0: never an entry */
    __le64 pad0;
    __le64 stamp; /* reserved for G-6; 0 */
    __le64 pad1;
} CETRA_PACKED cetrafs_pf_trailer_t;

#define CETRAFS_PF_SECTOR_SLOTS (512U / sizeof(cetrafs_pending_free_t))

static inline int cetrafs_pf_slot_is_entry(u64 slot)
{
    return slot % CETRAFS_PF_SECTOR_SLOTS != CETRAFS_PF_SECTOR_SLOTS - 1;
}

#define CETRAFS_PENDING_FREE_PER_BLOCK (CETRAFS_BLOCK_SIZE / sizeof(cetrafs_pending_free_t))
/* Per-ZG pending-free queue, in blocks. This is the size mkfs aims
 * for; the real size is sb.pending_free_blocks_per_zg, which mkfs
 * shrinks on a device too small to spare it, and every reader takes it
 * from there.
 *
 * 512 blocks is 61,440 queued runs per ZG: 32-byte entries since
 * 0x000A (it was 256 blocks of 16-byte ones), 16 slots per 512-byte
 * sector of which the last is the sector's trailer, so 120 per block. The queue holds one entry
 * per freed EXTENT, and a node deleting a large VM image can produce
 * tens of thousands at once: at the previous 4 blocks (1024 entries) a
 * single 32 GiB image overflowed the queue roughly fiftyfold, and
 * everything past the first 1024 was dropped and leaked until the
 * owner's scrub reclaimed it.
 *
 * The cost is 2 MiB per Zone Group -- 0.02% of a 140 GB LUN, and at
 * worst ~0.4% of the smallest volume mkfs will build, because a ZG
 * needs a Block Group and the smallest BG is 512 MiB. */
#define CETRAFS_PENDING_FREE_BLOCKS_PER_ZG 512

/* Consecutive empty queue blocks that end a drain pass. Appends fill
 * from the front, so empties cluster at the tail; more than one is
 * cheap insurance against a hole left by a lost append race. */
#define CETRAFS_PF_DRAIN_EMPTY_RUN 2

/* Per-node journal flag block -- the first block of each node's journal
 * slice (see cetrafs_superblock_t.node_journal_start above). The single
 * writer is the node itself (or, once that node is STALE, whichever peer
 * claims its replay, see replay_owner below). A fresh zero-filled
 * block (magic == 0) reads as CLEAN -- correct for a fresh mkfs, and
 * safe afterward because the write path durably flips this to DIRTY
 * *before* committing its first journal entry of a session, so entries
 * can never exist under a flag that still reads CLEAN. */
#define CETRAFS_NODE_JOURNAL_MAGIC 0x4e4a524cu /* "NJRL" */
#define CETRAFS_NODE_JOURNAL_CLEAN 0
#define CETRAFS_NODE_JOURNAL_DIRTY 1

typedef struct {
    __le32 magic; /* CETRAFS_NODE_JOURNAL_MAGIC */
    __le32 state; /* CETRAFS_NODE_JOURNAL_CLEAN / _DIRTY; any other value
                   * is damage and reads DIRTY (audit BL-40) */

    /* Which node is replaying this area right now, or
     * CETRAFS_NODE_ID_NONE. Replaying a dead node's journal is claimed
     * by a compare-and-swap of this field on this very block; no mutex
     * is involved.
     *
     * Concurrent replay is not in itself harmful -- two nodes copying
     * the same payload over the same target produce the same bytes --
     * but the moment one of them finishes, declares the area CLEAN and
     * lets the dead node's Zone Groups be reclaimed, a second replayer
     * still mid-flight would write a STALE payload over whatever the
     * new owner has since written there. That is what the claim
     * prevents.
     *
     * A replayer that itself dies leaves the claim set, so a waiter
     * that finds the owner stale (node.c) steals it -- same reclaim
     * posture as every other held claim in this format. Only meaningful
     * while state == DIRTY; a zero-filled (never-written) flag block
     * reads as CLEAN, so the 0 there is never mistaken for node 0. */
    __le32 replay_owner;
    /* The incarnation (cetrafs_node_entry_t.incarnation) of replay_owner
     * that took the claim; 0 while unclaimed (format 0x000A). A stale
     * replayer's claim is taken only while it still carries the
     * incarnation judged: one that re-attached and claimed again is a
     * live replayer (F10). */
    __le32 replay_incarnation;
    __le64 replay_claimed; /* unix seconds, for forensics */
    /* Bumped by every park -- each transition to CLEAN, the owner's at
     * unmount and a replayer's at release -- and by a fence that finds
     * the area already CLEAN (format 0x000A). The owner's flip to DIRTY
     * is a compare-and-write requiring the park_seq it learned, so one
     * queued past its fence cannot land on a parked area, and every
     * entry carries the park_seq of its session: replay skips one from
     * before the last park. A fenced node's entry write can still land
     * after a peer parked its area, with a guard that still matches
     * because the fence refused its target write; without the stamp the
     * next replay redid an operation that had returned -EIO (M10). */
    __le64 park_seq;
    __le64 cas_stamp;             /* reserved: G-6 stamp (CETRAFS_FEAT_INCOMPAT_CAS_STAMP); 0 */

    u8  pad[CETRAFS_BLOCK_SIZE - 40];
} CETRA_PACKED cetrafs_node_journal_hdr_t;

/* Cross-node mutual exclusion is atomic COMPARE AND WRITE, full stop
 * (kmod/caw.c). There is no backend choice and no on-disk field selecting
 * one: a device either reports a usable atomic CAW length or it does not,
 * and one that does not can only ever be mounted by a single node at a
 * time -- which fs.c's foreign-claim mount gate enforces directly.
 *
 * SCSI Persistent Reservations used to provide a device-wide fallback
 * mutex here, selected per volume. It was removed once every claim path
 * moved to CAS: on hardware with CAW it was never used, on hardware
 * without it nothing exercised it, and carrying a second exclusion
 * mechanism meant every change had to be reasoned about twice. */

/* ---- ioctls ----
 *
 * CETRAFS_IOC_DEFRAG relocates the WHOLE file into one physically
 * contiguous run (split into multiple extent entries only where the
 * on-disk extent length field caps out) and frees the old blocks.
 * Requires a write-open fd: the cross-node whole-file exclusive lock
 * that open already claimed is exactly what makes online defrag safe
 * here -- no other NODE can even open the file meanwhile, and local
 * writers serialize on the inode lock held across the move. Explicitly
 * user-triggered (userspace/defrag.cetra), never automatic. */
struct cetrafs_defrag_stats {
    u64 extents_before;
    u64 extents_after;
    u64 blocks_moved;
};

#define CETRAFS_IOC_DEFRAG _IOR('C', 0x01, struct cetrafs_defrag_stats)

/*
 * The argument of CETRAFS_IOC_GROW: the superblock growfs.cetra would
 * have written, and the caller's own repair claim -- the Node Registry
 * row it wrote in REPAIR state and the nonce it stored in that row's
 * node_uuid. The kernel publishes only when THAT row still carries THAT
 * nonce ("some growfs row exists" is not a claim the caller holds).
 *
 * The superblock must already describe new Block Groups whose headers
 * and table segment are on the device, past the published end; the
 * kernel checks everything it describes, then publishes it (kmod/grow.c).
 * Needs CAP_SYS_ADMIN and the caller's repair claim, held for the whole
 * grow.
 */
typedef struct {
    cetrafs_superblock_t sb;
    __le32 claim_row;                 /* Node Registry row of the caller's claim */
    __le32 pad;
    u8     claim_nonce[16];           /* = that row's node_uuid; CETRAFS_NODE_UUID_LEN */
} CETRA_PACKED cetrafs_grow_arg_t;

#define CETRAFS_IOC_GROW _IOW('C', 0x03, cetrafs_grow_arg_t)

/*
 * The userspace-driven whole-file exclusive lock is the standard flock(2)
 * interface (file_operations.flock, kmod/lock.c), not a custom ioctl --
 * flock(LOCK_EX)/flock(LOCK_UN) IS a whole-file advisory exclusive lock
 * with exactly this lock's fd-scoped lifetime. Meaningful only under the
 * `nofilelock` mount; under the default mount the lock is automatic and
 * flock returns -EOPNOTSUPP. See the operations guide at cetrafs.com.
 */

#define CETRAFS_SB_BLOCK_NR        0ULL
/* A copy of block 0, 8 MiB in (audit 2026-11-15 A-7). One stray write
 * to block 0 -- a partition tool, a label, a dd -- made the volume
 * unmountable on every node with all of its data intact. The copy sits
 * where those miss, at a place that never moves, so a tool finds it
 * with no superblock to say where. Blocks 1..CETRAFS_SB_REPLICA_NR-1
 * are left empty: the gap is what a short overwrite of the start spends
 * itself on. The copy carries the layout; its fsck_needed_* status
 * fields are always zero (the kernel marks block 0 alone). Written by
 * mkfs and growfs only, after the primary; nothing mounts from it --
 * fsck -r restores block 0 from it. */
#define CETRAFS_SB_REPLICA_NR      2048ULL
#define CETRAFS_SB_AREA_BLOCKS     (CETRAFS_SB_REPLICA_NR + 1) /* no table starts inside */

/* ---- Zone Group Descriptor (1 block per ZG) ---- */
/*
 * Split into a HOT sector and a COLD remainder as of v0x0008, each with
 * its own checksum (see CETRAFS_HOT_SECTOR above).
 *
 * HOT holds every field a running cluster mutates -- ownership, the
 * free-block aggregate, the heartbeat/lease stamps -- inside the first
 * 512 bytes, so a ZG claim/release/counter-update is one atomic
 * COMPARE AND WRITE of that single sector instead of a PR-mutexed
 * read-modify-write of the whole 4096-byte record. Keeping the hot
 * checksum inside the hot sector is what makes the sector
 * self-validating and therefore CAS-able on its own.
 *
 * COLD holds the mkfs-time geometry (which BGs this ZG owns). Nothing
 * rewrites it after mkfs, so it is never part of a CAS and carries its
 * own separate checksum -- a hot-sector swap must not invalidate it.
 *
 * The deprecated per-ZG journal fields (journal_start/journal_size/
 * journal_clean, dead since the v0x0006 per-node journal redesign) are
 * dropped here rather than carried as permanent always-zero padding --
 * this project keeps no backward compatibility.
 */

typedef struct {
    /* ===== HOT: bytes [0, CETRAFS_HOT_SECTOR) -- the CAS unit ===== */
    __le16 zg_id;                 /* 0..zone_group_count-1 (also validates the sector) */
    __le16 owner_node_id;         /* node currently responsible */
    __le64 free_data_blocks;      /* sum of free blocks across member BGs */
    __le64 hb_seq;                /* bumped by every ownership swap (claim,
                                   * re-assert, release), not by heartbeats:
                                   * a steal lands only on the value its stale
                                   * verdict read (cetrafs_zg_cas_mutate()) */
    __le64 hot_checksum;          /* CRC32C over [0, CETRAFS_HOT_SECTOR) with this field zeroed */
    /*
     * Free capacity of UNOWNED Block Groups sharded to this record
     * (shard key: cetrafs_sb_zg_shard(), bg_id % zg_first_count -- the same mapping mkfs
     * uses for the initial assignment). A released-empty BG belongs to
     * no ZG, so its blocks would otherwise be counted NOWHERE and
     * statfs would shrink by 512 MiB per handed-back group (found by
     * the cross-node release suite, 2026-10-28). Maintained by CAS at
     * claim (-capacity) and release (+capacity), both ordered so a
     * crash between the two records UNDERSTATES free space (never
     * phantom space); fsck cross-checks each shard against the actual
     * unowned members. Placed AFTER hot_checksum so every pre-existing
     * field keeps its offset: on a volume formatted before the field
     * existed these bytes are pad, read back as zero, and zero is
     * correct -- every BG starts owned.
     */
    __le64 pool_free_blocks;
    /*
     * The live grow whose credit is in pool_free_blocks: a grow credits
     * the pool BEFORE it publishes the superblock (kmod/grow.c, step 1),
     * so a grow that stops in between leaves capacity in the pool that
     * no published layout has. These name it, so it can be taken back
     * exactly once and never stacked by a re-run:
     *   pool_grow_gen    the layout_gen that grow would publish; 0: none
     *   pool_grow_id     that grow's random id -- a take-back is a CAS
     *                    that requires it unchanged, so it can never
     *                    remove a later grow's credit
     *   pool_grow_credit what it added here
     * A marker whose gen the published superblock has reached is
     * settled and inert. One above it is dead once no growfs claim is
     * held: the next grow (under its claim), the grow's own failure
     * path and every mount take it back; fsck -r clears it when it
     * recounts the pool.
     */
    __le64 pool_grow_gen;
    __le64 pool_grow_id;
    __le64 pool_grow_credit;
    __le64 cas_stamp;             /* reserved: G-6 stamp (CETRAFS_FEAT_INCOMPAT_CAS_STAMP); 0 */
    u8     hot_pad[CETRAFS_HOT_SECTOR - 68];

    /* ===== COLD: bytes [CETRAFS_HOT_SECTOR, CETRAFS_BLOCK_SIZE) ===== */
    /*
     * first_bg_id/bg_count are GONE. A Zone Group no longer describes
     * which Block Groups belong to it; each Block Group records its own
     * owner (cetrafs_block_group_t.owner_zg), which is what lets
     * membership change while the cluster runs -- a grow can add Block
     * Groups without touching any existing record, and a node can hand
     * back the empty ones instead of sitting on them.
     * See docs/internal/BG-OWNERSHIP-DESIGN.md.
     */
    __le32 cold_pad0;             /* was first_bg_id */
    __le32 cold_pad1;             /* was bg_count */
    __le64 cold_checksum;         /* CRC32C over the cold region with this field zeroed */
    u8     cold_pad[CETRAFS_BLOCK_SIZE - CETRAFS_HOT_SECTOR - 16];
} CETRA_PACKED cetrafs_zone_group_t;

/* Byte ranges of the two independently-checksummed halves, and each
 * checksum's offset WITHIN its own half -- shared by mkfs/fsck
 * (crc32c_struct) and the kernel so neither can drift. */
#define CETRAFS_ZG_HOT_OFF    0U
#define CETRAFS_ZG_HOT_LEN    CETRAFS_HOT_SECTOR
#define CETRAFS_ZG_COLD_OFF   CETRAFS_HOT_SECTOR
#define CETRAFS_ZG_COLD_LEN   (CETRAFS_BLOCK_SIZE - CETRAFS_HOT_SECTOR)

/* ---- Per-NODE journal record ----
 *
 * Redo logging of BG-data-region metadata: dirent blocks, xattr blocks,
 * external extent leaf/index blocks. The global tables are not journaled
 * -- they change by atomic CAS of the record itself.
 *
 * A slot is two consecutive blocks: this header, then one payload block
 * holding the post-image of target_lba. The payload is written and
 * synced FIRST and the header last, so a valid, correctly checksummed
 * header is itself the commit marker. Redo copies the payload onto
 * target_lba; there is no undo path.
 *
 * An entry is CONSUMED (header zeroed, synced) by its writer once the
 * target write is synced. A surviving entry does NOT mean its writer
 * crashed mid-operation: a held-back tree batch's entries stay live after
 * the batch completed, until the next batch's first flush retires them
 * (leafdefer.c, journal.c).
 *
 * Nor would a crash make redo safe. The old argument -- the writer
 * still held that operation's lock, so nobody else can have touched the
 * target -- is false under `nofilelock`, where extent leaves have no
 * cross-node lock at all. A dead node's entry replayed over a peer's
 * newer leaf reverts the extent map to something valid and CRC-correct,
 * so fsck sees nothing and only the guest's data is wrong.
 *
 * So replay VERIFIES. prev_checksum records what the target held before
 * the modification: apply when the target still holds that image (the
 * write never landed), skip when it already holds the payload (it did),
 * and refuse when it holds neither -- someone else owns this block now.
 * A target that fails its own tail checksum is TORN rather than
 * rewritten, and is redone: that is the case the journal exists for.
 * F_FRESH marks entries with no prior image because the block was newly
 * allocated; nothing referenced those at crash time, so replay skips
 * them.
 *
 * Only the kernel module writes these. mkfs zero-fills the region, so
 * magic == 0 on a fresh filesystem already means "no entry".
 */
typedef struct {
    __le32 magic;                /* CETRAFS_JOURNAL_MAGIC; anything else = no valid entry in this slot */
    __le32 flags;                 /* CETRAFS_JRNL_F_*; 0 from a writer that predates the replay guard */
    __le64 txn_id;                /* monotonic per-node-session sequence; replay applies entries in this order */
    __le64 target_lba;            /* on-disk block this entry's payload (the next block) replaces */
    __le32 payload_checksum;      /* CRC32C of the exact payload block that follows this header */
    __le32 header_checksum;       /* CRC32C over this header with this field zeroed */
    __le32 prev_checksum;         /* CRC32C of target_lba as it read BEFORE the modification --
                                   * replay's proof that nothing else has written the block
                                   * since. Meaningful only with CETRAFS_JRNL_F_GUARDED. */
    __le32 pad0;                  /* alignment, 0 */
    __le64 park_seq;              /* the area's park_seq when this entry's session began
                                   * (cetrafs_node_journal_hdr_t.park_seq); replay skips an
                                   * entry from before the last park (format 0x000A) */
    /* The inode whose metadata target_lba is -- a directory's dirent
     * block, a file's extent leaf or index block, an inode's xattr block
     * -- and its generation (format 0x000A). The guard proves the
     * block's BYTES are what the entry was written against; a block freed
     * and reallocated since can hold those same bytes (an empty dirent
     * block looks like any other), so replay also requires the owner to
     * still be this file and to still reference the block, and after a
     * redo advances its change stamp (dirent_seq / file_seq), so a peer
     * caching the block reads it again (L9). */
    __le64 owner_ino;
    __le64 owner_generation;
    u8  pad[CETRAFS_BLOCK_SIZE - 64];
} CETRA_PACKED cetrafs_journal_header_t;

/* Both fields live in what used to be `reserved32` and the head of
 * `pad`; header_checksum keeps its offset (28). Every module of this
 * format writes GUARDED (or FRESH) entries. One with neither flag can
 * only be damaged or crafted -- a module that predates the guard cannot
 * mount this format -- and replay refuses it (UNGUARDED, audit L7)
 * rather than redo a 4 KiB write nothing can check. */
#define CETRAFS_JRNL_F_GUARDED 0x00000001u /* prev_checksum is meaningful */
#define CETRAFS_JRNL_F_FRESH                                                                                           \
    0x00000002u /* target was claimed without reading (a freshly                                                       \
                 * allocated block): it has no prior image, and                                                        \
                 * nothing referenced it at crash time, so there is                                                    \
                 * nothing for replay to repair. */

#define CETRAFS_JOURNAL_MAGIC 0x4C4E524Au /* "JRNL" */

/* One journal slot is a header block followed by the literal post-image
 * of the target block. On-disk geometry, so it lives here rather than in
 * kmod/journal.c -- fsck walks these slots too. */
#define CETRAFS_JOURNAL_SLOT_BLOCKS 2

/* The largest per-node journal area a volume may declare: 16 GiB, about
 * two million slots -- four orders of magnitude past the 2 MiB default.
 * The kernel sizes per-slot arrays from it at mount and at every replay,
 * so an unbounded value (a large -J, or a hostile image) was an
 * allocation the size of the device. mkfs refuses past it, and the mount
 * and fsck refuse a superblock past it (audit 2026-11-05, class 13/12). */
#define CETRAFS_JOURNAL_MAX_BLOCKS (4u * 1024u * 1024u)

/* The smallest journal a volume may have, if it has one: 8 slots. An
 * inode's held-back tree blocks are written at half the journal, plus
 * what one mutation adds, and all of it must fit one batch -- the batch
 * is what makes a boundary atomic, and a batch larger than the journal
 * is refused. One slot (a cap of 0) refused every boundary needing two
 * blocks, for the volume's life; mkfs made that on a small device with a
 * large -M (audit 2026-11-14 M-24). The kernel's convert path assumes
 * the same 8 (CETRAFS_CONVERT_ATOMIC_MIN). 0 is still "no journal". */
#define CETRAFS_JOURNAL_MIN_SLOTS 8u
#define CETRAFS_JOURNAL_MIN_BLOCKS (1u + CETRAFS_JOURNAL_MIN_SLOTS * CETRAFS_JOURNAL_SLOT_BLOCKS)

/* The per-node journal size a superblock may declare: none, or between
 * the two bounds. mkfs, the mount, fsck and growfs all ask this. */
static inline int cetrafs_journal_blocks_ok(u32 blocks)
{
    return blocks == 0 || (blocks >= CETRAFS_JOURNAL_MIN_BLOCKS && blocks <= CETRAFS_JOURNAL_MAX_BLOCKS);
}

/* ---- Node Registry (global table; dense packed entries, like the inode
 * table -- NOT one block per entry like the ZG/BG tables, since there are
 * far fewer nodes than BGs and a whole block each would be wasteful) ----
 *
 * A node's only durable identity is its stable machine UUID (uuid.c), which
 * at 128 bits is too wide to stuff into the places that need to reference
 * "which node" cheaply (cetrafs_zone_group_t.owner_node_id is 16 bits,
 * sized for exactly this). This table maps a UUID to a small integer node
 * id -- the row index -- which is what those other fields actually store.
 * A node finds its own row (or claims a free one) by UUID at registration
 * time; see the design notes.
 */
#define CETRAFS_NODE_UUID_LEN   16
#define CETRAFS_NODE_LABEL_LEN  32

#define CETRAFS_NODE_STATE_FREE       0 /* slot never used, or released */
#define CETRAFS_NODE_STATE_REGISTERED 1 /* claimed by the node in node_uuid */
/*
 * An offline REPAIRER -- `fsck -r`, or growfs -- holds this row while it
 * rewrites the volume's structures.
 *
 * Those tools refuse to touch a volume another node has mounted, which
 * covers the race in one direction only: nothing used to stop a node
 * MOUNTING halfway through a repair, because the repairer claimed
 * nothing on the device for a mount to see. A repair pass is minutes of
 * blind full-block writes to the inode table, the bitmaps and the
 * dirent blocks, with a kernel allocating out of the same structures.
 *
 * Registering as a REGISTERED node would not do: on a CAW device
 * several mounters are the normal case and a peer would simply join.
 * This state means "do not mount at all", and fs.c's fill_super()
 * refuses while a row holding it is still beating.
 *
 * It is a LEASE, like everything else here: the repairer refreshes
 * last_seen as it works, so a repairer that dies takes the usual
 * staleness window to release the volume rather than blocking it
 * forever. The value is new but the layout is not -- `state` already
 * exists, so no format change.
 */
#define CETRAFS_NODE_STATE_REPAIR     2

/* Sentinel "no node" / "unassigned" -- matches the width of
 * cetrafs_zone_group_t.owner_node_id (__le16), the narrowest field that
 * stores a node id; caps real registrations at 0xFFFE rows, far beyond any
 * plausible cluster size. */
/*
 * The same 8-byte tail, for the other two whole-block structures a
 * LOCK-FREE reader can catch mid-write (format v0x000F).
 *
 * g7 gave dirent blocks a tail because a peer walking a directory takes
 * no lock and so can observe a 4 KiB write torn -- which was a silent
 * mis-parse, and was seen in the field. Extent-leaf and xattr blocks
 * have exactly the same exposure and had no detection at all:
 *
 *   - An external extent LEAF is read through cetrafs_read_leaf_bh(),
 *     which reads FRESH whenever this node does not hold the file's
 *     exclusive lock -- and a DIRECTORY never holds one, so every peer
 *     walking a spilled directory reads its leaf unsynchronised while
 *     another node may be appending to it. A torn leaf is a garbage
 *     extent array: blocks belonging to some other file, served as this
 *     one's.
 *   - An XATTR block is written under the namespace mutex but read
 *     without it, so a peer's getxattr/listxattr can catch a setxattr
 *     mid-write.
 *
 * Unlike a record (which lives wholly inside one 512-byte logical
 * sector and therefore cannot tear), these span all 8
 * sectors of their block, so the tear is real and the tail is the only
 * thing that can tell a reader to re-read.
 *
 * Same shape and offset as cetrafs_dirent_tail_t, with its own magic so
 * a block of the wrong KIND is caught rather than mis-parsed.
 */
typedef struct {
    __le32 magic;
    __le32 crc; /* CRC32C of the block's first CETRAFS_BLK_TAIL_OFF bytes */
} CETRA_PACKED cetrafs_blk_tail_t;

#define CETRAFS_BLK_TAIL_OFF    (CETRAFS_BLOCK_SIZE - sizeof(cetrafs_blk_tail_t))
#define CETRAFS_LEAF_TAIL_MAGIC 0x4c424c4bu /* "LBLK" */
#define CETRAFS_XATTR_TAIL_MAGIC 0x58424c4bu /* "XBLK" */
#define CETRAFS_INDEX_TAIL_MAGIC 0x49424c4bu /* "IBLK" -- v2 interior extent-index block */

/* An external extent leaf block (used once a file's 4 inline slots are
 * full) is a cetrafs_extent_hdr_t followed by as many cetrafs_extent_t
 * as fit in the rest of the block. Part of the on-disk format, so the
 * kernel and fsck must agree on it exactly. */
/* 254 entries: 4096 - 12 (header) - 8 (tail checksum) leaves 4076 bytes,
 * which hold 254 whole 16-byte extents. An xattr block loses nothing
 * -- 12 entries of 322 bytes leave 232 bytes of slack, and the tail fits
 * inside it. */
#define CETRAFS_EXT_BLOCK_MAX_LEAVES \
    ((CETRAFS_BLK_TAIL_OFF - sizeof(cetrafs_extent_hdr_t)) / sizeof(cetrafs_extent_t))

/* v2: an INTERIOR index block -- same shape as a leaf (header, dense
 * array, tail checksum) but holding cetrafs_extent_idx_t entries that
 * each point at one child block -- a leaf, or at depth 3 another
 * interior. The tree is at most depth 3: the inode's 4 root slots ->
 * interiors -> interiors -> leaves. Capacity 4 * 254^3 extents (~65.5M;
 * depth 2 held ~258k, which a guest's scattered 4 KiB writes exhausted
 * at about 1 GiB of file -- now about 250 GiB, audit 2026-11-15 A-1).
 * Arrays stay APPEND-ONLY and unordered at every level: appends only
 * ever touch the LAST leaf, a full node links a new one into its
 * parent, a full top level grows the tree by one. */
#define CETRAFS_EXT_BLOCK_MAX_IDX \
    ((CETRAFS_BLK_TAIL_OFF - sizeof(cetrafs_extent_hdr_t)) / sizeof(cetrafs_extent_idx_t))
#define CETRAFS_EXT_MAX_DEPTH 3

/* The most blocks a directory may hold: ~4 million entries. Growth stops
 * there (ENOSPC), and a directory record naming more is damage -- every
 * scan reads each block forced-fresh under the namespace lock, so the
 * count a corrupt or hostile extent claims is bounded here. */
#define CETRAFS_DIR_MAX_BLOCKS (1U << 18)

#define CETRAFS_NODE_ID_NONE 0xFFFFu

/*
 * cetrafs_block_group_t.owner_zg when NOBODY owns this Block Group.
 *
 * An unowned Block Group is legal, quiescent and allocatable by
 * whoever claims it: no node may allocate from it until one does, and
 * claiming is a single compare-and-swap on the Block Group's own
 * record. It is how a grow adds capacity without deciding in advance
 * which node gets it, and how a node hands back space it is not using
 * (docs/internal/BG-OWNERSHIP-DESIGN.md).
 *
 * 0xFFFF, not a count-relative value: Zone Groups are capped at 255,
 * so this can never collide with a real id however the volume is
 * formatted, and it reads the same way as CETRAFS_NODE_ID_NONE above.
 */
#define CETRAFS_BG_OWNER_FREE 0xFFFFu

/*
 * cetrafs_block_group_t.flags.
 *
 * DISCARDED: the group is in the pool (owner FREE) and its whole data
 * region was discarded after its last data was freed -- set by the
 * release that handed it back when its discard succeeded, cleared by
 * every claim. FITRIM's pool pass skips a group that has it, so a pool
 * is trimmed once, not on every fstrim. Zero is the safe reading: "not
 * known to be discarded", which at worst costs one more discard.
 */
#define CETRAFS_BG_FLAG_DISCARDED 0x0001u

/*
 * DISCARD_PENDING (format 0x000A): the group's hand-back discard may
 * have an UNKNOWN outcome -- a timeout, a path failure -- so the UNMAP may
 * still execute, and anything written to the group meanwhile may be
 * destroyed by it. Set by compare-and-swap, on the device BEFORE the
 * hand-back's UNMAP is sent (audit B-21), and kept if that discard's
 * outcome is unknown. Cleared by the release swap that hands the group
 * back after a discard of it has a KNOWN outcome (or the operator waived
 * it, release_discards=now), or taken off again when the hand-back sent
 * nothing (over its budget; cetrafs_bg_release_one()). While it is
 * set the group belongs to its Zone Group, is empty, and is allocated
 * from by nobody: not by its owner, not by a node that takes the Zone
 * Group over, not after a remount. Whoever owns it re-issues the
 * discard. It stops this filesystem handing the group out; it does not
 * fence the array -- a command queued at a failed path can still land
 * late, the standing advisory-fence caveat.
 */
#define CETRAFS_BG_FLAG_DISCARD_PENDING 0x0002u

/* Node liveness timing. Shared rather than kernel-private because the
 * userspace tools need the same answer the kernel would give: mkfs and
 * fsck decide whether a registry row belongs to a node that is still
 * mounted RIGHT NOW, on some other machine, and "still mounted" has to
 * mean exactly what cetrafs_node_is_stale() means. */
#define CETRAFS_HEARTBEAT_INTERVAL_SECS 15
/*
 * 8 beats = 120 s. It was 4 beats (60 s), which is wrong against real
 * multipath storage, and the reason is worth keeping here because it is
 * not a filesystem-internal argument at all.
 *
 * When every path to a node fails, dm-multipath QUEUES the I/O rather
 * than failing it, and keeps queueing for no_path_retry x
 * polling_interval seconds before it gives up and returns -EIO. The
 * stock multipath-tools entry for one widely deployed enterprise
 * array, as a concrete example, is no_path_retry 18 at a 5 s poll --
 * 90 s. A node in
 * that state cannot heartbeat either, because its heartbeat write is
 * queued behind the same dead paths.
 *
 * So with a 60 s window the ordering was inverted: peers declared the
 * node dead and reclaimed its Zone Groups and locks at 60 s, a full
 * 30 s BEFORE its own I/O had even failed. Whatever was queued then
 * flushed into regions another node already owned.
 *
 * The invariant is therefore: a node must give up on failed I/O before
 * its peers give up on it -- path-failure timeout < stale window. 120 s
 * clears a stock 90 s path retry with 30 s to spare. An operator whose
 * multipath is tuned differently must re-check that inequality rather
 * than assume this number fits; see the operations guide at cetrafs.com.
 */
#define CETRAFS_NODE_STALE_SECS         (8 * CETRAFS_HEARTBEAT_INTERVAL_SECS)

/* Bounds the OPERATOR may set the per-mount cluster timing to, via the
 * procfs 'controls' file. Both sides matter: too low declares a node
 * that merely paused (GC, an I/O stall, scheduling jitter) dead and lets
 * a peer reclaim its claims while it is still alive; too high leaves a
 * genuinely crashed node's claims locked up for far longer than a VM
 * datastore can tolerate. The window must also be at least a few beats,
 * or one missed tick is fatal -- hence the ratio.
 *
 * These bound only the operator controls file, NOT the hb_interval_secs/
 * stale_secs MODULE PARAMS, which are unbounded test knobs (the loop
 * suites compress timing through them). Higher-level fencing -- deciding
 * a slow-but-alive node must be forcibly stopped -- is the cluster
 * manager's job, not the filesystem's; see docs/LOCKING.md. */
#define CETRAFS_HB_INTERVAL_MIN_SECS 5
#define CETRAFS_HB_INTERVAL_MAX_SECS 30
#define CETRAFS_STALE_MIN_SECS       15
/* 240, not 120: the DEFAULT is 120 (8 beats), and a default sitting
 * exactly on the ceiling leaves an operator able to lower the window but
 * never raise it -- which is the wrong direction, since the reason to
 * change it is a fabric whose path-retry timeout is LONGER than ours.
 * Two beats of headroom above the default. */
#define CETRAFS_STALE_MAX_SECS       240
#define CETRAFS_STALE_MIN_BEATS      3 /* stale_secs >= this * hb_interval_secs */


/* An offline repairer's registry claim (CETRAFS_NODE_STATE_REPAIR) is
 * renewed -- hb_seq bumped -- on a timer this often, whatever phase the
 * repair is in, and an observer judges it live by watching hb_seq move,
 * never by comparing last_seen with its own clock. The kernel watches
 * for up to the node stale window (the renewal queues behind dead paths
 * exactly as a heartbeat does), and never less than
 * CETRAFS_REPAIR_PROBE_SECS. */
#define CETRAFS_REPAIR_RENEW_SECS 5
#define CETRAFS_REPAIR_PROBE_SECS (3 * CETRAFS_REPAIR_RENEW_SECS)

/* A repair claim that BORROWED a registered row (no FREE row was left)
 * keeps the row it displaced in its own block, at this byte offset --
 * right after the 144-byte entry, inside the first 512-byte sector, so
 * the one compare-and-write that lands the claim lands the saved copy
 * with it (format 0x000A). It used to sit at 2048, outside the swap, and
 * was written first: two repairers racing for one row could have the
 * loser's tail write land after the winner's and erase the row the
 * winner had saved (L24). The release puts it back; so does whoever
 * reaps the claim of a repairer that died. A copy whose state is not
 * REGISTERED or whose checksum fails means "nothing was borrowed": the
 * row is reaped to FREE. Zero on a volume mkfs wrote, on every claim
 * that took a FREE row, and on every row a node writes (a node's own
 * swaps clear the rest of the sector). */
#define CETRAFS_REPAIR_SAVED_OFF 144

/* Hard cap on registry rows, set by cetrafs_inode_t.read_open_nodes being
 * a 64-bit presence mask. Enforced by mkfs on -M, so the mask can never
 * silently fail to represent a reader. Far beyond the handful of hosts
 * this filesystem targets. */
#define CETRAFS_MAX_READER_NODES 64u

typedef struct {
    u8   node_uuid[CETRAFS_NODE_UUID_LEN]; /* raw stable machine UUID */
    __le32  state;                           /* CETRAFS_NODE_STATE_* */
    __le64  hb_seq;                          /* heartbeat seq, bumped while mounted */
    __le64  last_seen;                       /* unix seconds of the last heartbeat write */
    char label[CETRAFS_NODE_LABEL_LEN];   /* informational hostname; NUL-terminated */
    __le64  checksum;                        /* CRC32C */

    /* Bumped by any node that reclaims something from THIS node after
     * deciding it is stale -- its Zone Groups, a file lock, a namespace
     * lock, its journal area. This is the fence lease.
     *
     * A node caches this value when it registers and re-reads its own
     * row every heartbeat tick: if the epoch has moved, somebody has
     * already declared it dead and taken its state, so it must fence
     * itself rather than carry on writing. A merely-slow
     * node waking from a long pause is indistinguishable from a dead
     * one to its peers, and this is how it finds out.
     *
     * Taken from the zero-filled reserved area, so 0 is the natural
     * starting value and no format bump is needed: a freshly registered
     * node caches 0 and fences the first time it differs.
     *
     * Advisory, not target-enforced: unlike a PR preempt, the victim
     * only notices at its next check, so writes already in flight still
     * land. That window exists with PR too -- this filesystem's PR is a
     * brief mutex, never a held reservation, so it never fenced in-
     * flight writes either. Closing it to zero needs hardware fencing. */
    __le64  fence_epoch;

    /* This node's own heartbeat period, in seconds, as it is actually
     * running right now.
     *
     * Liveness is decided by watching a peer's hb_seq stop advancing for
     * some window -- and that window has to be longer than the peer's
     * tick, or a perfectly healthy node looks dead between beats. The
     * observer used to use ITS OWN configured window against a peer
     * whose rate it had no way to know: two nodes built or tuned
     * differently (and the test suite compresses both parameters on the
     * node under test) and one would start declaring the other dead,
     * breaking its locks and fencing it. A liveness protocol must not
     * depend on a number only the other side can see.
     *
     * Published here so an observer can floor its window at several of
     * the PEER's own beats. Taken from the zero-filled reserved area
     * like fence_epoch above, so 0 means "not advertised" (a row written
     * before this existed) and the observer falls back to its own
     * configured window. */
    __le32  hb_interval_secs;

    /* This node's stale window, in seconds, as it is actually running
     * right now: how long IT waits for a silent peer before declaring
     * that peer dead. Written at registration and re-written on every
     * beat, because it is a runtime control (procfs `controls`).
     *
     * A tool that must decide a live-looking row is gone (mkfs, fsck,
     * growfs) has to wait at least as long as the most patient live
     * node would, or it acts on a volume a peer still considers in use.
     * Without this it could only assume the largest legal window,
     * CETRAFS_STALE_MAX_SECS, and every such tool sat 240 s at a prompt
     * whatever the cluster actually ran (format 0x000A). Always within
     * [CETRAFS_STALE_MIN_SECS, CETRAFS_STALE_MAX_SECS] on a REGISTERED
     * row; a reader treats anything else as the maximum. */
    __le32  stale_secs;

    /* The cluster-wide file-lock mode this node is running, as established
     * by whichever node mounted FIRST (the "lead"). A node joining a
     * cluster with a live peer ADOPTS that peer's mode rather than its own
     * mount option, so a mixed on/off cluster -- which has no coherent
     * cross-node mutual exclusion and silently corrupts -- cannot form (a
     * node that explicitly asked for the opposite is refused at mount
     * instead). One of CETRAFS_FLOCK_MODE_*. Taken from the zero-filled
     * reserved area like fence_epoch/hb_interval_secs above, so 0
     * (CETRAFS_FLOCK_MODE_UNSET) is a row that predates this or has no
     * opinion, and a peer reading it skips it. */
    __le32  file_lock_mode;

    /* Capabilities this node's running module advertises, a bitmap of
     * CETRAFS_NODE_CAP_*. Carved from the zero-filled reserved area like
     * fence_epoch/hb_interval_secs/file_lock_mode above, so 0 means "a
     * row written before capabilities existed" -- i.e. a node that
     * predates live grow. A live grow REFUSES unless every REGISTERED
     * row advertises CETRAFS_NODE_CAP_LIVE_GROW: a 0.8.x node (or any
     * build without this) publishes 0 and is correctly excluded, which
     * is what stops an old module being mounted ACROSS a grow -- it may
     * READ a grown volume, never be live while the layout moves under
     * its cached, lockless table offsets. */
    __le32  caps;

    /* Frees in flight. Truncate, punch, the defrag mover and xattr
     * removal publish a record that drops blocks and only THEN free them
     * (rule 21); in between the blocks are bitmap-set and named by
     * nothing, which is the scrub's definition of a leak -- and when a
     * peer owns them the frees are one queue CAS per extent, long enough
     * for the owner's scrub to free them first and its drain to free them
     * again later (audit 2026-11-06, N2 sweep finding A).
     *
     * So a node sets frees_inflight here, durably, before such a publish
     * when any block it drops lies outside the Block Groups it owns --
     * only those can a peer's scrub judge (cetrafs_frees_begin()) -- and
     * clears it on a heartbeat tick once none is left; frees_seq goes
     * up each time it is set. A scrub abandons its cycle while any live
     * row is set, or if any row's frees_seq moved during the cycle.
     * Carved from the zero-filled reserved area like the fields above:
     * 0/0 is a row that predates it or has never had a free in flight. */
    __le32  frees_inflight;
    __le32  frees_seq;

    /* Why a REGISTERED row is not beating, if it is not (format 0x000A):
     * CETRAFS_NODE_DEPART_*.
     *
     * NONE: the node is mounted -- or crashed, with nobody having said
     * so yet; an observer watches hb_seq to tell which. CLEAN: the node
     * unmounted and recorded it (cetrafs_node_mark_offline()); it holds
     * no claims, and when it comes back it re-attaches with nothing to
     * sweep. DEAD: a peer watched it stop for the whole stale window and
     * recorded the verdict while fencing it (the no-CAW mount gate):
     * nobody need watch it again, but its claims are still on the device,
     * so when it comes back it re-attaches as after a crash and sweeps
     * them. Registration and re-attach set NONE.
     *
     * These used to share one sentinel, last_seen == 0, and a node the
     * gate had declared dead came back as if it had left cleanly,
     * skipped its own-claim sweeps, and left its old claims reading live
     * (L3). last_seen is now only the time of the last beat. */
    __le32  departure;

    /* Which mount of this node the row is now (format 0x000A): a random
     * nonzero value drawn afresh at every registration and re-attach,
     * never equal to the one before. Every claim the node stamps in a
     * record carries it beside the row number (the file lock, each
     * presence bit), so a claim names an INCARNATION, not just a row: a
     * reclaim's swap compares both, and cannot displace a claim the node
     * took again after coming back -- the row number alone read the same
     * for the dead incarnation's claim and the live one's (F10). */
    __le32  incarnation;

    /* Who last fenced this row, why, and when (format 0x000A). A fence
     * that revokes this row's lease stamps all three in the same
     * compare-and-write that moves fence_epoch, so the victim can say whose
     * verdict revoked it, and the record outlives the victim's log.
     * fence_reason CETRAFS_FENCE_NONE means never fenced: fenced_by and
     * fenced_at are then not read. fenced_by is CETRAFS_NODE_ID_NONE when
     * the fencer had no row of its own (a mount gate that fences before
     * its own registration, or fsck/growfs fencing the row they borrow). */
    __le32  fenced_by;            /* registry row index of the fencer */
    __le32  fence_reason;         /* CETRAFS_FENCE_* */
    __le64  fenced_at;            /* unix seconds of that fence */
    __le64 cas_stamp;             /* reserved: G-6 stamp (CETRAFS_FEAT_INCOMPAT_CAS_STAMP); 0 */

    u8   reserved[4];
} CETRA_PACKED cetrafs_node_entry_t; /* 144 bytes */

/*
 * A FREE row carries no checksum: mkfs zero-fills the table and every
 * writer that gives a row back (fsck's retire, a tool's repair release)
 * writes zeros. So FREE is believed only of a BLANK row. A live row
 * with one bit flipped in `state` reads FREE and is not blank -- and
 * believing it handed that node's row to the next mounter and let a
 * reclaim take its claims without revoking its lease (audit 2026-11-15
 * BM-36). Such a row must pass its checksum like any other.
 */
static inline int cetrafs_node_entry_blank(const cetrafs_node_entry_t *ne)
{
    const unsigned char *p = (const unsigned char *) ne;
    unsigned int i;

    /* The G-6 stamp aside: every swap of the row moves it, a release
     * that blanks the row included. */
    for (i = 0; i < sizeof(*ne); i++)
        if (p[i] && (i < offsetof(cetrafs_node_entry_t, cas_stamp) ||
                     i >= offsetof(cetrafs_node_entry_t, cas_stamp) + sizeof(ne->cas_stamp)))
            return 0;
    return 1;
}

/* cetrafs_node_entry_t.fence_reason values. */
#define CETRAFS_FENCE_NONE        0 /* never fenced since the row was written */
#define CETRAFS_FENCE_RECLAIM     1 /* a peer reclaimed something this node held: a lock, a Zone Group, a journal, a namespace lock */
#define CETRAFS_FENCE_NOCAW_MOUNT 2 /* a mount on a device without atomic CAW watched this row go stale and fenced it */
#define CETRAFS_FENCE_DECLARED    3 /* an operator or HA agent declared it dead after power-fencing it (controls dead=) */

/* cetrafs_node_entry_t.departure values. */
#define CETRAFS_NODE_DEPART_NONE  0 /* mounted, or crashed with no verdict yet */
#define CETRAFS_NODE_DEPART_CLEAN 1 /* unmounted and said so: nothing to sweep */
#define CETRAFS_NODE_DEPART_DEAD  2 /* declared dead by a peer that watched it: claims remain */

typedef char cetrafs_node_entry_is_144[(sizeof(cetrafs_node_entry_t) == 144) ? 1 : -1];
/* The saved copy sits after the entry and inside the smallest CAS unit. */
typedef char cetrafs_repair_saved_in_cas_sector[(CETRAFS_REPAIR_SAVED_OFF >= sizeof(cetrafs_node_entry_t) &&
                                                 CETRAFS_REPAIR_SAVED_OFF + sizeof(cetrafs_node_entry_t) <= 512)
                                                    ? 1
                                                    : -1];

/* cetrafs_node_entry_t.file_lock_mode values. */
#define CETRAFS_FLOCK_MODE_UNSET 0 /* no opinion (old/FREE row) -- ignore */
#define CETRAFS_FLOCK_MODE_ON    1 /* automatic whole-file lock (default mount) */
#define CETRAFS_FLOCK_MODE_OFF   2 /* nofilelock */

/* cetrafs_node_entry_t.caps bits. */
#define CETRAFS_NODE_CAP_LIVE_GROW 0x1u /* understands layout_gen; safe to be live across a grow */
/* Not a capability but its absence: this node mounted WITHOUT atomic CAW
 * and runs the single-mounter fallback (cross-node exclusion is a
 * node-local mutex). A node WITH CAW refuses to mount while a live peer
 * advertises this -- its swaps are not exclusive against the peer's
 * read-modify-writes. The no-CAW side already refuses any live peer; this
 * is the other order (the no-CAW node mounted first). A row written
 * before this bit existed reads 0, i.e. "has CAW". */
#define CETRAFS_NODE_CAP_NO_CAW 0x2u

/* ---- Table SEGMENT header (the Block Group table and the inode table) ---- */
/*
 * The Block Group table is a CHAIN of segments, not one contiguous run.
 *
 * Why: growing has to add descriptors, and a contiguous table can only
 * grow by MOVING -- which is the one thing a running peer cannot
 * tolerate. Every mounted node caches bg_table_start and reads it on
 * the allocation path with no lock; relocate it and the peer keeps
 * compare-and-swapping descriptors at superseded blocks until it next
 * notices. A chain only ever gets LONGER, and existing links never
 * change, so a node that has not re-walked it resolves every Block
 * Group it knows about to exactly the right place -- it simply has not
 * reached the new ones yet. Out of date means "I know about less",
 * which is the harmless direction (docs/internal/BG-OWNERSHIP-DESIGN.md).
 *
 * The FIRST segment is implicit and has no header: it is the run mkfs
 * laid down at cetrafs_superblock_t.bg_table_start, holding
 * bg_table_first_count descriptors, and it never moves. That keeps a
 * never-grown volume byte-identical to one from before this existed,
 * and leaves `bg_table_start + id` correct for every Block Group that
 * was there at format time -- including on the per-block path.
 *
 * APPENDED segments each have one of these headers followed by `count`
 * descriptor blocks. The chain head is bg_table_next in the superblock;
 * each later append sets the tail segment's `next`. Either way it is
 * ONE compare-and-swap on one record inside one sector, like
 * everything else contested here.
 *
 * A crash between writing a segment and linking it leaves the segment
 * unreferenced: invisible, harmless, and reclaimable. The safe
 * direction, same as a half-grown volume.
 */
typedef struct {
    __le32 magic;                 /* CETRAFS_BGSEG_MAGIC */
    __le32 count;                 /* descriptor blocks in THIS segment */
    __le32 first_id;              /* id of the segment's first entry (a Block Group id; an inode number - 1) */
    __le32 pad0;
    __le64 next;                  /* LBA of the next segment header, 0 = tail */
    __le64 checksum;              /* CRC32C over the header with this field zeroed */
    __le64 cas_stamp;             /* reserved: G-6 stamp (CETRAFS_FEAT_INCOMPAT_CAS_STAMP); 0 */
    u8     pad[CETRAFS_BLOCK_SIZE - 40];
} CETRA_PACKED cetrafs_seg_hdr_t;

#define CETRAFS_BGSEG_MAGIC 0xC4553B65U
/* The inode table's appended segments: the same header, 'count' inodes
 * numbered from first_id + 1, followed by their bitmap
 * (cetrafs_calc_inode_bmap_blocks(count) blocks) and their records (one
 * block each). */
#define CETRAFS_INOSEG_MAGIC 0xC4553B69U
#define CETRAFS_ZGSEG_MAGIC  0xC4553B6AU /* reserved: see cetrafs_superblock_t.zg_seg_next */

/* The header's live fields and its checksum sit inside the first
 * sector, which is what lets `next` be set by one atomic swap. */
typedef char cetrafs_seg_fits_one_sector[(offsetof(cetrafs_seg_hdr_t, pad) <= CETRAFS_HOT_SECTOR) ? 1 : -1];

/* ---- Block Group Descriptor (global table; 1 block per BG) ---- */
/*  Describes a contiguous DATA region owned by a ZG. No journals here. */

typedef struct {
    __le32 bg_id;                 /* global BG id */
    __le16 owner_zg;              /* ZG that owns this BG */
    __le16 flags;                 /* CETRAFS_BG_FLAG_* */

    __le64 start_block;           /* absolute LBA of the BG region start */
    __le64 length_blocks;         /* span size in blocks */

    /* Intra‑BG offsets (relative to start_block; the header is block 0) */
    __le32 off_data_bmap;         /* data bitmap blocks start */
    __le32 off_data_region;       /* first data block usable */

    /* Counts (cached) */
    __le64 data_block_count;      /* usable data blocks in this BG */
    __le64 free_data_blocks;      /* cached free blocks */

    __le64 checksum;

    /* The count's OWNERSHIP EPOCH (v0x0004). Bumped by every reconcile --
     * the moment a Zone Group ownership transfer rewrites this
     * descriptor's count from the bitmap truth. A free-count delta is
     * only meaningful within the epoch it was accrued under (the new
     * owner's recount already includes the durable effects the delta
     * describes), so the delta-apply CAS refuses when the image's epoch
     * is not the one the delta was born in -- which is what makes a
     * stale previous owner's late flush DETECTABLE even when the
     * recomputed count happens to be byte-identical to what it expects.
     * See alloc.c's cetrafs_bg_count_mutate(). */
    __le64 reconcile_seq;
    /* The group's FREE GENERATION (format 0x000A). The owner's scrub
     * bumps it, by compare-and-swap, before it reclaims a leaked block
     * here; a pending-free entry carries the value its appender read and
     * is applied only while the two are equal
     * (cetrafs_pending_free_t.free_gen). Moves with the descriptor, so a
     * group handed back and claimed again keeps it; zero from mkfs and
     * growfs. fsck -r bumps it too when it reclaims leaks offline. */
    __le64 free_gen;
    /* The descriptor fills exactly one block (asserted below): pad is
     * the block less the 80 bytes of fields, so every checksum taken
     * over CETRAFS_BLOCK_SIZE bytes, kernel and fsck alike, covers the
     * whole struct. The mutators that zero from `pad` on keep cas_stamp. */
    __le64 cas_stamp;             /* reserved: G-6 stamp (CETRAFS_FEAT_INCOMPAT_CAS_STAMP); 0 */
    u8  pad[CETRAFS_BLOCK_SIZE - 80];
} CETRA_PACKED cetrafs_block_group_t;

/* ---- Intra‑BG Header (first block of region) ---- */
/*  The group's geometry, written once by mkfs or growfs and never
 *  again: what fsck -r rebuilds a lost descriptor from, and what a live
 *  grow checks reached the device. Who owns the group is the
 *  descriptor's alone -- a copy here (owner_zg, with flags and gen,
 *  until format 0x000A) was never updated and only misled. */

typedef struct {
    __le32 bg_id;
    __le32 off_data_bmap;         /* bitmap start (rel to BG.start) */
    __le32 off_data_region;       /* data region start (rel to BG.start) */

    __le64 length_blocks;         /* includes header + bitmap + data */
    __le64 data_block_count;

    __le64 checksum;

    u8  pad[CETRAFS_BLOCK_SIZE - 36];
} CETRA_PACKED cetrafs_bg_header_t;

/* ---- Extents: ext4‑style tree ---- */
/*  Header is followed by either leaves (cetrafs_extent_t) when eh_depth == 0,
 *  or index entries (cetrafs_extent_idx_t) when eh_depth > 0. On‑disk extent
 *  blocks start with the same header.
 */

#define CETRAFS_EXT_MAGIC          0xC3E7

typedef struct {
    __le16 eh_magic;           /* CETRAFS_EXT_MAGIC */
    __le16 eh_entries;         /* number of valid entries after header */
    __le16 eh_max;             /* max entries that fit after header */
    __le16 eh_depth;           /* 0 = leaf, >0 = index */
    __le32 eh_generation;      /* external leaf/index blocks: fresh on every write, so a
                                * block's bytes never recur (journal redo's guard); 0 inline */
} CETRA_PACKED cetrafs_extent_hdr_t;

typedef struct {
    __le32 ee_block;           /* first logical block covered */
    __le32 ee_len;             /* number of blocks (high bit for uninit opt).
                                * v2 widened this from u16: at 15 length bits
                                * one extent capped at 128 MiB, so one leaf
                                * block's entries (339 before the tail
                                * checksum, 254 now) capped a DENSE file at
                                * ~42 GiB (~32 GiB now) however much the
                                * volume held. 31
                                * bits = up to 8 TiB per extent. */
    __le32 ee_start_lo;        /* low 32 bits of physical start */
    __le16 ee_start_hi;        /* high 16 bits of physical start */
    __le16 ee_block_hi;        /* v0x000A: high 16 bits of ee_block -- a 48-bit
                                * logical start, so a file is no longer capped
                                * at 2^32 blocks (16 TiB; audit M-42) */
} CETRA_PACKED cetrafs_extent_t; /* 16 bytes */

typedef struct {
    /*
     * The logical range this entry's child covers, [ei_block,
     * ei_block_end). A CONSERVATIVE bound: it only ever widens, never
     * shrinks, so a lookup that skips on it can never skip a child that
     * holds the block -- at worst it reads one it did not need to.
     *
     * ei_block alone used to be "covers blocks >= ei_block" and nothing
     * bounded the top, so a depth-2 lookup had to read EVERY leaf until
     * it hit. The arrays are append-only and unordered, so there was no
     * other way. On a 32 GiB VM image that had fragmented to 28,659
     * extents -- about 113 leaves -- an average lookup read ~56 of them,
     * and it paid that on every single mapped block. Measured against
     * the same file early in its life (443 extents): 480 MB/s then,
     * 90 MB/s at 28k.
     *
     * Nor was ei_block a true minimum: writes into a sparse file land
     * at an arbitrary logical offset and are appended to the LAST leaf,
     * so a leaf can acquire a block below the one it was created with.
     * Both ends are maintained now.
     */
    __le32 ei_block;           /* lowest logical block in the child (inclusive), low 32 bits */
    __le32 ei_span;            /* v0x000A: end - lo, so [lo, lo + span); 0 means
                                * "unknown, must read" -- also what a child wider
                                * than 2^32 blocks is written as (the bound is
                                * conservative, unknown is always safe) */
    __le32 ei_leaf_lo;         /* low 32 bits of leaf physical block */
    __le16 ei_leaf_hi;         /* high 16 bits of leaf physical block */
    __le16 ei_block_hi;        /* v0x000A: high 16 bits of ei_block (48-bit logical) */
} CETRA_PACKED cetrafs_extent_idx_t; /* 16 bytes */

/* ---- Inode (GLOBAL) ---- */

/*
 * The record is split into TWO 512-byte sectors by WRITE OWNERSHIP
 * (v0x0005), because its two writer families cannot otherwise avoid
 * reverting each other's fields:
 *
 *  - SECTOR 0, the NAMESPACE DOMAIN: everything the namespace/lock
 *    machinery owns -- identity, stat-identity (mode/uid/gid), the nlink
 *    accumulator, ctime, the xattr pointer, both cross-node locks, read
 *    presence, dirent_seq, generation. After mkfs/create (which write
 *    the whole free record) this sector changes ONLY BY COMPARE-AND-SWAP:
 *    every live mutation -- ns-lock acquire/release with its piggybacked
 *    updates, file-lock claim/release, presence bits, link/unlink's
 *    nlink, setattr's mode -- is a CAW of this one sector, so concurrent
 *    mutations compose instead of clobbering (a blind rewrite here once
 *    reverted peers' presence bits and nlink deltas -- the *    ns-fuzz corruption family).
 *
 *  - SECTOR 1, the FILE DOMAIN: what the file DATA path owns -- size,
 *    blocks, atime/mtime, flags, and the extent-tree root. The per-block
 *    hot path (cetrafs_get_block()) accumulates its updates in core and
 *    publishes them at durability boundaries as writes of THIS sector
 *    only, so however stale the image it eventually flushes is, it
 *    physically cannot take a peer's sector-0 state backwards. Identity
 *    (ino, generation) is echoed here so each sector validates alone and
 *    a reader can detect a half-landed whole-record write (echo mismatch
 *    == transient, retried like a torn read).
 *
 * Each sector carries its own CRC32C. Directories are ns-owned end to
 * end (their "file data" is dirents, mutated only under the namespace
 *_lock), so directory code may write both sectors under that lock; the
 * sector-1-then-sector-0 publish order makes dirent_seq (sector 0) the
 * barrier a peer's freshness gate observes.
 */
#define CETRAFS_INODE_NS_BYTES 512U
/* Units per second of every inode time on disk (ctime, crtime, atime,
 * mtime): signed nanoseconds since the epoch, format 0x000A. */
#define CETRAFS_TIME_NS 1000000000LL
#define CETRAFS_INODE_FD_OFF   512U
#define CETRAFS_INODE_FD_BYTES 512U

/* The record's size ON DISK: two sectors, always, whatever the in-core
 * struct happens to measure (see the trailing-pad note on the struct).
 * This is the format constant -- the superblock's inode_size field and
 * every layout calculation use it, never sizeof(). */
#define CETRAFS_INODE_ONDISK_SIZE (CETRAFS_INODE_NS_BYTES + CETRAFS_INODE_FD_BYTES)

typedef struct {
    /* ===== SECTOR 0: the NAMESPACE DOMAIN (CAS unit) ===== */
    __le64 ino;                   /* global inode number */

    __le32 mode;                  /* S_IF* | perms (setattr holds the ns lock) */
    __le32 uid;
    __le32 gid;

    /* nlink is a cross-node ACCUMULATOR: mutated only under the
     * namespace lock, published as a CAS so concurrent deltas compose.
     * Nothing outside the namespace machinery may write it. */
    __le32 nlink;

    /* Every time in this record -- ctime, crtime, atime, mtime -- is
     * SIGNED NANOSECONDS since the epoch (CETRAFS_TIME_NS), format
     * 0x000A: whole seconds let two changes inside one second look like
     * none to rsync and make (audit 2026-11-15 L-12). An s64 spans
     * 1677..2262; the mount clamps to that range.
     *
     * ctime is namespace-owned (link/unlink/rename/chmod stamp it).
     * A write(2)'s ctime bump lives in-core on the writing node and
     * reaches the record at that node's next namespace-side update;
     * mtime (sector 1) is the cross-node-fresh "data changed" signal. */
    __le64 ctime;

    /* External xattr block (0 if none); setxattr holds the ns lock. */
    __le64 xattr_block;

    /* CETRAFS_INODE_*: written at create and by setxattr (XATTR bit),
     * both namespace-side; the file path only reads it. */
    __le32 flags;
    u32 flags_reserved; /* keep 0 */

    /* Cluster-wide exclusive open lock: whole-file, VMFS-style --
     * lock_owner_node is a Node Registry row (CETRAFS_NODE_ID_NONE when
     * unlocked); a crashed holder is reclaimed by its row going stale,
     * never by a per-lock timer. */
    __le32 lock_owner_node;
    __le32 lock_mode;             /* CETRAFS_LOCK_* */

    /* Namespace lock (v0x000A): a HELD cross-node mutex scoping
     * namespace mutation to the object actually mutated. Acquired and
     * released by CAS of this sector; a dead holder's lock is broken by
     * a waiter that finds its registry row stale (journal replayed
     * first). CETRAFS_NODE_ID_NONE (0xFFFF, NOT 0) means unlocked. */
    __le32 ns_lock_owner;
    /* The incarnation (cetrafs_node_entry_t.incarnation) of ns_lock_owner
     * that took the namespace lock; 0 while unlocked (format 0x000A). A
     * dead holder's lock is broken only while it still carries the
     * incarnation judged (F10, as for lock_owner_incarnation below). */
    __le32 ns_lock_incarnation;

    /* Which nodes hold this file open FOR READ (bit N = registry row N).
     * One CAW on a node's first read-open / last read-close; what stops
     * a peer destroying a file another node is reading. */
    __le64 read_open_nodes;

    /* Bumped by every mutation of this directory's dirent blocks --
     * the freshness gate that lets a reader trust its cached dirent
     * blocks (one fresh record read instead of one per block).
     * Directories only. */
    __le64 dirent_seq;

    /* Generation (v0x0008): stamped once at allocation, preserved by
     * every later update; how a reused inode NUMBER is told apart from
     * the same file updated. 0 is reserved as invalid. */
    __le64 generation;

    __le64 ns_checksum;           /* CRC32C over [0, 512) with this field zeroed */

    /* Which of the read_open_nodes bits are a WRITER that suspended its
     * automatic lock for a handoff (flock(LOCK_UN) on a default mount)
     * rather than a reader. The access rule (docs/internal/BASICS.md)
     * keeps a writer out while a peer reads, and the two look identical
     * in read_open_nodes; this is what lets the handoff's destination
     * claim the lock while a real reader still keeps it out. Always a
     * subset of read_open_nodes. Carved from ns_pad, which is zero on
     * every record ever written and inside ns_checksum's range already,
     * so an older volume reads "none" and nothing moves. */
    __le64 suspended_writer_nodes;

    /* The incarnation (cetrafs_node_entry_t.incarnation) behind each
     * claim above, format 0x000A: the file lock's holder, and each set
     * bit of read_open_nodes (a suspended writer is a presence bit too).
     * 0 where there is no claim. A reclaim takes a dead node's claim
     * only while it still carries the incarnation that was judged; a
     * claim the node re-took after re-attaching carries a new one and
     * is left alone (F10). */
    __le32 lock_owner_incarnation;
    __le32 read_open_incarnation[CETRAFS_MAX_READER_NODES];

    /* A STAMP (like dirent_seq: unique per write, only equality asked)
     * written by every publish that changes xattr_block -- a new block
     * or the last xattr removed. A lockless reader copies the block the
     * record names and then requires the record unchanged; xattr_block
     * alone cannot say so, because the block number cycles: freed by a
     * remove, taken by another file, freed, taken again by this one --
     * and the copy is the other file's (audit 2026-11-11 X4). 0 on a
     * record that never had one. Format 0x000A. */
    __le64 xattr_seq;

    /* Which of the read_open_nodes bits hold the file open FOR WRITE
     * under nofilelock, format 0x000A. Set with or after the presence
     * bit on a node's first write-open, cleared once its last writer's
     * close has published (or with the presence bit). Always a subset of
     * read_open_nodes. What journal replay asks of a live opener: only a
     * writer can land a write on a dead node's journaled block between
     * replay's read and its redo, so only a writer keeps an entry back
     * (audit 2026-11-15 F-37). A default mount's writer is marked by the
     * file lock instead, and never sets it. */
    __le64 write_open_nodes;
    __le64 ns_cas_stamp; /* reserved: G-6 stamp of this sector (CETRAFS_FEAT_INCOMPAT_CAS_STAMP); 0 */
    /* Birth time (statx STATX_BTIME), format 0x000A: written once by
     * the publish that creates the record, never changed after. Same
     * encoding as ctime/atime/mtime (CETRAFS_TIME_NS). */
    __le64 crtime;
    u8 ns_pad[CETRAFS_INODE_NS_BYTES - 140 - 4 * CETRAFS_MAX_READER_NODES];

    /* ===== SECTOR 1: the FILE DOMAIN ===== */
    __le64 fd_ino;                /* identity echo of .ino */
    __le64 fd_generation;         /* identity echo of .generation */

    __le64 size;                  /* bytes */
    __le64 blocks;                /* 512B sectors for stat(2) */

    __le64 atime;
    __le64 mtime;

    /* Extent tree embedded root (ext4-style): up to 4 extents (depth 0)
     * or 4 index entries (depth 1/2) inline; past that it spills into
     * external leaf/interior blocks referenced by et.idx[]. */
    cetrafs_extent_hdr_t eh;
    union {
        cetrafs_extent_t    leaf[4]; /* depth==0: up to 4 inline extents */
        cetrafs_extent_idx_t idx[4]; /* depth>0: up to 4 inline indexes */
    } CETRA_PACKED et;

    /* The FILE-domain analogue of dirent_seq: a unique stamp written by
     * every publish of this sector, so a peer can tell "this file's
     * size/extent tree changed since I cached it" from one record read
     * instead of re-reading the tree per block.
     *
     * Needed because the predicate that used to gate that cache --
     * "no peer has this file OPEN right now" -- answers a different
     * question than the one asked of it. A peer that WROTE the file and
     * CLOSED it is not open, so the predicate says "trust your cache"
     * about a cache filled before those writes. A survivor then maps a
     * VM image through an extent tree frozen at whenever it last looked,
     * and qemu cannot open the disk, while a freshly-mounted node reads
     * it perfectly. Exactly the bug dirent_seq was added
     * for; regular files were left on the old predicate.
     *
     * Like dirent_seq this is a STAMP, not a counter: it must be unique
     * per write -- two nodes incrementing from the same base would both
     * write the same value for different content. Across nodes only
     * equality is asked. Nothing orders two stamps: the low 48 bits wrap
     * every ~3.26 days, so a stamp from before a wrap can look newer than
     * one written after it. A node that must judge whether its own read is
     * superseded re-reads and compares stamps for equality only.
     */
    __le64 file_seq;
/* file_seq layout: the publishing node's registry row in the top 16
 * bits, a nanosecond clock in the low 48.
 *
 * SELF-IDENTIFYING ON PURPOSE. The reader has to tell its OWN publish
 * from a peer's, and it cannot do that by bookkeeping: every path that
 * writes the file sector stamps, and one that forgot to record what it
 * stamped would make the node treat its own writeback as a peer's
 * change -- dropping that file's extent tree AND its whole page cache,
 * once a second, forever. That is exactly what shipped: a running VM's
 * I/O fell to re-reading the LUN continuously, with nothing in dmesg
 * because nothing was failing (found in testing).
 *
 * Decodability is what makes the property structural instead of a rule
 * every future writer has to remember.
 *
 * Still unique per write, which is the requirement dirent_seq's comment
 * explains: two nodes can never collide (different high bits), and one
 * node's stamps strictly increase within a mount (cetrafs_sb_stamp_ns()
 * says what a remount and the 48-bit wrap leave). Only equality is ever
 * asked of it. */
#define CETRAFS_FILE_SEQ_NODE_SHIFT 48
#define CETRAFS_FILE_SEQ_VAL_MASK   ((1ULL << CETRAFS_FILE_SEQ_NODE_SHIFT) - 1)
#define CETRAFS_FILE_SEQ_NODE(seq)  ((u32) ((seq) >> CETRAFS_FILE_SEQ_NODE_SHIFT))

    __le64 fd_checksum;           /* CRC32C over [512, 1024) with this field zeroed */

    /*
     * NO TRAILING PAD -- deliberately. The FILE sector's on-disk tail
     * (everything past fd_checksum, out to 1024) is dead space that is
     * always written as ZERO, so carrying it in the struct bought
     * nothing and cost 372 bytes (1024 - sizeof, 652) on every stack
     * frame holding a record.
     *
     * That was not cosmetic: v0x0005 grew this struct from 204 to 1024
     * bytes, which put 49 functions over the kernel's 1 KiB
     * -Wframe-larger-than limit. Measured with the stack tracer on a
     * plain create(2): cetrafs_create_locked (1128) ->
     * cetrafs_dir_add_entry (1216) -> cetrafs_inode_stage_record
     * (1080) = 3.4 KiB of a 7.1 KiB peak, on a 16 KiB stack that still
     * has dm-multipath, SCSI and the IOMMU to go underneath it.
     *
     * The SECTOR 0 pad above stays: it is structural, pinning fd_ino to
     * offset 512 so a record still overlays the on-disk image directly.
     * The file sector's live bytes are CETRAFS_INODE_FD_LIVE; the tail
     * is reconstructed as zeros when an image is built or checksummed
     * (cetrafs_inode_fd_to_image(), cetrafs_sector_crc()).
     */
} CETRA_PACKED cetrafs_inode_t;

/* Live (in-core) bytes of the FILE sector -- what a record actually
 * carries, as opposed to the CETRAFS_INODE_FD_BYTES it occupies on
 * disk. Everything in between is the zero tail described above. */
#define CETRAFS_INODE_FD_LIVE ((unsigned int) (sizeof(cetrafs_inode_t) - CETRAFS_INODE_FD_OFF))
/* The G-6 stamp of the file sector (CETRAFS_FEAT_INCOMPAT_CAS_STAMP), 8
 * bytes at this offset in the sector: the head of the tail, which the
 * sector's CRC takes as zeros -- so, unlike every other stamp, this one
 * is NOT under a checksum. A damaged one can only make a timed-out
 * swap's verdict UNDECIDABLE or wrong about whose swap it is; the
 * namespace sector's stamp, checksummed, is the record's other one. */
#define CETRAFS_INODE_FD_STAMP_OFF CETRAFS_INODE_FD_LIVE

/* The two-sector contract is load-bearing: sector-granular CAS and the
 * sector-only write primitives depend on these exact offsets. The
 * record still overlays sector 0 and the head of sector 1 byte for
 * byte; only the file sector's zero tail is absent. */
typedef char cetrafs_inode_fd_domain_starts_at_512[(offsetof(cetrafs_inode_t, fd_ino) == 512) ? 1 : -1];
typedef char cetrafs_inode_ns_sector_is_whole[(offsetof(cetrafs_inode_t, fd_ino) == CETRAFS_INODE_NS_BYTES) ? 1 : -1];
typedef char cetrafs_inode_fd_live_fits_its_sector[(sizeof(cetrafs_inode_t) <= CETRAFS_INODE_ONDISK_SIZE) ? 1 : -1];
/* fd_checksum is the last live field: the tail starts right after it. */
typedef char cetrafs_inode_fd_checksum_is_last[(offsetof(cetrafs_inode_t, fd_checksum) + 8 == sizeof(cetrafs_inode_t))
                                                   ? 1
                                                   : -1];

/*
 * The FILE sector, record <-> on-disk image. The image is always a full
 * CETRAFS_INODE_FD_BYTES; the record holds only the live head, so the
 * tail is zero-filled on the way out and ignored on the way in. Every
 * sector-granular writer goes through these rather than hand-rolling
 * the geometry (which is how the pad came to be load-bearing at all).
 */
static inline void cetrafs_inode_fd_to_image(void *image, const cetrafs_inode_t *rec)
{
    memcpy(image, (const u8 *) rec + CETRAFS_INODE_FD_OFF, CETRAFS_INODE_FD_LIVE);
    memset((u8 *) image + CETRAFS_INODE_FD_LIVE, 0, CETRAFS_INODE_FD_BYTES - CETRAFS_INODE_FD_LIVE);
}

static inline void cetrafs_inode_fd_from_image(cetrafs_inode_t *rec, const void *image)
{
    memcpy((u8 *) rec + CETRAFS_INODE_FD_OFF, image, CETRAFS_INODE_FD_LIVE);
}

/* Record-to-record copy of the file domain (the in-core shadow). */
static inline void cetrafs_inode_fd_copy(cetrafs_inode_t *dst, const cetrafs_inode_t *src)
{
    memcpy((u8 *) dst + CETRAFS_INODE_FD_OFF, (const u8 *) src + CETRAFS_INODE_FD_OFF, CETRAFS_INODE_FD_LIVE);
}

/* Inode flags */
#define CETRAFS_INODE_EXTENTS      0x00000001  /* inode uses extents (always true here) */
/* Set while the record names an xattr block, cleared when it stops
 * (kmod/xattr.c). Maintained, never read: the xattr_block field is the
 * truth, and nothing -- kernel, fsck or tools -- may decide anything on
 * this bit. It is kept so every writer leaves the same records. */
#define CETRAFS_INODE_XATTR        0x00000008
/* The record's namespace counts (a directory's size and nlink, a file's
 * nlink) may be behind its entries: an operation stopped holding the
 * namespace lock, and the recount owed by whoever took it over failed.
 * Set in the swap that releases the lock; the next acquirer recounts
 * before building on the counts and clears it (cetrafs_ns_reconcile()). */
#define CETRAFS_INODE_COUNT_UNVERIFIED 0x00000010
/* A TRIM of this file was answered by zeroing in place because a peer
 * had it open: the space it would have freed is owed, and a background
 * pass gives back every whole sparse unit that reads zero once the file
 * has no peer (kmod/zscan.c). Only the fact is kept, never the ranges.
 * SCANNING: a pass is under way, or died; read as owed by everyone.
 * Both set and cleared by CAS of the namespace sector. A build that
 * predates them never sets them and ignores them. */
#define CETRAFS_INODE_ZERO_SCAN     0x00000020
#define CETRAFS_INODE_ZERO_SCANNING 0x00000040

/* Inode open-lock modes (lock_owner_node/lock_mode above) */
#define CETRAFS_LOCK_NONE          0 /* unlocked */
#define CETRAFS_LOCK_EXCLUSIVE     1 /* held by lock_owner_node; blocks opens from any other node */
/* Held by lock_owner_node for a background relocation of an idle file
 * (the defrag janitor -- defrag.cetra opens the file for write and
 * pins on that writer's EXCLUSIVE, which is never asked back): it blocks
 * opens like EXCLUSIVE, but a peer that wants the file may ask for it
 * back by swapping in YIELD. */
#define CETRAFS_LOCK_RELOCATING    2
/* RELOCATING, and a peer has asked: the mover stops at its next step
 * boundary and clears the lock. Still held until it does. */
#define CETRAFS_LOCK_YIELD         3

/* Is the open lock held, in any of its modes? */
static inline int cetrafs_lock_mode_held(u32 m)
{
    return m == CETRAFS_LOCK_EXCLUSIVE || m == CETRAFS_LOCK_RELOCATING || m == CETRAFS_LOCK_YIELD;
}

/* ---- Directory entries (fixed‑size) ---- */

typedef enum {
    CETRAFS_FT_UNKNOWN = 0,
    CETRAFS_FT_REG     = 1,
    CETRAFS_FT_DIR     = 2,
    CETRAFS_FT_LNK     = 3,
    CETRAFS_FT_CHR     = 4,
    CETRAFS_FT_BLK     = 5,
    CETRAFS_FT_FIFO    = 6,
    CETRAFS_FT_SOCK    = 7,
} cetrafs_filetype_t;

typedef struct {
    __le64 inode;              /* target inode */
    __le16 name_len;           /* strlen(name) */
    u8  file_type;             /* cetrafs_filetype_t */
    char name[CETRAFS_FILENAME_MAX];
} CETRA_PACKED cetrafs_dirent_t;

/* Dirent-block tail checksum (v0x0007): lookups/readdir
 * deliberately take no namespace lock, so a reader can observe a peer's
 * in-flight dirent-block write torn (a 4 KiB write is not atomic against
 * a concurrent read on a real transport). Without a checksum a torn read
 * mis-parses silently; with one, the reader detects it and simply
 * re-reads (the writer syncs under the ns mutex, so a retry converges).
 * The tail lives in the block's natural slack -- 15 dirents * 266 bytes
 * = 3990, leaving 106 bytes free -- so it costs no dirent capacity. crc
 * covers bytes [0, CETRAFS_DIRENT_TAIL_OFF) of the block, same CRC32C
 * convention as everything else; magic distinguishes a stamped block
 * from a legacy/garbage one (reformat-only format change, so in practice
 * every block is stamped -- the magic is a parse guard, not a compat
 * shim). */
#define CETRAFS_DIRENT_TAIL_MAGIC 0x44424c4bu /* "DBLK" */

typedef struct {
    __le32 magic; /* CETRAFS_DIRENT_TAIL_MAGIC */
    __le32 crc;   /* CRC32C of the block's first CETRAFS_DIRENT_TAIL_OFF bytes */
} CETRA_PACKED cetrafs_dirent_tail_t;

#define CETRAFS_DIRENT_TAIL_OFF (CETRAFS_BLOCK_SIZE - sizeof(cetrafs_dirent_tail_t))
/* How many dirents fit before the tail -- (4096-8)/266 = 15, the same 15
 * that fit before the tail existed (the tail lives in what was slack). */
#define CETRAFS_DIRENTS_PER_BLOCK ((CETRAFS_DIRENT_TAIL_OFF) / sizeof(cetrafs_dirent_t))


/* ---- XAttrs (simple fixed array per inode, optional external block later) ---- */

typedef struct {
    char key[CETRAFS_XATTR_KEY_MAX];
    __le16  value_len;
    u8   value[CETRAFS_XATTR_VALUE_MAX];
} CETRA_PACKED cetrafs_xattr_entry_t;

/*
 * Structure sanity of a tail-checked block, which is NOT what its
 * checksum proves: the counts and lengths a reader indexes with. ONE
 * definition for the kernel (cetrafs_blk_struct_ok_magic(), on every
 * read) and fsck (on every block it walks), so the two cannot disagree
 * about what a valid block is -- fsck clamped these counts in silence
 * and called a volume clean whose blocks the kernel refuses.
 *
 * For an extent leaf or index this is a few integer compares on the
 * header (it runs on the per-block mapping path: docs/PERFORMANCE.md;
 * nothing proportional to the entry count); dirent and xattr blocks
 * are read by namespace operations only, so their entries are scanned.
 */
static inline int cetrafs_blk_struct_ok(const void *blk, u32 magic)
{
    unsigned int i;

    switch (magic) {
    case CETRAFS_DIRENT_TAIL_MAGIC: {
        const cetrafs_dirent_t *de = (const cetrafs_dirent_t *) blk;

        for (i = 0; i < CETRAFS_DIRENTS_PER_BLOCK; i++) {
            const unsigned int len = cetrafs_le16(de[i].name_len);

            if (len > CETRAFS_FILENAME_MAX)
                return 0;
#ifdef __KERNEL__
            /* A live entry's name is what a directory operation wrote:
             * one byte at least, and no '/' or NUL -- the VFS refuses
             * either in readdir with -EIO, every time, so one such
             * entry made the whole directory unlistable. Kernel only:
             * fsck checks each name itself and reports the one entry
             * (not repaired), where refusing the block here would lose
             * every good name beside it (fsck_dir_names.sh). */
            if (cetrafs_le64(de[i].inode) &&
                (!len || memchr(de[i].name, '/', len) || memchr(de[i].name, '\0', len)))
                return 0;
#endif
        }
        return 1;
    }
    case CETRAFS_XATTR_TAIL_MAGIC: {
        /* As many entries as fit in the block. (A CETRAFS_MAX_XATTRS of
         * 16 used to sit beside this, enforced by nothing and wrong
         * about the block, which holds 12.) */
        const cetrafs_xattr_entry_t *xa = (const cetrafs_xattr_entry_t *) blk;
        const unsigned int per_block = CETRAFS_BLOCK_SIZE / sizeof(cetrafs_xattr_entry_t);

        for (i = 0; i < per_block; i++) {
            if (cetrafs_le16(xa[i].value_len) > CETRAFS_XATTR_VALUE_MAX)
                return 0;
            /* compared with strcmp() and measured with strlen() */
            if (!memchr(xa[i].key, '\0', CETRAFS_XATTR_KEY_MAX))
                return 0;
        }
        return 1;
    }
    /* A tree block's header as cetrafs_write_new_node() writes it: the
     * extent magic, a level that fits its kind (a leaf is level 0, an
     * interior 1..CETRAFS_EXT_MAX_DEPTH), and eh_max the block's own
     * capacity. Integer compares only: the per-block budget holds. */
    case CETRAFS_LEAF_TAIL_MAGIC: {
        const cetrafs_extent_hdr_t *h = (const cetrafs_extent_hdr_t *) blk;

        return cetrafs_le16(h->eh_magic) == CETRAFS_EXT_MAGIC && cetrafs_le16(h->eh_depth) == 0 &&
               cetrafs_le16(h->eh_max) == CETRAFS_EXT_BLOCK_MAX_LEAVES &&
               cetrafs_le16(h->eh_entries) <= CETRAFS_EXT_BLOCK_MAX_LEAVES;
    }
    case CETRAFS_INDEX_TAIL_MAGIC: {
        const cetrafs_extent_hdr_t *h = (const cetrafs_extent_hdr_t *) blk;

        return cetrafs_le16(h->eh_magic) == CETRAFS_EXT_MAGIC && cetrafs_le16(h->eh_depth) >= 1 &&
               cetrafs_le16(h->eh_depth) <= CETRAFS_EXT_MAX_DEPTH &&
               cetrafs_le16(h->eh_max) == CETRAFS_EXT_BLOCK_MAX_IDX &&
               cetrafs_le16(h->eh_entries) <= CETRAFS_EXT_BLOCK_MAX_IDX;
    }
    default:
        return 1;
    }
}

/* ---- Feature bits ---- */
#define CETRAFS_FEAT_INCOMPAT_EXTENTS      (1ULL << 0)
#define CETRAFS_FEAT_INCOMPAT_GLOBAL_ITBL  (1ULL << 1) /* single global inode table */
#define CETRAFS_FEAT_INCOMPAT_BIT2_UNUSED  (1ULL << 2) /* was PR_AWARE, removed with SCSI PR */
#define CETRAFS_FEAT_INCOMPAT_NODE_REGISTRY (1ULL << 3) /* node_table_* SB fields are valid */
/*
 * Audit 2026-11-15 G-6: every CAS-managed sector carries a stamp that
 * every swap moves to a value no swap wrote before, so a region never
 * returns to an earlier image and an unknown outcome is decided by a
 * re-read (kmod/caw.c, cetrafs_cas_stamp_next()). The stamps: cas_stamp
 * in the superblock, Zone Group hot sector, Block Group descriptor, Node
 * Registry row, journal flag block and segment header; ns_cas_stamp in
 * an inode's namespace sector; CETRAFS_INODE_FD_STAMP_OFF in its file
 * sector; the trailers of bitmap and pending-free sectors. Low 32 bits:
 * the swaps the sector has taken; high 32: the swap's own token, its
 * writer (registry row, or a reserved range) in the top 8 bits and a
 * per-writer count below. Each
 * is inside its structure's checksum, re-stamped with it (the file
 * sector's is in the tail its CRC takes as zeros). mkfs sets this bit;
 * a build that moves no stamp cannot mount the volume, and this one
 * refuses a volume without it.
 */
#define CETRAFS_FEAT_INCOMPAT_CAS_STAMP     (1ULL << 4)

/*
 * RESERVED (A-13): the Zone Group table carries appended segments
 * (cetrafs_superblock_t.zg_seg_next, zg_first_count). A build that
 * appends one sets this bit, so a build that cannot follow the chain
 * refuses the volume by its feature word as well as by the fields
 * (cetrafs_sb_zg_chained()). No build sets it yet.
 */
#define CETRAFS_FEAT_INCOMPAT_ZG_CHAIN      (1ULL << 5)

/*
 * What this build understands, per class: the one definition the module,
 * fsck and growfs all check against. A later
 * format change is a new bit, not a version bump, wherever an older
 * build can be told what to do about a volume that has it:
 *
 *   INCOMPAT  -- an older build cannot even read the volume right: it
 *                refuses to mount it, fsck refuses to check it.
 *   RO_COMPAT -- an older build reads it right but would write it wrong:
 *                it mounts read-only only.
 *   COMPAT    -- an older build reads and writes it right; the module
 *                ignores the bit. It mounts read-WRITE, so its scrub and
 *                allocator run over the volume: a COMPAT structure must
 *                keep every block it uses set in the data bitmaps AND
 *                reachable by the scrub's reference set
 *                (scrub_build_refset()), or an older module frees it as
 *                leaked. A structure that cannot promise both is
 *                RO_COMPAT.
 *
 * fsck -r and growfs refuse a volume with an unknown bit in ANY class:
 * they rewrite structures, and a structure they cannot see -- even a
 * compatible one -- reads to them as space nobody uses. A plain fsck
 * still checks it and says its verdict may not cover it. Not for mixed
 * versions, which are not supported: for a format that only ever grows.
 */
#define CETRAFS_FEAT_INCOMPAT_SUPP                                                                                     \
    (CETRAFS_FEAT_INCOMPAT_EXTENTS | CETRAFS_FEAT_INCOMPAT_GLOBAL_ITBL | CETRAFS_FEAT_INCOMPAT_NODE_REGISTRY |          \
     CETRAFS_FEAT_INCOMPAT_CAS_STAMP)
#define CETRAFS_FEAT_RO_COMPAT_SUPP 0ULL
#define CETRAFS_FEAT_COMPAT_SUPP    0ULL



/* ------------------------------------------ */
/* ---- Layout math helpers (mkfs/mount) ---- */
/* ------------------------------------------ */

/*
 * Global inode structures
 */
/* The last 16 bytes of every bitmap sector (see CETRAFS_BMAP_SECTOR). */
typedef struct {
    __le64 stamp; /* reserved for a per-sector CAS stamp (audit G-6); 0 */
    __le32 pad;
    __le32 crc;   /* CRC32C over the sector's first CETRAFS_BMAP_CRC_LEN bytes */
} CETRA_PACKED cetrafs_bmap_trailer_t;

/* Bit n of a bitmap: the block of the bitmap it is in... */
static inline u64 cetrafs_bmap_blk(u64 n)
{
    return n / CETRAFS_BMAP_BLOCK_BITS;
}

/* ...and its bit offset in that block's buffer, the trailers skipped. */
static inline u64 cetrafs_bmap_off(u64 n)
{
    const u64 r = n % CETRAFS_BMAP_BLOCK_BITS;

    return r / CETRAFS_BMAP_SECTOR_BITS * (CETRAFS_BMAP_SECTOR * 8ULL) + r % CETRAFS_BMAP_SECTOR_BITS;
}

/* The bitmap bit a buffer offset stands for: the inverse of the two
 * above, for an offset that is not inside a trailer. */
static inline u64 cetrafs_bmap_bit(u64 blk, u64 off)
{
    return blk * CETRAFS_BMAP_BLOCK_BITS + off / (CETRAFS_BMAP_SECTOR * 8ULL) * CETRAFS_BMAP_SECTOR_BITS +
           off % (CETRAFS_BMAP_SECTOR * 8ULL);
}

/* Sector 'i' of a bitmap block's buffer, and its trailer. */
static inline cetrafs_bmap_trailer_t *cetrafs_bmap_trailer(void *block, u64 i)
{
    return (cetrafs_bmap_trailer_t *) ((u8 *) block + (i + 1) * CETRAFS_BMAP_SECTOR - CETRAFS_BMAP_TRAILER);
}

/* Bit 'bit' of a bitmap held as its device image, block after block --
 * for a tool or a walk that reads a whole bitmap at once. */
static inline int cetrafs_bmap_get(const void *image, u64 bit)
{
    const u64 o = cetrafs_bmap_blk(bit) * (CETRAFS_BLOCK_SIZE * 8ULL) + cetrafs_bmap_off(bit);

    return (((const u8 *) image)[o / 8] >> (o % 8)) & 1;
}

/* Set ('v' non-zero) or clear it; the sector's CRC is the caller's to
 * restamp before the image is written. */
static inline void cetrafs_bmap_put(void *image, u64 bit, int v)
{
    const u64 o = cetrafs_bmap_blk(bit) * (CETRAFS_BLOCK_SIZE * 8ULL) + cetrafs_bmap_off(bit);
    u8 *p = (u8 *) image + o / 8;

    *p = v ? (u8) (*p | (1u << (o % 8))) : (u8) (*p & ~(1u << (o % 8)));
}

static inline u64 cetrafs_calc_bmap_blocks(u64 bits)
{
    return CETRAFS_DIV_ROUND_UP(bits, CETRAFS_BMAP_BLOCK_BITS);
}

static inline u64 cetrafs_calc_inode_bmap_blocks(u64 inodes_count)
{ return cetrafs_calc_bmap_blocks(inodes_count); }

static inline u64 cetrafs_calc_inode_table_blocks(u64 inodes_count, u32 inode_size)
{
    /* v0x0007: ONE record per block, not densely packed.
     * Packing ~22 inodes (or 32 Node Registry rows) per block made every
     * record write a read-modify-write of a block shared with records
     * OTHER nodes own and update -- two kernels concurrently RMW-ing the
     * same block clobber each other's in-flight updates no matter how
     * fresh their reads are (item f's fix closed the unbounded-staleness
     * case; this closes the concurrency case structurally). Each record
     * still occupies only inode_size/node_entry_size bytes at the start
     * of its block (the rest is dead space); record_size stays what the
     * checksum covers. Costs table space (bounded by the new inode-count
     * default above), buys: no block-mates, so no cross-record clobber
     * is even expressible. */
    (void) inode_size;
    return inodes_count;
}

/*
 * One run of the inode table as a reader resolves it: inodes
 * [first, first + count) -- numbered from 1 -- whose bitmap starts at
 * block 'bmap' (bit 0 is inode 'first') and whose records start at block
 * 'table', one per block. The kernel and the tools build the list once
 * from the superblock and resolve every inode through it, never through
 * the superblock's fields directly.
 */
struct cetrafs_iseg {
    u64 first;
    u64 count;
    u64 bmap;
    u64 table;
};

static inline u64 cetrafs_iseg_bmap_blocks(const struct cetrafs_iseg *s)
{
    return cetrafs_calc_inode_bmap_blocks(s->count);
}

/*
 * The most segments an inode table may have: the implicit first one and
 * every grow that added inodes. A segment may hold one inode, so the
 * chain was bounded only by inodes_count (4G): a hostile image made the
 * mount allocate and walk millions of them, and every inode-number
 * resolution search them (audit 2026-11-15 F-66). The kernel and fsck
 * refuse a longer chain; growfs refuses a grow that would make one.
 */
#define CETRAFS_ISEG_MAX 1024

/* The run holding inode 'ino', or NULL: none does. Runs are in inode
 * order: the last whose first is at or below 'ino'. */
static inline const struct cetrafs_iseg *cetrafs_iseg_find(const struct cetrafs_iseg *s, u32 n, u64 ino)
{
    u32 lo = 0, hi = n;

    while (lo < hi) {
        u32 mid = lo + (hi - lo) / 2;

        if (s[mid].first <= ino)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (!lo)
        return NULL;
    return ino - s[lo - 1].first < s[lo - 1].count ? &s[lo - 1] : NULL;
}

/* The block holding inode 'ino''s record, or 0: no such inode. */
static inline u64 cetrafs_iseg_record(const struct cetrafs_iseg *s, u32 n, u64 ino)
{
    const struct cetrafs_iseg *g = cetrafs_iseg_find(s, n, ino);

    return g ? g->table + (ino - g->first) : 0;
}

/* The bitmap block holding inode 'ino''s bit, and the bit's offset in
 * that block's buffer (cetrafs_bmap_off(): NOT a bit number); 0: no such
 * inode. */
static inline u64 cetrafs_iseg_bit(const struct cetrafs_iseg *s, u32 n, u64 ino, u64 *off)
{
    const struct cetrafs_iseg *g = cetrafs_iseg_find(s, n, ino);

    if (!g)
        return 0;
    *off = cetrafs_bmap_off(ino - g->first);
    return g->bmap + cetrafs_bmap_blk(ino - g->first);
}

/* Inodes in the implicit first segment of the table (the run at
 * inode_bmap_start / inode_table_start): all of them on a table that has
 * never grown. */
/* The Zone Groups in the first table: zg_first_count, or all of them on
 * a table that has never grown. Block Groups are sharded over THIS
 * count, never over zone_group_count: the shard of a Block Group must
 * not move when Zone Groups are added (A-13). */
static inline u32 cetrafs_sb_zg_first_count(const cetrafs_superblock_t *sb)
{
    return cetrafs_le32(sb->zg_first_count) ? cetrafs_le32(sb->zg_first_count) : cetrafs_le32(sb->zone_group_count);
}

/* The Zone Group a Block Group is sharded to: its owner at mkfs, and the
 * record that counts its capacity while nobody owns it. */
static inline u32 cetrafs_sb_zg_shard(const cetrafs_superblock_t *sb, u32 bg_id)
{
    return bg_id % cetrafs_sb_zg_first_count(sb);
}

/* The superblock names a Zone Group table chain (A-13): room no build
 * follows yet -- the mount, fsck and growfs refuse such a volume. */
static inline int cetrafs_sb_zg_chained(const cetrafs_superblock_t *sb)
{
    return cetrafs_le64(sb->zg_seg_next) ||
           (cetrafs_le32(sb->zg_first_count) && cetrafs_le32(sb->zg_first_count) != cetrafs_le32(sb->zone_group_count));
}

static inline u64 cetrafs_sb_inode_first_count(const cetrafs_superblock_t *sb)
{
    return cetrafs_le32(sb->inode_first_count) ? cetrafs_le32(sb->inode_first_count) : cetrafs_le32(sb->inodes_count);
}

#ifndef __KERNEL__
#include <unistd.h>
/*
 * For a tool that reads one inode offline (tests/helpers): the block of
 * inode 'ino''s record, following the table chain from the superblock,
 * and -- if bmap is not NULL -- its bitmap block and the bit's offset in
 * it (cetrafs_bmap_off(), not a bit number). 0: no such
 * inode, or a chain that does not reach it. The kernel and fsck walk the
 * chain once, checked; this trusts what it reads beyond magic and
 * numbering, which is what a poke tool needs.
 */
static inline u64 cetrafs_u_ino_lba(int fd, const cetrafs_superblock_t *sb, u64 ino, u64 *bmap, u64 *off)
{
    struct cetrafs_iseg g = {1, cetrafs_sb_inode_first_count(sb), cetrafs_le64(sb->inode_bmap_start),
                             cetrafs_le64(sb->inode_table_start)};
    u64 next = cetrafs_le64(sb->inode_seg_next);
    u32 guard = 0;

    if (!ino || ino > cetrafs_le32(sb->inodes_count))
        return 0;
    while (ino - g.first >= g.count) {
        cetrafs_seg_hdr_t h;

        if (!next || ++guard > (1U << 20) ||
            pread(fd, &h, sizeof(h), (off_t) (next * CETRAFS_BLOCK_SIZE)) != (ssize_t) sizeof(h) ||
            cetrafs_le32(h.magic) != CETRAFS_INOSEG_MAGIC || cetrafs_le32(h.first_id) != g.first + g.count - 1)
            return 0;
        g.first += g.count;
        g.count = cetrafs_le32(h.count);
        g.bmap = next + 1;
        g.table = next + 1 + cetrafs_calc_inode_bmap_blocks(g.count);
        next = cetrafs_le64(h.next);
    }
    if (bmap) {
        *bmap = g.bmap + cetrafs_bmap_blk(ino - g.first);
        *off = cetrafs_bmap_off(ino - g.first);
    }
    return g.table + (ino - g.first);
}
#endif

static inline u64 cetrafs_default_inodes_for_bytes(u64 bytes_total)
{
    /* heuristic for mkfs when user does not specify -N */
    u64 n = bytes_total / CETRAFS_DEFAULT_INODE_RATIO;

    if (n < 1024)
        return 1024; /* minimum floor to keep / and a few files */
    if (n > CETRAFS_DEFAULT_INODES_MAX)
        return CETRAFS_DEFAULT_INODES_MAX;
    return n;
}

/*
 * Block Group (BG) internal layout math
 * Given a BG length in blocks, compute:
 *  - number of data-bitmap blocks (dense)
 *  - offsets for bitmap and data region
 *  - total usable data blocks
 *
 * Derivation: Let L = length_blocks - 1 (exclude header). Each bitmap block
 * maps CETRAFS_BMAP_BLOCK_BITS data blocks and itself consumes 1 block.
 * Minimal bitmap blocks x is ceil(L / (BMAP_BLOCK_BITS + 1)).
 */
static inline u64 cetrafs_calc_bg_dbm_blocks(u64 bg_length_blocks)
{
    if (bg_length_blocks <= CETRAFS_BG_HEADER_BLOCKS)
        return 0; /* invalid BG; sanity check elsewhere */
    u64 L = bg_length_blocks - CETRAFS_BG_HEADER_BLOCKS;
    return CETRAFS_DIV_ROUND_UP(L, CETRAFS_BMAP_BLOCK_BITS + 1ULL);
}

/* The layout of a group of bg_length_blocks on a volume aligned to
 * align_blocks (cetrafs_superblock_t.data_align_blocks; 0 reads as 1):
 * the data region starts at the first multiple of the alignment past
 * the header and the bitmap, and the bitmap ends where the data starts
 * -- any gap the alignment leaves is between the header and the bitmap.
 * [off_data_bmap, off_data_region) IS the bitmap to every reader (the
 * allocator, the flush, the grow's zero check, fsck): a gap after it
 * would be read as bitmap blocks nobody zeroed. The one definition:
 * mkfs, growfs, fsck and the kernel's grow check all use it. */
static inline void cetrafs_calc_bg_layout(u64 bg_length_blocks,
                                          u64 align_blocks,
                                          u32 *off_data_bmap,
                                          u32 *off_data_region,
                                          u64 *data_block_count)
{
    u64 dbm = cetrafs_calc_bg_dbm_blocks(bg_length_blocks);
    u64 off_data = CETRAFS_BG_HEADER_BLOCKS + dbm;   /* header at 0 */
    u64 off_bmap, data_cnt;

    if (align_blocks > 1)
        off_data = (off_data + align_blocks - 1) / align_blocks * align_blocks;
    off_bmap = off_data - dbm;
    data_cnt = (bg_length_blocks > off_data) ? (bg_length_blocks - off_data) : 0;

    if (off_data_bmap)   *off_data_bmap   = (u32)off_bmap;
    if (off_data_region) *off_data_region = (u32)off_data;
    if (data_block_count)*data_block_count= data_cnt;
}

/* Data alignment: what mkfs uses unless told otherwise (1 MiB, the
 * common array allocation unit and partition boundary), and the most
 * it accepts (64 MiB). */
#define CETRAFS_DATA_ALIGN_DEFAULT_BLOCKS (1048576ULL / CETRAFS_BLOCK_SIZE)
#define CETRAFS_DATA_ALIGN_MAX_BLOCKS     (67108864ULL / CETRAFS_BLOCK_SIZE)

/* Is align_blocks a data alignment a volume of bg_size_blocks groups
 * may have? A power of two up to the maximum that divides the group
 * size -- so every group of a volume whose first one is aligned is
 * aligned too -- and leaves the group data. Checked by the mount, fsck
 * and growfs before any of them uses it. */
static inline int cetrafs_data_align_ok(u64 align_blocks, u64 bg_size_blocks)
{
    u64 cnt;

    if (!align_blocks || align_blocks > CETRAFS_DATA_ALIGN_MAX_BLOCKS || (align_blocks & (align_blocks - 1)) ||
        !bg_size_blocks || bg_size_blocks % align_blocks)
        return 0;
    cetrafs_calc_bg_layout(bg_size_blocks, align_blocks, 0, 0, &cnt);
    return cnt > 0;
}

/* ---- Extent helpers (ext4-compatible layout semantics) ---- */
/* A file's logical blocks are addressed by cetrafs_extent_t.ee_block and
 * ee_block_hi, 48 bits together -- so no file can be longer than 2^48
 * blocks (1 EiB at 4 KiB). This is a FORMAT limit, not a policy one: the
 * setters below truncate past it and would alias a low offset in the
 * same file. fs.c clamps s_maxbytes by it and file.c refuses past it. */
#define CETRAFS_MAX_FILE_BLOCKS (1ULL << 48) /* v0x000A: 48-bit logical blocks */
/* Physical addresses are 48 bits too (ee_start, ei_leaf): a volume of
 * more blocks than this would have LBAs the setters truncate, so the
 * mount, fsck and mkfs refuse one. */
#define CETRAFS_MAX_TOTAL_BLOCKS (1ULL << 48)
/* A record's size, bounded by what the format can address: the kernel
 * refuses a record past it (-EUCLEAN, cetrafs_size_sane()) and fsck
 * reports one -- one constant for both, or they drift (audit 2026-11-22
 * N-47). */
#define CETRAFS_MAX_FILE_BYTES (CETRAFS_MAX_FILE_BLOCKS * (u64) CETRAFS_BLOCK_SIZE)

#define CETRAFS_EXT_LEN_MASK   0x7FFFFFFFu
#define CETRAFS_EXT_UNINIT     0x80000000u

static inline u32 cetrafs_extent_len(__le32 ee_len)
{ return cetrafs_le32(ee_len) & CETRAFS_EXT_LEN_MASK; }

static inline int cetrafs_extent_is_uninit(__le32 ee_len)
{ return (cetrafs_le32(ee_len) & CETRAFS_EXT_UNINIT) != 0; }

/*
 * An extent holds at most CETRAFS_EXT_LEN_MASK blocks, and a Block Group
 * up to U32_MAX: a run longer than an extent can exist. Every call that
 * GROWS a length checks it against the mask first (enumerated 2026-11-19,
 * L-10; every other call shrinks or splits a length that was valid):
 * file.c's neighbour pick for a coalesce (cetrafs_leaf_array_neighbours()
 * and its bridge), the tail merge of an append, the leaf merge of a
 * rebuilt run, fallocate's run growth (< mask before +1); defrag's
 * min3() cut; fsck's dirent-block merge. So the clamp below is never
 * reached -- were it reached, the blocks past it would be allocated and
 * named by nothing, a leak the scrub reclaims, never a shared block. It
 * is not silent in the kernel. A new growing call needs the
 * same check.
 */
static inline __le32 cetrafs_extent_pack_len(u32 len, int uninit)
{
#ifdef __KERNEL__
    WARN_ONCE(len > CETRAFS_EXT_LEN_MASK, "cetrafs: an extent of %u blocks, past the format's %u -- clamped\n", len,
              CETRAFS_EXT_LEN_MASK);
#endif
    if (len > CETRAFS_EXT_LEN_MASK) len = CETRAFS_EXT_LEN_MASK;
    return cetrafs_cpu_to_le32(len | (uninit ? CETRAFS_EXT_UNINIT : 0));
}

static inline u64 cetrafs_extent_phys_from_hilo(__le16 hi, __le32 lo)
{ return ((u64) cetrafs_le16(hi) << 32) | (u64) cetrafs_le32(lo); }

static inline void cetrafs_extent_phys_to_hilo(u64 phys, __le16 *hi, __le32 *lo)
{
    if (hi) *hi = cetrafs_cpu_to_le16((u16)(phys >> 32));
    if (lo) *lo = cetrafs_cpu_to_le32((u32)(phys & 0xFFFFFFFFu));
}

/*
 * Field accessors for extent and index entries. Everything outside this
 * header reads and writes an entry through these, never through its
 * ee_* / ei_* fields (tests/image/source_invariants.sh), so that the
 * layout of an entry -- how wide a logical block is, where its high bits
 * live -- is decided here and nowhere else.
 */
/* First logical block: 48 bits (v0x000A). */
static inline u64 cetrafs_ee_lblk(const cetrafs_extent_t *e)
{ return (u64) cetrafs_le32(e->ee_block) | ((u64) cetrafs_le16(e->ee_block_hi) << 32); }

static inline void cetrafs_ee_set_lblk(cetrafs_extent_t *e, u64 lblk)
{
    e->ee_block = cetrafs_cpu_to_le32((u32) (lblk & 0xFFFFFFFFu));
    e->ee_block_hi = cetrafs_cpu_to_le16((u16) (lblk >> 32));
}

/* sort()/qsort() comparator over cetrafs_extent_t: by first logical block. */
static inline int cetrafs_ee_lblk_cmp(const void *a, const void *b)
{
    u64 x = cetrafs_ee_lblk((const cetrafs_extent_t *) a), y = cetrafs_ee_lblk((const cetrafs_extent_t *) b);

    return x < y ? -1 : x > y;
}

/* Length in blocks, without the uninit flag. */
static inline u32 cetrafs_ee_len(const cetrafs_extent_t *e)
{ return cetrafs_extent_len(e->ee_len); }

static inline int cetrafs_ee_uninit(const cetrafs_extent_t *e)
{ return cetrafs_extent_is_uninit(e->ee_len); }

static inline void cetrafs_ee_set_len(cetrafs_extent_t *e, u32 len, int uninit)
{ e->ee_len = cetrafs_extent_pack_len(len, uninit); }

/* Physical start (an LBA). */
static inline u64 cetrafs_ee_pblk(const cetrafs_extent_t *e)
{ return cetrafs_extent_phys_from_hilo(e->ee_start_hi, e->ee_start_lo); }

static inline void cetrafs_ee_set_pblk(cetrafs_extent_t *e, u64 pblk)
{
    e->ee_start_hi = cetrafs_cpu_to_le16((u16) (pblk >> 32));
    e->ee_start_lo = cetrafs_cpu_to_le32((u32) (pblk & 0xFFFFFFFFu));
}

/* A whole entry, reserved bits zeroed. */
static inline void cetrafs_ee_init(cetrafs_extent_t *e, u64 lblk, u32 len, int uninit, u64 pblk)
{
    cetrafs_ee_set_lblk(e, lblk);
    /* ee_block_hi: written by cetrafs_ee_set_lblk() */
    cetrafs_ee_set_len(e, len, uninit);
    cetrafs_ee_set_pblk(e, pblk);
}

/* The child's logical range [lo, end); end 0 means "unknown, read it". */
static inline u64 cetrafs_ei_lo(const cetrafs_extent_idx_t *i)
{ return (u64) cetrafs_le32(i->ei_block) | ((u64) cetrafs_le16(i->ei_block_hi) << 32); }

/* The end as lo + span (v0x000A): 0, unknown, when the span is. */
static inline u64 cetrafs_ei_end(const cetrafs_extent_idx_t *i)
{ return cetrafs_le32(i->ei_span) ? cetrafs_ei_lo(i) + cetrafs_le32(i->ei_span) : 0; }

/* Both ends at once: a span is relative to lo, so they are never set
 * apart. An end not past lo, or a span past 32 bits, is written unknown
 * -- a conservative bound may always say "read it". */
static inline void cetrafs_ei_set_range(cetrafs_extent_idx_t *i, u64 lo, u64 end)
{
    i->ei_block = cetrafs_cpu_to_le32((u32) (lo & 0xFFFFFFFFu));
    i->ei_block_hi = cetrafs_cpu_to_le16((u16) (lo >> 32));
    i->ei_span = cetrafs_cpu_to_le32(end > lo && end - lo <= 0xFFFFFFFFu ? (u32) (end - lo) : 0);
}

/* The child block's LBA. */
static inline u64 cetrafs_ei_child(const cetrafs_extent_idx_t *i)
{ return cetrafs_extent_phys_from_hilo(i->ei_leaf_hi, i->ei_leaf_lo); }

static inline void cetrafs_ei_set_child(cetrafs_extent_idx_t *i, u64 lba)
{
    i->ei_leaf_hi = cetrafs_cpu_to_le16((u16) (lba >> 32));
    i->ei_leaf_lo = cetrafs_cpu_to_le32((u32) (lba & 0xFFFFFFFFu));
}

/* A whole entry, reserved bits zeroed. */
static inline void cetrafs_ei_init(cetrafs_extent_idx_t *i, u64 lo, u64 end, u64 child)
{
    cetrafs_ei_set_range(i, lo, end);
    cetrafs_ei_set_child(i, child);
}

/*
 * Sizes the format depends on, asserted at compile time for the kernel
 * and every tool. A whole-block structure is read and
 * written as exactly one block; the tree and xattr arrays must end
 * before the block tail their readers index up to.
 */
#define CETRAFS_ASSERT_SIZE(name, cond) typedef char cetrafs_size_##name[(cond) ? 1 : -1]
CETRAFS_ASSERT_SIZE(zone_group_is_a_block, sizeof(cetrafs_zone_group_t) == CETRAFS_BLOCK_SIZE);
CETRAFS_ASSERT_SIZE(block_group_is_a_block, sizeof(cetrafs_block_group_t) == CETRAFS_BLOCK_SIZE);
CETRAFS_ASSERT_SIZE(bg_header_is_a_block, sizeof(cetrafs_bg_header_t) == CETRAFS_BLOCK_SIZE);
CETRAFS_ASSERT_SIZE(seg_hdr_is_a_block, sizeof(cetrafs_seg_hdr_t) == CETRAFS_BLOCK_SIZE);
CETRAFS_ASSERT_SIZE(journal_header_is_a_block, sizeof(cetrafs_journal_header_t) == CETRAFS_BLOCK_SIZE);
CETRAFS_ASSERT_SIZE(node_journal_hdr_is_a_block, sizeof(cetrafs_node_journal_hdr_t) == CETRAFS_BLOCK_SIZE);
CETRAFS_ASSERT_SIZE(extent_is_16, sizeof(cetrafs_extent_t) == 16);
CETRAFS_ASSERT_SIZE(extent_idx_is_16, sizeof(cetrafs_extent_idx_t) == 16);
CETRAFS_ASSERT_SIZE(leaf_fits_before_tail, sizeof(cetrafs_extent_hdr_t) + CETRAFS_EXT_BLOCK_MAX_LEAVES *
                                                                              sizeof(cetrafs_extent_t) <=
                                               CETRAFS_BLK_TAIL_OFF);
CETRAFS_ASSERT_SIZE(index_fits_before_tail, sizeof(cetrafs_extent_hdr_t) + CETRAFS_EXT_BLOCK_MAX_IDX *
                                                                               sizeof(cetrafs_extent_idx_t) <=
                                                CETRAFS_BLK_TAIL_OFF);
CETRAFS_ASSERT_SIZE(xattrs_fit_before_tail, (CETRAFS_BLOCK_SIZE / sizeof(cetrafs_xattr_entry_t)) *
                                                    sizeof(cetrafs_xattr_entry_t) <=
                                                CETRAFS_BLK_TAIL_OFF);
CETRAFS_ASSERT_SIZE(dirents_fit_before_tail, CETRAFS_DIRENTS_PER_BLOCK * sizeof(cetrafs_dirent_t) <=
                                                 CETRAFS_DIRENT_TAIL_OFF);

#endif /* CETRAFS_LAYOUT_H */
