// SPDX-License-Identifier: GPL-2.0-or-later
#define pr_fmt(fmt) "cetrafs: " fmt

#include <linux/blkdev.h>
#include <linux/buffer_head.h>
#include <linux/delay.h>
#include <linux/falloc.h>
#include <linux/fiemap.h>
#include <linux/bsearch.h>
#include <linux/sort.h>
#include <linux/fs.h>
#include <linux/highmem.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/minmax.h>
#include <linux/mpage.h>
#include <linux/writeback.h>
#include <linux/pagemap.h>
/* struct folio_batch moved out of pagevec.h (7.1); build against either,
 * as ioutil.c does. A version test, not __has_include(): sparse cannot
 * parse that, falls through to pagevec.h, and endian-check stops. */
#include <linux/version.h>
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 1, 0)
#include <linux/folio_batch.h>
#else
#include <linux/pagevec.h>
#endif
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/uio.h>

#include "kmod.h"

/*
 * Internal signal from cetrafs_leaf_array_convert(): "the leaf is full,
 * I shrunk the extent in place, you append the block through the tree".
 *
 * Deliberately NOT an errno. It was -EAGAIN, and the depth-2 site --
 * which is every large VM image -- did not handle it, so it escaped
 * through cetrafs_get_block() into block_write_begin(), where io_uring
 * reads -EAGAIN as "retry" and spun forever: a worker stuck in D state
 * and a migration that never finished.
 *
 * A positive value cannot be mistaken for an error by any caller, and
 * the wrapper below refuses to return it at all -- so a site I forget
 * to handle fails loudly here instead of silently becoming a VFS
 * return code. Every later convert path inherits that for free.
 */
#define CETRAFS_CONVERT_APPEND 1
/* The convert would have to append through the tree, and the caller has
 * not reserved the blocks for that yet (cetrafs_tree_resv_fill()): nothing
 * was modified. Internal, like CETRAFS_CONVERT_APPEND. */
#define CETRAFS_CONVERT_NEED_ROOM 2

/* Debug-only timing: the per-new-block allocation path below is
 * node-exclusive by design (zonegroup.c's cetrafs_alloc_pick_bg() and
 * alloc.c's cetrafs_alloc_data_block()), so nothing else instruments
 * this half of a write's cost -- added after real two-node testing
 * reported a 1 MiB write as "still too slow" even once the ZG-ownership
 * scan and the global-inode-bitmap sync bugs were fixed. */
#define CETRAFS_SLOW_ALLOC_US 20000 /* 20ms */

static int cetrafs_get_block(struct inode *inode, sector_t iblock, struct buffer_head *bh_result, int create);
static int cetrafs_get_block_read(struct inode *inode, sector_t iblock, struct buffer_head *bh_result, int create);

/*
 * What __cetrafs_get_block() does with a block it is asked to WRITE.
 *
 * PLAIN is every page-cache path: a preallocated block is converted and
 * a hole allocated as written data on the spot, because the folio that
 * will be written there is already in hand and nothing can read the
 * block before it.
 *
 * DIO is an O_DIRECT write. Its data reaches the device only when the
 * bio completes, so a block it maps must not read as data before then:
 * a preallocated block is mapped AS IS, and a hole -- inside i_size or
 * past it -- is allocated PREALLOCATED. Either way a reader, a peer, or a crash sees
 * zeros until CONVERT -- run from the DIO's completion, after the data
 * has landed -- marks the range written. That is what lets such a write
 * stay direct instead of falling back to a buffered write plus a
 * synchronous flush under inode_lock, which serialised every write into
 * a sparse or preallocated file to one at a time (tests/kernel/
 * dio_no_fallback.sh).
 *
 * CONVERT never allocates: by the time it runs, the write it completes
 * mapped every block of its range, and truncate and punch wait for it
 * (inode_dio_wait()) before freeing any of them.
 */
/*
 * BUF is a BUFFERED write into a regular file (write_begin, page_mkwrite,
 * and the partial-block zeroing that goes through them), and it is DIO's
 * rule for the same reason. The data sits in this file's page cache; the
 * extent edit sits in a block-device buffer (a leaf) or the record's
 * shadow -- two address spaces, two writeback queues, no order between
 * them. Mapped as written data, a block could have its extent durable
 * first, and a crash in between left a file reading its previous owner's
 * bytes (audit R12). So BUF maps a preallocated block as it is and
 * allocates a hole PREALLOCATED, exactly as DIO does, and adds the block
 * to the inode's pending set (cetrafs_pending_add()); every lookup on
 * this node maps a pending block as data, so the writer reads what it
 * wrote. CONVERT_PENDING marks the set written at the durability
 * boundaries -- fsync, close, sync -- after its data is on the device
 * (cetrafs_convert_pending_locked()); unlike CONVERT it accepts a hole,
 * which a racing punch cannot leave behind but costs nothing to allow.
 */
enum cetrafs_gb_mode {
    CETRAFS_GB_PLAIN = 0,
    CETRAFS_GB_DIO,
    CETRAFS_GB_CONVERT,
    CETRAFS_GB_BUF,
    CETRAFS_GB_CONVERT_PENDING,
    /*
     * OVERWRITE is an O_DIRECT write under the SHARED inode_lock
     * (cetrafs_dio_overwrite_write()). It maps a WRITTEN block and
     * nothing else: it converts nothing and allocates nothing, because
     * no exclusive lock is held to allocate under. A block that is not
     * written is a hole to the reader (create == 0: unmapped, so the
     * caller falls back) and a contradiction to the writer (create == 1:
     * -EIO, never an allocation).
     */
    CETRAFS_GB_OVERWRITE,
    /*
     * CONVERT_PLAN is the first pass of a batched O_DIRECT completion
     * (cetrafs_dio_cv_batch()): the same lookup a CONVERT makes, and the
     * same widening decision, whose zeroing it queues into the batch's
     * plan instead of waiting for it. It converts nothing and changes
     * nothing: the CONVERT pass that follows, under the same hold of
     * invalidate_lock, does the conversion.
     */
    CETRAFS_GB_CONVERT_PLAN,
};

/*
 * A batched completion's zeroing plan (cetrafs_dio_cv_batch()). Its first
 * pass ('planning') queues the zeroing of every unit the widening decides
 * to take into one batch and records the unit; the batch is waited for
 * once; the CONVERT pass then finds its unit here and skips the zeroing
 * it would have waited for alone. A unit is recorded with the write's own
 * range inside it, and the CONVERT pass must ask for exactly that unit
 * and range: anything else zeroes for itself, as without a plan. A plan
 * whose zeroing failed is emptied (n = 0) before the CONVERT pass.
 * Under invalidate_lock held exclusively, from the first pass to the
 * last conversion: nothing can map a block of a planned unit in between.
 */
#define CETRAFS_CV_PLAN_UNITS 64

struct cetrafs_cv_plan {
    bool planning;
    struct cetrafs_zero_batch zb;
    u32 n;
    struct {
        u64 ws, lws, iblock;
        u32 unit, want;
    } u[CETRAFS_CV_PLAN_UNITS];
};

atomic64_t cetrafs_cv_batches = ATOMIC64_INIT(0);
atomic64_t cetrafs_cv_batched = ATOMIC64_INIT(0);
atomic64_t cetrafs_cv_planned = ATOMIC64_INIT(0);

/* TEST ONLY, and the negative control of the above: a buffered write
 * marks its blocks written at once, as it used to
 * (tests/crash/buffered_extent_order.sh). */
static bool cetrafs_buf_convert_early;
cetrafs_test_param(buf_convert_early, cetrafs_buf_convert_early, bool, 0644);
MODULE_PARM_DESC(buf_convert_early, "TEST ONLY: buffered writes mark their extents written at write time");

/* TEST ONLY, and the negative control of the durability-boundary
 * conversion of buffered and mapped stores (tests/kernel/mmap_prealloc_content.sh):
 * the blocks are flushed and dropped from the pending set, but their
 * extents are never marked written, so they read back as zeros. */
static bool cetrafs_buf_convert_skip;
cetrafs_test_param(buf_convert_skip, cetrafs_buf_convert_skip, bool, 0644);
MODULE_PARM_DESC(buf_convert_skip, "TEST ONLY: durability boundaries drop buffered and mapped blocks without marking them written");

/* Escape hatch and A/B control: off restores DIO_SKIP_HOLES, i.e. the
 * buffered fallback for every O_DIRECT write that is not an overwrite. */
static bool cetrafs_dio_fill_holes = true;
module_param_named(dio_fill_holes, cetrafs_dio_fill_holes, bool, 0644);
MODULE_PARM_DESC(dio_fill_holes,
                 "O_DIRECT writes into holes and preallocated space stay direct (default on; off = buffered fallback)");

/* Test-only: complete such a write without converting its range. The
 * data is on the device but the blocks still read as zeros -- what
 * dio_no_fallback.sh must catch, proving the conversion is what makes
 * the write visible. */
static bool cetrafs_dio_skip_convert;
cetrafs_test_param(dio_skip_convert, cetrafs_dio_skip_convert, bool, 0644);
MODULE_PARM_DESC(dio_skip_convert, "TEST ONLY: leave an O_DIRECT write's preallocated blocks unconverted");

/* Shared-lock O_DIRECT overwrites (cetrafs_dio_overwrite_write()). Off
 * restores the exclusive path for every O_DIRECT write: the A/B control
 * of the concurrency suite. */
static bool cetrafs_dio_shared_overwrite = true;
cetrafs_test_param(dio_shared_overwrite, cetrafs_dio_shared_overwrite, bool, 0644);
MODULE_PARM_DESC(dio_shared_overwrite,
                 "TEST ONLY: an aligned O_DIRECT overwrite of written blocks runs under the shared inode_lock (0 = exclusive)");

/* TEST ONLY: pause a shared-lock overwrite after its mapping is checked,
 * still inside the shared section -- the window the race suite aims a
 * punch, truncate or defrag into. */
static unsigned int cetrafs_dio_overwrite_gap_ms;
cetrafs_test_param(dio_overwrite_gap_ms, cetrafs_dio_overwrite_gap_ms, uint, 0644);
MODULE_PARM_DESC(dio_overwrite_gap_ms, "TEST ONLY: pause a shared-lock overwrite between its check and its I/O");

/* TEST ONLY, the negative control of the shared section: the overwrite
 * takes no inode_lock at all, so the verdict is taken with nothing
 * holding off a punch, truncate or defrag. */
static bool cetrafs_dio_overwrite_nolock;
cetrafs_test_param(dio_overwrite_nolock, cetrafs_dio_overwrite_nolock, bool, 0644);
MODULE_PARM_DESC(dio_overwrite_nolock, "TEST ONLY: a shared-lock overwrite takes no inode_lock (negative control)");

/* Overwrites that ran in the shared section (procfs dio_overwrites). */
atomic64_t cetrafs_dio_overwrites = ATOMIC64_INIT(0);

/* Test-only: fail an O_DIRECT write right after it allocated a block
 * (cetrafs_dio_get_block()), leaving that block allocated and unwritten. */
static bool cetrafs_dio_fail_after_alloc_once;
cetrafs_test_param(dio_fail_after_alloc_once, cetrafs_dio_fail_after_alloc_once, bool, 0644);
MODULE_PARM_DESC(dio_fail_after_alloc_once, "TEST ONLY: fail the next O_DIRECT write after it allocates a block");

/* TEST ONLY: stall halfway through the copy that drops a fully
 * converted preallocated extent from an extent array. */
static unsigned int cetrafs_leaf_drop_copy_stall_ms;
cetrafs_test_param(leaf_drop_copy_stall_ms, cetrafs_leaf_drop_copy_stall_ms, uint, 0644);
MODULE_PARM_DESC(leaf_drop_copy_stall_ms, "TEST ONLY: stall halfway through an extent-array drop copy");

/* TEST ONLY: stall halfway through a FRONT shrink of an in-place leaf
 * edit -- the logical start and length are new, the physical start is
 * still the old one (the scrub walk's probe, tests/kernel/scrub_walk_torn.sh). */
static unsigned int cetrafs_leaf_front_shrink_stall_ms;
cetrafs_test_param(leaf_front_shrink_stall_ms, cetrafs_leaf_front_shrink_stall_ms, uint, 0644);
MODULE_PARM_DESC(leaf_front_shrink_stall_ms, "TEST ONLY: stall halfway through a front shrink of an extent entry");

atomic64_t cetrafs_dio_fallbacks = ATOMIC64_INIT(0);
atomic64_t cetrafs_dio_converts = ATOMIC64_INIT(0);

/* O_DIRECT writes the DIO code handed back to the buffered path. */
/* O_DIRECT write completions that converted preallocated blocks. */
/* A DIO mapping whose blocks read as zeros until the completion converts
 * them. buffer_new makes the DIO code zero whatever part of a block the
 * write does not cover (the block's old contents become reachable the
 * moment it is converted); defer_completion runs the completion from a
 * workqueue, since converting takes locks and does I/O. b_private is the
 * write's tracker (cetrafs_dio_track_add()): the DIO code copies it into
 * the dio after EVERY get_block call and never clears it, nor resets it
 * before the next call, so once one segment sets it every later segment
 * adds to the same tracker and the completion receives it. */
static int cetrafs_dio_mark_convert(struct inode *inode, struct buffer_head *bh, sector_t iblock)
{
    void *t = cetrafs_dio_track_add(inode, bh->b_private, iblock, (u32) (bh->b_size >> inode->i_blkbits));

    if (!t)
        return -ENOMEM; /* untracked, a unit convert could zero its landed data */
    set_buffer_new(bh);
    set_buffer_defer_completion(bh);
    bh->b_private = t;
    return 0;
}

/* TEST ONLY: a directory's growth publishes its record under the old
 * dirent_seq (the old behaviour; tests/kernel/dir_grow_stamp.sh). */
static bool cetrafs_dir_grow_no_stamp;
cetrafs_test_param(dir_grow_no_stamp, cetrafs_dir_grow_no_stamp, bool, 0644);
MODULE_PARM_DESC(dir_grow_no_stamp, "TEST ONLY: a directory's growth record keeps its old dirent_seq");
/* TEST ONLY: the next directory growth pauses after its record write. */
/* TEST ONLY: grow a directory with one whole-record write, as before
 * audit 2026-11-22 N-46; and pause between the growth's file-sector
 * publish and its stamp (tests/kernel/dir_grow_publish_order.sh). */
static bool cetrafs_dir_grow_whole_write;
cetrafs_test_param(dir_grow_whole_write, cetrafs_dir_grow_whole_write, bool, 0644);
MODULE_PARM_DESC(dir_grow_whole_write, "TEST ONLY: a growing directory publishes both record sectors in one write");
static unsigned int cetrafs_dir_grow_publish_stall_ms;
cetrafs_test_param(dir_grow_publish_stall_ms, cetrafs_dir_grow_publish_stall_ms, uint, 0644);
MODULE_PARM_DESC(dir_grow_publish_stall_ms, "TEST ONLY: pause a directory's growth between its two publishes (ms, once)");
static unsigned int cetrafs_dir_grow_stall_ms;
cetrafs_test_param(dir_grow_stall_ms, cetrafs_dir_grow_stall_ms, uint, 0644);
MODULE_PARM_DESC(dir_grow_stall_ms, "TEST ONLY: the next directory growth pauses after publishing its record");

static int __cetrafs_get_block(struct inode *inode,
                               sector_t iblock,
                               struct buffer_head *bh_result,
                               int create,
                               bool reader,
                               enum cetrafs_gb_mode mode);

static int cetrafs_read_folio(struct file *file, struct folio *folio);
static void cetrafs_readahead(struct readahead_control *rac);
static int cetrafs_write_begin(const struct kiocb *iocb,
                               struct address_space *mapping,
                               loff_t pos,
                               unsigned len,
                               struct folio **foliop,
                               void **fsdata);
static int cetrafs_writepages(struct address_space *mapping, struct writeback_control *wbc);
static int cetrafs_open(struct inode *inode, struct file *file);
static int cetrafs_release(struct inode *inode, struct file *file);
static int cetrafs_fsync(struct file *file, loff_t start, loff_t end, int datasync);
static long cetrafs_fallocate(struct file *file, int mode, loff_t offset, loff_t len);
static long cetrafs_ioctl(struct file *file, unsigned int cmd, unsigned long arg);
static int cetrafs_file_mmap(struct file *file, struct vm_area_struct *vma);

/*
 * .open/.release (lock.c) enforce the cross-node exclusive open lock
 * -- every other op here predates that and is
 * unaffected: this lock only ever gates open()/close(), not read/write
 * once a file descriptor already exists.
 */
static loff_t cetrafs_llseek(struct file *file, loff_t offset, int whence);

/*
 * A shared writable mapping is the one write path that never calls
 * .write_begin, so with generic_file_mmap's vm_ops it reached
 * cetrafs_get_block() for the first time in WRITEBACK: unlocked, in
 * kswapd or a flusher thread, long after the store. Two consequences,
 * both measured:
 *
 *  - a store over a hole allocated at writeback, so -ENOSPC arrived
 *    where nobody is left to tell. POSIX says a mapping whose backing
 *    store cannot be allocated raises SIGBUS at the store; cetrafs
 *    dropped the data and reported nothing to the storing process.
 *
 *  - the allocation mutated the extent tree with no inode_lock, while
 *    write(2)/fallocate/truncate mutate it holding one.
 *
 * Allocating here, at fault time, answers both: block_page_mkwrite()
 * calls get_block with create=1 while the folio is locked, so the
 * writeback that follows finds every buffer mapped, and an -ENOSPC
 * becomes the SIGBUS the caller can see.
 *
 * invalidate_lock is the other half, and this takes it EXCLUSIVELY --
 * see the note at the lock itself. punch/truncate/fallocate hold it
 * exclusively too, while they drop the page cache and free blocks.
 * Without it a fault lands between those two steps, re-instantiates the
 * folio over extents that are about to disappear, and its buffers keep
 * pointing at blocks the allocator has since handed to another file --
 * writeback then overwrites that file. Measured on a full volume:
 * 1048320 of 1048576 bytes of an unrelated file replaced.
 */
static vm_fault_t cetrafs_page_mkwrite(struct vm_fault *vmf)
{
    struct vm_area_struct *vma = vmf->vma;
    struct inode *inode = file_inode(vma->vm_file);
    int ret;

    if (cetrafs_sb_is_fenced(inode->i_sb))
        return VM_FAULT_SIGBUS; /* self-fenced: no new dirty data */

    sb_start_pagefault(inode->i_sb);
    file_update_time(vma->vm_file);

    /*
     * EXCLUSIVE, not shared, and the difference is data.
     *
     * This call ALLOCATES: get_block reads the record, appends an
     * extent and stages the result. Every other mutator of that tree
     * runs under inode_lock, which a fault cannot take -- so shared
     * here let an mmap store and a write(2) to the same file append
     * from the same starting record and one overwrite the other.
     * Measured over 512 blocks of a sparse file written both ways at
     * once: 56 blocks of write(2) data lost and 74 blocks leaked.
     *
     * Exclusive here plus the same lock around write_begin and the
     * punch/truncate/fallocate paths makes invalidate_lock the one
     * thing serialising extent-tree mutation, which is what the fault
     * path needed and inode_lock could never give it.
     *
     * Killable: the holder may be a punch or truncate doing device I/O
     * for seconds, and a store that cannot be killed behind it pins the
     * process in D state (audit L21). A fatal signal fails the fault
     * with SIGBUS -- the task is dying, and a kernel-mode access (a
     * copy_from_user into this mapping) gets -EFAULT instead of a fault
     * retried forever.
     */
    if (down_write_killable(&inode->i_mapping->invalidate_lock)) {
        sb_end_pagefault(inode->i_sb);
        return VM_FAULT_SIGBUS;
    }
    /* Not while this node has handed the file to a peer: a store
     * through an old mapping is a write like any other
     * (cetrafs_lock_write_gate()). */
    ret = cetrafs_lock_write_gate(inode);
    if (!ret)
        ret = block_page_mkwrite(vma, vmf, cetrafs_get_block);
    filemap_invalidate_unlock(inode->i_mapping);

    sb_end_pagefault(inode->i_sb);
    return vmf_fs_error(ret); /* 0 -> VM_FAULT_LOCKED, -ENOSPC -> SIGBUS */
}

/*
 * Read faults on a stopped mount fail (SIGBUS), cached pages included:
 * once a peer has reclaimed this node's files it may be writing them.
 * map_pages maps cached pages without calling .fault, so it maps
 * nothing and leaves the fault to .fault. Pages ALREADY mapped stay
 * readable until unmapped -- the one read a stop does not reach
 * (docs/internal/ERRORS.md).
 */
static vm_fault_t cetrafs_filemap_fault(struct vm_fault *vmf)
{
    if (cetrafs_sb_is_fenced(file_inode(vmf->vma->vm_file)->i_sb))
        return VM_FAULT_SIGBUS;
    return filemap_fault(vmf);
}

static vm_fault_t cetrafs_filemap_map_pages(struct vm_fault *vmf, pgoff_t start_pgoff, pgoff_t end_pgoff)
{
    if (cetrafs_sb_is_fenced(file_inode(vmf->vma->vm_file)->i_sb))
        return 0;
    return filemap_map_pages(vmf, start_pgoff, end_pgoff);
}

static const struct vm_operations_struct cetrafs_file_vm_ops = {
    .fault = cetrafs_filemap_fault,
    .map_pages = cetrafs_filemap_map_pages,
    .page_mkwrite = cetrafs_page_mkwrite,
};

/* generic_file_mmap() still does the useful part (the readahead checks
 * and file_accessed); only the vm_ops need replacing. Kept on .mmap
 * rather than the newer .mmap_prepare so the module still builds
 * against the kernels this ships to. */
static int cetrafs_file_mmap(struct file *file, struct vm_area_struct *vma)
{
    int ret = generic_file_mmap(file, vma);

    if (!ret)
        vma->vm_ops = &cetrafs_file_vm_ops;
    return ret;
}

/*
 * ->flush: the only file operation whose return value close(2) passes
 * on. ->release runs after it, and its return is discarded.
 *
 * The last writer's close publishes size and extents and releases the
 * lock in ->release, after flushing the data. A data write that failed
 * there was logged and nothing else: the close returned 0 over extents
 * naming blocks that never got the data and read back whatever they held
 * before -- possibly another file's. It cannot be retried (a failed
 * writeback leaves the pages clean), so the behaviour chosen is ext4's
 * default: publish anyway, and REPORT. Flushing here makes the error
 * reach close(2); file_write_and_wait() reports through this fd's
 * errseq, so a write error from background writeback since the open (or
 * the last fsync) is reported too, not only one from this flush.
 *
 * Nothing dirty -- every read-only fd, and O_DIRECT writers like qemu
 * with cache=none -- costs a check of the mapping and nothing else.
 * tests/kernel/close_data_error.sh.
 */
static int cetrafs_file_flush(struct file *file, fl_owner_t id)
{
    (void) id;
    int ret, ret2;

    if (!(file->f_mode & FMODE_WRITE))
        return 0;
    ret = file_write_and_wait(file);
    /* And the blocks those writes went to, so close(2) hears it if they
     * cannot be marked written (enum cetrafs_gb_mode, BUF). */
    ret2 = cetrafs_convert_pending(file_inode(file));
    return ret ? ret : ret2;
}

/*
 * An O_DIRECT write that does not cover whole blocks.
 *
 * Into a preallocated block, or a hole, the DIO code zeroes the part of
 * the block the write does not cover (cetrafs_dio_mark_convert() sets
 * buffer_new), and the block stays preallocated until the completion
 * converts it -- so a second such write to the same block, submitted
 * before the first completes, maps it as new too, and each one's zeros
 * land over the other's data. inode_lock serialises SUBMISSION only: an
 * async write (io_uring, Linux AIO; qemu's aio=native) drops it with the
 * bio in flight. Two 512-byte writes to the halves of one fresh block
 * lost one half (tests/kernel/dio_unaligned_race.sh).
 *
 * ext4 and XFS answer this the same way: an unaligned direct write
 * drains direct I/O before it starts and completes before inode_lock
 * goes, so no two of them -- nor one and any other direct write -- are
 * ever in flight against the same block. That serialises unaligned
 * direct writes on this inode; block-aligned ones, everything a 4 KiB
 * guest issues, are untouched.
 */
static bool cetrafs_dio_unaligned(const struct inode *inode, const struct kiocb *iocb, const struct iov_iter *from)
{
    return (iocb->ki_flags & IOCB_DIRECT) && ((iocb->ki_pos | iov_iter_count(from)) & (i_blocksize(inode) - 1));
}

/*
 * Zero what lies past the old EOF in its folio, before the size grows
 * over it.
 *
 * A store through a shared mapping may land anywhere in the folio that
 * holds EOF, past EOF included; the kernel keeps it, and writeback
 * zeroes it only while it still lies past i_size. Grow the size first
 * and it becomes file contents: ftruncate, fallocate, or a write that
 * starts past EOF published bytes nobody ever wrote to the file -- and
 * on a shared LUN wrote them to the device for every node
 * (tests/kernel/mmap_eof_extend.sh; ext4 returns zeros).
 * pagecache_isize_extended() does nothing for a block the size of a
 * page, so it is no help here.
 *
 * Caller holds invalidate_lock EXCLUSIVELY, and moves the size before
 * dropping it. The folio's mappings are zapped first, so a later store
 * faults, and the fault's page_mkwrite waits on that lock -- by when the
 * size has moved and the store is a write inside the file. A store that
 * finished before this call is erased; one that races it is ordered
 * after the extension, which a concurrent caller cannot tell apart.
 *
 * Only a non-zero tail is dirtied: those bytes came from a store that
 * went through page_mkwrite, or from the device, so the block behind
 * them is allocated and writeback has nothing to allocate.
 */
static void cetrafs_zero_post_eof(struct inode *inode, loff_t old_size, loff_t new_size)
{
    struct address_space *mapping = inode->i_mapping;
    struct folio *folio;
    size_t from, to;

    lockdep_assert_held_write(&mapping->invalidate_lock);
    if (new_size <= old_size || !(old_size & (PAGE_SIZE - 1)))
        return;
    if (cetrafs_sb_is_fenced(inode->i_sb))
        return; /* stopped: nothing new reaches the device */

    folio = filemap_lock_folio(mapping, old_size >> PAGE_SHIFT);
    if (!IS_ERR(folio)) {
        folio_unlock(folio);
    } else {
        /* Not cached. Writeback zeroes a tail on its way out, but the
         * DEVICE can still hold one: truncate publishes the smaller size
         * before it zeroes, and a crash between leaves the file's old
         * bytes there (audit 2026-11-06 L22). Read it and zero it like a
         * cached one; a hole or unwritten block reads as zeros and is
         * left alone. A read that fails leaves it, as before. */
        folio = read_mapping_folio(mapping, old_size >> PAGE_SHIFT, NULL);
        if (IS_ERR(folio))
            return;
    }
    if (folio_mapped(folio))
        unmap_mapping_range(mapping, folio_pos(folio), folio_size(folio), 0);
    folio_lock(folio);
    if (folio->mapping == mapping) {
        from = offset_in_folio(folio, old_size);
        to = folio_size(folio);
        if (new_size - folio_pos(folio) < (loff_t) to)
            to = (size_t) (new_size - folio_pos(folio));
        if (from < to) {
            void *kaddr = kmap_local_folio(folio, from);
            bool dirty = memchr_inv(kaddr, 0, to - from) != NULL;

            kunmap_local(kaddr);
            if (dirty) {
                folio_zero_segment(folio, from, to);
                folio_mark_dirty(folio);
            }
        }
    }
    folio_unlock(folio);
    folio_put(folio);
}

/*
 * The volume's capacity, which sb->s_maxbytes no longer carries (fs.c's
 * fill_super()): refused or shortened exactly as generic_write_checks()
 * does at s_maxbytes, after catching up with a peer's grow. Returns the
 * count to write or an error.
 */
static ssize_t cetrafs_write_capacity(struct kiocb *iocb, struct iov_iter *from)
{
    struct super_block *sb = file_inode(iocb->ki_filp)->i_sb;
    loff_t pos = iocb->ki_pos, cap;
    size_t count = iov_iter_count(from);
    int r;

    if (pos + (loff_t) count <= cetrafs_sb_max_file_size(sb))
        return count;
    r = cetrafs_sb_capacity_for(sb, pos + count, &cap);
    if (r)
        return r;
    if (pos >= cap)
        return -EFBIG;
    if (pos + (loff_t) count > cap)
        iov_iter_truncate(from, cap - pos);
    return iov_iter_count(from);
}

/* TEST ONLY: the shared path ignores S_NOSEC and asks every write, as
 * before -- the control of tests/kernel/dio_overwrite_nosec.sh. */
static bool cetrafs_dio_privs_nosec_off;
cetrafs_test_param(dio_privs_nosec_off, cetrafs_dio_privs_nosec_off, bool, 0644);
MODULE_PARM_DESC(dio_privs_nosec_off, "TEST ONLY: the shared O_DIRECT path asks for a capability on every write");
atomic64_t cetrafs_dio_privs_xattr_reads = ATOMIC64_INIT(0);
/*
 * Would this write strip a privilege? file_remove_privs() is a notify_change()
 * into cetrafs_setattr(), which needs the exclusive lock, so such a write takes
 * the exclusive path. The test is the VFS's own (dentry_needs_remove_privs()):
 * a setuid or setgid bit, or a security.capability xattr (the capability LSM's
 * need_killpriv). An xattr error other than "absent" counts as "may strip".
 */
static bool cetrafs_dio_may_strip_privs(struct file *file)
{
    struct inode *inode = file_inode(file);
    struct super_block *sb = inode->i_sb;
    bool nosec_ok = !READ_ONCE(cetrafs_dio_privs_nosec_off);
    cetrafs_inode_t *raw;
    bool no_xattr;
    int r;

    /* The VFS's own answer, as file_remove_privs() takes it: set after a
     * write found nothing to strip (SB_NOSEC, from get_tree_bdev()),
     * cleared by a local chmod +s or security.* setxattr and by the
     * adoption of a peer's identity (cetrafs_inode_adopt_identity()).
     * Without it every write paid the forced-fresh capability lookup
     * below -- two device reads -- on the path that exists to be fast. */
    if (nosec_ok && IS_NOSEC(inode))
        return false;
    if (inode->i_mode & (S_ISUID | S_ISGID))
        return true;
    /* The xattr block is in the record, and the record is read as the
     * mapping reads it (the same trust gate as __cetrafs_get_block()). A
     * file with no xattr block has no capability to strip, and this costs
     * one record read -- not the xattr read below, which forces a fresh
     * record and the xattr block on every call. A record that is not this
     * file's, or cannot be read, takes the exclusive path, which asks again. */
    raw = kmalloc(sizeof(*raw), GFP_NOFS);
    if (!raw)
        return true;
    if (!cetrafs_lock_held_for_write_locally(inode))
        cetrafs_invalidate_raw_inode(sb, inode->i_ino);
    r = cetrafs_read_raw_inode_overlaid(sb, inode, raw);
    if (r || cetrafs_le64(raw->generation) != cetrafs_inode_get_generation(inode)) {
        kfree(raw);
        return true;
    }
    no_xattr = !cetrafs_le64(raw->xattr_block);
    kfree(raw);
    if (!no_xattr) {
        atomic64_inc(&cetrafs_dio_privs_xattr_reads);
        r = cetrafs_xattr_caps_size(inode);
        if (r > 0 || (r < 0 && r != -ENODATA && r != -EOPNOTSUPP))
            return true;
    }
    /* Nothing to strip: say so as the VFS does (inode_has_no_xattr(),
     * which checks setuid/setgid and SB_NOSEC itself). i_flags is
     * otherwise written under i_rwsem held exclusively; here it is held
     * shared, and every writer that can run beside us sets this same bit. */
    if (nosec_ok)
        inode_has_no_xattr(inode);
    return false;
}

/*
 * Is every block of [pos, pos + count) written? 1 yes, 0 no (a hole, a
 * preallocated block, or a pending one: take the exclusive path), < 0 an
 * error. Caller holds inode_lock shared. Walks by the run each lookup
 * reports, and never steps by less than one block: a run of zero would be
 * a loop that never ends (CLAUDE.md rule 14).
 */
static int cetrafs_dio_overwrite_probe(struct inode *inode, loff_t pos, size_t count, bool nowait)
{
    unsigned int bits = inode->i_blkbits;
    sector_t b = (sector_t) (pos >> bits);
    sector_t end = (sector_t) ((pos + (loff_t) count) >> bits);

    while (b < end) {
        struct buffer_head bh = { 0 };
        u64 step;
        int ret;

        bh.b_size = (size_t) ((end - b) << bits);
        if (nowait) {
            if (!down_read_trylock(&inode->i_mapping->invalidate_lock))
                return -EAGAIN;
        } else if (down_read_killable(&inode->i_mapping->invalidate_lock)) {
            return -EINTR;
        }
        ret = __cetrafs_get_block(inode, b, &bh, 0, false, CETRAFS_GB_OVERWRITE);
        up_read(&inode->i_mapping->invalidate_lock);
        if (ret)
            return ret;
        if (!buffer_mapped(&bh))
            return 0;
        step = bh.b_size >> bits;
        if (!step)
            return 0;
        b += min_t(u64, step, end - b);
        cond_resched();
    }
    return 1;
}

/* TEST ONLY: regular files do not advertise FMODE_NOWAIT, as before -- the
 * control of tests/kernel/dio_nowait.sh. Read at open. */
static bool cetrafs_nowait_off;
cetrafs_test_param(nowait_off, cetrafs_nowait_off, bool, 0644);
MODULE_PARM_DESC(nowait_off, "TEST ONLY: files opened from now on do not advertise non-blocking I/O");
/* Read by procfs info: non-blocking writes served inline, and those
 * answered -EAGAIN for a worker to redo. */
atomic64_t cetrafs_dio_nowait_writes = ATOMIC64_INIT(0);
atomic64_t cetrafs_nowait_punts = ATOMIC64_INIT(0);

/* TEST ONLY: non-blocking I/O does not ask whether the mapping is in
 * memory, as before -- the control of tests/kernel/dio_nowait.sh. */
static bool cetrafs_nowait_map_unchecked;
cetrafs_test_param(nowait_map_unchecked, cetrafs_nowait_map_unchecked, bool, 0644);
MODULE_PARM_DESC(nowait_map_unchecked, "TEST ONLY: non-blocking direct I/O maps through the device on a cache miss");

static int cetrafs_tree_lookup_hole(struct inode *inode, const cetrafs_inode_t *raw, u64 iblock, u64 *out_lba,
                                    u32 *out_run, bool *out_uninit, bool *found, bool reader, u64 *out_hole_end,
                                    bool hole_cache);

/*
 * May a non-blocking direct read or write of [pos, pos + count) be mapped
 * without the device? The mapping it then makes (the overwrite's probe,
 * the DIO's get_block) reads the record and the extent tree through the
 * cache, and on a miss from the device -- on io_uring's submitting
 * thread, qemu's I/O thread, where a worker used to wait instead. The
 * first read after an open even builds the whole read map, every leaf
 * of a fragmented image. So only from memory: this node holds the file's
 * lock in the default mode and its cache is warm
 * (cetrafs_lock_writer_cache_warm()), the record's block is cached, and
 * every block of the range is answered by the inline extents or the
 * in-memory map (cetrafs_inode_ext_cache_lookup_hole()) -- written, for a
 * write; anything known, for a read, a hole included. Anything else:
 * false, and the caller answers -EAGAIN for a worker to do it as before.
 * Called with inode_lock held (shared). Advisory: a miss between this and
 * the mapping blocks once, it never changes an answer.
 */
static bool cetrafs_dio_nowait_mapped(struct inode *inode, loff_t pos, size_t count, bool write)
{
    struct super_block *sb = inode->i_sb;
    unsigned int bits = inode->i_blkbits;
    loff_t isize = i_size_read(inode);
    cetrafs_inode_t *raw;
    sector_t b, end;
    bool ok = false;

    if (READ_ONCE(cetrafs_nowait_map_unchecked))
        return true;
    if (!write && pos + (loff_t) count > isize)
        count = pos < isize ? (size_t) (isize - pos) : 0;
    b = (sector_t) (pos >> bits);
    end = (sector_t) ((pos + (loff_t) count + (1 << bits) - 1) >> bits);
    if (!cetrafs_lock_writer_cache_warm(inode) || !cetrafs_raw_inode_cached(sb, inode->i_ino))
        return false;
    raw = kmalloc(sizeof(*raw), GFP_NOWAIT);
    if (!raw)
        return false;
    if (cetrafs_read_raw_inode_overlaid(sb, inode, raw) ||
        cetrafs_le64(raw->generation) != cetrafs_inode_get_generation(inode) ||
        cetrafs_le16(raw->eh.eh_magic) != CETRAFS_EXT_MAGIC || cetrafs_le16(raw->eh.eh_depth) > CETRAFS_EXT_MAX_DEPTH ||
        cetrafs_le16(raw->eh.eh_entries) > ARRAY_SIZE(raw->et.leaf))
        goto out;
    while (b < end) {
        u64 lba = 0, hole_end = 0;
        u32 run = 0;
        bool uninit = false, found = false;

        if (!cetrafs_le16(raw->eh.eh_depth)) {
            /* The inline extents: the record itself, already in hand. */
            if (cetrafs_tree_lookup_hole(inode, raw, b, &lba, &run, &uninit, &found, true, &hole_end, false))
                goto out;
        } else {
            found = cetrafs_inode_ext_cache_lookup_hole(inode, raw, b, &lba, &run, &uninit,
                                                        write ? NULL : &hole_end);
            if (!found)
                goto out; /* not in memory */
            found = hole_end <= b; /* a hole answered from memory has no run */
        }
        if (found) {
            if (write && uninit)
                goto out; /* not written: the shared path declines anyway */
            b += max_t(u64, run, 1);
        } else {
            if (write || hole_end <= b)
                goto out;
            b = hole_end;
        }
    }
    ok = true;
out:
    kfree(raw);
    return ok;
}

/* TEST ONLY: the next N shared-path direct writes find a cached page that
 * will not invalidate (generic_file_direct_write() returns 0);
 * _zero_ok returns that 0 to the caller, as before -- the control of
 * tests/kernel/dio_overwrite_busy.sh. */
static unsigned int cetrafs_dio_overwrite_busy;
cetrafs_test_param(dio_overwrite_busy, cetrafs_dio_overwrite_busy, uint, 0644);
MODULE_PARM_DESC(dio_overwrite_busy, "TEST ONLY: the next N shared-path direct writes report a page that will not invalidate");
static bool cetrafs_dio_overwrite_zero_ok;
cetrafs_test_param(dio_overwrite_zero_ok, cetrafs_dio_overwrite_zero_ok, bool, 0644);
MODULE_PARM_DESC(dio_overwrite_zero_ok, "TEST ONLY: a shared-path direct write that wrote nothing returns 0");

/*
 * An aligned O_DIRECT overwrite of WRITTEN blocks inside i_size, run under
 * the SHARED inode_lock. ext4 and XFS take the same shared lock for it.
 *
 * Why the shared lock is enough. Every change that can free or remap a
 * written block holds inode_lock EXCLUSIVELY: truncate (VFS, i_rwsem), punch
 * and the other fallocate modes (inode_lock), the defrag mover
 * (cetrafs_defrag_inode_lock_drained(), which also drains direct I/O), and
 * the lock suspend (inode_lock, then inode_dio_wait). While this write holds
 * the shared lock -- the mapping check, the submission, and for a synchronous
 * write the completion -- none of them runs, and a new one waits for it. The
 * DIO count (inode_dio_begin) also stays up until the completion, so a
 * freeing path that drains direct I/O waits for an async write in flight.
 * The paths that hold invalidate_lock but not inode_lock never free or remap
 * a WRITTEN block: a fault and writeback allocate only holes, a DIO completion
 * and the fsync-time conversion touch only preallocated blocks, and the pending
 * set is preallocated too. Two shared writers may run together: each maps
 * written blocks and writes them, and neither edits the tree.
 *
 * The verdict is not carried across the I/O on trust. The probe below checks
 * every block of the range under invalidate_lock (shared), and the DIO's
 * get_block checks each block again in CETRAFS_GB_OVERWRITE mode, which
 * refuses rather than allocates. Under nofilelock a PEER can change the file
 * outside this lock, as it can under the exclusive path: the same extent-cache
 * freshness gate decides what this node reads, and a block a peer took away
 * fails the write with -EIO instead of being allocated under a lock it does
 * not hold.
 *
 * Only what the lock covers qualifies, and everything else takes the
 * exclusive path unchanged: a direct write that is not block aligned (its
 * partial blocks are zeroed through the convert machinery, which needs the
 * exclusive section), O_APPEND, a write reaching past i_size (a
 * hole or preallocated block, or a size change), a write that would strip a
 * privilege (cetrafs_dio_may_strip_privs(): stripping is a setattr, which
 * needs the exclusive lock), or a range with any block that is not
 * written (a hole, a preallocated block, or a buffered write still pending).
 *
 * The DIO is run through generic_file_direct_write(), not
 * __generic_file_write_iter(): the latter falls back to a buffered write for
 * a short direct write, and a write_begin under the shared lock would
 * allocate. A short direct write is returned as the short count it is.
 *
 * NOWAIT (io_uring's inline issue, RWF_NOWAIT) is served here and nowhere
 * else: the same section with every lock taken by trylock, -EAGAIN for a
 * privilege check that would read the record (no S_NOSEC yet), for O_DSYNC
 * (its fsync blocks), and for a cached page in the way
 * (kiocb_invalidate_pages()). What this path declines gets -EAGAIN from
 * the caller, so io_uring's worker redoes it without the flag. Best effort,
 * as OCFS2's: the probe's and the DIO's mapping are answered from the
 * cached record and tree in the steady state, and read the device only on
 * a miss -- that blocks the submitter once, it never changes an answer.
 * tests/kernel/dio_nowait.sh.
 *
 * Regression suite: tests/kernel/dio_overwrite_shared.sh (classification,
 * concurrency, the exclusive control, and the race against punch, truncate
 * and defrag with the window knob and its nolock negative control).
 */
static ssize_t cetrafs_dio_overwrite_write(struct kiocb *iocb, struct iov_iter *from, bool *took)
{
    struct file *file = iocb->ki_filp;
    struct inode *inode = file_inode(file);
    bool locked = !READ_ONCE(cetrafs_dio_overwrite_nolock);
    bool nowait = iocb->ki_flags & IOCB_NOWAIT;
    unsigned int gap;
    ssize_t ret;
    int probe;

    *took = false;
    /* A synchronous (O_DSYNC) write ends in an fsync, which blocks. */
    if (!READ_ONCE(cetrafs_dio_shared_overwrite) || !(iocb->ki_flags & IOCB_DIRECT) ||
        (iocb->ki_flags & IOCB_APPEND) || (nowait && (iocb->ki_flags & IOCB_DSYNC)))
        return 0;

    if (locked) {
        if (!nowait) {
            inode_lock_shared(inode);
        } else if (!inode_trylock_shared(inode)) {
            *took = true;
            return -EAGAIN;
        }
    }
    ret = cetrafs_lock_write_gate(inode);
    if (ret) {
        *took = true;
        goto out;
    }
    ret = generic_write_checks(iocb, from);
    if (ret <= 0) {
        *took = ret < 0;
        goto out;
    }
    /* Without S_NOSEC the privilege check reads the record and maybe the
     * xattr block: not without blocking. The first write that finds
     * nothing to strip sets it, so this is a file's first write only. */
    if (cetrafs_dio_unaligned(inode, iocb, from) || iocb->ki_pos + (loff_t) ret > i_size_read(inode) ||
        (nowait && (READ_ONCE(cetrafs_dio_privs_nosec_off) || !IS_NOSEC(inode))) ||
        cetrafs_dio_may_strip_privs(file)) {
        ret = 0;
        goto out;
    }

    /* Non-blocking: the probe and the DIO map through the device on a
     * miss; decline unless all of it is in memory. */
    if (nowait && !cetrafs_dio_nowait_mapped(inode, iocb->ki_pos, iov_iter_count(from), true)) {
        ret = 0;
        goto out;
    }
    probe = cetrafs_dio_overwrite_probe(inode, iocb->ki_pos, iov_iter_count(from), nowait);
    if (probe <= 0) {
        ret = probe; /* 0: not all written, the exclusive path; < 0: failed */
        *took = probe < 0;
        goto out;
    }
    *took = true;

    cetrafs_inode_shared_dio_adjust(inode, 1);
    ret = file_update_time(file);
    if (!ret) {
        gap = READ_ONCE(cetrafs_dio_overwrite_gap_ms);
        if (unlikely(gap))
            msleep(gap);
        if (cetrafs_dio_overwrite_busy) {
            cetrafs_dio_overwrite_busy--; /* test-only: as a page that would not invalidate */
            ret = 0;
        } else {
            ret = generic_file_direct_write(iocb, from);
        }
        if (ret > 0 || ret == -EIOCBQUEUED) {
            atomic64_inc(&cetrafs_dio_overwrites);
            if (nowait)
                atomic64_inc(&cetrafs_dio_nowait_writes);
        }
        /* 0 is generic_file_direct_write()'s "a cached page would not
         * invalidate: fall back to a buffered write" (mm/filemap.c), with
         * nothing written and the iterator untouched. The fallback needs
         * the exclusive lock, so the exclusive path takes the write from
         * the start -- returning the 0 made write(2) report nothing
         * written for a nonempty request. */
        if (ret == 0 && !READ_ONCE(cetrafs_dio_overwrite_zero_ok))
            *took = false;
    }
    cetrafs_inode_shared_dio_adjust(inode, -1);
out:
    if (locked)
        inode_unlock_shared(inode);
    if (*took && ret > 0)
        ret = generic_write_sync(iocb, ret);
    return ret;
}

/*
 * generic_file_write_iter(), with the suspended-lock check inside its
 * inode_lock: write(2), direct I/O and splice all come through here, and
 * a check made before the lock could pass, lose to a suspend, and write
 * after the file was handed to a peer (cetrafs_lock_write_gate()).
 */
static ssize_t __cetrafs_file_write_iter(struct kiocb *iocb, struct iov_iter *from);

/* TEST ONLY: the sparse-unit stream check ignores where the last write
 * ended, as before -- the control of tests/kernel/sparse_unit_strided.sh. */
static bool cetrafs_sparse_unit_stream_by_alloc;
cetrafs_test_param(sparse_unit_stream_by_alloc, cetrafs_sparse_unit_stream_by_alloc, bool, 0644);
MODULE_PARM_DESC(sparse_unit_stream_by_alloc, "TEST ONLY: a write starting a sparse unit is a stream when it starts where the last allocation ended");

/* Where each write ends is the stream hint of cetrafs_sparse_unit_alloc():
 * an overwrite inside a unit continues a stream as much as an allocation
 * does. Recorded once the write is under way (an async one returns
 * -EIOCBQUEUED); a hint, so racy with a concurrent writer. */
static ssize_t cetrafs_file_write_iter(struct kiocb *iocb, struct iov_iter *from)
{
    struct inode *inode = file_inode(iocb->ki_filp);
    u64 end = (u64) (iocb->ki_pos + (loff_t) iov_iter_count(from)) >> inode->i_blkbits;
    ssize_t ret = __cetrafs_file_write_iter(iocb, from);

    if (ret > 0 || ret == -EIOCBQUEUED)
        cetrafs_inode_set_write_end(inode, end);
    return ret;
}

static ssize_t __cetrafs_file_write_iter(struct kiocb *iocb, struct iov_iter *from)
{
    struct inode *inode = file_inode(iocb->ki_filp);
    ssize_t ret;
    bool took;

    ret = cetrafs_dio_overwrite_write(iocb, from, &took);
    if (took)
        return ret;

    /* Non-blocking, and not an overwrite of written blocks the shared
     * path could take: it may allocate, convert, zero, extend the file or
     * drain direct I/O, and everything below can block. -EAGAIN before
     * anything is mapped or taken: io_uring hands the write to a worker,
     * which calls again without IOCB_NOWAIT -- exactly the path it took
     * when cetrafs advertised no FMODE_NOWAIT at all. */
    if (iocb->ki_flags & IOCB_NOWAIT) {
        atomic64_inc(&cetrafs_nowait_punts);
        return -EAGAIN;
    }
    inode_lock(inode);
    ret = cetrafs_lock_write_gate(inode);
    if (!ret) {
        ret = generic_write_checks(iocb, from);
        if (ret > 0)
            ret = cetrafs_write_capacity(iocb, from);
        /* A write starting past EOF grows the size over the old EOF
         * folio's tail: zero it first (cetrafs_zero_post_eof()). The
         * size moves in write_end, after the lock is dropped -- a store
         * faulting in between is concurrent with this write and may be
         * ordered after it; one made before is gone. */
        if (ret > 0 && iocb->ki_pos > i_size_read(inode)) {
            filemap_invalidate_lock(inode->i_mapping);
            cetrafs_zero_post_eof(inode, i_size_read(inode), iocb->ki_pos);
            filemap_invalidate_unlock(inode->i_mapping);
        }
        if (ret > 0 && cetrafs_dio_unaligned(inode, iocb, from)) {
            inode_dio_wait(inode);
            ret = __generic_file_write_iter(iocb, from);
            /* An async submission returned with its bio in flight
             * (-EIOCBQUEUED); it completes, converting, before the
             * next writer can map the block. */
            inode_dio_wait(inode);
        } else if (ret > 0) {
            ret = __generic_file_write_iter(iocb, from);
        }
    }
    inode_unlock(inode);
    if (ret > 0)
        ret = generic_write_sync(iocb, ret);
    return ret;
}

/*
 * An O_DIRECT read runs under the SHARED inode_lock, as ext4's and XFS's
 * do, and as the aligned overwrite already does
 * (cetrafs_dio_overwrite_write()). blockdev_direct_IO()'s DIO_LOCKING
 * took it EXCLUSIVELY for every direct read, from its entry through the
 * mapping and the submission, so readers of one file queued behind each
 * other: qemu's io_uring engine hands a disk's requests to worker threads
 * (a legacy direct read cannot be submitted without blocking), and those
 * took turns -- 4k random reads 14% below libaio from one job, and the
 * per-read cost in the helper went from 5 us to 58 us with eight
 * (docs/PERFORMANCE.md section 30).
 *
 * The shared lock is enough for the same reason it is for the overwrite.
 * Every change that frees or remaps a block holds inode_lock EXCLUSIVELY
 * and drains direct I/O first (truncate, punch and the other fallocate
 * modes, the defrag mover, the lock suspend), so none starts while a read
 * is mapping and submitting, and none frees a block under one in flight:
 * i_dio_count is raised before the first mapping and dropped at the
 * read's completion. What holds only invalidate_lock -- a fault,
 * writeback, a DIO completion's convert -- never frees or remaps a
 * written block, and get_block takes invalidate_lock itself for each
 * mapping. The page-cache flush DIO_LOCKING did for a read is done before
 * ->direct_IO by generic_file_read_iter() (kiocb_write_and_wait()).
 *
 * Under nofilelock a PEER may change the file outside any local lock,
 * as before: the extent-cache freshness gate decides what a mapping
 * believes (a ctest matter).
 *
 * Proved by tests/kernel/dio_read_shared.sh: punch, truncate and defrag
 * raced into a read held between its mapping and its I/O; with the lock
 * removed the defrag gets in (punch and truncate still wait, on the
 * drain).
 *
 * TEST ONLY: dio_read_lock 1 takes the lock exclusively, as the helper
 * did (the gain control of tests/kernel/dio_read_shared.sh); 2 takes none
 * (its exclusion control).
 */
static unsigned int cetrafs_dio_read_lock;
cetrafs_test_param(dio_read_lock, cetrafs_dio_read_lock, uint, 0644);
MODULE_PARM_DESC(dio_read_lock, "TEST ONLY: an O_DIRECT read's inode_lock: 0 shared, 1 exclusive, 2 none");
atomic64_t cetrafs_dio_shared_reads = ATOMIC64_INIT(0);

/* Cached pages included: see cetrafs_filemap_fault(). */
static ssize_t cetrafs_file_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
    struct inode *inode = file_inode(iocb->ki_filp);
    unsigned int mode = READ_ONCE(cetrafs_dio_read_lock); /* sampled once: lock and unlock agree */
    ssize_t ret;

    if (cetrafs_sb_is_fenced(inode->i_sb))
        return -EIO;
    if (!(iocb->ki_flags & IOCB_DIRECT))
        return generic_file_read_iter(iocb, to);
    if (mode == 0) {
        if (iocb->ki_flags & IOCB_NOWAIT) {
            if (!inode_trylock_shared(inode))
                return -EAGAIN;
        } else {
            inode_lock_shared(inode);
        }
        atomic64_inc(&cetrafs_dio_shared_reads);
    } else if (mode == 1) {
        if (iocb->ki_flags & IOCB_NOWAIT) {
            if (!inode_trylock(inode))
                return -EAGAIN;
        } else {
            inode_lock(inode);
        }
    }
    /* Non-blocking: the DIO maps through the device on a miss, on the
     * submitting thread. Only a range mapped from memory goes inline. */
    if ((iocb->ki_flags & IOCB_NOWAIT) && !cetrafs_dio_nowait_mapped(inode, iocb->ki_pos, iov_iter_count(to), false)) {
        atomic64_inc(&cetrafs_nowait_punts);
        ret = -EAGAIN;
    } else {
        ret = generic_file_read_iter(iocb, to);
    }
    if (mode == 0)
        inode_unlock_shared(inode);
    else if (mode == 1)
        inode_unlock(inode);
    return ret;
}

const struct file_operations cetrafs_file_ops = {
    .owner = THIS_MODULE,
    .open = cetrafs_open,
    .flush = cetrafs_file_flush,
    .release = cetrafs_release,
    .llseek = cetrafs_llseek,
    .read_iter = cetrafs_file_read_iter,
    .write_iter = cetrafs_file_write_iter,
    /*
     * sendfile(2), splice(2) and copy_file_range()'s fallback. Without
     * both, since 6.5 they fail with EINVAL. The read side goes through
     * ->read_iter (copy_splice_read) rather than straight to the page
     * cache (filemap_splice_read), so that every check a read makes --
     * today the fenced/stopped refusal in cetrafs_file_read_iter() --
     * lives on one path. Not a known hole: a stop also drops the page
     * cache, and tests/kernel/splice_ops.sh measured filemap_splice_read
     * refusing a stopped mount as well. The write side already ends in
     * ->write_iter.
     */
    .splice_read = copy_splice_read,
    .splice_write = iter_file_splice_write,
    .mmap = cetrafs_file_mmap,
    .fsync = cetrafs_fsync,
    .fallocate = cetrafs_fallocate,
    /*
     * flock(2): the userspace-driven whole-file exclusive lock. Under
     * `nofilelock` (the automatic lock off) an orchestrator holds the lock
     * during normal operation and releases it only for a live-migration
     * handoff. flock's lifetime -- the open file description, released on
     * close -- is exactly this lock's. See lock.c.
     */
    .flock = cetrafs_flock,
    /* fcntl/OFD byte-range locks: refused, never node-local (lock.c). */
    .lock = cetrafs_posix_lock_refuse,
    .unlocked_ioctl = cetrafs_ioctl,
    /*
     * Without this, a 32-bit userspace on a 64-bit kernel gets -ENOTTY
     * for CETRAFS_IOC_DEFRAG: the VFS has no compat handler to route it
     * through. compat_ptr_ioctl() is the right one-liner here because
     * the argument is a plain pointer and struct cetrafs_defrag_stats is
     * three u64s -- same size and alignment under either ABI, so no
     * translation is needed beyond the pointer itself.
     */
    .compat_ioctl = compat_ptr_ioctl,
};

/*
 * O_DIRECT.
 *
 * Without this the VFS refuses O_DIRECT at open with -EINVAL, which
 * means a qemu guest configured cache=none -- Proxmox VE's DEFAULT disk
 * cache mode, and the one recommended for shared storage -- cannot open
 * its image at all.
 *
 * The legacy get_block-based path is the right fit here: cetrafs
 * already has a get_block_t whose read side leaves a hole unmapped
 * (the DIO code then zeroes it), and the alternative, iomap, would mean
 * porting the whole extent mapping to iomap_begin/iomap_end for no
 * behaviour this filesystem needs yet.
 *
 * Durability is deliberately the standard contract and not more:
 * O_DIRECT means "do not cache", not "is on stable storage" -- the data
 * reaches the device, but the extent that maps a newly allocated block
 * becomes durable at fsync, which is what qemu's flush barriers issue
 * and what F7's fix made correct. ext4 behaves the same way.
 */
/* TEST ONLY: the gate once per call only (the old writeback and DIO). */
static bool cetrafs_fence_per_block_off;
cetrafs_test_param(fence_per_block_off, cetrafs_fence_per_block_off, bool, 0644);

/*
 * The fence, asked again for every block a bulk write maps. writepages
 * and a DIO are gated once, when they start; a WB_SYNC_ALL pass over GiB
 * of dirty pages, or one large O_DIRECT, outlives that answer by
 * minutes, and the pages mapped after a lease ran out landed on blocks a
 * peer had taken over by then (audit 2026-11-15 B-17). Two reads and a
 * jiffies compare, against a get_block that walks the tree.
 */
static inline bool cetrafs_bulk_fenced(struct inode *inode)
{
    return !READ_ONCE(cetrafs_fence_per_block_off) && cetrafs_sb_is_fenced(inode->i_sb);
}

/*
 * The DIO get_block. An allocating call mutates the extent tree, and
 * mapping->invalidate_lock, held EXCLUSIVELY, is what serialises that
 * against every other mutator -- a page fault in particular, which holds
 * no i_rwsem and never can. i_rwsem alone (all a direct write holds
 * here) let a fault and this append start from the same record and one
 * of the two extents was lost (tests/kernel/mmap_vs_odirect_alloc.sh).
 *
 * Taken around each get_block call and not around blockdev_direct_IO()
 * as a whole: the DIO code pins the user's pages between calls, and a
 * user buffer mmapped from this very file would fault, and a fault
 * takes invalidate_lock -- held across that, it deadlocks on itself.
 * Order is i_rwsem -> invalidate_lock, the same as fallocate. A lookup
 * (create == 0) mutates nothing and stays lockless: reads are the hot
 * side of a VM image, and they never took it.
 */
static inline int __cetrafs_dio_get_block(struct inode *inode, sector_t iblock, struct buffer_head *bh_result,
                                          int create, bool shared, enum cetrafs_gb_mode mode)
{
    int ret;

    if (!create)
        return cetrafs_get_block_read(inode, iblock, bh_result, 0);
    if (cetrafs_bulk_fenced(inode))
        return -EIO; /* per block, not per call (B-17) */
    /* Killable, as page_mkwrite (audit L21): this runs in the
     * submitter's context and may queue behind a fault or the defrag
     * mover doing device I/O. A fatal signal fails the write before
     * this block is mapped -- nothing is allocated. The completion
     * (cetrafs_dio_end_io()) stays uninterruptible: its data is on the
     * device, and giving up there leaves it reading as zeros. */
    if (shared) {
        if (down_read_killable(&inode->i_mapping->invalidate_lock))
            return -EINTR;
    } else if (down_write_killable(&inode->i_mapping->invalidate_lock)) {
        return -EINTR;
    }
    ret = __cetrafs_get_block(inode, iblock, bh_result, create, false, mode);
    if (shared)
        up_read(&inode->i_mapping->invalidate_lock);
    else
        filemap_invalidate_unlock(inode->i_mapping);
    /* TEST ONLY: the write fails with this block allocated and never
     * written (tests/kernel/dio_extend_fail.sh). An OVERWRITE never sets
     * buffer_new (it allocates nothing), so the knob is taken only by the
     * exclusive path. */
    if (!ret && buffer_new(bh_result) && READ_ONCE(cetrafs_dio_fail_after_alloc_once) &&
        cetrafs_test_take(cetrafs_dio_fail_after_alloc_once))
        ret = -EIO;
    return ret;
}

/* TEST ONLY: the next O_DIRECT read pauses this long after its block is
 * mapped, before its I/O (one-shot) -- the window
 * tests/kernel/dio_read_shared.sh races punch, truncate and defrag into. */
static unsigned int cetrafs_dio_read_gap_ms;
cetrafs_test_param(dio_read_gap_ms, cetrafs_dio_read_gap_ms, uint, 0644);
MODULE_PARM_DESC(dio_read_gap_ms, "TEST ONLY: the next O_DIRECT read pauses between its mapping and its I/O (one-shot)");

static int cetrafs_dio_get_block(struct inode *inode, sector_t iblock, struct buffer_head *bh_result, int create)
{
    int ret = __cetrafs_dio_get_block(inode, iblock, bh_result, create, false, CETRAFS_GB_DIO);

    /* A read maps with create == 0 (a write, with dio_fill_holes on, never does). */
    if (!create && unlikely(READ_ONCE(cetrafs_dio_read_gap_ms)))
        msleep(cetrafs_test_take(cetrafs_dio_read_gap_ms)); /* TEST ONLY, one-shot */
    return ret;
}

/*
 * The DIO get_block of a shared-lock overwrite (cetrafs_dio_overwrite_write()).
 * It holds invalidate_lock SHARED, not exclusive: it maps a written block
 * and nothing else, so there is no tree edit for the exclusive lock to
 * exclude -- the shared lock excludes only a mover (a split, a move, a
 * convert in another range) that would make this lookup miss. Taken per
 * call, not across the whole DIO, for the reason cetrafs_dio_get_block()
 * gives: the DIO code pins user pages between calls.
 */
static int cetrafs_dio_get_block_overwrite(struct inode *inode, sector_t iblock, struct buffer_head *bh_result,
                                           int create)
{
    return __cetrafs_dio_get_block(inode, iblock, bh_result, create, true, CETRAFS_GB_OVERWRITE);
}

/*
 * Completion of an O_DIRECT write that mapped preallocated blocks:
 * every byte of [offset, offset + size) is now on the device, so the
 * blocks under it may read as data. Converted a run at a time through
 * the same path a buffered write converts with.
 *
 * Context: the submitter's (a synchronous DIO, under inode_lock), or the
 * superblock's DIO workqueue (cetrafs_dio_mark_convert() set
 * defer_completion), never interrupt context. invalidate_lock is taken
 * EXCLUSIVELY because this mutates the extent tree (CLAUDE.md rule 18).
 * It also means no path may wait for direct I/O while holding
 * invalidate_lock -- this would wait for it in turn. Truncate, punch,
 * defrag and the lock suspend all drain direct I/O BEFORE taking it.
 *
 * The DIO code calls inode_dio_end() only after this returns, so
 * truncate and punch, which inode_dio_wait(), cannot free these blocks
 * while it runs. It also invalidates the page cache over the range only
 * after this returns, so a buffered reader that cached zeros from the
 * preallocated blocks meanwhile loses them.
 *
 * A failure is the write's failure: its data is on the device but the
 * map still says preallocated, so the range reads as zeros, and the
 * caller is told.
 */
/* TEST ONLY: the next O_DIRECT completion waits this long before it
 * converts (one-shot) -- a write whose data has landed, unconverted,
 * while others complete (tests/kernel/convert_unit.sh). */
static unsigned int cetrafs_dio_end_io_stall_ms;
cetrafs_test_param(dio_end_io_stall_ms, cetrafs_dio_end_io_stall_ms, uint, 0644);
MODULE_PARM_DESC(dio_end_io_stall_ms, "TEST ONLY: the next O_DIRECT completion stalls before converting (one-shot)");

static bool cetrafs_dio_nospc_probe_off; /* TEST ONLY: see the parameter */
cetrafs_test_param(dio_nospc_probe_off, cetrafs_dio_nospc_probe_off, bool, 0644);
MODULE_PARM_DESC(dio_nospc_probe_off, "TEST ONLY: a failed O_DIRECT write stays EIO, the device not asked (before BM-15)");

atomic64_t cetrafs_dio_nospc_probes = ATOMIC64_INIT(0);
atomic64_t cetrafs_dio_nospc_found = ATOMIC64_INIT(0);

/*
 * A failed O_DIRECT write, asked again whether the device refused it for
 * space (audit BM-15). The old O_DIRECT code (fs/direct-io.c) turns every
 * failed bio into EIO -- a thin pool's "no space" (BLK_STS_NOSPC: SCSI
 * DATA PROTECT 27/07, dm-thin error_if_no_space) included -- and qemu
 * pauses a guest on ENOSPC but hands EIO to it. The write's pages are
 * gone by the completion, so the device is asked with blocks no file
 * uses: the middle of a claimed free run, a whole thin chunk nothing
 * live shares, discarded again after a write the device took
 * (cetrafs_discard_space_probe(), F-57). Never a block of the file:
 * another writer may have written the failed one since, and the probe
 * would land over its data.
 *
 * A miss is safe: a chunk the device has provisioned anyway (space
 * freed without a discard, on a device that cannot discard) takes the
 * write while the pool is full, and the error stays EIO, as before.
 *
 * Only in task context: an async overwrite's completion can run
 * from the bio's end_io (only a write that allocates defers it), and an
 * overwrite of provisioned blocks needs no new space anyway, short of a
 * snapshot on the array.
 */
static int cetrafs_dio_nospc_probe(struct super_block *sb)
{
    unsigned int tries;
    int ret;

    if (READ_ONCE(cetrafs_dio_nospc_probe_off) || !in_task())
        return 0;
    ret = cetrafs_discard_space_probe(sb, &tries); /* where it asks: F-57, discard.c */
    atomic64_add(tries, &cetrafs_dio_nospc_probes);
    if (ret != -ENOSPC)
        return 0;
    atomic64_inc(&cetrafs_dio_nospc_found);
    pr_warn_ratelimited("%s: an O_DIRECT write failed and the device refuses writes for space -- ENOSPC, not EIO\n",
                        sb->s_id);
    return -ENOSPC;
}

/* Convert what one completed write landed: [offset, offset + size).
 * Caller holds invalidate_lock exclusively. 0, or the error and *at, the
 * block that could not be marked written. */
static int cetrafs_dio_convert_range(struct inode *inode, loff_t offset, ssize_t size, enum cetrafs_gb_mode mode,
                                     sector_t *at)
{
    unsigned int bits = inode->i_blkbits;
    sector_t b = offset >> bits, last = (offset + size - 1) >> bits;
    int ret = 0;

    while (b <= last) {
        struct buffer_head map = { 0 };
        u64 n;

        map.b_size = (size_t) min_t(u64, last - b + 1, (u64) U32_MAX >> bits) << bits;
        ret = __cetrafs_get_block(inode, b, &map, 1, false, mode);
        if (ret)
            break;
        /* Never trust the answer for progress (rule 14): at least one
         * block, at most what was asked. */
        n = clamp_t(u64, map.b_size >> bits, 1, last - b + 1);
        b += n;
    }
    *at = b;
    return ret;
}

static void cetrafs_dio_convert_report(struct inode *inode, loff_t offset, ssize_t size, sector_t at, int ret)
{
    if (ret)
        pr_err_ratelimited("ino=%llu: O_DIRECT write at %lld+%zd landed but block %llu could not be marked written "
                           "(%d) -- it reads as zeros, the write fails\n",
                           (unsigned long long) inode->i_ino, (long long) offset, size, (unsigned long long) at, ret);
    else
        atomic64_inc(&cetrafs_dio_converts);
}

/* TEST ONLY: every completion converts alone under its own hold of
 * invalidate_lock, as before the batch (the control of
 * tests/kernel/dio_convert_batch.sh). */
static bool cetrafs_cv_batch_off;
cetrafs_test_param(cv_batch_off, cetrafs_cv_batch_off, bool, 0644);
MODULE_PARM_DESC(cv_batch_off, "TEST ONLY: O_DIRECT completions convert one at a time, unbatched");

/* TEST ONLY: the next batch leader pauses before it takes the queue
 * (ms, one-shot), so the completions behind it gather into one batch. */
static unsigned int cetrafs_cv_lead_stall_ms;
cetrafs_test_param(cv_lead_stall_ms, cetrafs_cv_lead_stall_ms, uint, 0644);
MODULE_PARM_DESC(cv_lead_stall_ms, "TEST ONLY: the next convert batch's leader pauses before taking the queue (ms, once)");

/*
 * One batch of O_DIRECT completions, led by the caller: every write
 * queued on this file converted under ONE hold of invalidate_lock.
 *
 * Converting one write at a time, each completion took the lock alone
 * and, to widen to its unit, zeroed the unit's other blocks and waited
 * for the device -- every other completion and every new mapping of the
 * file queued behind each wait: ~1,200 first writes a second into a
 * preallocated file at any queue depth (docs/PERFORMANCE.md section 35).
 * Here the zeroing of every unit in the batch is planned first
 * (CETRAFS_GB_CONVERT_PLAN: the same lookup and the same widening
 * decision, its zeroing queued, nothing converted), sent together,
 * waited for once, and the conversions follow (CONVERT, which finds its
 * unit zeroed in the plan).
 *
 * Nothing about what is safe changes: the decision, the zeroing and the
 * conversion of a unit still happen under one hold of the exclusive
 * lock, which every mapping that could put data in those blocks needs
 * (cetrafs_unit_dio_busy()); and every write of the batch stays tracked
 * until all of them are converted, so the CONVERT pass sees exactly the
 * writes in flight the plan saw. A unit two writes of one batch share is
 * busy to both, as it was to two completions racing.
 */
static void cetrafs_dio_cv_batch(struct inode *inode)
{
    struct address_space *m = inode->i_mapping;
    struct cetrafs_cv_plan *plan = kmalloc(sizeof(*plan), GFP_NOFS);
    struct cetrafs_cv_req *r, *tmp;
    LIST_HEAD(batch);
    unsigned int n = 0;
    sector_t at;

    if (unlikely(READ_ONCE(cetrafs_cv_lead_stall_ms)))
        msleep(cetrafs_test_take(cetrafs_cv_lead_stall_ms)); /* TEST ONLY, one-shot */
    filemap_invalidate_lock(m);
    cetrafs_cv_take(inode, &batch);
    if (plan) {
        /* No plan (no memory): every unit zeroes for itself, as before. */
        memset(plan, 0, offsetof(struct cetrafs_cv_plan, u));
        plan->planning = true;
        cetrafs_inode_set_cv_plan(inode, plan);
        list_for_each_entry(r, &batch, link)
            (void) cetrafs_dio_convert_range(inode, r->offset, r->size, CETRAFS_GB_CONVERT_PLAN, &at);
        if (cetrafs_zeroout_batch_wait(&plan->zb))
            plan->n = 0; /* not all zeroed: no unit may skip its own */
        plan->planning = false;
    }
    list_for_each_entry(r, &batch, link) {
        r->ret = cetrafs_dio_convert_range(inode, r->offset, r->size, CETRAFS_GB_CONVERT, &at);
        cetrafs_dio_convert_report(inode, r->offset, r->size, at, r->ret);
        n++;
    }
    if (plan)
        cetrafs_inode_set_cv_plan(inode, NULL);
    /* Their blocks are converted (or reading as zeros, reported): no
     * longer in flight to a unit convert -- under the lock, so none
     * judges them between the two. */
    list_for_each_entry(r, &batch, link)
        cetrafs_dio_track_done(inode, r->track);
    filemap_invalidate_unlock(m);
    kfree(plan);
    atomic64_inc(&cetrafs_cv_batches);
    atomic64_add(n, &cetrafs_cv_batched);

    /* The verdicts out. A waiter's request lives on its stack: nothing
     * of it is touched after its completion. The leader's own is not
     * completed -- it returns its verdict itself. */
    list_for_each_entry_safe(r, tmp, &batch, link) {
        list_del(&r->link);
        if (r->lead)
            continue; /* the leader's own (marked by the caller) */
        complete(&r->done);
    }
}

static int cetrafs_dio_end_io(struct kiocb *iocb, loff_t offset, ssize_t size, void *private)
{
    struct inode *inode = file_inode(iocb->ki_filp);
    /* The legacy code's only word for a failed bio (BM-15). */
    int verdict = size == -EIO ? cetrafs_dio_nospc_probe(inode->i_sb) : 0;
    struct cetrafs_cv_req req, *next;

    if (!cetrafs_dio_is_track(private))
        return verdict;
    if (unlikely(READ_ONCE(cetrafs_dio_end_io_stall_ms)))
        msleep(cetrafs_test_take(cetrafs_dio_end_io_stall_ms)); /* TEST ONLY, one-shot */
    if (size <= 0 || cetrafs_dio_skip_convert) { /* skip: test-only, see the knob */
        cetrafs_dio_track_done(inode, private); /* nothing landed to convert, or kept preallocated */
        return verdict;
    }

    if (READ_ONCE(cetrafs_cv_batch_off)) {
        sector_t at;
        int ret;

        filemap_invalidate_lock(inode->i_mapping);
        ret = cetrafs_dio_convert_range(inode, offset, size, CETRAFS_GB_CONVERT, &at);
        cetrafs_dio_track_done(inode, private);
        filemap_invalidate_unlock(inode->i_mapping);
        cetrafs_dio_convert_report(inode, offset, size, at, ret);
        return ret;
    }

    req.offset = offset;
    req.size = size;
    req.track = private;
    req.ret = 0;
    req.lead = false;
    init_completion(&req.done);
    if (!cetrafs_cv_enqueue(inode, &req)) {
        /* Another completion leads: it converts ours with its batch, or
         * hands us the lead for the next one. */
        wait_for_completion(&req.done);
        if (!req.lead)
            return req.ret;
        reinit_completion(&req.done);
    }
    req.lead = true; /* our own entry: the batch does not complete it */
    cetrafs_dio_cv_batch(inode);
    /* The next completion still queued leads the next batch; it was
     * waiting, so it is running and needs no worker of its own. */
    next = cetrafs_cv_handoff(inode);
    if (next) {
        next->lead = true;
        complete(&next->done);
    }
    return req.ret;
}

/* TEST ONLY: the cache flush before a pending conversion fails, as a
 * refused SYNCHRONIZE CACHE would (tests/kernel/pending_flush_error.sh). */
static bool cetrafs_pending_flush_fail;
cetrafs_test_param(pending_flush_fail, cetrafs_pending_flush_fail, bool, 0644);
MODULE_PARM_DESC(pending_flush_fail, "TEST ONLY: the device cache flush before a pending conversion fails");

/* TEST ONLY: the conversion's device flush runs under inode_lock and
 * invalidate_lock, as it did before the flush moved out of them (the
 * negative control of tests/kernel/fsync_convert_stall.sh). */
static bool cetrafs_convert_flush_under_lock;
cetrafs_test_param(convert_flush_under_lock, cetrafs_convert_flush_under_lock, bool, 0644);
MODULE_PARM_DESC(convert_flush_under_lock, "TEST ONLY: an fsync's conversion flushes the device under the file's locks");

/*
 * Write the pending span [lo, hi] back and wait for it. Returns the
 * submission error. A failed submission waits only if wait_on_error: the
 * conversion (__cetrafs_convert_pending()) returns at once and never
 * waited on one before; the prewrite (cetrafs_convert_prewrite()) always
 * did, and keeps doing so.
 */
static int cetrafs_pending_writeback(struct address_space *m, unsigned int bits, u64 lo, u64 hi, bool wait_on_error)
{
    loff_t start = (loff_t) (lo << bits);
    loff_t end = (loff_t) (((hi + 1) << bits) - 1);
    int ret = filemap_fdatawrite_range(m, start, end);

    if (!ret || wait_on_error)
        (void) filemap_fdatawait_range_keep_errors(m, start, end);
    return ret;
}

/*
 * The conversion core, under inode_lock and invalidate_lock (held by the
 * caller). It writes the set's span back and marks it written; *flipped
 * says whether any flip was attempted. It does NOT flush: the caller
 * flushes once the locks are released (cetrafs_convert_pending()), or
 * under them (cetrafs_convert_pending_locked()).
 */
static int __cetrafs_convert_pending(struct inode *inode, bool *flipped)
{
    struct address_space *m = inode->i_mapping;
    unsigned int bits = inode->i_blkbits;
    u64 first, last;
    u64 from = 0, cur = 0;
    u64 lo, hi;
    int ret;

    lockdep_assert_held_write(&m->invalidate_lock);
    *flipped = false;
    if (!S_ISREG(inode->i_mode) || !cetrafs_pending_any(inode))
        return 0;

    /*
     * The verdict is the set's own errseq cursor, nothing else.
     * filemap_write_and_wait() also reports the mapping's legacy AS_EIO
     * flag -- set by ANY earlier failed writeback of this file, one the
     * set never touched -- and acting on it dropped blocks whose data
     * had reached the device (audit F8). So: start the writeback (its
     * own submission error is ours), wait without consuming the flags
     * (they stay for fsync/close to report), and judge by the cursor.
     */
    /*
     * Only the set's span needs its data down before the conversion: its
     * blocks are what the flips declare written. The rest of the file's
     * dirty pages are each caller's own business, and every caller writes
     * them first (->flush, the last close, fsync's range) -- a whole-file
     * writeback here made an fsync of one small range pay for every dirty
     * page of a large image.
     */
    if (!cetrafs_pending_span(inode, &lo, &hi))
        return 0;
    ret = cetrafs_pending_writeback(m, bits, lo, hi, false);
    if (!ret && cetrafs_pending_wb_failed(inode))
        ret = -EIO;
    if (ret) {
        pr_err_ratelimited("ino=%llu: buffered data did not reach the device (%d) -- the blocks it was written to "
                           "stay unwritten and read as zeros\n",
                           (unsigned long long) inode->i_ino, ret);
        cetrafs_pending_drop_all(inode);
        return ret;
    }
    /* The writes completed (the wait above), so their data is in the
     * device's cache and the flip below may be published: the flush that
     * makes them durable is the caller's, once the locks are released.
     * What must not happen is a DURABLE publish of the flipped extents
     * before that flush -- and every publisher of an extent or a tree
     * block flushes before it publishes (CLAUDE.md rule 8; the audit is
     * at cetrafs_convert_pending()). */
    *flipped = true;

    while (!cetrafs_pending_next(inode, from, &first, &last)) {
        for (cur = first; cur <= last;) {
            struct buffer_head map = {0};
            u64 n;

            if (unlikely(READ_ONCE(cetrafs_buf_convert_skip))) {
                cur = (u64) last + 1; /* TEST ONLY: see the parameter */
                break;
            }
            map.b_size = (size_t) min_t(u64, (u64) last - cur + 1, (u64) U32_MAX >> bits) << bits;
            ret = __cetrafs_get_block(inode, (sector_t) cur, &map, 1, false, CETRAFS_GB_CONVERT_PENDING);
            if (ret)
                goto fail;
            /* Never trust the answer for progress (rule 14). */
            n = buffer_mapped(&map) ? clamp_t(u64, map.b_size >> bits, 1, (u64) last - cur + 1) : 1;
            cur += n;
        }
        /* The flips above visible before the set lets go of them: a
         * mapper that misses in the set looks again (__cetrafs_get_block()). */
        smp_wmb();
        cetrafs_pending_clear(inode, first, last);
        from = (u64) last + 1;
        cond_resched();
    }
    return 0;

fail:
    /* What was converted is out of the set; the rest stays pending, for
     * the next boundary to try again. */
    if (cur > first) {
        smp_wmb();
        cetrafs_pending_clear(inode, first, cur - 1);
    }
    pr_err_ratelimited("ino=%llu: could not mark buffered block %llu written (%d) -- it reads as zeros until a later "
                       "fsync or close converts it\n",
                       (unsigned long long) inode->i_ino, (unsigned long long) cur, ret);
    return ret;
}

/*
 * The device cache flush that makes a conversion's data durable before
 * anything publishes the flipped extents.
 *
 * Who publishes a flipped extent or a tree block that names one, and what
 * flushes before it does (the audit of FD-7; a new publisher must be
 * added here):
 *  - a held-back tree batch (leafdefer.c): its first flush
 *    (cetrafs_journal_write_deferred(), step 0) follows the flip -- the
 *    flip edits the cached tree under invalidate_lock, which the batch
 *    holds too -- and the bitmaps are flushed with it;
 *  - the record publishes of a shadow or fd sector (inode.c:
 *    cetrafs_write_raw_inode_fd(), the shadow CAS in cetrafs_write_vfs_inode):
 *    each takes the shadow AFTER the flip and flushes before its CAS;
 *  - the close's record publish (lock.c cetrafs_lock_release()): flushes
 *    before its CAS, and the tree it publishes is a batch's, flushed above;
 *  - the sync and unmount points: they run the fsync path, which ends in
 *    a flush.
 * So a flip is never durable ahead of its data, whichever of these runs
 * first, and the flush issued here after the flip is what makes the data
 * durable for a crash that comes before any of them.
 *
 * TEST ONLY: convert_flush_under_lock (tests/kernel/fsync_convert_stall.sh)
 * puts that flush back under the locks, as it was.
 */
static int cetrafs_convert_flush(struct super_block *sb, struct inode *inode)
{
    int ret = READ_ONCE(cetrafs_pending_flush_fail) ? -EIO : cetrafs_publish_flush(sb, CETRAFS_FL_CONVERT);

    if (ret)
        pr_err_ratelimited("ino=%llu: the device cache flush after marking buffered blocks written failed (%d) -- "
                           "the next fsync, close or sync publishes them, and flushes before it does\n",
                           (unsigned long long) inode->i_ino, ret);
    return ret;
}

/* For callers that already hold inode_lock and invalidate_lock
 * (exclusively): the lock suspension's fsync (cetrafs_fsync_meta() with
 * `locked`) and a defrag step. The flush is under their locks. */
int cetrafs_convert_pending_locked(struct inode *inode)
{
    bool flipped = false;
    int ret;

    lockdep_assert_held_write(&inode->i_mapping->invalidate_lock);
    ret = __cetrafs_convert_pending(inode, &flipped);
    if (!ret && flipped) {
        ret = cetrafs_convert_flush(inode->i_sb, inode);
        cetrafs_conv_unflushed_set(inode, ret != 0);
    }
    return ret;
}

/*
 * The set's span written back before the locks are taken, so the locked
 * pass finds nothing dirty in it, normally. A write that races this is
 * written back again under the lock (__cetrafs_convert_pending()): the
 * result is the same, and only a race pays for its own I/O under the
 * locks. Its errors are not judged here -- the locked pass judges the
 * set's own errseq cursor, which keeps them.
 */
static void cetrafs_convert_prewrite(struct inode *inode)
{
    u64 lo, hi;

    if (cetrafs_pending_span(inode, &lo, &hi))
        (void) cetrafs_pending_writeback(inode->i_mapping, inode->i_blkbits, lo, hi, true);
}

/*
 * Mark a regular file's pending buffered-write blocks written (enum
 * cetrafs_gb_mode, BUF). Rule 8 is the whole job: the extent that says
 * "written" may not become durable before the data -- so the data is
 * written back, the writeback checked for errors, and the device cache
 * flushed BEFORE the first conversion dirties a leaf or the shadow.
 *
 * A writeback error since the set began means some of its blocks may
 * never have received their data, and which ones is not recorded: none
 * is converted, the set is dropped, and those blocks keep reading as
 * zeros -- a loss the caller reports, never a disclosure.
 *
 * Takes inode_lock and invalidate_lock (exclusively) itself, around the
 * conversion core; the caller holds neither. invalidate_lock excludes the
 * set's writers and the tree's mutators (rule 18); inode_lock keeps
 * write(2) out: a write between its write_begin and write_end holds
 * neither invalidate_lock nor a dirty page, so the writeback would miss
 * it and the conversion would declare a block whose data has not even
 * been copied yet. Callers that already hold both use
 * cetrafs_convert_pending_locked().
 */
int cetrafs_convert_pending(struct inode *inode)
{
    struct super_block *sb = inode->i_sb;
    bool flipped = false, did_flush = false;
    int ret = 0, fret = 0;

    if (!S_ISREG(inode->i_mode))
        return 0;
    if (!cetrafs_pending_any(inode)) {
        /* Nothing to convert, but an earlier conversion's flush may still
         * be owed (a refused one, retried here). */
        if (!cetrafs_conv_unflushed(inode))
            return 0;
        ret = cetrafs_convert_flush(sb, inode);
        cetrafs_conv_unflushed_set(inode, ret != 0);
        return ret;
    }
    cetrafs_convert_prewrite(inode);
    inode_lock(inode);
    filemap_invalidate_lock(inode->i_mapping);
    ret = __cetrafs_convert_pending(inode, &flipped);
    if (!ret && flipped && READ_ONCE(cetrafs_convert_flush_under_lock)) {
        fret = cetrafs_convert_flush(sb, inode); /* TEST ONLY: the old place */
        did_flush = true;
    }
    filemap_invalidate_unlock(inode->i_mapping);
    inode_unlock(inode);
    if (!ret && flipped && !READ_ONCE(cetrafs_convert_flush_under_lock)) {
        fret = cetrafs_convert_flush(sb, inode);
        did_flush = true;
    }
    if (did_flush)
        cetrafs_conv_unflushed_set(inode, fret != 0);
    return ret ? ret : fret;
}

static ssize_t cetrafs_direct_IO(struct kiocb *iocb, struct iov_iter *iter)
{
    struct inode *inode = iocb->ki_filp->f_mapping->host;

    /* The caller holds inode_lock (cetrafs_file_read_iter()): no
     * DIO_LOCKING, which took it exclusively for every read. */
    if (iov_iter_rw(iter) == READ)
        return __blockdev_direct_IO(iocb, inode, inode->i_sb->s_bdev, iter, cetrafs_dio_get_block, NULL,
                                    DIO_SKIP_HOLES);

    if (cetrafs_sb_is_fenced(inode->i_sb))
        return -EIO; /* self-fenced: no new writes */

    /* Without DIO_SKIP_HOLES a write into a hole or preallocated space
     * maps with create == 1 and stays direct (enum cetrafs_gb_mode).
     * With it, those inside i_size fall back to buffered -- but a write
     * past i_size still maps here, preallocated like any other, so the
     * completion that converts it is passed either way.
     *
     * A write while a shared-lock overwrite is in its section can only be
     * that overwrite: the exclusive i_rwsem and the shared one exclude each
     * other, so the count is non-zero only for the writer that raised it. */
    return __blockdev_direct_IO(iocb, inode, inode->i_sb->s_bdev, iter,
                                cetrafs_inode_shared_dio_active(inode) ? cetrafs_dio_get_block_overwrite :
                                                                         cetrafs_dio_get_block,
                                cetrafs_dio_end_io,
                                DIO_LOCKING | (READ_ONCE(cetrafs_dio_fill_holes) ? 0 : DIO_SKIP_HOLES));
}

/* struct cetrafs_inode_extents lives in kmod.h -- evict holds one
 * across the arbitration, see cetrafs_free_fetched_extents(). */

static int cetrafs_inval_child(struct cetrafs_tw *w, const cetrafs_extent_idx_t *ie, int level)
{
    u64 lba = cetrafs_ei_child(ie);

    /* Disk-read addresses (rule 19): a damaged root aims neither a forced
     * read nor an invalidation outside the data regions. The tree's real
     * readers refuse the same block. */
    if (!cetrafs_lba_run_is_data(w->sb, lba, 1))
        return CETRAFS_TW_SKIP;
    if (!level) {
        cetrafs_invalidate_block(w->sb, lba); /* a leaf: dropped unread */
        return CETRAFS_TW_SKIP;
    }
    return CETRAFS_TW_DESCEND;
}

/* An interior, after its leaves (only interiors reach here). */
static int cetrafs_inval_done(struct cetrafs_tw *w, u64 lba, int level, int rd)
{
    cetrafs_invalidate_block(w->sb, lba);
    return 0;
}

static const struct cetrafs_tw_ops cetrafs_inval_ops = {
    .child = cetrafs_inval_child,
    .done = cetrafs_inval_done,
};

/*
 * Drop every CACHED external block of this file's extent tree.
 *
 * ONLY safe from a context holding no buffer lock. cetrafs_invalidate_
 * block() takes lock_buffer() unconditionally, and the extent-tree
 * writers hold a leaf locked across their journal write by protocol --
 * so calling this from the per-block freshness gate deadlocked the task
 * against a buffer its own stack already held, in D state, with nothing
 * in dmesg. The callers run where a handoff lands -- the open-time cold
 * reconcile (cetrafs_lock_reconcile_cold(), and its work item
 * cetrafs_inode_cold_work()), cetrafs_lock_resume() and the explicit
 * flock() acquire.
 *
 * The walk must be FRESH (rule 1): a cached interior would enumerate
 * the leaves of the tree we are trying to stop believing in.
 *
 * Bounded by the format: the tree's depth (at most 3) and the slots of
 * each interior, through the shared walk (cetrafs_tree_walk()).
 */
void cetrafs_tree_invalidate_cached(struct inode *inode, const cetrafs_inode_t *raw)
{
    /* Interiors are read forced fresh for the leaves they name; one that
     * cannot be read is still dropped, its leaves are not. */
    struct cetrafs_tw w = {
        .ops = &cetrafs_inval_ops,
        .inode = inode,
        .read = CETRAFS_TW_SCRUB_FRESH,
        .flags = CETRAFS_TW_SKIP_UNREADABLE,
    };

    /* The remembered extent was resolved out of the very blocks being
     * dropped here, so it goes with them -- before them, so no walk can
     * repopulate it from a block this function has already dropped. */
    cetrafs_inode_ext_cache_drop(inode);
    (void) cetrafs_tree_walk(&w, raw);
}

struct cetrafs_flat_ctx {
    cetrafs_extent_t *arr;
    u32 n, cap;
    u32 max;   /* 0: the format's structural maximum only */
    bool over; /* out: the walk met more than 'max' */
};

static int cetrafs_flat_leaf(struct cetrafs_tw *w, const cetrafs_extent_t *arr, u32 ln, u64 lba)
{
    struct cetrafs_flat_ctx *f = w->ctx;

    /* Before the buffer grows: the ceiling bounds the memory and the
     * time, not only the answer. */
    if (f->max && (u64) f->n + ln > f->max) {
        f->over = true;
        return -E2BIG;
    }
    if (f->n + ln > f->cap) {
        u32 ncap = max_t(u32, f->cap ? f->cap * 2 : 512, f->n + ln);
        /*
         * kv-, not k-. kmalloc wants PHYSICALLY CONTIGUOUS memory and gives
         * up past KMALLOC_MAX_SIZE, which at 16 bytes per extent is 262144
         * of them -- a 1 GiB file whose every block is its own extent. The
         * failure did not stop at "flatten returned -ENOMEM": evict frees
         * the inode NUMBER and then asks this for the blocks to free, so
         * the number went back and the file's blocks stayed allocated,
         * referenced by nothing. A fragmented file big enough to matter is
         * exactly the one a VM image becomes.
         */
        cetrafs_extent_t *narr = kvrealloc(f->arr, (size_t) ncap * sizeof(*narr), GFP_NOFS);

        if (!narr)
            return -ENOMEM;
        f->arr = narr;
        f->cap = ncap;
    }
    memcpy(f->arr + f->n, arr, (size_t) ln * sizeof(*arr));
    f->n += ln;
    return 0;
}

static const struct cetrafs_tw_ops cetrafs_flat_ops = {
    .leaf = cetrafs_flat_leaf,
};

/* TEST ONLY: the control of tests/kernel/dir_tree_flatten_bound.sh. */
static bool cetrafs_dir_flatten_unbounded;
cetrafs_test_param(dir_flatten_unbounded, cetrafs_dir_flatten_unbounded, bool, 0644);
MODULE_PARM_DESC(dir_flatten_unbounded, "TEST ONLY: a directory's tree is flattened past CETRAFS_DIR_MAX_BLOCKS extents");

/* A directory never holds more than CETRAFS_DIR_MAX_BLOCKS blocks
 * (cetrafs_dir_add_entry()), so never more extents than that, and its
 * tree is refused with -EUCLEAN the moment the walk meets one more --
 * before the copy grows and before any caller sorts it. Shared children
 * let a few blocks describe the format's whole 65.5M extents; counting
 * after the copy (cetrafs_dir_extents_addr_ok()) came a GiB too late
 * (audit 2026-11-15 F-62). Every flatten comes through here, the
 * directory scans and a directory's evict alike.
 *
 * The walk 'w' names its reader -- an inode and a read mode, or a super
 * block and a scrub mode; its ops and ctx are this function's. The array
 * is the caller's to kvfree(), NULL when the tree holds no extent. */
static int cetrafs_tree_extents_max(struct cetrafs_tw *w, const cetrafs_inode_t *raw, u32 max,
                                    cetrafs_extent_t **out_arr, u32 *out_n);

int cetrafs_tree_extents(struct cetrafs_tw *w, const cetrafs_inode_t *raw, cetrafs_extent_t **out_arr, u32 *out_n)
{
    int ret;

    if (!S_ISDIR(cetrafs_le32(raw->mode)) || READ_ONCE(cetrafs_dir_flatten_unbounded))
        return cetrafs_tree_extents_max(w, raw, 0, out_arr, out_n);
    ret = cetrafs_tree_extents_max(w, raw, CETRAFS_DIR_MAX_BLOCKS, out_arr, out_n);
    if (ret != -E2BIG)
        return ret;
    pr_err_ratelimited("dir ino=%llu: its extent tree holds more than %u extents, more than a directory may hold -- "
                       "refusing it (fsck)\n",
                       (unsigned long long) cetrafs_le64(raw->ino), CETRAFS_DIR_MAX_BLOCKS);
    return -EUCLEAN;
}

/* As above, -E2BIG as soon as the walk meets extent number max + 1
 * (0: no ceiling but the format's). */
static int cetrafs_tree_extents_max(struct cetrafs_tw *w, const cetrafs_inode_t *raw, u32 max,
                                    cetrafs_extent_t **out_arr, u32 *out_n)
{
    struct cetrafs_flat_ctx f = {.max = max};
    int ret;

    w->ops = &cetrafs_flat_ops;
    w->ctx = &f;
    ret = cetrafs_tree_walk(w, raw);
    if (ret) {
        kvfree(f.arr);
        if (f.over)
            return -E2BIG;
        return ret < 0 ? ret : -EIO;
    }
    *out_arr = f.arr;
    *out_n = f.n;
    return 0;
}

/* Every extent of a tree, at any depth, in one heap array. Arrays are
 * unordered (append-only), so a full scan is required and that is exactly
 * what the read-side callers (seek, fiemap) do. One walk, growing the
 * buffer, bounded by the format's structural maximum.
 *
 * 'reader': the caller only reports the map (fiemap, SEEK_DATA/HOLE)
 * and frees or writes nothing on the strength of it, so its blocks are
 * read under the data read path's trust rule
 * (cetrafs_lock_read_cache_trusted()), not the write lock's. Asking the
 * write lock's question sent every block of the tree to the device on
 * every call whenever this node did not hold the file for write: a
 * filefrag of one fallocated 16 GiB image on an FC array made ~880
 * FIEMAP calls, re-read its 1,021 tree blocks on each, and held the
 * inode lock for 285 s.
 *
 * 'max': -E2BIG past that many extents (0: the format's ceiling; a
 * directory's is its own, cetrafs_tree_extents()). */
static int cetrafs_tree_flatten_for(struct inode *inode, const cetrafs_inode_t *raw, cetrafs_extent_t **out_arr,
                                    u32 *out_n, bool reader, u32 max)
{
    struct cetrafs_tw w = {
        .inode = inode,
        .read = reader ? CETRAFS_TW_READER : CETRAFS_TW_WRITER,
    };

    if (max && !S_ISDIR(cetrafs_le32(raw->mode)))
        return cetrafs_tree_extents_max(&w, raw, max, out_arr, out_n);
    return cetrafs_tree_extents(&w, raw, out_arr, out_n);
}


int cetrafs_tree_flatten_max(struct inode *inode, const cetrafs_inode_t *raw, u32 max, cetrafs_extent_t **out_arr,
                             u32 *out_n)
{
    return cetrafs_tree_flatten_for(inode, raw, out_arr, out_n, false, max);
}

/*
 * An extent-tree edit that MOVES entries between tree blocks, against
 * the readers that hold no invalidate_lock.
 *
 * Writeback and an O_DIRECT read map blocks lock-free: they walk a
 * depth-2 interior one entry at a time (copy it under the buffer lock,
 * release, read that leaf, go on from the next slot). A range split puts
 * the new leaf at a slot the walk may already have passed -- the slot
 * before the last, or another interior -- and then removes the moved
 * entries from the old leaf. A walk that copied the old leaf's entry
 * before the insert and reads that leaf after the removal finds the
 * extent in neither: an O_DIRECT read returns zeros for data, and
 * writeback maps a dirty page over an "unmapped" block and allocates it
 * again, naming the block twice. A full leaf's convert has the same
 * shape: it shrinks the extent in the leaf and appends the piece
 * elsewhere, through a new root the walk only sees once the record is
 * staged.
 *
 * So every such edit runs bracketed: cetrafs_tree_move_begin() makes the
 * inode's move sequence odd before the first edit, cetrafs_tree_move_end()
 * even again once the destination is reachable (after the record is
 * staged). Both run under invalidate_lock held exclusively, which every
 * writer of a regular file's tree holds; a directory's tree is written
 * only by a namespace operation, under the directory's inode_lock (the
 * VFS's) instead of invalidate_lock. Either way the moves of one inode
 * are serialised. A lookup
 * samples the sequence before it reads the record, and a MISS with the
 * sequence odd then or changed since is not believed: it reads the
 * record again and re-walks (__cetrafs_get_block()), a bounded number of
 * times, and then fails with -EIO rather than answer "hole". A hit needs
 * no check: a moved extent is the same extent wherever it is found.
 *
 * Walkers with no inode in hand (the scrub's, cetrafs_raw_inode_for_each_
 * owned_block()) use the module-wide begun/ended counts the same way.
 */
static atomic_t cetrafs_tree_moves_begun = ATOMIC_INIT(0);
static atomic_t cetrafs_tree_moves_ended = ATOMIC_INIT(0);
atomic64_t cetrafs_tree_move_reruns = ATOMIC64_INIT(0);

/* TEST ONLY: a miss during a move is believed -- the negative control of
 * tests/kernel/split_hides_extent.sh. */
static bool cetrafs_tree_move_rerun_off;
cetrafs_test_param(tree_move_rerun_off, cetrafs_tree_move_rerun_off, bool, 0644);
MODULE_PARM_DESC(tree_move_rerun_off, "TEST ONLY: a lookup that misses during a tree move does not re-run");

#define CETRAFS_TREE_MOVE_RERUNS 200

static void cetrafs_tree_move_begin(struct inode *inode, bool *moving)
{
    unsigned int *seq;

    if (*moving)
        return;
    seq = cetrafs_inode_tree_move_seq(inode);
    atomic_inc(&cetrafs_tree_moves_begun);
    smp_mb__after_atomic();
    WRITE_ONCE(*seq, *seq + 1); /* odd: a move is in progress */
    smp_wmb();                  /* ...before any edit it brackets */
    *moving = true;
}

static void cetrafs_tree_move_end(struct inode *inode, bool *moving)
{
    unsigned int *seq;

    if (!*moving)
        return;
    seq = cetrafs_inode_tree_move_seq(inode);
    smp_wmb(); /* every edit of the move before the sequence moves on */
    WRITE_ONCE(*seq, *seq + 1);
    smp_mb__before_atomic();
    atomic_inc(&cetrafs_tree_moves_ended);
    *moving = false;
}

static unsigned int cetrafs_tree_move_sample(struct inode *inode)
{
    unsigned int s = READ_ONCE(*cetrafs_inode_tree_move_seq(inode));

    smp_rmb(); /* sampled before the reads it guards */
    return s;
}

/* Did a move overlap the walk that started at sample 's0'? */
static bool cetrafs_tree_move_overlapped(struct inode *inode, unsigned int s0)
{
    if (READ_ONCE(cetrafs_tree_move_rerun_off))
        return false; /* test-only: see the knob */
    smp_rmb();
    return (s0 & 1) || READ_ONCE(*cetrafs_inode_tree_move_seq(inode)) != s0;
}

/* A re-run's pause: a move holds the lock for microseconds unless it had
 * to write a block, so a short sleep, then a re-read. */
static void cetrafs_tree_move_backoff(void)
{
    atomic64_inc(&cetrafs_tree_move_reruns);
    usleep_range(20, 100);
}

/* TEST ONLY: stall one lookup of block 'lookup_stall_block' of inode
 * 'lookup_stall_ino', between copying a depth-2 interior entry and
 * reading its leaf (split_hides_extent.sh). One-shot. */
static unsigned long long cetrafs_lookup_stall_ino;
cetrafs_test_param(lookup_stall_ino, cetrafs_lookup_stall_ino, ullong, 0644);
MODULE_PARM_DESC(lookup_stall_ino, "TEST ONLY: the inode whose next lookup stalls (lookup_stall_ms)");
static unsigned int cetrafs_lookup_stall_block;
cetrafs_test_param(lookup_stall_block, cetrafs_lookup_stall_block, uint, 0644);
MODULE_PARM_DESC(lookup_stall_block, "TEST ONLY: the block whose next lookup stalls (lookup_stall_ms)");
static unsigned int cetrafs_lookup_stall_ms;
cetrafs_test_param(lookup_stall_ms, cetrafs_lookup_stall_ms, uint, 0644);
MODULE_PARM_DESC(lookup_stall_ms, "TEST ONLY: stall one deep-tree lookup before it reads a leaf, once");

static void cetrafs_lookup_stall(struct inode *inode, u64 iblock)
{
    unsigned int ms;

    if (likely(!READ_ONCE(cetrafs_lookup_stall_ms)) || inode->i_ino != READ_ONCE(cetrafs_lookup_stall_ino) ||
        iblock != READ_ONCE(cetrafs_lookup_stall_block))
        return;
    ms = cetrafs_test_take(cetrafs_lookup_stall_ms);
    if (ms)
        msleep(min_t(unsigned int, ms, 10000)); /* test-only; see the knob */
}


/* TEST ONLY (tests/kernel/scrub_walk_torn.sh): a probe that prints the
 * sum of the extent lengths each leaf walk reports, against the value the
 * test expects (a torn entry sums to less). The walk's other two knobs,
 * the pause and the unlocked control, are extwalk.c's. */
static unsigned int cetrafs_scrub_walk_expect_sum;
cetrafs_test_param(scrub_walk_expect_sum, cetrafs_scrub_walk_expect_sum, uint, 0644);
MODULE_PARM_DESC(scrub_walk_expect_sum, "TEST ONLY: print the extent-length sum of each leaf walk against this value");

struct cetrafs_owned_ctx {
    void (*cb)(void *ctx, u64 phys, u32 len);
    void *ctx;
};

/* The walk's leaf callback: report each extent of one external leaf
 * block to o->cb. */
static int cetrafs_owned_leaf(struct cetrafs_tw *w, const cetrafs_extent_t *arr, u32 n, u64 lba)
{
    struct cetrafs_owned_ctx *o = w->ctx;
    u64 sum = 0;
    u32 i;

    /* Under the leaf's buffer lock (the walk's): cached or freshly
     * re-read, this is the memory this node's extent-tree writers edit in
     * place, and a half-done edit can name a shifted range -- leaving a
     * live block unreported, which is exactly what this walk's caller
     * frees. */
    for (i = 0; i < n; i++) {
        u32 len = cetrafs_ee_len(&arr[i]);

        sum += len;
        o->cb(o->ctx, cetrafs_ee_pblk(&arr[i]), len);
    }
    if (lba && unlikely(READ_ONCE(cetrafs_scrub_walk_expect_sum)))
        pr_info("scrub walk probe: leaf %llu sums to %llu, expected %u\n", (unsigned long long) lba, sum,
                READ_ONCE(cetrafs_scrub_walk_expect_sum));
    return 0;
}

/*
 * The tree block ITSELF, beside its contents. It is an ordinary allocated
 * data-region block, and this inode is what references it -- so a
 * reference walk that emitted only the extents INSIDE it left it looking
 * like nothing pointed at it at all.
 *
 * That is the scrub's exact definition of a leaked block, so the scrub
 * freed live extent-tree metadata: the block went back to the allocator,
 * the next file wrote data into it, and the owning inode's pointer then
 * read as "extent index/leaf block N failed its tail checksum --
 * corrupted", permanently, taking the whole tree (and the ability to free
 * the data it described) with it. Found on real hardware, on the first
 * depth-2 file a running scrub ever met; every file in the loop suite is
 * depth 0, where there is no external block to lose. fsck's own walk had
 * this right all along -- see fsck.c's "the leaf block itself".
 */
static int cetrafs_owned_done(struct cetrafs_tw *w, u64 lba, int level, int rd)
{
    struct cetrafs_owned_ctx *o = w->ctx;

    if (!rd)
        o->cb(o->ctx, lba, 1);
    return 0;
}

static const struct cetrafs_tw_ops cetrafs_owned_ops = {
    .leaf = cetrafs_owned_leaf,
    .done = cetrafs_owned_done,
};

/*
 * Report EVERY data-region block this inode owns: its data extents, the
 * extent tree's own external leaf and interior index blocks, and its
 * xattr block. Reads external tree blocks by LBA -- cached on the
 * scrub's proposing pass, forced fresh on its deciding one ('fresh'),
 * see cetrafs_scrub_tree_bread(). Its callers -- the background scrub
 * (scrub.c) and journal replay's ownership check, through
 * cetrafs_raw_inode_holds_meta_block() -- hold no struct inode. Returns -EIO on any
 * unreadable/invalid tree block so the caller treats this inode's
 * references as UNKNOWN and frees nothing (it must never risk a live
 * block over a bad read).
 *
 * THE CONTRACT IS COMPLETENESS, and it is load-bearing: the scrub frees
 * every allocated data-region block this walk does not report. Miss a
 * block type and the scrub hands live metadata back to the allocator,
 * which is silent corruption of whatever owned it.
 *
 * This was called ..._for_each_extent() and reported only the data
 * extents, which cost exactly that twice over: the tree's own leaf and
 * index blocks were freed under live files (seen on real hardware as
 * "extent index block N failed its tail checksum", permanently), and
 * the xattr block would have gone the same way on any file carrying an
 * xattr -- every file on an SELinux-enforcing host. The name says
 * "owned block" now, not "extent", because the question this answers is
 * what the inode OWNS, and the only safe way to add a new kind of
 * data-region block is to add it here too. The complete list of
 * allocators is the check: grep cetrafs_alloc_data_block() -- dir.c
 * (dirent blocks, reached through the extents), file.c (data, leaf,
 * index), xattr.c (the xattr block).
 */
static int __cetrafs_raw_inode_for_each_owned_block(struct super_block *sb,
                                                    const cetrafs_inode_t *raw,
                                                    void (*cb)(void *ctx, u64 phys, u32 len),
                                                    void *ctx,
                                                    bool fresh);

/* TEST ONLY: the next counting walk runs one extra pass, as if a tree
 * move had overlapped its first (tests/kernel/convert_split_no_flush.sh). */
static bool cetrafs_owned_count_rerun_once;
cetrafs_test_param(owned_count_rerun_once, cetrafs_owned_count_rerun_once, bool, 0644);
MODULE_PARM_DESC(owned_count_rerun_once, "TEST ONLY: the next owned-block count walks the tree twice");

/*
 * The walk's verdicts FREE (the scrub, rule 6), and it walks this node's
 * own in-core tree with no invalidate_lock: a held-back leaf is never
 * dropped, so even a fresh read returns this node's image mid-edit. An
 * extent-tree move (cetrafs_tree_move_begin()) can hide entries from a
 * walk that overlaps it, and a hidden data block reads as unreferenced.
 * So a walk that any move overlapped -- module-wide: the walk has no
 * inode in hand -- runs again, and after CETRAFS_TREE_MOVE_RERUNS tries
 * answers -EIO, which every caller takes as "references unknown" (the
 * scrub bails; nothing is freed). Each pass reports every block again:
 * restart (when given) is called before every pass, so a callback that
 * sums starts from zero (cetrafs_raw_inode_count_owned_blocks()); one
 * that only ADDS a reference (scrub_mark_ref(), cetrafs_holds_cb())
 * needs none.
 */
static int cetrafs_owned_walk(struct super_block *sb,
                              const cetrafs_inode_t *raw,
                              void (*cb)(void *ctx, u64 phys, u32 len),
                              void (*restart)(void *ctx),
                              void *ctx,
                              bool fresh)
{
    bool force = restart && cetrafs_test_take(cetrafs_owned_count_rerun_once);
    int tries, ret = 0;

    for (tries = 0; tries <= CETRAFS_TREE_MOVE_RERUNS; tries++) {
        int b0 = atomic_read(&cetrafs_tree_moves_begun);
        int e0;

        smp_rmb();
        e0 = atomic_read(&cetrafs_tree_moves_ended);
        smp_rmb();
        if (restart)
            restart(ctx);
        ret = __cetrafs_raw_inode_for_each_owned_block(sb, raw, cb, ctx, fresh);
        smp_rmb();
        if (force) {
            force = false;
            pr_info("owned-block count: TEST extra pass\n");
            continue;
        }
        if (READ_ONCE(cetrafs_tree_move_rerun_off) ||
            (b0 == e0 && atomic_read(&cetrafs_tree_moves_begun) == b0))
            return ret;
        cetrafs_tree_move_backoff();
    }
    pr_err_ratelimited("owned-block walk: every pass overlapped an extent-tree move -- references unknown\n");
    return -EIO;
}

int cetrafs_raw_inode_for_each_owned_block(struct super_block *sb,
                                           const cetrafs_inode_t *raw,
                                           void (*cb)(void *ctx, u64 phys, u32 len),
                                           void *ctx,
                                           bool fresh)
{
    return cetrafs_owned_walk(sb, raw, cb, NULL, ctx, fresh);
}

static void cetrafs_count_cb(void *p, u64 phys, u32 len)
{
    (void) phys;
    *(u64 *) p += len;
}

static void cetrafs_count_restart(void *p)
{
    *(u64 *) p = 0;
}

/* The blocks the record's tree and xattr block own, in 4 KiB blocks:
 * one complete pass, however many the walk needed. */
int cetrafs_raw_inode_count_owned_blocks(struct super_block *sb, const cetrafs_inode_t *raw, bool fresh, u64 *blocks)
{
    return cetrafs_owned_walk(sb, raw, cetrafs_count_cb, cetrafs_count_restart, blocks, fresh);
}

static int __cetrafs_raw_inode_for_each_owned_block(struct super_block *sb,
                                                    const cetrafs_inode_t *raw,
                                                    void (*cb)(void *ctx, u64 phys, u32 len),
                                                    void *ctx,
                                                    bool fresh)
{
    struct cetrafs_owned_ctx o = {.cb = cb, .ctx = ctx};
    struct cetrafs_tw w = {
        .ops = &cetrafs_owned_ops,
        .sb = sb,
        .read = fresh ? CETRAFS_TW_SCRUB_FRESH : CETRAFS_TW_SCRUB,
        .flags = CETRAFS_TW_SCRUB_KNOBS,
        .ctx = &o,
    };

    /* The xattr block is owned by the inode directly, not through the
     * extent tree, so it is reported before any tree walk -- and even
     * for a record whose tree is empty or malformed below. */
    if (raw->xattr_block)
        cb(ctx, cetrafs_le64(raw->xattr_block), 1);
    return cetrafs_tree_walk(&w, raw);
}

struct cetrafs_holds_ctx {
    u64 lba;
    bool found;
};

static void cetrafs_holds_cb(void *p, u64 phys, u32 len)
{
    struct cetrafs_holds_ctx *h = p;

    if (h->lba >= phys && h->lba - phys < len)
        h->found = true;
}

/* Matched from the parent, before the block is read: a leaf is never read
 * at all, and an interior only for its entries. */
static int cetrafs_holds_child(struct cetrafs_tw *w, const cetrafs_extent_idx_t *ie, int level)
{
    struct cetrafs_holds_ctx *h = w->ctx;

    if (cetrafs_ei_child(ie) == h->lba) {
        h->found = true;
        return CETRAFS_TW_STOP;
    }
    return level ? CETRAFS_TW_DESCEND : CETRAFS_TW_SKIP;
}

static const struct cetrafs_tw_ops cetrafs_holds_ops = {
    .child = cetrafs_holds_child,
};

/*
 * Does this record still reference 'lba' as one of its metadata blocks
 * -- its xattr block, an extent-tree leaf or index block, or (a
 * directory) a dirent block? The journal replay's owner check (L9): an
 * entry is redone only onto a block its owner still holds.
 *
 * Tree-block addresses are matched from the PARENT, before anything
 * reads the block: the target may be the torn leaf the replay exists to
 * repair, which no validating read would return. Interior blocks and a
 * directory's leaves are read forced-fresh. 0 with *held set or clear;
 * -EIO when a block on the way could not be read and the answer is not
 * known.
 */
int cetrafs_raw_inode_holds_meta_block(struct super_block *sb, const cetrafs_inode_t *raw, u64 lba, bool *held)
{
    struct cetrafs_holds_ctx h = {.lba = lba};
    struct cetrafs_tw w = {
        .ops = &cetrafs_holds_ops,
        .sb = sb,
        .read = CETRAFS_TW_SCRUB_FRESH,
        .flags = CETRAFS_TW_SKIP_UNREADABLE,
        .ctx = &h,
    };
    bool unknown;
    int ret;

    *held = false;
    if (raw->xattr_block && cetrafs_le64(raw->xattr_block) == lba) {
        *held = true;
        return 0;
    }
    ret = cetrafs_tree_walk(&w, raw);
    if (ret == CETRAFS_TW_STOP) {
        *held = true;
        return 0;
    }
    if (ret)
        return -EIO;
    unknown = w.unknown;

    /* A directory's dirent blocks are its data: walk its extents, at
     * any depth. A regular file's data is never journaled, so its
     * extents are not looked at. */
    if (S_ISDIR(cetrafs_le32(raw->mode))) {
        h.found = false;
        ret = cetrafs_raw_inode_for_each_owned_block(sb, raw, cetrafs_holds_cb, &h, true);

        if (h.found) {
            *held = true;
            return 0;
        }
        if (ret)
            unknown = true;
    }
    return unknown ? -EIO : 0;
}

/*
 * Test-only: make the extent-list fetch fail once.
 *
 * The real failures are an I/O error on a leaf and an allocation
 * failure flattening a large tree -- neither is reachable on demand,
 * and the consequence (the inode number freed while its blocks stay
 * allocated and unnamed) is permanent, so it needs to be reachable.
 */
static bool cetrafs_extents_fetch_fail_once;
cetrafs_test_param(extents_fetch_fail_once, cetrafs_extents_fetch_fail_once, bool, 0644);
MODULE_PARM_DESC(extents_fetch_fail_once, "TEST ONLY: the next extent-list fetch fails");

/*
 * Resolve an inode's extent array, whichever depth it is at (0-3).
 *
 * Depth 0 points straight into the record's inline array. Any deeper
 * tree is flattened into a kvmalloc'd copy (cetrafs_tree_flatten_for(),
 * which applies the leaf/index freshness rule), released with
 * cetrafs_inode_extents_put(). dir.c keeps its own reader,
 * cetrafs_dir_extents_get().
 *
 * 'reader': see cetrafs_tree_flatten_for(). Only for a caller that
 * reports the map -- never one that frees, moves or writes by it.
 */
static int cetrafs_inode_extents_get_for(struct inode *inode, const cetrafs_inode_t *raw,
                                         struct cetrafs_inode_extents *ex, bool reader, u32 max)
{
    if (cetrafs_extents_fetch_fail_once) {
        cetrafs_extents_fetch_fail_once = false;
        return -ENOMEM; /* test-only, see the knob */
    }
    int ret;

    ex->heap = NULL;
    ex->arr = NULL;
    ex->entries = 0;

    if (cetrafs_le16(raw->eh.eh_magic) != CETRAFS_EXT_MAGIC || cetrafs_le16(raw->eh.eh_depth) > CETRAFS_EXT_MAX_DEPTH)
        return -EIO;

    if (cetrafs_le16(raw->eh.eh_depth) == 0) {
        ex->arr = raw->et.leaf;
        ex->entries = min_t(u32, cetrafs_le16(raw->eh.eh_entries), ARRAY_SIZE(raw->et.leaf));
        return 0;
    }

    ret = cetrafs_tree_flatten_for(inode, raw, &ex->heap, &ex->entries, reader, max);
    if (ret)
        return ret;
    ex->arr = ex->heap;
    return 0;
}

int cetrafs_inode_extents_get(struct inode *inode, const cetrafs_inode_t *raw, struct cetrafs_inode_extents *ex)
{
    return cetrafs_inode_extents_get_for(inode, raw, ex, false, 0);
}

void cetrafs_inode_extents_put(struct cetrafs_inode_extents *ex)
{
    kvfree(ex->heap);
    ex->heap = NULL;
}

/*
 * SEEK_DATA/SEEK_HOLE.
 *
 * The filesystem has always supported sparse files -- a hole is an
 * unmapped logical block that reads as zeros -- but nothing could ask
 * WHERE the holes were, so `cp --sparse=auto`, `tar -S` and
 * `qemu-img convert` all copied them as zeros. A thin 500 GB VM image
 * became 500 GB on the way in or out, which is the single most visible
 * thing this filesystem got wrong for its own workload.
 *
 * **The extent array is NOT sorted.** cetrafs_leaf_array_insert()
 * appends and only ever merges with the LAST entry, so a file written
 * at descending offsets has its extents in the order they were created,
 * not in logical order. Both walks therefore work on a sorted copy
 * (cetrafs_inode_sorted_runs() below), which also drops zero-length
 * (damaged) entries SEEK_DATA used to report as data. Assuming order in
 * the array itself would give confidently wrong answers on exactly the files (randomly
 * written VM images) this exists to serve.
 */
/* Logical order of two runs, for the sort in cetrafs_inode_sorted_runs(). */
static int cetrafs_ext_run_cmp(const void *a, const void *b)
{
    const struct cetrafs_ext_run *x = a, *y = b;

    return x->start < y->start ? -1 : x->start > y->start;
}

static bool cetrafs_runs_overlap(const struct cetrafs_ext_run *r, u32 n);

/* Sorted maps reused from the inode, and built (procfs). */
atomic64_t cetrafs_smap_hits = ATOMIC64_INIT(0);
atomic64_t cetrafs_smap_builds = ATOMIC64_INIT(0);

/* One tree block's term in cetrafs_tree_identity(): its eh_generation
 * and tail CRC beside its address, through an odd multiplier, so two
 * blocks' terms differ exactly when one of the three does. */
static u64 cetrafs_tree_block_identity(const struct buffer_head *bh, u64 lba)
{
    const cetrafs_blk_tail_t *t = (const cetrafs_blk_tail_t *) (bh->b_data + CETRAFS_BLK_TAIL_OFF);
    u64 stamp = ((u64) cetrafs_le32(((const cetrafs_extent_hdr_t *) bh->b_data)->eh_generation) << 32) |
                cetrafs_le32(t->crc);

    return (stamp ^ (lba * 0x9E3779B97F4A7C15ULL)) * 0xC2B2AE3D27D4EB4FULL;
}

void cetrafs_smap_put(struct cetrafs_smap *m)
{
    if (m && refcount_dec_and_test(&m->ref))
        kvfree(m);
}

/*
 * The identity of a deep tree as this node can read it now: a fold of
 * every interior and leaf block's address, eh_generation and tail CRC.
 * Every edit of a tree block restamps both before the buffer is unlocked
 * (cetrafs_blk_tail_stamp(), under invalidate_lock held exclusively), a
 * block written elsewhere carries its writer's, and a block re-read from
 * the device carries what the device holds -- so a different tree gives
 * a different key unless a random 32-bit generation AND the CRC both
 * repeat. Read under the reader rule, like the walk it stands in for:
 * from cache when that is trusted, else from the device. The caller
 * holds invalidate_lock (shared at least), which keeps every editor out
 * while the headers are read (class 27).
 *
 * -EAGAIN for a tree under depth 2: small enough to sort per call.
 */
static int cetrafs_identity_node(struct cetrafs_tw *w, struct buffer_head *bh, u64 lba, int level)
{
    u64 *key = w->ctx;

    *key ^= cetrafs_tree_block_identity(bh, lba);
    return 0;
}

static const struct cetrafs_tw_ops cetrafs_identity_ops = {
    .node = cetrafs_identity_node,
};

static int cetrafs_tree_identity(struct inode *inode, const cetrafs_inode_t *raw, u64 *out_key)
{
    u64 key = 0x5eed;
    struct cetrafs_tw w = {
        .ops = &cetrafs_identity_ops,
        .inode = inode,
        .read = CETRAFS_TW_READER,
        .ctx = &key,
    };
    int ret;

    if (cetrafs_le16(raw->eh.eh_magic) != CETRAFS_EXT_MAGIC || cetrafs_le16(raw->eh.eh_depth) < 2)
        return -EAGAIN;
    ret = cetrafs_tree_walk(&w, raw);
    if (ret)
        return ret < 0 ? ret : -EIO;
    *out_key = key;
    return 0;
}

/*
 * The memory budget of one map, in runs (32 bytes each): 32 MiB, the
 * whole map of a file of ~4 GiB written in scattered 4 KiB blocks. A
 * depth-3 tree holds 65.5M extents, and a whole map of that was a
 * GFP_NOFS kvmalloc of 2 GiB with its flatten beside it (audit
 * 2026-11-15 F-62). Past the budget the map is a WINDOW: the 'budget'
 * runs of lowest start among those reaching past the caller's block,
 * found by one walk of the tree with a heap of that size. A caller
 * moving forward (SEEK from qemu-img, filefrag's FIEMAP calls) reuses a
 * window until it walks past it, so a whole pass costs one tree walk
 * per budget's worth of runs.
 */
#define CETRAFS_SMAP_BUDGET (1U << 20)
static unsigned int cetrafs_smap_budget;
cetrafs_test_param(smap_budget, cetrafs_smap_budget, uint, 0644);
MODULE_PARM_DESC(smap_budget, "TEST ONLY: the SEEK/FIEMAP map budget in runs (0: the default, 1M; at least 2)");
static bool cetrafs_smap_unbounded;
cetrafs_test_param(smap_unbounded, cetrafs_smap_unbounded, bool, 0644);
MODULE_PARM_DESC(smap_unbounded, "TEST ONLY: SEEK/FIEMAP build a whole map whatever its size, as before F-62");

atomic64_t cetrafs_smap_windows = ATOMIC64_INIT(0);

/* At least two runs: a healthy tree has at most one run covering a
 * block, so a window of two always reaches past the block it starts at
 * (cetrafs_smap_window()). */
static u32 cetrafs_smap_budget_runs(void)
{
    u32 b = READ_ONCE(cetrafs_smap_budget);

    return b ? max_t(u32, b, 2) : CETRAFS_SMAP_BUDGET;
}

/* The window walk: a max-heap on start of the 'k' lowest-starting runs
 * that reach past 'from'. */
struct cetrafs_win_ctx {
    struct cetrafs_ext_run *h;
    u32 n, k;
    u64 from;
    bool zero;
};

static void cetrafs_win_sift_down(struct cetrafs_ext_run *h, u32 n, u32 i)
{
    for (;;) {
        u32 l = 2 * i + 1, r = l + 1, big = i;

        if (l < n && h[l].start > h[big].start)
            big = l;
        if (r < n && h[r].start > h[big].start)
            big = r;
        if (big == i)
            return;
        swap(h[i], h[big]);
        i = big;
    }
}

static void cetrafs_win_sift_up(struct cetrafs_ext_run *h, u32 i)
{
    while (i) {
        u32 p = (i - 1) / 2;

        if (h[p].start >= h[i].start)
            return;
        swap(h[p], h[i]);
        i = p;
    }
}

static int cetrafs_win_leaf(struct cetrafs_tw *w, const cetrafs_extent_t *arr, u32 ln, u64 lba)
{
    struct cetrafs_win_ctx *c = w->ctx;
    u32 i;

    for (i = 0; i < ln; i++) {
        struct cetrafs_ext_run run = {
            .start = cetrafs_ee_lblk(&arr[i]),
            .len = cetrafs_ee_len(&arr[i]),
            .phys = cetrafs_ee_pblk(&arr[i]),
            .uninit = cetrafs_ee_uninit(&arr[i]),
        };

        if (!run.len) {
            c->zero = true; /* damage, never a step (rule 14) */
            continue;
        }
        if (run.start + run.len <= c->from)
            continue;
        if (c->n < c->k) {
            c->h[c->n] = run;
            cetrafs_win_sift_up(c->h, c->n++);
        } else if (run.start < c->h[0].start) {
            c->h[0] = run;
            cetrafs_win_sift_down(c->h, c->n, 0);
        }
    }
    return 0;
}

/* Only a leaf-pointing entry's range is exact (the interiors' are not
 * maintained), and only a known one prunes. */
static int cetrafs_win_want(struct cetrafs_tw *w, const cetrafs_extent_idx_t *ie, int level)
{
    struct cetrafs_win_ctx *c = w->ctx;

    if (level || !cetrafs_ei_end(ie))
        return CETRAFS_TW_DESCEND; /* an end of 0 is "unknown" */
    if (cetrafs_ei_end(ie) <= c->from)
        return CETRAFS_TW_SKIP; /* everything in it ends before the window */
    if (c->n == c->k && cetrafs_ei_lo(ie) >= c->h[0].start)
        return CETRAFS_TW_SKIP; /* nothing in it can displace a run kept */
    return CETRAFS_TW_DESCEND;
}

static const struct cetrafs_tw_ops cetrafs_win_ops = {
    .want = cetrafs_win_want,
    .leaf = cetrafs_win_leaf,
};

static int cetrafs_smap_window(struct inode *inode, const cetrafs_inode_t *raw, u64 from, u32 k,
                               struct cetrafs_smap **out)
{
    struct cetrafs_win_ctx c = {.k = k, .from = from};
    struct cetrafs_tw w = {
        .ops = &cetrafs_win_ops,
        .inode = inode,
        .read = CETRAFS_TW_READER, /* reports the map only */
        .ctx = &c,
    };
    struct cetrafs_smap *m;
    u64 bound = U64_MAX;
    u32 n;
    int ret;

    m = kvmalloc(struct_size(m, runs, k), GFP_NOFS);
    if (!m)
        return -ENOMEM;
    c.h = m->runs;
    ret = cetrafs_tree_walk(&w, raw);
    if (ret) {
        kvfree(m);
        return ret < 0 ? ret : -EIO;
    }
    if (c.zero) {
        pr_err_ratelimited("ino=%llu: an extent has zero length -- skipping it (fsck)\n",
                           (unsigned long long) inode->i_ino);
        cetrafs_sb_corrupt_inode(inode);
    }
    n = c.n;
    if (n == k)
        bound = m->runs[0].start; /* runs starting here or later may be missing */
    sort(m->runs, n, sizeof(m->runs[0]), cetrafs_ext_run_cmp, NULL);
    while (n && m->runs[n - 1].start >= bound)
        n--;
    /* 'k' runs all starting at or before 'from' and reaching past it
     * overlap there: damage, and a window that would not move forward. */
    if (bound <= from) {
        kvfree(m);
        pr_err_ratelimited("ino=%llu: %u extents overlap at block %llu -- refusing the map (fsck)\n",
                           (unsigned long long) inode->i_ino, k, (unsigned long long) from);
        cetrafs_sb_corrupt_inode(inode);
        return -EUCLEAN;
    }
    refcount_set(&m->ref, 1);
    m->n = n;
    m->from = from;
    m->bound = bound;
    m->overlap = cetrafs_runs_overlap(m->runs, n);
    atomic64_inc(&cetrafs_smap_windows);
    *out = m;
    return 0;
}

/*
 * The extents of 'raw' in logical order, exact for the blocks in
 * [from, (*out)->bound) at least, as a reference the caller puts
 * (cetrafs_smap_put()). Caller holds invalidate_lock, shared at least.
 *
 * The array is unsorted (appends merge only with the last entry), and
 * both SEEK_HOLE and fiemap used to answer "what comes next?" with a
 * fresh scan per step: O(n^2). A deep tree holds millions of extents --
 * a fragmented VM image -- which made one lseek(SEEK_HOLE) tens of
 * seconds of CPU under inode_lock_shared with no signal check: the
 * file's writers blocked behind it and nothing could kill it. Sorted
 * once, both are linear. Zero-length entries are dropped here (they
 * are corruption, and a walk that steps by a length must never see
 * one -- rule 14).
 *
 * A deep tree's map is kept on the inode between calls and reused
 * while the tree's identity is unchanged (cetrafs_tree_identity()):
 * sorting a fragmented image's ~258k extents took ~47 ms, and filefrag
 * makes hundreds of FIEMAP calls, each of which sorted again -- 42 s of
 * CPU under the inode lock. Smaller trees are sorted per call. A tree
 * past the budget is answered by windows, kept the same way.
 */
static int cetrafs_inode_sorted_runs(struct inode *inode, const cetrafs_inode_t *raw, u64 from,
                                     struct cetrafs_smap **out)
{
    struct cetrafs_inode_extents ex;
    struct cetrafs_smap *m;
    struct cetrafs_ext_run *r;
    bool keyed, over = false;
    u32 budget = READ_ONCE(cetrafs_smap_unbounded) ? 0 : cetrafs_smap_budget_runs();
    u64 key = 0;
    u32 i, n = 0;
    int ret;

    keyed = cetrafs_tree_identity(inode, raw, &key) == 0;
    if (keyed) {
        m = cetrafs_inode_smap_get(inode, key);
        if (m && from >= m->from && from < m->bound) {
            atomic64_inc(&cetrafs_smap_hits);
            *out = m;
            return 0;
        }
        /* A window of this very tree that does not cover 'from': the
         * tree is past the budget, no whole map is attempted. */
        over = m && budget;
        cetrafs_smap_put(m);
    }
    ret = over ? -E2BIG : cetrafs_inode_extents_get_for(inode, raw, &ex, true, budget); /* reports the map only */
    if (ret == -E2BIG && budget) {
        ret = cetrafs_smap_window(inode, raw, from, budget, &m);
        if (ret)
            return ret;
        m->key = key;
        if (keyed)
            cetrafs_inode_smap_store(inode, m);
        *out = m;
        return 0;
    }
    if (ret)
        return ret;
    m = kvmalloc(struct_size(m, runs, max_t(u32, ex.entries, 1)), GFP_NOFS);
    if (!m) {
        cetrafs_inode_extents_put(&ex);
        return -ENOMEM;
    }
    refcount_set(&m->ref, 1);
    r = m->runs;
    for (i = 0; i < ex.entries; i++) {
        u64 l = cetrafs_ee_len(&ex.arr[i]);

        if (!l) {
            pr_err_ratelimited("ino=%llu: extent at block %llu has zero length -- skipping it (fsck)\n",
                               (unsigned long long) inode->i_ino,
                               (unsigned long long) cetrafs_ee_lblk(&ex.arr[i]));
            cetrafs_sb_corrupt_inode(inode);
            continue;
        }
        r[n].start = cetrafs_ee_lblk(&ex.arr[i]);
        r[n].len = l;
        r[n].phys = cetrafs_ee_pblk(&ex.arr[i]);
        r[n].uninit = cetrafs_ee_uninit(&ex.arr[i]);
        n++;
    }
    cetrafs_inode_extents_put(&ex);
    sort(r, n, sizeof(*r), cetrafs_ext_run_cmp, NULL);
    m->n = n;
    m->from = 0;
    m->bound = U64_MAX;
    m->overlap = cetrafs_runs_overlap(r, n);
    m->key = key;
    if (keyed)
        cetrafs_inode_smap_store(inode, m);
    atomic64_inc(&cetrafs_smap_builds);
    *out = m;
    return 0;
}

/*
 * The read path's whole map (cetrafs_inode_info.xmap): every extent of a
 * spilled tree, sorted, so a VM image's random reads are a binary search
 * instead of a tree walk each. Built by a reader that missed, from the
 * record 'raw' it read after sampling 'move_seq' and 'gen'; published
 * only if no tree move overlapped the walk (a move can hide an extent
 * from a walk, and a complete map answers "hole") and no drop came
 * since (cetrafs_inode_xmap_store()). Overlapping runs (damage) or a
 * zero-length one are never published: those files keep the walk.
 * Regression: tests/kernel/ext_xmap.sh.
 */
static unsigned int cetrafs_xmap_max_runs = 65536;
cetrafs_test_param(xmap_max_runs, cetrafs_xmap_max_runs, uint, 0644);
MODULE_PARM_DESC(xmap_max_runs, "extents a file's read-path map may hold, 32 bytes each (0 = no map)");
atomic64_t cetrafs_xmap_build_fails = ATOMIC64_INIT(0);
/* TEST ONLY: a build pauses between its walk and its publish, so a suite
 * can land a drop or a tree move there (tests/kernel/ext_xmap.sh). */
static unsigned int cetrafs_xmap_build_stall_ms;
cetrafs_test_param(xmap_build_stall_ms, cetrafs_xmap_build_stall_ms, uint, 0644);
MODULE_PARM_DESC(xmap_build_stall_ms, "TEST ONLY: pause a read-path map build between its walk and its publish");

/* TEST ONLY: a build never takes the tree lock (as before the carry). */
static bool cetrafs_xmap_build_unlocked;
cetrafs_test_param(xmap_build_unlocked, cetrafs_xmap_build_unlocked, bool, 0644);
MODULE_PARM_DESC(xmap_build_unlocked, "TEST ONLY: the read path's map is built without trying the tree lock");

static noinline void cetrafs_xmap_build(struct inode *inode, const cetrafs_inode_t *raw, unsigned int move_seq,
                                        u32 gen)
{
    u32 max = READ_ONCE(cetrafs_xmap_max_runs), i, n = 0, cap;
    unsigned long pause = HZ / 20;
    bool tree_locked = false;
    struct cetrafs_inode_extents ex;
    struct cetrafs_smap *m;
    int ret;

    if (!max)
        goto out;
    /*
     * Shared on the tree lock, when it can be had without waiting: a
     * first write appends a unit under it held exclusively, so no append
     * lands between this walk and the store, and the map it stores is
     * current for the record it carries on from (cetrafs_inode_xmap_carry()).
     * Built while a unit went in every ~2 ms, a map was out of date before
     * it was stored and every carry after it was refused. Only tried:
     * this runs where the lock may already be held (writeback), and a map
     * built without it is what was built before.
     */
    tree_locked = !READ_ONCE(cetrafs_xmap_build_unlocked) && down_read_trylock(&inode->i_mapping->invalidate_lock);
    ret = cetrafs_inode_extents_get_for(inode, raw, &ex, true, max); /* reports the map only */
    if (ret) {
        if (ret == -E2BIG)
            pause = 30 * HZ; /* past the cap: not worth flattening again soon */
        goto fail;
    }
    /* Room for the units this node's own first writes add to it
     * (cetrafs_inode_xmap_carry()); a full map is retired and rebuilt. */
    cap = max_t(u32, ex.entries, 1);
    cap = max_t(u32, cap, min_t(u32, max, cap + cap / 2 + 1024));
    m = kvmalloc(struct_size(m, runs, cap), GFP_NOFS);
    if (!m) {
        cetrafs_inode_extents_put(&ex);
        goto fail;
    }
    m->cap = cap;
    for (i = 0; i < ex.entries; i++) {
        u64 l = cetrafs_ee_len(&ex.arr[i]);

        if (!l)
            break; /* damage: the walk keeps reporting it */
        m->runs[n].start = cetrafs_ee_lblk(&ex.arr[i]);
        m->runs[n].len = l;
        m->runs[n].phys = cetrafs_ee_pblk(&ex.arr[i]);
        m->runs[n].uninit = cetrafs_ee_uninit(&ex.arr[i]);
        n++;
    }
    cetrafs_inode_extents_put(&ex);
    refcount_set(&m->ref, 1);
    if (i < ex.entries) {
        cetrafs_smap_put(m);
        goto fail;
    }
    sort(m->runs, n, sizeof(m->runs[0]), cetrafs_ext_run_cmp, NULL);
    if (unlikely(READ_ONCE(cetrafs_xmap_build_stall_ms))) { /* TEST ONLY: see the knob */
        unsigned int ms = READ_ONCE(cetrafs_xmap_build_stall_ms);

        pr_info("ino=%llu: TEST pause of %ums before an extent-map store\n", (unsigned long long) inode->i_ino, ms);
        msleep(ms);
    }
    if (cetrafs_runs_overlap(m->runs, n) || cetrafs_tree_move_overlapped(inode, move_seq)) {
        cetrafs_smap_put(m);
        goto fail;
    }
    m->n = n;
    m->from = 0;
    m->bound = U64_MAX;
    m->overlap = false;
    m->key = 0;
    cetrafs_inode_xmap_store(inode, raw, m, gen);
    goto out;
fail:
    atomic64_inc(&cetrafs_xmap_build_fails);
out:
    if (tree_locked)
        up_read(&inode->i_mapping->invalidate_lock);
    cetrafs_inode_xmap_build_end(inode, pause);
}

/*
 * PREALLOCATED extents (fallocate, `qemu-img create -o
 * preallocation=falloc`) read as zeros until written, so they are holes
 * to SEEK_DATA/SEEK_HOLE -- as on ext4 and XFS -- or a preallocated VM
 * image looks fully allocated to every sparse-aware copy (audit R22).
 *
 * Except where the page cache holds data for them. Calling DATA a hole
 * is the destructive direction: `cp --sparse` skips the range and the
 * copy loses it. So any cached folio over an uninit block makes that
 * block data -- even a clean one holding zeros (a needless copy, never a
 * lost one) -- and a tree whose runs overlap (damage; fsck) is answered
 * with every run treated as data, as before. A block converted by a
 * write is no longer uninit in the overlaid record we walk.
 */
#define CETRAFS_BLKS_PER_PAGE_SHIFT (PAGE_SHIFT - 12) /* CETRAFS_BLOCK_SIZE == 4096 */

/* First block in [from, end) whose page is in the page cache, or `end`. */
static noinline_for_stack u64 cetrafs_cached_first(struct address_space *m, u64 from, u64 end)
{
    pgoff_t idx = (pgoff_t) (from >> CETRAFS_BLKS_PER_PAGE_SHIFT);
    pgoff_t last = (pgoff_t) ((end - 1) >> CETRAFS_BLKS_PER_PAGE_SHIFT);
    struct folio_batch fb;
    u64 b = end;

    folio_batch_init(&fb);
    if (filemap_get_folios(m, &idx, last, &fb)) {
        b = max_t(u64, from, (u64) folio_pos(fb.folios[0]) / CETRAFS_BLOCK_SIZE);
        folio_batch_release(&fb);
    }
    return min(b, end);
}

/* First block in [from, end) whose page is NOT in the page cache, or `end`.
 * Walked by hand: page_cache_next_miss() returns 0 for "wrapped", which
 * is also the answer for a present page at index 0. */
static noinline_for_stack u64 cetrafs_cached_first_miss(struct address_space *m, u64 from, u64 end)
{
    pgoff_t idx = (pgoff_t) (from >> CETRAFS_BLKS_PER_PAGE_SHIFT);
    pgoff_t last = (pgoff_t) ((end - 1) >> CETRAFS_BLKS_PER_PAGE_SHIFT);
    pgoff_t want = idx;
    struct folio_batch fb;
    unsigned int n, i;

    folio_batch_init(&fb);
    while (want <= last && (n = filemap_get_folios(m, &idx, last, &fb))) {
        for (i = 0; i < n; i++) {
            struct folio *f = fb.folios[i];

            if (f->index > want)
                break; /* a gap before this folio */
            want = max_t(pgoff_t, want, f->index + folio_nr_pages(f));
        }
        folio_batch_release(&fb);
        if (i < n)
            break;
        cond_resched();
    }
    if (want > last)
        return end; /* every page in the range is cached */
    return min(max_t(u64, from, (u64) want << CETRAFS_BLKS_PER_PAGE_SHIFT), end);
}

/* First block in [from, end) in the pending set -- a buffered write's,
 * data though the tree still says preallocated (enum cetrafs_gb_mode)
 * -- or `end`. */
static u64 cetrafs_pending_first(struct inode *inode, u64 from, u64 end)
{
    u64 f, l;

    if (cetrafs_pending_next(inode, from, &f, &l))
        return end;
    return min_t(u64, f, end);
}

/* First block in [from, end) that is neither cached nor pending, or `end`. */
static u64 cetrafs_unwritten_first(struct address_space *m, u64 from, u64 end)
{
    u64 h = from;

    for (;;) {
        u32 prun;

        h = cetrafs_cached_first_miss(m, h, end);
        if (h >= end)
            return end;
        prun = cetrafs_pending_run(m->host, h);
        if (!prun)
            return h;
        h += prun; /* at least one: progress whatever the set says */
        cond_resched();
    }
}

/* Do any of the sorted runs overlap? (A damaged tree.) */
static bool cetrafs_runs_overlap(const struct cetrafs_ext_run *r, u32 n)
{
    u64 reach = 0;
    u32 i;

    for (i = 0; i < n; i++) {
        if (i && r[i].start < reach)
            return true;
        reach = max(reach, r[i].start + r[i].len);
    }
    return false;
}

/* First data block at or after `from`, over the sorted runs, or U64_MAX
 * if there is none. Disjoint and sorted, so the first answer is the
 * least; on overlapping runs `as_data` holds and the first run reaching
 * past `from` has the least start. */
static u64 cetrafs_next_data_block(struct address_space *m, const struct cetrafs_ext_run *r, u32 n, u64 from,
                                   bool as_data)
{
    u32 i;

    for (i = 0; i < n; i++) {
        u64 end = r[i].start + r[i].len, s, c;

        if (end <= from)
            continue; /* entirely behind us */
        s = max(r[i].start, from);
        if (!r[i].uninit || as_data)
            return s;
        c = min(cetrafs_cached_first(m, s, end), cetrafs_pending_first(m->host, s, end));
        if (c < end)
            return c;
        cond_resched();
    }
    return U64_MAX;
}

/* First hole block at or after `from`, over the sorted runs: one pass,
 * extending `from` across every run that covers it (runs may overlap on
 * a damaged tree, hence the max -- and `as_data`, so an uninit run's
 * cached tail is never skipped by an overlapping neighbour). */
static u64 cetrafs_next_hole_block(struct address_space *m, const struct cetrafs_ext_run *r, u32 n, u64 from,
                                   u64 nblocks, bool as_data)
{
    u32 i;

    for (i = 0; i < n && from < nblocks; i++) {
        u64 end = r[i].start + r[i].len;

        if (end <= from)
            continue; /* entirely behind us */
        if (r[i].start > from)
            break; /* a gap before the next run: `from` is the hole */
        if (r[i].uninit && !as_data) {
            u64 h = cetrafs_unwritten_first(m, from, end);

            if (h < end) {
                from = h; /* runs are disjoint: nothing else covers it */
                break;
            }
        }
        from = max(from, end);
        cond_resched();
    }
    return from < nblocks ? from : nblocks; /* EOF itself is the hole */
}

/*
 * The record and the map it names, read as one snapshot for SEEK_HOLE,
 * SEEK_DATA and FIEMAP (audit 2026-11-14 FD-4). Returns with
 * invalidate_lock held shared on success.
 *
 * The record must be read UNDER the lock: a convert that splits a full
 * leaf publishes a new root (a new leaf or interior under it) inside its
 * exclusive hold. A record read before the lock can name the old leaf,
 * which the convert has already shrunk, so the block it moved reads as
 * a hole. The lookup path is safe the same way (its tree-move sequence
 * re-runs). cetrafs_map_read_late restores the old order for the control
 * of tests/kernel/map_read_under_lock.sh.
 */
static bool cetrafs_map_read_late;
cetrafs_test_param(map_read_late, cetrafs_map_read_late, bool, 0644);
MODULE_PARM_DESC(map_read_late, "TEST ONLY: SEEK_HOLE/SEEK_DATA/FIEMAP read the record before taking invalidate_lock, as before FD-4");

static unsigned int cetrafs_map_read_pause_ms;
cetrafs_test_param(map_read_pause_ms, cetrafs_map_read_pause_ms, uint, 0644);
MODULE_PARM_DESC(map_read_pause_ms, "TEST ONLY: a SEEK_HOLE/SEEK_DATA/FIEMAP call sleeps this long between its record read and its walk");

static int cetrafs_map_snapshot_begin(struct inode *inode, cetrafs_inode_t *raw)
{
    struct address_space *m = inode->i_mapping;
    int ret;

    if (READ_ONCE(cetrafs_map_read_late)) {
        ret = cetrafs_read_raw_inode_overlaid(inode->i_sb, inode, raw); /* torn-read-safe vs a concurrent publish */
        if (ret)
            return ret;
        if (READ_ONCE(cetrafs_map_read_pause_ms))
            msleep(READ_ONCE(cetrafs_map_read_pause_ms));
        filemap_invalidate_lock_shared(m);
        return 0;
    }
    filemap_invalidate_lock_shared(m);
    ret = cetrafs_read_raw_inode_overlaid(inode->i_sb, inode, raw); /* torn-read-safe vs a concurrent publish */
    if (ret) {
        filemap_invalidate_unlock_shared(m);
        return ret;
    }
    if (READ_ONCE(cetrafs_map_read_pause_ms))
        msleep(READ_ONCE(cetrafs_map_read_pause_ms));
    return 0;
}

static loff_t cetrafs_seek_hole_data(struct file *file, loff_t offset, int whence)
{
    struct inode *inode = file->f_mapping->host;
    struct cetrafs_smap *m;
    cetrafs_inode_t raw;
    loff_t isize, ret;
    u64 iblock, found, nblocks, from;

    inode_lock_shared(inode);
    isize = i_size_read(inode);

    /* Both operations are undefined past EOF, and a negative offset is
     * never valid. ext4, tmpfs and xfs all answer -ENXIO here. */
    if (offset < 0 || offset >= isize) {
        inode_unlock_shared(inode);
        return -ENXIO;
    }

    /* The record and the leaves are read under invalidate_lock, shared
     * (cetrafs_map_snapshot_begin()); held across the walk too: it asks
     * the page cache about uninit blocks, which a concurrent convert
     * would change under it. */
    ret = cetrafs_map_snapshot_begin(inode, &raw);
    if (ret)
        goto out;

    iblock = (u64) offset / CETRAFS_BLOCK_SIZE;
    nblocks = ((u64) isize + CETRAFS_BLOCK_SIZE - 1) / CETRAFS_BLOCK_SIZE;

    /* One map, or windows of it from 'from' on: an answer at or past a
     * window's bound is not one (a run starting there may be missing),
     * so the search goes on from the bound -- strictly further each
     * time (cetrafs_smap_window()). */
    for (from = iblock;;) {
        u64 lim;

        ret = cetrafs_inode_sorted_runs(inode, &raw, from, &m);
        if (ret)
            break;
        lim = min(nblocks, m->bound);
        if (whence == SEEK_DATA) {
            found = cetrafs_next_data_block(inode->i_mapping, m->runs, m->n, from, m->overlap);
            if (found >= m->bound && m->bound < nblocks)
                goto next;
            if (found == U64_MAX || found >= nblocks)
                ret = -ENXIO; /* nothing but hole between here and EOF */
            else /* staying inside the block we were already in means the
                  * answer is the caller's own offset, not the block boundary
                  * below it */
                ret = (found == iblock) ? offset : (loff_t) (found * CETRAFS_BLOCK_SIZE);
        } else {
            found = cetrafs_next_hole_block(inode->i_mapping, m->runs, m->n, from, lim, m->overlap);
            if (found >= lim && lim < nblocks)
                goto next;
            ret = (found == iblock) ? offset : (loff_t) (found * CETRAFS_BLOCK_SIZE);
            if (ret > isize)
                ret = isize; /* EOF is a hole, but never report past it */
        }
        cetrafs_smap_put(m);
        break;
next:
        from = m->bound;
        cetrafs_smap_put(m);
        if (fatal_signal_pending(current)) {
            ret = -EINTR;
            break;
        }
    }
    filemap_invalidate_unlock_shared(inode->i_mapping);

out:
    inode_unlock_shared(inode);
    if (ret < 0)
        return ret;
    return vfs_setpos(file, ret, inode->i_sb->s_maxbytes);
}

/*
 * FS_IOC_FIEMAP.
 *
 * The other half of the sparse-file story. SEEK_HOLE/SEEK_DATA answers
 * what the copy tools ask; this answers what everything else asks --
 * `filefrag`, and anything wanting the layout rather than probing for
 * it. Without it this filesystem has a whole online defragmenter whose
 * work cannot be observed.
 *
 * Reuses the same accessor and the same unsorted-array rule as the seek
 * pair: cetrafs_leaf_array_insert() appends and merges only with the
 * last entry, so the array is in creation order. FIEMAP's contract is
 * that extents come back in increasing logical order, so the array is
 * sorted once (cetrafs_inode_sorted_runs()) and walked. It used to be
 * rescanned per emitted extent, under a comment calling that "O(n^2) on
 * at most 343 entries" -- true of a depth-1 tree, not of a depth-2 one,
 * which holds ~258k.
 */
int cetrafs_fiemap(struct inode *inode, struct fiemap_extent_info *fi, u64 start, u64 len)
{
    struct cetrafs_smap *m;
    cetrafs_inode_t raw;
    u64 cursor, end, from, pl = 0, pp = 0, pn = 0;
    u32 i, pf = 0;
    bool have = false, last = false, stop = false;
    int ret;

    if (cetrafs_sb_is_fenced(inode->i_sb))
        return -EIO;

    ret = fiemap_prep(inode, fi, start, &len, 0);
    if (ret)
        return ret;

    inode_lock_shared(inode);

    /*
     * In logical order (see cetrafs_inode_sorted_runs()): each step
     * emits the lowest run starting at or after the cursor, and a run
     * starting behind the cursor (an overlap on a damaged tree) is
     * skipped. An extent is emitted once the next one is known, so LAST
     * ("no extent begins after this one") is exact across windows.
     *
     * The leaf is read in place, and its writers edit it under
     * invalidate_lock (cetrafs_tree_lookup_unchecked()). Held only
     * while a map is fetched -- the record read again for each window:
     * the loop copies to user memory, which can fault on a mapping of
     * this file. A map is our own reference -- immutable, and freed only
     * when its last holder lets go -- so it needs no lock while it is
     * walked.
     */
    end = start + len;
    cursor = 0; /* lowest block not yet emitted */
    from = start / CETRAFS_BLOCK_SIZE;
    for (;;) {
        ret = cetrafs_map_snapshot_begin(inode, &raw);
        if (ret)
            break;
        ret = cetrafs_inode_sorted_runs(inode, &raw, from, &m);
        filemap_invalidate_unlock_shared(inode->i_mapping);
        if (ret)
            break;
        for (i = 0; i < m->n && !stop; i++) {
            const struct cetrafs_ext_run *r = &m->runs[i];
            u64 logical = r->start * CETRAFS_BLOCK_SIZE, blen = r->len * CETRAFS_BLOCK_SIZE;

            if (r->start < cursor)
                continue;
            cursor = r->start + r->len;
            cond_resched(); /* O(extents) per call */
            if (logical + blen <= start)
                continue;
            if (have) {
                ret = fiemap_fill_next_extent(fi, pl, pp, pn, pf);
                have = false;
                if (ret) {
                    stop = true;
                    break;
                }
            }
            if (logical >= end) {
                stop = true;
                break;
            }
            pl = logical;
            pp = r->phys * CETRAFS_BLOCK_SIZE;
            pn = blen;
            pf = 0;
            /* Preallocated and never written: the blocks are real and
             * mapped, the CONTENT is not there yet. */
            if (r->uninit && cetrafs_pending_first(inode, r->start, r->start + r->len) >= r->start + r->len)
                pf |= FIEMAP_EXTENT_UNWRITTEN; /* a pending block in it: report data, never a hole */
            have = true;
        }
        from = m->bound;
        cetrafs_smap_put(m);
        if (stop)
            break;
        if (from == U64_MAX) {
            last = true;
            break;
        }
        if (fatal_signal_pending(current)) {
            ret = -EINTR;
            break;
        }
    }
    if (!ret && have)
        ret = fiemap_fill_next_extent(fi, pl, pp, pn, pf | (last ? FIEMAP_EXTENT_LAST : 0));
    /* 1 means the caller's buffer is full: a complete answer for what it
     * asked for, not an error. */
    if (ret == 1)
        ret = 0;

    inode_unlock_shared(inode);
    return ret;
}

static loff_t cetrafs_llseek(struct file *file, loff_t offset, int whence)
{
    if ((whence == SEEK_DATA || whence == SEEK_HOLE) && cetrafs_sb_is_fenced(file_inode(file)->i_sb))
        return -EIO;
    if (whence == SEEK_DATA || whence == SEEK_HOLE)
        return cetrafs_seek_hole_data(file, offset, whence);
    return generic_file_llseek(file, offset, whence);
}

const struct address_space_operations cetrafs_aops = {
    .direct_IO = cetrafs_direct_IO,
    .read_folio = cetrafs_read_folio,
    .readahead = cetrafs_readahead,
    .writepages = cetrafs_writepages,
    .write_begin = cetrafs_write_begin,
    .write_end = generic_write_end,
    /*
     * These folios carry buffer heads, so migration must move the
     * buffers with them. Without it compaction takes a generic path
     * that does not expect attached private data. NULL when
     * CONFIG_MIGRATION is off, which is why it needs no #ifdef.
     */
    .migrate_folio = buffer_migrate_folio,
    /*
     * Required because these folios carry BUFFER HEADS (block_write_
     * begin / block_read_full_folio attach them). Without
     * .invalidate_folio, truncate_inode_pages_range() cancels the
     * FOLIO's dirty bit but leaves each attached buffer's own dirty bit
     * set, and try_to_free_buffers() refuses to free a dirty buffer --
     * so the discarded folio can never be reclaimed. Measured: 40 cycles
     * of dirtying 2 MB and truncating it away grew the buffer_head slab
     * by ~20100 objects (about one per block written) and they did not
     * come back at unmount.
     *
     * (.release_folio is deliberately NOT set: this kernel exports no
     * block_release_folio, and filemap_release_folio() already falls
     * back to try_to_free_buffers() when it is absent, which is exactly
     * what that helper does.)
     */
    .invalidate_folio = block_invalidate_folio,
    /*
     * MANDATORY, and its absence was a kernel NULL-pointer dereference
     * reachable by any user.
     *
     * folio_mark_dirty() calls a_ops->dirty_folio with no NULL check.
     * The write path never reached it -- block_write_begin/
     * generic_write_end dirty the folio themselves -- but a SHARED
     * WRITABLE MAPPING does: the first store into a clean mapped page
     * faults to filemap_page_mkwrite(), which calls folio_mark_dirty().
     * With this NULL that is a jump to address 0. Measured: an mmap of
     * a file, one assignment, and the kernel Oopsed with
     * "pc : 0x0" under filemap_page_mkwrite(), twice, leaving the
     * faulting tasks unkillable in exit_mmap().
     *
     * block_dirty_folio is the buffer-head variant, which is what this
     * address space needs -- its folios carry buffers, and the generic
     * filemap_dirty_folio() would not mark them dirty.
     *
     * .mmap has been advertised in cetrafs_file_ops since the beginning
     * and nothing ever tested it.
     */
    .dirty_folio = block_dirty_folio,
};

void cetrafs_tree_free_meta(struct inode *inode, const cetrafs_inode_t *raw);

/* TEST ONLY: the whole-map loops do not yield, as before audit
 * 2026-11-22 N-18 (tests/kernel/map_loops_yield.sh). */
static bool cetrafs_map_yield_off;
cetrafs_test_param(map_yield_off, cetrafs_map_yield_off, bool, 0644);
MODULE_PARM_DESC(map_yield_off, "TEST ONLY: loops over a flattened extent map never yield");
atomic64_t cetrafs_map_yields = ATOMIC64_INIT(0);

void __cetrafs_map_yield(void)
{
    if (READ_ONCE(cetrafs_map_yield_off))
        return;
    atomic64_inc(&cetrafs_map_yields);
    cond_resched();
}

/*
 * Free the data extents of an ALREADY-FETCHED list, then the tree's
 * own meta blocks.
 *
 * Split from the fetch deliberately. Evict's arbitration between two
 * evicts and the scrub is the record claim (cetrafs_free_inode_begin()),
 * and the frees follow it: the blocks first, then the number. A tree
 * found unreadable only after the claim would leave the blocks
 * allocated under a record the next file to take the number
 * overwrites -- a permanent, untraceable leak. So the list is fetched
 * BEFORE the claim, and a fetch that fails refuses the whole eviction
 * rather than half of it.
 */
void cetrafs_free_fetched_extents(struct inode *dir, const cetrafs_inode_t *raw, struct cetrafs_inode_extents *ex)
{
    struct super_block *sb = dir->i_sb;
    struct cetrafs_free_batch fb;
    u32 i;

    /* A large image is tens of thousands of extents: batched, so one queue
     * swap carries many of them when its owner is another node. */
    cetrafs_free_batch_init(&fb);
    for (i = 0; i < ex->entries; i++) {
        cetrafs_map_yield(i);
        cetrafs_free_data_extent_batched(sb, cetrafs_ee_pblk(&ex->arr[i]),
                                         cetrafs_ee_len(&ex->arr[i]), &fb);
    }
    cetrafs_free_batch_flush(sb, &fb);
    if (cetrafs_le16(raw->eh.eh_depth) != 0)
        cetrafs_tree_free_meta(dir, raw);
}

/* TEST ONLY: hold a walk between its leaf read and its store, so a suite
 * can drop the cache there (tests/kernel/ext_cache_fill_fenced.sh). */
static unsigned int cetrafs_ext_fill_stall_ms;
cetrafs_test_param(ext_fill_stall_ms, cetrafs_ext_fill_stall_ms, uint, 0644);
MODULE_PARM_DESC(ext_fill_stall_ms, "TEST ONLY: pause an extent walk between its leaf read and its cache store");

/*
 * Remember an extent a walk just resolved, so the next block of the same
 * write does not walk again.
 *
 * A PREALLOCATED extent is deliberately never remembered. Its uninit
 * flag is cleared by a split that rewrites a LEAF block while leaving
 * the record's depth, entry count and block count untouched -- the three
 * fields the entry is keyed on -- so a remembered uninit extent is the
 * one case the key cannot invalidate. Getting that wrong in either
 * direction is serious (serving a preallocated block as data hands the
 * reader a deleted file's contents), and preallocated extents are rare
 * enough that skipping them costs nothing.
 */
static void cetrafs_tree_remember(struct inode *inode, const cetrafs_inode_t *raw, const struct cetrafs_ext_span *span,
                                  u32 gen)
{
    if (span->uninit || !span->len)
        return;
    if (unlikely(cetrafs_ext_fill_stall_ms)) {
        pr_info("ino=%llu: TEST pause of %ums before an extent-cache store\n", (unsigned long long) inode->i_ino,
                cetrafs_ext_fill_stall_ms);
        msleep(cetrafs_ext_fill_stall_ms);
    }
    cetrafs_inode_ext_cache_store(inode, raw, span->block, span->len, span->lba, false, gen);
}

/*
 * In a leaf array (inline or external), find iblock's physical LBA, and report how many blocks of the covering
 * extent follow it CONTIGUOUSLY (*out_run, always >= 1 on a hit).
 *
 * The run is what lets cetrafs_get_block() answer a multi-block mapping
 * instead of one block at a time. map_bh() hard-sets b_size to a single
 * block, so without this every caller has to come back per 4 KiB -- for
 * O_DIRECT, which has no page cache to amortise it, that is one callback
 * per block of the whole request even when the file is a single extent.
 *
 * Only WITHIN one extent: the arrays are append-only and unordered at
 * every depth, so two extents that happen to be physically adjacent are
 * not necessarily adjacent in the array, and finding that out would cost
 * a scan per lookup. One extent's worth is the cheap, always-correct
 * answer, and a contiguous file is one extent anyway.
 */
static bool cetrafs_leaf_array_lookup(const cetrafs_extent_t *arr,
                                      u32 entries,
                                      u64 iblock,
                                      u64 *out_lba,
                                      u32 *out_run,
                                      bool *out_uninit,
                                      struct cetrafs_ext_span *out_span)
{
    u16 i;

    for (i = 0; i < entries; i++) {
        u32 len = cetrafs_ee_len(&arr[i]);
        u64 eb = cetrafs_ee_lblk(&arr[i]);

        if (iblock >= eb && iblock < (u64) eb + len) {
            u64 base = cetrafs_ee_pblk(&arr[i]);

            *out_lba = base + (iblock - eb);
            if (out_run)
                *out_run = cetrafs_run_left(eb, len, iblock);
            if (out_uninit)
                *out_uninit = cetrafs_ee_uninit(&arr[i]);
            /* The WHOLE extent, not just the tail from iblock: that is
             * what lets the caller remember it and answer the blocks
             * BEFORE iblock too, which a backwards or strided walk
             * asks for. */
            if (out_span) {
                out_span->block = eb;
                out_span->len = len;
                out_span->lba = base;
                out_span->uninit = cetrafs_ee_uninit(&arr[i]);
            }
            return true;
        }
    }
    return false;
}

/* The LBA right after a leaf array's last entry -- i.e. the block that
 * would let cetrafs_leaf_array_insert() below merge instead of appending
 * a new extent, if the next allocation lands exactly there. 0 ("no
 * preference") when the array is empty, since LBA 0 is always the
 * superblock and never a valid data block -- callers pass this straight
 * to cetrafs_alloc_data_block_near(), which treats 0 the same way. */
static u64 cetrafs_leaf_array_next_contig_lba(const cetrafs_extent_t *arr, u16 entries)
{
    const cetrafs_extent_t *last;
    u32 len;

    if (entries == 0)
        return 0;

    last = &arr[entries - 1];
    len = cetrafs_ee_len(last);
    return cetrafs_ee_pblk(last) + len;
}

/* Record a newly allocated block covering 'iblock' in a leaf array (inline
 * or external), merging it into the last entry if it lands immediately
 * after it both logically and physically, else appending a new entry.
 * Returns 0, or -ENOSPC if the array is full and the last entry can't be
 * extended. */
static int
cetrafs_leaf_array_insert(cetrafs_extent_t *arr, __le16 *entries, u16 max, u64 iblock, u64 lba, u32 count, bool uninit);

/* Preallocated blocks a split could not keep -- the give-back. Every
 * split now grows the tree instead, so this moves only when that growth
 * itself fails (cetrafs_tree_convert_append()). It reached hundreds per
 * write on a shared LUN, one free_data_block() each. */
atomic64_t cetrafs_giveback_blocks = ATOMIC64_INIT(0);

/* Converts that met a FULL leaf and grew the tree instead: the evidence
 * that a test splitting preallocated extents reached that path at all. */
atomic64_t cetrafs_convert_leaf_full = ATOMIC64_INIT(0);

/*
 * Find the WRITTEN extents a just-converted run [iblock, +count) at 'lba'
 * would continue: 'pred' ends exactly where it starts, 'succ' starts
 * exactly where it ends, both logically AND physically. -1 = none.
 *
 * cetrafs_leaf_array_insert() merges only into the LAST entry, which is
 * right for a file written in order. A preallocated range converted out
 * of order -- O_DIRECT completions arrive in any order, sixteen 1 MiB
 * writes into one hole at a time -- left every piece its own extent:
 * a sequential fill of a 256 MiB hole ended at 232 extents where the
 * buffered path left 1, and the later overwrites paid for it.
 */
static void cetrafs_leaf_array_neighbours(const cetrafs_extent_t *arr,
                                          u16 n,
                                          u64 iblock,
                                          u64 lba,
                                          u32 count,
                                          int *pred,
                                          int *succ)
{
    u16 j;

    *pred = -1;
    *succ = -1;
    for (j = 0; j < n; j++) {
        u64 eb = cetrafs_ee_lblk(&arr[j]);
        u32 len = cetrafs_ee_len(&arr[j]);
        u64 phys = cetrafs_ee_pblk(&arr[j]);

        if (cetrafs_ee_uninit(&arr[j]) || !len)
            continue;
        if ((u64) eb + len == iblock && phys + len == lba && (u64) len + count <= CETRAFS_EXT_LEN_MASK)
            *pred = j;
        else if ((u64) iblock + count == eb && lba + count == phys && (u64) len + count <= CETRAFS_EXT_LEN_MASK)
            *succ = j;
    }
}

/*
 * Record the converted run by growing a neighbour instead of adding an
 * entry: no slot needed, nothing leaves this leaf. Returns false (array
 * untouched) when there is no neighbour to grow.
 */
static bool cetrafs_leaf_array_coalesce(cetrafs_extent_t *arr, u16 *np, u64 iblock, u64 lba, u32 count)
{
    int p, q;

    cetrafs_leaf_array_neighbours(arr, *np, iblock, lba, count, &p, &q);
    if (p >= 0) {
        u32 plen = cetrafs_ee_len(&arr[p]) + count;

        if (q >= 0 && (u64) plen + cetrafs_ee_len(&arr[q]) <= CETRAFS_EXT_LEN_MASK) {
            /* Bridges the two: one extent, and the successor's slot goes.
             * The array is unordered, so the last entry fills the gap. */
            plen += cetrafs_ee_len(&arr[q]);
            cetrafs_ee_set_len(&arr[p], plen, false);
            arr[q] = arr[*np - 1];
            (*np)--;
            return true;
        }
        cetrafs_ee_set_len(&arr[p], plen, false);
        return true;
    }
    if (q >= 0) {
        cetrafs_ee_set_lblk(&arr[q], iblock);
        cetrafs_ee_set_len(&arr[q], cetrafs_ee_len(&arr[q]) + count, false);
        cetrafs_ee_set_pblk(&arr[q], lba);
        return true;
    }
    return false;
}

/* TEST ONLY: shrink a full leaf before the append's blocks are reserved,
 * as before audit 2026-11-14 FD-1 -- the control of
 * tests/kernel/convert_append_nospc.sh. */
static bool cetrafs_tree_resv_off;
cetrafs_test_param(tree_resv_off, cetrafs_tree_resv_off, bool, 0644);
MODULE_PARM_DESC(tree_resv_off, "TEST ONLY: a convert shrinks a full leaf without reserving the append's blocks");

/* A preallocated remainder a full leaf could not keep: the caller
 * appends it through the tree as an uninit extent. len 0 = none. */
struct cetrafs_convert_tail {
    u64 block;
    u64 lba;
    u32 len;
    bool may_append; /* the tree blocks for an append are reserved */
    struct inode *ino; /* the file being converted: a damaged extent marks it */
};

/*
 * Convert the single block 'iblock' of a PREALLOCATED (uninit) extent to
 * initialised, in one leaf array.
 *
 * fallocate(ALLOCATE) reserves blocks whose contents are undefined; the
 * first write to one of them must mark exactly that block initialised
 * and leave the rest preallocated. That means splitting the extent.
 *
 * The naive split is a disaster: one write per block turns a 1 GiB
 * preallocated extent into a quarter-million extents. What saves it is
 * that cetrafs_leaf_array_insert() merges into the LAST entry, so a
 * SEQUENTIAL write collapses -- shrink the uninit extent from the front
 * and append the initialised block, and the appended block merges into
 * the initialised extent the previous write left behind. A full
 * sequential overwrite of a preallocated file therefore ends at exactly
 * two entries, [initialised][preallocated remainder], however long it
 * is. Random writes genuinely do fragment; that is inherent.
 *
 * Three shapes, by where the block sits in the extent:
 *   front  shrink it forward (ee_block++, phys++, len--), drop at len 0
 *   back   shrink it (len--)
 *   middle keep the head, append the tail as a second uninit extent
 * then append the block itself as initialised.
 *
 * Needs up to 2 free slots (middle case). Without them it returns a
 * positive signal, never an errno: CETRAFS_CONVERT_NEED_ROOM before
 * anything is modified (the caller reserves the append's blocks and asks
 * again), or CETRAFS_CONVERT_APPEND once it has shrunk the extent in
 * place and the caller must append the block through the tree. -ENOENT:
 * 'iblock' is in no preallocated extent here.
 */
static int cetrafs_leaf_array_convert(struct super_block *sb,
                                      cetrafs_extent_t *arr,
                                      __le16 *entries,
                                      u16 max,
                                      u64 iblock,
                                      u64 lba,
                                      u32 want,
                                      u32 *done,
                                      struct cetrafs_convert_tail *tail_out)
{
    const cetrafs_superblock_t *raw_sb = cetrafs_sb_raw(sb);
    u16 n = cetrafs_le16(*entries), i;
    u64 total_blocks;

    if (n > max || !raw_sb)
        return -EIO;
    total_blocks = le64_to_cpu(raw_sb->total_blocks);

    for (i = 0; i < n; i++) {
        u32 len = cetrafs_ee_len(&arr[i]);
        u64 eb = cetrafs_ee_lblk(&arr[i]);
        u32 count;
        u64 phys = cetrafs_ee_pblk(&arr[i]);
        bool middle, in_place;

        if (!cetrafs_ee_uninit(&arr[i]) || iblock < eb || iblock >= (u64) eb + len)
            continue;

        /*
         * A corrupt-but-checksum-VALID extent, the same class
         * cetrafs_leaf_array_insert() guards eh_entries against. The
         * fields fuzzer restamps the CRC, so the record passes every
         * integrity check and still says len = 1302593496 on a 560 MiB
         * image -- and the tail release below then calls
         * cetrafs_free_data_block() 1.3 BILLION times, which is the "op
         * hang" that fuzz mount-fields reported (iter121, seed
         * 68728367). The loop is bounded by a number the device cannot
         * back, so bound it by the device.
         *
         * Checked here rather than at the free: an extent whose range
         * does not fit the volume is garbage whichever branch we take,
         * and splitting it would publish that garbage.
         */
        /* Past the end THIS node knows of is first a question for the
         * layout: a peer may have grown the volume and allocated there
         * (cetrafs_sb_layout_refresh()). */
        if (len && phys + len > total_blocks) {
            int r = cetrafs_sb_layout_refresh(sb);

            if (r < 0 && (u64) eb + len <= CETRAFS_MAX_FILE_BLOCKS) {
                /* Cannot tell (GROWFS-LIVE-REVIEW H2): refused, not marked. */
                pr_warn_ratelimited("extent [block %llu +%u] at lba %llu lies past this node's layout, which it "
                                    "cannot bring up to date (%d) -- refusing it, marking nothing\n",
                                    eb, len, (unsigned long long) phys, r);
                return -EIO;
            }
            if (r == 1) {
                raw_sb = cetrafs_sb_raw(sb);
                total_blocks = le64_to_cpu(raw_sb->total_blocks);
            }
        }
        if (len == 0 || (u64) eb + len > CETRAFS_MAX_FILE_BLOCKS || phys + len > total_blocks) {
            pr_err_ratelimited("extent [block %llu +%u] at lba %llu does not fit the volume (%llu blocks) -- corrupt\n",
                               eb, len, (unsigned long long) phys, (unsigned long long) total_blocks);
            /* The inode, not the volume: its later writes are refused
             * (the write gate reads the mark), as for every other damaged
             * extent. A volume-only mark let the same file keep appending
             * through its damaged map (audit FD-9). */
            cetrafs_sb_corrupt_inode(tail_out->ino);
            return -EUCLEAN;
        }

        /*
         * Convert the whole RUN the caller asked for, not one block.
         *
         * One block at a time meant a 1 MiB guest write became 256
         * get_block calls, each walking the tree and re-reading the
         * inode record: measured on a shared LUN at 23281
         * get_block calls for 90 MB in ten seconds -- 9 MB/s, against
         * 480 MB/s for the same writes once the blocks were already
         * converted. That gap is why a VM's throughput looked random:
         * it depended entirely on whether the region had been written
         * before.
         */
        count = (u32) min_t(u64, want, (u64) eb + len - iblock);
        if (!count)
            count = 1;

        middle = (iblock > eb) && ((u64) iblock + count < (u64) eb + len);
        /* Needs no slot at all: the whole extent converts in place, or
         * an edge converts into a written neighbour that just grows. */
        {
            int p, q;

            cetrafs_leaf_array_neighbours(arr, n, iblock, lba, count, &p, &q);
            in_place = !middle && (count == len || p >= 0 || q >= 0);
        }

        /*
         * Room check BEFORE any mutation.
         *
         * A FULL leaf used to fail here with -ENOSPC, silently. That is
         * the whole "VM pauses on nospace with terabytes free" bug: a
         * qcow2 preallocated by fallocate() is made of UNINIT extents,
         * every guest write into one has to split it, a split needs a
         * free slot, and once that leaf's array filled there was none.
         * Nothing grew the tree and nothing logged it. Found: by
         * kretprobe, after the allocator had been exonerated twice
         * over. What happens now is below.
         */
        if (n + 1 > max && !in_place) {
            /*
             * Leaf full. Earlier this failed the write outright with a
             * silent -ENOSPC (the VM-pauses-on-nospace bug), and then
             * briefly "solved" it by releasing every preallocated block
             * around the written one -- which kept the leaf full, so
             * EVERY later write took the same path, freeing blocks and
             * rewriting the entry. The guest went from stopped to
             * unusably slow.
             *
             * The leaf being full is not a reason to destroy the
             * preallocation; it is a reason to GROW THE TREE. Shrink
             * this extent in place so it no longer covers iblock --
             * that needs no slot and cannot fail -- and hand the
             * converted block back to the caller to append through the
             * tree, where a new leaf gets allocated as normal.
             */
            u32 head = cetrafs_run_off(eb, len, iblock);
            u32 tail;

            /* Rare path (leaf full). Stay single-block here: the run
             * optimisation below is what carries the common case, and
             * the append this hands back converts one block. */
            count = 1;
            tail = len - head - 1;
            /* Every branch below but the first appends through the tree:
             * its blocks reserved before anything here is touched. */
            if (len != 1 && !tail_out->may_append && !READ_ONCE(cetrafs_tree_resv_off))
                return CETRAFS_CONVERT_NEED_ROOM;
            atomic64_inc(&cetrafs_convert_leaf_full);

            if (len == 1) {
                /* The extent was only this block: dropping it FREES a
                 * slot, so the ordinary insert below fits after all.
                 * The array is unordered, so the last entry fills the
                 * gap. */
                arr[i] = arr[n - 1];
                *entries = cetrafs_cpu_to_le16(--n);
                *done = 1;
                return cetrafs_leaf_array_insert(arr, entries, max, iblock, lba, 1, /*uninit=*/false);
            }
            if (head == 0) {
                cetrafs_ee_set_lblk(&arr[i], eb + 1);
                cetrafs_ee_set_len(&arr[i], len - 1, true);
                cetrafs_ee_set_pblk(&arr[i], phys + 1);
            } else if (tail == 0) {
                cetrafs_ee_set_len(&arr[i], head, true);
            } else {
                /* Split in the middle with no slot for the tail: keep
                 * the head here and hand the tail to the caller, which
                 * appends it through the tree as a second uninit extent
                 * next to the converted block.
                 *
                 * This used to free the tail: the rest of the
                 * preallocation -- 24571 blocks of a 96 MiB file in
                 * write_path_cost.sh -- became a hole, so a VM image
                 * could later hit ENOSPC on space it had reserved. */
                cetrafs_ee_set_len(&arr[i], head, true);
                tail_out->block = iblock + 1;
                tail_out->lba = phys + head + 1;
                tail_out->len = tail;
            }
            /* Leaf updated and the slot requirement is gone; the caller
             * appends the converted block through the tree. */
            *done = 1;
            return CETRAFS_CONVERT_APPEND;
        }

        if (middle) {
            u32 head = cetrafs_run_off(eb, len, iblock);

            if (n + 2 > max && !tail_out->may_append && !READ_ONCE(cetrafs_tree_resv_off))
                return CETRAFS_CONVERT_NEED_ROOM; /* the append below, reserved first */
            cetrafs_ee_set_len(&arr[i], head, true);

            if (n + 2 <= max) {
                cetrafs_ee_set_lblk(&arr[n], iblock + count);
                cetrafs_ee_set_len(&arr[n], len - head - count, true);
                cetrafs_ee_set_pblk(&arr[n], phys + head + count);
                *entries = cetrafs_cpu_to_le16(++n);
            } else {
                /*
                 * One slot free (a full leaf was handled above), and a
                 * middle split wants two. Put the
                 * TAIL in it and send the CONVERTED block through the
                 * tree, where a new leaf is allocated as normal --
                 * nothing is given back and no block is freed.
                 *
                 * This used to release the tail instead, one
                 * cetrafs_free_data_block() per block, up to ~200 of
                 * them per write, each a BG lookup and a bitmap or
                 * foreign-queue update. On a shared LUN that
                 * was ~55 ms per split with the log full of "extent
                 * leaf full splitting a preallocated extent", and it
                 * never stopped, because giving the tail back does
                 * nothing to free the SLOT the next split needs.
                 *
                 * Single-block, like the leaf-full branch above: the
                 * caller appends exactly ONE block
                 * (cetrafs_tree_convert_append()). This used to keep
                 * the run's count, report all of it done, and append
                 * one -- an O_DIRECT completion converts a whole run at
                 * once, and every block of it after the first ended up
                 * in no extent: its data on the device, the file
                 * reading zeros there (tests/kernel/dio_convert_split.sh).
                 * The rest of the run is left in the tail, still
                 * preallocated, for the caller's next call.
                 */
                count = 1;
                cetrafs_ee_set_lblk(&arr[n], iblock + count);
                cetrafs_ee_set_len(&arr[n], len - head - count, true);
                cetrafs_ee_set_pblk(&arr[n], phys + head + count);
                *entries = cetrafs_cpu_to_le16(++n);
                *done = count;
                return CETRAFS_CONVERT_APPEND;
            }
        } else if (iblock == eb) {
            int p, q;

            cetrafs_leaf_array_neighbours(arr, n, iblock, lba, count, &p, &q);
            if (len == count && p < 0 && q < 0) {
                /* The whole extent, and no written neighbour to grow:
                 * flip the flag where it stands. Dropping it and
                 * appending the written run moved the last entry into
                 * its slot -- and a buffered write converts every
                 * extent it made this way at the next fsync or close,
                 * so a file written in order came out of it scrambled,
                 * which the defrag mover reads as holes and declines. */
                cetrafs_ee_set_len(&arr[i], len, false);
                *done = count;
                return 0;
            }
            if (len == count) {
                /* The run covered the whole extent: drop it. The array
                 * is unordered, so the last entry fills the gap. */
                if (unlikely(READ_ONCE(cetrafs_leaf_drop_copy_stall_ms)) && i != n - 1) {
                    /* TEST ONLY: the copy is several stores; hold it
                     * half done (tests/kernel/leaf_torn_lookup.sh). */
                    cetrafs_ee_set_lblk(&arr[i], cetrafs_ee_lblk(&arr[n - 1]));
                    cetrafs_ee_set_len(&arr[i], cetrafs_ee_len(&arr[n - 1]), cetrafs_ee_uninit(&arr[n - 1]));
                    msleep(READ_ONCE(cetrafs_leaf_drop_copy_stall_ms));
                }
                arr[i] = arr[n - 1];
                *entries = cetrafs_cpu_to_le16(--n);
            } else {
                cetrafs_ee_set_lblk(&arr[i], eb + count);
                cetrafs_ee_set_len(&arr[i], len - count, true);
                if (unlikely(READ_ONCE(cetrafs_leaf_front_shrink_stall_ms))) {
                    /* TEST ONLY: the entry is half moved -- see the parameter. */
                    msleep(READ_ONCE(cetrafs_leaf_front_shrink_stall_ms));
                }
                cetrafs_ee_set_pblk(&arr[i], phys + count);
            }
        } else {
            cetrafs_ee_set_len(&arr[i], len - count, true);
        }

        *done = count;
        if (cetrafs_leaf_array_coalesce(arr, &n, iblock, lba, count)) {
            *entries = cetrafs_cpu_to_le16(n);
            return 0;
        }
        /* in_place promised no slot was needed; the neighbour it saw is
         * judged on content the shrink above does not touch, so it must
         * still be there. If not, the array is already edited and has no
         * room: say so loudly rather than let the insert fail quietly. */
        WARN_ON_ONCE(in_place && count != len && n >= max);
        return cetrafs_leaf_array_insert(arr, entries, max, iblock, lba, count, /*uninit=*/false);
    }

    return -ENOENT; /* not covered by a preallocated extent here */
}

/*
 * Append one block at 'iblock' -> 'lba', merging into the last entry
 * when it is physically and logically contiguous.
 *
 * 'uninit' marks the new entry as PREALLOCATED-BUT-NEVER-WRITTEN
 * (fallocate(ALLOCATE)): the blocks are owned and on the bitmap, but
 * their contents are undefined and must read as zeroes.
 *
 * The merge must not cross that boundary IN EITHER DIRECTION, and that
 * is the whole reason this takes a flag. Folding an initialised block
 * into a preallocated extent would silently declare never-written
 * blocks initialised, and a reader would get whatever the previous
 * owner of those blocks left there -- a data leak, not merely stale
 * content. Folding the other way would lose real data behind a
 * reads-as-zero extent. Only like merges with like.
 */
static int
cetrafs_leaf_array_insert(cetrafs_extent_t *arr, __le16 *entries, u16 max, u64 iblock, u64 lba, u32 count, bool uninit)
{
    u16 n = cetrafs_le16(*entries);

    if (!count)
        return -EINVAL;

    /* A corrupt-but-checksum-valid eh_entries far past the array capacity
     * (a stage-2 fuzz finding: a restamped inode with eh_entries=65535)
     * must be rejected BEFORE arr[n-1] below -- that merge read is an
     * out-of-bounds access that Oopsed the kernel, and because the Oops
     * unwound cetrafs_write_begin() without releasing its folio lock, the
     * next umount's evict_inode hung forever in truncate_inode_pages
     * waiting on that folio (an unkillable D-state wedge needing a reboot).
     * n can never legitimately exceed the array capacity; returning an
     * error here lets block_write_begin() unlock the folio normally. */
    if (n > max)
        return -EIO;

    if (n > 0) {
        cetrafs_extent_t *last = &arr[n - 1];
        u32 len = cetrafs_ee_len(last);
        u64 last_phys = cetrafs_ee_pblk(last);

        if ((u64) cetrafs_ee_lblk(last) + len == iblock && last_phys + len == lba &&
            (u64) len + count <= CETRAFS_EXT_LEN_MASK && cetrafs_ee_uninit(last) == (int) uninit) {
            cetrafs_ee_set_len(last, len + count, uninit);
            return 0;
        }
    }

    if (n >= max)
        return -ENOSPC;

    cetrafs_ee_set_lblk(&arr[n], iblock);
    cetrafs_ee_set_len(&arr[n], count, uninit);
    cetrafs_ee_set_pblk(&arr[n], lba);
    *entries = cetrafs_cpu_to_le16(n + 1);
    return 0;
}

/*
 * Drop every block at or past logical offset 'new_block_count' from a leaf
 * array (inline or external), freeing their physical blocks and trimming
 * (or dropping) the entries that covered them. The mirror of
 * cetrafs_leaf_array_insert(), used by truncate's shrink path. Returns the
 * number of entries left in the array, and reports the number of physical
 * blocks freed via *out_freed.
 */
/*
 * 'do_free' splits this into its two jobs, which must happen on
 * opposite sides of publishing the new map.
 *
 * It used to do both at once: rewrite the array AND hand the dropped
 * blocks back to the allocator. But the array it rewrites only becomes
 * durable when its record (or its leaf) is written, several steps later
 * -- and if that write fails, the on-disk map still names blocks the
 * allocator has already taken back and can hand to another file.
 * Measured with fail_extent_record_write: fsck reported "block 1102 is
 * referenced by an inode but marked FREE -- it can be handed out
 * again". P15's rule, which fixed exactly this for the punch-split
 * case, applies to the whole path: an operation that can fail must not
 * free anything before it knows it will succeed.
 *
 * So callers run it once with do_free = false to produce the new array,
 * publish that, and then run it again with do_free = true over a COPY
 * of the old array to do the freeing.
 */
static u32 cetrafs_leaf_array_trim(struct super_block *sb,
                                   cetrafs_extent_t *arr,
                                   u32 entries,
                                   u64 new_block_count,
                                   u32 *out_freed,
                                   bool do_free)
{
    struct cetrafs_free_batch fb;
    u32 i, kept = 0;
    u32 freed = 0;

    cetrafs_free_batch_init(&fb);
    for (i = 0; i < entries; i++) {
        u32 len = cetrafs_ee_len(&arr[i]);

        if ((i & 4095) == 4095)
            cond_resched(); /* a flattened depth-3 tree: up to ~65M entries (rule 14) */
        /* Same rule as the punch's splits: a trimmed PREALLOCATED
         * extent stays preallocated. */
        int uninit_entry = cetrafs_ee_uninit(&arr[i]);
        u64 start = cetrafs_ee_lblk(&arr[i]);
        u64 end = start + len; /* exclusive */
        u64 phys = cetrafs_ee_pblk(&arr[i]);

        if (start >= new_block_count) {
            if (do_free)
                cetrafs_free_data_extent_batched(sb, phys, len, &fb);
            freed += len;
            continue; /* drop the entry entirely */
        }

        if (end > new_block_count) {
            u32 new_len = (u32) (new_block_count - start);

            if (do_free)
                cetrafs_free_data_extent_batched(sb, phys + new_len, len - new_len, &fb);
            freed += len - new_len;
            cetrafs_ee_set_len(&arr[i], new_len, uninit_entry);
        }

        if (kept != i)
            arr[kept] = arr[i];
        kept++;
    }
    /* The frees of this trim, queued before its caller's frees_end(). */
    cetrafs_free_batch_flush(sb, &fb);

    *out_freed = freed;
    return kept;
}

/*
 * Remove the logical block range [start_block, end_block) from a leaf
 * array (inline or external) -- the FALLOCATE_FL_PUNCH_HOLE counterpart
 * to cetrafs_leaf_array_trim() above, which only ever drops/shrinks from
 * the *tail*. An arbitrary interior range instead needs three cases per
 * overlapping entry, not just one: the hole can eat an entry's front
 * (shrink forward, like trim's boundary case), eat its back (shrink
 * backward, identical to trim), or land entirely inside it -- which
 * *splits* one entry into two (front remnant + tail remnant), the one
 * case trim() never has to handle since it only ever touches the last
 * entries in logical order. Splitting can grow the array, so this can
 * fail with -ENOSPC (same failure mode as cetrafs_leaf_array_insert())
 * if there's no room for the new tail entry -- left as-is rather than
 * worked around, matching this codebase's existing "fragmentation can
 * cost you -ENOSPC" posture instead of adding chained
 * leaf blocks just for this.
 */
/* See cetrafs_leaf_array_trim() for what 'do_free' is for.
 *
 * Counts are u32 here and in cetrafs_leaf_array_trim(), as they are in
 * struct cetrafs_inode_extents: both edit the FLATTENED map of a whole
 * file, and a depth-2 tree holds far more than 65535 extents. They took
 * u16 once, so a file with 65536 + k extents was edited as if it had k
 * and rebuilt from those -- every other extent dropped from the map, its
 * blocks leaked (tests/kernel/extent_count_u16.sh). */
static int cetrafs_leaf_array_punch(struct super_block *sb,
                                    cetrafs_extent_t *arr,
                                    u32 *entries,
                                    u32 max,
                                    u64 start_block,
                                    u64 end_block,
                                    u32 *out_freed,
                                    bool do_free)
{
    struct cetrafs_free_batch fb;
    u32 i, w, count = *entries;
    u32 freed = 0;
    u32 splits = 0;

    cetrafs_free_batch_init(&fb);

    /*
     * Dry run first: decide whether this punch can complete BEFORE a
     * single block is freed.
     *
     * The loop below frees an entry's overlapping blocks and only then
     * discovers, in the split case, that there is no room for the
     * split-off tail. Returning -ENOSPC there left the blocks freed on
     * disk, the array half-edited, and *entries / *out_freed never
     * written -- so the caller either published a half-edited array with
     * a stale entry count, or discarded the edit entirely and left the
     * on-disk leaf still referencing blocks the allocator had just taken
     * back. Both end the same way: one physical block reachable from two
     * files.
     *
     * An interior hole is the only case that grows the array, by exactly
     * one entry. Counting those up front costs one pass over at most a
     * few hundred in-memory entries and no I/O, and makes the whole
     * operation all-or-nothing -- which is also what lets the caller
     * safely abort its buffer update when this fails.
     */
    for (i = 0; i < count; i++) {
        u32 len = cetrafs_ee_len(&arr[i]);
        u64 estart = cetrafs_ee_lblk(&arr[i]);
        u64 eend = estart + len;
        u64 hs = max_t(u64, estart, start_block);
        u64 he = min_t(u64, eend, end_block);

        cetrafs_map_yield(i);
        if (hs >= he)
            continue;
        if (hs > estart && he < eend)
            splits++;
    }
    if ((u64) count + splits > max)
        return -ENOSPC; /* nothing freed, nothing changed */

    /*
     * One compaction pass: entries are read at i and kept at w <= i.
     * It used to memmove the whole remaining array for every dropped
     * entry, and the array is the FLATTENED tree -- up to ~258k entries
     * -- so punching a large range (a guest's TRIM of a VM image) was
     * O(dropped x n) of memmove under the exclusive invalidate_lock,
     * with no reschedule.
     */
    for (i = 0, w = 0; i < count; i++) {
        cetrafs_extent_t e = arr[i];
        u32 len = cetrafs_ee_len(&e);
        /*
         * Whether this entry is PREALLOCATED, carried through every
         * rewrite below. cetrafs_extent_pack_len() packs the flag into
         * the length's high bit, so passing 0 STRIPS it: punching part
         * of a fallocate(KEEP_SIZE) range used to turn the surviving
         * head/tail into ordinary data, and blocks that had never been
         * written stopped reading as zeros -- they served whatever
         * their previous owner had left in them.
         */
        int uninit_entry = cetrafs_ee_uninit(&e);
        u64 estart = cetrafs_ee_lblk(&e);
        u64 eend = estart + len; /* exclusive */
        u64 phys = cetrafs_ee_pblk(&e);
        u64 hs = max_t(u64, estart, start_block); /* [hs, he) is this entry's overlap with the hole */
        u64 he = min_t(u64, eend, end_block);

        cetrafs_map_yield(i);
        if (hs >= he) {
            arr[w++] = e; /* no overlap with the hole */
            continue;
        }

        if (do_free)
            cetrafs_free_data_extent_batched(sb, phys + (hs - estart), (u32) (he - hs), &fb);
        freed += (u32) (he - hs);

        if (hs == estart && he == eend) {
            /* hole covers the whole entry: drop it */
        } else if (hs == estart) {
            /* hole eats the front */
            cetrafs_ee_set_lblk(&e, he);
            cetrafs_ee_set_pblk(&e, phys + (he - estart));
            cetrafs_ee_set_len(&e, (u32) (eend - he), uninit_entry);
            arr[w++] = e;
        } else if (he == eend) {
            /* hole eats the back (same shape as _trim()'s own case) */
            cetrafs_ee_set_len(&e, (u32) (hs - estart), uninit_entry);
            arr[w++] = e;
        } else {
            /* hole lands entirely inside: split into front + tail */
            cetrafs_extent_t tail;

            cetrafs_ee_set_lblk(&tail, he);
            cetrafs_ee_set_pblk(&tail, phys + (he - estart));
            cetrafs_ee_set_len(&tail, (u32) (eend - he), uninit_entry);
            cetrafs_ee_set_len(&e, (u32) (hs - estart), uninit_entry);

            if (w < i) {
                /* An earlier drop left room: both fit at or below i. */
                arr[w++] = e;
                arr[w++] = tail;
                continue;
            }
            /* w == i: nothing dropped yet, so the array grows here. A
             * punch is one range, so on a sound tree at most one entry
             * can contain it -- this shift runs once, not per entry. */
            if (count >= max) {
                /* Unreachable: the dry run above already refused any
                 * punch that could get here. Kept as an assertion rather
                 * than deleted -- if it ever fires, the two loops have
                 * drifted apart and blocks have already been freed. The
                 * array is intact here (w == i: nothing compacted). */
                pr_err("punch: split would overflow the leaf after freeing %u block(s) -- dry run disagreed\n", freed);
                cetrafs_free_batch_flush(sb, &fb);
                *entries = count;
                *out_freed = freed;
                return -ENOSPC;
            }
            memmove(&arr[i + 2], &arr[i + 1], (count - i - 1) * sizeof(*arr));
            arr[i] = e;
            arr[i + 1] = tail;
            count++;
            i++; /* skip the newly inserted tail entry -- it can't overlap the hole */
            w = i + 1;
        }
    }
    count = w;
    /* The punch's frees, queued before its caller's frees_end(). */
    cetrafs_free_batch_flush(sb, &fb);

    *entries = count;
    *out_freed = freed;
    return 0;
}

/* ---------------------------------------------------------------------
 * v2 extent tree: inode root (4 inline slots) -> interior index blocks
 * -> leaf blocks -> extents. Depth 0 (inline <=4), depth 1 (one leaf),
 * depth 2 and 3 (one or two levels of interiors). Arrays are APPEND-ONLY
 * and unordered: a new block always has a higher logical offset, so it
 * always lands at the END -- the last leaf of the last path. That is what keeps growth a
 * single-block edit at any depth, and why lookups must scan everything.
 * ------------------------------------------------------------------- */

/* External extent-tree blocks written (new leaf or interior). Nonzero
 * means a file actually spilled out of its 4 inline slots -- which a
 * cost test must confirm before measuring anything about leaves, since
 * filefrag coalesces and cannot tell you. */
atomic64_t cetrafs_tree_blocks = ATOMIC64_INIT(0);

/*
 * Write a brand-new tree block at 'level' (0: a leaf of extents, else an
 * interior of index entries) holding the 'n' entries at 'ent'. The block
 * is claimed without reading (full overwrite), stamped, and journaled.
 * A count past the block's capacity is a bug in the caller, refused.
 */
static int cetrafs_write_new_node(struct super_block *sb, u64 lba, int level, const void *ent, u32 n)
{
    const u32 cap = cetrafs_tree_level_cap(level);
    const size_t esz = level ? sizeof(cetrafs_extent_idx_t) : sizeof(cetrafs_extent_t);
    struct buffer_head *bh;
    cetrafs_extent_hdr_t *hdr;
    int ret;

    if (WARN_ON_ONCE(n > cap || level < 0 || level > CETRAFS_EXT_MAX_DEPTH))
        return -EUCLEAN;
    atomic64_inc(&cetrafs_tree_blocks);
    bh = cetrafs_getblk_overwrite(sb, lba);
    if (!bh)
        return -EIO;
    memset(bh->b_data, 0, CETRAFS_BLOCK_SIZE);
    hdr = (cetrafs_extent_hdr_t *) bh->b_data;
    hdr->eh_magic = cetrafs_cpu_to_le16(CETRAFS_EXT_MAGIC);
    hdr->eh_depth = cetrafs_cpu_to_le16(level);
    hdr->eh_max = cetrafs_cpu_to_le16(cap);
    hdr->eh_entries = cetrafs_cpu_to_le16(n);
    memcpy(bh->b_data + sizeof(*hdr), ent, n * esz);
    cetrafs_blk_tail_stamp(bh, cetrafs_tree_level_magic(level));
    ret = cetrafs_journal_write_new_block(sb, bh);
    brelse(bh);
    return ret;
}

/* The logical range a leaf array actually covers. */
static void cetrafs_leaf_array_range(const cetrafs_extent_t *arr, u32 n, u64 *out_lo, u64 *out_hi)
{
    u64 lo = U64_MAX, hi = 0;
    u32 i;

    for (i = 0; i < n; i++) {
        u64 eb = cetrafs_ee_lblk(&arr[i]);
        u64 end = eb + cetrafs_ee_len(&arr[i]);

        /*
         * An end past the file's last block is a corrupt leaf, and it
         * becomes UNKNOWN (the 0 that means "read this child anyway"),
         * never a smaller number: a range that EXCLUDES an extent steers
         * the walk away from blocks that are really there. Through the
         * VFS this is unreachable -- s_maxbytes stops one block short.
         * (A range wider than a span holds is written unknown by
         * cetrafs_ei_set_range().)
         */
        if (end > CETRAFS_MAX_FILE_BLOCKS) {
            *out_lo = 0;
            *out_hi = 0; /* unknown: never skipped */
            return;
        }

        if (eb < lo)
            lo = eb;
        if (end > hi)
            hi = end;
    }
    if (lo == U64_MAX)
        lo = 0;
    *out_lo = lo;
    *out_hi = hi;
}

/*
 * An end of 0 (ei_span 0) means "I do not know this child's range, read it".
 * Always safe, never skips. Sites that genuinely know the range set it;
 * anything that does not can leave it unknown without being wrong --
 * which is the property that makes adding this bound to an append-only
 * tree tractable at all.
 */
static void cetrafs_idx_set(cetrafs_extent_idx_t *e, u64 block, u64 end, u64 lba)
{
    cetrafs_ei_init(e, block, end, lba);
}

/* Only entries that point at LEAVES carry a range, and the leaf appends
 * go to carries none (UNKNOWN): a range is given only to a leaf that has
 * stopped growing, or by a rebuild. A root entry points
 * at an interior, and keeping ITS range right means widening it at
 * every site that extends that interior -- new leaf, new interior,
 * bulk rebuild. Missing one skips a whole interior and LOSES DATA,
 * which is what the first version of this did: extent_tree_depth2 and
 * uninit_convert_full_leaf both read blocks back wrong. There are at
 * most four root entries, so an exact range there saves four reads
 * against a per-leaf win of dozens. Not worth the exposure: roots are
 * always UNKNOWN. */
/* Does this child possibly hold 'iblock'? Unknown range => yes. */
/* Test-only: ignore the range bound, restoring the pre-0x0007 walk that
 * read every child until it hit. The negative control for the
 * lookup-cost assertion -- with it set that assertion MUST fail, which
 * is the only thing proving it measures anything. */
static bool cetrafs_idx_range_ignore;
cetrafs_test_param(idx_range_ignore, cetrafs_idx_range_ignore, bool, 0644);
MODULE_PARM_DESC(idx_range_ignore, "TEST ONLY: ignore extent-index range bounds (restores the full scan)");

static bool cetrafs_idx_may_hold(const cetrafs_extent_idx_t *e, u64 iblock)
{
    u64 end = cetrafs_ei_end(e);

    if (cetrafs_idx_range_ignore || !end)
        return true;
    return iblock >= cetrafs_ei_lo(e) && iblock < end;
}

/* cetrafs_tree_lookup_unchecked()'s walk: one candidate child at a time
 * (CETRAFS_TW_ONE), the first leaf that maps the block stops it. */
struct cetrafs_lookup_ctx {
    u64 iblock;
    u64 *out_lba;
    u32 *out_run;
    bool *out_uninit;
    bool found;
    struct cetrafs_ext_span span;
    /* On a miss: no block of [iblock, hole_end) is mapped. Bounded by
     * the nearest extent after iblock in every leaf the walk read, and
     * by the start of every child it skipped as lying after iblock --
     * a child's range bounds everything under it, which is what makes
     * skipping it right at all. U64_MAX: nothing found after. */
    u64 hole_end;
};

/* The first block after 'iblock' an array maps, or U64_MAX. */
static u64 cetrafs_leaf_array_next_after(const cetrafs_extent_t *arr, u32 entries, u64 iblock)
{
    u64 next = U64_MAX;
    u32 i;

    for (i = 0; i < entries; i++) {
        u64 eb = cetrafs_ee_lblk(&arr[i]);

        if (eb > iblock && eb < next)
            next = eb;
    }
    return next;
}

/* THE point of ei_block_end: a child whose range excludes this block is
 * never read. Without it the walk read every leaf until it hit -- ~56 of
 * 113 on a fragmented VM image, per mapped block. */
static int cetrafs_lookup_want(struct cetrafs_tw *w, const cetrafs_extent_idx_t *ie, int level)
{
    struct cetrafs_lookup_ctx *c = w->ctx;

    if (cetrafs_idx_may_hold(ie, c->iblock))
        return CETRAFS_TW_DESCEND;
    /* Skipped: its range excludes iblock (may_hold says yes to an
     * unknown one). One that starts after it bounds the hole. */
    if (cetrafs_ei_lo(ie) > c->iblock && cetrafs_ei_lo(ie) < c->hole_end)
        c->hole_end = cetrafs_ei_lo(ie);
    return CETRAFS_TW_SKIP;
}

static int cetrafs_lookup_child(struct cetrafs_tw *w, const cetrafs_extent_idx_t *ie, int level)
{
    if (!level)
        cetrafs_lookup_stall(w->inode, ((const struct cetrafs_lookup_ctx *) w->ctx)->iblock); /* test-only */
    return CETRAFS_TW_DESCEND;
}

/* Under the leaf's buffer lock (the walk takes it). */
static int cetrafs_lookup_leaf(struct cetrafs_tw *w, const cetrafs_extent_t *arr, u32 n, u64 lba)
{
    struct cetrafs_lookup_ctx *c = w->ctx;

    c->found = cetrafs_leaf_array_lookup(arr, n, c->iblock, c->out_lba, c->out_run, c->out_uninit, &c->span);
    if (!c->found)
        c->hole_end = min(c->hole_end, cetrafs_leaf_array_next_after(arr, n, c->iblock));
    return c->found ? CETRAFS_TW_STOP : 0;
}

static const struct cetrafs_tw_ops cetrafs_lookup_ops = {
    .want = cetrafs_lookup_want,
    .child = cetrafs_lookup_child,
    .leaf = cetrafs_lookup_leaf,
};

/* Point query at any depth. Stops at the first match, so it never
 * flattens the whole tree (the full-scan readers do that).
 *
 * Leaf and index entries are read under the BUFFER lock. A cached tree
 * block is the same memory the extent-tree writers edit in place, under
 * the buffer lock (cetrafs_bh_begin_update()) and invalidate_lock --
 * and this runs from paths holding neither: writeback, an O_DIRECT
 * read, against a completion's or a fault's conversion. An entry is
 * several stores, and an unordered array is compacted by copying the
 * last entry over a dropped one, so an unlocked scan could match a
 * logical range against another extent's physical address and read or
 * WRITE the wrong blocks. The buffer lock, not invalidate_lock:
 * writeback can run inside a task already holding that one
 * (cetrafs_bh_read_lock()). */
static int cetrafs_tree_lookup_unchecked(struct inode *inode,
                                         const cetrafs_inode_t *raw,
                                         u64 iblock,
                                         u64 *out_lba,
                                         u32 *out_run,
                                         bool *out_uninit,
                                         bool *found,
                                         bool reader,
                                         u64 *out_hole_end,
                                         bool hole_cache)
{
    u32 egen;

    *found = false;
    if (out_hole_end)
        *out_hole_end = 0; /* unknown */
    if (out_uninit)
        *out_uninit = false;
    if (out_run)
        *out_run = 1;

    if (cetrafs_le16(raw->eh.eh_depth) == 0) {
        /* Inline extents live in the record the caller just read: the
         * scan is a handful of comparisons over at most 4 slots and
         * touches no block at all. Nothing to cache, and nothing a
         * cache could save. */
        u32 n = min_t(u16, cetrafs_le16(raw->eh.eh_entries), ARRAY_SIZE(raw->et.leaf));

        *found = cetrafs_leaf_array_lookup(raw->et.leaf, n, iblock, out_lba, out_run, out_uninit, NULL);
        if (!*found && out_hole_end)
            *out_hole_end = min_t(u64, cetrafs_leaf_array_next_after(raw->et.leaf, n, iblock),
                                  CETRAFS_MAX_FILE_BLOCKS);
        return 0;
    }

    /*
     * Spilled tree: try the remembered extent first.
     *
     * Gated on exactly the predicate cetrafs_read_tree_bh() uses to
     * decide a CACHED leaf may be trusted (cetrafs_tree_cache_trusted())
     * -- this entry was built out
     * of those leaves, so it must not outlive their trust. Where that
     * predicate is false every leaf read goes to the device anyway, and
     * answering from memory there would be the frozen-extent-tree bug
     * with extra steps.
     */
    if (cetrafs_tree_cache_trusted(inode, reader)) {
        u64 he = 0;

        if (cetrafs_inode_ext_cache_lookup_hole(inode, raw, iblock, out_lba, out_run, out_uninit,
                                                hole_cache && out_hole_end ? &he : NULL)) {
            if (he) { /* a remembered hole (readers only) */
                *out_hole_end = he;
                return 0;
            }
            *found = true;
            return 0;
        }
    }
    /* Sampled before the tree is read: a drop from here on refuses the
     * store below (class 41). */
    egen = cetrafs_inode_ext_cache_gen(inode);

    {
        struct cetrafs_lookup_ctx c = {iblock, out_lba, out_run, out_uninit, false, {0}, U64_MAX};
        struct cetrafs_tw w = {
            .ops = &cetrafs_lookup_ops,
            .inode = inode,
            .read = reader ? CETRAFS_TW_READER : CETRAFS_TW_WRITER,
            .flags = CETRAFS_TW_ONE,
            .ctx = &c,
        };
        int ret = cetrafs_tree_walk(&w, raw);

        if (ret < 0)
            return ret;
        if (c.found) {
            *found = true;
            cetrafs_tree_remember(inode, raw, &c.span, egen);
        } else if (out_hole_end) {
            *out_hole_end = min_t(u64, c.hole_end, CETRAFS_MAX_FILE_BLOCKS);
        }
    }
    return 0;
}

/* Does any extent of an array overlap [lo, hi)? */
static bool cetrafs_leaf_array_overlaps(const cetrafs_extent_t *arr, u16 entries, u64 lo, u64 hi)
{
    u16 i;

    for (i = 0; i < entries; i++) {
        u64 eb = cetrafs_ee_lblk(&arr[i]);

        if (eb < hi && eb + cetrafs_ee_len(&arr[i]) > lo)
            return true;
    }
    return false;
}

/* May an interior entry's leaf hold anything in [lo, hi)? */
static bool cetrafs_idx_may_overlap(const cetrafs_extent_idx_t *e, u64 lo, u64 hi)
{
    u64 end = cetrafs_ei_end(e);

    if (cetrafs_idx_range_ignore || !end)
        return true;
    return lo < end && hi > cetrafs_ei_lo(e);
}

/*
 * Is any block of [lo, hi) mapped (written or preallocated)? 1 yes, 0
 * no, <0 an error. For a writer holding invalidate_lock: the tree cannot
 * change under the walk. The leaves read are those whose recorded range
 * meets [lo, hi) -- for a unit, about the ones the point lookup of a
 * block in it already read.
 */
struct cetrafs_range_ctx {
    u64 lo, hi;
};

static int cetrafs_range_want(struct cetrafs_tw *w, const cetrafs_extent_idx_t *ie, int level)
{
    const struct cetrafs_range_ctx *r = w->ctx;

    return cetrafs_idx_may_overlap(ie, r->lo, r->hi) ? CETRAFS_TW_DESCEND : CETRAFS_TW_SKIP;
}

static int cetrafs_range_leaf(struct cetrafs_tw *w, const cetrafs_extent_t *arr, u32 n, u64 lba)
{
    const struct cetrafs_range_ctx *r = w->ctx;

    return cetrafs_leaf_array_overlaps(arr, n, r->lo, r->hi) ? CETRAFS_TW_STOP : 0;
}

static const struct cetrafs_tw_ops cetrafs_range_ops = {
    .want = cetrafs_range_want,
    .leaf = cetrafs_range_leaf,
};

static int cetrafs_tree_range_mapped(struct inode *inode, const cetrafs_inode_t *raw, u64 lo, u64 hi)
{
    struct cetrafs_range_ctx r = {.lo = lo, .hi = hi};
    struct cetrafs_tw w = {
        .ops = &cetrafs_range_ops,
        .inode = inode,
        .read = CETRAFS_TW_WRITER,
        .ctx = &r,
    };
    int ret = cetrafs_tree_walk(&w, raw);

    return ret == CETRAFS_TW_STOP ? 1 : ret;
}

/*
 * How long is the hole at 'lo', looking no further than 'hi'? The
 * first block of [lo, hi) that any extent maps, or 'hi' -- in one walk
 * over the leaves whose range meets the window. An extent that maps
 * 'lo' itself gives 'lo', a hole of none. For a writer holding
 * invalidate_lock: the tree cannot change under the walk.
 *
 * Every leaf that meets the window is read: the arrays are unordered,
 * so the nearest extent may sit in any of them. That is the cost of
 * the range walk above, paid once for a whole O_DIRECT request rather
 * than once per 4 KiB block of it.
 */
struct cetrafs_hole_ctx {
    u64 lo, hi, first;
};

static int cetrafs_hole_want(struct cetrafs_tw *w, const cetrafs_extent_idx_t *ie, int level)
{
    const struct cetrafs_hole_ctx *h = w->ctx;

    return cetrafs_idx_may_overlap(ie, h->lo, h->first) ? CETRAFS_TW_DESCEND : CETRAFS_TW_SKIP;
}

static int cetrafs_hole_leaf(struct cetrafs_tw *w, const cetrafs_extent_t *arr, u32 n, u64 lba)
{
    struct cetrafs_hole_ctx *h = w->ctx;
    u32 i;

    for (i = 0; i < n; i++) {
        u64 eb = cetrafs_ee_lblk(&arr[i]);

        if (eb < h->first && eb + cetrafs_ee_len(&arr[i]) > h->lo)
            h->first = max(eb, h->lo);
    }
    return h->first == h->lo ? CETRAFS_TW_STOP : 0;
}

static const struct cetrafs_tw_ops cetrafs_hole_ops = {
    .want = cetrafs_hole_want,
    .leaf = cetrafs_hole_leaf,
};

static int cetrafs_tree_hole_end(struct inode *inode, const cetrafs_inode_t *raw, u64 lo, u64 hi, u64 *out_end)
{
    struct cetrafs_hole_ctx h = {.lo = lo, .hi = hi, .first = hi};
    struct cetrafs_tw w = {
        .ops = &cetrafs_hole_ops,
        .inode = inode,
        .read = CETRAFS_TW_WRITER,
        .ctx = &h,
    };
    int ret = cetrafs_tree_walk(&w, raw);

    if (ret < 0)
        return ret;
    *out_end = h.first;
    return 0;
}

/*
 * The resolver above, with the one thing it never checked: that the
 * address it produced is one a file's blocks may occupy.
 *
 * ee_start_hi/lo is 48 bits read off the device, and every return path
 * above turns it straight into *out_lba. cetrafs_get_block() then hands
 * that to map_bh(), so an extent pointing at the inode table makes a
 * write(2) land on the inode table -- demonstrated on a 560 MiB image:
 * the records of inodes 1..4 overwritten by file data, fsck afterwards
 * reporting "root is not a dir". A read of the same file returned the
 * root inode's record as its contents.
 *
 * A wrapper rather than a check at each of the four return points,
 * because four places that must each remember is three that can forget
 * -- the same reasoning cetrafs_blk_struct_ok_magic() gives for
 * validating counts where the block is read. See
 * cetrafs_lba_run_is_data() for what this costs and what it cannot see.
 *
 * -EUCLEAN, not -EIO: the device answered perfectly, the record is
 * wrong. The mapping is refused rather than clamped -- there is no
 * nearby address that is the "right" one, and guessing would publish
 * the guess.
 */
static int cetrafs_tree_lookup_hole(struct inode *inode,
                                    const cetrafs_inode_t *raw,
                                    u64 iblock,
                                    u64 *out_lba,
                                    u32 *out_run,
                                    bool *out_uninit,
                                    bool *found,
                                    bool reader,
                                    u64 *out_hole_end,
                                    bool hole_cache)
{
    int ret = cetrafs_tree_lookup_unchecked(inode, raw, iblock, out_lba, out_run, out_uninit, found, reader,
                                            out_hole_end, hole_cache);

    if (ret || !*found)
        return ret;

    ret = cetrafs_extent_addr_check(inode, *out_lba, out_run ? *out_run : 1, "extent", iblock);
    if (ret)
        *found = false;
    return ret;
}

/* A miss reports nothing about the hole, and no remembered hole answers. */
static int cetrafs_tree_lookup(struct inode *inode,
                               const cetrafs_inode_t *raw,
                               u64 iblock,
                               u64 *out_lba,
                               u32 *out_run,
                               bool *out_uninit,
                               bool *found,
                               bool reader)
{
    return cetrafs_tree_lookup_hole(inode, raw, iblock, out_lba, out_run, out_uninit, found, reader, NULL, false);
}

/* The physical LBA just past the file's last extent -- the contiguity
 * hint for the next allocation (keeps an append contiguous). 0 if none. */
static u64 cetrafs_tree_last_contig_lba(struct inode *inode, const cetrafs_inode_t *raw)
{
    struct buffer_head *lbh;
    const cetrafs_extent_hdr_t *h;
    u64 hint;

    if (cetrafs_le16(raw->eh.eh_depth) == 0)
        return cetrafs_leaf_array_next_contig_lba(
            raw->et.leaf, min_t(u16, cetrafs_le16(raw->eh.eh_entries), ARRAY_SIZE(raw->et.leaf)));
    /* Only an allocation hint: a tree that makes no sense gets none; the
     * paths that act on it refuse it themselves (rule 19 is the walk's). */
    lbh = cetrafs_tree_last_node(inode, raw, 0, false, NULL);
    if (!lbh)
        return 0;
    h = (const cetrafs_extent_hdr_t *) lbh->b_data;
    cetrafs_bh_read_lock(lbh);
    hint = cetrafs_leaf_array_next_contig_lba((const cetrafs_extent_t *) (lbh->b_data + sizeof(*h)),
                                              min_t(u16, cetrafs_le16(h->eh_entries), CETRAFS_EXT_BLOCK_MAX_LEAVES));
    cetrafs_bh_read_unlock(lbh);
    brelse(lbh);
    return hint;
}

/*
 * Free every leaf and interior BLOCK of a tree (not the data blocks) --
 * each one read and found to be the tree block its parent says it is
 * (cetrafs_tree_meta_set(checked)). A tree that cannot be read whole
 * frees nothing: an interior that names a block it should not -- another
 * file's data, after damage -- would otherwise free that block to the
 * allocator, which is sharing, not leaking (rule 19). Its blocks are left
 * for the scrub.
 */
static int cetrafs_tree_meta_set(struct inode *inode, const cetrafs_inode_t *raw, bool checked, u64 **out,
                                 u32 *out_n);

void cetrafs_tree_free_meta(struct inode *inode, const cetrafs_inode_t *raw)
{
    u64 *set;
    u32 n, i;
    int ret = cetrafs_tree_meta_set(inode, raw, true, &set, &n);

    if (ret) {
        pr_err_ratelimited("ino=%llu: the extent tree could not be read whole (%d) -- its blocks are left for the "
                           "scrub\n",
                           (unsigned long long) inode->i_ino, ret);
        return;
    }
    for (i = 0; i < n; i++)
        cetrafs_free_data_block(inode->i_sb, set[i]);
    kvfree(set);
}

/*
 * For cetrafs_frees_begin(): is every block cetrafs_tree_free_meta()
 * would free for 'raw' in a Block Group this node owns? The same walk:
 * depth 1 is the one leaf, deeper the interiors and every block they
 * name. An interior that cannot be read reads "not ours" -- the safe
 * answer, the one that announces.
 */
static int cetrafs_meta_ours_child(struct cetrafs_tw *w, const cetrafs_extent_idx_t *ie, int level)
{
    if (!cetrafs_lba_run_is_ours(w->sb, cetrafs_ei_child(ie), 1))
        return -EXDEV;
    return level ? CETRAFS_TW_DESCEND : CETRAFS_TW_SKIP;
}

static const struct cetrafs_tw_ops cetrafs_meta_ours_ops = {
    .child = cetrafs_meta_ours_child,
};

bool cetrafs_tree_meta_is_ours(struct inode *inode, const cetrafs_inode_t *raw)
{
    struct cetrafs_tw w = {
        .ops = &cetrafs_meta_ours_ops,
        .inode = inode,
        .read = CETRAFS_TW_WRITER,
    };

    /* An interior that cannot be read reads "not ours": the safe answer,
     * the one that announces. */
    return cetrafs_tree_walk(&w, raw) == 0;
}

/*
 * For cetrafs_frees_begin(): is every block 'arr' maps at logical
 * offsets [from, to) in a Block Group this node owns? The data a
 * truncate (to = U64_MAX) or a punch drops. Only the extents that
 * overlap are looked up, so a punch in a large image costs a few
 * descriptor reads, not one per extent.
 */
bool cetrafs_flat_range_is_ours(struct super_block *sb, const cetrafs_extent_t *arr, u32 n, u64 from, u64 to)
{
    u32 i;

    for (i = 0; i < n; i++) {
        u64 start = cetrafs_ee_lblk(&arr[i]);
        u64 end = start + cetrafs_ee_len(&arr[i]);
        u64 s, e;

        if ((i & 4095) == 4095)
            cond_resched(); /* up to ~65M entries, a group lookup each (rule 14) */
        if (end <= from || start >= to)
            continue;
        s = max(start, from);
        e = min(end, to);
        if (!cetrafs_lba_run_is_ours(
                sb, cetrafs_ee_pblk(&arr[i]) + (s - start), e - s))
            return false;
    }
    return true;
}

/* Total extent count across all depths -- reads interior/leaf HEADERS
 * only (no extent copy), so the defrag trigger and close-time nudge can
 * feed cetrafs_frag_index_pct() the real number for a depth-2 file.
 *
 * 'reader': the count only decides whether to QUEUE a defrag, which
 * reads the tree again under its own lock -- so it may trust the cache
 * as a reader does (cetrafs_tree_flatten_for()). The close-time nudge
 * runs after the write lock is cleared, and under the write lock's
 * question it read every tree block from the device on every close of
 * a fragmented file. */
static int cetrafs_count_leaf(struct cetrafs_tw *w, const cetrafs_extent_t *arr, u32 n, u64 lba)
{
    *(u32 *) w->ctx += n;
    return 0;
}

static const struct cetrafs_tw_ops cetrafs_count_ops = {
    .leaf = cetrafs_count_leaf,
};

u32 cetrafs_tree_extent_count_for(struct inode *inode, const cetrafs_inode_t *raw, bool reader)
{
    u32 total = 0;
    struct cetrafs_tw w = {
        .ops = &cetrafs_count_ops,
        .inode = inode,
        .read = reader ? CETRAFS_TW_READER : CETRAFS_TW_WRITER,
        .flags = CETRAFS_TW_SKIP_UNREADABLE,
        .ctx = &total,
    };

    (void) cetrafs_tree_walk(&w, raw);
    return total;
}

u32 cetrafs_tree_extent_count(struct inode *inode, const cetrafs_inode_t *raw)
{
    return cetrafs_tree_extent_count_for(inode, raw, false);
}

u64 cetrafs_flat_data_blocks(const cetrafs_extent_t *flat, u32 n)
{
    u64 b = 0;
    u32 i;

    for (i = 0; i < n; i++) {
        if ((i & 4095) == 4095)
            cond_resched(); /* up to ~65M entries (rule 14) */
        b += cetrafs_ee_len(&flat[i]);
    }
    return b;
}

/*
 * Build a FRESH extent tree holding flat[0..n), writing its leaf and
 * interior blocks and filling raw->eh/raw->et to point at it. Allocates
 * all meta blocks up front and frees them on any failure, so the caller's
 * OLD tree is never touched until this returns 0 -- which is what makes
 * truncate/punch crash-safe (publish the new root, only then free the
 * old). *out_meta is the number of leaf+interior blocks allocated, for
 * the caller's raw->blocks recompute. n==0 and n<=4 need no meta.
 */
/* TEST ONLY: cap the record's root slots and the entries per interior
 * below the format's 4 and CETRAFS_EXT_BLOCK_MAX_IDX, so a suite reaches
 * a deep tree or the tree's limit in thousands of writes, not millions
 * (tests/kernel/tree_full_any_leaf.sh, extent_tree_depth3.sh). Every
 * writer honours them: append, patch and rebuild. 0: no cap. */
static unsigned int cetrafs_tree_root_cap;
cetrafs_test_param(tree_root_cap, cetrafs_tree_root_cap, uint, 0644);
MODULE_PARM_DESC(tree_root_cap, "TEST ONLY: at most N root slots in use (0: the format's 4)");
static unsigned int cetrafs_tree_idx_cap;
cetrafs_test_param(tree_idx_cap, cetrafs_tree_idx_cap, uint, 0644);
MODULE_PARM_DESC(tree_idx_cap, "TEST ONLY: at most N entries per interior (0: the format's maximum)");

/* The entries an interior, or the record's root slots ('root'), may
 * hold, under the TEST ONLY caps. */
static u32 cetrafs_tree_node_max(bool root)
{
    const u32 max = root ? sizeof_field(cetrafs_inode_t, et.idx) / sizeof(cetrafs_extent_idx_t) : CETRAFS_EXT_BLOCK_MAX_IDX;
    const u32 cap = root ? READ_ONCE(cetrafs_tree_root_cap) : READ_ONCE(cetrafs_tree_idx_cap);

    return cap && cap < max ? cap : max;
}

/* Room for one more entry in an interior holding 'entries', or in the
 * record's root slots ('root'). */
static bool cetrafs_tree_has_room(u32 entries, bool root)
{
    return entries < cetrafs_tree_node_max(root);
}

/*
 * The most extents the deepest tree can hold: the inode's root slots,
 * each the top of CETRAFS_EXT_MAX_DEPTH - 1 levels of full interiors,
 * each leaf full. One number for
 * the builder that refuses past it and the planner that must stop before
 * it (cetrafs_do_allocate()). TEST ONLY tree_extent_cap lowers it, so a
 * suite can reach it on a loop device a fraction of the size.
 */
static unsigned int cetrafs_tree_extent_cap;
cetrafs_test_param(tree_extent_cap, cetrafs_tree_extent_cap, uint, 0644);
MODULE_PARM_DESC(tree_extent_cap, "TEST ONLY: treat the extent tree as full at this many extents");

static u32 cetrafs_tree_max_extents(void)
{
    u32 cap = sizeof_field(cetrafs_inode_t, et.idx) / sizeof(cetrafs_extent_idx_t) * CETRAFS_EXT_BLOCK_MAX_LEAVES;
    unsigned int knob = READ_ONCE(cetrafs_tree_extent_cap);
    int l;

    for (l = 1; l < CETRAFS_EXT_MAX_DEPTH; l++)
        cap *= CETRAFS_EXT_BLOCK_MAX_IDX; /* 65.5M at depth 3: a u32 holds it */
    if (knob && knob < cap)
        cap = knob;
    return cap;
}

/* TEST ONLY: rebuilds pack every leaf full, as before G-3's slack
 * (tests/kernel/rebuild_leaf_slack.sh). */
static bool cetrafs_tree_build_full;
cetrafs_test_param(tree_build_full, cetrafs_tree_build_full, bool, 0644);
MODULE_PARM_DESC(tree_build_full, "TEST ONLY: tree rebuilds pack every leaf full (no slack)");

int cetrafs_tree_build(struct inode *inode, const cetrafs_extent_t *flat, u32 n, cetrafs_inode_t *raw, u64 *out_meta)
{
    struct super_block *sb = inode->i_sb;
    const u32 slots = cetrafs_tree_node_max(true), idx_max = cetrafs_tree_node_max(false);
    cetrafs_extent_idx_t *ent = NULL; /* one entry per node of the level being built */
    u64 *blk = NULL;                  /* every tree block, leaves first, then each level up */
    u32 fill, nleaves, c, total, allocated = 0, b = 0, i;
    int depth, level, ret;

    cetrafs_inode_ext_cache_drop(inode);
    if (n > cetrafs_tree_max_extents())
        return -ENOSPC;
    if (n <= ARRAY_SIZE(raw->et.leaf)) {
        memset(&raw->et, 0, sizeof(raw->et));
        raw->eh.eh_depth = cetrafs_cpu_to_le16(0);
        raw->eh.eh_entries = cetrafs_cpu_to_le16(n);
        raw->eh.eh_max = cetrafs_cpu_to_le16(ARRAY_SIZE(raw->et.leaf));
        memcpy(raw->et.leaf, flat, n * sizeof(flat[0]));
        *out_meta = 0;
        return 0;
    }

    /* Leaves three-quarters full, slack for appends -- fuller as far as
     * the tree's leaf capacity needs, and full when one leaf takes it all
     * or the TEST ONLY knob packs them. */
    fill = CETRAFS_EXT_BLOCK_MAX_LEAVES;
    if (n > fill && !READ_ONCE(cetrafs_tree_build_full)) {
        u32 cap_leaves = slots; /* 258,064 at depth 3: a u32 holds it */

        for (depth = 1; depth < CETRAFS_EXT_MAX_DEPTH; depth++)
            cap_leaves *= idx_max;
        fill = min_t(u32, max_t(u32, CETRAFS_EXT_BLOCK_MAX_LEAVES * 3 / 4, DIV_ROUND_UP(n, cap_leaves)),
                     CETRAFS_EXT_BLOCK_MAX_LEAVES);
    }
    nleaves = DIV_ROUND_UP(n, fill);

    /* The shape: a depth-1 record names one leaf; past that, interior
     * levels until the top one fits the record's slots. */
    total = nleaves;
    depth = 1;
    for (c = nleaves; c > 1 && (depth == 1 || c > slots); depth++) {
        c = DIV_ROUND_UP(c, idx_max);
        total += c;
    }
    if (depth > CETRAFS_EXT_MAX_DEPTH)
        return -ENOSPC;

    /* Every block claimed up front and freed on any failure: the caller's
     * OLD tree is untouched until this returns 0. */
    blk = kvmalloc_array(total, sizeof(*blk), GFP_NOFS);
    ent = kvmalloc_array(nleaves, sizeof(*ent), GFP_NOFS);
    ret = -ENOMEM;
    if (!blk || !ent)
        goto fail;
    for (allocated = 0; allocated < total; allocated++) {
        u32 bg;

        ret = cetrafs_tree_block_anywhere(sb, &bg, &blk[allocated]);
        if (ret)
            goto fail;
    }

    /* The leaves, each named with its exact range -- but the last, the
     * one appends go to, is left UNKNOWN. */
    for (i = 0; i < nleaves; i++) {
        const cetrafs_extent_t *first = flat + i * fill;
        u32 cnt = min_t(u32, n - i * fill, fill);
        u64 lo = 0, hi = 0;

        ret = cetrafs_write_new_node(sb, blk[b], 0, first, cnt);
        if (ret)
            goto fail;
        if (i + 1 < nleaves)
            cetrafs_leaf_array_range(first, cnt, &lo, &hi);
        cetrafs_idx_set(&ent[i], lo, hi, blk[b++]);
    }
    /* Each interior level groups the one below. Only entries naming
     * leaves carry a range; an interior's entry is UNKNOWN. Built in
     * place: node i reads entries from i * idx_max on, at or past the
     * entry i it then overwrites. */
    for (c = nleaves, level = 1; level < depth; level++) {
        u32 nodes = DIV_ROUND_UP(c, idx_max);

        for (i = 0; i < nodes; i++) {
            u32 from = i * idx_max;

            ret = cetrafs_write_new_node(sb, blk[b], level, ent + from, min_t(u32, c - from, idx_max));
            if (ret)
                goto fail;
            cetrafs_idx_set(&ent[i], 0, 0, blk[b++]);
        }
        c = nodes;
    }
    /* The record: the top level's entries, all UNKNOWN (root slots carry
     * no range). */
    memset(&raw->et, 0, sizeof(raw->et));
    raw->eh.eh_max = cetrafs_cpu_to_le16(ARRAY_SIZE(raw->et.idx));
    raw->eh.eh_depth = cetrafs_cpu_to_le16(depth);
    raw->eh.eh_entries = cetrafs_cpu_to_le16(c);
    for (i = 0; i < c; i++)
        cetrafs_idx_set(&raw->et.idx[i], 0, 0, cetrafs_ei_child(&ent[i]));
    *out_meta = total;
    kvfree(ent);
    kvfree(blk);
    return 0;

fail:
    for (i = 0; i < allocated; i++)
        cetrafs_free_data_block(sb, blk[i]);
    kvfree(ent);
    kvfree(blk);
    return ret;
}

static bool cetrafs_tree_patch_off;
cetrafs_test_param(tree_patch_off, cetrafs_tree_patch_off, bool, 0644);
MODULE_PARM_DESC(tree_patch_off, "TEST ONLY: punch, truncate and fallocate rebuild the whole extent tree, as before G-2");

/* TEST ONLY: the patch reuses held-back blocks without writing them
 * first (tests/kernel/punch_tree_patch.sh's control). */
static bool cetrafs_tree_patch_no_flush;
cetrafs_test_param(tree_patch_no_flush, cetrafs_tree_patch_no_flush, bool, 0644);
MODULE_PARM_DESC(tree_patch_no_flush, "TEST ONLY: a tree patch does not write the inode's held-back tree blocks first");

atomic64_t cetrafs_tree_patches = ATOMIC64_INIT(0);
atomic64_t cetrafs_tree_patch_writes = ATOMIC64_INIT(0);


/*
 * One node open per level, depth first: idx[l] holds the entries of the
 * open level-l interior (idx[depth]: the record's slots), leaf[] the open
 * leaf's. The last path -- the node appends go to, at every level -- is
 * the last one opened at each level, so it is still open when the walk
 * ends, and its entry in its parent is a placeholder until it is closed.
 */
struct cetrafs_tree_patch_ws {
    struct super_block *sb;
    u64 start, end;      /* the range taken out */
    int depth;
    u32 n[CETRAFS_EXT_MAX_DEPTH + 1];
    bool changed[CETRAFS_EXT_MAX_DEPTH + 1];
    u64 meta, total_n, total_data;
    u64 *newblk;         /* written here, freed on failure */
    u32 nnew, cap;
    cetrafs_extent_idx_t idx[CETRAFS_EXT_MAX_DEPTH + 1][CETRAFS_EXT_BLOCK_MAX_IDX];
    cetrafs_extent_t leaf[CETRAFS_EXT_BLOCK_MAX_LEAVES];
};

/* The open level-l node written to a new block, *lba. */
static int cetrafs_patch_write(struct cetrafs_tree_patch_ws *ws, int l, u64 *lba)
{
    const void *ent = ws->leaf;
    u32 bg;
    int ret;

    if (l)
        ent = ws->idx[l];
    if (ws->nnew == ws->cap) {
        u32 cap = max_t(u32, 64, ws->cap * 2);
        u64 *nb = kvmalloc_array(cap, sizeof(*nb), GFP_NOFS);

        if (!nb)
            return -ENOMEM;
        memcpy(nb, ws->newblk, ws->nnew * sizeof(*nb));
        kvfree(ws->newblk);
        ws->newblk = nb;
        ws->cap = cap;
    }
    ret = cetrafs_tree_block_anywhere(ws->sb, &bg, lba);
    if (ret)
        return ret;
    ws->newblk[ws->nnew++] = *lba;
    return cetrafs_write_new_node(ws->sb, *lba, l, ent, ws->n[l]);
}

/*
 * Close the open level-l node, the last entry of the open level-(l+1)
 * one: dropped when empty, written new when changed (an interior's entry
 * UNKNOWN, a leaf's exact -- but the 'last' leaf's, where appends go),
 * else named as it was.
 */
static int cetrafs_patch_close(struct cetrafs_tree_patch_ws *ws, int l, bool last)
{
    cetrafs_extent_idx_t *pe = &ws->idx[l + 1][ws->n[l + 1] - 1];
    u64 lo = 0, hi = 0, lba;
    int ret;

    if (!ws->n[l]) {
        ws->n[l + 1]--;
        ws->changed[l + 1] = true;
        return 0;
    }
    ws->meta++;
    if (!ws->changed[l])
        return 0;
    ret = cetrafs_patch_write(ws, l, &lba);
    if (ret)
        return ret;
    if (!l && !last)
        cetrafs_leaf_array_range(ws->leaf, ws->n[0], &lo, &hi);
    cetrafs_idx_set(pe, lo, hi, lba);
    ws->changed[l + 1] = true;
    return 0;
}

static int cetrafs_patch_open(struct inode *inode, struct cetrafs_tree_patch_ws *ws, int l, u64 lba, bool spine);

/* Edit every child of the open level-l interior; the last one stays open
 * on the last path ('spine'). */
static int cetrafs_patch_children(struct inode *inode, struct cetrafs_tree_patch_ws *ws, int l, bool spine)
{
    const u32 n = ws->n[l];
    u32 i;
    int ret;

    ws->n[l] = 0;
    for (i = 0; i < n; i++) {
        const cetrafs_extent_idx_t e = ws->idx[l][i]; /* compacted in place: n[l] <= i */
        const bool last = spine && i + 1 == n;

        ws->idx[l][ws->n[l]++] = e;
        ret = cetrafs_patch_open(inode, ws, l - 1, cetrafs_ei_child(&e), last);
        if (!ret && !last)
            ret = cetrafs_patch_close(ws, l - 1, false);
        if (ret)
            return ret;
        cond_resched();
    }
    return 0;
}

/* Open the level-l node at 'lba' and take the range out of what is below it. */

static int cetrafs_patch_open(struct inode *inode, struct cetrafs_tree_patch_ws *ws, int l, u64 lba, bool spine)
{
    struct buffer_head *bh = cetrafs_read_tree_bh(inode, lba, l);
    u32 freed = 0;
    int ret;

    if (!bh)
        return -EIO;
    ws->n[l] = min_t(u32, cetrafs_le16(((const cetrafs_extent_hdr_t *) bh->b_data)->eh_entries),
                     cetrafs_tree_level_cap(l));
    if (l)
        memcpy(ws->idx[l], bh->b_data + sizeof(cetrafs_extent_hdr_t), ws->n[l] * sizeof(ws->idx[l][0]));
    else
        memcpy(ws->leaf, bh->b_data + sizeof(cetrafs_extent_hdr_t), ws->n[l] * sizeof(ws->leaf[0]));
    brelse(bh);
    ws->changed[l] = false;
    if (l)
        return cetrafs_patch_children(inode, ws, l, spine);

    ret = cetrafs_leaf_array_punch(ws->sb, ws->leaf, &ws->n[0], CETRAFS_EXT_BLOCK_MAX_LEAVES, ws->start, ws->end,
                                   &freed, /*do_free=*/false);
    if (ret == -ENOSPC)
        return -EAGAIN; /* a split with no slot in its leaf: the rebuild redistributes */
    if (ret)
        return ret;
    /* Nothing overlapped: freed counts every block the range took out,
     * and a split always takes one. */
    ws->changed[0] = freed != 0;
    ws->total_n += ws->n[0];
    ws->total_data += cetrafs_flat_data_blocks(ws->leaf, ws->n[0]);
    return 0;
}

/* Close the open level-l node on the last path and open an empty one
 * after it, in its parent or -- that full -- in a new one. */
static int cetrafs_patch_next(struct cetrafs_tree_patch_ws *ws, int l)
{
    int ret = cetrafs_patch_close(ws, l, false);

    if (ret)
        return ret;
    if (!cetrafs_tree_has_room(ws->n[l + 1], l + 1 == ws->depth)) {
        if (l + 1 == ws->depth)
            return -EAGAIN; /* no root slot: the rebuild repacks */
        ret = cetrafs_patch_next(ws, l + 1);
        if (ret)
            return ret;
    }
    cetrafs_idx_set(&ws->idx[l + 1][ws->n[l + 1]++], 0, 0, 0); /* named when it is closed */
    ws->changed[l + 1] = true;
    ws->n[l] = 0;
    ws->changed[l] = true;
    return 0;
}

/*
 * Remove [start, end) from a tree of depth 2 or more by copying only what changes
 * (audit 2026-11-15 A-11, G-2). cetrafs_tree_build() writes every leaf
 * and interior of the file for a punch or a truncate, so one guest
 * discard on a fragmented image cost hundreds of synchronous writes with
 * the file's every I/O waiting. Here a leaf the range does not touch is
 * kept as it is, by reference; a touched leaf is written as a NEW block
 * holding its edited array (or dropped when nothing is left in it); an
 * interior naming a new or dropped leaf is written new too; the root
 * names the result. Copy-on-write, exactly as the rebuild: the old tree
 * is intact on the device until the caller publishes, and its blocks the
 * new one no longer names go only after (cetrafs_tree_free_meta_except()).
 *
 * What it reuses must be ON THE DEVICE before a record naming it is
 * (rule 8): this inode's held-back tree blocks are written first, in the
 * boundary's own journal batch.
 *
 * 0: raw's root names the new tree, *out_meta its leaf + interior count.
 * -EAGAIN: not a case for a patch (depth under 2, small enough that a
 * rebuild is one block, a split in a full leaf, nothing left); the caller
 * rebuilds, nothing was allocated. Other: failed, nothing allocated
 * survives, raw untouched. want_n / want_data are the caller's flattened
 * answer; a patch that disagrees is refused (-EAGAIN, and a WARN).
 */
int cetrafs_tree_patch(struct inode *inode, cetrafs_inode_t *raw, u64 start, u64 end, const cetrafs_extent_t *add,
                       u32 add_n, u32 want_n, u64 want_data, u64 *out_meta)
{
    const u32 slots = ARRAY_SIZE(raw->et.idx);
    struct cetrafs_tree_patch_ws *ws;
    u32 i, joined = 0, cap = CETRAFS_EXT_BLOCK_MAX_LEAVES;
    int depth = cetrafs_le16(raw->eh.eh_depth), l, ret;

    *out_meta = 0;
    /* want_n U32_MAX: the caller cannot say how many entries result
     * (defrag: whether its pieces merge with what the tree holds); the
     * data-block total is still checked, and a full root still refuses. */
    if (READ_ONCE(cetrafs_tree_patch_off) || !S_ISREG(inode->i_mode) || depth < 2 || depth > CETRAFS_EXT_MAX_DEPTH ||
        !cetrafs_le16(raw->eh.eh_entries) || cetrafs_le16(raw->eh.eh_entries) > slots ||
        (want_n != U32_MAX && (want_n <= CETRAFS_EXT_BLOCK_MAX_LEAVES || want_n > cetrafs_tree_max_extents())))
        return -EAGAIN;
    lockdep_assert_held_write(&inode->i_mapping->invalidate_lock);

    if (!READ_ONCE(cetrafs_tree_patch_no_flush) && cetrafs_deferred_inode_pending(inode)) {
        ret = cetrafs_deferred_flush_inode(inode, true);
        if (ret)
            return ret;
    }
    cetrafs_inode_ext_cache_drop(inode);

    ws = kvzalloc(sizeof(*ws), GFP_NOFS);
    if (!ws)
        return -ENOMEM;
    ws->sb = inode->i_sb;
    ws->start = start;
    ws->end = end;
    ws->depth = depth;
    ws->n[depth] = cetrafs_le16(raw->eh.eh_entries);
    memcpy(ws->idx[depth], raw->et.idx, ws->n[depth] * sizeof(raw->et.idx[0]));
    ret = cetrafs_patch_children(inode, ws, depth, true);
    if (ret)
        goto fail;

    if (WARN_ON_ONCE((want_n != U32_MAX && ws->total_n + add_n != want_n) ||
                     ws->total_data + cetrafs_flat_data_blocks(add, add_n) != want_data)) {
        pr_err("ino=%llu: the tree's leaves hold %llu extent(s) / %llu block(s) after the edit, the flattened map "
               "%u / %llu -- rebuilding from the map\n",
               (unsigned long long) inode->i_ino, ws->total_n + add_n,
               ws->total_data + cetrafs_flat_data_blocks(add, add_n), want_n, want_data);
        ret = -EAGAIN;
        goto fail;
    }

    /*
     * Appends go where cetrafs_tree_append() puts them: the free slots of
     * the tree's last leaf (a copy of it), then new leaves after it --
     * filled as a rebuild fills them, a quarter free -- in the last
     * interior, or a new one when that is full, at every level. The first
     * append continuing the last leaf's last entry -- logically,
     * physically and in kind -- extends it: defrag's steps each add the
     * next piece of one run.
     */
    if (add_n && ws->n[0]) {
        cetrafs_extent_t *le = &ws->leaf[ws->n[0] - 1];
        u32 llen = cetrafs_ee_len(le), alen = cetrafs_ee_len(&add[0]);
        bool un = cetrafs_ee_uninit(le);

        if (cetrafs_ee_lblk(le) + llen == cetrafs_ee_lblk(&add[0]) &&
            cetrafs_ee_pblk(le) + llen == cetrafs_ee_pblk(&add[0]) && un == cetrafs_ee_uninit(&add[0]) &&
            (u64) llen + alen <= CETRAFS_EXT_LEN_MASK) {
            cetrafs_ee_set_len(le, llen + alen, un);
            ws->changed[0] = true;
            joined = 1;
        }
    }
    for (i = joined; i < add_n; i++) {
        if (ws->n[0] >= cap) {
            ret = cetrafs_patch_next(ws, 0);
            if (ret)
                goto fail;
            if (!READ_ONCE(cetrafs_tree_build_full))
                cap = CETRAFS_EXT_BLOCK_MAX_LEAVES * 3 / 4;
        }
        ws->leaf[ws->n[0]++] = add[i];
        ws->changed[0] = true;
    }

    /* Small enough for one leaf or the record: the rebuild gives it the
     * depth it needs (a defragmented file ends as one extent, not a
     * deep tree holding one). */
    ret = -EAGAIN;
    if (ws->total_n + add_n - joined <= CETRAFS_EXT_BLOCK_MAX_LEAVES)
        goto fail;
    /* The last path, bottom up. */
    for (l = 0; l < depth; l++) {
        ret = cetrafs_patch_close(ws, l, true);
        if (ret)
            goto fail;
    }
    ret = -EAGAIN;
    if (!ws->n[depth])
        goto fail;

    memset(&raw->et, 0, sizeof(raw->et));
    for (i = 0; i < ws->n[depth]; i++) /* root slots carry no range */
        cetrafs_idx_set(&raw->et.idx[i], 0, 0, cetrafs_ei_child(&ws->idx[depth][i]));
    raw->eh.eh_entries = cetrafs_cpu_to_le16(ws->n[depth]);
    atomic64_inc(&cetrafs_tree_patches);
    atomic64_add(ws->nnew, &cetrafs_tree_patch_writes);
    *out_meta = ws->meta;
    kvfree(ws->newblk);
    kvfree(ws);
    return 0;

fail:
    /* Written, never named by anything published: back to the allocator. */
    for (i = 0; i < ws->nnew; i++)
        cetrafs_free_data_block(ws->sb, ws->newblk[i]);
    kvfree(ws->newblk);
    kvfree(ws);
    return ret;
}

static int cetrafs_u64_cmp(const void *a, const void *b)
{
    u64 x = *(const u64 *) a, y = *(const u64 *) b;

    return x < y ? -1 : x > y;
}

/* The leaf and interior blocks of a tree, sorted. */
struct cetrafs_meta_set_ctx {
    u64 *set;
    u32 n, cap;
    bool checked;
};

static int cetrafs_meta_set_child(struct cetrafs_tw *w, const cetrafs_extent_idx_t *ie, int level)
{
    struct cetrafs_meta_set_ctx *m = w->ctx;

    if (m->n == m->cap) {
        u32 ncap = m->cap ? m->cap * 2 : 64;
        u64 *nset = kvrealloc(m->set, (size_t) ncap * sizeof(*nset), GFP_NOFS);

        if (!nset)
            return -ENOMEM;
        m->set = nset;
        m->cap = ncap;
    }
    m->set[m->n++] = cetrafs_ei_child(ie);
    /* Checked: a leaf is read too, and the walk refuses one that is not
     * a leaf (cetrafs_tw_block()). */
    return level || m->checked ? CETRAFS_TW_DESCEND : CETRAFS_TW_SKIP;
}

static const struct cetrafs_tw_ops cetrafs_meta_set_ops = {
    .child = cetrafs_meta_set_child,
};

/*
 * The set of a tree's blocks. Unchecked, a leaf is taken from its
 * parent's word, unread: right for a set that is KEPT, where a block too
 * many only keeps it. 'checked' reads every block, and fails the whole
 * set if any is not what its parent says it is: required of a set that is
 * FREED, where a block too many is someone else's.
 */
static int cetrafs_tree_meta_set(struct inode *inode, const cetrafs_inode_t *raw, bool checked, u64 **out,
                                 u32 *out_n)
{
    struct cetrafs_meta_set_ctx m = {.checked = checked};
    struct cetrafs_tw w = {
        .ops = &cetrafs_meta_set_ops,
        .inode = inode,
        .read = CETRAFS_TW_WRITER,
        .ctx = &m,
    };
    int ret = cetrafs_tree_walk(&w, raw);

    *out = NULL;
    *out_n = 0;
    if (ret) {
        kvfree(m.set);
        return ret < 0 ? ret : -EIO;
    }
    if (m.n)
        sort(m.set, m.n, sizeof(*m.set), cetrafs_u64_cmp, NULL);
    *out = m.set;
    *out_n = m.n;
    return 0;
}

/* TEST ONLY, one-shot: a writeback tree walk waits this long first (the
 * window a rebuild's free must not land in, BC-9). And how many walks
 * writeback made at all (tests/kernel/wb_walk_drain.sh). */
static unsigned int cetrafs_wb_walk_stall_ms;
cetrafs_test_param(wb_walk_stall_ms, cetrafs_wb_walk_stall_ms, uint, 0644);
MODULE_PARM_DESC(wb_walk_stall_ms, "TEST ONLY: the next writeback tree walk waits this many ms first");
static bool cetrafs_wb_walk_undrained;
cetrafs_test_param(wb_walk_undrained, cetrafs_wb_walk_undrained, bool, 0644);
MODULE_PARM_DESC(wb_walk_undrained, "TEST ONLY: old tree blocks are freed without waiting for writeback walks");
atomic64_t cetrafs_wb_tree_walks = ATOMIC64_INIT(0);

/*
 * Free the tree meta of 'raw' that 'keep' does not also name: the old
 * tree after a patch was published (keep = the new one), or a patch's new
 * blocks when its publish failed (keep = the old one). For a rebuild the
 * two share nothing and this is cetrafs_tree_free_meta(). When 'keep'
 * cannot be read, nothing is freed: a leak the scrub reclaims, never a
 * block a published tree still names.
 */
void cetrafs_tree_free_meta_except(struct inode *inode, const cetrafs_inode_t *raw, const cetrafs_inode_t *keep)
{
    struct super_block *sb = inode->i_sb;
    u64 *ks, *rs;
    u32 kn, rn, i;

    /* No writeback walk that may hold the old root is in flight (BC-9). */
    if (!READ_ONCE(cetrafs_wb_walk_undrained))
        cetrafs_inode_wb_walk_drain(inode);

    if (cetrafs_tree_meta_set(inode, keep, false, &ks, &kn)) {
        pr_warn_ratelimited("ino=%llu: the kept extent tree could not be read -- its old blocks are left for the "
                            "scrub\n",
                            (unsigned long long) inode->i_ino);
        return;
    }
    if (!kn) {
        kvfree(ks);
        cetrafs_tree_free_meta(inode, raw);
        return;
    }
    if (cetrafs_tree_meta_set(inode, raw, true, &rs, &rn)) {
        kvfree(ks);
        pr_warn_ratelimited("ino=%llu: the replaced extent tree could not be read -- its blocks are left for the "
                            "scrub\n",
                            (unsigned long long) inode->i_ino);
        return;
    }
    for (i = 0; i < rn; i++)
        if (!bsearch(&rs[i], ks, kn, sizeof(*ks), cetrafs_u64_cmp))
            cetrafs_free_data_block(sb, rs[i]);
    kvfree(rs);
    kvfree(ks);
}

/*
 * Append one newly allocated block (iblock -> lba) to a file's extent
 * tree, growing the tree through its depths as needed. Append-only: the
 * block always has the highest logical offset so far, so it lands at the
 * tail. Updates 'raw' in-core (the caller writes the record) and writes
 * any leaf/interior blocks itself. *merged is true when the block folded
 * into the existing last extent (no new findable structure); *leaf_count
 * is the entry count of the leaf now holding it (for the defrag nudge),
 * 0 at depth 0. raw.blocks is bumped for any new META block allocated
 * here; the caller bumps it for the data block.
 */


/* Defined below: grows the tree (new leaf/interior) as needed. */
static int cetrafs_tree_append(struct inode *inode,
                               cetrafs_inode_t *raw,
                               u64 iblock,
                               u64 lba,
                               u32 count,
                               bool uninit,
                               bool *merged,
                               u32 *leaf_count);

/*
 * The converted block could not fit its leaf, so the leaf was shrunk in
 * place and the block is appended through the tree instead -- which
 * allocates a new leaf (or interior) exactly as a growing file does.
 * This is what keeps a full leaf from turning every later write into a
 * preallocation give-back.
 */
/* Converts whose leaf had no room for the split: the piece went to the
 * tree's last leaf instead (G-3: what a rebuild's slack saves). */
atomic64_t cetrafs_convert_spills = ATOMIC64_INIT(0);

/* TEST ONLY: one-shot, the next convert's append of its block fails -EIO
 * after the leaf was shrunk (tests/kernel/convert_append_fail_marks.sh). */
static bool cetrafs_convert_append_fail_once;
cetrafs_test_param(convert_append_fail_once, cetrafs_convert_append_fail_once, bool, 0644);
MODULE_PARM_DESC(convert_append_fail_once, "TEST ONLY: one-shot, a convert's append of its block fails -EIO");

/* TEST ONLY: a convert whose block went into no extent leaves the file
 * unmarked, as before audit 2026-11-22 N-3 -- that suite's control. */
static bool cetrafs_convert_fail_unmarked;
cetrafs_test_param(convert_fail_unmarked, cetrafs_convert_fail_unmarked, bool, 0644);
MODULE_PARM_DESC(convert_fail_unmarked, "TEST ONLY: a convert that lost its block leaves the file unmarked");

/*
 * The shrink of a full leaf is held back -- and may be on the device
 * already (cetrafs_convert_source_durable()) -- so a convert that fails
 * after it has taken the block, and any preallocated tail, out of every
 * extent, while the record the caller now drops still counts them. The
 * block's data was written before this convert ran (a pending convert
 * runs at the durability boundary, after the write was acknowledged),
 * so its offset reads as a hole from here on: that is a loss, and the
 * file is marked damaged -- its writes refused and its eviction kept
 * from freeing it -- until fsck settles it, as a split that could not
 * finish is (cetrafs_tree_split_leaf()). It used to warn that "no data
 * is lost" (audit 2026-11-22 N-3).
 */
static void cetrafs_convert_lost_block(struct inode *inode, u64 iblock, u32 tail_len, int err)
{
    pr_err("ino=%llu: a convert shrank a full extent leaf and then could not map block %llu%s (%d): it is in no "
           "extent now, and what was written there reads as a hole -- the file is marked damaged until fsck\n",
           (unsigned long long) inode->i_ino, (unsigned long long) iblock,
           tail_len ? " or the preallocated blocks after it" : "", err);
    if (!READ_ONCE(cetrafs_convert_fail_unmarked))
        cetrafs_sb_corrupt_inode(inode);
}

static int cetrafs_tree_convert_append(struct inode *inode,
                                       cetrafs_inode_t *raw,
                                       u64 iblock,
                                       u64 lba,
                                       const struct cetrafs_convert_tail *tail)
{
    bool merged = false;
    u32 leaf_count = 0;
    int ret, tret = 0;

    atomic64_inc(&cetrafs_convert_spills);
    cetrafs_tree_mark_convert_append(inode, true);
    if (unlikely(cetrafs_test_take(cetrafs_convert_append_fail_once)))
        ret = -EIO; /* test-only; see the parameter */
    else
        ret = cetrafs_tree_append(inode, raw, iblock, lba, 1, /*uninit=*/false, &merged, &leaf_count);
    cetrafs_tree_mark_convert_append(inode, false);
    if (!ret && tail->len)
        tret = cetrafs_tree_append(inode, raw, tail->block, tail->lba, tail->len, /*uninit=*/true, &merged,
                                   &leaf_count);
    /* The shrink before this may already be on the device
     * (cetrafs_convert_source_durable()), and a refused append leaves the
     * written block, and any tail, in no extent. ENOSPC is not a refusal
     * that can happen here: the room was checked and the tree blocks
     * reserved -- and written, so a thin pool said no before the edit
     * (cetrafs_tree_resv_provision()). If it does, the state is not what
     * this node believes, and that is a stop, not a hole (B-2). */
    if ((ret == -ENOSPC || tret == -ENOSPC) && !READ_ONCE(cetrafs_convert_append_nospc))
        cetrafs_sb_fatal(inode->i_sb, "ino=%llu: a convert's append was refused ENOSPC after its leaf was shrunk",
                         (unsigned long long) inode->i_ino);
    /* The tail's blocks may hold writes still waiting for their own
     * convert, so a lost tail is a loss too, not only preallocation. */
    if ((ret && ret != -ENOSPC) || (tret && tret != -ENOSPC)) {
        cetrafs_convert_lost_block(inode, ret ? iblock : tail->block, ret ? tail->len : 0, ret ? ret : tret);
        return ret;
    }
    if (tail->len && (ret || tret)) {
        /*
         * The tail is in no extent now. It is NOT freed: the leaf that
         * still names it on the device is only dirty in cache, and a
         * bit cleared before that leaf is rewritten would let a crash
         * leave a referenced block FREE (rule 8). Left allocated and
         * unreferenced, it is a leak the scrub reclaims -- the safe
         * direction. The file loses that much of its preallocation.
         */
        pr_warn_ratelimited("ino=%llu: could not keep %u preallocated block(s) at %llu splitting a full extent leaf "
                            "(%d): they become a hole, reclaimed later by the scrub; no data is lost\n",
                            (unsigned long long) inode->i_ino, tail->len, (unsigned long long) tail->lba,
                            ret ? ret : tret);
        atomic64_add(tail->len, &cetrafs_giveback_blocks);
        raw->blocks = cetrafs_cpu_to_le64(cetrafs_le64(raw->blocks) -
                                          min_t(u64, cetrafs_le64(raw->blocks),
                                                (u64) tail->len * (CETRAFS_BLOCK_SIZE / 512)));
    }
    return ret; /* the written block is mapped; a lost tail is not the write's failure */
}

static bool cetrafs_leaf_data_holds_uninit(const void *data, void *arg)
{
    const cetrafs_extent_hdr_t *lhdr = data;
    const cetrafs_extent_t *arr = (const cetrafs_extent_t *) ((const u8 *) data + sizeof(*lhdr));
    const u64 iblock = *(const u64 *) arg;
    u16 n = min_t(u16, cetrafs_le16(lhdr->eh_entries), CETRAFS_EXT_BLOCK_MAX_LEAVES), i;

    for (i = 0; i < n; i++) {
        u64 eb = cetrafs_ee_lblk(&arr[i]);

        if (cetrafs_ee_uninit(&arr[i]) && iblock >= eb && iblock < eb + cetrafs_ee_len(&arr[i]))
            return true;
    }
    return false;
}

/* Does this leaf hold 'iblock' in a preallocated extent? Read-only,
 * under the buffer lock so it never sees a writer's half-edited array;
 * the extent-tree writers are excluded by invalidate_lock, which the
 * caller holds. */
static bool cetrafs_leaf_bh_holds_uninit(struct buffer_head *lbh, void *iblock)
{
    return cetrafs_bh_test_stable(lbh, cetrafs_leaf_data_holds_uninit, iblock);
}

/*
 * A regular file's extent-tree block, edited under its update lock, is
 * held back for the next durability boundary (leafdefer.c) instead of
 * being dirtied: writeback must never write it in place, and the
 * boundary writes it through the journal. Unlocks the buffer.
 *
 * A DIRECTORY has no such boundary -- no lock, no close, no fsync a peer
 * waits on -- and a peer reads its tree fresh at any moment, so its
 * block is journaled here and now. An unwritten merge once left the
 * device showing the shorter extent: every peer missed the files in the
 * extension, and a peer's own append then journal-wrote the short image
 * over the merge. Deciding it here, not at each edit, is what lets a
 * directory use every edit of the tree, depth 2 included.
 */
/* 'outer': the caller has no other block mid-update, so the inode's
 * held-back set may be written here if it reached its cap
 * (cetrafs_deferred_capped()). A caller still updating another block
 * passes false -- the write would wait on that block's lock. */
/* Regular-file tree blocks journaled at once because the hold-back
 * declined. A failed append compares it across the call: a move means
 * its edit may be live in the journal (__cetrafs_get_block()). Global,
 * so a concurrent decline on another file can only make an append keep
 * a block it could have freed -- a leak, the safe direction. */
static atomic64_t cetrafs_tree_journaled_now = ATOMIC64_INIT(0);

/* TEST ONLY: a regular file's failed append frees its blocks even after
 * its edit was journaled, as before audit N-184. */
static bool cetrafs_file_append_fail_frees;
cetrafs_test_param(file_append_fail_frees, cetrafs_file_append_fail_frees, bool, 0644);
MODULE_PARM_DESC(file_append_fail_frees, "TEST ONLY: a regular file's failed append frees its blocks after a journaled edit");

/* TEST ONLY: a regular file's tree edit flushes the allocation bits
 * first even when it is held back, as before (tree_append_bits.sh). */
static bool cetrafs_tree_bits_eager;
cetrafs_test_param(tree_bits_eager, cetrafs_tree_bits_eager, bool, 0644);
MODULE_PARM_DESC(tree_bits_eager, "TEST ONLY: every tree edit of a regular file flushes the allocation bitmaps first");

/*
 * Before an existing tree block is edited to name a new block: its
 * allocation bit must reach the device before the edit can (rule 8).
 * A directory's edit is journaled at once, so the bits go now. A regular
 * file's edit is held back -- never dirty, so writeback never writes it
 * (cetrafs_bh_end_update_deferred()) -- and reaches the device only in
 * its boundary's batch, whose first step flushes the bits
 * (cetrafs_journal_write_deferred()); one that cannot be held back
 * flushes them in cetrafs_tree_hold_back() before its journal write. So
 * a regular file pays nothing here: this was a bitmap write, a fence
 * read and a cache flush on nearly every write into a sparse image.
 */
static int cetrafs_tree_bits_before_edit(struct inode *inode)
{
    if (S_ISREG(inode->i_mode) && !READ_ONCE(cetrafs_tree_bits_eager))
        return 0;
    return cetrafs_alloc_flush_bitmaps_if_dirty(inode->i_sb);
}

static int cetrafs_tree_hold_back(struct inode *inode, struct buffer_head *bh, u32 prev_crc, bool outer)
{
    if (S_ISREG(inode->i_mode)) {
        int ret;

        if (!cetrafs_bh_defer_update(inode, bh, prev_crc)) {
            if (outer)
                cetrafs_deferred_capped(inode);
            return 0;
        }
        atomic64_inc(&cetrafs_tree_journaled_now);
        /* Not held back: written now, so what it names goes first
         * (cetrafs_tree_bits_before_edit() left it to here). */
        ret = cetrafs_alloc_flush_bitmaps_if_dirty(inode->i_sb);
        if (ret) {
            cetrafs_bh_abort_update(bh);
            return ret;
        }
    }
    return cetrafs_journal_write_block(inode->i_sb, cetrafs_journal_owner_of(inode), bh, prev_crc); /* no registry: the mount is going */
}

/*
 * End an in-place edit of an extent-tree block at 'level', begun with
 * cetrafs_bh_begin_update_crc() (which returned 'prev'): its tail stamped
 * for that level, then held back (cetrafs_tree_hold_back()). The one way
 * an edited tree block leaves its update, so none can be held back with
 * the CRC of its image before the edit (audit 2026-11-22 N-186).
 */
static int cetrafs_tree_edit_end(struct inode *inode, struct buffer_head *bh, u32 prev, int level, bool outer)
{
    cetrafs_blk_tail_stamp(bh, cetrafs_tree_level_magic(level));
    return cetrafs_tree_hold_back(inode, bh, prev, outer);
}

/* Batch slots below which a split's source is written at once
 * (cetrafs_convert_source_durable()). */
#define CETRAFS_CONVERT_ATOMIC_MIN CETRAFS_JOURNAL_MIN_SLOTS

/* TEST ONLY: write a split's source now even when the boundary is atomic
 * -- the old cost, for measuring against (convert_split_no_flush.sh). */
static bool cetrafs_convert_flush_always;
cetrafs_test_param(convert_flush_always, cetrafs_convert_flush_always, bool, 0644);
MODULE_PARM_DESC(convert_flush_always, "TEST ONLY: a split of a full leaf writes its source at once, as before");

atomic64_t cetrafs_convert_source_flushes = ATOMIC64_INIT(0);

/*
 * A split that hands part of an extent to ANOTHER leaf (the converted
 * block, the preallocated tail) shrank this leaf first. The destination
 * reaching the device without this one leaves the device's tree naming
 * the moved blocks TWICE, and a later delete frees them twice -- the
 * second time from under whichever file was given them in between
 * (tests/kernel/convert_leaf_order.sh). The other order is safe: a crash
 * between leaves those blocks named by nothing, a leak the scrub
 * reclaims (rule 8).
 *
 * Held-back blocks reach the device only in a boundary's journal batch,
 * and a batch is ONE atomic unit: every entry durable before any target
 * (cetrafs_journal_write_deferred()), and an inode's held-back set kept
 * under half the journal so it is always one batch
 * (cetrafs_deferred_capped()). The source and the destination of a
 * split are in the same set, so they land together or not at all, and
 * nothing need be written here. Writing it here anyway costs a whole
 * extra batch per split of a full leaf, and random writes into a
 * fallocated file fill the leaf holding the preallocated extent, so that
 * is close to one batch per guest write (docs/PERFORMANCE.md 14).
 *
 * Still written here when a batch cannot be atomic: no journal (mkfs
 * -J 0), whose boundary writes targets in place one by one, or one too
 * small for the cap to leave room (CETRAFS_CONVERT_ATOMIC_MIN slots).
 * Then everything held back so far, this leaf included, goes NOW, before
 * the moved piece is appended anywhere -- every block of the inode with
 * it, since a leaf may never reach the device ahead of the index that
 * ranges over it.
 *
 * The caller holds invalidate_lock. On failure the blocks stay held
 * back -- the cached leaf is the only copy of the shrunk state -- and
 * the caller appends nothing.
 */
static int cetrafs_convert_source_durable(struct inode *inode, struct buffer_head *lbh)
{
    int ret;

    if (cetrafs_journal_batch_capacity(inode->i_sb) >= CETRAFS_CONVERT_ATOMIC_MIN && !READ_ONCE(cetrafs_convert_flush_always))
        return 0;
    atomic64_inc(&cetrafs_convert_source_flushes);
    ret = cetrafs_deferred_flush_inode(inode, true);

    if (ret)
        pr_err_ratelimited("ino=%llu: extent leaf %llu could not be written before its split moved on (%d)\n",
                           (unsigned long long) inode->i_ino, (unsigned long long) lbh->b_blocknr, ret);
    return ret;
}


/*
 * A file's extent tree has a fixed ceiling (cetrafs_tree_max_extents(),
 * docs/internal/LIMITATIONS.md), and a guest's scattered first writes
 * walk it up one entry each. Reaching it fails writes ENOSPC with the
 * volume free, so the way there is announced: once a tree has used
 * more than half the leaf blocks the deepest tree holds, a warning and the info counter
 * tree_half_full (audit 2026-11-14 A-1). Leaves are what run out -- an
 * interior is full before the next one is added -- so the count is the
 * full interiors before the last plus the last one's entries. Until at
 * least half the interiors exist it reads nothing.
 */
atomic64_t cetrafs_tree_half_full = ATOMIC64_INIT(0);

/* Leaf blocks a tree uses, or 0 while it cannot be past half of what the
 * deepest tree holds (*max). */
static u32 cetrafs_tree_leaves_if_half(struct inode *inode, const cetrafs_inode_t *raw, u32 *max)
{
    const u32 rmax = cetrafs_tree_node_max(true), idx_max = cetrafs_tree_node_max(false);
    u32 counts[CETRAFS_EXT_MAX_DEPTH + 1] = {0};
    u32 per = 1, used = 0, nroot;
    int depth = cetrafs_le16(raw->eh.eh_depth), l;
    struct buffer_head *ibh;

    /* Leaves under one root slot when full: idx_max per interior level. */
    for (*max = rmax, l = 2; l <= CETRAFS_EXT_MAX_DEPTH; l++) {
        *max *= idx_max;
        if (l <= depth)
            per *= idx_max;
    }
    if (cetrafs_le16(raw->eh.eh_magic) != CETRAFS_EXT_MAGIC || depth < 2 || depth > CETRAFS_EXT_MAX_DEPTH)
        return 0;
    nroot = min_t(u32, cetrafs_le16(raw->eh.eh_entries), ARRAY_SIZE(raw->et.idx));
    if (!nroot || (u64) nroot * per * 2 <= *max)
        return 0;
    /* It only counts, for a warning: the reporter's reader (class 53),
     * which trusts a cache the writer's would re-read. Down to the last
     * interior: what is full before it is full by construction. */
    ibh = cetrafs_tree_last_node(inode, raw, 1, true, counts);
    if (!ibh)
        return 0;
    brelse(ibh);
    /* Each node on the last path: its entries before the last are full
     * subtrees of idx_max^(level-1) leaves, the last is counted one level
     * down; the last interior's entries are leaves. */
    used = min_t(u32, counts[1], idx_max);
    for (l = 2, per = idx_max; l <= depth; l++, per *= idx_max) {
        u32 n = min_t(u32, counts[l], l == depth ? rmax : idx_max);

        used += (n ? n - 1 : 0) * per;
    }
    return used;
}

static void cetrafs_tree_note_capacity(struct inode *inode, const cetrafs_inode_t *raw, u32 before)
{
    u32 max, after = cetrafs_tree_leaves_if_half(inode, raw, &max);

    if ((u64) after * 2 > max && (u64) before * 2 <= max) {
        atomic64_inc(&cetrafs_tree_half_full);
        pr_warn("%s: ino=%llu: extent tree past half full (%u of %u leaf blocks, at most %u extents): "
                "scattered first writes fail ENOSPC at the limit whatever the volume has free -- "
                "copy the file to lay it out again\n",
                inode->i_sb->s_id, (unsigned long long) inode->i_ino, after, max, cetrafs_tree_max_extents());
    }
}


static bool cetrafs_leaf_split_off;
/* TEST ONLY (split_hides_extent.sh): the next convert splits its leaf
 * however full it is, and a split puts the new leaf in the interior's
 * FIRST slot -- behind any walk in progress, where a real split's slot
 * lands when the old leaf was last in its interior or the new leaf goes
 * to an interior already walked. */
static bool cetrafs_leaf_split_force;
cetrafs_test_param(leaf_split_force, cetrafs_leaf_split_force, bool, 0644);
MODULE_PARM_DESC(leaf_split_force, "TEST ONLY: the next convert splits its leaf whatever its fill, once");
static bool cetrafs_leaf_split_place_first;
cetrafs_test_param(leaf_split_place_first, cetrafs_leaf_split_place_first, bool, 0644);
MODULE_PARM_DESC(leaf_split_place_first, "TEST ONLY: a split's new leaf takes its interior's first slot");
cetrafs_test_param(leaf_split_off, cetrafs_leaf_split_off, bool, 0644);
MODULE_PARM_DESC(leaf_split_off, "TEST ONLY: a full leaf a convert meets is not split (appends through the tree, as before)");

/* TEST ONLY: hold one split after its new leaf is written and before any
 * entry moves, so a suite can start a lookup ahead of the move
 * (split_hides_extent.sh). One-shot. */
static unsigned int cetrafs_leaf_split_stall_ms;
cetrafs_test_param(leaf_split_stall_ms, cetrafs_leaf_split_stall_ms, uint, 0644);
MODULE_PARM_DESC(leaf_split_stall_ms, "TEST ONLY: stall the next leaf split before its entries move, once");

atomic64_t cetrafs_leaf_splits = ATOMIC64_INIT(0);

/* A tree block's entry count, read under its buffer lock (a writer may
 * be mid-edit on this node), and whether it is a leaf. */
static u16 cetrafs_node_bh_entries(struct buffer_head *bh, bool *leaf)
{
    const cetrafs_extent_hdr_t *h = (const cetrafs_extent_hdr_t *) bh->b_data;
    u16 n;

    cetrafs_bh_read_lock(bh);
    n = cetrafs_le16(h->eh_entries);
    if (leaf)
        *leaf = !cetrafs_le16(h->eh_depth);
    cetrafs_bh_read_unlock(bh);
    return n;
}

/* Could a convert in this leaf shrink an extent here and append its
 * piece elsewhere (CETRAFS_CONVERT_APPEND)? Only when it lacks room for a
 * middle split. */
static bool cetrafs_leaf_nearly_full(struct buffer_head *lbh)
{
    return cetrafs_node_bh_entries(lbh, NULL) + 2 > CETRAFS_EXT_BLOCK_MAX_LEAVES;
}

/* Would a convert in this leaf need more room than it has (a middle split
 * takes two slots)? */
static bool cetrafs_leaf_split_wanted(struct inode *inode, struct buffer_head *lbh)
{
    if (READ_ONCE(cetrafs_leaf_split_off) || !S_ISREG(inode->i_mode))
        return false;
    if (READ_ONCE(cetrafs_leaf_split_force) && cetrafs_node_bh_entries(lbh, NULL) >= 4 &&
        cetrafs_test_take(cetrafs_leaf_split_force))
        return true; /* test-only; see the knob */
    return cetrafs_leaf_nearly_full(lbh);
}

/*
 * The leaf at the end of path 'p' takes [iblock, iblock + count): its
 * range in its parent must not exclude the extent. A regular file's leaf and
 * interior are both held back, and a boundary batch orders nothing
 * between them: the leaf could reach the device with the extent while
 * the interior still held the old range, and a node dying in between
 * left an extent every lookup skips -- the block reads as a hole, is
 * written again under a second extent, and the first resurfaces if the
 * range ever widens (two-node hypervisor storm, a node's device pulled
 * mid-write: 251 such extents in one image). So the leaf appends go to
 * carries no range (it is linked UNKNOWN), and one that still does -- a
 * volume written before this, or a rebuild -- is made UNKNOWN here, held
 * back with the leaf: one boundary batch writes both, entries first
 * (leafdefer.c). A directory's interior is journaled here, before its
 * leaf. The record's slots carry no range, so a depth-1 tree has nothing
 * to do.
 */
static int cetrafs_tpath_cover(struct inode *inode, struct cetrafs_tpath *p, u64 iblock, u32 count)
{
    struct buffer_head *ibh = p->depth >= 2 ? p->bh[1] : NULL;
    cetrafs_extent_idx_t *e;
    u32 prev;

    if (!ibh)
        return 0;
    e = (cetrafs_extent_idx_t *) (ibh->b_data + sizeof(cetrafs_extent_hdr_t)) + p->slot[0];
    /* Both ends inside the entry's range (or the range unknown): it
     * already covers the new extent. */
    if (cetrafs_idx_may_hold(e, iblock) && cetrafs_idx_may_hold(e, iblock + count - 1))
        return 0;
    prev = cetrafs_bh_begin_update_crc(ibh);
    cetrafs_ei_set_range(e, cetrafs_ei_lo(e), 0);
    return cetrafs_tree_edit_end(inode, ibh, prev, 1, false);
}

/*
 * Can a new child be linked at 'level' (a new level-(level-1) node) on
 * the last path 'p': a node from 'level' up with a free entry, a free
 * record slot above interiors (a depth-1 record names its one leaf), or
 * room to grow a level.
 */
static bool cetrafs_tpath_can_link(const cetrafs_inode_t *raw, const struct cetrafs_tpath *p, int level)
{
    int l;

    for (l = level; l < p->depth; l++)
        if (cetrafs_tree_has_room(p->n[l], false))
            return true;
    return (p->depth >= 2 && cetrafs_tree_has_room(cetrafs_le16(raw->eh.eh_entries), true)) || p->depth < CETRAFS_EXT_MAX_DEPTH;
}

/*
 * Link 'child', a new node one level below 'level', as the LAST entry of
 * the level-'level' node on the last path 'p' -- where the next append
 * lands -- with its range UNKNOWN. The entry it follows is given
 * [prev_lo, prev_end) when that node is edited in place (prev_end 0:
 * left as it is). A full node passes the link up: a new node at its
 * level holding just the entry, linked one level higher. At the record:
 * a free slot above interiors, else a level is grown -- a new top
 * interior holding the record's entries and this one, the record naming
 * only it.
 *
 * Each new node is written (journaled) before anything names it; the
 * allocation bits are flushed before an interior edited in place names a
 * new block (rule 8), while the record's publish flushes its own. 'child'
 * is this function's: on a failure before the link is made it is freed
 * with every node allocated here; once an interior names them, nothing
 * is freed whatever the write's outcome (rule 21: a leak, never a share).
 */
static int cetrafs_tpath_link(struct inode *inode, cetrafs_inode_t *raw, struct cetrafs_tpath *p, int level,
                              u64 prev_lo, u64 prev_end, u64 child)
{
    struct super_block *sb = inode->i_sb;
    u64 made[CETRAFS_EXT_MAX_DEPTH + 1];
    int nmade = 0, ret, i;
    cetrafs_extent_idx_t e;
    u64 node;
    u32 bg;

    cetrafs_idx_set(&e, 0, 0, child);
    for (; level < p->depth; level++) {
        struct buffer_head *bh = p->bh[level];

        if (cetrafs_tree_has_room(p->n[level], false)) {
            cetrafs_extent_hdr_t *h = (cetrafs_extent_hdr_t *) bh->b_data;
            cetrafs_extent_idx_t *arr = (cetrafs_extent_idx_t *) (bh->b_data + sizeof(*h));
            u32 prev, n;

            ret = cetrafs_tree_bits_before_edit(inode);
            if (ret)
                goto fail;
            prev = cetrafs_bh_begin_update_crc(bh);
            n = cetrafs_le16(h->eh_entries);
            if (n && prev_end && !nmade)
                cetrafs_ei_set_range(&arr[n - 1], prev_lo, prev_end);
            arr[n] = e;
            h->eh_entries = cetrafs_cpu_to_le16(n + 1);
            ret = cetrafs_tree_edit_end(inode, bh, prev, level, false);
            if (ret)
                return ret; /* named in core now: the new nodes stay (a leak, never a share) */
            goto linked;
        }
        ret = cetrafs_tree_alloc_block(inode, &bg, &node);
        if (ret)
            goto fail;
        made[nmade++] = node;
        ret = cetrafs_write_new_node(sb, node, level, &e, 1);
        if (ret)
            goto fail;
        cetrafs_idx_set(&e, 0, 0, node);
    }

    if (p->depth >= 2 && cetrafs_tree_has_room(cetrafs_le16(raw->eh.eh_entries), true)) {
        u32 n = cetrafs_le16(raw->eh.eh_entries);

        raw->et.idx[n] = e;
        raw->eh.eh_entries = cetrafs_cpu_to_le16(n + 1);
    } else {
        cetrafs_extent_idx_t top[ARRAY_SIZE(raw->et.idx) + 1];
        u32 n = min_t(u32, cetrafs_le16(raw->eh.eh_entries), ARRAY_SIZE(raw->et.idx));

        ret = -ENOSPC; /* cetrafs_tpath_can_link() said no */
        if (p->depth >= CETRAFS_EXT_MAX_DEPTH)
            goto fail;
        memcpy(top, raw->et.idx, n * sizeof(top[0]));
        top[n] = e;
        ret = cetrafs_tree_alloc_block(inode, &bg, &node);
        if (ret)
            goto fail;
        made[nmade++] = node;
        ret = cetrafs_write_new_node(sb, node, p->depth, top, n + 1);
        if (ret)
            goto fail;
        memset(&raw->et, 0, sizeof(raw->et));
        raw->eh.eh_depth = cetrafs_cpu_to_le16(p->depth + 1);
        raw->eh.eh_entries = cetrafs_cpu_to_le16(1);
        raw->eh.eh_max = cetrafs_cpu_to_le16(ARRAY_SIZE(raw->et.idx));
        cetrafs_idx_set(&raw->et.idx[0], 0, 0 /* root: unknown by design */, node);
    }
linked:
    raw->blocks = cetrafs_cpu_to_le64(cetrafs_le64(raw->blocks) + (u64) nmade * (CETRAFS_BLOCK_SIZE / 512));
    return 0;
fail:
    for (i = 0; i < nmade; i++)
        cetrafs_free_data_block(sb, made[i]);
    cetrafs_free_data_block(sb, child);
    return ret;
}

/*
 * Depth-first over the level-'stop' nodes below the level-'level' node
 * whose 'n' entries are at 'arr', in array order, asking hit() of each. A
 * child whose entry's range excludes 'iblock' is not read (U64_MAX: none
 * is excluded; the record's slots carry no range). On a hit, 'p' holds
 * the path down to that node and 0 is returned.
 */
static int cetrafs_tpath_find_in(struct inode *inode, struct cetrafs_tpath *p, int level,
                                 const cetrafs_extent_idx_t *arr, u32 n, u64 iblock, int stop,
                                 bool (*hit)(struct buffer_head *bh, void *arg), void *arg)
{
    const int cl = level - 1;
    u32 i;

    for (i = 0; i < n; i++) {
        struct buffer_head *bh;
        u32 cn;
        int ret;

        if (level < p->depth && iblock != U64_MAX && !cetrafs_idx_may_hold(&arr[i], iblock))
            continue; /* its range rules it out: not even read */
        bh = cetrafs_read_tree_bh(inode, cetrafs_ei_child(&arr[i]), cl);
        if (!bh)
            return -EIO;
        cn = cetrafs_le16(((const cetrafs_extent_hdr_t *) bh->b_data)->eh_entries);
        cn = min_t(u32, cn, cetrafs_tree_level_cap(cl));
        p->bh[cl] = bh;
        p->slot[cl] = i;
        p->n[cl] = cn;
        if (cl > stop)
            ret = cetrafs_tpath_find_in(inode, p, cl,
                                        (const cetrafs_extent_idx_t *) (bh->b_data + sizeof(cetrafs_extent_hdr_t)), cn,
                                        iblock, stop, hit, arg);
        else
            ret = hit(bh, arg) ? 0 : -ENOENT;
        if (ret != -ENOENT)
            return ret;
        brelse(bh);
        p->bh[cl] = NULL;
    }
    return -ENOENT;
}

/*
 * The path to the first level-'stop' node (0: a leaf) that hit()
 * accepts, searching only below entries whose range may hold 'iblock'
 * (U64_MAX: every node). 0 with 'p' filled from the record down to that
 * node (the caller cetrafs_tpath_put()s it), -ENOENT when none is
 * accepted, -EIO when a block cannot be read, -EUCLEAN for a tree not
 * deeper than 'stop'. The caller holds invalidate_lock: no writer moves
 * the tree under the search.
 */
static int cetrafs_tpath_find(struct inode *inode, const cetrafs_inode_t *raw, struct cetrafs_tpath *p, u64 iblock,
                              int stop, bool (*hit)(struct buffer_head *bh, void *arg), void *arg)
{
    int ret;

    memset(p, 0, sizeof(*p));
    p->depth = cetrafs_le16(raw->eh.eh_depth);
    if (p->depth <= stop || stop < 0 || p->depth > CETRAFS_EXT_MAX_DEPTH)
        return -EUCLEAN;
    p->n[p->depth] = min_t(u32, cetrafs_le16(raw->eh.eh_entries), ARRAY_SIZE(raw->et.idx));
    ret = cetrafs_tpath_find_in(inode, p, p->depth, raw->et.idx, p->n[p->depth], iblock, stop, hit, arg);
    if (ret)
        cetrafs_tpath_put(p);
    return ret;
}

/* Is the path's leaf the tree's last one -- the leaf appends go to? */
static bool cetrafs_tpath_is_last(const struct cetrafs_tpath *p)
{
    int l;

    for (l = 0; l < p->depth; l++)
        if (p->slot[l] + 1 != p->n[l + 1])
            return false;
    return true;
}

/*
 * Something LEFT the path's leaf (a converted block, a preallocated tail),
 * so its range in its parent may now be far too wide: ranges only ever
 * widen, and a leaf that once held the tail of a preallocation advertises
 * everything to the file's end -- read by every later lookup past it
 * (write_path_cost.sh: from under 8 tree reads per lookup to 48). Its
 * whole array is in hand, so its exact range is known: narrowed, held
 * back. Only after the shrunk leaf is: a narrowed range on the device
 * must never sit over a leaf the device still has unshrunk. An UNKNOWN
 * range stays unknown (it may be the append target).
 */
static int cetrafs_tpath_narrow(struct inode *inode, struct cetrafs_tpath *p)
{
    struct buffer_head *ibh = p->depth >= 2 ? p->bh[1] : NULL;
    struct buffer_head *lbh = p->bh[0];
    cetrafs_extent_idx_t *e;
    u64 lo, hi;
    u32 prev;

    if (!ibh)
        return 0;
    e = (cetrafs_extent_idx_t *) (ibh->b_data + sizeof(cetrafs_extent_hdr_t)) + p->slot[0];
    if (!cetrafs_ei_end(e))
        return 0;
    cetrafs_leaf_array_range((const cetrafs_extent_t *) (lbh->b_data + sizeof(cetrafs_extent_hdr_t)),
                             min_t(u32, cetrafs_le16(((const cetrafs_extent_hdr_t *) lbh->b_data)->eh_entries),
                                   CETRAFS_EXT_BLOCK_MAX_LEAVES),
                             &lo, &hi);
    if (!hi || (lo == cetrafs_ei_lo(e) && hi == cetrafs_ei_end(e)))
        return 0;
    prev = cetrafs_bh_begin_update_crc(ibh);
    cetrafs_ei_set_range(e, lo, hi);
    return cetrafs_tree_edit_end(inode, ibh, prev, 1, false);
}

/* hit() for a node with a free entry, other than the block at *except
 * (NULL: none excepted). An interior is never empty and takes the test
 * caps (cetrafs_tree_has_room()). */
static bool cetrafs_node_bh_has_room(struct buffer_head *bh, void *except)
{
    bool leaf;
    u16 n;

    if (except && bh->b_blocknr == *(const sector_t *) except)
        return false;
    n = cetrafs_node_bh_entries(bh, &leaf);
    return leaf ? n < CETRAFS_EXT_BLOCK_MAX_LEAVES : n && cetrafs_tree_has_room(n, false);
}

/* Add leaf 'nleaf' [lo, hi) to interior 'dbh', keeping its last entry
 * last (the append target, if this is the last interior): the new entry
 * takes the last slot's place and the last entry moves up one. Returns
 * 0 or the error from finishing the edit (cetrafs_tree_edit_end()). */
static int cetrafs_idx_insert_keep_last(struct inode *inode, struct buffer_head *dbh, u64 lo, u64 hi, u64 nleaf)
{
    cetrafs_extent_hdr_t *h = (cetrafs_extent_hdr_t *) dbh->b_data;
    cetrafs_extent_idx_t *a = (cetrafs_extent_idx_t *) (dbh->b_data + sizeof(*h));
    const u32 prev = cetrafs_bh_begin_update_crc(dbh);
    u16 ient = cetrafs_le16(h->eh_entries);

    a[ient] = a[ient - 1];
    cetrafs_idx_set(&a[ient - 1], lo, hi, nleaf);
    h->eh_entries = cetrafs_cpu_to_le16(ient + 1);
    return cetrafs_tree_edit_end(inode, dbh, prev, 1, false);
}

/* cetrafs_tree_split_leaf(): not split, nothing changed. */
#define CETRAFS_SPLIT_NONE 1

/* TEST ONLY: the next leaf split's second step (shrinking the old leaf)
 * is refused, as a journal write refused before it lands leaves it --
 * the old leaf's image unchanged, the new leaf already named. */
static bool cetrafs_leaf_split_fail_shrink;
cetrafs_test_param(leaf_split_fail_shrink, cetrafs_leaf_split_fail_shrink, bool, 0644);
MODULE_PARM_DESC(leaf_split_fail_shrink, "TEST ONLY: the next leaf split fails after naming its new leaf");
/* TEST ONLY: a split that named its new leaf in ANOTHER interior fails
 * to narrow the old leaf's range in its own (step 1b); _unmarked leaves
 * the file unmarked, as before audit 2026-11-22 N-273 -- the control of
 * tests/kernel/split_range_fail_marks_damaged.sh. */
static bool cetrafs_leaf_split_fail_range;
cetrafs_test_param(leaf_split_fail_range, cetrafs_leaf_split_fail_range, bool, 0644);
MODULE_PARM_DESC(leaf_split_fail_range, "TEST ONLY: the next split into another interior fails narrowing the old leaf");
static bool cetrafs_leaf_split_range_unmarked;
cetrafs_test_param(leaf_split_range_unmarked, cetrafs_leaf_split_range_unmarked, bool, 0644);
MODULE_PARM_DESC(leaf_split_range_unmarked, "TEST ONLY: a failed narrowing of the old leaf leaves the file unmarked");

/*
 * Split a FULL leaf below an interior by logical range before a convert edits it.
 *
 * Without it a convert that meets a full leaf shrinks the extent in place
 * and appends the converted block (and the preallocated tail) to the last
 * leaf. Random writes into a fallocated image fill the leaf holding the
 * preallocation at once and nothing ever empties it, so every convert
 * would go to the append leaf, and every leaf filled that way would range
 * over the whole file: a lookup read about half the leaves (~94 us per
 * lookup on a 4 GiB image, against ~1 us in a written one).
 *
 * Instead the leaf's lower half, by ee_block, moves to a new leaf, and
 * both get the exact range of what they hold, so leaf ranges stay
 * disjoint and a lookup reads about one leaf.
 *
 * Order, in memory: the new leaf is written whole first; then ONE edit of
 * the interior adds its entry and tightens the old leaf's range (a
 * lookup for a moved block now finds it in the new leaf); only then are
 * the moved entries removed from the old leaf. A reader without
 * invalidate_lock (writeback, an O_DIRECT read) finds every extent in at
 * least one of the two at every instant, never in neither. On the
 * device: the new leaf is written synchronously before anything names it
 * (rule 8), and the interior and the old leaf go out in the inode's
 * boundary batch, which is atomic -- so a split runs only when it is
 * (cetrafs_journal_batch_capacity(), as cetrafs_convert_source_durable()).
 * Either crash outcome is consistent: before the batch, the old leaf
 * still holds everything and the new leaf is a leak the scrub reclaims;
 * after it, the split.
 *
 * The interior's last entry stays the leaf it was, so the leaf appends go
 * to (cetrafs_tree_append(), always UNKNOWN) does not change, and its
 * range stays unknown if it is the one split.
 *
 * Returns 0 (split: walk again), CETRAFS_SPLIT_NONE (not split -- the
 * interior full, the batch not atomic, the knob: nothing changed, and the
 * caller converts in place or appends the piece elsewhere) or an error.
 * "Not split" is not an errno: once step 1 has edited an interior, any
 * failure is an error the caller must return, and an -ENOSPC from there
 * read as "not split" would convert on into a leaf whose moved entries
 * the new one names too.
 */
static int cetrafs_tree_split_leaf(struct inode *inode,
                                   cetrafs_inode_t *raw,
                                   struct buffer_head *ibh,
                                   u32 li,
                                   struct buffer_head *lbh,
                                   bool append_target,
                                   bool *moving)
{
    struct super_block *sb = inode->i_sb;
    cetrafs_extent_hdr_t *ihdr = (cetrafs_extent_hdr_t *) ibh->b_data;
    cetrafs_extent_idx_t *iarr = (cetrafs_extent_idx_t *) (ibh->b_data + sizeof(*ihdr));
    cetrafs_extent_hdr_t *lhdr = (cetrafs_extent_hdr_t *) lbh->b_data;
    cetrafs_extent_t *larr = (cetrafs_extent_t *) (lbh->b_data + sizeof(*lhdr));
    struct buffer_head *dbh = NULL; /* the interior that takes the new leaf */
    cetrafs_extent_t *part = NULL;
    u64 *keys = NULL;
    u16 n, nl = 0, k, i, ient;
    u64 pivot, blo, bhi, ulo, uhi;
    u32 bg;
    u64 nleaf;
    int ret;

    lockdep_assert_held_write(&inode->i_mapping->invalidate_lock);
    if (cetrafs_journal_batch_capacity(sb) < CETRAFS_CONVERT_ATOMIC_MIN)
        return CETRAFS_SPLIT_NONE; /* not atomic at the boundary: see above */
    ient = cetrafs_le16(ihdr->eh_entries);
    if (ient == 0 || li >= ient)
        return CETRAFS_SPLIT_NONE;

    /* Where the new leaf goes: this interior if it has room, else any
     * other one that has (root entries carry no range, so a leaf may sit
     * under any of them). None: not split -- the append path then grows
     * a new interior, and the next split has room there. */
    if (cetrafs_tree_has_room(ient, false)) {
        get_bh(ibh);
        dbh = ibh;
    } else {
        /* Another interior at the leaf's level with room for it. */
        struct cetrafs_tpath q;
        sector_t self = ibh->b_blocknr;

        ret = cetrafs_tpath_find(inode, raw, &q, U64_MAX, 1, cetrafs_node_bh_has_room, &self);
        if (ret == -ENOENT)
            return CETRAFS_SPLIT_NONE;
        if (ret)
            return ret;
        dbh = q.bh[1];
        q.bh[1] = NULL;
        cetrafs_tpath_put(&q);
    }

    n = min_t(u16, cetrafs_le16(lhdr->eh_entries), CETRAFS_EXT_BLOCK_MAX_LEAVES);
    ret = CETRAFS_SPLIT_NONE;
    if (n < 4)
        goto out;
    part = kmalloc_array(n, sizeof(*part), GFP_NOFS);
    keys = kmalloc_array(n, sizeof(*keys), GFP_NOFS);
    ret = -ENOMEM;
    if (!part || !keys)
        goto out;
    /* The caller holds invalidate_lock: no writer edits the leaf. */
    for (i = 0; i < n; i++)
        keys[i] = cetrafs_ee_lblk(&larr[i]);
    sort(keys, n, sizeof(*keys), cetrafs_u64_cmp, NULL);
    pivot = keys[n / 2];
    for (i = 0; i < n; i++)
        if (cetrafs_ee_lblk(&larr[i]) < pivot)
            part[nl++] = larr[i];
    ret = CETRAFS_SPLIT_NONE;
    if (!nl || nl == n)
        goto out;

    ret = cetrafs_tree_block_anywhere(sb, &bg, &nleaf);
    if (ret == -ENOSPC)
        ret = CETRAFS_SPLIT_NONE; /* the volume is full: the convert's own append answers */
    if (ret)
        goto out;
    /* Named below from an interior edited in place: its bit first. */
    ret = cetrafs_tree_bits_before_edit(inode);
    if (!ret)
        ret = cetrafs_write_new_node(sb, nleaf, 0, part, nl);
    if (ret) {
        cetrafs_free_data_block(sb, nleaf);
        goto out;
    }
    cetrafs_leaf_array_range(part, nl, &blo, &bhi);

    /* What the old leaf keeps: the upper part, and its exact range. */
    for (i = 0, k = 0; i < n; i++)
        if (cetrafs_ee_lblk(&larr[i]) >= pivot)
            part[k++] = larr[i];
    cetrafs_leaf_array_range(part, k, &ulo, &uhi);

    if (unlikely(READ_ONCE(cetrafs_leaf_split_stall_ms))) {
        unsigned int ms = cetrafs_test_take(cetrafs_leaf_split_stall_ms);

        if (ms)
            msleep(min_t(unsigned int, ms, 10000)); /* test-only; see the knob */
    }
    /* From here entries move: a lockless walk may pass where they go. */
    cetrafs_tree_move_begin(inode, moving);

    /* 1. The new leaf into its interior. A lookup for a moved block now
     * finds it there; the old leaf still holds it too. */
    if (dbh == ibh) {
        /* One update: the new leaf in, and the old leaf's range
         * tightened, which only narrows to what the new leaf took over. */
        const u32 iprev = cetrafs_bh_begin_update_crc(ibh);
        u32 lpos = li == (u32) ient - 1 ? ient : li;
        u32 npos = ient - 1;

        iarr[ient] = iarr[ient - 1];
        if (READ_ONCE(cetrafs_leaf_split_place_first) && ient > 1) {
            /* test-only; see the knob. The last entry stays last. */
            iarr[ient - 1] = iarr[0];
            if (li == 0)
                lpos = ient - 1;
            npos = 0;
        }
        cetrafs_idx_set(&iarr[npos], blo, bhi, nleaf);
        if (!(append_target && lpos == ient)) {
            cetrafs_ei_set_range(&iarr[lpos], ulo, uhi);
        }
        ihdr->eh_entries = cetrafs_cpu_to_le16(ient + 1);
        ret = cetrafs_tree_edit_end(inode, ibh, iprev, 1, false);
    } else {
        ret = cetrafs_idx_insert_keep_last(inode, dbh, blo, bhi, nleaf);
        /* 1b. Then the old leaf's range in its own interior. */
        if (!ret && !append_target) {
            if (unlikely(cetrafs_test_take(cetrafs_leaf_split_fail_range))) {
                pr_info("TEST leaf_split_fail_range: ino=%llu\n", (unsigned long long) inode->i_ino);
                ret = -EIO; /* test-only; see the parameter: refused, the interior as it was */
            } else {
                const u32 iprev = cetrafs_bh_begin_update_crc(ibh);

                cetrafs_ei_set_range(&iarr[li], ulo, uhi);
                ret = cetrafs_tree_edit_end(inode, ibh, iprev, 1, false);
            }
            /* The new leaf is named in the other interior, and the old
             * leaf still holds the entries it took over: as in step 2's
             * failure below, a delete would free them twice (audit
             * 2026-11-22 N-273). */
            if (ret) {
                pr_err("ino=%llu: a leaf split named its new leaf but could not narrow the old one's range (%d) -- "
                       "the file is marked damaged\n",
                       (unsigned long long) inode->i_ino, ret);
                if (!READ_ONCE(cetrafs_leaf_split_range_unmarked))
                    cetrafs_sb_corrupt_inode(inode);
            }
        }
    }
    raw->blocks = cetrafs_cpu_to_le64(cetrafs_le64(raw->blocks) + (CETRAFS_BLOCK_SIZE / 512)); /* the new leaf */
    if (ret)
        goto out; /* the new leaf is named in core: it stays */

    /* 2. Only now the moved entries out of the old leaf. */
    if (unlikely(cetrafs_test_take(cetrafs_leaf_split_fail_shrink))) {
        ret = -EIO; /* test-only; see the parameter: refused, the old leaf as it was */
    } else {
        const u32 lprev = cetrafs_bh_begin_update_crc(lbh);

        for (i = 0, k = 0; i < n; i++)
            if (cetrafs_ee_lblk(&larr[i]) >= pivot)
                larr[k++] = larr[i];
        memset(&larr[k], 0, (size_t) (n - k) * sizeof(*larr));
        lhdr->eh_entries = cetrafs_cpu_to_le16(k);
        ret = cetrafs_tree_edit_end(inode, lbh, lprev, 0, false);
    }
    if (ret) {
        /* Step 1 named the new leaf; the old one still holds the moved
         * entries (an abort restores its image). The tree may now name
         * those blocks twice, and a delete would free them twice: the
         * file is marked damaged, which refuses its writes and keeps
         * eviction from freeing it, until fsck settles it. */
        pr_err("ino=%llu: a leaf split named its new leaf but could not shrink the old one (%d) -- the file is "
               "marked damaged\n",
               (unsigned long long) inode->i_ino, ret);
        cetrafs_sb_corrupt_inode(inode);
    } else {
        atomic64_inc(&cetrafs_leaf_splits);
    }
out:
    kfree(part);
    kfree(keys);
    brelse(dbh);
    return ret;
}

static bool cetrafs_tree_any_leaf_off;
static bool cetrafs_tree_append_room_off;
cetrafs_test_param(tree_append_room_off, cetrafs_tree_append_room_off, bool, 0644);
MODULE_PARM_DESC(tree_append_room_off,
                 "TEST ONLY: a convert at the tree's limit shrinks its leaf without first checking the append has room");


/*
 * Can the tree take 'need' more extents through cetrafs_tree_append(),
 * merging nothing? Asked BEFORE a convert shrinks a full leaf and hands
 * its pieces -- the converted block and the preallocated tail, at most
 * two extents -- to the append (CETRAFS_CONVERT_APPEND). At the tree's
 * limit that append fails only AFTER the shrink is held back: the
 * written block drops out of the map (allocated, referenced by nothing)
 * and the rest of the preallocation is given back, for a write that
 * then fails ENOSPC anyway (audit 2026-11-14 A-1). Refused here, the
 * write fails ENOSPC with nothing modified and the preallocation kept.
 *
 * Where an append can put an extent: the last leaf, a new leaf (room in
 * the last interior or the root), or -- at the limit -- any leaf with a
 * free slot (cetrafs_tree_insert_any_leaf()). Depth 0 and 1 can always
 * grow a level. The walk reads every leaf, but only at the limit, where
 * the append would walk them all too.
 *
 * 0: room. -ENOSPC: none. -EIO: a tree block could not be read.
 * -EUCLEAN: the last path is malformed, and the file is marked damaged.
 */
struct cetrafs_room_ctx {
    u32 need, avail;
};

/* hit() that counts free slots until there are 'need'. */
static bool cetrafs_leaf_room_count(struct buffer_head *lbh, void *arg)
{
    struct cetrafs_room_ctx *r = arg;
    u16 n = cetrafs_node_bh_entries(lbh, NULL);

    if (n < CETRAFS_EXT_BLOCK_MAX_LEAVES)
        r->avail += CETRAFS_EXT_BLOCK_MAX_LEAVES - n;
    return r->avail >= r->need;
}

/* TEST ONLY: the next room check finds the last path malformed;
 * _flatten answers -EIO and leaves the file unmarked, as before audit
 * 2026-11-22 N-76 -- the control of tests/kernel/append_room_malformed.sh. */
static bool cetrafs_append_room_malformed_once;
cetrafs_test_param(append_room_malformed_once, cetrafs_append_room_malformed_once, bool, 0644);
MODULE_PARM_DESC(append_room_malformed_once, "TEST ONLY: the next append room check finds the last path malformed");
static bool cetrafs_append_room_flatten;
cetrafs_test_param(append_room_flatten, cetrafs_append_room_flatten, bool, 0644);
MODULE_PARM_DESC(append_room_flatten, "TEST ONLY: a malformed last path in the room check is -EIO, the file unmarked");

static int cetrafs_tree_append_room(struct inode *inode, const cetrafs_inode_t *raw, u32 need)
{
    struct cetrafs_room_ctx r = {.need = need};
    struct cetrafs_tpath p;
    bool linkable;
    int ret;

    if (READ_ONCE(cetrafs_tree_append_room_off) || cetrafs_le16(raw->eh.eh_depth) == 0)
        return 0; /* TEST ONLY: the old order; a depth-0 tree can always grow a level */
    if (unlikely(cetrafs_test_take(cetrafs_append_room_malformed_once)))
        ret = -EUCLEAN; /* test-only; see the parameter */
    else
        ret = cetrafs_tree_last_path(inode, raw, 0, false, &p);
    if (ret && READ_ONCE(cetrafs_append_room_flatten))
        return -EIO;
    /* As the append itself answers it: a malformed tree is damage, and
     * the file is marked so its writes stop until fsck (audit 2026-11-22
     * N-76). It was flattened to -EIO here, which marked nothing. */
    if (ret == -EUCLEAN) {
        pr_err_ratelimited("ino=%llu: the extent tree's last path is malformed -- refusing to append\n",
                           (unsigned long long) inode->i_ino);
        cetrafs_sb_corrupt_inode(inode);
    }
    if (ret)
        return ret;
    r.avail = CETRAFS_EXT_BLOCK_MAX_LEAVES - min_t(u32, p.n[0], CETRAFS_EXT_BLOCK_MAX_LEAVES);
    linkable = cetrafs_tpath_can_link(raw, &p, 1);
    cetrafs_tpath_put(&p);
    if (linkable || r.avail >= need)
        return 0; /* a new leaf, or the last one, takes them */
    /* Without the any-leaf fallback only the last leaf takes appends. */
    if (READ_ONCE(cetrafs_tree_any_leaf_off) || !S_ISREG(inode->i_mode))
        return -ENOSPC;
    r.avail = 0;
    ret = cetrafs_tpath_find(inode, raw, &p, U64_MAX, 0, cetrafs_leaf_room_count, &r);
    if (!ret)
        cetrafs_tpath_put(&p);
    return ret == -ENOENT ? -ENOSPC : ret;
}

/* A convert that needs room: the append's slots checked, then its blocks
 * reserved -- both before anything is edited. */
static int cetrafs_tree_convert_need_room(struct inode *inode, const cetrafs_inode_t *raw)
{
    int ret = cetrafs_tree_append_room(inode, raw, 2);

    if (ret == -ENOSPC)
        pr_warn_ratelimited("ino=%llu: extent tree full (%u extents at most): a write into preallocated space "
                            "fails ENOSPC, nothing changed\n",
                            (unsigned long long) inode->i_ino, cetrafs_tree_max_extents());
    return ret ? ret : cetrafs_tree_resv_fill(inode);
}

static int cetrafs_tree_convert_inner(struct inode *inode,
                                      cetrafs_inode_t *raw,
                                      u64 iblock,
                                      u64 lba,
                                      u32 want,
                                      u32 *done,
                                      bool *moving)
{
    struct super_block *sb = inode->i_sb;
    struct cetrafs_convert_tail tail = { 0 };
    int ret, splits = 0;

    tail.ino = inode;

    if (cetrafs_le16(raw->eh.eh_depth) == 0) {
        ret = cetrafs_leaf_array_convert(sb, raw->et.leaf, &raw->eh.eh_entries, (u16) ARRAY_SIZE(raw->et.leaf), iblock,
                                         lba, want, done, &tail);
        if (ret == CETRAFS_CONVERT_NEED_ROOM) {
            ret = cetrafs_tree_convert_need_room(inode, raw);
            if (ret)
                return ret;
            tail.may_append = true;
            ret = cetrafs_leaf_array_convert(sb, raw->et.leaf, &raw->eh.eh_entries, (u16) ARRAY_SIZE(raw->et.leaf),
                                             iblock, lba, want, done, &tail);
        }
        if (ret == CETRAFS_CONVERT_APPEND)
            return cetrafs_tree_convert_append(inode, raw, iblock, lba, &tail);
        return ret;
    }

again:
    {
        struct cetrafs_tpath p;
        struct buffer_head *lbh;
        cetrafs_extent_hdr_t *lhdr;
        int wret;

        /* The leaf holding the block in a preallocated extent. Looked for
         * before anything is claimed: the claim (begin_update) of a leaf
         * that turns out not to hold it is released by
         * cetrafs_bh_abort_update(), which drops a CLEAN buffer's cached
         * image -- a device re-read of every leaf passed, on every later
         * lookup (write_path_cost.sh: 34000 device reads instead of 52). */
        ret = cetrafs_tpath_find(inode, raw, &p, iblock, 0, cetrafs_leaf_bh_holds_uninit, &iblock);
        if (ret)
            return ret;
        lbh = p.bh[0];
        /* Full: split it by range and look again -- the half that holds
         * the block has room now. A depth-1 leaf has no interior to split
         * into. */
        if (p.depth >= 2 && splits < 2 && cetrafs_leaf_split_wanted(inode, lbh)) {
            u32 cmax, cbefore = cetrafs_tree_leaves_if_half(inode, raw, &cmax);
            int sret = cetrafs_tree_split_leaf(inode, raw, p.bh[1], p.slot[0], lbh, cetrafs_tpath_is_last(&p), moving);

            if (!sret)
                cetrafs_tree_note_capacity(inode, raw, cbefore);
            if (sret != CETRAFS_SPLIT_NONE) {
                cetrafs_tpath_put(&p);
                if (sret)
                    return sret;
                splits++;
                goto again;
            }
        }
        /* Full enough to shrink here and append its piece elsewhere: a
         * move (cetrafs_tree_move_begin()). */
        if (cetrafs_leaf_nearly_full(lbh))
            cetrafs_tree_move_begin(inode, moving);
        const u32 prev_crc = cetrafs_bh_begin_update_crc(lbh);
        lhdr = (cetrafs_extent_hdr_t *) lbh->b_data;
        ret = cetrafs_leaf_array_convert(sb, (cetrafs_extent_t *) (lbh->b_data + sizeof(*lhdr)), &lhdr->eh_entries,
                                         CETRAFS_EXT_BLOCK_MAX_LEAVES, iblock, lba, want, done, &tail);
        if (ret == CETRAFS_CONVERT_NEED_ROOM || (ret && ret != CETRAFS_CONVERT_APPEND)) {
            cetrafs_bh_abort_update(lbh);
            cetrafs_tpath_put(&p);
            if (ret != CETRAFS_CONVERT_NEED_ROOM)
                return ret;
            ret = cetrafs_tree_convert_need_room(inode, raw);
            if (ret)
                return ret;
            tail.may_append = true;
            goto again;
        }
        /*
         * Published even on CETRAFS_CONVERT_APPEND: the leaf WAS modified
         * (the extent no longer covers this block), and it must be before
         * the block is appended elsewhere in the tree. Missing that at
         * depth 2 once let -EAGAIN escape to block_write_begin, which
         * io_uring reads as "retry": a worker spinning in D state.
         *
         * A regular file's leaf is held back for its durability boundary:
         * a journal write is three device cache flushes, and a VM image
         * preallocated by fallocate() takes this path on EVERY 4 KiB guest
         * write (measured: 6.8 IOPS, 148 flushes per 40 writes). A
         * directory has no boundary and is journaled now
         * (cetrafs_tree_hold_back()).
         */
        wret = cetrafs_tree_edit_end(inode, lbh, prev_crc, 0, true);
        if (!wret && ret == CETRAFS_CONVERT_APPEND) {
            wret = cetrafs_convert_source_durable(inode, lbh);
            if (!wret)
                wret = cetrafs_tpath_narrow(inode, &p);
            if (wret) /* the shrink is held back: the block is in no extent */
                cetrafs_convert_lost_block(inode, iblock, tail.len, wret);
        }
        cetrafs_tpath_put(&p);
        if (wret)
            return wret;
        if (ret == CETRAFS_CONVERT_APPEND)
            return cetrafs_tree_convert_append(inode, raw, iblock, lba, &tail);
        return 0;
    }
}

/* TEST ONLY: the reserve goes back after every convert, as before
 * (tests/kernel/tree_resv_kept.sh's control). */
static bool cetrafs_tree_resv_keep_off;
cetrafs_test_param(tree_resv_keep_off, cetrafs_tree_resv_keep_off, bool, 0644);
MODULE_PARM_DESC(tree_resv_keep_off, "TEST ONLY: a convert's unused tree reserve is freed after every convert");

/*
 * Convert 'iblock' from preallocated to initialised, wherever in the
 * tree it lives. Mirrors cetrafs_tree_append()'s shape: the inline root
 * at depth 0, the right leaf under the matching interiors deeper.
 *
 * External leaf blocks go out through the journal, exactly as the
 * append path does -- this rewrites a block the tree already points at,
 * so a torn write would corrupt a live leaf.
 *
 * The only entry point. Guarantees CETRAFS_CONVERT_APPEND never reaches
 * a caller: any path inside that forgets to act on it is a bug here,
 * caught once and loudly, instead of an errno handed to the VFS.
 *
 * -ENOENT means the block is not in a preallocated extent here (so the
 * caller's lookup and this disagree -- it falls back rather than
 * guessing). A full leaf is split or the converted piece appended
 * elsewhere, not refused. -ENOSPC: the whole tree is full, or the tree
 * blocks the change needs cannot be reserved -- both asked before
 * anything is edited (cetrafs_tree_convert_need_room()), so nothing
 * changed.
 *
 * 'moving': set when the convert moved entries (cetrafs_tree_move_begin());
 * the caller ends the move once the new record is staged.
 */
static int cetrafs_tree_convert(struct inode *inode, cetrafs_inode_t *raw, u64 iblock, u64 lba, u32 want, u32 *done,
                                bool *moving)
{
    /* A split rewrites a LEAF and can leave the record's depth, entry
     * count and block count untouched -- the key cannot see it. */
    cetrafs_inode_ext_cache_drop(inode);

    int ret;

    *done = 0;
    ret = cetrafs_deferred_room(inode); /* before anything is edited */
    if (ret)
        return ret;
    ret = cetrafs_tree_convert_inner(inode, raw, iblock, lba, want, done, moving);
    /* What an append did not take stays for the next convert (F-5),
     * given back at the write close; a refused convert gives it back
     * now, so an ENOSPC leaves the volume as it found it. */
    if (ret < 0 || READ_ONCE(cetrafs_tree_resv_keep_off))
        cetrafs_tree_resv_release(inode);
    if (WARN_ON_ONCE(ret == CETRAFS_CONVERT_NEED_ROOM))
        ret = -EIO;
    if (ret == 0 && *done == 0)
        *done = 1; /* belt: a path that converted without saying so */

    if (WARN_ON_ONCE(ret == CETRAFS_CONVERT_APPEND)) {
        pr_err("tree convert: a leaf-full signal escaped unhandled for ino=%llu block %llu -- please report\n",
               (unsigned long long) inode->i_ino, iblock);
        return -EIO;
    }
    return ret;
}

/*
 * The tree is at its limit -- full at its deepest, every interior on
 * the last path full and no root slot for another -- but leaves below it are not: a range split
 * (cetrafs_tree_split_leaf()) leaves both halves part full. The append
 * then fills ANY leaf with a free slot, so the tree holds at least as
 * many extents as an append-only one, whose leaves all filled. A lookup
 * pays for it only at the limit: the leaf taken over gets an UNKNOWN
 * range, read by every lookup from then on.
 *
 * UNKNOWN, not widened, and the interior held back BEFORE the leaf: the
 * rule of the append to the last leaf (cetrafs_tree_append()), so a
 * boundary that is not atomic -- one written in place, block by block --
 * never puts the leaf on the device under a range that skips the new
 * extent. Root entries carry no range.
 *
 * -ENOSPC: every leaf is full too -- the tree really is.
 */
cetrafs_test_param(tree_any_leaf_off, cetrafs_tree_any_leaf_off, bool, 0644);
MODULE_PARM_DESC(tree_any_leaf_off, "TEST ONLY: a full tree returns ENOSPC instead of filling free leaf slots");

atomic64_t cetrafs_tree_any_leaf_inserts = ATOMIC64_INIT(0);

static int cetrafs_tree_insert_any_leaf(struct inode *inode,
                                        cetrafs_inode_t *raw,
                                        u64 iblock,
                                        u64 lba,
                                        u32 count,
                                        bool uninit,
                                        bool *merged,
                                        u32 *leaf_count)
{
    struct cetrafs_tpath p;
    struct buffer_head *lbh;
    cetrafs_extent_hdr_t *lhdr;
    u16 before;
    u32 lprev;
    int ret;

    if (READ_ONCE(cetrafs_tree_any_leaf_off) || !S_ISREG(inode->i_mode))
        return -ENOSPC;
    lockdep_assert_held_write(&inode->i_mapping->invalidate_lock);
    ret = cetrafs_tpath_find(inode, raw, &p, U64_MAX, 0, cetrafs_node_bh_has_room, NULL);
    if (ret)
        return ret == -ENOENT ? -ENOSPC : ret;
    lbh = p.bh[0];
    lhdr = (cetrafs_extent_hdr_t *) lbh->b_data;
    /* 1. The interior: this leaf's range made UNKNOWN, held back first. */
    ret = cetrafs_tpath_cover(inode, &p, iblock, count);
    if (!ret) {
        /* 2. The extent into the leaf. The caller holds invalidate_lock:
         * nobody else edits it, so the room just seen is still there. */
        before = cetrafs_le16(lhdr->eh_entries);
        lprev = cetrafs_bh_begin_update_crc(lbh);
        ret = cetrafs_leaf_array_insert((cetrafs_extent_t *) (lbh->b_data + sizeof(*lhdr)), &lhdr->eh_entries,
                                        CETRAFS_EXT_BLOCK_MAX_LEAVES, iblock, lba, count, uninit);
        if (ret) {
            cetrafs_bh_abort_update(lbh);
        } else {
            *merged = cetrafs_le16(lhdr->eh_entries) == before;
            *leaf_count = cetrafs_le16(lhdr->eh_entries);
            ret = cetrafs_tree_edit_end(inode, lbh, lprev, 0, true);
            if (!ret)
                atomic64_inc(&cetrafs_tree_any_leaf_inserts);
        }
    }
    cetrafs_tpath_put(&p);
    return ret;
}

static int cetrafs_tree_append_inner(struct inode *inode,
                               cetrafs_inode_t *raw,
                               u64 iblock,
                               u64 lba,
                               u32 count,
                               bool uninit,
                               bool *merged,
                               u32 *leaf_count)
{
    struct super_block *sb = inode->i_sb;
    int ret;

    *merged = false;
    *leaf_count = 0;

    /* ---- depth 0: inline array ---- */
    if (cetrafs_le16(raw->eh.eh_depth) == 0) {
        u16 before = cetrafs_le16(raw->eh.eh_entries);

        ret = cetrafs_leaf_array_insert(raw->et.leaf, &raw->eh.eh_entries, ARRAY_SIZE(raw->et.leaf), iblock, lba,
                                        count, uninit);
        if (ret == 0) {
            *merged = (cetrafs_le16(raw->eh.eh_entries) == before);
            return 0;
        }
        if (ret != -ENOSPC)
            return ret;

        /* inline full: spill to depth 1 (one external leaf). */
        {
            u32 ext_bg;
            u64 new_leaf;
            cetrafs_extent_t tmp[ARRAY_SIZE(raw->et.leaf) + 1];
            u16 n = min_t(u16, before, ARRAY_SIZE(raw->et.leaf));

            ret = cetrafs_tree_alloc_block(inode, &ext_bg, &new_leaf);
            if (ret)
                return ret;

            __le16 ntmp;

            memcpy(tmp, raw->et.leaf, (size_t) n * sizeof(tmp[0]));
            ntmp = cetrafs_cpu_to_le16(n);
            ret = cetrafs_leaf_array_insert(tmp, &ntmp, ARRAY_SIZE(tmp), iblock, lba, count, uninit);
            n = cetrafs_le16(ntmp);
            if (ret) { /* n+1 <= 5 always fits */
                cetrafs_free_data_block(sb, new_leaf);
                return ret;
            }
            ret = cetrafs_write_new_node(sb, new_leaf, 0, tmp, n);
            if (ret) {
                cetrafs_free_data_block(sb, new_leaf);
                return ret;
            }
            memset(&raw->et, 0, sizeof(raw->et));
            raw->eh.eh_depth = cetrafs_cpu_to_le16(1);
            raw->eh.eh_entries = cetrafs_cpu_to_le16(1);
            raw->eh.eh_max = cetrafs_cpu_to_le16(ARRAY_SIZE(raw->et.idx));
            cetrafs_idx_set(&raw->et.idx[0], 0, 0 /*unknown: depth 1 has one leaf*/, new_leaf);
            raw->blocks = cetrafs_cpu_to_le64(cetrafs_le64(raw->blocks) + (CETRAFS_BLOCK_SIZE / 512));
            *leaf_count = n;
            return 0;
        }
    }

    /*
     * Depth >= 1: from here the new reference goes into an EXTERNAL tree
     * block edited in place -- for a regular file left dirty in the block
     * device's cache until the close/fsync boundary, for a directory
     * journaled at once. Either way it can reach the device before the
     * allocation bitmap bit for the block it names: the block device's
     * own flusher writes dirty buffers in whatever order it likes, and
     * the bit was set in cache, not written through. A crash then leaves a tree naming
     * a block every node reads as FREE (rule 8;
     * tests/kernel/leaf_before_bitmap.sh, 3 of 3 rounds before this).
     * So no tree block is edited while any allocation bit is still only
     * in cache -- for a regular file, by holding the edit back
     * (cetrafs_tree_bits_before_edit()). Depth 0 needs nothing: its only
     * reference is the record, whose publish has the same flush as its
     * choke point.
     */
    ret = cetrafs_tree_bits_before_edit(inode);
    if (ret)
        return ret;

    /* ---- depth 1 and deeper: the last leaf, at the end of the last path ---- */
    {
        struct cetrafs_tpath p;
        struct buffer_head *lbh;
        cetrafs_extent_hdr_t *lhdr;
        u64 full_lo = 0, full_hi = 0; /* the full last leaf's range, if a new leaf follows it */
        u64 new_leaf;
        u32 bg, before;
        cetrafs_extent_t one;

        ret = cetrafs_tree_last_path(inode, raw, 0, false, &p);
        if (ret == -EUCLEAN) {
            pr_err_ratelimited("ino=%llu: the extent tree's last path is malformed -- refusing to append\n",
                               (unsigned long long) inode->i_ino);
            cetrafs_sb_corrupt_inode(inode);
        }
        if (ret)
            return ret;
        lbh = p.bh[0];
        lhdr = (cetrafs_extent_hdr_t *) lbh->b_data;
        before = cetrafs_le16(lhdr->eh_entries);

        const u32 prev_crc = cetrafs_bh_begin_update_crc(lbh);
        ret = cetrafs_leaf_array_insert((cetrafs_extent_t *) (lbh->b_data + sizeof(*lhdr)), &lhdr->eh_entries,
                                        CETRAFS_EXT_BLOCK_MAX_LEAVES, iblock, lba, count, uninit);
        if (ret == 0) {
            /* The leaf's range in its parent first: a merge lengthens an
             * extent without adding one, and a range left behind lets a
             * lookup SKIP the leaf that holds the block. */
            ret = cetrafs_tpath_cover(inode, &p, iblock, count);
            if (ret) {
                cetrafs_bh_abort_update(lbh);
                cetrafs_tpath_put(&p);
                return ret;
            }
            *merged = cetrafs_le16(lhdr->eh_entries) == before;
            *leaf_count = cetrafs_le16(lhdr->eh_entries);
            /* A regular file's leaf is republished at the next durability
             * boundary (close, fsync, writeback): 256 merges/MiB make this
             * the growing-file hot path, and a journal entry per insert
             * was 1996 of them per 2000 splitting writes. A directory's is
             * journaled now (cetrafs_tree_hold_back()). */
            ret = cetrafs_tree_edit_end(inode, lbh, prev_crc, 0, true);
            cetrafs_tpath_put(&p);
            return ret;
        }
        /* The full leaf stops taking appends: it can be given an exact
         * range, from this node's copy -- everything the device's can
         * hold, so the range can only over-advertise. */
        cetrafs_leaf_array_range((const cetrafs_extent_t *) (lbh->b_data + sizeof(*lhdr)),
                                 min_t(u32, cetrafs_le16(lhdr->eh_entries), CETRAFS_EXT_BLOCK_MAX_LEAVES), &full_lo,
                                 &full_hi);
        cetrafs_bh_abort_update(lbh);
        if (ret != -ENOSPC) {
            cetrafs_tpath_put(&p);
            return ret;
        }

        /* No room for another leaf anywhere up the path: any leaf with a
         * free slot takes the extent (cetrafs_tree_insert_any_leaf()). */
        if (!cetrafs_tpath_can_link(raw, &p, 1)) {
            cetrafs_tpath_put(&p);
            return cetrafs_tree_insert_any_leaf(inode, raw, iblock, lba, count, uninit, merged, leaf_count);
        }

        /* Last leaf full: a fresh leaf holding the extent, linked last. */
        cetrafs_ee_init(&one, iblock, count, uninit, lba);
        ret = cetrafs_tree_alloc_block(inode, &bg, &new_leaf);
        if (!ret) {
            ret = cetrafs_write_new_node(sb, new_leaf, 0, &one, 1);
            if (ret)
                cetrafs_free_data_block(sb, new_leaf); /* named by nothing */
            else
                ret = cetrafs_tpath_link(inode, raw, &p, 1, full_lo, full_hi, new_leaf);
        }
        cetrafs_tpath_put(&p);
        if (ret)
            return ret;
        raw->blocks = cetrafs_cpu_to_le64(cetrafs_le64(raw->blocks) + (CETRAFS_BLOCK_SIZE / 512)); /* the new leaf */
        *leaf_count = 1;
        return 0;
    }
}


/*
 * TEST ONLY: check, at every append, that the writer holds the lock that
 * serialises this inode's tree -- invalidate_lock for a regular file
 * (faults, write_begin, defrag, punch/truncate/fallocate all take it:
 * CLAUDE.md rule 18), the inode's i_rwsem for a directory, whose only
 * tree writer is cetrafs_dir_add_entry() under the VFS's directory lock
 * (directories have no mmap and no preallocation, so invalidate_lock
 * guards nothing there). The lockdep asserts in the tree sit behind
 * S_ISREG gates and state the regular-file half; no test kernel has
 * lockdep, so this is the stand-in (tree_lock_violations in info;
 * tests/kernel/tree_writer_lock.sh). It is weaker than lockdep:
 * rwsem_is_locked() asks whether ANY task holds the lock, not this one
 * (a module cannot ask "do I hold it" -- the owner word's flag bits are
 * private to the rwsem code, and a shared holder has no owner), so an
 * append missing its lock while another task holds it -- a fault or a
 * truncate on the same file, a lookup holding a directory's i_rwsem
 * shared -- counts as clean. It finds a missing lock only where one
 * actor works an inode at a time, which is how its suite runs it.
 * tree_lock_check_dir_inval is the control: it expects invalidate_lock
 * of a directory too.
 */
static bool cetrafs_tree_lock_check;
cetrafs_test_param(tree_lock_check, cetrafs_tree_lock_check, bool, 0644);
MODULE_PARM_DESC(tree_lock_check, "TEST ONLY: count tree appends whose writer lacks the inode type's tree lock");
static bool cetrafs_tree_lock_check_dir_inval;
cetrafs_test_param(tree_lock_check_dir_inval, cetrafs_tree_lock_check_dir_inval, bool, 0644);
MODULE_PARM_DESC(tree_lock_check_dir_inval, "TEST ONLY: the tree lock check expects invalidate_lock of a directory too");
atomic64_t cetrafs_tree_lock_violations = ATOMIC64_INIT(0);

static void cetrafs_tree_writer_check(struct inode *inode)
{
    bool ok;

    if (likely(!READ_ONCE(cetrafs_tree_lock_check)))
        return;
    if (S_ISDIR(inode->i_mode) && !READ_ONCE(cetrafs_tree_lock_check_dir_inval))
        ok = rwsem_is_locked(&inode->i_rwsem);
    else
        ok = rwsem_is_locked(&inode->i_mapping->invalidate_lock);
    if (!ok) {
        atomic64_inc(&cetrafs_tree_lock_violations);
        pr_warn_ratelimited("TEST tree_lock_check: ino=%llu mode=%o appended without its tree lock\n",
                            (unsigned long long) inode->i_ino, inode->i_mode & S_IFMT);
    }
}

static int cetrafs_tree_append(struct inode *inode,
                               cetrafs_inode_t *raw,
                               u64 iblock,
                               u64 lba,
                               u32 count,
                               bool uninit,
                               bool *merged,
                               u32 *leaf_count)
{
    u32 max, before;
    int ret;

    cetrafs_tree_writer_check(inode);
    before = cetrafs_tree_leaves_if_half(inode, raw, &max);
    ret = cetrafs_tree_append_inner(inode, raw, iblock, lba, count, uninit, merged, leaf_count);

    if (!ret)
        cetrafs_tree_note_capacity(inode, raw, before);
    return ret;
}

/*
 * Map (or allocate) one logical block of an inode, returning its LBA --
 * cetrafs_get_block() for callers that want the block number rather than
 * a mapped buffer_head. dir.c uses it so directories grow through the
 * same extent machinery regular files do: contiguous blocks merge into
 * the previous extent, and a 5th extent spills the tree out of the
 * record into leaf blocks, at any depth the tree allows. Returns -ENOENT
 * if the block isn't mapped and create is false.
 */
int cetrafs_inode_map_block(struct inode *inode, u64 iblock, bool create, u64 *out_lba)
{
    struct buffer_head tmp;
    int ret;

    memset(&tmp, 0, sizeof(tmp));
    tmp.b_size = CETRAFS_BLOCK_SIZE;

    ret = cetrafs_get_block(inode, iblock, &tmp, create ? 1 : 0);
    if (ret)
        return ret;
    if (!buffer_mapped(&tmp)) {
        if (create)
            pr_warn_ratelimited("ino=%llu: logical block %llu unmapped after create\n", (unsigned long long) inode->i_ino,
                                iblock);
        return create ? -EIO : -ENOENT;
    }

    *out_lba = tmp.b_blocknr;
    return 0;
}

/* Existing-block mappings handed back by cetrafs_get_block(), and the
 * blocks they covered. blocks == calls means every caller is being made
 * to come back per 4 KiB; blocks > calls means the contiguous-run
 * mapping is working. Exposed in procfs so a test can tell the
 * difference without a profiler. Module-wide, so assert on a delta. */

atomic64_t cetrafs_map_calls = ATOMIC64_INIT(0);
atomic64_t cetrafs_map_blocks = ATOMIC64_INIT(0);

/* Blocks claimed per speculative run; 0 restores one allocator call per
 * block. 256 == 1 MiB. PERF: docs/PERFORMANCE.md */
static unsigned int cetrafs_alloc_run_blocks = 256;
module_param_named(alloc_run_blocks, cetrafs_alloc_run_blocks, uint, 0644);
MODULE_PARM_DESC(alloc_run_blocks, "blocks reserved per speculative allocation run (0 disables)");

/* A streaming file's run doubles from alloc_run_blocks up to this --
 * see cetrafs_inode_next_run_len(). */
static unsigned int cetrafs_alloc_run_max_blocks = 4096;
module_param_named(alloc_run_max_blocks, cetrafs_alloc_run_max_blocks, uint, 0644);
MODULE_PARM_DESC(alloc_run_max_blocks, "largest speculative run a streaming file grows to, in blocks");

/* TEST ONLY: stall a mapping that found an unwritten block between the
 * tree read and its verdict, so a conversion lands in between
 * (tests/kernel/buffered_pending_race.sh). */
static unsigned int cetrafs_pending_race_delay_ms;
cetrafs_test_param(pending_race_delay_ms, cetrafs_pending_race_delay_ms, uint, 0644);
MODULE_PARM_DESC(pending_race_delay_ms, "TEST ONLY: stall get_block after the tree says unwritten");

/*
 * G-1: convert preallocated space a UNIT at a time, not a block at a
 * time. Every first write into a preallocated extent split it -- one
 * extent, or two for a middle block, per 4 KiB -- so scattered first
 * writes reached the per-file extent ceiling (A-1) after about a GiB of
 * scatter. Converting the aligned unit around the write (512 KiB by
 * default) leaves the next writes into that unit nothing to convert, and
 * written units merge with their written neighbours.
 *
 * The unit's other blocks were never written: they are zeroed on the
 * device first (WRITE ZEROES; a device without it gets no widening), and
 * only then is the whole unit marked written -- the same order as the
 * data the convert is for (rule 8). Never a block someone else is
 * writing:
 *   - one an O_DIRECT write in flight has mapped: its data may have
 *     landed, its completion not yet run -- the unit is left alone
 *     (cetrafs_unit_dio_busy());
 *   - one pending (a buffered or mapped write a boundary converts): at
 *     the boundary itself (CONVERT_PENDING) its data was written back
 *     with the whole set before any flip, so it is marked written with
 *     the unit and NOT zeroed; anywhere else its data may still be in a
 *     page, and the unit is left alone.
 * Both are added under invalidate_lock, held here exclusively. And only
 * within the one preallocated extent the written block is in.
 */
/*
 * The unit is the MOUNT's (cetrafs_sb_unit_blocks(): the sparse_unit=
 * option, or from the device -- cetrafs_unit_auto()). This TEST ONLY
 * parameter overrides it for every mount when non-zero; the harness pins
 * it so the suites keep one fixed unit whatever the device.
 */
static unsigned int cetrafs_convert_unit_blocks;
cetrafs_test_param(convert_unit_blocks, cetrafs_convert_unit_blocks, uint, 0644);
MODULE_PARM_DESC(convert_unit_blocks,
                 "TEST ONLY: blocks marked written together on a first write into preallocated space, and allocated together on one into a sparse hole (power of two, 1-256; 1 = off; 0 = the mount's, default)");

/* The unit in force on 'sb': the override, else the mount's. */
static u32 cetrafs_unit_of(struct super_block *sb)
{
    u32 u = READ_ONCE(cetrafs_convert_unit_blocks);

    return u ? u : cetrafs_sb_unit_blocks(sb);
}

atomic64_t cetrafs_convert_widened = ATOMIC64_INIT(0);
atomic64_t cetrafs_convert_unit_busy = ATOMIC64_INIT(0);

/* TEST ONLY: the convert's zeroing reads our row first, as before
 * (tests/kernel/convert_zero_unwitnessed.sh). */
static bool cetrafs_convert_zero_witness;
cetrafs_test_param(convert_zero_witness, cetrafs_convert_zero_witness, bool, 0644);
MODULE_PARM_DESC(convert_zero_witness, "TEST ONLY: a convert's zeroing asks the device about the fence first");

static int cetrafs_convert_zero(struct super_block *sb, u64 lba, u64 count)
{
    /* Through the range-checked issuer (class 50): inside one Block
     * Group's data region, and NOUNMAP -- a thin array must keep the
     * space a preallocation reserved. Not witnessed: the blocks are this
     * file's own, next to the write that converts them
     * (cetrafs_zeroout_issue()). */
    return cetrafs_zeroout_issue(sb, lba, count, false, READ_ONCE(cetrafs_convert_zero_witness));
}

/* Zero the blocks of [first, first + count) (at 'plba') that are not
 * pending; pending ones are skipped, their data landed (the caller's
 * mode says so) -- or, with !pending_landed, any pending one is -EBUSY. */
static int cetrafs_convert_zero_side(struct inode *inode, u64 first, u64 plba, u32 count, bool pending_landed)
{
    u64 b = first, end = (u64) first + count;
    u64 pf, pl;

    while (b < end) {
        u64 stop = end;

        if (!cetrafs_pending_next(inode, b, &pf, &pl) && pf < end) {
            if (!pending_landed)
                return -EBUSY;
            stop = pf;
        }
        if (stop > b) {
            int ret = cetrafs_convert_zero(inode->i_sb, plba + (b - first), stop - b);

            if (ret)
                return ret;
        }
        if (stop == end)
            break;
        b = (u64) pl + 1; /* past the pending run: its data is on the device */
    }
    return 0;
}

/*
 * A unit that a convert had to split: a block written while a sibling's
 * write into the same unit was still in flight (cetrafs_unit_dio_busy())
 * was converted alone, leaving the unit as three extents, and the
 * single-extent test below then refused it on every later write -- one
 * more split each. A sparse file's units (cetrafs_sparse_unit_alloc())
 * made that the common case under concurrent O_DIRECT, and a thin image
 * reached the extent ceiling sooner than with no units at all (audit
 * 2026-11-15 F-18).
 *
 * So a later write into such a unit heals it: when every block of the
 * unit is mapped at its place in the one run the unit was allocated as,
 * and none still preallocated is in flight, those are zeroed and
 * converted here, the caller converts its own, and the written pieces
 * merge back into one extent. Same rules as the widening: zeroed before
 * marked written, never a block someone else is writing.
 *
 * Returns true when the unit was healed except for the caller's range.
 */
static bool cetrafs_convert_heal_off;
cetrafs_test_param(convert_heal_off, cetrafs_convert_heal_off, bool, 0644);
MODULE_PARM_DESC(convert_heal_off, "TEST ONLY: a split unit is never converted whole again");

atomic64_t cetrafs_convert_healed = ATOMIC64_INIT(0);
static bool cetrafs_convert_heal(struct inode *inode, cetrafs_inode_t *raw, u64 iblock, u64 lba, u32 want, u64 ws,
                                 u64 we, bool pending_landed, bool *moving)
{
    u64 base = lba - (iblock - ws), b;
    int pass;

    if (READ_ONCE(cetrafs_convert_heal_off))
        return false;
    /* Pass 0 checks the whole unit; pass 1 zeroes and pass 2 converts
     * its preallocated pieces outside [iblock, iblock + want). */
    for (pass = 0; pass < 3; pass++) {
        for (b = ws; b < we;) {
            u64 plba = 0, end;
            u32 run = 0;
            bool uninit = false, found = false;

            if (b >= iblock && b < (u64) iblock + want) {
                b = (u64) iblock + want;
                continue;
            }
            if (cetrafs_tree_lookup(inode, raw, b, &plba, &run, &uninit, &found, false) || !found ||
                !run || plba != base + (b - ws))
                return false; /* not the unit's own run: leave it */
            end = min_t(u64, b + run, we);
            if (b < iblock)
                end = min_t(u64, end, iblock);
            if (uninit) {
                if (pass == 0 && cetrafs_unit_dio_busy(inode, b, (u32) (end - b))) {
                    atomic64_inc(&cetrafs_convert_unit_busy);
                    return false;
                }
                if (pass == 1 &&
                    cetrafs_convert_zero_side(inode, b, plba, (u32) (end - b), pending_landed))
                    return false; /* not all zeroed: nothing marked written yet */
                if (pass == 2) {
                    u32 done = 0;

                    if (cetrafs_tree_convert(inode, raw, b, plba, (u32) (end - b), &done, moving) ||
                        !done)
                        return false; /* what converted is zeroed and written: consistent */
                    end = b + min_t(u64, done, end - b);
                }
            }
            b = end;
        }
    }
    atomic64_inc(&cetrafs_convert_healed);
    return true;
}


/* TEST ONLY: a batch's plan records its units without sending their
 * zeroing -- the broken plan tests/kernel/dio_convert_batch.sh must catch
 * (the units' other blocks then read the device's old bytes). */
static bool cetrafs_cv_plan_skip_zero;
cetrafs_test_param(cv_plan_skip_zero, cetrafs_cv_plan_skip_zero, bool, 0644);
MODULE_PARM_DESC(cv_plan_skip_zero, "TEST ONLY: a convert batch's plan marks units zeroed without zeroing them");

static bool cetrafs_cv_plan_has(const struct cetrafs_cv_plan *p, u64 ws, u64 lws, u32 unit, u64 iblock, u32 want)
{
    u32 i;

    for (i = 0; i < p->n; i++)
        if (p->u[i].ws == ws && p->u[i].lws == lws && p->u[i].unit == unit && p->u[i].iblock == iblock &&
            p->u[i].want == want)
            return true;
    return false;
}

/* cetrafs_convert_zero_side(), queued into the plan's batch instead of
 * waited for. Never past a pending block (the CONVERT mode's rule). */
static int cetrafs_convert_zero_side_plan(struct inode *inode, struct cetrafs_cv_plan *p, u64 first, u64 plba,
                                          u32 count)
{
    u64 pf, pl;

    if (!count)
        return 0;
    if (!cetrafs_pending_next(inode, first, &pf, &pl) && pf < first + count)
        return -EBUSY;
    if (READ_ONCE(cetrafs_cv_plan_skip_zero))
        return 0; /* TEST ONLY: see the parameter */
    return cetrafs_zeroout_batch_add(inode->i_sb, &p->zb, plba, count, READ_ONCE(cetrafs_convert_zero_witness));
}

/* [iblock, iblock + want) at lba is about to be converted: widen it to
 * the aligned unit when the unit is free to take. */
static void cetrafs_convert_widen(struct inode *inode, cetrafs_inode_t *raw, u64 iblock, u64 lba, u32 want,
                                  bool pending_landed, bool *moving, u64 *cv_iblock, u64 *cv_lba, u32 *cv_want)
{
    u32 unit = cetrafs_unit_of(inode->i_sb), run = 0;
    u64 ws, we, lws = 0;
    bool uninit = false, found = false;
    struct cetrafs_cv_plan *plan = S_ISREG(inode->i_mode) ? cetrafs_inode_cv_plan(inode) : NULL;

    if (unit <= 1 || unit > 256 || !is_power_of_2(unit) || !want)
        return;
    ws = iblock & ~(u64) (unit - 1);
    we = round_up((u64) iblock + want, (u64) unit);
    if (we - ws == want)
        return;
    /* The whole unit in the written block's own preallocated extent:
     * the block at its start is uninit, at the matching address, with
     * the run reaching the unit's end. */
    if (cetrafs_tree_lookup(inode, raw, ws, &lws, &run, &uninit, &found, false) || !found || !uninit ||
        lws + (iblock - ws) != lba || run < we - ws) {
        /* A heal zeroes and converts as it goes: the CONVERT pass's, never the plan's. */
        if (we - ws == unit && !(plan && plan->planning))
            (void) cetrafs_convert_heal(inode, raw, iblock, lba, want, ws, we, pending_landed, moving);
        return;
    }
    if (cetrafs_unit_dio_busy(inode, ws, cetrafs_run_off(ws, unit, iblock)) ||
        cetrafs_unit_dio_busy(inode, iblock + want, (u32) (we - iblock - want))) {
        if (!(plan && plan->planning))
            atomic64_inc(&cetrafs_convert_unit_busy);
        return;
    }
    if (plan && plan->planning) {
        /* Queue the unit's zeroing; the CONVERT pass widens to it. A
         * side that cannot be queued leaves the unit unplanned: the
         * CONVERT pass then zeroes it alone, or converts the block
         * alone, exactly as without a plan. */
        if (pending_landed || plan->n >= CETRAFS_CV_PLAN_UNITS)
            return;
        if (cetrafs_convert_zero_side_plan(inode, plan, ws, lws, cetrafs_run_off(ws, unit, iblock)) ||
            cetrafs_convert_zero_side_plan(inode, plan, iblock + want, lba + want, (u32) (we - iblock - want)))
            return;
        plan->u[plan->n].ws = ws;
        plan->u[plan->n].lws = lws;
        plan->u[plan->n].unit = unit;
        plan->u[plan->n].iblock = iblock;
        plan->u[plan->n].want = want;
        plan->n++;
        atomic64_inc(&cetrafs_cv_planned);
        return;
    }
    if (plan && !pending_landed && cetrafs_cv_plan_has(plan, ws, lws, unit, iblock, want)) {
        /* Zeroed by the batch, under this same hold of the lock. */
    } else {
        int zret = cetrafs_convert_zero_side(inode, ws, lws, cetrafs_run_off(ws, unit, iblock), pending_landed);

        if (!zret)
            zret = cetrafs_convert_zero_side(inode, iblock + want, lba + want, (u32) (we - iblock - want),
                                             pending_landed);
        if (zret == -EBUSY)
            atomic64_inc(&cetrafs_convert_unit_busy);
        if (zret)
            return; /* not all zeroed: the unit is not marked written; the block alone is */
    }
    *cv_iblock = ws;
    *cv_lba = lws;
    *cv_want = (u32) (we - ws);
    atomic64_inc(&cetrafs_convert_widened);
}

/* The run [ulba, +unit) just allocated for a sparse unit reads as zeros
 * on the device. 0, or the error: the run is then freed (nothing names
 * it yet) and -EOPNOTSUPP means "allocate the block alone" -- a device
 * that cannot zero in place. */
static int cetrafs_sparse_unit_zero(struct super_block *sb, u64 ulba, u32 unit)
{
    int ret = cetrafs_convert_zero(sb, ulba, unit);

    if (ret) {
        atomic64_inc(&cetrafs_sparse_unit_zero_failed);
        cetrafs_free_data_extent(sb, ulba, unit); /* named by nothing: never appended */
    }
    return ret;
}

static bool cetrafs_sparse_unit_off;
cetrafs_test_param(sparse_unit_off, cetrafs_sparse_unit_off, bool, 0644);
MODULE_PARM_DESC(sparse_unit_off, "TEST ONLY: a first write into a sparse hole allocates its block alone");

/* TEST ONLY: units tried on a device that cannot zero them, so each
 * one's zeroing fails and its run is freed
 * (tests/kernel/sparse_unit_no_split.sh, W forced). */
static bool cetrafs_sparse_unit_zeroes_check_off;
cetrafs_test_param(sparse_unit_zeroes_check_off, cetrafs_sparse_unit_zeroes_check_off, bool, 0644);

/* TEST ONLY: an O_DIRECT write into a hole allocates one block per
 * call, as before (tests/kernel/dio_hole_run.sh's control). */
static bool cetrafs_dio_hole_run_off;
cetrafs_test_param(dio_hole_run_off, cetrafs_dio_hole_run_off, bool, 0644);
MODULE_PARM_DESC(dio_hole_run_off, "TEST ONLY: an O_DIRECT write into a hole maps one block per call");

atomic64_t cetrafs_dio_hole_runs = ATOMIC64_INIT(0);
atomic64_t cetrafs_dio_hole_run_blocks = ATOMIC64_INIT(0);

atomic64_t cetrafs_sparse_units = ATOMIC64_INIT(0);
atomic64_t cetrafs_sparse_unit_zero_failed = ATOMIC64_INIT(0);
/*
 * A first write into a SPARSE file's hole allocates the aligned unit
 * around it (convert_unit_blocks, 512 KiB by default) as one extent, its
 * block in place inside it. Per block, scattered first writes -- a
 * database, a guest filesystem on a thin image -- made one extent each
 * (A-1, G-1).
 *
 * The caller zeroes the whole run and only then appends it, WRITTEN
 * (cetrafs_sparse_unit_zero()): nothing names the run before its zeros
 * are on the device, and the write that allocated it is an overwrite
 * with nothing to convert. Completed is not durable, but the extent is
 * not either until a boundary publishes it, and each one flushes the
 * cache first (CETRAFS_FL_RECORD_PRE, CETRAFS_FL_BATCH_PRE) -- the same
 * cover the convert's zeroing had (rule 8;
 * tests/kernel/sparse_unit_alloc.sh checks the zeros, not the order). Allocated preallocated instead, the unit was
 * zeroed at the write's convert in two pieces, one each side of the
 * block, one after the other, under the file's invalidate_lock: two
 * device round trips per first write with every other first write into
 * the file waiting behind them, ~1,000 a second at any queue depth
 * (docs/PERFORMANCE.md section 28). A unit born written also cannot be
 * split by a sibling write still in flight (F-18): that write is an
 * overwrite.
 *
 * Only where the whole unit is a hole inside i_size AND the block before
 * the write is one: a write right after mapped data is a sequential fill,
 * which merges into the extent before it and must not pay a zeroing for
 * blocks it is about to write anyway. Block 0 likewise. The check is one
 * range walk, on the allocation path only -- once per unit, not per
 * mapped block.
 *
 * 0 with the unit start and LBA set when [start, start + unit) was
 * allocated as one run; anything else: allocate the block alone.
 */
/*
 * The allocator's cursor group (cetrafs_alloc_pick_bg()) is kept for as
 * long as it has a free block, to pack groups full; near its end it has
 * blocks but no run a unit long. A unit refused there went in as a single
 * block, which left its unit partly mapped for good: every later first
 * write into it was a single block too, each one chopping the cursor
 * group further. Measured on a random 4k fill of an 8 GiB sparse file:
 * 3,270 units refused this way became 3,328 partly mapped units and
 * 20,120 single-block allocations, half the file's 33,139 extents
 * (docs/PERFORMANCE.md section 29).
 *
 * So a unit the cursor group cannot hold is placed in another group this
 * node owns: where the last one went first, then the first with a unit's
 * worth of free blocks by its cached count -- a group without them is
 * passed over on the descriptor alone, its bitmap never searched. The
 * cursor itself is left alone; its fragments still take the single
 * blocks that need no unit. Nothing is claimed for a unit: none anywhere
 * is -ENOSPC, and the block goes alone as before.
 */
static u32 cetrafs_sparse_unit_bg; /* advisory: where the last unit found room */
atomic64_t cetrafs_sparse_unit_elsewhere = ATOMIC64_INIT(0);
/* TEST ONLY: a unit the cursor group cannot hold goes in as a single
 * block, as before (tests/kernel/sparse_unit_elsewhere.sh's control). */
static bool cetrafs_sparse_unit_one_bg;
cetrafs_test_param(sparse_unit_one_bg, cetrafs_sparse_unit_one_bg, bool, 0644);
MODULE_PARM_DESC(sparse_unit_one_bg, "TEST ONLY: a sparse unit is tried in the allocator's cursor group only");

/* TEST ONLY: no Block Group is claimed from the pool for a unit
 * (tests/kernel/sparse_unit_pool.sh's control). */
static bool cetrafs_sparse_unit_claim_off;
cetrafs_test_param(sparse_unit_claim_off, cetrafs_sparse_unit_claim_off, bool, 0644);
MODULE_PARM_DESC(sparse_unit_claim_off, "TEST ONLY: a unit no held group has room for is never given a pool group");

static int cetrafs_sparse_unit_other_bg(struct super_block *sb, u32 skip, u32 unit, u64 *ulba);

/*
 * No held group has a run a unit long: a group from the pool
 * (cetrafs_alloc_claim_pool_bg()), which then is where units go next
 * (cetrafs_sparse_unit_bg, tried first by the next one's other_bg). A
 * claim another thread made meanwhile answers -EAGAIN and that group,
 * tried once.
 *
 * A pool with no Block Group -- always, on a volume of one Block Group
 * per Zone Group, mkfs's usual shape -- claims one more Zone Group
 * (cetrafs_alloc_claim_zg_for_run()) and looks at the held groups again.
 * Without it every first write went down the converting single-block
 * path until the held group was full by count, which a fragmented one
 * is not (tests/kernel/sparse_unit_claim_zg.sh: 20 of 20).
 */
static int cetrafs_sparse_unit_pool(struct super_block *sb, int seen, u32 unit, u64 *ulba)
{
    u32 bg;
    int ret = cetrafs_alloc_claim_pool_bg(sb, seen, &bg);

    if (ret == -EAGAIN) /* another thread's claim since: its group */
        return cetrafs_sb_bg_is_ours(sb, bg) ? cetrafs_alloc_data_run(sb, bg, unit, ulba) : -ENOSPC;
    if (ret == -ENOSPC) {
        ret = cetrafs_alloc_claim_zg_for_run(sb, seen);
        if (!ret || ret == -EAGAIN) /* ours, or another thread's since 'seen' */
            return cetrafs_sparse_unit_other_bg(sb, U32_MAX, unit, ulba);
    }
    if (ret)
        return ret == -EINTR ? ret : -ENOSPC;
    ret = cetrafs_alloc_data_run(sb, bg, unit, ulba);
    if (!ret) {
        WRITE_ONCE(cetrafs_sparse_unit_bg, bg);
        atomic64_inc(&cetrafs_sparse_unit_elsewhere);
    }
    return ret;
}

static int cetrafs_sparse_unit_other_bg(struct super_block *sb, u32 skip, u32 unit, u64 *ulba)
{
    u32 hint = READ_ONCE(cetrafs_sparse_unit_bg), b;
    int ret;

    if (hint != skip && cetrafs_sb_bg_is_ours(sb, hint) && !cetrafs_alloc_data_run(sb, hint, unit, ulba))
        goto found;
    for (b = cetrafs_sb_next_owned_bg(sb, 0); b != U32_MAX; b = cetrafs_sb_next_owned_bg(sb, b + 1)) {
        u64 total, free;

        if (b == skip || b == hint || cetrafs_bg_data_block_stats(sb, b, &total, &free) || free < unit)
            continue;
        ret = cetrafs_alloc_data_run(sb, b, unit, ulba);
        if (!ret) {
            WRITE_ONCE(cetrafs_sparse_unit_bg, b);
            goto found;
        }
        if (ret != -ENOSPC && ret != -EAGAIN)
            return ret;
        cond_resched();
    }
    return -ENOSPC;
found:
    atomic64_inc(&cetrafs_sparse_unit_elsewhere);
    return 0;
}

/* The unit a first write into a sparse hole allocates, in blocks; 0 when
 * none is (the stock of zeroed units, prezero.c, follows it). */
u32 cetrafs_sparse_unit_size(struct super_block *sb)
{
    u32 unit = cetrafs_unit_of(sb);

    if (READ_ONCE(cetrafs_sparse_unit_off) || unit <= 1 || unit > 256 || !is_power_of_2(unit))
        return 0;
    return unit;
}

/*
 * Which unit this device wants, when the mount leaves it to the device
 * (sparse_unit=auto): what a first write into a hole or into preallocated
 * space pays is zeroing in place (WRITE ZEROES) of the unit around it.
 *
 * Where zeroing writes the zeros -- spinning disks -- its cost grows with
 * the size: each 64 KiB write paid for 448 KiB more, and a fill into
 * preallocated images ran at 118 IOPS with 512 KiB units and 529 with
 * 64 KiB. Where it does not -- a FC array zeroing without moving data --
 * the larger unit is free and saves conversions: 64 KiB units cost the
 * same fill 20-33% (docs/PERFORMANCE.md section 42). So: 64 KiB on a
 * device that says it is rotational, 512 KiB otherwise.
 *
 * The device's flag, not a timing: a probe at mount measured 400 us for
 * both sizes on the spinning-disk volume, whose cache absorbs one zeroing
 * at idle and not the thousands of a fill. The flag can be wrong the
 * other way -- some iSCSI targets call every LUN rotational -- and
 * sparse_unit=512 is then the answer.
 */
bool cetrafs_sb_rotational(struct super_block *sb)
{
    /* The flag itself: bdev_nonrot() became bdev_rot() in 7.1, the flag
     * behind both did not change. */
    return bdev_get_queue(sb->s_bdev)->limits.features & BLK_FEAT_ROTATIONAL;
}

u32 cetrafs_unit_auto(struct super_block *sb)
{
    return cetrafs_sb_rotational(sb) ? 16 : 128;
}

/*
 * *prezeroed: the unit came from the mount's stock of units zeroed ahead
 * (cetrafs_prezero_take()) and is already zeros on the device; 'hold'
 * then covers it on the reservation registry until the caller has it in
 * the map or freed, and the caller unpublishes it.
 */
/* TEST ONLY: a write starting a unit after any mapped block keeps the
 * block path, as before the stream hint (cetrafs_inode_alloc_end()). */
static bool cetrafs_sparse_unit_seq_by_map;
cetrafs_test_param(sparse_unit_seq_by_map, cetrafs_sparse_unit_seq_by_map, bool, 0644);
MODULE_PARM_DESC(sparse_unit_seq_by_map, "TEST ONLY: a first write starting a unit after any mapped block allocates the block alone");

static int cetrafs_sparse_unit_alloc(struct inode *inode, const cetrafs_inode_t *raw, sector_t iblock,
                                     enum cetrafs_gb_mode mode, u32 *out_unit, u64 *ws, u64 *ulba,
                                     struct cetrafs_resv_span *hold, bool *prezeroed)
{
    struct super_block *sb = inode->i_sb;
    u32 unit = cetrafs_unit_of(sb), bg_id;
    u64 lo;
    int ret, seen;

    if (READ_ONCE(cetrafs_sparse_unit_off) || !S_ISREG(inode->i_mode) ||
        (mode != CETRAFS_GB_DIO && mode != CETRAFS_GB_BUF) || unit <= 1 || unit > 256 || !is_power_of_2(unit) ||
        !iblock)
        return -EAGAIN;
    *ws = iblock & ~(u64) (unit - 1);
    /* Inside the file's size: a thin image's size is fixed, and that is
     * the case this is for. Past it, a small file grew a unit's worth of
     * written zeros beyond its end. */
    if (*ws + unit > CETRAFS_MAX_FILE_BLOCKS || (*ws + unit) * CETRAFS_BLOCK_SIZE > (u64) i_size_read(inode))
        return -EAGAIN;
    /* The unit, and -- for a write starting it -- the block before, when
     * that block is where this node's last allocation in the file ended:
     * a sequential fill keeps the block path (it merges, and must not
     * zero what it is about to write). A random first write that only
     * happens to start a unit after an allocated one is not a stream:
     * sent down the block path it was the one first write in 128 that
     * converted, and each convert retired the file's read-path map. */
    lo = *ws == iblock && (READ_ONCE(cetrafs_sparse_unit_seq_by_map) || cetrafs_inode_alloc_end(inode) == iblock ||
                           (!READ_ONCE(cetrafs_sparse_unit_stream_by_alloc) && cetrafs_inode_write_end(inode) == iblock))
             ? iblock - 1
             : *ws;
    if (cetrafs_tree_range_mapped(inode, raw, lo, *ws + unit) != 0)
        return -EAGAIN;
    /* The convert widens a unit by zeroing it (WRITE ZEROES). A device
     * without that never widens, and each first write then split the
     * unit into three extents where a block alone made one (F-18). */
    if (!bdev_write_zeroes_sectors(sb->s_bdev) && !READ_ONCE(cetrafs_sparse_unit_zeroes_check_off))
        return -EAGAIN;
    /* Where the file's offset says (place.c), when offset placement is
     * on: zeroed by the caller, as a unit from the allocator is. */
    if (!cetrafs_place_unit(inode, *ws, unit, ulba)) {
        *out_unit = unit;
        return 0;
    }
    /* Zeroed ahead, when the stock has one: no device round trip here. */
    if (cetrafs_prezero_take(sb, unit, ulba, hold)) {
        *prezeroed = true;
        *out_unit = unit;
        return 0;
    }
    seen = cetrafs_alloc_pool_claims(sb);
    if (cetrafs_alloc_pick_bg(sb, &bg_id))
        return -EAGAIN;
    ret = cetrafs_alloc_data_run(sb, bg_id, unit, ulba);
    if (ret == -ENOSPC && !READ_ONCE(cetrafs_sparse_unit_one_bg))
        ret = cetrafs_sparse_unit_other_bg(sb, bg_id, unit, ulba);
    if (ret == -ENOSPC && !READ_ONCE(cetrafs_sparse_unit_one_bg) && !READ_ONCE(cetrafs_sparse_unit_claim_off))
        ret = cetrafs_sparse_unit_pool(sb, seen, unit, ulba);
    if (ret)
        return -EAGAIN; /* no run that long anywhere: the block alone, through the full path */
    *out_unit = unit;
    return 0;
}

/* TEST ONLY: the next convert that continues a short one fails as if
 * its room could not be made -- tests/kernel/convert_loop_fail_keeps.sh,
 * with convert_loop_drop_progress as its control. */
static bool cetrafs_convert_loop_fail_once;
cetrafs_test_param(convert_loop_fail_once, cetrafs_convert_loop_fail_once, bool, 0644);
MODULE_PARM_DESC(convert_loop_fail_once, "TEST ONLY: the next continued convert of a short one fails ENOSPC");
static bool cetrafs_convert_loop_drop_progress;
cetrafs_test_param(convert_loop_drop_progress, cetrafs_convert_loop_drop_progress, bool, 0644);
MODULE_PARM_DESC(convert_loop_drop_progress,
                 "TEST ONLY: a continued convert that fails drops what the converts before it changed");

static int __cetrafs_get_block(struct inode *inode,
                               sector_t iblock,
                               struct buffer_head *bh_result,
                               int create,
                               bool reader,
                               enum cetrafs_gb_mode mode)
{
    u32 nalloc = 1; /* blocks this call allocated */
    u32 mapped = 1; /* of them, from iblock on, this call maps */
    u64 hole_end = 0; /* on a miss: [iblock, hole_end) is a hole (0 unknown) */
    u32 egen;
    u32 want = 1, converted = 1, ahead = 0;
    struct super_block *sb = inode->i_sb;
    cetrafs_inode_t raw;
    u64 lba;
    u32 bg_id = U32_MAX; /* a placed block picks no group: the slow-alloc debug line */
    u32 run = 1; /* contiguous blocks mappable from iblock (see below) */
    bool found, merged, uninit = false;
    bool dio_prealloc = false;
    bool born_written = false; /* a sparse unit: zeroed, appended written, nothing to convert */
    struct cetrafs_xmap_key xpre = {0}; /* born_written: the map key before its append */
    u32 xgen = 0;
    u64 xws = 0, xlba = 0;
    bool fresh_record = false, tree_reader = reader; /* B-12: see the record read below */
    u32 prun = 0; /* pending blocks from iblock (see the lookup below) */
    bool relooked = false;
    unsigned int move_seq;
    int move_reruns = 0;
    bool moving = false;
    u32 leaf_count;
    s64 journaled0; /* cetrafs_tree_journaled_now before the append */
    int ret;

    /* The extent tree addresses logical blocks with 48 bits (ee_block
     * and ee_block_hi), so a block number at or past 2^48
     * (CETRAFS_MAX_FILE_BLOCKS) cannot be recorded -- it would truncate
     * and alias a low offset of the same file. sb->s_maxbytes is clamped by
     * the same ceiling so the VFS refuses these before they get here;
     * this is the backstop that makes the truncation impossible rather
     * than merely unreachable, and it costs one compare. */
    if ((u64) iblock >= CETRAFS_MAX_FILE_BLOCKS)
        return -EFBIG;

    /*
     * A DIRECTORY has no exclusive write lock -- any node may be
     * mutating it right now -- and __cetrafs_write_raw_inode() is a blind
     * full-record write, so growing a directory from a stale cached
     * record silently REVERTS whatever a peer just changed in it: size,
     * mtime, nlink, and dirent_seq. Reverting dirent_seq is the
     * damaging one (a peer then trusts stale cached dirent blocks and
     * resurrects removed entries).
     *
     * A regular file is normally NOT exposed: this node holds its
     * cross-node write lock (default lock), or is the sole opener
     * (nofilelock, where only the access rule of docs/internal/BASICS.md
     * keeps a peer from writing it), so no peer is changing its record --
     * which is why this read stays cached on the growing-file hot path. The exception
     * is a cross-node handoff: a peer rewriting this file's record (its
     * depth, leaf pointer, inline extents) while we map through a stale
     * cached copy sends the guest's I/O to the wrong physical blocks
     * (silent corruption). cetrafs_lock_held_for_write_locally() answers
     * "is the cache trustworthy": true while we hold the lock (default) or
     * are the sole opener (nofilelock), false once a peer also has the file
     * open -- the live-migration window; the presence verdict is re-read at
     * most once a second (cetrafs_inode_foreign_opener_cached()) -- in
     * which case read fresh,
     * exactly as a directory always does. The extent tree itself is gated
     * identically in cetrafs_read_tree_bh(). This is the read half of what
     * makes nofilelock both safe across a handoff and fast when alone.
     */
    /* A pure READ asks a different question -- may a reader trust its
     * cache? -- answered by cetrafs_lock_read_cache_trusted(). So does a
     * shared-lock OVERWRITE: it maps written blocks only, allocates and
     * publishes nothing, and what a stale map could send it to is a
     * block this file still has -- every path that frees or moves one
     * refuses while this node is in the file (the reader's argument,
     * cetrafs_lock_read_cache_trusted()). Asking the writer's question
     * made it re-read the record and every tree block from the device
     * on each call while a peer had the image open -- the whole
     * live-migration pre-copy, twice per overwrite (audit 2026-11-15
     * B-12). */
    if (mode == CETRAFS_GB_OVERWRITE && !READ_ONCE(cetrafs_read_trust_writer_defers))
        reader = true;
    if (S_ISDIR(inode->i_mode) ||
        !(reader ? cetrafs_lock_read_cache_trusted(inode) : cetrafs_lock_held_for_write_locally(inode))) {
        cetrafs_invalidate_raw_inode(sb, inode->i_ino);
        fresh_record = !reader && S_ISREG(inode->i_mode);
    }

relookup:
    move_seq = cetrafs_tree_move_sample(inode); /* before the record: a move may stage a new root */
    egen = cetrafs_inode_ext_cache_gen(inode); /* likewise: a drop from here on refuses the hole store */
    ret = cetrafs_read_raw_inode_overlaid(sb, inode, &raw); /* torn-read-safe vs a concurrent publish */
    if (ret)
        return ret;
    /* A writer in the migration window: the record just came from the
     * device, and its stamp decides whether the cached tree under it
     * still stands (cetrafs_lock_alloc_tree_trusted(), B-12). */
    tree_reader = reader || (fresh_record && cetrafs_lock_alloc_tree_trusted(inode, &raw));
    /* The device's file sector may lag this node's own in-flight writes:
     * overlay the pending shadow (v0x0005) so this mapping sees every
     * extent the hot path has already handed out. */

    /* The inline root holds at most ARRAY_SIZE(leaf) (== ARRAY_SIZE(idx))
     * entries at every depth; a corrupt-but-checksum-valid eh_entries past
     * that must be rejected here, before the append path indexes the inline
     * array by it (see cetrafs_leaf_array_insert's own guard). */
    /*
     * IDENTITY before geometry. The read above is allowed to come from
     * the cache (that is the growing-file hot path, see the comment
     * over the invalidate), and a cached record can belong to a file
     * that no longer exists: a peer may have deleted it and reused the
     * inode NUMBER for something else. Mapping blocks from that record
     * sends this file's I/O to another file's extents, and the blind
     * __cetrafs_write_raw_inode() further down would then publish the
     * dead file's tree. That is silent data corruption, not staleness.
     *
     * Costs one 64-bit compare and no I/O -- the record is already in
     * hand -- which is why it belongs here rather than behind a
     * forced-fresh read the per-block path cannot afford. The same
     * comparison already guards defrag.c:295 and three paths in
     * inode.c; get_block was the one place that mapped blocks without
     * it. -ESTALE makes the VFS retry through a fresh lookup, which
     * re-instantiates the inode (cetrafs_refresh_vfs_inode_if_newer()
     * unhashes it on exactly this mismatch).     *
     * DEFENCE IN DEPTH, and not demonstrable on one kernel -- said
     * plainly rather than implied. The lookup path repairs identity
     * FIRST: d_revalidate -> refresh_vfs_inode_if_newer() -> generation
     * mismatch -> remove_inode_hash(), so the next iget instantiates an
     * object already carrying the new generation and this compare
     * matches. Verified with inode_block_poke's "bumpgen" (changes the
     * generation and nothing else, so a directory does not fail ENOTDIR
     * at lookup first): the record is repaired before any mapping
     * happens and this branch never runs. It earns its place only where
     * an inode reaches here WITHOUT a lookup in front of it, which is
     * the two-node window -- so it belongs to ctest/, like the
     * write_inode gap documented in inode.c.
     */
    if (cetrafs_le64(raw.generation) != cetrafs_inode_get_generation(inode)) {
        pr_warn_ratelimited(
            "ino=%llu: record generation %llu != in-core %llu -- the number was reused; refusing to map\n",
            (unsigned long long) inode->i_ino, (unsigned long long) cetrafs_le64(raw.generation),
            (unsigned long long) cetrafs_inode_get_generation(inode));
        return -ESTALE;
    }

    if (cetrafs_le16(raw.eh.eh_magic) != CETRAFS_EXT_MAGIC || cetrafs_le16(raw.eh.eh_depth) > CETRAFS_EXT_MAX_DEPTH ||
        cetrafs_le16(raw.eh.eh_entries) > ARRAY_SIZE(raw.et.leaf))
        return -EIO;

    /* A reader of a spilled tree with no current map builds one first,
     * when nobody else is (cetrafs_xmap_build()); its blocks are read
     * under the same trust the lookup below would use. */
    if (reader && S_ISREG(inode->i_mode) && cetrafs_le16(raw.eh.eh_depth) && cetrafs_tree_cache_trusted(inode, true) &&
        !cetrafs_inode_xmap_current(inode, &raw) && cetrafs_inode_xmap_build_begin(inode))
        cetrafs_xmap_build(inode, &raw, move_seq, egen);

    /* A read may be answered from a remembered hole; a mapping that may
     * allocate never is (cetrafs_inode_ext_cache_lookup_hole()). */
    ret = cetrafs_tree_lookup_hole(inode, &raw, iblock, &lba, &run, &uninit, &found, tree_reader, &hole_end, !create);
    if (ret)
        return ret;
    /* A miss while a tree move ran is not believed: the walk may have
     * passed where the extent went (cetrafs_tree_move_begin()). Read the
     * record again and walk again; never answer "hole" from a walk a move
     * overlapped -- at the bound, fail. A writer holds invalidate_lock,
     * so no move overlaps its walk and this never fires for it. */
    if (!found && cetrafs_tree_move_overlapped(inode, move_seq)) {
        if (++move_reruns > CETRAFS_TREE_MOVE_RERUNS) {
            pr_err_ratelimited("ino=%llu: block %llu: every lookup overlapped an extent-tree move (%d tries) -- "
                               "refusing to answer\n",
                               (unsigned long long) inode->i_ino, (unsigned long long) iblock, move_reruns - 1);
            return -EIO;
        }
        cetrafs_tree_move_backoff();
        goto relookup;
    }
    /* A shared-lock overwrite maps written blocks only (enum
     * cetrafs_gb_mode, OVERWRITE). A pending block is uninit in the tree,
     * so it is refused here too, before the pending-set mapping below
     * could make it data for this write. */
    if (mode == CETRAFS_GB_OVERWRITE && (!found || uninit)) {
        if (!create)
            return 0; /* not written: the caller takes the exclusive path */
        pr_err_ratelimited("ino=%llu: block %llu is not written under a shared-lock overwrite -- refusing to allocate\n",
                           (unsigned long long) inode->i_ino, (unsigned long long) iblock);
        return -EIO;
    }
    /* A buffered write's block, not yet converted: data to this node
     * (enum cetrafs_gb_mode) -- to a reader, a DIO, writeback, a second
     * write into the block -- and never re-zeroed as new. */
    if (found && uninit && mode != CETRAFS_GB_CONVERT && mode != CETRAFS_GB_CONVERT_PENDING &&
        mode != CETRAFS_GB_CONVERT_PLAN && S_ISREG(inode->i_mode)) {
        if (unlikely(cetrafs_pending_race_delay_ms))
            msleep(cetrafs_pending_race_delay_ms);
        prun = cetrafs_pending_run(inode, iblock);
        if (prun) {
            uninit = false;
            run = min_t(u32, run ? run : 1, prun);
        } else if (!relooked) {
            /*
             * Conversion marks the block written, THEN drops it from
             * the set (cetrafs_convert_pending_locked()). Landing
             * between the tree read above and this miss, it leaves
             * "unwritten" and "not pending" -- zeros over written
             * data. A miss caused by the conversion's clear is ordered
             * after its flip, so one more lookup sees the block
             * written. Only an unwritten block pays for it.
             *
             * Not reachable today -- every mapper is serialised
             * against conversion: O_DIRECT reads by i_rwsem, buffered
             * reads and faults by invalidate_lock, writeback by the
             * conversion's own flush (buffered_pending_race.sh shows
             * the first three). Here for the first one that is not.
             */
            relooked = true;
            smp_rmb(); /* pairs with the smp_wmb() before cetrafs_pending_clear() */
            goto relookup;
        }
    }
    if (found && uninit && !create) {
        /*
         * Preallocated by fallocate(ALLOCATE) and never written: the
         * blocks are ours and on the bitmap, but their CONTENTS are
         * whatever the previous owner left. Leave the buffer unmapped
         * so the VFS serves zeroes, exactly as it does for a hole --
         * mapping it would hand the reader another file's deleted
         * data, which is a disclosure bug, not stale content.
         */
        return 0;
    }
    if (found && uninit && mode == CETRAFS_GB_DIO) {
        /* Mapped as it is; the completion converts it once the data is
         * on the device (enum cetrafs_gb_mode). Widened to the rest of
         * the preallocated extent like any other mapping. */
        u64 w = bh_result->b_size >> inode->i_blkbits;

        map_bh(bh_result, sb, lba);
        if (w > 1 && run > 1)
            bh_result->b_size = (size_t) min_t(u64, w, run) << inode->i_blkbits;
        ret = cetrafs_dio_mark_convert(inode, bh_result, iblock);
        if (ret)
            return ret;
        atomic64_inc(&cetrafs_map_calls);
        atomic64_add(bh_result->b_size >> inode->i_blkbits, &cetrafs_map_blocks);
        return 0;
    }
    if (found && uninit && mode == CETRAFS_GB_BUF) {
        /* Mapped as it is and remembered; converted at the next
         * durability boundary, once its data is on the device. New:
         * whatever the write does not cover is zeroed in the page. */
        u64 w = bh_result->b_size >> inode->i_blkbits;
        u32 n = (u32) ((w > 1 && run > 1) ? min_t(u64, w, run) : 1);

        ret = cetrafs_pending_add(inode, iblock, n);
        if (ret)
            return ret;
        map_bh(bh_result, sb, lba);
        bh_result->b_size = (size_t) n << inode->i_blkbits;
        set_buffer_new(bh_result);
        atomic64_inc(&cetrafs_map_calls);
        atomic64_add(n, &cetrafs_map_blocks);
        return 0;
    }
    if (found && uninit) {
        /*
         * First write into a block fallocate(ALLOCATE) reserved. The
         * blocks are already ours and already on the bitmap, so nothing
         * is allocated here -- the extent is split so that just this
         * block reads as real data while the rest stays preallocated.
         *
         * The inode record is republished because the split changed the
         * map (at depth 0 it changed the record itself; deeper it
         * changed raw->blocks accounting only, but the leaf write is
         * already journalled above).
         */
        /* How many blocks may we answer with? b_size on the way in is
         * the caller's window; map_bh() overwrites it, so capture it
         * first. The run from the lookup bounds it to this extent. */
        want = (u32) min_t(u64, bh_result->b_size >> inode->i_blkbits, run ? run : 1);
        if (!want)
            want = 1;
        if (mode == CETRAFS_GB_CONVERT_PLAN) {
            u64 pi = iblock, pl = lba;
            u32 pw = want;

            /* The widening's decision, its zeroing queued in the plan;
             * nothing converted, nothing staged. */
            cetrafs_convert_widen(inode, &raw, iblock, lba, want, false, &moving, &pi, &pl, &pw);
            bh_result->b_size = (size_t) want << inode->i_blkbits;
            return 0;
        }
        {
            u64 cv_iblock = iblock;
            u32 cv_want = want;
            u64 cv_lba = lba;

            if (mode == CETRAFS_GB_CONVERT || mode == CETRAFS_GB_CONVERT_PENDING)
                cetrafs_convert_widen(inode, &raw, iblock, lba, want, mode == CETRAFS_GB_CONVERT_PENDING, &moving,
                                      &cv_iblock, &cv_lba, &cv_want);
            ahead = cetrafs_run_off(cv_iblock, cv_want, iblock);
            ret = cetrafs_tree_convert(inode, &raw, cv_iblock, cv_lba, cv_want, &converted, &moving);
            /* A convert may stop short (a split with one free slot hands
             * the rest back), possibly before iblock: go on from where it
             * stopped until the caller's block is in. Counted from the
             * unit's start, so the blocks before iblock are not this
             * call's to report, and no more than the caller asked for. */
            while (!ret && converted <= ahead) {
                u32 more = 0;

                if (WARN_ON_ONCE(converted >= cv_want)) {
                    ret = -EIO;
                    break;
                }
                /* What the converts so far did is consistent and may
                 * already be held back on the device: a shrunk leaf, a
                 * root grown to name a new one -- and that root is only
                 * in 'raw'. Stage it before the next convert, so one
                 * that fails cannot discard it and leave the moved
                 * extents named by nothing (audit 2026-11-22 N-272). A
                 * directory has no preallocated extents to convert. */
                if (!S_ISDIR(inode->i_mode) && !READ_ONCE(cetrafs_convert_loop_drop_progress)) {
                    cetrafs_inode_fd_stage(inode, &raw);
                    inode->i_blocks = cetrafs_le64(raw.blocks);
                    mark_inode_dirty(inode);
                }
                if (unlikely(cetrafs_test_take(cetrafs_convert_loop_fail_once))) {
                    pr_info("TEST convert_loop_fail_once: ino=%llu, a continued convert at %llu fails\n",
                            (unsigned long long) inode->i_ino, (unsigned long long) (cv_iblock + converted));
                    ret = -ENOSPC;
                    break;
                }
                ret = cetrafs_tree_convert(inode, &raw, cv_iblock + converted, cv_lba + converted, cv_want - converted,
                                           &more, &moving);
                converted += more;
            }
            if (!ret)
                converted = min_t(u32, converted - ahead, want);
        }
        if (ret)
            cetrafs_tree_move_end(inode, &moving); /* nothing below stages it: what moved stays in core */
        if (ret == -ENOENT) {
            /* The lookup said preallocated and the tree says otherwise:
             * a disagreement we must not paper over by allocating a
             * second block for an already-mapped offset. */
            pr_err_ratelimited("ino=%llu: block %llu reported preallocated but no such extent found\n",
                               (unsigned long long) inode->i_ino, (unsigned long long) iblock);
            return -EIO;
        }
        if (ret)
            return ret;

        /* v0x0005: a regular file's updated map goes to the in-core
         * shadow (published at the next durability boundary); the device
         * record is never dirtied from here. A DIRECTORY, whose record
         * is namespace-owned end to end, publishes whole and sync under
         * the lock the caller holds. */
        if (S_ISDIR(inode->i_mode)) {
            ret = cetrafs_write_raw_inode_self(inode, &raw);
            cetrafs_tree_move_end(inode, &moving);
            if (ret)
                return ret;
        } else {
            cetrafs_inode_fd_stage(inode, &raw);
            /* A split that spilled grew the tree by a leaf (raw.blocks):
             * the count the publish merges from is the in-core one, and
             * leaving it behind published the record a leaf short. */
            inode->i_blocks = cetrafs_le64(raw.blocks);
            mark_inode_dirty(inode);
            /* The new record -- a root the move may have grown -- is now
             * what a lookup reads: the move is over. */
            cetrafs_tree_move_end(inode, &moving);
        }

        map_bh(bh_result, sb, lba);
        set_buffer_new(bh_result); /* undefined contents until this write lands */
        /* Report the whole converted run: map_bh() set b_size to one
         * block, so widen after it, exactly as the already-allocated
         * path below does. This is what stops a 1 MiB write becoming
         * 256 tree walks. */
        if (converted > 1)
            bh_result->b_size = (size_t) converted << inode->i_blkbits;
        /* Count this path too: it is a mapping like any other, and
         * map_blocks/map_calls is exactly the ratio that says whether
         * the convert is run-wise. Leaving it uncounted hid the
         * one-block-per-call behaviour from every counter we had. */
        atomic64_inc(&cetrafs_map_calls);
        atomic64_add(bh_result->b_size >> inode->i_blkbits, &cetrafs_map_blocks);
        return 0;
    }
    if (found) {
        /*
         * Report the whole contiguous run, clamped to what the caller
         * asked for. b_size on the way IN is the maximum the caller
         * wants mapped; map_bh() then overwrites it with exactly one
         * block, so the widening must come after it.
         *
         * Clamping is not an optimisation, it is required: the buffered
         * paths (__block_write_begin, block_read_full_folio) hand us a
         * REAL buffer_head belonging to a folio, sized to one block, and
         * widening that past what they asked for corrupts it. They ask
         * for one block, so they keep getting one. Only the callers that
         * actually offer a bigger window -- blockdev_direct_IO and
         * mpage_writepages -- see a bigger answer. Same contract as
         * ext4's _ext4_get_block(). PERF(11): docs/PERFORMANCE.md
         */
        u64 want = bh_result->b_size >> inode->i_blkbits;

        map_bh(bh_result, sb, lba);
        if (want > 1 && run > 1)
            bh_result->b_size = (size_t) min_t(u64, want, run) << inode->i_blkbits;

        atomic64_inc(&cetrafs_map_calls);
        atomic64_add(bh_result->b_size >> inode->i_blkbits, &cetrafs_map_blocks);
        return 0;
    }
    if (!create) {
        /* Hole: leave unmapped, reader sees zeros -- and remember it,
         * so the next block of it does not walk the tree again (the DIO
         * code and readahead ask for a hole one block at a time). Only
         * a miss that is believed gets here: one a tree move overlapped
         * re-ran above. */
        if (hole_end > iblock && S_ISREG(inode->i_mode))
            cetrafs_inode_ext_cache_store_hole(inode, &raw, iblock, hole_end - iblock, egen);
        return 0;
    }
    if (mode == CETRAFS_GB_CONVERT_PLAN)
        return -ENOENT; /* the CONVERT pass that follows reports it */
    if (mode == CETRAFS_GB_CONVERT_PENDING) {
        /* A pending block is one a buffered write put data in, and
         * truncate and punch take theirs out of the set: a hole here is
         * a block the map lost. Clearing it as "nothing to convert" made
         * the next fsync report success over data that reads as zeros
         * (audit 2026-11-14 FD-1). Said, and kept pending. */
        pr_err_ratelimited("ino=%llu: buffered block %llu is in no extent -- its data cannot be reached\n",
                           (unsigned long long) inode->i_ino, (unsigned long long) iblock);
        return -EIO;
    }
    if (mode == CETRAFS_GB_CONVERT) {
        /* The write being completed mapped this block, and nothing may
         * free it while that write is in flight. A hole here means the
         * map changed under an in-flight DIO: report it, never paper
         * over it by allocating. */
        pr_err_ratelimited("ino=%llu: block %llu of a completing O_DIRECT write is a hole -- not converting\n",
                           (unsigned long long) inode->i_ino, (unsigned long long) iblock);
        return -EIO;
    }
    /* An O_DIRECT write allocates PREALLOCATED, inside i_size and past
     * it alike (enum cetrafs_gb_mode); its completion converts what
     * landed. Past i_size it used to allocate written data, on the
     * grounds that i_size moves only after the write completes -- but a
     * write that FAILS leaves i_size where it was and the block in the
     * tree as data, holding the previous owner's bytes, for a later
     * truncate-up or a write further out to expose. Preallocated, it
     * reads as zeros until something writes it. */
    dio_prealloc = mode == CETRAFS_GB_DIO || mode == CETRAFS_GB_BUF;
    /* Room for the tree change before a block is allocated for it
     * (cetrafs_deferred_room()). */
    ret = cetrafs_deferred_room(inode);
    if (ret)
        return ret;

    {
        u64 ws = 0, ulba = 0;
        u32 unit = 0;
        bool prezeroed = false;
        /* A unit from the zeroed stock stays on the reservation registry,
         * on this span, until it is in the map or freed: at no instant is
         * it allocated, unnamed and unregistered (prezero.c). On the
         * stack: unpublished on every way out of this block. */
        struct cetrafs_resv_span hold = {.link = LIST_HEAD_INIT(hold.link)};

        if (!cetrafs_sparse_unit_alloc(inode, &raw, iblock, mode, &unit, &ws, &ulba, &hold, &prezeroed) &&
            !prezeroed) {
            ret = cetrafs_sparse_unit_zero(sb, ulba, unit);
            if (ret && ret != -EOPNOTSUPP)
                return ret;
        }
        if (unit && !ret) {
            /* What the read path's map must have been current for, to be
             * carried across this append (below, after the stage). */
            cetrafs_xmap_key_of(&raw, &xpre);
            xgen = cetrafs_inode_ext_cache_gen(inode);
            ret = cetrafs_tree_append(inode, &raw, ws, ulba, unit, false, &merged, &leaf_count);
            if (ret) {
                cetrafs_free_data_extent(sb, ulba, unit); /* named by nothing: the append failed */
                cetrafs_resv_unpublish(sb, &hold);        /* after the free: see prezero.c */
                return ret;
            }
            cetrafs_resv_unpublish(sb, &hold); /* in the map now: the shadow names it */
            atomic64_inc(&cetrafs_sparse_units);
            xws = ws;
            xlba = ulba;
            lba = ulba + (iblock - ws);
            nalloc = unit;
            born_written = true;
            goto allocated;
        }
        ret = 0; /* -EOPNOTSUPP: the block alone, below */
    }

    /*
     * A directory's failed append keeps its block (below), so one at its
     * tree's limit asked the append only after taking a block, and kept
     * one per failed create (audit p3-extent-ceiling R-6). Asked first,
     * the create fails ENOSPC with nothing taken.
     */
    if (S_ISDIR(inode->i_mode)) {
        ret = cetrafs_tree_append_room(inode, &raw, 1);
        if (ret == -ENOSPC)
            pr_warn_ratelimited("dir ino=%llu cannot grow: its extent tree is full (%u extents at most)\n",
                                (unsigned long long) inode->i_ino, cetrafs_tree_max_extents());
        if (ret)
            return ret;
    }

    {
        ktime_t t0 = ktime_get();
        s64 us;
        /*
         * An O_DIRECT write takes NO hint: the next block of the file's
         * reserved run, whatever it is. Submissions allocate in file
         * order under inode_lock, so a sequential writer still gets
         * consecutive blocks from the run; a random one gets them too,
         * which is what keeps it from claiming a run per write.
         *
         * The buffered hint -- the physical end of the LAST array entry --
         * assumes the array grows in file order. Completions convert out
         * of order and conversion reorders the array (a dropped entry is
         * replaced by the last one), so under concurrent direct writes it
         * pointed somewhere arbitrary: cetrafs_inode_take_reserved()
         * refused the run, a new one was claimed and the old remainder
         * given back, and the next tree edit flushed the bitmap
         * synchronously under invalidate_lock -- one write in four, on a
         * delay device; a sequential fill fragmented (~190 extents per
         * 256 MiB). A hint taken from the block LOGICALLY before fixed
         * that too, but cost a tree lookup per allocation, and a lookup
         * that misses walks every leaf of a randomly filled file.
         */
        u64 preferred_lba = mode == CETRAFS_GB_DIO ? 0 : cetrafs_tree_last_contig_lba(inode, &raw);

        /*
         * Speculative run first. __block_write_begin() asks for exactly
         * ONE block, so without this every 4 KiB of a buffered write is
         * its own allocator call -- measured on a shared LUN as
         * 588,415 calls for a 2.24 GiB qemu-img convert, with map_calls
         * at zero (every one of them an allocation).
         *
         * The reservation is handed out only when its next block IS the
         * contiguity hint, so taking it can never create an extent the
         * allocator would not have created anyway.
         */
        /* Where the file's offset says (place.c), when offset placement
         * is on; otherwise, or when that place is taken, as before. */
        bool placed = !cetrafs_place_block(inode, iblock,
                                           S_ISREG(inode->i_mode) &&
                                               (mode == CETRAFS_GB_DIO || mode == CETRAFS_GB_BUF) &&
                                               (iblock + 1) * CETRAFS_BLOCK_SIZE <= (u64) i_size_read(inode),
                                           &lba);

        if (!placed && !cetrafs_inode_take_reserved(inode, preferred_lba, iblock, &lba)) {
            unsigned int attempt;
            bool last_resort = false;

            /*
             * One pick is not enough. cetrafs_alloc_pick_bg() chooses a
             * Block Group by its CACHED free count, and that count is a
             * cache: it can say "space here" about a BG whose bitmap is
             * actually full. The cursor then hands back that same BG on
             * every call -- it is only re-seated when the count reads
             * zero -- so the allocation fails forever while the volume
             * has terabytes free, and the write returns ENOSPC. On a VM
             * image that is qemu latching "I/O status: nospace" and
             * Proxmox pausing the guest, with nothing in dmesg and a
             * plain dd to the same filesystem working fine (caught by a
             * kretprobe: cetrafs_get_block returning -28 to
             * __block_write_begin_int, with bg_pick_scan still at 0 --
             * proof the cursor never once fell through to the scan).
             *
             * So treat ENOSPC from a BG that claimed to have space as
             * what it is -- evidence the count is wrong -- and repair
             * it. cetrafs_bg_reconcile_free_count() recounts from the
             * bitmap, which is the truth and is cheap (8 blocks for a
             * 1 GiB BG); pick_bg only ever returns a BG we own, so no
             * peer can be mutating it. Once corrected the BG reports
             * zero and pick_bg stops choosing it, which is what makes
             * this loop terminate rather than spin. The same drift in
             * the opposite direction once cost the cluster a whole Zone
             * Group -- see cetrafs_bg_reconcile_free_count().
             */
            for (attempt = 0; attempt < CETRAFS_ALLOC_PICK_RETRIES; attempt++) {
                ret = cetrafs_alloc_pick_bg(sb, &bg_id);
                if (ret) {
                    pr_warn_ratelimited(
                        "alloc: ino=%llu iblock=%llu pick_bg failed: %d (no BG with free space in an owned ZG)\n",
                        (unsigned long long) inode->i_ino, (unsigned long long) iblock, ret);
                    break; /* the file's own reservation below, before an ENOSPC */
                }

                /* Land right after this file's last extent when we can (keeps a
                 * contiguous write contiguous); falls back to first-fit. */
                /* PERF(7): a hint MISS costs a new extent, hence a journalled
                 * extent-leaf write (~38 ms on a shared LUN).
                 * docs/PERFORMANCE.md */
                ret = cetrafs_alloc_data_block_near(sb, bg_id, preferred_lba, iblock, &lba);
                if (ret == -EAGAIN) /* the group was released after we chose it: choose again */
                    continue;
                if (ret != -ENOSPC)
                    break;

                {
                    s64 delta = 0;

                    if (cetrafs_bg_recount_after_enospc(sb, bg_id, &delta) != 0)
                        return ret; /* cannot even recount: report the original */
                    /* An event: a count that was really wrong has been
                     * reported by the recount itself. */
                    cetrafs_event("alloc: BG %u reported free space but its bitmap is full -- recounted (delta %lld)\n",
                                  bg_id, (long long) delta);
                    /* Back off before re-picking: a recount is real I/O
                     * and a retry here is rare (only a BG whose cached
                     * count lied), so the cost is nil and it keeps this
                     * loop in line with every other retry loop here. */
                    usleep_range(50, 200);
                }
            }
            if (ret == -EAGAIN) /* every attempt lost its group to a release: as out of retries */
                ret = -ENOSPC;
            /* Nothing free but this file's own reserved run, which the
             * hint or the alignment phase turned down: take it rather
             * than fail (cetrafs_inode_take_reserved_any()). No new run
             * after it -- the volume is full. */
            if (ret == -ENOSPC && cetrafs_inode_take_reserved_any(inode, &lba, &bg_id)) {
                atomic64_inc(&cetrafs_alloc_resv_last_resort);
                ret = 0;
                last_resort = true;
            }
            if (ret)
                return ret;

            /*
             * Claim a run for the blocks after this one. Best effort: if
             * no run that long is free the allocator says -ENOSPC and we
             * simply carry on one block at a time, which is what always
             * used to happen. Regular files only -- directories grow
             * through here too and are tiny.
             *
             * Extended from the block just taken, so it is contiguous
             * by construction -- no search, and no scan to waste when
             * the volume has no long free run left.
             */
            if (!last_resort && S_ISREG(inode->i_mode) && cetrafs_alloc_run_blocks) {
                u32 want = cetrafs_inode_next_run_len(inode, cetrafs_alloc_run_blocks, cetrafs_alloc_run_max_blocks);
                u32 got = cetrafs_alloc_run_after(sb, bg_id, lba + 1, want);

                if (got)
                    cetrafs_inode_set_reservation(inode, lba + 1, got, bg_id);
            }
        }

        us = ktime_us_delta(ktime_get(), t0);
        if (us > CETRAFS_SLOW_ALLOC_US)
            pr_debug("slow block alloc: %lld us (bg=%u, ino=%llu)\n", (long long) us, bg_id,
                     (unsigned long long) inode->i_ino);

        /*
         * A DIRECTORY's block has to be a legal, stamped dirent block
         * before the extent below makes it reachable. Regular files need
         * nothing: their blocks carry no checksum and a reader of an
         * unwritten block legitimately sees old bytes only through this
         * same inode, which is write-locked to one node.
         */
        if (S_ISDIR(inode->i_mode)) {
            bool keep;

            ret = cetrafs_dirent_block_init(sb, lba, &keep);
            if (ret) {
                /* keep: a live directory still lists it, or its owner
                 * could not be read -- the bit we just set may be the
                 * truth, so it stays set (a leak, never a share). */
                if (!keep)
                    cetrafs_free_data_block(sb, lba);
                return ret;
            }
        }
    }

    /*
     * An O_DIRECT write into a hole: the blocks after this one, as far as
     * the request, the hole and the reservation all reach, go into the
     * same extent and the same mapping. One block per call made the DIO
     * code come back 256 times for a 1 MiB write, and every call began
     * with a lookup that missed -- a walk of every leaf whose range
     * covers the block, which on a fragmented VM image is most of them
     * (a hole fill ran at 241 MB/s in a file of 49,000 extents, 616 in
     * an empty one). Now one miss and one hole walk per request.
     *
     * The blocks are allocated preallocated like the first and tracked
     * for the completion together (cetrafs_dio_mark_convert() takes
     * b_size): what the write does not land stays reading as zeros, as
     * for any widened DIO mapping. invalidate_lock is held exclusively,
     * so the hole cannot fill under the walk, and the reservation is
     * contiguous with 'lba' by construction or not taken at all.
     */
    if (mode == CETRAFS_GB_DIO && S_ISREG(inode->i_mode) && !READ_ONCE(cetrafs_dio_hole_run_off)) {
        u64 w = min_t(u64, bh_result->b_size >> inode->i_blkbits, READ_ONCE(cetrafs_alloc_run_max_blocks));
        u64 end;

        w = min_t(u64, w, CETRAFS_MAX_FILE_BLOCKS - iblock);
        /* The hole's end comes from the lookup's own walk, under this
         * call's invalidate_lock -- never from a remembered hole, which
         * a mapping that allocates does not consult; a second walk to
         * find it only when the lookup could not say. */
        if (w > 1 && hole_end > iblock + 1) {
            end = min(hole_end, iblock + w);
        } else if (w > 1 && !hole_end) {
            if (cetrafs_tree_hole_end(inode, &raw, iblock + 1, iblock + w, &end))
                end = 0;
        } else {
            end = 0;
        }
        if (end > iblock + 1) {
            nalloc += cetrafs_inode_take_reserved_run(inode, lba + 1, (u32) (end - iblock - 1));
            mapped = nalloc;
            if (nalloc > 1) {
                atomic64_inc(&cetrafs_dio_hole_runs);
                atomic64_add(nalloc, &cetrafs_dio_hole_run_blocks);
            }
        }
    }

    journaled0 = atomic64_read(&cetrafs_tree_journaled_now);
    ret = cetrafs_tree_append(inode, &raw, iblock, lba, nalloc, dio_prealloc, &merged, &leaf_count);
    if (ret) {
        /*
         * A DIRECTORY's tree blocks go out through the journal, and a
         * failed append may already have published 'lba': a target write
         * that failed leaves its entry LIVE for replay (journal.c), and a
         * replay puts the leaf naming 'lba' on the device. Freeing it here
         * handed the next allocation a block that leaf names. Kept
         * allocated instead -- a block nothing ends up naming is a leak
         * the scrub reclaims, the safe direction (rule 8: no free after a
         * publish whose outcome is unknown).
         * tests/kernel/dir_grow_fail_keeps_block.sh.
         *
         * A REGULAR file's edit goes the same way whenever its hold-back
         * declines (no deferral registry, leaf_defer_off): the leaf is
         * journaled at once (cetrafs_tree_hold_back()), and a failed
         * target write leaves the entry live just the same (audit N-184,
         * tests/kernel/file_append_fail_keeps_block.sh). The append does
         * not say which way its edit went; cetrafs_tree_journaled_now
         * moving across it says one may have gone to the journal.
         */
        if (S_ISDIR(inode->i_mode) ||
            (atomic64_read(&cetrafs_tree_journaled_now) != journaled0 && !READ_ONCE(cetrafs_file_append_fail_frees)))
            pr_err_ratelimited("ino=%llu: growth failed after its tree may have named block %llu (%d) -- "
                               "keeping it allocated\n",
                               (unsigned long long) inode->i_ino, (unsigned long long) lba, ret);
        else
            cetrafs_free_data_extent(sb, lba, nalloc); /* named by nothing: the append failed */
        return ret;
    }

allocated:
    /* A unit's end is not where a stream's data ended: a strided writer
     * that touches only a unit's first block then looked like a stream at
     * the next unit and took a lone block there, every second unit, and
     * each later write into such a stretch allocated alone again. The
     * data end is the block after what this call was asked to map; a
     * writer continuing through the unit advances write_end instead. */
    if (S_ISREG(inode->i_mode))
        cetrafs_inode_set_alloc_end(
            inode, !born_written ? (u64) iblock + mapped
                   : READ_ONCE(cetrafs_sparse_unit_stream_by_alloc)
                       ? xws + nalloc
                       : (u64) iblock + clamp_t(u64, bh_result->b_size >> inode->i_blkbits, 1, xws + nalloc - iblock));
    raw.blocks = cetrafs_cpu_to_le64(cetrafs_le64(raw.blocks) +
                                     (u64) nalloc * (CETRAFS_BLOCK_SIZE / 512)); /* the newly allocated data blocks */

    /*
     * The hot per-allocated-block path (256 calls for a 1 MiB write).
     *
     * v0x0005: a REGULAR file's updated map goes to the in-core shadow
     * -- no device write, and crucially NO DIRTY RECORD BUFFER. The old
     * sync=false buffered write left the whole record (namespace sector
     * included) armed in the buffer cache, and whenever that was flushed
     * it republished those bytes over every peer CAS since -- the
     * residual corruption family. Durability for a just-
     * written file is handled at the close/fsync/writeback boundaries,
     * which publish the shadow with a file-sector CAS.
     *
     * A DIRECTORY publishes whole and sync here: its record is
     * namespace-owned end to end, the caller holds its namespace lock,
     * and directories grow once per ~15 entries, so this is not hot.
     */
    if (S_ISDIR(inode->i_mode)) {
        /* The stamp moves with the block set (rule 10): a peer's walk
         * judges its cached dirent blocks by dirent_seq alone, and with
         * the new extent published under the old stamp it read the new
         * block from its cache -- for a block it held in an earlier life
         * (a dirent block of a directory since removed), a valid block
         * of somebody else's directory, until the entry's release moved
         * the stamp (audit 2026-11-15 BM N-72). */
        bool stamp = !READ_ONCE(cetrafs_dir_grow_no_stamp);
        bool whole = READ_ONCE(cetrafs_dir_grow_whole_write);
        u64 seq = cetrafs_inode_new_generation(sb);

        if (stamp)
            raw.dirent_seq = cetrafs_cpu_to_le64(seq);
        /*
         * The file sector first, then the stamp by itself (cetrafs.h:
         * the sector-1-then-sector-0 order is what makes dirent_seq the
         * barrier). One whole-record write could land torn, sector 0
         * without sector 1, and each sector's CRC and echo pass on their
         * own: a peer took the new stamp with the old extent root, and
         * cached the directory's old mapping as current under it until
         * the next change (audit 2026-11-22, N-46).
         */
        if (whole) {
            ret = cetrafs_write_raw_inode_self(inode, &raw);
        } else {
            bool locked = cetrafs_record_publish_locked(); /* test knob: record_publish_unlocked */

            if (locked)
                cetrafs_inode_fd_pub_lock(inode);
            ret = cetrafs_write_raw_inode_fd(sb, inode->i_ino, &raw, inode, NULL);
            if (locked)
                cetrafs_inode_fd_pub_unlock(inode);
            if (!ret && unlikely(READ_ONCE(cetrafs_dir_grow_publish_stall_ms)))
                msleep(cetrafs_test_take(cetrafs_dir_grow_publish_stall_ms)); /* test-only, one-shot */
            if (!ret && stamp) {
                ret = cetrafs_dir_publish_seq(inode, cetrafs_le64(raw.generation), seq);
                if (ret) {
                    /* The extents are out under the old stamp: one more
                     * try with a fresh one, or the mount stops. */
                    pr_err("dir ino=%llu: its new block %llu is published but the stamp is not (%d)\n",
                           (unsigned long long) inode->i_ino, (unsigned long long) lba, ret);
                    cetrafs_dir_stamp_after_failed_write(inode, cetrafs_le64(raw.generation), ret);
                    return ret;
                }
            }
        }
        if (whole && !ret && unlikely(READ_ONCE(cetrafs_dir_grow_publish_stall_ms)))
            msleep(cetrafs_test_take(cetrafs_dir_grow_publish_stall_ms)); /* test-only, one-shot */
        if (!ret && unlikely(READ_ONCE(cetrafs_dir_grow_stall_ms)))
            msleep(cetrafs_test_take(cetrafs_dir_grow_stall_ms)); /* test-only, one-shot */
        if (ret) {
            /* Same as above: the leaf (depth 1) is already on the device
             * or in the journal naming 'lba', and a failed record write's
             * own outcome is unknown. Keep the block. */
            pr_err("dir ino=%llu: record write failed after its tree named block %llu (%d) -- keeping it "
                   "allocated\n",
                   (unsigned long long) inode->i_ino, (unsigned long long) lba, ret);
            /* A leaf may have changed on the device under the old stamp,
             * or -- the file sector's own outcome unknown -- the root. */
            if (cetrafs_le16(raw.eh.eh_depth) || !whole)
                cetrafs_dir_stamp_after_failed_write(inode, cetrafs_le64(raw.generation), ret);
            return ret;
        }
    } else {
        cetrafs_inode_fd_stage(inode, &raw);
        mark_inode_dirty(inode);
        if (born_written)
            cetrafs_inode_xmap_carry(inode, &xpre, xgen, &raw, xws, nalloc, xlba);
    }

    inode->i_blocks = cetrafs_le64(raw.blocks);
    ctrace("MAP ino=%llu lblk=%llu lba=%llu merged=%d\n", (unsigned long long) inode->i_ino,
           (unsigned long long) iblock, (unsigned long long) lba, (int) merged);
    /* After the stage above, so a failure leaves the block where the
     * tree says it is: preallocated, reading as zeros. */
    if (mode == CETRAFS_GB_BUF && !born_written) {
        ret = cetrafs_pending_add(inode, iblock, 1);
        if (ret)
            return ret;
    }
    map_bh(bh_result, sb, lba);
    set_buffer_new(bh_result);
    if (mapped > 1) /* the hole run above: map_bh() set one block */
        bh_result->b_size = (size_t) mapped << inode->i_blkbits;
    if (mode == CETRAFS_GB_DIO && !born_written) {
        ret = cetrafs_dio_mark_convert(inode, bh_result, iblock);
        if (ret)
            return ret; /* the block stays preallocated, reading as zeros */
    }

    /* A growing OPEN regular file that just added a NEW extent (not a
     * merge) to its external tree is the moment fragmentation happens;
     * nudge the background defragmenter so always-open files (VM images)
     * get healed in flight, not only at close. The frag-index gate is in
     * consider(); it recomputes the exact index under lock. */
    if (!merged && leaf_count && S_ISREG(inode->i_mode) && !cetrafs_lock_defrag_quiet(inode))
        cetrafs_defrag_consider(inode, leaf_count, (u64) iblock + 1);

    return 0;
}

/* A regular file's buffered write is BUF (enum cetrafs_gb_mode); a
 * directory or a symlink keeps PLAIN -- its blocks are written
 * synchronously, under the lock that publishes them. */
static int cetrafs_get_block(struct inode *inode, sector_t iblock, struct buffer_head *bh_result, int create)
{
    enum cetrafs_gb_mode mode =
        S_ISREG(inode->i_mode) && !READ_ONCE(cetrafs_buf_convert_early) ? CETRAFS_GB_BUF : CETRAFS_GB_PLAIN;

    return __cetrafs_get_block(inode, iblock, bh_result, create, false, mode);
}

/*
 * The get_block of the READ paths: read_folio, readahead and
 * blockdev_direct_IO's create == 0 lookups.
 *
 * create == 0 alone does not mean "read": block_truncate_page() maps
 * with it and then WRITES the block, which is why that path keeps
 * cetrafs_get_block(). Two of the callers here can write too -- a
 * shared writable mapping faults pages in through read_folio, and an
 * O_DIRECT write inside i_size maps with create == 0 (DIO_SKIP_HOLES)
 * -- but both need the file open for write on this node, and while it
 * is, cetrafs_lock_read_cache_trusted() gives exactly the write lock's
 * answer. Only a node with no writer gets the reader's cheaper one.
 */
static int cetrafs_get_block_read(struct inode *inode, sector_t iblock, struct buffer_head *bh_result, int create)
{
    if (WARN_ON_ONCE(create))
        return -EIO;
    return __cetrafs_get_block(inode, iblock, bh_result, 0, true, CETRAFS_GB_PLAIN);
}

static int cetrafs_read_folio(struct file *file, struct folio *folio)
{
    /* A stopped mount reads nothing (docs/internal/ERRORS.md). */
    if (cetrafs_sb_is_fenced(folio->mapping->host->i_sb)) {
        folio_unlock(folio);
        return -EIO;
    }
    return block_read_full_folio(folio, cetrafs_get_block_read);
}

/* Without it every page was read on its own, one 4 KiB bio at a time,
 * and a sequential reader could not get past one request in flight. */
static void cetrafs_readahead(struct readahead_control *rac)
{
    /* Stopped: read nothing ahead; whatever is then actually needed
     * comes through read_folio and fails there. */
    if (cetrafs_sb_is_fenced(rac->mapping->host->i_sb))
        return;
    mpage_readahead(rac, cetrafs_get_block_read);
}

/*
 * The body of .write_begin, for callers that ALREADY hold
 * mapping->invalidate_lock.
 *
 * invalidate_lock is not recursive, and cetrafs_zero_range() reaches
 * this from inside the punch path, which holds it for the whole
 * operation: through the locking wrapper it would wait on itself, in D
 * state and unkillable (tests/kernel/churn_oracle.sh's concurrent
 * actors reach it). A path that holds the lock
 * calls this, a path that does not calls cetrafs_write_begin().
 */
static int cetrafs_write_begin_held(struct address_space *mapping, loff_t pos, unsigned len, struct folio **foliop)
{
    if (cetrafs_sb_is_fenced(mapping->host->i_sb))
        return -EIO; /* self-fenced: no new dirty data */

    return block_write_begin(mapping, pos, len, foliop, cetrafs_get_block);
}

static int cetrafs_write_begin(const struct kiocb *iocb,
                               struct address_space *mapping,
                               loff_t pos,
                               unsigned len,
                               struct folio **foliop,
                               void **fsdata)
{
    int ret;

    /* An O_DIRECT write the DIO code could not take: it is finishing it
     * through the page cache, one synchronous flush per call. */
    if (iocb && (iocb->ki_flags & IOCB_DIRECT))
        atomic64_inc(&cetrafs_dio_fallbacks);

    /* block_write_begin() allocates through cetrafs_get_block(). The
     * caller holds inode_lock (generic_perform_write()) or owns an inode
     * nothing else can reach yet (page_symlink() on a new symlink);
     * either excludes the other write paths but NOT a page fault -- see
     * cetrafs_page_mkwrite(), which takes invalidate_lock for the same
     * reason. invalidate_lock is held across this call only: the
     * copy_from_user() that follows happens in the VFS, after we
     * return, and may itself fault. */
    filemap_invalidate_lock(mapping);
    ret = cetrafs_write_begin_held(mapping, pos, len, foliop);
    filemap_invalidate_unlock(mapping);
    return ret;
}

/*
 * Writeback maps with create=1 and holds neither inode_lock nor
 * invalidate_lock -- so it must never be the one that allocates or
 * converts: that would mutate the extent tree beside a fault or a write
 * that holds the lock (CLAUDE.md rules 17-18). It never should be:
 * write_begin and page_mkwrite allocate and convert every block of a
 * page, under invalidate_lock, before the page can be dirty. Asserted
 * here, not assumed. buffer_new() is set exactly when get_block
 * allocated or converted; refusing at that point would be worse than
 * going on (the block is already mapped, with undefined contents until
 * this write lands), so it is reported -- loudly, and as a WARN, which
 * fails every suite that reaches it.
 */
static int cetrafs_get_block_writeback(struct inode *inode, sector_t iblock, struct buffer_head *bh, int create)
{
    int ret;

    if (cetrafs_bulk_fenced(inode))
        return -EIO;
    /* PLAIN: writeback holds no invalidate_lock, so it may not add to
     * the pending set. It never maps anything new anyway (below).
     * Counted: a rebuild frees old tree blocks only once no walk that
     * may hold the old root is in flight (BC-9). */
    cetrafs_inode_wb_walk_begin(inode);
    atomic64_inc(&cetrafs_wb_tree_walks);
    if (unlikely(READ_ONCE(cetrafs_wb_walk_stall_ms)))
        msleep(cetrafs_test_take(cetrafs_wb_walk_stall_ms)); /* TEST ONLY: see the parameter */
    ret = __cetrafs_get_block(inode, iblock, bh, create, false, CETRAFS_GB_PLAIN);
    cetrafs_inode_wb_walk_end(inode);

    if (!ret && buffer_new(bh)) {
        pr_err_ratelimited("ino=%llu: writeback allocated/converted block %llu -- every block should be mapped "
                           "before its page is dirtied\n",
                           (unsigned long long) inode->i_ino, (unsigned long long) iblock);
        WARN_ON_ONCE(1);
    }
    return ret;
}

/* TEST ONLY: after this many writeback chunks, one stall of wb_stall_ms
 * -- the middle of a writepages pass, where a lease can run out
 * (tests/kernel/writepages_fence_midloop.sh). */
static unsigned int cetrafs_wb_stall_ms, cetrafs_wb_stall_after;
cetrafs_test_param(wb_stall_ms, cetrafs_wb_stall_ms, uint, 0644);
cetrafs_test_param(wb_stall_after, cetrafs_wb_stall_after, uint, 0644);

/* Pages per writeback chunk: the fence is asked between chunks. 8 MiB
 * keeps mpage's merged bios whole on a streaming file. */
#define CETRAFS_WB_CHUNK_PAGES 2048UL

/* Fenced now? Asked between chunks; the test stall sits in front of it. */
static bool cetrafs_wb_chunk_fenced(struct inode *inode)
{
    if (unlikely(READ_ONCE(cetrafs_wb_stall_ms)) && READ_ONCE(cetrafs_wb_stall_after) && !--cetrafs_wb_stall_after)
        msleep(cetrafs_test_take(cetrafs_wb_stall_ms));
    return cetrafs_bulk_fenced(inode);
}

/* TEST ONLY, one-shot: the next writeback pass looks block 0 up through
 * the tree, as it does for a folio without mapped buffers -- a state
 * ordinary I/O does not reach (tests/kernel/wb_walk_drain.sh). */
static bool cetrafs_wb_walk_force;
cetrafs_test_param(wb_walk_force, cetrafs_wb_walk_force, bool, 0644);
MODULE_PARM_DESC(wb_walk_force, "TEST ONLY: the next writeback pass walks the extent tree for block 0");

/*
 * Writeback, a chunk at a time, the fence asked before each (B-17). One
 * gate at the start covered the whole pass, and a WB_SYNC_ALL pass over
 * GiB of dirty pages outlives it by minutes: the pages written after the
 * lease ran out landed on blocks a peer owned by then. The get_block
 * callback cannot ask -- a page whose buffers are mapped, which is every
 * page of an image, never reaches it.
 *
 * A ranged pass (fsync, sync, WB_SYNC_ALL) walks its range in windows,
 * jumping over the clean stretches by the dirty tag; a cyclic one (the
 * flusher) hands mpage its quota a chunk at a time, mapping's
 * writeback_index carrying the position.
 */
static int cetrafs_writepages(struct address_space *mapping, struct writeback_control *wbc)
{
    struct inode *inode = mapping->host;
    int ret = 0;

    if (cetrafs_sb_is_fenced(inode->i_sb))
        return -EIO; /* self-fenced: dirty data never reaches the device */
    if (unlikely(READ_ONCE(cetrafs_wb_walk_force)) && cetrafs_test_take(cetrafs_wb_walk_force)) {
        struct buffer_head tbh = {.b_size = CETRAFS_BLOCK_SIZE};

        (void) cetrafs_get_block_writeback(inode, 0, &tbh, 0); /* test-only: see the parameter */
    }
    if (READ_ONCE(cetrafs_fence_per_block_off)) {
        (void) cetrafs_wb_chunk_fenced(inode); /* the test stall only: the old pass asks no more */
        return mpage_writepages(mapping, wbc, cetrafs_get_block_writeback);
    }

    if (!wbc->range_cyclic) {
        loff_t start = wbc->range_start, end = wbc->range_end;
        pgoff_t idx = start >> PAGE_SHIFT, last = end >> PAGE_SHIFT;

        while (idx <= last) {
            pgoff_t stop;

            rcu_read_lock();
            if (!xa_find(&mapping->i_pages, &idx, last, PAGECACHE_TAG_DIRTY))
                idx = last + 1;
            rcu_read_unlock();
            if (idx > last)
                break;
            if (cetrafs_wb_chunk_fenced(inode)) {
                ret = -EIO;
                break;
            }
            stop = idx + CETRAFS_WB_CHUNK_PAGES - 1;
            if (stop < idx || stop > last)
                stop = last;
            wbc->range_start = (loff_t) idx << PAGE_SHIFT;
            wbc->range_end = stop == last ? end : ((loff_t) (stop + 1) << PAGE_SHIFT) - 1;
            ret = mpage_writepages(mapping, wbc, cetrafs_get_block_writeback);
            if (ret || stop == last)
                break;
            if (wbc->sync_mode == WB_SYNC_NONE && wbc->nr_to_write <= 0)
                break;
            idx = stop + 1;
        }
        wbc->range_start = start;
        wbc->range_end = end;
        return ret;
    }

    {
        long left = wbc->nr_to_write;

        while (left > 0) {
            long chunk = min_t(long, left, CETRAFS_WB_CHUNK_PAGES);

            if (cetrafs_wb_chunk_fenced(inode)) {
                ret = -EIO;
                break;
            }
            wbc->nr_to_write = chunk;
            ret = mpage_writepages(mapping, wbc, cetrafs_get_block_writeback);
            left -= chunk - wbc->nr_to_write;
            if (ret || wbc->nr_to_write > 0)
                break; /* an error, or nothing more to write */
        }
        wbc->nr_to_write = left;
    }
    return ret;
}

/*
 * TEST ONLY: fail the record write that publishes a truncate/punch, so
 * the unwind can be exercised. That write is what makes a freed
 * external extent leaf unreachable, and nothing a test can supply makes
 * it fail on its own.
 */
/*
 * TEST ONLY: hold the punch open after the page cache is dropped and
 * before the blocks behind it are freed.
 *
 * That gap is where a page fault must not be allowed to re-instantiate
 * a folio -- in production it is a tree build plus a synchronous record
 * write, so a real workload hits it; a test needs it held open to hit
 * it every time. See tests/kernel/mmap_vs_punch.sh.
 */
static unsigned int cetrafs_punch_pagecache_delay_ms;
cetrafs_test_param(punch_pagecache_delay_ms, cetrafs_punch_pagecache_delay_ms, uint, 0644);
/* TEST ONLY: a punch refused by its planned swap returns -ETXTBSY, as
 * before audit 2026-11-22 N-72 (tests/kernel/rebuild_peer_stamp.sh). */
static bool cetrafs_punch_stamp_etxtbsy;
cetrafs_test_param(punch_stamp_etxtbsy, cetrafs_punch_stamp_etxtbsy, bool, 0644);
MODULE_PARM_DESC(punch_stamp_etxtbsy, "TEST ONLY: a punch refused by its planned swap returns ETXTBSY");

/* A punch whose publish a peer arriving refused plans again from the
 * top this many times in all (procfs punch_replans counts the second
 * and later plans); TEST ONLY punch_late_refuse: refused at once, as
 * before. */
#define CETRAFS_PUNCH_TRIES 3
atomic64_t cetrafs_punch_replans = ATOMIC64_INIT(0);
/* ZERO_RANGEs that grew a file a peer had open by its size alone
 * (cetrafs_zero_range_grow(); procfs zero_grows). */
atomic64_t cetrafs_zero_grows = ATOMIC64_INIT(0);
static bool cetrafs_punch_late_refuse;
cetrafs_test_param(punch_late_refuse, cetrafs_punch_late_refuse, bool, 0644);
MODULE_PARM_DESC(punch_late_refuse, "TEST ONLY: a punch a peer arrived during is refused (EOPNOTSUPP), not planned again");
MODULE_PARM_DESC(punch_pagecache_delay_ms, "TEST ONLY: pause inside punch between the page-cache drop and the free");

/* TEST ONLY: pause a punch or truncate just before (_pre) or just after
 * (_post) its last "is a peer using this file?" check before the
 * publish. tests/kernel/punch_peer_late.sh. */
static unsigned int cetrafs_truncate_free_stall_ms;
cetrafs_test_param(truncate_free_stall_ms, cetrafs_truncate_free_stall_ms, uint, 0644);
MODULE_PARM_DESC(truncate_free_stall_ms, "TEST ONLY: pause a truncate between its publish and its frees");
static unsigned int cetrafs_rebuild_stall_pre_ms, cetrafs_rebuild_stall_post_ms;
cetrafs_test_param(rebuild_stall_pre_ms, cetrafs_rebuild_stall_pre_ms, uint, 0644);
MODULE_PARM_DESC(rebuild_stall_pre_ms, "TEST ONLY: pause a punch/truncate before its pre-publish peer check");
cetrafs_test_param(rebuild_stall_post_ms, cetrafs_rebuild_stall_post_ms, uint, 0644);
MODULE_PARM_DESC(rebuild_stall_post_ms, "TEST ONLY: pause a punch/truncate after its pre-publish peer check");

/*
 * Has a peer started using this file? The answer punch and truncate act
 * on (CLAUDE.md rule 15): they decide "nobody else has it open" at the
 * start, then build a whole new tree -- record reads, journalled leaf
 * writes, a bitmap flush, seconds on a large file -- and publish it
 * last-writer-wins and free what it dropped. A peer that opened in that
 * gap, under nofilelock, had its new extents published over and its
 * blocks freed. Asked again right before the publish (refuse) and right
 * after it (free nothing). The two checks are not one atomic act with
 * the publish -- presence lives in the other sector of the record -- so
 * the second one is what makes a peer arriving between them safe: what
 * it may still name is left allocated, a leak the scrub reclaims once
 * nothing names it. An error asking counts as yes.
 *
 * A peer's defrag pin counts as yes too, and is NOT waited out
 * (cetrafs_lock_foreign_user_settled()): the second ask runs after the
 * new map was computed, and a move committed meanwhile made it stale.
 */
static bool cetrafs_rebuild_peer_present(struct inode *inode)
{
    struct super_block *sb = inode->i_sb;
    bool blocked = false, reader = false;
    u32 my_node_id;

    if (cetrafs_sb_get_node_id(sb, &my_node_id) ||
        cetrafs_lock_foreign_user_exists(sb, inode->i_ino, my_node_id, &blocked, &reader))
        return true;
    return blocked || reader;
}

/* TEST ONLY: the old answers to a peer-open file -- preallocation
 * -ETXTBSY, a same-size truncate -ETXTBSY (B-11). */
static bool cetrafs_falloc_foreign_etxtbsy;
cetrafs_test_param(falloc_foreign_etxtbsy, cetrafs_falloc_foreign_etxtbsy, bool, 0644);

/* The pre-publish half: -ETXTBSY if a peer has arrived since the start. */
static int cetrafs_rebuild_recheck(struct inode *inode, const char *what)
{
    if (cetrafs_rebuild_stall_pre_ms)
        msleep(cetrafs_rebuild_stall_pre_ms); /* TEST ONLY */
    if (cetrafs_rebuild_peer_present(inode)) {
        pr_warn_ratelimited("%s: ino=%llu was opened on another node meanwhile -- not publishing\n", what,
                            (unsigned long long) inode->i_ino);
        return -ETXTBSY;
    }
    if (cetrafs_rebuild_stall_post_ms)
        msleep(cetrafs_rebuild_stall_post_ms); /* TEST ONLY */
    return 0;
}

static bool cetrafs_fail_extent_record_write;
cetrafs_test_param(fail_extent_record_write, cetrafs_fail_extent_record_write, bool, 0644);
MODULE_PARM_DESC(fail_extent_record_write, "TEST ONLY: fail the record write in truncate/punch/fallocate");

/*
 * The publish of a rebuild -- truncate, punch, fallocate -- whose new
 * tree is in 'raw', planned from 'old'. Under the publish mutex: the
 * times from the LIVE inode, never from the image the operation read
 * earlier (the defrag step publish has the same rule); the planned swap,
 * refused (-ETXTBSY) if a peer stamped the file since 'old', and judged
 * against it if its outcome is unknown (*landed). 'now' non-NULL: the
 * operation's own mtime is taken here and published, and returned
 * through it. 'new_size' >= 0: the record carries it, and i_size moves to
 * it under the same mutex once the record says so -- a failed write
 * leaves both where they were, and no other publish can slip the old
 * size in between (audit 2026-11-22 N-72: three copies of this, which
 * differed in the times they published).
 */
static int cetrafs_rebuild_publish(struct inode *inode, cetrafs_inode_t *raw, const cetrafs_inode_t *old, u64 *now,
                                   loff_t new_size, bool *landed)
{
    u64 fd_seq, mtime;
    int ret;

    cetrafs_inode_fd_pub_lock(inode);
    if (new_size >= 0)
        raw->size = cetrafs_cpu_to_le64((u64) new_size);
    /* An operation's own mtime goes out with its map: in nanoseconds it
     * always differs from the record's, so stamped after, it cost a
     * second publish -- one that could fail where the first had landed. */
    mtime = now ? cetrafs_now_disk() : cetrafs_mtime_disk(inode);
    if (now)
        now[0] = mtime;
    raw->atime = cetrafs_cpu_to_le64(cetrafs_atime_disk(inode));
    raw->mtime = cetrafs_cpu_to_le64(mtime);
    fd_seq = cetrafs_inode_fd_seq(inode);
    ret = unlikely(cetrafs_fail_extent_record_write)
              ? -EIO
              : cetrafs_write_raw_inode_fd_planned(inode->i_sb, inode->i_ino, raw, inode, old, landed);
    if (!ret) {
        cetrafs_inode_fd_published(inode, fd_seq); /* this publish supersedes the overlaid shadow */
        if (new_size >= 0)
            i_size_write(inode, new_size);
    }
    cetrafs_inode_fd_pub_unlock(inode);
    return ret;
}

/*
 * After a rebuild's publish: the old tree's meta goes back -- unless a
 * peer arrived after the last check (cetrafs_rebuild_recheck()): it may
 * hold the old tree, so nothing it might still name is freed, and 'left'
 * is left allocated for the scrub. True when the caller may go on to
 * free what the operation dropped.
 */
static bool cetrafs_rebuild_free_old(struct inode *inode, const cetrafs_inode_t *old, const cetrafs_inode_t *raw,
                                     const char *what, const char *left)
{
    if (cetrafs_rebuild_peer_present(inode)) {
        pr_warn("%s: ino=%llu was opened on another node during the publish -- leaving %s allocated for the scrub\n",
                what, (unsigned long long) inode->i_ino, left);
        return false;
    }
    cetrafs_tree_free_meta_except(inode, old, raw);
    return true;
}

/* TEST ONLY: the next shrink's tail zeroing fails; _err_returned
 * returns that error from the published truncate, as before audit
 * 2026-11-22 N-275 -- the control of tests/kernel/truncate_tail_zero_fail.sh. */
static bool cetrafs_truncate_tail_zero_fail;
cetrafs_test_param(truncate_tail_zero_fail, cetrafs_truncate_tail_zero_fail, bool, 0644);
MODULE_PARM_DESC(truncate_tail_zero_fail, "TEST ONLY: the next truncate's tail zeroing fails");
static bool cetrafs_truncate_tail_err_returned;
cetrafs_test_param(truncate_tail_err_returned, cetrafs_truncate_tail_err_returned, bool, 0644);
MODULE_PARM_DESC(truncate_tail_err_returned, "TEST ONLY: a published truncate returns its tail-zeroing error");

/*
 * Shrink a regular file to 'new_size' (new_size < current i_size):
 * publish a record whose extent tree holds only the kept blocks, then
 * zero-fill the tail of the block still covering new_size, drop the page
 * cache past it, and only then free the dropped blocks and the old
 * tree's blocks the new one no longer names. Growing a file needs none
 * of this: holes read as zero already via cetrafs_get_block(), so
 * cetrafs_setattr() just calls truncate_setsize() directly for that case.
 */
static int __cetrafs_truncate_shrink(struct inode *inode, loff_t new_size)
{
    /* Extents are about to go away under us. */
    cetrafs_inode_ext_cache_drop(inode);

    struct super_block *sb = inode->i_sb;
    cetrafs_inode_t *recs; /* [0]=raw, [1]=old_raw -- 2 KiB, off the stack */
#define raw (recs[0])
#define old_raw (recs[1])
    u64 new_block_count = CETRAFS_DIV_ROUND_UP((u64) new_size, CETRAFS_BLOCK_SIZE);
    struct cetrafs_inode_extents ex;
    cetrafs_extent_t *old_flat = NULL, *new_flat = NULL;
    u32 old_n, kept;
    u32 freed_dummy, discard = 0;
    u64 meta_blocks = 0;
    bool foreign; /* a dropped block outside our own groups (cetrafs_frees_begin()) */
    bool landed = false; /* the publish reached the device, whatever it returned */
    int ret, zret;

    recs = kmalloc(2 * sizeof(*recs), GFP_NOFS);
    if (!recs)
        return -ENOMEM;
    /* The leaves read below decide what is freed: not through a verdict
     * cached a second ago (cetrafs_lock_expire_verdicts(), audit L6). */
    cetrafs_lock_expire_verdicts(inode);

    /*
     * Forced fresh, not cached. This runs under the inode's namespace
     * lock, and the extent list read here decides which physical blocks
     * get FREED -- truncate(2) is path-based (no exclusive lock), so a
     * peer that truncated the same file moments earlier (serialised by
     * the same namespace lock) may have changed the tree, and freeing
     * from a pre-peer list double-frees. CLAUDE.md rule 1.
     */
    cetrafs_invalidate_raw_inode(sb, inode->i_ino);
    ret = cetrafs_read_raw_inode_overlaid(sb, inode, &raw); /* torn-read-safe vs a concurrent publish */
    if (ret) {
        kfree(recs);
        return ret;
    }
    old_raw = raw; /* its et/eh still name the OLD tree, freed after publish */

    /* Flatten the whole tree into an independent copy (any depth). */
    ret = cetrafs_inode_extents_get(inode, &raw, &ex);
    if (ret) {
        kfree(recs);
        return ret;
    }
    old_n = ex.entries;
    /* +2 slack: the do_free pass below re-runs the punch over this copy
     * purely to free the blocks, and an interior punch SPLITS an extent
     * (one more entry). Sized exactly old_n, cetrafs_leaf_array_punch()'s
     * dry run would see count+1 > max and refuse with -ENOSPC, freeing
     * NOTHING -- the punched blocks then leak (bitmap set, no extent).
     * The split write also needs the room. new_flat needs no slack here:
     * trimming to the kept set never splits an extent. */
    old_flat = kvmalloc_array(old_n + 2, sizeof(*old_flat), GFP_NOFS);
    if (!old_flat) {
        cetrafs_inode_extents_put(&ex);
        kfree(recs); /* 2 KiB, leaked on this path and the next one */
        return -ENOMEM;
    }
    if (old_n)
        memcpy(old_flat, ex.arr, (size_t) old_n * sizeof(*old_flat));
    cetrafs_inode_extents_put(&ex);

    /* Trim a COPY to the kept set. */
    new_flat = kvmalloc_array(old_n ? old_n : 1, sizeof(*new_flat), GFP_NOFS);
    if (!new_flat) {
        kvfree(old_flat);
        kfree(recs);
        return -ENOMEM;
    }
    if (old_n)
        memcpy(new_flat, old_flat, (size_t) old_n * sizeof(*new_flat));
    kept = cetrafs_leaf_array_trim(sb, new_flat, old_n, new_block_count, &freed_dummy, /*do_free=*/false);

    /* Build a FRESH tree for the kept set, into raw's et/eh. The old
     * tree is still fully intact on disk until we publish below. */
    ret = cetrafs_tree_patch(inode, &raw, new_block_count, U64_MAX, NULL, 0, kept,
                             cetrafs_flat_data_blocks(new_flat, kept), &meta_blocks);
    if (ret == -EAGAIN)
        ret = cetrafs_tree_build(inode, new_flat, kept, &raw, &meta_blocks);
    if (ret) {
        kvfree(new_flat);
        kvfree(old_flat);
        kfree(recs);
        return ret;
    }

    raw.size = cetrafs_cpu_to_le64(new_size);
    raw.blocks =
        cetrafs_cpu_to_le64((cetrafs_flat_data_blocks(new_flat, kept) + meta_blocks) * (CETRAFS_BLOCK_SIZE / 512));

    /* The injection stands IN PLACE OF the write: a record that never
     * reached the device. On failure, free the NEW tree we just built
     * (the old one is still the durable truth) and bail.
     *
     * From the publish until the frees below the dropped blocks are named
     * by nothing and not yet free: announced first, so no scrub -- ours
     * or the owning peer's -- takes them for leaked (cetrafs_frees_begin()). */
    foreign = !(cetrafs_flat_range_is_ours(sb, old_flat, old_n, new_block_count, U64_MAX) &&
                cetrafs_tree_meta_is_ours(inode, &old_raw));
    ret = cetrafs_frees_begin(sb, &foreign);
    if (ret) {
        cetrafs_tree_free_meta_except(inode, &raw, &old_raw);
        kvfree(new_flat);
        kvfree(old_flat);
        kfree(recs);
        return ret;
    }
    ret = cetrafs_rebuild_recheck(inode, "truncate");
    if (!ret)
        ret = cetrafs_rebuild_publish(inode, &raw, &old_raw, NULL, new_size, &landed);
    if (ret) {
        cetrafs_frees_end(sb, foreign);
        /* The record may name the new tree (the flush after the swap was
         * refused, or the swap's outcome is unknown -- both stop the
         * mount, BL-79): neither tree is freed, a leak for the scrub. */
        if (!landed)
            cetrafs_tree_free_meta_except(inode, &raw, &old_raw);
        kvfree(new_flat);
        kvfree(old_flat);
        kfree(recs);
        return ret;
    }

    /*
     * Published, and i_size already says so. The tail of the block at the
     * new end is zeroed (its folio was read before the publish, so this
     * does no I/O), and the page cache past it goes before any of its
     * blocks do -- ext2's order. A failure to zero comes back as the
     * error, but the truncate itself is done and durable: stopping here
     * would leak the dropped blocks without making the tail any better.
     */
    if (unlikely(cetrafs_test_take(cetrafs_truncate_tail_zero_fail)))
        zret = -EIO; /* test-only; see the parameter */
    else
        zret = block_truncate_page(inode->i_mapping, new_size, cetrafs_get_block);
    if (zret)
        pr_warn_ratelimited("inode %llu: truncated to %lld but its tail was not zeroed (%d)\n",
                            (unsigned long long) inode->i_ino, (long long) new_size, zret);
    /* Logged, not returned: the truncate is durable, and an error here
     * made setattr return before the rest of the same change -- the
     * times, a mode -- was applied and published, reporting a truncate
     * that happened as failed (audit 2026-11-22 N-275). */
    if (!READ_ONCE(cetrafs_truncate_tail_err_returned))
        zret = 0;
    truncate_pagecache(inode, new_size);
    /* The dropped blocks leave the pending set with the tree: a stale
     * entry would make a NEW preallocated block at that offset read as
     * data (enum cetrafs_gb_mode). */
    {
        u64 keep = CETRAFS_DIV_ROUND_UP((u64) new_size, CETRAFS_BLOCK_SIZE);

        cetrafs_pending_clear(inode, keep, U64_MAX);
    }
    if (cetrafs_truncate_free_stall_ms)
        msleep(cetrafs_truncate_free_stall_ms); /* TEST ONLY: see the parameter */

    /*
     * Only now does anything go back to the allocator: the OLD
     * tree's meta blocks (leaves + interiors), then the dropped DATA
     * blocks (a do_free pass over the old flat array). New and old meta
     * are disjoint -- the new tree was allocated while the old was still
     * referenced -- and the kept data blocks appear in both trees, so
     * freeing the old meta and the dropped data never touches a block the
     * new tree still names. A crash after publish but before freeing is a
     * leaked block fsck names -- the trade made everywhere here.
     */
    if (cetrafs_rebuild_free_old(inode, &old_raw, &raw, "truncate", "the dropped blocks"))
        cetrafs_leaf_array_trim(sb, old_flat, old_n, new_block_count, &discard, /*do_free=*/true);
    cetrafs_frees_end(sb, foreign);

    kvfree(new_flat);
    kvfree(old_flat);
    inode->i_blocks = cetrafs_le64(raw.blocks);
    kfree(recs);
    return zret;
#undef raw
#undef old_raw
}

static int cetrafs_truncate_shrink(struct inode *inode, loff_t new_size)
{
    struct folio *tail = NULL;
    int ret;

    /*
     * Direct I/O already in flight against this inode was drained by the
     * caller, before invalidate_lock (cetrafs_setattr_locked()): O_DIRECT
     * bypasses the page cache, so inode_lock does not exclude an
     * already-submitted DIO whose bio is aimed at a physical block this
     * is about to hand back. Waiting here, under invalidate_lock, is the
     * deadlock against cetrafs_dio_end_io(). (ext4 drains in
     * ext4_setattr() too.)
     */
    lockdep_assert_held(&inode->i_rwsem);

    /*
     * Nothing in core changes before the record write below succeeds:
     * not the size, not the page cache, not the tail of the block at the
     * new end. They used to change first, and a failed write put none of
     * them back -- the dropped dirty pages were simply gone, and ordinary
     * writeback then made the zeroed tail and the smaller size durable
     * over extents that still held every block. A truncate that returned
     * an error had truncated anyway (tests/kernel/truncate_fail_keeps_data.sh).
     *
     * Two things make the late page-cache drop safe. Dirty pages past
     * the new end are written back first: once the trimmed tree is
     * published, writeback of such a page would map it through a tree
     * that no longer has its block and ALLOCATE one. And nothing can
     * dirty them again meanwhile -- write(2) is excluded by inode_lock
     * and a fault by invalidate_lock, which the caller holds
     * exclusively and cetrafs_page_mkwrite() needs.
     *
     * The folio at the new end is read now, while failing is still
     * free, so block_truncate_page() after the publish finds it
     * uptodate and mapped and does no I/O of its own.
     */
    ret = filemap_write_and_wait_range(inode->i_mapping, new_size, LLONG_MAX);
    if (ret)
        return ret;
    if (new_size & (CETRAFS_BLOCK_SIZE - 1)) {
        tail = read_mapping_folio(inode->i_mapping, (pgoff_t) (new_size >> PAGE_SHIFT), NULL);
        if (IS_ERR(tail))
            return PTR_ERR(tail);
    }

    ret = __cetrafs_truncate_shrink(inode, new_size);
    if (tail)
        folio_put(tail);
    return ret;
}

/*
 * FALLOCATE_FL_PUNCH_HOLE: deallocate [offset, offset+len) without
 * changing i_size (hence requiring FALLOC_FL_KEEP_SIZE -- the only
 * combination besides plain preallocation, cetrafs_do_allocate(), that
 * this project's fallocate(2) support claims; ZERO_RANGE is the two in
 * sequence). COLLAPSE_RANGE and INSERT_RANGE are not implemented.
 *
 * Punch rebuilds, publishes and frees through the same helpers as
 * truncate (cetrafs_rebuild_publish(), cetrafs_rebuild_free_old()), with
 * cetrafs_leaf_array_punch() as the interior-range sibling of
 * cetrafs_leaf_array_trim()'s tail-only cut. The boundary zero-fill
 * can't reuse truncate's own
 * block_truncate_page(), though: that helper always zeroes from a given
 * offset *to the end of its block*, which is right for truncate's one
 * (trailing) boundary but wrong for a hole's *second* boundary, which
 * needs the opposite half zeroed (block-start up to 'end') -- using it
 * there would have zeroed past 'end' into data the hole is not supposed
 * to touch. cetrafs_zero_range() below is the symmetric version, built
 * from the exact same already-tested write path (cetrafs_write_begin()/
 * generic_write_end()) every ordinary write already goes through,
 * rather than hand-rolling buffer-head-level zeroing.
 */
static int cetrafs_zero_range(struct address_space *mapping, loff_t from, size_t len)
{
    struct folio *folio;
    void *fsdata = NULL; /* block_write_begin() sets none; generic_write_end() ignores it here */
    int ret;

    if (!len)
        return 0;

    /* A hole, or a block fallocate reserved and nobody wrote, already
     * reads as zeroes, so there is nothing to zero -- and going through
     * write_begin ALLOCATED (or converted) it to write zeroes into it:
     * a punch, which only gives space back, failing with ENOSPC on a
     * full volume (a TRIM from a guest, say). Same create=0 answer the
     * read path serves; the caller holds invalidate_lock, so it cannot
     * change underneath. */
    {
        struct inode *inode = mapping->host;
        struct buffer_head probe = {.b_size = i_blocksize(inode)};

        ret = cetrafs_get_block_read(inode, from >> inode->i_blkbits, &probe, 0);
        if (ret)
            return ret;
        if (!buffer_mapped(&probe))
            return 0;
    }

    ret = cetrafs_write_begin_held(mapping, from, len, &folio); /* the punch holds invalidate_lock */
    if (ret)
        return ret;

    folio_zero_range(folio, offset_in_folio(folio, from), len);

    ret = generic_write_end(NULL, mapping, from, len, len, folio, fsdata);
    return ret < 0 ? ret : 0;
}

/*
 * fallocate(ALLOCATE): reserve blocks for [offset, offset+len) without
 * writing them. The extents go in marked CETRAFS_EXT_UNINIT -- owned
 * and on the bitmap, contents undefined -- so reads return zeroes and
 * the first write to each block converts it (cetrafs_tree_convert()).
 *
 * This is what qemu asks for when a qcow2 is created with
 * preallocation=metadata. Without it the request fails EOPNOTSUPP and
 * glibc's posix_fallocate falls back to WRITING ZEROES over the whole
 * range: measured on a shared LUN as a 32 GiB image create
 * allocating 280,091 blocks (1.07 GiB) and taking 11 seconds.
 *
 * Blocks already mapped are skipped -- fallocate must not disturb data
 * that is already there, and must not double-allocate.
 */
/* Run allocation for fallocate (audit FD-8): a block that needs backing
 * claims the next run of consecutive blocks in one allocator call
 * (cetrafs_alloc_run_after()), instead of one allocator call per block
 * under both exclusive locks. Blocks claimed and not used are given back
 * at the end. TEST ONLY falloc_run_off restores one allocator call per
 * block (the control of tests/kernel/fallocate_runs.sh). */
#define CETRAFS_FALLOC_RUN 256u
static bool cetrafs_falloc_run_off;
cetrafs_test_param(falloc_run_off, cetrafs_falloc_run_off, bool, 0644);
MODULE_PARM_DESC(falloc_run_off, "TEST ONLY: fallocate allocates one block per allocator call, as before FD-8");
atomic_long_t cetrafs_falloc_alloc_calls = ATOMIC_LONG_INIT(0);
/* Read by procfs info (fallocate_alloc_calls). */
/* Preallocations published (procfs fallocate_publishes). */
atomic64_t cetrafs_falloc_publishes = ATOMIC64_INIT(0);

/* FD-8: the planner walks the old tree's extent map (cetrafs_falloc_map)
 * instead of looking every block up in it. TEST ONLY falloc_lookup_per_block
 * restores the per-block tree lookup (the control of
 * tests/kernel/fallocate_map_walk.sh). fallocate_tree_lookups counts the
 * lookups the planner made, which is what that suite measures. */
static bool cetrafs_falloc_lookup_per_block;
cetrafs_test_param(falloc_lookup_per_block, cetrafs_falloc_lookup_per_block, bool, 0644);
MODULE_PARM_DESC(falloc_lookup_per_block, "TEST ONLY: fallocate looks every block up in the tree, as before FD-8");
atomic_long_t cetrafs_falloc_tree_lookups = ATOMIC_LONG_INIT(0);

/*
 * Test-only: slow the per-block allocation loop down.
 *
 * Killability cannot be tested by asking for a huge range: the loop
 * ends at ENOSPC, which on any image a test can afford arrives in well
 * under a second. This makes the loop long without making the device
 * big, so a SIGKILL has something to land in.
 */
static unsigned int cetrafs_fallocate_block_delay_us;
cetrafs_test_param(fallocate_block_delay_us, cetrafs_fallocate_block_delay_us, uint, 0644);

MODULE_PARM_DESC(fallocate_block_delay_us, "TEST ONLY: microseconds to spend per preallocated block");

/*
 * The blocks a preallocation holds before its one publish, registered
 * with the scrub (cetrafs_resv_publish()). Until the publish they are
 * bitmap-allocated and named by nothing on the device -- exactly what
 * the scrub frees -- and a large fallocate holds them for many seconds,
 * far past the two-pass gap the scrub's argument rests on. A Block
 * Group the call has finished with keeps a still allocation count, so
 * nothing else stopped the scrub freeing them; the allocator then
 * handed them to another file and the publish named them too (audit
 * 2026-11-06 H2; tests/kernel/fallocate_scrub_spares.sh).
 *
 * One span per Block Group touched, widened to cover each block as it
 * is allocated (plus some slack, so it is not re-published per block).
 * A span may cover blocks that are not ours; the scrub only keeps those
 * longer. A group is at most U32_MAX blocks, so a span's count fits.
 * Spans are allocated one by one: a published span's link must not move.
 */
#define CETRAFS_FALLOC_RESV_SLACK 1024u
struct cetrafs_falloc_span {
    struct cetrafs_resv_span span;
    u32 bg_id;
};
struct cetrafs_falloc_resv {
    struct cetrafs_falloc_span **v;
    u32 n, cap;
};

static int cetrafs_falloc_resv_cover(struct super_block *sb, struct cetrafs_falloc_resv *r, u32 bg_id, u64 lba)
{
    struct cetrafs_falloc_span *fs = NULL;
    u64 start, end;
    u32 i;

    for (i = r->n; i-- > 0;)
        if (r->v[i]->bg_id == bg_id) {
            fs = r->v[i];
            break;
        }
    if (!fs) {
        if (r->n == r->cap) {
            u32 ncap = r->cap ? r->cap * 2 : 8;
            struct cetrafs_falloc_span **nv = kvmalloc_array(ncap, sizeof(*nv), GFP_NOFS);

            if (!nv)
                return -ENOMEM;
            if (r->n)
                memcpy(nv, r->v, (size_t) r->n * sizeof(*nv));
            kvfree(r->v);
            r->v = nv;
            r->cap = ncap;
        }
        fs = kmalloc(sizeof(*fs), GFP_NOFS);
        if (!fs)
            return -ENOMEM;
        INIT_LIST_HEAD(&fs->span.link);
        fs->span.start = 0;
        fs->span.count = 0;
        fs->bg_id = bg_id;
        r->v[r->n++] = fs;
    }
    if (fs->span.count && lba >= fs->span.start && lba < fs->span.start + fs->span.count)
        return 0;
    start = fs->span.count ? min(fs->span.start, lba) : lba;
    end = fs->span.count ? max(fs->span.start + fs->span.count, lba + 1) : lba + 1;
    end = max(end, lba + 1 + CETRAFS_FALLOC_RESV_SLACK);
    if (end - start > U32_MAX)
        end = start + U32_MAX; /* still covers lba: one group is <= U32_MAX blocks */
    cetrafs_resv_publish(sb, &fs->span, start, (u32) (end - start));
    return 0;
}

/* After the publish, or after the blocks were given back. */
static void cetrafs_falloc_resv_drop(struct super_block *sb, struct cetrafs_falloc_resv *r)
{
    u32 i;

    for (i = 0; i < r->n; i++) {
        cetrafs_resv_unpublish(sb, &r->v[i]->span);
        kfree(r->v[i]);
    }
    kvfree(r->v);
    r->v = NULL;
    r->n = r->cap = 0;
}

/* Blocks of a claimed run this call never used: one free for the span.
 * Never published, and held in the reservation registry until here (H2). */
static void cetrafs_falloc_run_give_back_span(struct super_block *sb, u64 lba, u32 n)
{
    if (n)
        (void) cetrafs_free_data_extent(sb, lba, n);
}

/*
 * FD-8: the old tree's mapped extents inside the call's range, sorted by
 * logical block and read ONCE per call. The planner used to look each
 * block up in the tree -- a leaf scan under the buffer lock, per block --
 * and a run claimed 255 blocks past each new one whether or not a mapped
 * block cut it short, the overhang then given back. With the map, a hole
 * is walked from its start to the next mapped block and a run never
 * crosses one. The tree is not changed until the publish, so the snapshot
 * stays true for the whole plan. Each entry is checked as the lookup
 * checked a found block (cetrafs_tree_lookup()).
 */
struct cetrafs_falloc_map {
    cetrafs_extent_t *v;
    u32 n;
};

static u64 cetrafs_falloc_map_start(const cetrafs_extent_t *e)
{
    return cetrafs_ee_lblk(e);
}

/* In u64: a logical start below 2^48 plus a length below 2^32 cannot
 * wrap (it was a 32-bit sum once, audit L-8). Two extents of a damaged
 * map that overlap are harmless here: the planner's walk takes the
 * union of the sorted map, skipping whatever ends at or before its
 * cursor, so no hole is planned twice; the overlap itself is fsck's. */
static u64 cetrafs_falloc_map_end(const cetrafs_extent_t *e)
{
    return cetrafs_ee_lblk(e) + cetrafs_ee_len(e);
}

static void cetrafs_falloc_map_free(struct cetrafs_falloc_map *m)
{
    kvfree(m->v);
    m->v = NULL;
    m->n = 0;
}

static int cetrafs_falloc_map_build(struct inode *inode, const cetrafs_inode_t *raw, u64 start_block, u64 end_block,
                                    struct cetrafs_falloc_map *m)
{
    struct cetrafs_inode_extents ex;
    u32 i, k = 0;
    int ret;

    m->v = NULL;
    m->n = 0;
    ret = cetrafs_inode_extents_get(inode, raw, &ex);
    if (ret)
        return ret;
    if (ex.heap) {
        /* An external tree's flattened copy is ours already: keep the
         * mapped entries in it, filtered in place (k never passes i, so
         * the entries still to be read are not overwritten). A second
         * array of every extent in the file was the same size again --
         * two of them near the format's ceiling (audit N-222). */
        m->v = ex.heap;
        ex.heap = NULL;
    } else {
        m->v = kvmalloc_array(ex.entries ? ex.entries : 1, sizeof(*m->v), GFP_NOFS);
        if (!m->v) {
            cetrafs_inode_extents_put(&ex);
            return -ENOMEM;
        }
    }
    for (i = 0; i < ex.entries; i++) {
        const cetrafs_extent_t *e = &ex.arr[i];
        u64 lba = cetrafs_ee_pblk(e);
        u64 run = cetrafs_ee_len(e);

        if (!run || cetrafs_falloc_map_end(e) <= start_block || cetrafs_falloc_map_start(e) >= end_block)
            continue;
        /* The same check cetrafs_tree_lookup() makes of a block it found. */
        ret = cetrafs_extent_addr_check(inode, lba, run, "extent", cetrafs_falloc_map_start(e));
        if (ret)
            goto out;
        m->v[k++] = *e;
    }
    m->n = k;
    sort(m->v, k, sizeof(*m->v), cetrafs_ee_lblk_cmp, NULL);
    ret = 0;
out:
    cetrafs_inode_extents_put(&ex);
    if (ret)
        cetrafs_falloc_map_free(m);
    return ret;
}

static void cetrafs_falloc_run_give_back(struct super_block *sb, u64 *lba, u32 *left)
{
    cetrafs_falloc_run_give_back_span(sb, *lba, *left);
    *left = 0;
}

/* TEST ONLY: preallocation's rebuild stalls between its publish and the
 * old tree's frees; and the frees go unannounced, as before B-31
 * (tests/kernel/fallocate_free_announced.sh). */
static unsigned int cetrafs_falloc_free_stall_ms;
cetrafs_test_param(falloc_free_stall_ms, cetrafs_falloc_free_stall_ms, uint, 0644);
MODULE_PARM_DESC(falloc_free_stall_ms, "TEST ONLY: stall preallocation between its publish and the old tree's frees");
static bool cetrafs_falloc_frees_unannounced;
cetrafs_test_param(falloc_frees_unannounced, cetrafs_falloc_frees_unannounced, bool, 0644);
MODULE_PARM_DESC(falloc_frees_unannounced, "TEST ONLY: preallocation frees its old tree with no frees-in-flight announcement");

static int cetrafs_do_allocate(struct inode *inode, loff_t offset, loff_t len, bool keep_size)
{
    struct cetrafs_falloc_resv resv = {};
    struct super_block *sb = inode->i_sb;
    cetrafs_inode_t *recs; /* [0]=raw, [1]=old_raw -- off the stack */
#define raw (recs[0])
#define old_raw (recs[1])
    u64 b, start_block, end_block, hint = 0;
    u64 added = 0, meta_blocks = 0;
    bool foreign = false, announced = false; /* the old tree's meta is a peer's (cetrafs_frees_begin()) */
    loff_t end = offset + len;
    cetrafs_extent_t *add = NULL, *flat = NULL;
    u32 add_n = 0, add_cap = 0, flat_n = 0;
    u32 tree_have, tree_cap;
    bool built = false;
    bool landed = false; /* the publish reached the device, whatever it returned */
    int ret, loop_ret = 0;
    /* Up here, not where first used: out_free frees the map, and the
     * early exits jumped over a later declaration -- its initialiser
     * with it -- so a failed record read kvfree'd stack garbage (an Oops
     * in fallocate). The module builds with -Wjump-misses-init as an
     * error since (kmod/Makefile). */
    u64 run_lba = 0; /* blocks claimed for a run and not yet used */
    u32 run_left = 0, run_bg = 0;
    bool per_block = READ_ONCE(cetrafs_falloc_lookup_per_block);
    struct cetrafs_falloc_map map = {0};
    u32 mi = 0; /* the first map entry that does not end before b */

    start_block = (u64) offset / CETRAFS_BLOCK_SIZE;
    end_block = CETRAFS_DIV_ROUND_UP((u64) end, CETRAFS_BLOCK_SIZE);
    if (end_block > CETRAFS_MAX_FILE_BLOCKS)
        return -EFBIG;

    /*
     * The format's ceiling is not the only one. Without KEEP_SIZE this
     * grows i_size, so it is a size change and RLIMIT_FSIZE applies --
     * inode_newsize_ok() is what enforces it (and raises SIGXFSZ), and
     * it was simply never asked. A process under a 1 MiB file-size
     * limit could preallocate terabytes.
     */
    if (!keep_size) {
        ret = inode_newsize_ok(inode, end);
        if (ret)
            return ret;
    }

    /*
     * The record this call plans from: fresh unless the cache is
     * provably this node's, the gate get_block() and truncate apply
     * (CLAUDE.md rule 1). Its file_seq is the plan's stamp.
     *
     * Built into a COPY, as truncate and punch are: the new extents go
     * into a flat array, a fresh tree is built from old + new, and it
     * is published only if no other node has stamped the file since the
     * read -- otherwise every block this call allocated is freed and it
     * fails ETXTBSY, with the old tree untouched. Appending in place
     * edited live leaves through a loop measured at 11 s, so a peer
     * that opened the file in that window (nofilelock) had its extents
     * published over, with nothing left to refuse at the publish.
     */
    recs = kmalloc(2 * sizeof(*recs), GFP_NOFS);
    if (!recs)
        return -ENOMEM;
    if (!cetrafs_lock_held_for_write_locally(inode))
        cetrafs_invalidate_raw_inode(sb, inode->i_ino);
    ret = cetrafs_read_raw_inode_overlaid(sb, inode, &raw); /* torn-read-safe vs a concurrent publish */
    if (ret)
        goto out_free;
    /* The same three bounds get_block applies before it indexes the
     * inline array by eh_entries (audit L12). */
    if (cetrafs_le16(raw.eh.eh_magic) != CETRAFS_EXT_MAGIC || cetrafs_le16(raw.eh.eh_depth) > CETRAFS_EXT_MAX_DEPTH ||
        cetrafs_le16(raw.eh.eh_entries) > ARRAY_SIZE(raw.et.leaf)) {
        ret = -EIO;
        goto out_free;
    }
    old_raw = raw; /* its eh/et name the OLD tree, freed after the publish */
    /*
     * The tree holds a bounded number of extents, and on a fragmented
     * volume every block of a preallocation can be one. The plan used to
     * run to the end of the range regardless -- allocating, and growing
     * 'add' -- and only cetrafs_tree_build() refused, after all of it,
     * throwing the whole preallocation away (audit 2026-11-05, class
     * 13/12). Stop planning where the tree is full instead: what fits is
     * published and the call reports -ENOSPC, as a stop part-way does.
     * tests/kernel/fallocate_tree_full.sh.
     */
    tree_have = cetrafs_tree_extent_count(inode, &raw);
    tree_cap = cetrafs_tree_max_extents();

    if (!per_block) {
        ret = cetrafs_falloc_map_build(inode, &raw, start_block, end_block, &map);
        if (ret)
            goto out_free;
    }

    for (b = start_block; b < end_block; b++) {
        bool found = false, un = false;
        u64 hole_end = end_block; /* the hole at b ends here: next mapped block or range end */
        u32 bg_id;
        u64 lba;

        /*
         * One block per iteration, up to CETRAFS_MAX_FILE_BLOCKS of
         * them, under inode_lock -- a 16 TiB request is billions of
         * passes. Without these two lines it could neither be
         * scheduled away from nor killed: fallocate(2) on a large
         * range became an uninterruptible occupation of the CPU and
         * the inode.
         *
         * Stopping early leaves the range PARTIALLY preallocated,
         * which is allowed and is what the other filesystems do: what
         * was allocated so far is still built and published below.
         */
        if (fatal_signal_pending(current)) {
            loop_ret = -EINTR;
            break;
        }
        cond_resched();
        if (cetrafs_fallocate_block_delay_us)
            usleep_range(cetrafs_fallocate_block_delay_us, cetrafs_fallocate_block_delay_us * 2);

        /* Looked up in the OLD tree, which nothing here changes. */
        if (per_block) {
            loop_ret = cetrafs_tree_lookup(inode, &raw, b, &lba, NULL, &un, &found, false);
            if (loop_ret)
                break;
            atomic_long_inc(&cetrafs_falloc_tree_lookups);
        } else {
            while (mi < map.n && cetrafs_falloc_map_end(&map.v[mi]) <= b)
                mi++;
            if (mi < map.n && cetrafs_falloc_map_start(&map.v[mi]) <= b) {
                found = true;
                /* Its whole extent is backed: nothing in it needs a look. */
                b = cetrafs_falloc_map_end(&map.v[mi]) - 1;
            } else if (mi < map.n) {
                hole_end = min_t(u64, end_block, cetrafs_falloc_map_start(&map.v[mi]));
            }
        }
        if (found) {
            /* A run claimed past this block cannot be used across it. */
            cetrafs_falloc_run_give_back(sb, &run_lba, &run_left);
            continue; /* already backed (written or preallocated) */
        }

        if (!hint)
            hint = cetrafs_tree_last_contig_lba(inode, &raw);

        if (run_left) {
            lba = run_lba++; /* the next block of the run claimed for it */
            bg_id = run_bg;
            run_left--;
        } else {
            atomic_long_inc(&cetrafs_falloc_alloc_calls);
            loop_ret = cetrafs_alloc_pick_bg(sb, &bg_id);
            if (loop_ret)
                break;
            atomic_long_inc(&cetrafs_falloc_alloc_calls);
            loop_ret = cetrafs_alloc_data_block_near(sb, bg_id, hint, b, &lba);
            if (loop_ret == -ENOSPC || loop_ret == -EAGAIN) { /* count lying, or group released since the pick -- see the helper */
                atomic_long_inc(&cetrafs_falloc_alloc_calls);
                loop_ret = cetrafs_alloc_block_anywhere(sb, &bg_id, &lba);
            }
            if (loop_ret)
                break;
            /* The run stays in this hole: a mapped block after b ends it. */
            if (!READ_ONCE(cetrafs_falloc_run_off) && hole_end - b > 1) {
                u32 want = (u32) min_t(u64, CETRAFS_FALLOC_RUN - 1, hole_end - b - 1);
                u32 got;

                atomic_long_inc(&cetrafs_falloc_alloc_calls);
                got = cetrafs_alloc_run_after(sb, bg_id, lba + 1, want);
                if (got) {
                    /* Covered at once: claimed blocks nothing references
                     * must not be unprotected from the scrub until used. */
                    loop_ret = cetrafs_falloc_resv_cover(sb, &resv, bg_id, lba + got);
                    if (loop_ret) {
                        cetrafs_free_data_block(sb, lba); /* not used either */
                        cetrafs_falloc_run_give_back_span(sb, lba + 1, got);
                        break;
                    }
                    run_bg = bg_id;
                    run_lba = lba + 1;
                    run_left = got;
                }
            }
        }
        /* Before anything else can take long: from here until the
         * publish, the registry is all that tells the scrub it is ours. */
        loop_ret = cetrafs_falloc_resv_cover(sb, &resv, bg_id, lba);
        if (loop_ret) {
            cetrafs_free_data_block(sb, lba);
            break;
        }

        /* Extend the last new extent when both runs continue, else
         * start one. */
        if (add_n && cetrafs_ee_lblk(&add[add_n - 1]) + cetrafs_ee_len(&add[add_n - 1]) == b &&
            cetrafs_ee_pblk(&add[add_n - 1]) +
                    cetrafs_ee_len(&add[add_n - 1]) ==
                lba &&
            cetrafs_ee_len(&add[add_n - 1]) < CETRAFS_EXT_LEN_MASK) {
            cetrafs_ee_set_len(&add[add_n - 1], cetrafs_ee_len(&add[add_n - 1]) + 1, 1);
        } else {
            if ((u64) tree_have + add_n + 1 > tree_cap) {
                cetrafs_free_data_block(sb, lba);
                loop_ret = -ENOSPC; /* the tree is full: publish what fits */
                break;
            }
            if (add_n == add_cap) {
                u32 ncap = add_cap ? add_cap * 2 : 16;
                cetrafs_extent_t *na = kvmalloc_array(ncap, sizeof(*na), GFP_NOFS);

                if (!na) {
                    cetrafs_free_data_block(sb, lba);
                    loop_ret = -ENOMEM;
                    break;
                }
                if (add_n)
                    memcpy(na, add, (size_t) add_n * sizeof(*na));
                kvfree(add);
                add = na;
                add_cap = ncap;
            }
            memset(&add[add_n], 0, sizeof(add[add_n]));
            cetrafs_ee_set_lblk(&add[add_n], b);
            cetrafs_ee_set_len(&add[add_n], 1, 1);
            cetrafs_ee_set_pblk(&add[add_n], lba);
            add_n++;
        }
        hint = lba + 1; /* keep the run contiguous so it stays ONE extent */
        added++;
    }

    /* Blocks claimed for a run and not used are referenced by nothing:
     * give them back before anything is published. */
    cetrafs_falloc_run_give_back(sb, &run_lba, &run_left);

    /* Nothing allocated and nothing to grow -- or nothing allocated and
     * the loop stopped on an error: nothing to publish. A plain
     * fallocate that failed before its first block published the new
     * size anyway and then returned the error (audit 2026-11-06 M14). */
    if (!added && (keep_size || end <= i_size_read(inode) || loop_ret)) {
        ret = loop_ret;
        goto out_free;
    }
    /* Stopped part-way: grow the size only over what was allocated. */
    if (loop_ret) {
        loff_t got = 0;
        u32 k;

        for (k = 0; k < add_n; k++) {
            loff_t e = ((loff_t) cetrafs_ee_lblk(&add[k]) + cetrafs_ee_len(&add[k])) * CETRAFS_BLOCK_SIZE;

            if (e > got)
                got = e;
        }
        if (got < end)
            end = got;
    }

    if (added) {
        struct cetrafs_inode_extents ex;
        u32 old_n;

        ret = cetrafs_inode_extents_get(inode, &raw, &ex);
        if (ret)
            goto out_free_added;
        old_n = ex.entries;
        if ((u64) old_n + add_n > U32_MAX) {
            cetrafs_inode_extents_put(&ex);
            ret = -EFBIG;
            goto out_free_added;
        }
        flat = kvmalloc_array((size_t) old_n + add_n, sizeof(*flat), GFP_NOFS);
        if (!flat) {
            cetrafs_inode_extents_put(&ex);
            ret = -ENOMEM;
            goto out_free_added;
        }
        if (old_n)
            memcpy(flat, ex.arr, (size_t) old_n * sizeof(*flat));
        cetrafs_inode_extents_put(&ex);
        memcpy(flat + old_n, add, (size_t) add_n * sizeof(*flat));
        flat_n = old_n + add_n;

        /* The old tree with the new extents appended, copying only the
         * blocks that change, or a fresh tree; the old one stays intact
         * until the publish. */
        ret = cetrafs_tree_patch(inode, &raw, 0, 0, add, add_n, flat_n, cetrafs_flat_data_blocks(flat, flat_n),
                                 &meta_blocks);
        if (ret == -EAGAIN)
            ret = cetrafs_tree_build(inode, flat, flat_n, &raw, &meta_blocks);
        if (ret)
            goto out_free_added;
        built = true;
        raw.blocks = cetrafs_cpu_to_le64((cetrafs_flat_data_blocks(flat, flat_n) + meta_blocks) *
                                         (CETRAFS_BLOCK_SIZE / 512));
    }

    if (!keep_size && end > i_size_read(inode)) {
        cetrafs_zero_post_eof(inode, i_size_read(inode), end); /* invalidate_lock: the caller's */
        raw.size = cetrafs_cpu_to_le64((u64) end);
    }

    /*
     * From the publish until the frees below, the old tree's leaves and
     * interiors are named by nothing and not yet free -- a leak to any
     * scrub that looks, ours or the owning peer's, and a peer's are freed
     * one queue CAS each, long enough for its scrub to free them first
     * and its drain to free them again over a live block (audit
     * 2026-11-15 B-31). Announced before the publish, as truncate and
     * punch do.
     */
    if (built && !READ_ONCE(cetrafs_falloc_frees_unannounced)) {
        foreign = !cetrafs_tree_meta_is_ours(inode, &old_raw);
        ret = cetrafs_frees_begin(sb, &foreign);
        if (ret) {
            cetrafs_tree_free_meta_except(inode, &raw, &old_raw);
            goto out_free_added;
        }
        announced = true;
    }
    ret = cetrafs_rebuild_recheck(inode, "fallocate");
    if (!ret)
        ret = cetrafs_rebuild_publish(inode, &raw, &old_raw, NULL, -1, &landed);
    if (ret) {
        if (announced)
            cetrafs_frees_end(sb, foreign);
        if (built && !landed) /* may have landed (BL-79, as truncate): undo nothing */
            cetrafs_tree_free_meta_except(inode, &raw, &old_raw);
        if (landed) /* the record may name the added blocks: keep them */
            goto out_free;
        goto out_free_added;
    }

    atomic64_inc(&cetrafs_falloc_publishes);
    /* Published: the old tree's meta goes back -- unless a peer arrived
     * after the last check, as in truncate and punch, when what it may
     * still name is left for the scrub. */
    if (built) {
        if (cetrafs_falloc_free_stall_ms)
            msleep(cetrafs_falloc_free_stall_ms); /* TEST ONLY: see the parameter */
        cetrafs_rebuild_free_old(inode, &old_raw, &raw, "fallocate", "the old map's blocks");
    }
    if (announced)
        cetrafs_frees_end(sb, foreign);

    inode->i_blocks = cetrafs_le64(raw.blocks);
    if (!keep_size && end > i_size_read(inode))
        i_size_write(inode, end);
    cetrafs_set_ctime_disk(inode, cetrafs_now_disk());
    inode_set_mtime_to_ts(inode, inode_get_ctime(inode));
    mark_inode_dirty(inode);
    ret = loop_ret; /* a stop part-way (signal, ENOSPC) still reports why */
    goto out_free;

out_free_added:
    /* Never published, so nothing names them: give every block this
     * call allocated back. */
    {
        u32 i;

        for (i = 0; i < add_n; i++) {
            u64 p = cetrafs_ee_pblk(&add[i]);
            u32 l = cetrafs_ee_len(&add[i]), k;

            for (k = 0; k < l; k++)
                cetrafs_free_data_block(sb, p + k);
        }
    }
out_free:
    /* Published (the record names them) or given back (above): either
     * way the registry has nothing left to hold for the scrub. */
    cetrafs_falloc_resv_drop(sb, &resv);
    cetrafs_falloc_map_free(&map);
    kvfree(flat);
    kvfree(add);
    kfree(recs);
    return ret;
#undef raw
#undef old_raw
}

/*
 * fallocate changes the file the way a write does, so it drops the
 * setuid/setgid bits and moves mtime/ctime the way a write does:
 * file_modified(), as ext4 and XFS call it. It was called nowhere in
 * the module, so a group-writable setuid file kept its bit after its
 * contents were punched (audit 2026-11-05, class 23;
 * tests/kernel/fallocate_strips_suid.sh). Under inode_lock, which
 * file_remove_privs() requires, and BEFORE invalidate_lock: removing the
 * bits is a notify_change() into cetrafs_setattr().
 */
static int cetrafs_fallocate_modified(struct file *file)
{
    return file_modified(file);
}

/*
 * ZERO_RANGE in place: the written blocks of the range are zeroed where
 * they are, by the device (REQ_OP_WRITE_ZEROES), and the extent map is
 * not touched.
 *
 * The alternative, a punch then a preallocation, frees every whole block
 * and allocates a new one somewhere else. On an FC array a qemu-style
 * stream of 1 MiB write-zeroes over a written image ran at 40 ops/s that
 * way and took the image from 9 extents to 6264; zeroed in place the
 * same stream is ~800 ops/s and the layout does not move
 * (docs/internal/ZERO-RANGE-BENCHMARK.md).
 *
 * Preallocated (uninit) extents already read as zeros and are skipped;
 * holes are left to the preallocation the caller runs next; the partial
 * blocks at the edges are zeroed through the page cache, as punch does.
 *
 * Writing into blocks the file owns is what write(2) does, so this takes
 * what a write takes and what punch takes on top: inode_lock (write(2),
 * truncate, punch, defrag's steps), the direct-I/O drain, invalidate_lock
 * EXCLUSIVELY (faults and readahead cannot bring a block of the range
 * back into the cache while the device rewrites it), the write gate, and
 * punch's refusal of a file a peer has open. Before the device writes,
 * the range's cached pages are dropped and its pending conversions
 * cancelled (below): a dirty page written back after the zeroing, or a
 * conversion published after it, would put the old contents back.
 *
 * Returns -EOPNOTSUPP, having changed at most part of the range, when the
 * device cannot zero in place; the caller then runs the punch, which is
 * correct over a range in any state. *out_mapped says whether every
 * whole block of the range was found mapped, so the caller may skip the
 * preallocation.
 */
atomic64_t cetrafs_zero_inplace_blocks = ATOMIC64_INIT(0);

/* TEST ONLY: ZERO_RANGE takes the punch + preallocation path, as on a
 * device without WRITE ZEROES (tests/kernel/zero_range_inplace.sh). */
static bool cetrafs_zero_inplace_off;
cetrafs_test_param(zero_inplace_off, cetrafs_zero_inplace_off, bool, 0644);
MODULE_PARM_DESC(zero_inplace_off, "TEST ONLY: ZERO_RANGE punches and preallocates instead of zeroing in place");

/*
 * A punch or ZERO_RANGE while a peer has the file open: the range is
 * zeroed in place and nothing is freed or allocated, instead of the old
 * EOPNOTSUPP refusal. Freeing is the hazard of a peer in the file -- its
 * cached map may still name the blocks -- and zeroing blocks the file
 * keeps is what write(2) does, which a peer in the file does not stop.
 * The refusal answered qemu "not supported", and qemu stops asking: a
 * guest's discards and write-zeroes were then dropped or written as
 * zeros for the rest of that qemu process, including a VM left on the
 * source by a cancelled migration. The space a guest gives back during
 * the window stays the file's until the zero scan returns it, once the
 * file has no peer (the punch marks it, kmod/zscan.c).
 */
atomic64_t cetrafs_peer_zeroed = ATOMIC64_INIT(0);

/* TEST ONLY: refuse a punch or ZERO_RANGE of a file a peer has open
 * with EOPNOTSUPP, as before -- the control of
 * tests/kernel/punch_peer_zeroes.sh. */
static bool cetrafs_peer_zero_refuse;
cetrafs_test_param(peer_zero_refuse, cetrafs_peer_zero_refuse, bool, 0644);
MODULE_PARM_DESC(peer_zero_refuse, "TEST ONLY: punch/ZERO_RANGE refuse a file a peer has open (EOPNOTSUPP), as before");

/* Punches refused for a peer before the drain and the locks (procfs
 * punch_early_refusals); TEST ONLY punch_precheck_off: decided under
 * them only, as before. */
atomic64_t cetrafs_punch_early_refusals = ATOMIC64_INIT(0);

static bool cetrafs_punch_precheck_off;
cetrafs_test_param(punch_precheck_off, cetrafs_punch_precheck_off, bool, 0644);
MODULE_PARM_DESC(punch_precheck_off, "TEST ONLY: a punch refused for a peer drains I/O and locks the file first");

/* Can a peer-open punch or ZERO_RANGE be answered by zeroing in place?
 * Not on a device without WRITE ZEROES: a guest's fstrim would become
 * gigabytes of written zeros -- refused there, as before. */
static bool cetrafs_peer_zero_possible(struct super_block *sb)
{
    return !READ_ONCE(cetrafs_peer_zero_refuse) && !READ_ONCE(cetrafs_zero_inplace_off) && sb->s_bdev &&
           bdev_write_zeroes_sectors(sb->s_bdev);
}

/* TEST ONLY: the device zeroing of the next in-place ZERO_RANGE fails
 * after its first extent; _drop_first drops the dirty folios without
 * writing them back, as before audit 2026-11-22 N-75 -- the control of
 * tests/kernel/zero_inplace_fail_keeps_data.sh. */
static bool cetrafs_zero_inplace_fail_after_one;
cetrafs_test_param(zero_inplace_fail_after_one, cetrafs_zero_inplace_fail_after_one, bool, 0644);
MODULE_PARM_DESC(zero_inplace_fail_after_one, "TEST ONLY: the next in-place zeroing fails after its first extent");
static bool cetrafs_zero_inplace_drop_first;
cetrafs_test_param(zero_inplace_drop_first, cetrafs_zero_inplace_drop_first, bool, 0644);
MODULE_PARM_DESC(zero_inplace_drop_first, "TEST ONLY: in-place zeroing drops dirty folios without writing them back");

/*
 * The zeroing half of cetrafs_zero_range_inplace(), for a caller that
 * holds what it takes -- inode_lock, the direct-I/O drain,
 * invalidate_lock exclusively -- and has passed the write gate: written
 * blocks of the range zeroed by the device, preallocated ones and holes
 * left (they read as zeros), the partial edge blocks zeroed through the
 * page cache. The extent map is not touched and no block is freed.
 * Also a punch's answer while a peer has the file open
 * (cetrafs_fallocate()).
 */
static long cetrafs_zero_inplace_held(struct inode *inode, loff_t offset, loff_t len, cetrafs_inode_t *raw,
                                      bool *out_mapped)
{
    struct super_block *sb = inode->i_sb;
    struct cetrafs_inode_extents ex;
    u64 start_block, end_block, mapped = 0, zeroed = 0;
    loff_t isize, end, head_end, tail_start;
    bool unmap;
    u32 i;
    int ret = 0;

    *out_mapped = false;
    isize = i_size_read(inode);
    end = offset + len;
    if (end > isize)
        end = isize; /* past EOF there is no data: the preallocation's part */
    if (end <= offset) {
        ret = 0;
        return ret;
    }
    start_block = CETRAFS_DIV_ROUND_UP((u64) offset, CETRAFS_BLOCK_SIZE);
    end_block = (u64) end / CETRAFS_BLOCK_SIZE;

    if (start_block < end_block) {
        bool fail_after_one = cetrafs_test_take(cetrafs_zero_inplace_fail_after_one);

        /* Written back first, as a punch is: the folios are dropped
         * below, and a zeroing that fails partway would otherwise leave
         * the rest of the range reading its older on-disk contents --
         * neither the caller's data nor zeros (audit 2026-11-22 N-75).
         * Free when the range is clean. */
        if (!READ_ONCE(cetrafs_zero_inplace_drop_first)) {
            ret = filemap_write_and_wait_range(inode->i_mapping, (loff_t) start_block * CETRAFS_BLOCK_SIZE,
                                               (loff_t) end_block * CETRAFS_BLOCK_SIZE - 1);
            if (ret)
                return ret;
        }
        /* Unmaps and drops the folios of the whole blocks, and waits out
         * any writeback already in flight on them, which would otherwise
         * land after the zeroing. A store through a mapping now faults,
         * and the fault waits on invalidate_lock. */
        truncate_pagecache_range(inode, (loff_t) start_block * CETRAFS_BLOCK_SIZE,
                                 (loff_t) end_block * CETRAFS_BLOCK_SIZE - 1);
        /* And, as punch does, the blocks leave the pending set: a buffered
         * write into preallocated space whose conversion is still pending
         * would otherwise be flipped to written at the next close or
         * fsync, over the zeros -- publishing what was on the device. Left
         * uninit, they read as zeros, which is the point. */
        cetrafs_pending_clear(inode, start_block, end_block - 1);

        ret = cetrafs_read_raw_inode_overlaid(sb, inode, raw);
        if (ret)
            return ret;
        ret = cetrafs_inode_extents_get(inode, raw, &ex);
        if (ret)
            return ret;
        unmap = cetrafs_sb_discard_enabled(sb);
        for (i = 0; i < ex.entries && !ret; i++) {
            const cetrafs_extent_t *e = &ex.arr[i];
            u64 eb = cetrafs_ee_lblk(e);
            u64 elen = cetrafs_ee_len(e);
            u64 lo = max_t(u64, eb, start_block), hi = min_t(u64, eb + elen, end_block);
            u64 plba;

            if (lo >= hi)
                continue;
            mapped += hi - lo;
            if (cetrafs_ee_uninit(e))
                continue; /* reads as zeros already */
            plba = cetrafs_ee_pblk(e) + (lo - eb);
            /* An address read off the disk, about to aim a write (rule
             * 19): the same check every mapping gets. */
            ret = cetrafs_extent_addr_check(inode, plba, hi - lo, "extent to zero", lo);
            if (ret)
                break;
            if (fail_after_one && zeroed) {
                pr_info("TEST zero_inplace_fail_after_one: ino=%llu\n", (unsigned long long) inode->i_ino);
                ret = -EIO; /* test-only; see the parameter */
                break;
            }
            ret = cetrafs_zeroout_issue(sb, plba, hi - lo, unmap, true);
            if (!ret)
                zeroed += hi - lo;
            cond_resched();
        }
        cetrafs_inode_extents_put(&ex);
        atomic64_add(zeroed, &cetrafs_zero_inplace_blocks);
        if (ret)
            return ret;
    }

    /*
     * The edges: a block only partly inside [offset, end) keeps the rest
     * of its data, so only its in-range part is zeroed, through the
     * write path -- one piece per block, never crossing a block boundary
     * (the punch's straddle bug, rule 11). head is [offset, the first
     * boundary or end); tail is [the last boundary, end), when that is
     * not inside head.
     */
    head_end = min_t(loff_t, end, (loff_t) start_block * CETRAFS_BLOCK_SIZE);
    tail_start = max_t(loff_t, offset, (loff_t) (end & ~(loff_t) (CETRAFS_BLOCK_SIZE - 1)));
    if (offset < head_end)
        ret = cetrafs_zero_range(inode->i_mapping, offset, (size_t) (head_end - offset));
    if (!ret && tail_start < end && tail_start >= head_end)
        ret = cetrafs_zero_range(inode->i_mapping, tail_start, (size_t) (end - tail_start));
    if (!ret) {
        inode_set_mtime_to_ts(inode, inode_set_ctime_current(inode));
        mark_inode_dirty(inode);
        *out_mapped = (u64) offset + (u64) len <= (u64) isize && mapped == end_block - min(start_block, end_block);
    }
    return ret;
}

static long cetrafs_zero_range_inplace(struct file *file, loff_t offset, loff_t len, bool *out_mapped,
                                       bool *out_peer)
{
    struct inode *inode = file_inode(file);
    struct super_block *sb = inode->i_sb;
    struct block_device *bdev = sb->s_bdev;
    cetrafs_inode_t *raw = NULL;
    u32 my_node_id;
    int ret;

    *out_mapped = false;
    *out_peer = false;
    if (READ_ONCE(cetrafs_zero_inplace_off) || !bdev_write_zeroes_sectors(bdev))
        return -EOPNOTSUPP;
    raw = kmalloc(sizeof(*raw), GFP_NOFS);
    if (!raw)
        return -ENOMEM;

    inode_lock(inode);
    ret = cetrafs_fallocate_modified(file);
    if (ret) {
        inode_unlock(inode);
        kfree(raw);
        return ret;
    }
    inode_dio_wait(inode); /* before invalidate_lock: a DIO completion takes it */
    filemap_invalidate_lock(inode->i_mapping);
    ret = cetrafs_sb_is_fenced(sb) ? -EIO : cetrafs_lock_write_gate(inode);
    if (ret)
        goto out;
    ret = cetrafs_sb_get_node_id(sb, &my_node_id);
    if (ret)
        goto out;
    {
        bool blocked = false, reader = false;

        /* The extent map below is read through a verdict made now, not
         * a second ago -- the expiry a punch does -- and from this one
         * forced-fresh read: the peer check's record refills it, so the
         * walk does not read the record again (once per call, under
         * the image's exclusive locks). */
        ret = cetrafs_lock_foreign_user_settled_fill(inode, my_node_id, &blocked, &reader);
        if (ret)
            goto out;
        /* As the punch: only a peer that is IN the file, holding no
         * lock on it, is zeroed past (cetrafs_peer_zero_possible()). */
        if (blocked || (reader && !cetrafs_peer_zero_possible(sb))) {
            pr_warn_ratelimited("zero range: ino=%llu is open on another node -- refusing to zero it\n",
                                (unsigned long long) inode->i_ino);
            ret = -ETXTBSY; /* the caller makes it EOPNOTSUPP, as a punch's (A-12) */
            goto out;
        }
        /* Zeroed in place all the same: blocks the file keeps, as a
         * write would (cetrafs_peer_zero_possible()). */
        *out_peer = reader;
    }

    ret = cetrafs_zero_inplace_held(inode, offset, len, raw, out_mapped);
    if (!ret && *out_peer)
        atomic64_inc(&cetrafs_peer_zeroed);
out:
    filemap_invalidate_unlock(inode->i_mapping);
    inode_unlock(inode);
    kfree(raw);
    return ret;
}

/* TEST ONLY: a ZERO_RANGE that must grow a file a peer has open is
 * refused (EOPNOTSUPP), as before -- the control of
 * tests/kernel/punch_peer_zeroes.sh. */
static bool cetrafs_zero_grow_refuse;
cetrafs_test_param(zero_grow_refuse, cetrafs_zero_grow_refuse, bool, 0644);
MODULE_PARM_DESC(zero_grow_refuse, "TEST ONLY: a ZERO_RANGE growing a file a peer has open is refused, as before");

/*
 * The rest of a ZERO_RANGE that grows a file a peer has open, once the
 * part inside EOF is zeroed in place: the size moves to new_size and
 * nothing is allocated -- what a write past EOF does to the size, and
 * the space between reads as zeros. The preallocation the call would
 * otherwise make rewrites the extent map under the peer, which is the
 * thing a peer in the file rules out. Refused only where a write would
 * be: a peer holding the file's lock (an exclusive claim, a flock, its
 * mover's pin), or this node having handed it over.
 */
static long cetrafs_zero_range_grow(struct file *file, loff_t new_size)
{
    struct inode *inode = file_inode(file);
    struct super_block *sb = inode->i_sb;
    bool blocked = false, reader = false;
    loff_t isize;
    u32 me;
    int ret;

    if (READ_ONCE(cetrafs_zero_grow_refuse))
        return -ETXTBSY;
    inode_lock(inode);
    ret = cetrafs_fallocate_modified(file);
    if (ret)
        goto out_unlock;
    ret = inode_newsize_ok(inode, new_size);
    if (ret)
        goto out_unlock;
    filemap_invalidate_lock(inode->i_mapping);
    ret = cetrafs_sb_is_fenced(sb) ? -EIO : cetrafs_lock_write_gate(inode);
    if (!ret)
        ret = cetrafs_sb_get_node_id(sb, &me);
    if (!ret)
        ret = cetrafs_lock_foreign_user_settled(inode, me, &blocked, &reader, NULL, NULL);
    if (!ret && blocked)
        ret = -ETXTBSY;
    isize = i_size_read(inode);
    if (!ret && new_size > isize) {
        cetrafs_zero_post_eof(inode, isize, new_size);
        truncate_setsize(inode, new_size);
        inode_set_mtime_to_ts(inode, inode_set_ctime_current(inode));
        mark_inode_dirty(inode);
        atomic64_inc(&cetrafs_zero_grows);
    }
    filemap_invalidate_unlock(inode->i_mapping);
    /* Published as fallocate's own size change is, before returning. */
    if (!ret && new_size > isize) {
        ret = cetrafs_write_vfs_inode(inode);
        if (!ret)
            ret = sync_inode_metadata(inode, 1);
    }
out_unlock:
    inode_unlock(inode);
    return ret;
}

/*
 * ZERO_RANGE's preallocation, reaching ahead. qemu turns a guest's zero
 * writes into ZERO_RANGE, and a guest database zeroes a WAL segment or a
 * table extension front to back: a 16 MiB segment arrives as sixteen 1
 * MiB calls, 89% of them starting where the last one ended (pgbench -i
 * in a VM, measured 2026-12-08). Each preallocated exactly its own
 * megabyte -- a full publish of the extent map, ~4 ms of synchronous
 * metadata I/O under the image's exclusive locks -- and qemu's other
 * writes to the image queued behind every one: 88% of the calls' time
 * was waiting for the lock.
 *
 * So a range inside i_size is preallocated from its start to the next
 * zero_range_ahead_kib boundary instead, and the next calls of the
 * sequence find their blocks already preallocated: zeroed in place with
 * nothing to allocate (cetrafs_zero_range_inplace()'s "mapped"), no
 * publish. What reaches ahead changes nothing anyone can read: only
 * holes are preallocated (mapped blocks are skipped, as always), a
 * preallocated block reads as zeros as the hole did, and the reach stops
 * at i_size, so the size does not move (KEEP_SIZE for the whole reach;
 * the request itself is inside i_size, so it would not have moved it
 * either). The cost is space: up to a chunk more reserved per sequence,
 * in a file that asked for zeros right before it.
 *
 * FORWARD only, and that is what keeps ENOSPC the request's own answer:
 * cetrafs_do_allocate() allocates in logical order, so the request's
 * blocks are taken before any block of the reach. A reach that runs out
 * of space (ENOSPC, the tree full) has published the request and part
 * of the reach; the request alone is then asked again, finds itself
 * allocated, and succeeds -- where it would have succeeded before. A
 * reach that started before the request could spend the last free
 * blocks below it and fail a request that used to fit. On a full volume
 * the reach may take the last chunk of free space as a reservation in
 * this file: bounded, valid, and given back by a punch or a delete.
 * Every other answer is the request's answer: the ALLOCATE path's peer
 * refusal, fence and errors would have been the same for the exact
 * range. A range reaching past i_size is preallocated exactly, as
 * before.
 *
 * i_size is read here without the file's lock, as the two-step ZERO_RANGE
 * always had a window between its steps. A truncate landing in it leaves
 * part of the reach past the new EOF, preallocated with KEEP_SIZE: the
 * state fallocate -n makes, and the order "zero, then truncate", which
 * the caller could have had anyway.
 *
 * TEST ONLY zero_range_ahead_kib 0 restores the exact preallocation (the
 * control of tests/kernel/zero_range_ahead.sh).
 */
static unsigned int cetrafs_zero_range_ahead_kib = 8192;
cetrafs_test_param(zero_range_ahead_kib, cetrafs_zero_range_ahead_kib, uint, 0644);
MODULE_PARM_DESC(zero_range_ahead_kib, "TEST ONLY: ZERO_RANGE inside i_size preallocates on to the next boundary of this many KiB (0: the range only)");
atomic64_t cetrafs_zero_range_ahead = ATOMIC64_INIT(0);
atomic64_t cetrafs_zero_range_ahead_fallbacks = ATOMIC64_INIT(0);

static long cetrafs_zero_range_prealloc(struct file *file, int mode, loff_t offset, loff_t len)
{
    struct inode *inode = file_inode(file);
    u64 chunk = (u64) READ_ONCE(cetrafs_zero_range_ahead_kib) * 1024;
    loff_t isize = i_size_read(inode);
    loff_t a_end;
    long ret;

    /* Whole blocks only, and only inside i_size. */
    chunk -= chunk % CETRAFS_BLOCK_SIZE;
    if (!chunk || offset + len > isize)
        return cetrafs_fallocate(file, mode & FALLOC_FL_KEEP_SIZE, offset, len);
    a_end = (loff_t) min_t(u64, (u64) isize, ((u64) offset + (u64) len + chunk - 1) / chunk * chunk);
    if (a_end <= offset + len)
        return cetrafs_fallocate(file, mode & FALLOC_FL_KEEP_SIZE, offset, len);

    ret = cetrafs_fallocate(file, FALLOC_FL_KEEP_SIZE, offset, a_end - offset);
    if (ret == -ENOSPC || ret == -EFBIG) {
        atomic64_inc(&cetrafs_zero_range_ahead_fallbacks);
        return cetrafs_fallocate(file, mode & FALLOC_FL_KEEP_SIZE, offset, len);
    }
    if (!ret)
        atomic64_inc(&cetrafs_zero_range_ahead);
    return ret;
}

/*
 * fallocate(2), and the zero scan's give-back (@scan, cetrafs_zscan_punch(),
 * no @file): a punch of whole blocks that frees only if every block of
 * the range still reads zero under the punch's own locks, stops at any
 * peer in the file rather than zeroing past it, and moves no times --
 * the contents did not change.
 */
static long __cetrafs_fallocate(struct inode *inode, struct file *file, int mode, loff_t offset, loff_t len, bool scan)
{
    struct super_block *sb = inode->i_sb;
    loff_t isize, end;
    u64 start_block, end_block;
    cetrafs_inode_t *recs; /* [0]=raw, [1]=old_raw -- 2 KiB, off the stack */
#define raw (recs[0])
#define old_raw (recs[1])
    struct cetrafs_inode_extents ex;
    cetrafs_extent_t *old_flat = NULL, *new_flat = NULL;
    u32 old_n = 0, new_cap = 0;
    u32 new_n = 0;
    u64 meta_blocks = 0;
    u32 freed = 0, discard = 0;
    bool published = false; /* the map changed: the tail of the punch updates blocks/ctime */
    u64 pnow = 0; /* the punch's mtime and ctime, carried by its publish */
    bool zeroed = false;    /* a boundary block was partly zeroed: the contents changed */
    bool foreign;           /* a punched block outside our own groups (cetrafs_frees_begin()) */
    bool landed = false;    /* the publish reached the device, whatever it returned */
    unsigned int tries = 0; /* plans a peer arriving refused (CETRAFS_PUNCH_TRIES) */
    bool arrived;           /* the recheck saw a peer that opened the file during the plan */
    int ret;

    /* The capacity check vfs_fallocate() makes at s_maxbytes, against
     * the volume's capacity instead (cetrafs_write_capacity()). */
    if (offset + len > cetrafs_sb_max_file_size(sb)) {
        loff_t cap;

        ret = cetrafs_sb_capacity_for(sb, offset + len, &cap);
        if (ret)
            return ret;
        if (offset + len > cap)
            return -EFBIG;
    }

    recs = kmalloc(2 * sizeof(*recs), GFP_NOFS);
    if (!recs)
        return -ENOMEM;

    /* Punch frees extents and ALLOCATE creates preallocated ones; both
     * rewrite the map under whatever a walk last resolved. This drop is
     * taken before the locks below, so a walk in between can fill the
     * cache again: it is a hint only. What keeps a stale entry from being
     * used is the cache's key -- file_seq, depth, entry and block counts
     * (cetrafs_ext_key_matches()); tests/kernel/ext_cache_punch_refill.sh
     * runs a punch with drops disabled to check the key alone catches it. */
    cetrafs_inode_ext_cache_drop(inode);

    if (offset < 0 || len <= 0) {
        kfree(recs);
        return -EINVAL;
    }

    /*
     * ZERO_RANGE: zeroed in place where the device can
     * (cetrafs_zero_range_inplace()), then a preallocation of the range
     * for its holes and i_size -- skipped when every block was mapped and
     * nothing lies past EOF. Where the device cannot zero in place: a
     * punch, then the preallocation, as follows.
     *
     * The punch frees every whole block and zeroes the partial ones at the
     * edges; the preallocation fills the holes it left with uninit
     * extents, which read as zeroes, and moves i_size unless KEEP_SIZE.
     * Each step is the vetted path with its own locks, foreign-open
     * refusal and file_modified(). Between the two, and after a crash
     * there, the range is holes -- already zero -- so the only thing
     * ever visible is zeroes. A write landing between the steps keeps its
     * block (the preallocation skips mapped blocks): a write after the
     * zeroing, which is an order the caller could have had anyway. An
     * ENOSPC from the second step leaves the range zeroed, not allocated.
     * qemu's write-zeroes uses this; without it qemu wrote the zeroes.
     */
    if (mode == FALLOC_FL_ZERO_RANGE || mode == (FALLOC_FL_ZERO_RANGE | FALLOC_FL_KEEP_SIZE)) {
        bool mapped = false, peer = false;
        long zrc;

        kfree(recs);
        zrc = cetrafs_zero_range_inplace(file, offset, len, &mapped, &peer);
        if (zrc == -EOPNOTSUPP)
            zrc = cetrafs_fallocate(file, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, offset, len);
        else if (!zrc && mapped)
            return 0;
        /* A peer has the file open: its holes inside i_size read as
         * zeros already, and the preallocation would rewrite the map
         * under the peer. A range that grows the file moves the size
         * alone, as a write past EOF would (cetrafs_zero_range_grow()). */
        else if (!zrc && peer && ((mode & FALLOC_FL_KEEP_SIZE) || offset + len <= i_size_read(inode)))
            return 0;
        if (!zrc && !peer)
            zrc = cetrafs_zero_range_prealloc(file, mode, offset, len);
        else if (!zrc)
            zrc = cetrafs_zero_range_grow(file, offset + len);
        /* A peer has the file open and a step could not go on past it
         * (its lock held, or no WRITE ZEROES): EOPNOTSUPP, so qemu
         * writes the zeroes itself rather than failing the guest's
         * request -- see the punch's refusal (audit 2026-11-14 A-12). */
        if (zrc == -ETXTBSY)
            zrc = -EOPNOTSUPP;
        return zrc;
    }

    /* ALLOCATE: mode 0, or KEEP_SIZE alone. */
    if (mode == 0 || mode == FALLOC_FL_KEEP_SIZE) {
        long arc;

        inode_lock(inode);
        /* Strip setuid/setgid and move the times, as every write does --
         * see cetrafs_fallocate_modified(). */
        arc = cetrafs_fallocate_modified(file);
        if (arc) {
            inode_unlock(inode);
            kfree(recs);
            return arc;
        }
        /*
         * Preallocation appends extents over what are holes right now,
         * and a write fault allocating the same offset would append a
         * second extent for it.
         *
         * HELD FOR THE WHOLE CALL, and that is the long one: a 1 GiB
         * preallocation walks block by block and has been measured at
         * 11 seconds, during which a page fault on this file waits.
         * inode_lock already blocked write(2) for that long; this
         * extends the wait to faults.
         *
         * Shortening it is not free. cetrafs_do_allocate() reads the
         * record ONCE and appends to that copy for the whole loop, so
         * releasing the lock part way means appending from a stale
         * image while a fault mutates the real one -- the exact lost
         * update this lock exists to prevent. A bounded hold would
         * require re-reading the record at every release, which puts a
         * record read back on a per-chunk path (docs/PERFORMANCE.md,
         * invariant 2). Worth doing with a chunk size large enough to
         * pay for it; not worth doing by simply moving the lock.
         */
        filemap_invalidate_lock(inode->i_mapping);
        arc = cetrafs_sb_is_fenced(sb) ? -EIO : cetrafs_lock_write_gate(inode);
        /*
         * The third operation with truncate's and punch's hazard (rule
         * 16): preallocation rewrites the extent map and publishes the
         * whole file sector, last writer wins, so under nofilelock a peer
         * writing the file meanwhile has its new extents published over.
         * Same refusal, same reason, and punch's errno: EOPNOTSUPP, which
         * qemu's write-zeroes fallback past EOF and glibc's
         * posix_fallocate() read as "not here" and write the zeros
         * themselves; ETXTBSY was a guest I/O error for the whole
         * pre-copy of a migration (audit 2026-11-15 B-11,
         * tests/kernel/fallocate_foreign_open.sh).
         */
        if (!arc) {
            u32 my_node_id;
            bool blocked = false, reader = false;

            arc = cetrafs_sb_get_node_id(sb, &my_node_id);
            if (!arc)
                arc = cetrafs_lock_foreign_user_settled(inode, my_node_id, &blocked, &reader, NULL, NULL);
            if (!arc && (blocked || reader)) {
                pr_warn_ratelimited("fallocate: ino=%llu is open on another node -- refusing to rewrite its map\n",
                                    (unsigned long long) inode->i_ino);
                arc = READ_ONCE(cetrafs_falloc_foreign_etxtbsy) ? -ETXTBSY : -EOPNOTSUPP;
            }
        }
        if (!arc) {
            arc = cetrafs_do_allocate(inode, offset, len, mode & FALLOC_FL_KEEP_SIZE);
            /* A peer that opened the file after the check above, seen by
             * the recheck before the publish or by the planned CAS, is
             * the same refusal and gets the same errno (audit 2026-11-22
             * N-274). */
            if (arc == -ETXTBSY && !READ_ONCE(cetrafs_falloc_foreign_etxtbsy))
                arc = -EOPNOTSUPP;
        }
        filemap_invalidate_unlock(inode->i_mapping);
        inode_unlock(inode);
        kfree(recs);
        return arc;
    }

    if (mode != (FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE)) {
        kfree(recs);
        return -EOPNOTSUPP;
    }

    /*
     * Where a peer in the file means a refusal (no WRITE ZEROES to zero
     * it in place instead), say so BEFORE the drain and the locks below:
     * they stall every other I/O on the file, and a guest discarding
     * through a migration paid that per discard only to be refused.
     * Refusing early is the safe direction; a "nobody" here is judged
     * again under the locks, where it decides.
     */
    if (!cetrafs_peer_zero_possible(sb) && !READ_ONCE(cetrafs_punch_precheck_off)) {
        bool blocked = false, reader = false;
        u32 me;

        if (!cetrafs_sb_get_node_id(sb, &me) &&
            !cetrafs_lock_foreign_user_settled(inode, me, &blocked, &reader, NULL, NULL) && (blocked || reader)) {
            pr_warn_ratelimited("punch: ino=%llu is open on another node -- refusing to free its blocks\n",
                                (unsigned long long) inode->i_ino);
            atomic64_inc(&cetrafs_punch_early_refusals);
            kfree(recs);
            return -EOPNOTSUPP;
        }
    }

    inode_lock(inode);
    ret = file ? cetrafs_fallocate_modified(file) : 0;
    if (ret) {
        inode_unlock(inode);
        kfree(recs);
        return ret;
    }
    /* Same reason as cetrafs_truncate_shrink(): a punch frees blocks,
     * and in-flight direct I/O is aimed at the physical ones. Drained
     * BEFORE invalidate_lock: an O_DIRECT write's completion takes it to
     * convert what it wrote (cetrafs_dio_end_io()), so waiting for that
     * completion while holding it deadlocks. inode_lock, held from here
     * on, keeps a new direct write from starting after the drain. */
    inode_dio_wait(inode);
    /* And the same reason again for page faults, which hold no
     * inode_lock at all: this excludes them from the window between
     * dropping the cached folios below and freeing the blocks behind
     * them. Taken for the whole call, including the no-op fast path --
     * an uncontended rwsem is nothing next to the tree walk that
     * follows, and one exit point cannot forget to drop it. */
    filemap_invalidate_lock(inode->i_mapping);

again:
    /* The leaves the punch walks decide what is freed: not through a
     * verdict cached a second ago (cetrafs_lock_expire_verdicts()). */
    cetrafs_lock_expire_verdicts(inode);
    /* A punch changes the file: not while it is handed to a peer. */
    ret = cetrafs_lock_write_gate(inode);
    if (ret)
        goto out;

    /*
     * And the same refusal truncate gives, for the same reason -- which
     * cetrafs_setattr()'s own comment already states about BOTH of
     * them: "a truncate/punch landing under [a peer's open file] both
     * frees blocks the writer is still extending into and gets its
     * extent removal reverted by the writer's eventual flush, leaving
     * extents that reference FREE blocks."
     *
     * The reasoning covered punch; the guard was only ever added to
     * truncate. Under `nofilelock` -- the mount mode a VM datastore
     * actually runs in -- no exclusive claim exists for the claim check
     * to see, so a peer writing an image while this node punches a hole
     * in it was simply allowed.
     *
     * A peer with the file merely open is the same -ETXTBSY unlink
     * gives. Punching a hole in a file another host is writing is not a
     * meaningful operation on this workload.
     */
    {
        u32 my_node_id;

        ret = cetrafs_sb_get_node_id(sb, &my_node_id);
        if (ret)
            goto out;
        {
            bool blocked = false, reader = false;

            ret = cetrafs_lock_foreign_user_settled(inode, my_node_id, &blocked, &reader, NULL, NULL);
            if (ret)
                goto out;
            /* The zero scan gives back only what nobody else may name:
             * any peer ends its pass (the mark stays). */
            if (scan && (blocked || reader)) {
                ret = -EAGAIN;
                goto out;
            }
            /* Only a peer that is IN the file: one holding its lock (an
             * exclusive claim, a flock, its mover's pin) is refused as
             * before -- zeros written under a move are copied away. */
            if (reader && !blocked && cetrafs_peer_zero_possible(sb)) {
                bool m;

                /* Zeroed, not freed: the range reads as zeros, the map
                 * the peer may hold stays true (cetrafs_peer_zeroed). */
                ret = cetrafs_zero_inplace_held(inode, offset, len, &raw, &m);
                if (!ret) {
                    atomic64_inc(&cetrafs_peer_zeroed);
                    /* What a free would have given back is the file's
                     * still: marked for the zero scan, once the file has
                     * no peer (cetrafs_zscan_mark()). */
                    cetrafs_zscan_mark(inode, &raw);
                }
                goto out;
            }
            if (blocked || reader) {
                pr_warn_ratelimited("punch: ino=%llu is open on another node -- refusing to free its blocks\n",
                                    (unsigned long long) inode->i_ino);
                /*
                 * Reached only where the range cannot be zeroed instead
                 * (above): a peer holding the file's lock, or a device
                 * without WRITE ZEROES.
                 *
                 * EOPNOTSUPP, not ETXTBSY. A punch is how a guest's
                 * discard and write-zeroes reach the image, and during a
                 * live migration under nofilelock the destination holds
                 * it open for the whole precopy. qemu turns any other
                 * errno into a guest I/O error; this one it reads as
                 * "not here": a discard is skipped (advisory anyway) and
                 * write-zeroes falls back to writing zeros -- correct
                 * data, nothing freed under the peer (audit 2026-11-14
                 * A-12).
                 */
                ret = -EOPNOTSUPP;
                goto out;
            }
        }
    }

    isize = i_size_read(inode);
    end = offset + len;
    if (end > isize)
        end = isize; /* nothing to free past EOF -- not an error */
    if (end <= offset) {
        ret = 0;
        goto out;
    }

    start_block = CETRAFS_DIV_ROUND_UP((u64) offset, CETRAFS_BLOCK_SIZE);
    end_block = (u64) end / CETRAFS_BLOCK_SIZE; /* only whole blocks strictly inside [offset,end) get freed */
    /* The give-back checked whole blocks only: an edge it did not read
     * (the range clamped at an unaligned EOF) is not zeroed for it, and
     * its times do not move. */
    if (scan && ((offset | end) & (CETRAFS_BLOCK_SIZE - 1))) {
        ret = -ENODATA;
        goto out;
    }

    if (start_block >= end_block) {
        /*
         * No WHOLE block lies inside [offset, end), so nothing is freed
         * here -- the general boundary handling below assumes the two
         * boundaries are in *different* blocks, which does not hold.
         *
         * But "covers no whole block" is NOT "lies within one block",
         * and conflating the two was a kernel BUG reachable by any user
         * with write access to a file: punching [PAGE_SIZE-1, +2)
         * straddles a block boundary while covering no whole block, and
         * the single zeroing below then handed block_write_begin() a
         * range crossing the end of the folio it was given --
         * `BUG_ON(to > folio_size)`, fs/buffer.c.
         *
         * Zeroing goes through the ordinary write path, which is given
         * one folio at a time, so every range handed to it must stay
         * inside one block. Split on the boundary. The two blocks are
         * adjacent by construction: a gap of two would put a whole
         * block inside the hole and we would not be here.
         */
        u64 first_block = (u64) offset / CETRAFS_BLOCK_SIZE;
        u64 last_block = (u64) (end - 1) / CETRAFS_BLOCK_SIZE;

        if (first_block == last_block) {
            ret = cetrafs_zero_range(inode->i_mapping, offset, (size_t) (end - offset));
        } else {
            loff_t split = (loff_t) last_block * CETRAFS_BLOCK_SIZE;

            ret = cetrafs_zero_range(inode->i_mapping, offset, (size_t) (split - offset));
            if (!ret)
                ret = cetrafs_zero_range(inode->i_mapping, split, (size_t) (end - split));
        }
        if (!ret) { /* the contents changed: mtime with ctime (audit L24) */
            inode_set_mtime_to_ts(inode, inode_set_ctime_current(inode));
            mark_inode_dirty(inode);
        }
        goto out;
    }

    /*
     * Nothing in core changes before the record is published: the same
     * order as truncate (cetrafs_truncate_shrink()). The page-cache drop
     * and the boundary zeroing used to come first, so a punch whose
     * record write failed had already thrown away dirty data inside the
     * hole -- the blocks stayed mapped and read back their older on-disk
     * contents, neither the data nor the zeroes -- and zeroed the
     * boundary halves through the ordinary write path, where writeback
     * made them durable. A failed punch must leave the file as it was.
     *
     * So write the range back first (ext4 does the same before a punch):
     * the dirty data then is the on-disk data, and a failure leaves the
     * file exactly as the caller last wrote it. Free when the range is
     * clean, which is what a discard over a sparse image mostly is.
     */
    ret = filemap_write_and_wait_range(inode->i_mapping, offset, end - 1);
    if (ret)
        goto out;

    ret = cetrafs_read_raw_inode_overlaid(sb, inode, &raw); /* torn-read-safe vs a concurrent publish */
    if (ret)
        goto out;
    old_raw = raw; /* names the OLD tree; freed after publish */
    if (scan) {
        /* Rule 15: judged here, under the locks that keep every writer
         * out until the publish, from the map just read -- not from the
         * scan's look a moment ago. */
        ret = cetrafs_zscan_range_zero(inode, &raw, start_block, end_block);
        if (ret) {
            if (ret > 0)
                ret = -ENODATA; /* written meanwhile: kept */
            goto out;
        }
    } else {
        /* No peer, and a zero scan owed: this node may give it back. */
        cetrafs_zscan_consider(inode, &raw);
    }

    /* Flatten the whole tree (any depth) into an independent copy. */
    ret = cetrafs_inode_extents_get(inode, &raw, &ex);
    if (ret)
        goto out;
    old_n = ex.entries;
    /* +2 slack: the do_free pass below re-runs the punch over this copy
     * purely to free the blocks, and an interior punch SPLITS an extent
     * (one more entry). Sized exactly old_n, cetrafs_leaf_array_punch()'s
     * dry run would see count+1 > max and refuse with -ENOSPC, freeing
     * NOTHING -- the punched blocks then leak (bitmap set, no extent).
     * The split write also needs the room. (new_flat gets the same +2.) */
    old_flat = kvmalloc_array(old_n + 2, sizeof(*old_flat), GFP_NOFS);
    if (!old_flat) {
        cetrafs_inode_extents_put(&ex);
        ret = -ENOMEM;
        goto out;
    }
    if (old_n)
        memcpy(old_flat, ex.arr, (size_t) old_n * sizeof(*old_flat));
    cetrafs_inode_extents_put(&ex);

    /* Punch a COPY. A single contiguous hole splits at most one extent,
     * so +2 slack is ample; cetrafs_leaf_array_punch() dry-runs and
     * refuses up front if it would not fit, changing nothing. */
    new_cap = old_n + 2;
    new_flat = kvmalloc_array(new_cap, sizeof(*new_flat), GFP_NOFS);
    if (!new_flat) {
        kvfree(old_flat);
        ret = -ENOMEM;
        goto out;
    }
    if (old_n)
        memcpy(new_flat, old_flat, (size_t) old_n * sizeof(*new_flat));
    new_n = old_n;
    ret = cetrafs_leaf_array_punch(sb, new_flat, &new_n, new_cap, start_block, end_block, &freed,
                                   /*do_free=*/false);
    if (ret) {
        kvfree(new_flat);
        kvfree(old_flat);
        goto out;
    }

    /*
     * Nothing to free and the map is byte-identical: this punch has no
     * effect, so publish NOTHING. Rebuilding and republishing an
     * identical tree costs journalled leaf/index writes -- two cache
     * flushes and three synchronous waits each -- for a no-op.
     *
     * This is the common case, not an edge case. qemu-img convert
     * through the `zeroinit:` driver turns writes-of-zeroes into
     * write_zeroes, which reaches us as PUNCH_HOLE; against a freshly
     * created (sparse) target most of those ranges are already holes.
     * Measured on a shared LUN: 1739 such calls at 5.1 ms each -- 8.9 s
     * of synchronous metadata writes to change nothing -- which is what
     * made a UI-driven migration crawl while the same clone from the
     * CLI, which does not use zeroinit, ran at full speed.
     *
     * Checked by content, not just by the freed count, so a punch that
     * only RESHAPES the map (a split freeing nothing) still publishes.
     *
     * Nothing to PUBLISH is not nothing to DO: the boundary blocks
     * partly inside the range still hold data that must read as zeros,
     * and the map says nothing about them. Skipping their zeroing here
     * left a hole reading back an older write
     * (tests/kernel/punch_noop_zeroes_boundary.sh).
     */
    if (freed == 0 && new_n == old_n &&
        (old_n == 0 || !memcmp(new_flat, old_flat, (size_t) old_n * sizeof(*new_flat)))) {
        kvfree(new_flat);
        kvfree(old_flat);
        ret = 0;
        goto zero_boundaries;
    }

    /* Copy what the hole touches, or build a fresh tree; the old one
     * stays intact until we publish. */
    ret = cetrafs_tree_patch(inode, &raw, start_block, end_block, NULL, 0, new_n,
                             cetrafs_flat_data_blocks(new_flat, new_n), &meta_blocks);
    if (ret == -EAGAIN)
        ret = cetrafs_tree_build(inode, new_flat, new_n, &raw, &meta_blocks);
    if (ret) {
        kvfree(new_flat);
        kvfree(old_flat);
        goto out;
    }

    raw.blocks =
        cetrafs_cpu_to_le64((cetrafs_flat_data_blocks(new_flat, new_n) + meta_blocks) * (CETRAFS_BLOCK_SIZE / 512));

    /* As truncate: announced before the publish, ended after the frees. */
    foreign = !(cetrafs_flat_range_is_ours(sb, old_flat, old_n, start_block, end_block) &&
                cetrafs_tree_meta_is_ours(inode, &old_raw));
    ret = cetrafs_frees_begin(sb, &foreign);
    if (ret) {
        cetrafs_tree_free_meta_except(inode, &raw, &old_raw);
        kvfree(new_flat);
        kvfree(old_flat);
        goto out;
    }
    ret = cetrafs_rebuild_recheck(inode, "punch");
    arrived = false;
    if (ret == -ETXTBSY)
        arrived = true;
    if (!ret) /* the punch's own mtime goes out with its map */
        ret = cetrafs_rebuild_publish(inode, &raw, &old_raw, scan ? NULL : &pnow, -1, &landed);
    if (ret) {
        cetrafs_frees_end(sb, foreign);
        if (!landed) /* may have landed (BL-79, as truncate): undo nothing */
            cetrafs_tree_free_meta_except(inode, &raw, &old_raw);
        kvfree(new_flat);
        kvfree(old_flat);
        /*
         * A peer that opened the file since the check above (the
         * recheck): nothing was published and nothing freed. Asked again
         * from the top, under the locks still held: a peer still in the
         * file gets the range zeroed in place, the answer one seen at
         * the start gets. Refusing instead was EOPNOTSUPP, and qemu stops
         * discarding for good on it -- the destination of a migration
         * opening the image mid-TRIM was enough (TEST ONLY
         * punch_late_refuse: as before). Bounded: a peer that keeps
         * coming and going gets the refusal.
         *
         * NOT a peer that STAMPED the file since the plan (the planned
         * swap refused): it changed the file while this node had it
         * open, so the size this node holds in core is older than the
         * record, and a second plan publishes it over the peer's
         * (tests/kernel/rebuild_peer_stamp.sh caught exactly that).
         * Refused, as before.
         */
        if (arrived && !scan && !landed && ++tries < CETRAFS_PUNCH_TRIES && !READ_ONCE(cetrafs_punch_late_refuse)) {
            freed = 0;
            discard = 0;
            meta_blocks = 0;
            atomic64_inc(&cetrafs_punch_replans);
            goto again;
        }
        /* The refusal: qemu reads ETXTBSY as a guest I/O error (A-12;
         * fallocate's, N-274). */
        if (ret == -ETXTBSY && !READ_ONCE(cetrafs_punch_stamp_etxtbsy))
            ret = -EOPNOTSUPP;
        goto out;
    }

    /* Published. Only now drop the cached folios over the hole: the
     * blocks behind them are about to be freed, and a stale cached copy
     * would let a later read return old data instead of the zero a hole
     * must read as. Still before the free, and invalidate_lock (held
     * for the whole call) keeps a fault from re-instantiating one in
     * between. This also zeroes the cached halves of the boundary
     * blocks. Deliberately after the no-op check above -- evicting a
     * live file's page cache on every no-op punch is both pointless and
     * a throughput loss in its own right. */
    truncate_pagecache_range(inode, offset, end - 1);
    /* As truncate: the punched blocks leave the pending set. */
    cetrafs_pending_clear(inode, start_block, end_block - 1);

    if (cetrafs_punch_pagecache_delay_ms)
        msleep(cetrafs_punch_pagecache_delay_ms); /* test-only; see the parameter */

    /* Free the OLD tree's meta, then the punched DATA blocks (a do_free
     * pass over the old flat array) -- same two-pass, publish-before-free
     * shape as cetrafs_truncate_shrink(). */
    if (cetrafs_rebuild_free_old(inode, &old_raw, &raw, "punch", "the punched blocks")) {
        u32 discard_entries = old_n;
        int fret;

        fret = cetrafs_leaf_array_punch(sb, old_flat, &discard_entries, old_n + 2, start_block, end_block, &discard,
                                            /*do_free=*/true);
        if (fret)
            pr_err("punch: freeing the old blocks failed (%d) -- %u block(s) may have leaked\n", fret, freed);
    }
    cetrafs_frees_end(sb, foreign);
    kvfree(new_flat);
    kvfree(old_flat);
    published = true;

zero_boundaries:
    /* Boundary blocks only partly inside [offset, end) keep the data
     * outside the hole: zero just the in-hole half of each (the tail of
     * offset's block, the head of end's block), through the ordinary
     * write path so the zeroes reach the device. After the publish, so a
     * failed punch never got here -- and also after a punch that had no
     * whole block to free, which still owes these zeroes. */
    if (offset & (CETRAFS_BLOCK_SIZE - 1)) {
        loff_t block_end = (loff_t) start_block * CETRAFS_BLOCK_SIZE;

        ret = cetrafs_zero_range(inode->i_mapping, offset, (size_t) (block_end - offset));
        zeroed = true;
    }
    if (!ret && (end & (CETRAFS_BLOCK_SIZE - 1))) {
        loff_t block_start = (loff_t) end_block * CETRAFS_BLOCK_SIZE;

        ret = cetrafs_zero_range(inode->i_mapping, block_start, (size_t) (end - block_start));
        zeroed = true;
    }
    /* A punch changes the file's contents: mtime moves with ctime, as
     * on ext4 and XFS (audit L24) -- a backup or sync tool that trusts
     * mtime otherwise never sees the hole. */
    if (!published) {
        if (zeroed) {
            inode_set_mtime_to_ts(inode, inode_set_ctime_current(inode));
            mark_inode_dirty(inode);
        }
        goto out; /* the map did not change: nothing below applies */
    }

    inode->i_blocks = cetrafs_le64(raw.blocks);
    if (!scan) {
        cetrafs_set_ctime_disk(inode, pnow);
        cetrafs_set_mtime_disk(inode, pnow); /* what the publish carried */
    }
    mark_inode_dirty(inode);
    /* The direct write persists it; the VFS call then clears the dirty
     * state so the inode can still accept cross-node refreshes. Both
     * halves are needed -- see cetrafs_setattr_locked()'s comment. */
    {
        int wret = cetrafs_write_vfs_inode(inode);

        if (!wret)
            wret = sync_inode_metadata(inode, 1);
        if (!ret)
            ret = wret;
    }

out:
    filemap_invalidate_unlock(inode->i_mapping);
    inode_unlock(inode);
    kfree(recs);
    return ret;
#undef raw
#undef old_raw
}

static long cetrafs_fallocate(struct file *file, int mode, loff_t offset, loff_t len)
{
    return __cetrafs_fallocate(file_inode(file), file, mode, offset, len, false);
}

/* The zero scan's give-back of [offset, offset + len), whole blocks:
 * 0 freed, -ENODATA not zero any more, -EAGAIN a peer in the file. */
long cetrafs_zscan_punch(struct inode *inode, loff_t offset, loff_t len)
{
    return __cetrafs_fallocate(inode, NULL, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, offset, len, true);
}

struct cetrafs_setattr_ns {
    unsigned int ia_valid; /* which of mode/uid/gid this setattr changes */
    u32 kill;              /* S_ISUID/S_ISGID a privilege kill drops, else 0 */
    /* Regular files: what the foreign-user check judged, and whether the
     * swap found someone it did not (then nothing is applied). */
    bool guard;
    u32 my_node_id;
    u32 judged_owner;
    u64 judged_readers;
    bool refused;
    __le32 mode;
    __le32 uid;
    __le32 gid;
    __le64 ctime;
};

static void cetrafs_ns_apply_setattr(cetrafs_inode_t *rec, void *arg)
{
    struct cetrafs_setattr_ns *u = arg;

    /*
     * The foreign-user check ran before this swap, and a peer can open
     * the file in between: its lock or presence lands, it reads the
     * record for its cached mode, and this chmod lands after -- the peer
     * then writes with a mode that has lost the setuid bit set here, and
     * the kill its write owes never happens (or, the other way, keeps a
     * bit this call dropped). Both live in this sector, so they are
     * re-asked inside the swap: a lock or presence the check did not
     * judge refuses the whole setattr. Per attempt -- a retry re-reads.
     */
    u->refused = false;
    if (u->guard) {
        u64 mine = 1ULL << (u->my_node_id % CETRAFS_MAX_READER_NODES);
        u32 owner = cetrafs_le32(rec->lock_owner_node);

        if (cetrafs_lock_mode_held(cetrafs_le32(rec->lock_mode)) && owner != u->my_node_id &&
            owner != u->judged_owner)
            u->refused = true;
        if (cetrafs_le64(rec->read_open_nodes) & ~mine & ~u->judged_readers)
            u->refused = true;
        if (u->refused)
            return; /* nothing of ours: the image goes back as it is */
    }

    /*
     * Only what THIS setattr changes. The values come from the in-core
     * inode, which nothing refreshes once the namespace lock is held
     * (an fd-based futimens/ftruncate never even looks the file up):
     * writing all three back reverted a peer's chmod/chown committed
     * since this node last read the record. The rest stays as the
     * fresh image has it. ctime moves on every setattr.
     * tests/kernel/setattr_keeps_peer_mode.sh.
     *
     * A privilege kill is a change TO the mode, not a mode: a write,
     * fallocate or chown by an unprivileged caller asks to drop
     * setuid/setgid, and notify_change() turns that into ATTR_MODE with
     * the CACHED mode minus the bits. Written whole, it put back every
     * other bit a peer's chmod had changed -- a chmod o-rwx undone by
     * the next write. Only the dropped bits are cleared in the fresh
     * record.
     */
    if (u->kill)
        rec->mode = cetrafs_cpu_to_le32(cetrafs_le32(rec->mode) & ~u->kill);
    else if (u->ia_valid & ATTR_MODE)
        rec->mode = u->mode;
    if (u->ia_valid & ATTR_UID)
        rec->uid = u->uid;
    if (u->ia_valid & ATTR_GID)
        rec->gid = u->gid;
    rec->ctime = u->ctime;
}

/* TEST ONLY: pause a regular file's setattr between its foreign-user
 * check and its swap, where a peer's open can land
 * (tests/kernel/setattr_kill_fresh_mode.sh). */
static unsigned int cetrafs_setattr_guard_stall_ms;
cetrafs_test_param(setattr_guard_stall_ms, cetrafs_setattr_guard_stall_ms, uint, 0644);
MODULE_PARM_DESC(setattr_guard_stall_ms, "TEST ONLY: pause a setattr between its foreign-user check and its swap");

/* TEST ONLY: a grow-truncate whose publish is refused keeps the grown
 * size in-core, as before audit 2026-11-22 N-74 -- the control of
 * tests/kernel/setattr_rollback.sh. */
static bool cetrafs_setattr_grow_kept_on_fail;
cetrafs_test_param(setattr_grow_kept_on_fail, cetrafs_setattr_grow_kept_on_fail, bool, 0644);
MODULE_PARM_DESC(setattr_grow_kept_on_fail, "TEST ONLY: a refused grow-truncate keeps its grown size in-core");

/* TEST ONLY: refuse setattr's next namespace publish, as a CAS the
 * device refused would (tests/kernel/setattr_rollback.sh). */
static bool cetrafs_setattr_ns_fail_once;
cetrafs_test_param(setattr_ns_fail_once, cetrafs_setattr_ns_fail_once, bool, 0644);
MODULE_PARM_DESC(setattr_ns_fail_once, "TEST ONLY: fail setattr's next namespace-sector publish with -EIO");

/* TEST ONLY: a same-size truncate under a peer's open returns 0 even
 * when it owes a setuid/setgid kill, as before audit 2026-11-22 N-73 --
 * the control of tests/kernel/fallocate_foreign_open.sh. */
static bool cetrafs_setattr_same_size_drops_kill;
cetrafs_test_param(setattr_same_size_drops_kill, cetrafs_setattr_same_size_drops_kill, bool, 0644);
MODULE_PARM_DESC(setattr_same_size_drops_kill, "TEST ONLY: a same-size truncate under a peer drops its setuid kill");

static int cetrafs_setattr_locked(struct mnt_idmap *idmap, struct dentry *dentry, struct iattr *attr)
{
    struct {
        umode_t mode;
        kuid_t uid;
        kgid_t gid;
        struct timespec64 atime, mtime, ctime;
    } saved;
    struct inode *inode = d_inode(dentry);
    loff_t grown_from = -1; /* the size before a grow-truncate, to put back if the publish is refused */
    u32 judged_owner = CETRAFS_NODE_ID_NONE, guard_node = 0;
    u64 judged_readers = 0;
    bool guard = false;
    int ret;

    ret = setattr_prepare(idmap, dentry, attr);
    if (ret)
        return ret;

    /* A record exclusively locked by a LIVE other node is that node's to
     * write -- path-based truncate(2)/chmod/chown never go through .open,
     * so the whole-file lock does not gate them, and one node could
     * shrink (and FREE the blocks of!) a file another node is streaming
     * to. Same refusal unlink already applies, for the same reason; a
     * stale holder doesn't block (and its journal gets replayed first
     * inside the check, same as unlink's path). Directories/symlinks
     * never carry the lock, so this is a no-op for them. */
    if (S_ISREG(inode->i_mode)) {
        u32 my_node_id = 0;
        bool blocked = false;

        ret = cetrafs_sb_get_node_id(inode->i_sb, &my_node_id);
        if (ret)
            return ret;

        if (attr->ia_valid & ATTR_SIZE) {
            /*
             * A SIZE change frees or reshapes the file's extents, so the
             * claim check alone is not enough: under nofilelock no
             * exclusive claim ever exists (the check below is inert
             * there), yet a peer can have the file OPEN and be actively
             * writing it -- its per-block record updates are deferred
             * dirt (the hot-path budget), and a truncate/punch landing
             * under it both frees blocks the writer is still extending
             * into and gets its extent removal reverted by the writer's
             * eventual flush, leaving extents that reference FREE blocks.
             * unlink, rename-replace and eviction already refuse to free
             * under a live peer's open presence for exactly this reason
             * (ns-fuzz); truncate was the one block-freeing
             * path that did not. A peer with the file merely open is the
             * same refusal unlink gives (-ETXTBSY), and truncating a
             * file another host is writing is not a meaningful operation
             * on the VM-image workload this serves.
             */
            bool reader = false;

            ret = cetrafs_lock_foreign_user_settled(inode, my_node_id, &blocked, &reader, NULL, NULL);
            if (ret)
                return ret;
            /* A resize to the size the file has frees and reshapes
             * nothing: done, not refused -- qemu's resize to the current
             * length under a migration's open destination was an error
             * to the guest (B-11). What is left of it is not ours to
             * write while a peer uses the file: its times are the file
             * domain the peer writes, and are skipped (POSIX owes them
             * only when the size changes). A setuid/setgid kill is not
             * skippable -- the VFS turned it into a mode change, which
             * is a chmod, and a chmod under a live peer is refused
             * below; returning 0 here dropped it in silence (audit
             * 2026-11-22 N-73, tests/kernel/fallocate_foreign_open.sh). */
            if ((blocked || reader) && attr->ia_size == i_size_read(inode) &&
                !READ_ONCE(cetrafs_falloc_foreign_etxtbsy)) {
                if ((attr->ia_valid & ATTR_MODE) && !READ_ONCE(cetrafs_setattr_same_size_drops_kill))
                    return -ETXTBSY;
                return 0;
            }
            if (blocked || reader)
                return -ETXTBSY;
        } else {
            /* Same reasoning as the size branch above: a peer that has
             * SUSPENDED this file's automatic lock (lock.c, the handoff
             * window) is still writing it and is published only as
             * presence, so the lock alone no longer answers "is a live
             * writer here?". chmod/chown rewrite the record. What it
             * judged is re-asked inside the swap below
             * (cetrafs_ns_apply_setattr()). Not for a size change: its
             * shrink has published before that swap, and refusing there
             * would report a truncate that happened as failed. */
            bool reader = false;

            ret = cetrafs_lock_foreign_user_settled(inode, my_node_id, &blocked, &reader, &judged_owner,
                                                    &judged_readers);
            if (ret)
                return ret;
            if (blocked || reader)
                return -ETXTBSY;
            guard = true;
        }
        guard_node = my_node_id;
    }

    if ((attr->ia_valid & ATTR_SIZE) && attr->ia_size != i_size_read(inode)) {
        /* Shrinking frees blocks whose folios a concurrent fault would
         * otherwise re-instantiate; growing changes the map a fault may
         * be allocating into. Both exclude faults -- see
         * cetrafs_page_mkwrite(), which takes this EXCLUSIVELY. Shared
         * would exclude these two and not another fault, and two
         * faults allocating at once is the lost update that cost 56
         * blocks of a writer's data.
         *
         * A shrink first drains direct I/O, and must do it HERE, before
         * invalidate_lock: an O_DIRECT write's completion takes that
         * lock to convert what it wrote (cetrafs_dio_end_io()) before
         * its in-flight count drops, so waiting for it under the lock
         * hangs both sides uninterruptibly
         * (tests/kernel/dio_truncate_drain.sh). inode_lock, held by the
         * VFS, keeps a new direct write from starting after the drain. */
        if (attr->ia_size < i_size_read(inode))
            inode_dio_wait(inode);
        filemap_invalidate_lock(inode->i_mapping);
        /* Under inode_lock (the VFS holds it here): not while this node
         * has handed the file to a peer -- cetrafs_lock_write_gate(). */
        ret = cetrafs_lock_write_gate(inode);
        if (!ret) {
            if (attr->ia_size < i_size_read(inode))
                ret = cetrafs_truncate_shrink(inode, attr->ia_size);
            else {
                grown_from = i_size_read(inode);
                cetrafs_zero_post_eof(inode, i_size_read(inode), attr->ia_size);
                truncate_setsize(inode, attr->ia_size);
            }
        }
        filemap_invalidate_unlock(inode->i_mapping);

        if (ret)
            return ret;
    }

    /* What setattr_copy() is about to change in-core, kept so a refused
     * publish can put it back: left in place, a chmod that FAILED stays
     * in the inode, and the next setattr of anything else publishes it
     * (audit L36). */
    {
        saved.mode = inode->i_mode;
        saved.uid = inode->i_uid;
        saved.gid = inode->i_gid;
        saved.atime = inode_get_atime(inode);
        saved.mtime = inode_get_mtime(inode);
        saved.ctime = inode_get_ctime(inode);
    }
    setattr_copy(idmap, inode, attr);
    mark_inode_dirty(inode);

    /*
     * mark_inode_dirty() only schedules this for the VFS's own (often
     * much-delayed) writeback -- nothing else calls .write_inode
     * synchronously here. Without persisting now, a peer node's
     * dir.c::cetrafs_d_revalidate() reading this inode fresh right
     * after chmod/chown/utimes/grow-truncate returns would still see
     * the pre-change on-disk record (mode bits, size, ...), since
     * nothing durable happened yet. Found via a real two-node repro:
     * chmod and truncate-grow changes never became visible to a reader
     * that had already resolved the file once before. Shrinking
     * already persists its own size/extent changes synchronously
     * inside cetrafs_truncate_shrink() -- this additionally re-persists
     * the (by-then-correct) full record, which is a harmless redundant
     * write, not worth special-casing around.
     *
     * BOTH halves are needed, and getting that wrong lost chmods.
     *
     * The direct write is what guarantees the record actually receives
     * this change: it is unconditional. sync_inode_metadata() is not --
     * it writes only if the VFS still believes there is dirt, so a
     * concurrent background writeback that cleared the dirty state and
     * then did not persist the new value leaves nothing to write and
     * the change is simply gone. Replacing the direct write with it
     * (the first version of this fix) lost 1-2 chmods per 1200 in three
     * runs out of five of record_write_vs_fresh_read.sh; with the
     * direct write restored, five runs out of five are clean.
     *
     * The sync_inode_metadata() call is still here because only the VFS
     * path CLEARS the dirty state, and a dirty inode is one
     * cetrafs_apply_raw_to_vfs_inode() refuses to refresh
     * -- so leaving it dirty blocks cross-node refreshes of this inode
     * until the VFS's own writeback gets round to it, on an inode that
     * has just been modified and is therefore exactly one under
     * contention. It costs a second record write when the inode is
     * still dirty, which setattr can afford (it is not the close path).
     */
    /* v0x0005: the identity half of the change -- mode/uid/gid, plus the
     * ctime POSIX owes every setattr -- lives in the NAMESPACE sector and
     * is published here by its CAS, under the namespace lock the wrapper
     * holds. The file half (size from a grow-truncate, times) goes
     * through write_vfs_inode()'s file-sector CAS below. Both direct and
     * unconditional, for the reason the comment above records: relying
     * on writeback lost 1-2 chmods per 1200. */
    {
        struct cetrafs_setattr_ns u = {
            .ia_valid = attr->ia_valid,
            /* ATTR_KILL_* survive notify_change()'s conversion, so they
             * tell a kill from a chmod; what it dropped is the
             * difference setattr_copy() just made. */
            .kill = (attr->ia_valid & (ATTR_KILL_SUID | ATTR_KILL_SGID)) && (attr->ia_valid & ATTR_MODE)
                        ? (u32) (saved.mode & ~inode->i_mode & (S_ISUID | S_ISGID))
                        : 0,
            .guard = guard,
            .my_node_id = guard_node,
            .judged_owner = judged_owner,
            .judged_readers = judged_readers,
            .mode = cetrafs_cpu_to_le32(inode->i_mode),
            .uid = cetrafs_cpu_to_le32(i_uid_read(inode)),
            .gid = cetrafs_cpu_to_le32(i_gid_read(inode)),
            .ctime = cetrafs_cpu_to_le64(cetrafs_ctime_disk(inode)),
        };
        cetrafs_inode_t nsraw;

        cetrafs_invalidate_raw_inode(inode->i_sb, inode->i_ino);
        ret = cetrafs_read_raw_inode(inode->i_sb, inode->i_ino, &nsraw);
        if (!ret && READ_ONCE(cetrafs_setattr_ns_fail_once) && cetrafs_test_take(cetrafs_setattr_ns_fail_once))
            ret = -EIO; /* test-only; see the parameter */
        if (!ret && cetrafs_setattr_guard_stall_ms && guard) {
            msleep(cetrafs_setattr_guard_stall_ms); /* test-only; see the parameter */
            cetrafs_invalidate_raw_inode(inode->i_sb, inode->i_ino);
            ret = cetrafs_read_raw_inode(inode->i_sb, inode->i_ino, &nsraw);
        }
        if (!ret)
            ret = cetrafs_inode_ns_cas(inode->i_sb, inode->i_ino, cetrafs_le64(nsraw.generation), &nsraw,
                                       cetrafs_ns_apply_setattr, &u);
        if (!ret && u.refused)
            ret = -ETXTBSY; /* a peer opened it since the check */
        if (ret) {
            inode->i_mode = saved.mode;
            inode->i_uid = saved.uid;
            inode->i_gid = saved.gid;
            inode_set_atime_to_ts(inode, saved.atime);
            inode_set_mtime_to_ts(inode, saved.mtime);
            inode_set_ctime_to_ts(inode, saved.ctime);
            /* A grow is in-core only until write_vfs_inode() below: put
             * the size back too, or the dirty inode publishes it at its
             * next writeback and a truncate that reported failure
             * happens after all (audit 2026-11-22 N-74). A shrink has
             * published before this point and stays. */
            if (grown_from >= 0 && !READ_ONCE(cetrafs_setattr_grow_kept_on_fail)) {
                filemap_invalidate_lock(inode->i_mapping);
                truncate_setsize(inode, grown_from);
                filemap_invalidate_unlock(inode->i_mapping);
            }
            return ret;
        }
    }

    ret = cetrafs_write_vfs_inode(inode);
    if (ret)
        return ret;
    return sync_inode_metadata(inode, 1);
}

/* Bracketed in the per-inode namespace lock (nslock.c) every dirent
 * mutation and xattr set uses: setattr is a whole-record metadata
 * mutation any node may issue on any file at any time (it never goes
 * through .open), and its read-decide-write of the record must not race
 * the other namespace-locked operations on the same record. Same wrapper
 * shape as dir.c's *_locked() workers. */
int cetrafs_setattr(struct mnt_idmap *idmap, struct dentry *dentry, struct iattr *attr)
{
    struct inode *set[] = {d_inode(dentry)}; /* the file's own record is what changes */
    int ret;

    /* The capacity check inode_newsize_ok() makes at s_maxbytes, against
     * the volume's capacity instead (cetrafs_write_capacity()). */
    if ((attr->ia_valid & ATTR_SIZE) && S_ISREG(set[0]->i_mode) &&
        attr->ia_size > cetrafs_sb_max_file_size(set[0]->i_sb)) {
        loff_t cap;

        ret = cetrafs_sb_capacity_for(set[0]->i_sb, attr->ia_size, &cap);
        if (ret)
            return ret;
        if (attr->ia_size > cap)
            return -EFBIG;
    }

    /* Two callers wait in the lock instead of restarting (nslock.c):
     * file_remove_privs() from a write, whose AIO and io_uring
     * completions turn a restart into EINTR; and an open's O_TRUNC
     * (ATTR_OPEN), which runs AFTER the open may have created the file --
     * restarted, open(O_CREAT|O_EXCL|O_TRUNC) would then fail EEXIST on
     * its own file. It holds no parent lock, so waiting costs no one. */
    ret = (attr->ia_valid & (ATTR_KILL_SUID | ATTR_KILL_SGID | ATTR_KILL_PRIV | ATTR_OPEN))
              ? cetrafs_nslock_acquire_set(set, ARRAY_SIZE(set))
              : cetrafs_nslock_acquire_set_vfs(set, ARRAY_SIZE(set));
    if (ret)
        return ret;

    ret = cetrafs_setattr_locked(idmap, dentry, attr);
    cetrafs_nslock_release_set(set, ARRAY_SIZE(set));
    return ret;
}

/*
 * The tree blocks of a regular file wait in core for the boundary
 * (leafdefer.c) and are written here, through the journal, in one batch.
 * 'mapping_locked': the caller already holds invalidate_lock. 'raw' is
 * no longer walked -- the deferred-block registry knows which blocks are
 * this inode's -- and stays in the signature for the callers that
 * already read it.
 */
int cetrafs_flush_tree_blocks(struct inode *inode, const cetrafs_inode_t *raw, bool mapping_locked)
{
    (void) raw;
    return cetrafs_deferred_flush_inode(inode, mapping_locked);
}

/* TEST ONLY: fsync_meta's final cache flush is skipped -- the negative
 * control of tests/crash/fsync_volatile.sh. Only that flush, not the
 * ones inside the metadata publishes, so the crash test must show what the
 * final flush alone was covering. */
static bool cetrafs_fsync_flush_skip;
cetrafs_test_param(fsync_flush_skip, cetrafs_fsync_flush_skip, bool, 0644);
MODULE_PARM_DESC(fsync_flush_skip, "TEST ONLY: fsync does not issue its final device cache flush");

/* TEST ONLY: a datasync fsync publishes the record as a full fsync does,
 * times included -- the control of tests/kernel/fdatasync_overwrite.sh. */
static bool cetrafs_datasync_full;
cetrafs_test_param(datasync_full, cetrafs_datasync_full, bool, 0644);
MODULE_PARM_DESC(datasync_full, "TEST ONLY: fdatasync publishes the record's timestamps too");

/*
 * The metadata sync of an fdatasync. It is the VFS path, so the inode's
 * dirty state is cleared afterwards (cetrafs_apply_raw_to_vfs_inode()
 * refuses to refresh a dirty inode, the trap the comment in
 * cetrafs_fsync_meta() describes). What differs is the scope: while it
 * runs, a cetrafs_dsync_scope names this task and this inode, and
 * cetrafs_write_vfs_inode() then leaves time-only dirt unpublished (see
 * inode.c). The scope is task-local: a writeback or another task's sync
 * of the same inode never sees it, so their times are still published.
 *
 * WHY THE SKIP IS SAFE. The record publish is skipped only when there is
 * no shadow and size and blocks are unchanged, so it can only drop a
 * change that touches neither. Every change to a regular file's extent
 * state reaches the device one of two ways, and neither depends on this
 * sync:
 *   - staged in the shadow (cetrafs_inode_fd_stage(), file.c get_block:
 *     a new block; the uninit-to-written conversion of a preallocated
 *     block, whether from write(2) via convert_pending, an O_DIRECT
 *     completion, or the buffered path). A staged shadow sets fd_dirty,
 *     so have_shadow is true and the record is published with it. The
 *     conversion keeps blocks unchanged, which is why the blocks check
 *     alone would NOT catch it: the shadow is what carries it.
 *   - published synchronously by the operation that made it (truncate,
 *     punch, fallocate, defrag, the namespace paths, via the _fd
 *     publishers, under fd_pub_mutex). It is on the device before that
 *     operation returns, so it is not left for this sync to publish.
 * The one thing that can still change in core without either is the
 * times, and those are what the scope drops. A datasync that finds
 * nothing staged therefore has nothing to make durable beyond the data
 * and the leaves, which fsync_meta flushes before this call. The
 * dropped times are not lost: the scope re-dirties the inode after the
 * VFS clears it, so writeback or the next full sync publishes them, and
 * a clean unmount still does. tests/kernel/fdatasync_overwrite.sh counts
 * the publishes, and tests/crash/fsync_volatile.sh checks the cuts.
 */
static int cetrafs_sync_inode_meta(struct inode *inode, bool datasync)
{
    struct cetrafs_dsync_scope scope = {.inode = inode};
    int ret;

    if (!datasync || READ_ONCE(cetrafs_datasync_full))
        return sync_inode_metadata(inode, 1);
    cetrafs_dsync_enter(&scope);
    ret = sync_inode_metadata(inode, 1);
    cetrafs_dsync_exit(&scope);
    if (scope.times_dropped)
        mark_inode_dirty_sync(inode);
    return ret;
}

/* TEST ONLY: fsync publishes the record after a failed bitmap or tree
 * flush, as before audit 2026-11-15 BL-22 (tests/kernel/fsync_flush_fail.sh). */
static bool cetrafs_fsync_publish_after_fail;
cetrafs_test_param(fsync_publish_after_fail, cetrafs_fsync_publish_after_fail, bool, 0644);
MODULE_PARM_DESC(fsync_publish_after_fail, "TEST ONLY: fsync publishes the record after a failed tree flush");

/*
 * Everything of fsync past the data writeback of its range: the pending
 * buffered blocks, then the allocation bits, the tree blocks, the record
 * and the device cache. `locked`: the caller already holds inode_lock and
 * invalidate_lock (exclusively) -- the lock suspension does.
 */
static int cetrafs_fsync_meta(struct inode *inode, int ret, bool locked, bool datasync)
{
    struct super_block *sb = inode->i_sb;
    cetrafs_inode_t raw;
    int ret2;

    /* Before the bitmaps: converting can split a leaf, which allocates. */
    ret2 = locked ? cetrafs_convert_pending_locked(inode) : cetrafs_convert_pending(inode);
    if (ret2 && !ret)
        ret = ret2;

    /*
     * A spilled file's extent map lives in external leaf (and, at depth
     * 2, interior) blocks that file_write_and_wait_range() never touches
     * -- raw metadata, not part of the inode's page-cache mapping. A
     * contiguous append only extends the last extent's length in place,
     * which cetrafs_get_block() deliberately does not sync, so without
     * this an fsync could return with the data on disk but the extents
     * that FIND it still short -- a silent truncation across a crash.
     */
    /* Allocation bits first, for the same reason as the close path: an
     * fsync that makes the extents durable while their bitmap bits are
     * not leaves blocks referenced-but-free if this node then dies. */
    ret2 = cetrafs_alloc_flush_bitmaps(sb);
    if (ret2 && !ret)
        ret = ret2;

    /* Torn-read-safe vs a concurrent publish. A record that cannot be
     * read names leaves that cannot be flushed: an error, not a skip. */
    ret2 = cetrafs_read_raw_inode_overlaid(sb, inode, &raw);
    if (!ret2 && cetrafs_le16(raw.eh.eh_magic) == CETRAFS_EXT_MAGIC && cetrafs_le16(raw.eh.eh_depth) >= 1)
        ret2 = cetrafs_flush_tree_blocks(inode, &raw, locked);
    if (ret2 && !ret)
        ret = ret2;

    /*
     * The record: i_size, i_blocks, and at depth 0 the extent list
     * itself.
     *
     * Through the VFS's sync_inode_metadata() rather than by calling
     * cetrafs_write_vfs_inode() directly, because only the VFS path
     * CLEARS the inode's dirty state afterwards. A first version called
     * the writer directly and left the inode dirty, which is not merely
     * untidy: cetrafs_apply_raw_to_vfs_inode() refuses to refresh a
     * dirty inode, so a refresh cannot revert unwritten local
     * changes), so an inode left dirty by every fsync would stop
     * accepting cross-node refreshes entirely -- its page cache never
     * dropped, a peer's rewrite never seen. Caught by
     * extent_leaf_staleness.sh, which went from pass to fail on exactly
     * that.
     */
    /* Not over a failed flush (rule 8, audit BL-22): the record names
     * the tree and the bits the steps above could not make durable. It
     * stays dirty, for the next boundary; the fsync reports the error. */
    if (ret && !READ_ONCE(cetrafs_fsync_publish_after_fail))
        return ret;
    ret2 = cetrafs_sync_inode_meta(inode, datasync);
    if (ret2 && !ret)
        ret = ret2;

    /*
     * Flush the block device's volatile write cache. file_write_and_wait
     * and sync_inode_metadata only guarantee the writes COMPLETED, not
     * that they left any on-disk cache -- on hardware with a volatile
     * cache, fsync returning without this is a durability lie (the data
     * can be lost on power failure). cetrafs_dir_fsync() already does
     * this; a file fsync owes the same. On a device with no volatile
     * cache (a battery-backed LUN, the primary target) the block layer
     * makes it a no-op.
     */
    ret2 = READ_ONCE(cetrafs_fsync_flush_skip) ? 0 : cetrafs_issue_flush(sb, CETRAFS_FL_FSYNC);
    if (ret2 && !ret)
        ret = ret2;

    return ret;
}

/*
 * fsync()/fdatasync().
 *
 * Data pages first (file_write_and_wait_range), then the extent-tree
 * blocks that FIND that data, then the inode record -- in that order.
 *
 * Once a file spills past four inline extents its map lives in external
 * leaf (and, deeper, interior) blocks, raw metadata outside the
 * inode's page-cache mapping, and a contiguous append only extends the
 * last extent's length in place without syncing it. So a flush that
 * skipped them could return with the data durable but the map that finds
 * it short -- data present on the device but unreachable and referenced
 * by nothing: a silent truncation plus leaked blocks after a crash. For
 * a datastore of VM images that is the guest's flush barrier being a lie.
 *
 * Order matters: the tree goes down BEFORE the record. A crash between
 * them then leaves a file whose size is short of its extents, which
 * reads correctly; the other order leaves a size that claims data the
 * extents cannot map.
 */
static int __cetrafs_fsync(struct file *file, loff_t start, loff_t end, bool locked, bool datasync)
{
    int ret = file_write_and_wait_range(file, start, end);

    if (ret)
        return ret;
    return cetrafs_fsync_meta(file_inode(file), 0, locked, datasync);
}

/*
 * fsync()/fdatasync() from the VFS.
 *
 * Unless the mount has `fsynctimes`, a full fsync leaves a time-only
 * record change to writeback exactly as fdatasync does
 * (cetrafs_sync_inode_meta()). Times are in nanoseconds, so every write
 * moves mtime and dirties the record, and publishing a time-only change
 * costs a forced-fresh record read, the F-8 lease read and a COMPARE AND
 * WRITE on top of the cache flush: about four device round trips per
 * fsync instead of one (measured on an FC array: 1.9 ms against 0.5 ms).
 * What is given up is only the times: a crash may lose the last
 * mtime/atime, never data, size or extents -- every structural change is
 * still published (the skip's conditions are in cetrafs_sync_inode_meta()).
 * The skipped times stay owed: the inode is re-dirtied, so writeback
 * publishes them, and close and the lock suspension
 * (cetrafs_file_make_durable()) publish everything regardless.
 */
static int cetrafs_fsync(struct file *file, loff_t start, loff_t end, int datasync)
{
    struct inode *inode = file_inode(file);

    return __cetrafs_fsync(file, start, end, false, datasync || !cetrafs_sb_fsync_times(inode->i_sb));
}

/* sync(2)/syncfs(2): what fsync would do, for an inode with buffered
 * blocks still to mark written (super_ops.c's cetrafs_sync_fs()). Its
 * data was written back before ->sync_fs(wait) runs. */
int cetrafs_inode_sync_pending(struct inode *inode)
{
    if (!cetrafs_pending_any(inode))
        return 0;
    return cetrafs_fsync_meta(inode, 0, false, false);
}

/*
 * Everything the last-writer close makes durable, for a file that is
 * STAYING open. lock.c's suspension path calls it before handing this
 * file's exclusive lock to a peer: data, extent-tree blocks, allocation
 * bitmaps and the record must all be on the device before the peer can
 * open, exactly as at close.
 */
int cetrafs_file_make_durable(struct file *file, bool locked)
{
    return __cetrafs_fsync(file, 0, LLONG_MAX, locked, false);
}

/* TEST ONLY: pause a regular file's write-open before it publishes its
 * lock or presence -- after the lookup refreshed the inode, where a
 * peer's chmod can land (tests/kernel/setattr_kill_fresh_mode.sh). */
static unsigned int cetrafs_open_publish_stall_ms;
cetrafs_test_param(open_publish_stall_ms, cetrafs_open_publish_stall_ms, uint, 0644);
MODULE_PARM_DESC(open_publish_stall_ms, "TEST ONLY: pause a write-open before it publishes its lock or presence");

/*
 * A write-open adopts the record's mode, owner and group as they are
 * AFTER its lock or presence is on the device.
 *
 * The VFS decides a write's setuid/setgid kill from the in-core mode,
 * and nothing refreshes that while the file is open -- a peer's chmod
 * is refused from then on (cetrafs_setattr_locked() and the re-check in
 * its swap). What is left is the chmod that landed BEFORE the publish
 * and after the lookup's refresh: a peer's chmod +s there left this
 * node's mode without the bit, and an unprivileged write here kept it.
 * Read after the publish, under inode_lock so no local setattr is half
 * applied, the record has it.
 */
static int cetrafs_open_adopt_identity(struct inode *inode)
{
    cetrafs_inode_t *raw = kmalloc(sizeof(*raw), GFP_NOFS);
    int ret;

    if (!raw)
        return -ENOMEM;
    inode_lock(inode);
    cetrafs_invalidate_raw_inode(inode->i_sb, inode->i_ino);
    ret = cetrafs_read_raw_inode(inode->i_sb, inode->i_ino, raw);
    if (!ret && cetrafs_le64(raw->generation) != cetrafs_inode_get_generation(inode))
        ret = -ESTALE; /* the number is another file's now */
    if (!ret && ((inode->i_mode ^ cetrafs_le32(raw->mode)) & S_IFMT) == 0)
        cetrafs_inode_adopt_identity(inode, raw);
    inode_unlock(inode);
    kfree(raw);
    return ret;
}

/* generic_file_open() first (standard large-file/maxbytes check), then
 * the cross-node exclusive lock gate (cetrafs_lock_open()). */
static int cetrafs_open(struct inode *inode, struct file *file)
{
    int ret = cetrafs_read_gate(inode->i_sb);

    if (ret)
        return ret;
    ret = generic_file_open(inode, file);

    if (ret)
        return ret;
    /* Non-blocking I/O (io_uring's inline issue, RWF_NOWAIT): see
     * cetrafs_dio_overwrite_write() for what is served without blocking
     * and __cetrafs_file_write_iter() for the -EAGAIN everything else gets. */
    if (S_ISREG(inode->i_mode) && !READ_ONCE(cetrafs_nowait_off))
        file->f_mode |= FMODE_NOWAIT;
    if (S_ISREG(inode->i_mode) && (file->f_mode & FMODE_WRITE) && READ_ONCE(cetrafs_open_publish_stall_ms))
        msleep(cetrafs_test_take(cetrafs_open_publish_stall_ms)); /* test-only, one-shot; see the parameter */
    ret = cetrafs_lock_open(inode, file);
    if (ret || !S_ISREG(inode->i_mode) || !(file->f_mode & FMODE_WRITE))
        return ret;
    ret = cetrafs_open_adopt_identity(inode);
    if (ret)
        cetrafs_release(inode, file); /* ->release is not called for a failed open */
    return ret;
}

static int cetrafs_release(struct inode *inode, struct file *file)
{
    /* Hand back any unused speculative run BEFORE the lock release
     * flushes free counts, so the returned blocks are included in that
     * flush instead of sitting reserved-but-unreferenced until the
     * scrub notices. */
    cetrafs_inode_drop_reservation(inode);
    if (file->f_mode & FMODE_WRITE)
        cetrafs_tree_resv_drop(inode); /* the converts' kept tree reserve (F-5) */
    /* A fragmented file's sorted map is megabytes: kept only while the
     * file is open (cetrafs_inode_sorted_runs()). */
    cetrafs_inode_smap_drop(inode);
    cetrafs_inode_xmap_drop(inode); /* the read path's, likewise */
    return cetrafs_lock_release(inode, file);
}

/* TEST ONLY: mark this inode damaged as the defrag ioctl starts, the
 * way a read that found damage while the fd was open would have
 * (tests/kernel/defrag_damaged_refused.sh). */
static unsigned long long cetrafs_defrag_damage_ino;
cetrafs_test_param(defrag_damage_ino, cetrafs_defrag_damage_ino, ullong, 0644);
MODULE_PARM_DESC(defrag_damage_ino, "TEST ONLY: mark this inode damaged as a defrag ioctl on it starts");

/* The defrag core lives in defrag.c (per-file relocation + the automatic
 * background worker); this file only owns the ioctl entry point, since
 * the fd-based trigger is file-ops territory. */
static long cetrafs_defrag_ioctl(struct file *file, struct cetrafs_defrag_stats __user *uarg)
{
    struct inode *inode = file_inode(file);
    struct cetrafs_defrag_stats stats = {0};
    long ret;

    if (!(file->f_mode & FMODE_WRITE))
        return -EBADF; /* the write-open IS the cross-node exclusivity */
    if (READ_ONCE(cetrafs_defrag_damage_ino) && cetrafs_defrag_damage_ino == inode->i_ino) {
        WRITE_ONCE(cetrafs_defrag_damage_ino, 0);
        cetrafs_sb_corrupt_inode(inode); /* TEST ONLY */
    }

    /*
     * An ioctl that writes has to ask the MOUNT for permission, not
     * just the file: FMODE_WRITE says this descriptor was opened for
     * writing, and says nothing about the mount still being writable
     * now. Every other write path here goes through the VFS, which
     * takes this for them; an ioctl is on its own.
     */
    ret = mnt_want_write_file(file);
    if (ret)
        return ret;

    /*
     * And the flags that mean "do not touch this file". Relocation does
     * not change a byte of content, but it rewrites the inode record
     * and moves every block -- which is exactly what an immutable or
     * append-only file is promised will not happen to it.
     *
     * NOT TESTED, and said plainly rather than left to look covered:
     * cetrafs implements no FS_IOC_SETFLAGS, so neither flag can be set
     * on one of its inodes from userspace at all, and nothing in the
     * harness can reach this branch. It is here because the day the
     * flag becomes settable is not the day anybody will remember to
     * come back for it.
     */
    if (IS_IMMUTABLE(inode) || IS_APPEND(inode)) {
        ret = -EPERM;
        goto out_drop_write;
    }

    /* Turned off for this mount: refuse rather than silently doing
     * nothing, so an operator who disabled it and then ran
     * defrag.cetra is told why. This is the gate that makes "nothing on
     * this mount pins a file's exclusive lock for an optimisation" true
     * -- the janitor's own switch leaves this path open. */
    if (!cetrafs_sb_defrag_allowed(inode->i_sb)) { /* the switch, and nofilelock (issue 13) */
        ret = -EOPNOTSUPP;
        goto out_drop_write;
    }

    /* Pin this node's exclusive lock for the pass (the caller's own
     * write-open already holds it, so this just marks it pinned and
     * defers its eventual release until the move finishes), then run the
     * same incremental mover the background path uses. */
    ret = cetrafs_lock_defrag_begin(inode);
    if (ret)
        goto out_drop_write;
    ret = cetrafs_defrag_inode(inode, &stats, false);
    cetrafs_lock_defrag_end(inode);

    if (ret == 0 && uarg && copy_to_user(uarg, &stats, sizeof(stats)))
        ret = -EFAULT;

out_drop_write:
    mnt_drop_write_file(file);
    return ret;
}

static long cetrafs_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    switch (cmd) {
    case CETRAFS_IOC_DEFRAG:
        return cetrafs_defrag_ioctl(file, (struct cetrafs_defrag_stats __user *) arg);
    case FS_IOC_SHUTDOWN:
        return cetrafs_shutdown_ioctl(file_inode(file)->i_sb, (u32 __user *) arg);
    default:
        return -ENOTTY;
    }
}
