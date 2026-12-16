// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * dmpath.c -- find the devices underneath a device-mapper node.
 *
 * WHY THIS EXISTS. cetrafs's cross-node exclusion is one atomic SCSI
 * COMPARE AND WRITE per claim (caw.c), issued in-kernel with
 * scsi_execute_cmd(), which needs a struct scsi_device. A dm node has
 * none: a dm device is not a SCSI device, and dm-multipath remaps BIOs
 * -- it has no representation for a passthrough CDB at all. (Userspace
 * `sg_compare_and_write /dev/mapper/mpathX` works only because SG_IO is
 * an ioctl, which dm forwards to a path via .prepare_ioctl; there is no
 * in-kernel caller for that machinery, and a module cannot fabricate the
 * __user pointer SG_IO requires now that set_fs() is gone.)
 *
 * So on multipath -- mandatory in the production deployments this
 * filesystem targets -- cetrafs saw class=none and fell back to the
 * single-mounter gate, i.e. no clustering at all, even though the LUN
 * and dm both handle CAW perfectly (verified end to end: a CAW through a
 * dm node succeeds, and a deliberate miscompare returns MISCOMPARE).
 *
 * The fix is to send that one command to a SCSI path underneath while
 * every ordinary read and write keeps going through dm, so multipath
 * failover still covers the data path. This file answers only the
 * narrow question "which devices are under this dm node?"; caw.c decides
 * which of them is usable (see its identity guard -- a path whose LBA
 * space is not identical to the dm node's would put CAW on the wrong
 * blocks).
 *
 * HOW. dm's own table-walk helpers (dm_get_live_table, dm_table_get_
 * target) are not exported to modules, so the table cannot be read
 * directly. What IS available is what dm publishes for exactly this
 * purpose: /sys/block/<dm>/slaves/, the holder/slave links the block
 * layer maintains (bd_link_disk_holder). Each entry's own "dev"
 * attribute gives major:minor, so resolution never depends on /dev
 * naming or on udev having run.
 */
#define pr_fmt(fmt) "cetrafs: " fmt

#include <linux/blkdev.h>
#include <linux/buffer_head.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/cred.h>
#include <linux/fs_struct.h>
#include <linux/sched/mm.h>
#include <linux/sched/task.h>
#include <linux/pid_namespace.h>

#include <linux/delay.h>
#include <linux/crc32c.h>
#include "kmod.h"

/* One directory level of /sys/block/<dm>/slaves/ collected by name. */
struct cetrafs_slave_dir {
    struct dir_context ctx;
    char names[CETRAFS_DM_MAX_SLAVES][DISK_NAME_LEN];
    unsigned int n;
    bool truncated;
};

static bool cetrafs_slave_actor(struct dir_context *ctx, const char *name, int namlen, loff_t off, u64 ino,
                                unsigned int dtype)
{
    struct cetrafs_slave_dir *d = container_of(ctx, struct cetrafs_slave_dir, ctx);

    (void) off;
    (void) ino;
    (void) dtype;

    if (namlen == 1 && name[0] == '.')
        return true;
    if (namlen == 2 && name[0] == '.' && name[1] == '.')
        return true;
    if (namlen <= 0 || namlen >= DISK_NAME_LEN)
        return true; /* not a device name we can use */
    if (d->n >= ARRAY_SIZE(d->names)) {
        d->truncated = true;
        return false; /* stop iterating */
    }

    memcpy(d->names[d->n], name, namlen);
    d->names[d->n][namlen] = '\0';
    d->n++;
    return true;
}

/* TEST ONLY: resolve inside the caller's path walk, as before
 * (tests/kernel/caw_not_ready_rotates.sh's control). */
static bool cetrafs_dmpath_nested_walk;
cetrafs_test_param(dmpath_nested_walk, cetrafs_dmpath_nested_walk, bool, 0644);

/*
 * Open a sysfs path the same way whoever triggered the resolution.
 *
 * filp_open() resolves against the CURRENT task's root, mount namespace
 * and credentials, and the resolution runs from whatever task first
 * needs a compare-and-swap: a mount from a container with its own /sys
 * (or none), a chrooted caller, a task whose credentials cannot read
 * sysfs. The answer -- which SCSI path carries this LUN's CAW -- must
 * not depend on any of that (audit L31). So the lookup starts at init's
 * root, under kernel credentials.
 *
 * And as a walk of its own, not a continuation of the caller's. A CAS
 * runs inside open(2), mkdir(2) and the rest, i.e. inside the caller's
 * own path walk, and a nested walk inherits that walk's symlink count
 * and hands its own back when it ends (fs/namei.c set_nameidata() /
 * restore_nameidata()). Every resolution follows a few sysfs symlinks,
 * so after five or six of them in one system call -- a path refusing
 * CAWs, rotated away from and back -- every lookup failed ELOOP, the
 * volume had "no path" until that system call ended, and an undecided
 * swap waited out its window on it. The caller's walk is parked for the
 * duration and put back untouched.
 */
/* TEST ONLY: every sysfs lookup fails ENOENT, as they all did on 7.3
 * before the root below was PID 1's (tests/kernel/dmpath_sysfs_unreachable.sh). */
static bool cetrafs_dmpath_sysfs_hidden;
cetrafs_test_param(dmpath_sysfs_hidden, cetrafs_dmpath_sysfs_hidden, bool, 0644);
MODULE_PARM_DESC(dmpath_sysfs_hidden, "TEST ONLY: make /sys unreachable to the dm path walk");

/*
 * The root of the init process -- PID 1 of the initial pid namespace,
 * the host's root whatever the caller's.
 *
 * NOT init_task's. That used to be the same thing, and from Linux 7.3 on
 * it is not: init_task (and every kernel thread) keeps the kernel's own
 * initial root, which is now an empty filesystem the real root is
 * mounted ON TOP of -- and a lookup that STARTS at a root never crosses
 * a mount stacked on that root. Every /sys lookup then failed ENOENT,
 * every multipath LUN looked like a device with nothing under it, and
 * the volume mounted on the no-CAW fallback, one node only. /proc/2/root
 * shows it: empty on 7.3, the real root on 7.1.
 */
static int cetrafs_init_root(struct path *root)
{
    struct task_struct *init;
    int ret = -ESRCH;

    rcu_read_lock();
    init = READ_ONCE(init_pid_ns.child_reaper);
    if (init)
        get_task_struct(init);
    rcu_read_unlock();
    if (!init)
        return ret;
    task_lock(init);
    if (init->fs) {
        get_fs_root(init->fs, root);
        ret = 0;
    }
    task_unlock(init);
    put_task_struct(init);
    return ret;
}

/* TEST ONLY: while set to N+1, every open of /sys/block/dm-N/slaves
 * fails -ENOMEM -- a failure that is not an absence
 * (tests/kernel/dmpath_sysfs_unreachable.sh, audit N-284). */
static unsigned int cetrafs_dmpath_slaves_fail_dm;
cetrafs_test_param(dmpath_slaves_fail_dm, cetrafs_dmpath_slaves_fail_dm, uint, 0644);
MODULE_PARM_DESC(dmpath_slaves_fail_dm, "TEST ONLY: N+1: opening dm-N's slaves directory fails -ENOMEM");

static bool cetrafs_dmpath_slaves_fail_now(const char *path)
{
    unsigned int k = READ_ONCE(cetrafs_dmpath_slaves_fail_dm);
    char want[48];

    if (!k)
        return false;
    snprintf(want, sizeof(want), "/sys/block/dm-%u/slaves", k - 1);
    return !strcmp(path, want);
}

static struct file *cetrafs_sysfs_open(const char *path, int flags)
{
    struct nameidata *outer = current->nameidata;
    struct path root;
    struct cred *kcred;
    const struct cred *old;
    struct file *f;
    int ret;

    if (READ_ONCE(cetrafs_dmpath_sysfs_hidden))
        return ERR_PTR(-ENOENT);
    if (cetrafs_dmpath_slaves_fail_now(path))
        return ERR_PTR(-ENOMEM); /* test-only; see the parameter */
    ret = cetrafs_init_root(&root);
    if (ret)
        return ERR_PTR(ret);
    kcred = prepare_kernel_cred(&init_task);
    if (!kcred) {
        path_put(&root);
        return ERR_PTR(-ENOMEM);
    }
    old = override_creds(kcred);
    if (!READ_ONCE(cetrafs_dmpath_nested_walk))
        current->nameidata = NULL;
    f = file_open_root(&root, path, flags, 0);
    current->nameidata = outer;
    revert_creds(old);
    path_put(&root);
    put_cred(kcred);
    return f;
}

/* Read a sysfs "dev" attribute ("8:0\n") into a dev_t. */
static int cetrafs_sysfs_devt(const char *path, dev_t *out)
{
    char buf[32];
    struct file *f;
    loff_t pos = 0;
    ssize_t n;
    unsigned int maj, min;

    f = cetrafs_sysfs_open(path, O_RDONLY);
    if (IS_ERR(f))
        return PTR_ERR(f);

    n = kernel_read(f, buf, sizeof(buf) - 1, &pos);
    filp_close(f, NULL);
    if (n <= 0)
        return -EIO;

    buf[n] = '\0';
    if (sscanf(buf, "%u:%u", &maj, &min) != 2)
        return -EINVAL;

    *out = MKDEV(maj, min);
    return 0;
}

static int cetrafs_dm_collect(const char *disk_name, dev_t *out, unsigned int max, unsigned int *n, int depth);

/* Does /sys/block/<name>/slaves/ hold anything? If so this device is
 * itself stacked (dm on dm, e.g. a partition or a mirror over the
 * multipath map) and is worth descending into. Only a directory that is
 * not there is "no": any other failure to open it descends, and the
 * walk below says whether it can tell (audit N-284). */
static bool cetrafs_dm_has_slaves(const char *disk_name)
{
    /* On the heap like cetrafs_dm_collect()'s, and for the same reason:
     * the struct is half a kilobyte, and this is called from inside that
     * recursion, one level per stacked device (audit,
     * section 3). Without memory, descend anyway: walking a device with
     * no slaves finds nothing, while "no" could lose the path to CAW. */
    struct cetrafs_slave_dir *d = kzalloc(sizeof(*d), GFP_KERNEL);
    char path[96];
    struct file *f;
    bool any;

    if (!d)
        return true;
    d->ctx.actor = cetrafs_slave_actor;
    if (snprintf(path, sizeof(path), "/sys/block/%s/slaves", disk_name) >= (int) sizeof(path)) {
        kfree(d);
        return false;
    }
    f = cetrafs_sysfs_open(path, O_RDONLY | O_DIRECTORY);
    if (IS_ERR(f)) {
        kfree(d);
        return f != ERR_PTR(-ENOENT);
    }
    iterate_dir(f, &d->ctx);
    filp_close(f, NULL);
    any = d->n > 0;
    kfree(d);
    return any;
}

/*
 * Collect the dev_t of every device under 'disk_name', depth-first.
 * Stacked nodes contribute both themselves and their own slaves: caw.c
 * filters by "has a scsi_device parent" and by its identity guard, so
 * handing it a superset is safe and keeps this side dumb.
 */
static int cetrafs_dm_collect(const char *disk_name, dev_t *out, unsigned int max, unsigned int *n, int depth)
{
    /*
     * On the heap, because this function RECURSES.
     *
     * struct cetrafs_slave_dir carries names[16][32] -- half a kilobyte
     * -- and CETRAFS_DM_MAX_DEPTH lets four of these frames nest, so a
     * stacked device cost ~2.5 KiB of kernel stack to walk. A KASAN
     * build makes the same frame 1056 bytes and refuses to compile it
     * (-Werror=frame-larger-than=1024), which is how this surfaced; the
     * recursion made it worth fixing rather than silencing.
     *
     * Path resolution is not a hot path (the result is cached per
     * device, see cetrafs_dmpath_sdev), so one allocation per level is
     * free in any sense that matters.
     */
    struct cetrafs_slave_dir *d;
    char path[96];
    struct file *f;
    unsigned int i;
    int ret;

    if (depth > CETRAFS_DM_MAX_DEPTH || *n >= max)
        return 0;

    if (snprintf(path, sizeof(path), "/sys/block/%s/slaves", disk_name) >= (int) sizeof(path))
        return -ENAMETOOLONG;

    d = kzalloc(sizeof(*d), GFP_KERNEL);
    if (!d)
        return -ENOMEM;
    d->ctx.actor = cetrafs_slave_actor;

    f = cetrafs_sysfs_open(path, O_RDONLY | O_DIRECTORY);
    if (IS_ERR(f)) {
        ret = PTR_ERR(f);
        /*
         * Only a directory that is NOT THERE can mean "nothing under
         * it". Any other failure (-ENOMEM from the credentials or the
         * file, at any depth) learned nothing, and reading it as "not
         * stacked" put a multipath LUN on the no-CAW fallback over one
         * transient error (audit N-284).
         */
        if (ret != -ENOENT)
            goto cannot_tell;
        if (depth > 0) {
            ret = 0; /* a slave of ours without a slaves directory: nothing under it */
            goto out_free;
        }
        /*
         * The device asked about. "No slaves directory" is an answer only
         * if the device itself is visible: a kernel built without holder
         * links has none, and a loop device there has nothing under it.
         * When /sys/block/<disk> cannot be reached either, nothing was
         * learned at all, and reading that as "not stacked" is what put
         * every multipath LUN on the no-CAW fallback under Linux 7.3
         * (cetrafs_init_root()). Say so and let the mount be refused.
         */
        if (snprintf(path, sizeof(path), "/sys/block/%s", disk_name) < (int) sizeof(path)) {
            struct file *df = cetrafs_sysfs_open(path, O_RDONLY | O_DIRECTORY);

            if (!IS_ERR(df)) {
                filp_close(df, NULL);
                ret = 0; /* visible, and nothing stacked under it */
                goto out_free;
            }
        }
cannot_tell:
        pr_err("dm path: /sys/block/%s cannot be read (%d) -- cannot tell whether a SCSI path with atomic CAW "
               "is underneath; refusing rather than assuming there is none\n",
               disk_name, ret);
        ret = -EIO;
        goto out_free;
    }

    ret = iterate_dir(f, &d->ctx);
    filp_close(f, NULL);
    if (ret)
        goto out_free;
    if (d->truncated)
        pr_warn("dm path: %s has more than %u slaves; considering the first %u\n", disk_name,
                (unsigned int) ARRAY_SIZE(d->names), d->n);

    for (i = 0; i < d->n && *n < max; i++) {
        dev_t dev;
        int dr;

        if (snprintf(path, sizeof(path), "/sys/block/%s/slaves/%s/dev", disk_name, d->names[i]) >= (int) sizeof(path))
            continue;
        dr = cetrafs_sysfs_devt(path, &dev);
        if (dr == 0) {
            out[(*n)++] = dev;
        } else if (dr != -ENOENT) {
            /* Listed and not readable: it may be the one path with
             * CAW. Gone since the listing (-ENOENT) is an answer. */
            pr_err("dm path: %s cannot be read (%d) -- cannot tell whether it is the SCSI path with atomic "
                   "CAW; refusing rather than assuming it is not\n",
                   path, dr);
            ret = -EIO;
            goto out_free;
        }

        /* A level below that could not be read is this walk's answer
         * too: dropped, a 1:1 stack over multipath whose lower level
         * failed once read as having no SCSI path (N-284). */
        if (cetrafs_dm_has_slaves(d->names[i])) {
            ret = cetrafs_dm_collect(d->names[i], out, max, n, depth + 1);
            if (ret)
                goto out_free;
        }
    }
    ret = 0;

out_free:
    kfree(d);
    return ret;
}

/*
 * Fill 'out' with the dev_t of the devices underneath 'bdev', and return
 * how many were found (0 if it is not a stacked device at all).
 */
int cetrafs_dm_underlying(struct block_device *bdev, dev_t *out, unsigned int max, unsigned int *out_n)
{
    *out_n = 0;

    if (!bdev || !bdev->bd_disk || !out || !max)
        return -EINVAL;

    return cetrafs_dm_collect(bdev->bd_disk->disk_name, out, max, out_n, 0);
}

/* ---- resolving a usable SCSI path ------------------------------------
 *
 * Everything below answers one question for caw.c: "give me a
 * scsi_device I may send this volume's COMPARE AND WRITE to". It is
 * deliberately self-contained -- caw.c's only change is to call
 * cetrafs_dmpath_sdev() when a bdev has no SCSI parent of its own.
 */

#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/unaligned.h>

#include <scsi/scsi_common.h>
#include <scsi/scsi_device.h>
#include <scsi/scsi_proto.h>

/* One resolved path per mounted stacked device, as many as are mounted.
 * There used to be four slots for the whole module: a fifth volume
 * re-resolved its path on every CAW -- the heartbeat's included, a log
 * line each time -- and each of those resolutions opened the path from
 * whatever task asked (GitHub issue 16). A slot is allocated the first
 * time a device needs one, reused once its unmount clears it, and freed
 * only at module unload: callers hold a slot's address across the
 * mutex (the resolving wait, the claim check), so a slot is never freed
 * while a volume is mounted. */
struct cetrafs_dmpath_entry {
    dev_t dm_dev;              /* nonzero: this slot belongs to that stacked device */
    dev_t path_dev;
    dev_t avoid;               /* a path that just failed a command; skipped when re-resolving */
    struct file *file;         /* the path, held open NON-exclusively */
    struct scsi_device *sdev;  /* reference held; NULL = needs (re)resolution */
    bool resolving;            /* a resolution is in flight; the slot is claimed but empty */
    u64 claim;                 /* while resolving: which resolution claimed the slot */
    u8 rank;                   /* the path's ALUA rank when resolved (cetrafs_dmpath_rank()) */
    unsigned long resolved_at; /* jiffies of that resolution, or of the last upgrade look */
    unsigned int upgrade_backoff; /* seconds to the next upgrade look after one that failed; 0 = dmpath_upgrade_secs */
    char name[DISK_NAME_LEN];
};

struct cetrafs_dmpath_slot {
    struct list_head link; /* in cetrafs_dmpath_cache, under cetrafs_dmpath_mutex */
    struct cetrafs_dmpath_entry e;
};

static LIST_HEAD(cetrafs_dmpath_cache);
/* Under cetrafs_dmpath_mutex: numbers each claim, so a resolver can tell
 * its own claim from a later one of the same device (cetrafs_dmpath_sdev()). */
static u64 cetrafs_dmpath_claims;
/*
 * Protects the cache ARRAY -- never a resolution.
 *
 * Resolving a path opens a block device and issues a READ, which on a
 * flapping or transitioning path blocks for as long as the SCSI layer
 * is willing to wait. Held across that, this one mutex serialises every
 * CAW on every volume this node has mounted, the HEARTBEAT's lease
 * renewal included -- so one bad cable on one LUN stops a node renewing
 * and a peer fences it. The device whose path is being resolved has to
 * wait (it has no path); nothing else does.
 *
 * So the resolve runs unlocked, with the slot marked 'resolving' so a
 * second caller for the same device waits for that one result instead
 * of starting its own walk.
 */
static DEFINE_MUTEX(cetrafs_dmpath_mutex);
static DECLARE_WAIT_QUEUE_HEAD(cetrafs_dmpath_wq);

/* A resolve is one open plus one READ, both bounded by the SCSI layer's
 * own timeouts. If it somehow outlasts this, a waiter stops waiting and
 * resolves for itself rather than hanging: duplicated work, never a
 * stuck heartbeat. */
#define CETRAFS_DMPATH_RESOLVE_WAIT (15 * HZ)

/* One SCSI READ(16), used only by the identity guard below. */
/* Same generous ceiling caw.c uses: one small synchronous command. */
#define CETRAFS_DMPATH_TIMEOUT_JIFFIES (10 * HZ)

/* TEST ONLY: the next identity READ reports a UNIT ATTENTION without
 * executing, as a path just reset or re-zoned does
 * (tests/device/caw_dm_path.sh). */
static bool cetrafs_dmpath_ua_once;
cetrafs_test_param(dmpath_ua_once, cetrafs_dmpath_ua_once, bool, 0644);
MODULE_PARM_DESC(dmpath_ua_once, "TEST ONLY: the next dm path identity READ reports a UNIT ATTENTION");

/* How many UNIT ATTENTIONs one identity READ absorbs: the same budget the
 * CAW itself gives them (caw.c). */
#define CETRAFS_DMPATH_UA_RETRIES 5

static int cetrafs_dmpath_read(struct scsi_device *sdev, u64 lba, unsigned int nblocks, void *buf, unsigned int lbs)
{
    unsigned char cdb[16] = {0};
    struct scsi_sense_hdr sshdr;
    struct scsi_exec_args args;
    int attempt, ret = -EIO;
    u8 *sense;

    sense = kzalloc(SCSI_SENSE_BUFFERSIZE, GFP_KERNEL);
    if (!sense)
        return -ENOMEM;

    cdb[0] = 0x88; /* READ(16) */
    put_unaligned_be64(lba, &cdb[2]);
    put_unaligned_be32(nblocks, &cdb[10]);

    /*
     * A UNIT ATTENTION reports a state change on the path (a reset, a
     * LUN inventory change), not a refusal of this READ: retry it, as
     * the CAW does. Taken as -EIO it rejected the path, and on a
     * single-path map the CAS that wanted it then failed -EOPNOTSUPP
     * (audit L13). A READ has no side effect, so retrying
     * it decides nothing twice.
     */
    for (attempt = 0; attempt <= CETRAFS_DMPATH_UA_RETRIES; attempt++) {
        memset(&args, 0, sizeof(args));
        memset(&sshdr, 0, sizeof(sshdr));
        args.sense = sense;
        args.sense_len = SCSI_SENSE_BUFFERSIZE;
        args.sshdr = &sshdr;

        if (READ_ONCE(cetrafs_dmpath_ua_once) && cetrafs_test_take(cetrafs_dmpath_ua_once)) {
            sshdr.response_code = 0x70; /* TEST ONLY: see the parameter */
            sshdr.sense_key = UNIT_ATTENTION;
            ret = SAM_STAT_CHECK_CONDITION;
            pr_warn("dm path: TEST dmpath_ua_once -- identity READ reports a unit attention\n");
        } else {
            ret = scsi_execute_cmd(sdev, cdb, REQ_OP_DRV_IN, buf, (size_t) nblocks * lbs,
                                   CETRAFS_DMPATH_TIMEOUT_JIFFIES, 0, &args);
        }
        if (!ret)
            break;
        if (!scsi_sense_valid(&sshdr) || sshdr.sense_key != UNIT_ATTENTION)
            break;
        pr_info_ratelimited("dm path: identity READ retrying after unit attention asc=0x%02x ascq=0x%02x\n",
                            sshdr.asc, sshdr.ascq);
    }
    kfree(sense);
    return ret ? -EIO : 0;
}

/*
 * THE SAFETY GUARD. A path is only usable if its LBA space is IDENTICAL
 * to the stacked device's -- same LUN, same offset. A multipath map is
 * exactly that, but a partition or a linear map with an offset is not,
 * and sending COMPARE AND WRITE down one of those would read-and-write
 * the wrong blocks: silent, unbounded corruption, and nothing downstream
 * would ever detect it (the CAW would succeed, on somebody else's data).
 *
 * Proof, in two parts. The sizes must match, and -- because a size match
 * alone would also hold for a different LUN of the same model -- the
 * first filesystem block read through the PATH (by passthrough, so it is
 * the device's own bytes, not a cache) must be byte-identical to the one
 * read through the stacked device, AND must carry the cetrafs magic. The
 * magic requirement is what stops an all-zero block comparing equal to
 * an all-zero block on an unrelated device; the superblock is the right
 * subject precisely because it is stable and non-trivial (magic, UUID,
 * geometry), unlike an arbitrary block.
 *
 * Reading the superblock also proves the path answers passthrough
 * commands at all, which is the other thing we need to know before
 * trusting it with the cluster's mutual exclusion.
 */
/* TEST ONLY: the next N passthrough READs of a path's block 0 fail, as
 * a path that is down or mid-failover would (audit C1). */
static unsigned int cetrafs_dmpath_read_fail;
cetrafs_test_param(dmpath_read_fail, cetrafs_dmpath_read_fail, uint, 0644);
MODULE_PARM_DESC(dmpath_read_fail, "TEST ONLY: fail the next N passthrough READs of a dm path's block 0");

/* TEST ONLY: a path is identified by block 0 alone, never its copy, as
 * before B-15 (tests/kernel/dmpath_block0_wiped.sh's control). */
static bool cetrafs_dmpath_no_sb_copy;
cetrafs_test_param(dmpath_no_sb_copy, cetrafs_dmpath_no_sb_copy, bool, 0644);
MODULE_PARM_DESC(dmpath_no_sb_copy, "TEST ONLY: identify a dm path by block 0 alone, never its copy");

/*
 * One block of the STACKED device, read from the device itself. Not the
 * buffer cache: a cached copy is what a peer's write leaves behind (the
 * needs-fsck mark, a grow), and this read decides a path's fate.
 * bdev_rw_virt() goes straight to the device and does not touch the
 * cache at all, which is the only freshness this one-off read needs.
 */
static int cetrafs_dmpath_dev_read(struct block_device *bdev, u64 byte_off, void *buf)
{
    return bdev_rw_virt(bdev, byte_off >> SECTOR_SHIFT, buf, CETRAFS_BLOCK_SIZE, REQ_OP_READ) ? -EIO : 0;
}

/* TEST ONLY: the last block's first N reads through the map come back
 * different each time, as a block being written does; and the old
 * compare -- three immediate tries, any mismatch not 1:1 -- the control
 * (tests/kernel/dmpath_last_block_hot.sh). */
static unsigned int cetrafs_dmpath_last_hot;
cetrafs_test_param(dmpath_last_hot, cetrafs_dmpath_last_hot, uint, 0644);
MODULE_PARM_DESC(dmpath_last_hot, "TEST ONLY: the identity check's last block reads changed for N attempts");
static bool cetrafs_dmpath_last_quick;
cetrafs_test_param(dmpath_last_quick, cetrafs_dmpath_last_quick, bool, 0644);
MODULE_PARM_DESC(dmpath_last_quick, "TEST ONLY: the identity check gives the last block three immediate tries");

/*
 * 0: the path is a 1:1 map of the device, as far as it can be proven
 * here. -EXDEV: it is provably not (no superblock, another volume, a
 * differing last block) -- a different device, not a failing path.
 * -EIO: it could not be read, so nothing is known. -EAGAIN: the last
 * block kept changing under the compare -- written, not proven either
 * way (N-35).
 *
 * Block 0 is compared on the identity fields the superblock carries for
 * the whole life of the volume -- magic and UUID -- and NOT byte for
 * byte: the mark a peer sets when it finds the volume needs fsck, and a
 * grow, rewrite block 0 while the path keeps the same LUN (audit C6). A
 * byte compare then refused every path in the window between that write
 * and the next look, and the failover that wanted a path had none.
 *
 * Block 0 alone proves the first block only: a multi-segment linear map
 * can start on the same LUN and end on another. So the LAST block of the
 * device is compared too (audit L4), the same way. A peer writing that
 * block between the two reads would look like a different device, so the
 * compare is retried before it is believed.
 */
static int cetrafs_dmpath_identical(struct block_device *dm_bdev, struct scsi_device *sdev, const char *pname)
{
    unsigned int lbs = bdev_logical_block_size(dm_bdev);
    unsigned int nblocks;
    u64 nr_blocks, last_off, id_off = 0;
    const cetrafs_superblock_t *psb, *dsb;
    void *pbuf = NULL, *dbuf = NULL;
    int ret = -EXDEV, attempt;

    if (!lbs || lbs > CETRAFS_BLOCK_SIZE || CETRAFS_BLOCK_SIZE % lbs)
        return -EXDEV;
    nblocks = CETRAFS_BLOCK_SIZE / lbs;
    nr_blocks = bdev_nr_bytes(dm_bdev) / CETRAFS_BLOCK_SIZE;
    if (nr_blocks < 2)
        return -EXDEV;

    pbuf = kzalloc(CETRAFS_BLOCK_SIZE, GFP_KERNEL);
    dbuf = kzalloc(CETRAFS_BLOCK_SIZE, GFP_KERNEL);
    if (!pbuf || !dbuf) {
        ret = -EIO;
        goto out;
    }

    if (cetrafs_dmpath_read_fail) {
        cetrafs_dmpath_read_fail--;
        pr_warn("dm path: %s does not answer a passthrough READ -- not usable for CAW (test)\n", pname);
        ret = -EIO;
        goto out;
    }
    if (cetrafs_dmpath_read(sdev, 0, nblocks, pbuf, lbs)) {
        pr_warn("dm path: %s does not answer a passthrough READ -- not usable for CAW\n", pname);
        ret = -EIO;
        goto out;
    }
    psb = pbuf;
    if (cetrafs_le32(psb->magic) != CETRAFS_MAGIC) {
        /*
         * Block 0 no longer names the volume -- an admin's "wipe", a
         * stray partition table. Every running node then refused every
         * path at its next path event, a routine failover included, and
         * stopped (audit B-15). The copy of block 0 (A-7)
         * names it still, at a place no grow moves, and is compared the
         * same way.
         */
        if (READ_ONCE(cetrafs_dmpath_no_sb_copy) || nr_blocks <= CETRAFS_SB_REPLICA_NR) {
            pr_warn("dm path: %s has no cetrafs superblock at LBA 0 -- refusing to send CAW to it\n", pname);
            goto out;
        }
        id_off = CETRAFS_SB_REPLICA_NR * CETRAFS_BLOCK_SIZE;
        if (cetrafs_dmpath_read(sdev, id_off / lbs, nblocks, pbuf, lbs)) {
            pr_warn("dm path: %s does not answer a passthrough READ -- not usable for CAW\n", pname);
            ret = -EIO;
            goto out;
        }
        if (cetrafs_le32(psb->magic) != CETRAFS_MAGIC) {
            pr_warn("dm path: %s has no cetrafs superblock at LBA 0 nor its copy at block %llu -- refusing to "
                    "send CAW to it\n",
                    pname, (unsigned long long) CETRAFS_SB_REPLICA_NR);
            goto out;
        }
        pr_warn_ratelimited("dm path: %s: block 0 holds no cetrafs superblock (wiped?) -- the path is identified "
                            "by its copy at block %llu; fsck.cetra -r restores block 0 from it\n",
                            pname, (unsigned long long) CETRAFS_SB_REPLICA_NR);
    }
    if (cetrafs_dmpath_dev_read(dm_bdev, id_off, dbuf)) {
        ret = -EIO;
        goto out;
    }
    dsb = dbuf;
    if (cetrafs_le32(dsb->magic) != CETRAFS_MAGIC || memcmp(dsb->uuid, psb->uuid, sizeof(dsb->uuid))) {
        pr_warn("dm path: %s block %llu is not the mapped device's volume (magic or UUID) -- the mapping is not "
                "1:1 (a partition or an offset?), refusing to send CAW to it\n",
                pname, (unsigned long long) (id_off / CETRAFS_BLOCK_SIZE));
        goto out;
    }

    /* The last block: the same LBA on both sides, read fresh from each.
     *
     * It is a DATA block, and a peer may be writing it: three immediate
     * re-reads gave up inside one write in flight, and a hot last block
     * refused every path -- no CAW, a failed resolution (audit
     * N-35). Re-read with the tear backoff, and only a
     * mismatch that is STABLE on both sides is an answer: a
     * multi-segment map reads two fixed, different blocks; a block
     * that moved under the reads proves nothing (-EAGAIN: tried again,
     * as a path that could not be read is). */
    last_off = (nr_blocks - 1) * CETRAFS_BLOCK_SIZE;
    {
        const bool quick = READ_ONCE(cetrafs_dmpath_last_quick);
        const int tries = quick ? 3 : CETRAFS_BLK_TAIL_READ_RETRIES;
        u32 pcrc0 = 0, dcrc0 = 0;
        bool moved = false;

    for (attempt = 0; attempt < tries; attempt++) {
        bool same;
        u32 pcrc, dcrc;

        if (cetrafs_dmpath_read(sdev, last_off / lbs, nblocks, pbuf, lbs)) {
            pr_warn("dm path: %s does not answer a passthrough READ of its last block -- not usable for CAW\n",
                    pname);
            ret = -EIO;
            goto out;
        }
        if (cetrafs_dmpath_dev_read(dm_bdev, last_off, dbuf)) {
            ret = -EIO;
            goto out;
        }
        if (attempt < (int) READ_ONCE(cetrafs_dmpath_last_hot))
            ((u8 *) dbuf)[0] ^= (u8) (attempt + 1); /* test-only: a write in flight, a new image each read */
        same = memcmp(pbuf, dbuf, CETRAFS_BLOCK_SIZE) == 0;
        if (same) {
            ret = 0;
            goto out;
        }
        pcrc = ~crc32c(~0U, pbuf, CETRAFS_BLOCK_SIZE);
        dcrc = ~crc32c(~0U, dbuf, CETRAFS_BLOCK_SIZE);
        if (attempt && (pcrc != pcrc0 || dcrc != dcrc0))
            moved = true;
        pcrc0 = pcrc;
        dcrc0 = dcrc;
        if (!quick && attempt + 1 < tries)
            cetrafs_tear_backoff(attempt);
    }
    if (moved && !quick) {
        pr_warn_ratelimited("dm path: %s last block kept changing while it was compared -- a write in flight; not "
                            "proven either way, tried again later\n",
                            pname);
        ret = -EAGAIN;
        goto out;
    }
    }
    pr_warn("dm path: %s last block differs from the mapped device's -- the mapping is not 1:1 (a multi-segment "
            "map?), refusing to send CAW to it\n",
            pname);
out:
    kfree(pbuf);
    kfree(dbuf);
    return ret;
}

/* Release the held references, keeping the slot (and its 'avoid'
 * memory) associated with its stacked device. */
static void cetrafs_dmpath_drop_refs(struct cetrafs_dmpath_entry *e)
{
    if (e->sdev)
        scsi_device_put(e->sdev);
    if (e->file)
        fput(e->file);
    e->sdev = NULL;
    e->file = NULL;
    e->path_dev = 0;
    e->name[0] = '\0';
}

/*
 * Which path a CAW goes down, by what the array says of it (ALUA, as
 * scsi_dh_alua records it in access_state; a path with no handler reads
 * OPTIMAL): 0 active/optimised, 1 active/non-optimised, 2 in transition
 * or unknown, 3 standby, unavailable or offline; 4 blocked, whatever its
 * ALUA state (below). The first slave that
 * passed the identity check was taken whatever its state, so on an
 * active/non-optimised array every CAW was proxied between controllers,
 * and on strict active/passive one went to the standby port and was
 * refused there, each swap, until the rotation found the active one
 * (audit M-23).
 *
 * TEST ONLY: dmpath_ignore_alua=1 ranks every path alike, as before.
 */
static bool cetrafs_dmpath_ignore_alua;
cetrafs_test_param(dmpath_ignore_alua, cetrafs_dmpath_ignore_alua, bool, 0644);

/* How often a CAW path that is not optimised looks for one that is. */
static unsigned int cetrafs_dmpath_upgrade_secs = 30;
cetrafs_test_param(dmpath_upgrade_secs, cetrafs_dmpath_upgrade_secs, uint, 0644);
MODULE_PARM_DESC(dmpath_upgrade_secs, "seconds between a non-optimised CAW path's looks for an optimised one (0 = never)");

/*
 * A path the SCSI layer has BLOCKED -- an iSCSI session in recovery, an
 * FC rport gone until fast_io_fail_tmo -- still reads "online", and a
 * command sent to it is not timed: its request sits in a quiesced queue,
 * and CETRAFS_CAW_TIMEOUT_JIFFIES only starts at dispatch. A CAW on it
 * waits for the transport to give up, which can outlast the lease while
 * another path sits right there; the heartbeat's renewal is a CAW too
 * (audit BM-49). So a blocked path ranks below every other
 * and is taken only when nothing else is left -- waiting then is the
 * fail-safe direction (a self-fence, not a ghost write), and the same
 * wait the mapped device's own I/O is in.
 *
 * TEST ONLY: dmpath_ignore_blocked=1 ranks it as before.
 */
static bool cetrafs_dmpath_ignore_blocked;
cetrafs_test_param(dmpath_ignore_blocked, cetrafs_dmpath_ignore_blocked, bool, 0644);
MODULE_PARM_DESC(dmpath_ignore_blocked, "TEST ONLY: a blocked SCSI path ranks by its ALUA state alone");

#define CETRAFS_DMPATH_RANK_BLOCKED 4

/*
 * TEST ONLY: block a SCSI disk's device as a transport in recovery does,
 * for real -- state SDEV_BLOCK, its queue quiesced -- so a command sent
 * to it waits untimed. "sdX" blocks it, "-sdX" unblocks it
 * (tests/kernel/dmpath_blocked_path.sh). No sysfs knob does this: the
 * device's "state" file takes only running and offline.
 */
static int cetrafs_dmpath_test_block_do(const char *val, const struct kernel_param *kp)
{
    char path[48], name[32];
    bool unblock = val[0] == '-';
    struct scsi_device *sdev;
    struct file *file;
    int ret;

    if (sscanf(val + unblock, "%31s", name) != 1 || strchr(name, '/'))
        return -EINVAL;
    snprintf(path, sizeof(path), "/dev/%s", name);
    file = bdev_file_open_by_path(path, BLK_OPEN_READ, NULL, NULL);
    if (IS_ERR(file))
        return PTR_ERR(file);
    sdev = cetrafs_caw_get_sdev(file_bdev(file));
    if (!sdev) {
        fput(file);
        return -ENXIO;
    }
    mutex_lock(&sdev->state_mutex);
    ret = unblock ? scsi_internal_device_unblock_nowait(sdev, SDEV_RUNNING)
                  : scsi_internal_device_block_nowait(sdev);
    mutex_unlock(&sdev->state_mutex);
    pr_warn("dm path: TEST %s %s: %d\n", unblock ? "unblocked" : "blocked", name, ret);
    scsi_device_put(sdev);
    fput(file);
    return ret;
}
static int cetrafs_dmpath_test_block_set(const char *val, const struct kernel_param *kp)
{
    return cetrafs_test_param_set(val, kp, cetrafs_dmpath_test_block_do);
}
static const struct kernel_param_ops cetrafs_dmpath_test_block_ops = {.set = cetrafs_dmpath_test_block_set};
module_param_cb(dmpath_test_block, &cetrafs_dmpath_test_block_ops, NULL, CETRAFS_TEST_PARAM_PERM(0200));
MODULE_PARM_DESC(dmpath_test_block, "TEST ONLY: \"sdX\" blocks that SCSI device, \"-sdX\" unblocks it");

static bool cetrafs_dmpath_blocked(const struct scsi_device *sdev)
{
    enum scsi_device_state st = READ_ONCE(sdev->sdev_state);

    return !READ_ONCE(cetrafs_dmpath_ignore_blocked) && (st == SDEV_BLOCK || st == SDEV_CREATED_BLOCK);
}

static u8 cetrafs_dmpath_rank(const struct scsi_device *sdev)
{
    if (cetrafs_dmpath_blocked(sdev))
        return CETRAFS_DMPATH_RANK_BLOCKED;
    if (READ_ONCE(cetrafs_dmpath_ignore_alua))
        return 0;
    switch (READ_ONCE(sdev->access_state) & SCSI_ACCESS_STATE_MASK) {
    case SCSI_ACCESS_STATE_OPTIMAL:
        return 0;
    case SCSI_ACCESS_STATE_ACTIVE:
    case SCSI_ACCESS_STATE_LBA:
        return 1;
    case SCSI_ACCESS_STATE_STANDBY:
    case SCSI_ACCESS_STATE_UNAVAILABLE:
    case SCSI_ACCESS_STATE_OFFLINE:
        return 3;
    default:
        return 2;
    }
}

static const char *const cetrafs_dmpath_rank_name[] = {"active/optimised", "active/non-optimised", "transitioning",
                                                       "standby", "blocked"};

/* Is any path under 'bdev' of a better ALUA rank than 'than'? A field
 * read per path, no I/O: the resolution that follows does the checks. */
static bool cetrafs_dmpath_better_exists(struct block_device *bdev, u8 than)
{
    dev_t devs[CETRAFS_DM_MAX_SLAVES];
    unsigned int n = 0, i;
    bool better = false;

    if (cetrafs_dm_underlying(bdev, devs, ARRAY_SIZE(devs), &n))
        return false;
    for (i = 0; i < n && !better; i++) {
        struct file *file = bdev_file_open_by_dev(devs[i], BLK_OPEN_READ, NULL, NULL);
        struct scsi_device *sdev;

        if (IS_ERR(file))
            continue;
        sdev = cetrafs_caw_get_sdev(file_bdev(file));
        if (sdev) {
            better = scsi_device_online(sdev) && cetrafs_dmpath_rank(sdev) < than;
            scsi_device_put(sdev);
        }
        fput(file);
    }
    return better;
}

/* Try one candidate: open it non-exclusively (dm holds its paths
 * EXCLUSIVELY, so an exclusive open here returns -EBUSY), require a SCSI
 * parent of ALUA rank 'rank', then put it through the identity guard.
 * -ENOLINK: a path of another rank, nothing read from it. */
static int cetrafs_dmpath_try(struct block_device *dm_bdev, dev_t path_dev, struct cetrafs_dmpath_entry *e,
                              u8 rank)
{
    struct block_device *pbdev;
    struct scsi_device *sdev;
    struct file *file;

    file = bdev_file_open_by_dev(path_dev, BLK_OPEN_READ, NULL, NULL);
    if (IS_ERR(file)) {
        pr_warn_ratelimited("dm path: %s: its path %u:%u cannot be opened (%ld) -- not usable for CAW now\n",
                            dm_bdev->bd_disk->disk_name, MAJOR(path_dev), MINOR(path_dev), PTR_ERR(file));
        return PTR_ERR(file);
    }

    /*
     * A path SMALLER than the map cannot be a 1:1 map of it. A LARGER one
     * can, and is what a host has between rescanning its SCSI paths after
     * the LUN grew and resizing the multipath map over them: refusing it
     * then cost a mounted node its COMPARE AND WRITE on the next path
     * failover. An offset map (a partition, a linear map not starting at
     * 0) is still refused: its block 0 is not the path's, which
     * cetrafs_dmpath_identical() checks below.
     */
    pbdev = file_bdev(file);
    if (!pbdev || bdev_nr_sectors(pbdev) < bdev_nr_sectors(dm_bdev)) {
        fput(file);
        return -ENXIO; /* smaller than the map: not a 1:1 map of this device */
    }

    sdev = cetrafs_caw_get_sdev(pbdev);
    if (!sdev) {
        fput(file);
        return -ENXIO; /* not a SCSI device (another dm layer, loop, ...) */
    }
    if (cetrafs_dmpath_rank(sdev) != rank) {
        scsi_device_put(sdev);
        fput(file);
        return -ENOLINK;
    }

    {
        int ret = cetrafs_dmpath_identical(dm_bdev, sdev, pbdev->bd_disk->disk_name);

        if (ret) {
            scsi_device_put(sdev);
            fput(file);
            return ret;
        }
    }

    e->dm_dev = dm_bdev->bd_dev;
    e->path_dev = path_dev;
    e->file = file;
    e->sdev = sdev;
    strscpy(e->name, pbdev->bd_disk->disk_name, sizeof(e->name));
    return 0;
}

/*
 * TEST ONLY: make a path resolution take this long.
 *
 * A resolution opens a block device and issues a READ; on a flapping or
 * transitioning path those block for as long as the SCSI layer waits,
 * which is the whole reason this must not run under the cache mutex. A
 * healthy rig resolves in microseconds, so a test needs the stall
 * manufactured. See tests/device/dmpath_no_global_stall.sh.
 */
static unsigned int cetrafs_dmpath_resolve_delay_ms;
cetrafs_test_param(dmpath_resolve_delay_ms, cetrafs_dmpath_resolve_delay_ms, uint, 0644);
MODULE_PARM_DESC(dmpath_resolve_delay_ms, "TEST ONLY: milliseconds a path resolution takes");

/*
 * Pick a usable path, preferring one that is not 'avoid' -- the path
 * that just failed a command. The second pass DOES reconsider it: on a
 * single-path map it is the only candidate, and a path that failed once
 * may well be healthy again. Retrying a still-broken path simply fails
 * the command again, which is no worse than having no path at all.
 */
static int __cetrafs_dmpath_resolve(struct block_device *bdev, dev_t avoid, struct cetrafs_dmpath_entry *e)
{
    dev_t devs[CETRAFS_DM_MAX_SLAVES];
    unsigned int n = 0, i, pass;
    u8 rank;
    int ret;

    if (cetrafs_dmpath_resolve_delay_ms)
        msleep(cetrafs_dmpath_resolve_delay_ms); /* test-only; see the parameter */

    ret = cetrafs_dm_underlying(bdev, devs, ARRAY_SIZE(devs), &n);
    if (ret || !n)
        return ret ? ret : -ENODEV;
    ret = 0;

    /* The path that just failed last, whatever its rank; among the
     * rest, the best ALUA rank first (cetrafs_dmpath_rank()). */
    for (pass = 0; pass < (avoid ? 2u : 1u); pass++)
    for (rank = 0; rank < ARRAY_SIZE(cetrafs_dmpath_rank_name); rank++)
    for (i = 0; i < n; i++) {
        int tr;

        if (pass == 0 && avoid && devs[i] == avoid)
            continue;
        if (pass == 1 && devs[i] != avoid)
            continue; /* pass 0 already tried these */
        tr = cetrafs_dmpath_try(bdev, devs[i], e, rank);
        if (tr == -ENOLINK)
            continue; /* another rank's turn */
        if (tr == 0) {
            e->rank = rank;
            e->resolved_at = jiffies;
            return 0;
        }
        /* Not a SCSI 1:1 path (-ENXIO: another layer, another size;
         * -EXDEV: another device's block 0) is an answer. Anything else
         * -- a path that could not be opened or read -- is not: it may
         * be this LUN, down for the moment. */
        if (tr != -ENXIO && tr != -EXDEV)
            ret = -EAGAIN;
    }
    if (ret == -EAGAIN)
        pr_warn_ratelimited("dm path: %s has %u path%s and none could be used for COMPARE AND WRITE just now "
                            "(see the lines above)\n",
                            bdev->bd_disk->disk_name, n, n == 1 ? "" : "s");
    return ret == -EAGAIN ? -EAGAIN : -ENODEV;
}

/*
 * Resolving a path opens block devices, and an open is checked against
 * the CALLING task: its device cgroup, its LSM context. The resolution
 * runs from whichever task first needs a compare-and-swap -- QEMU
 * opening a disk image, under libvirt a cgroup allowed only its own
 * devices -- and there the open of the SCSI path was refused, the
 * refusal read as "no path", and the image's open failed EIO (GitHub
 * issue 16). The sysfs half already ran from init's root under kernel
 * credentials (cetrafs_sysfs_open()); the device opens now run on a
 * workqueue of this module's, a kernel thread in the root cgroup, whose
 * answer cannot depend on who asked.
 *
 * Synchronous: the caller waits for the work (flush_work()), so the
 * on-stack request outlives it and nothing is left queued -- the drain
 * is the call itself. WQ_MEM_RECLAIM, so a CAS that writeback needs
 * under memory pressure still gets a worker. NOFS inside the work, as
 * before inside the caller (audit L23): reclaim from the resolution may
 * evict an inode of this very volume, and that CAS would come back here.
 */
static struct workqueue_struct *cetrafs_dmpath_wq_k;

struct cetrafs_dmpath_call {
    struct work_struct work;
    struct block_device *bdev;
    dev_t avoid;
    struct cetrafs_dmpath_entry *e; /* NULL: a better_exists() look, 'than' its rank */
    u8 than;
    int ret;
};

static bool cetrafs_dmpath_better_exists(struct block_device *bdev, u8 than);

static void cetrafs_dmpath_call_fn(struct work_struct *work)
{
    struct cetrafs_dmpath_call *c = container_of(work, struct cetrafs_dmpath_call, work);
    unsigned int nofs = memalloc_nofs_save();

    if (c->e)
        c->ret = __cetrafs_dmpath_resolve(c->bdev, c->avoid, c->e);
    else
        c->ret = cetrafs_dmpath_better_exists(c->bdev, c->than);
    memalloc_nofs_restore(nofs);
}

/* TEST ONLY: resolve in the calling task, as before issue 16 -- the
 * controls of tests/kernel/dmpath_many_volumes.sh (a device-restricted
 * caller is refused the path) and dmpath_resolve_own_walk.sh (the sysfs
 * lookup nested in the caller's walk). */
static bool cetrafs_dmpath_in_caller;
cetrafs_test_param(dmpath_in_caller, cetrafs_dmpath_in_caller, bool, 0644);
MODULE_PARM_DESC(dmpath_in_caller, "TEST ONLY: resolve a dm path in the calling task, not the dm path worker");

static int cetrafs_dmpath_in_kernel(struct cetrafs_dmpath_call *c)
{
    if (unlikely(READ_ONCE(cetrafs_dmpath_in_caller))) {
        cetrafs_dmpath_call_fn(&c->work);
        return c->ret;
    }
    INIT_WORK_ONSTACK(&c->work, cetrafs_dmpath_call_fn);
    queue_work(cetrafs_dmpath_wq_k, &c->work);
    flush_work(&c->work);
    destroy_work_on_stack(&c->work);
    return c->ret;
}

static int cetrafs_dmpath_resolve(struct block_device *bdev, dev_t avoid, struct cetrafs_dmpath_entry *e)
{
    struct cetrafs_dmpath_call c = {.bdev = bdev, .avoid = avoid, .e = e};

    return cetrafs_dmpath_in_kernel(&c);
}

static void cetrafs_dmpath_announce(struct block_device *bdev, const struct cetrafs_dmpath_entry *e)
{
    pr_info("dm path: %s -> sending COMPARE AND WRITE via %s, %s (data I/O stays on the mapped "
            "device, so multipath failover still covers it)\n",
            bdev->bd_disk->disk_name, e->name, cetrafs_dmpath_rank_name[e->rank]);
}

int cetrafs_dmpath_module_init(void)
{
    cetrafs_dmpath_wq_k = alloc_workqueue("cetrafs_dmpath", WQ_UNBOUND | WQ_MEM_RECLAIM, 0);
    return cetrafs_dmpath_wq_k ? 0 : -ENOMEM;
}

/* At module unload: no volume is mounted, so no slot is in use and no
 * resolution can be queued. */
void cetrafs_dmpath_module_exit(void)
{
    struct cetrafs_dmpath_slot *s, *n;

    mutex_lock(&cetrafs_dmpath_mutex);
    list_for_each_entry_safe(s, n, &cetrafs_dmpath_cache, link) {
        cetrafs_dmpath_drop_refs(&s->e);
        list_del(&s->link);
        kfree(s);
    }
    mutex_unlock(&cetrafs_dmpath_mutex);
    if (cetrafs_dmpath_wq_k)
        destroy_workqueue(cetrafs_dmpath_wq_k);
    cetrafs_dmpath_wq_k = NULL;
}

/*
 * Discovery's question, which cetrafs_dmpath_sdev() cannot answer with
 * a NULL: is there no SCSI path under 'bdev' (no CAW -- a single-mounter
 * volume), or is there one that could not be probed just now? The second
 * is not an answer at all, and reading it as the first put a multipath
 * LUN whose paths were all failing over at mount time on the node-local
 * no-CAW fallback, beside peers using real COMPARE AND WRITE (audit
 * C1). 0 with *out referenced, -ENODEV, or -EAGAIN.
 */
int cetrafs_dmpath_probe(struct block_device *bdev, struct scsi_device **out)
{
    struct cetrafs_dmpath_entry tmp = {0};
    unsigned int nofs;
    int ret;

    *out = cetrafs_dmpath_sdev(bdev, false);
    if (*out && !IS_ERR(*out))
        return 0;
    *out = NULL;
    if (!bdev || !bdev->bd_disk || bdev_is_partition(bdev))
        return -ENODEV;
    /* Resolve again, uncached, for the verdict: the cached call above
     * folds every failure into NULL. */
    nofs = memalloc_nofs_save();
    ret = cetrafs_dmpath_resolve(bdev, 0, &tmp);
    memalloc_nofs_restore(nofs);
    if (ret == 0) {
        /* A path answered this time: use it once, as an unslotted
         * resolution would. */
        cetrafs_dmpath_announce(bdev, &tmp);
        if (scsi_device_get(tmp.sdev) == 0)
            *out = tmp.sdev;
        cetrafs_dmpath_drop_refs(&tmp);
        return *out ? 0 : -EAGAIN;
    }
    return ret;
}

/* TEST ONLY: the next path lookup finds no path, as an outage of every
 * path would (tests/kernel/dmpath_no_path_eio.sh). */
static bool cetrafs_dmpath_no_path_once;
cetrafs_test_param(dmpath_no_path_once, cetrafs_dmpath_no_path_once, bool, 0644);
MODULE_PARM_DESC(dmpath_no_path_once, "TEST ONLY: the next dm path lookup finds no path");

/* better_exists() under NOFS: it opens block devices, which allocates
 * (audit L23: reclaim may need a compare-and-swap of this very volume). */
static bool cetrafs_dmpath_better_exists_nofs(struct block_device *bdev, u8 than)
{
    struct cetrafs_dmpath_call c = {.bdev = bdev, .than = than};

    return cetrafs_dmpath_in_kernel(&c) != 0; /* in the worker, under NOFS: see cetrafs_dmpath_in_kernel() */
}

/* TEST ONLY: drop the working path before resolving a better one, as
 * 04c7d49 did (tests/kernel/dmpath_upgrade_beside.sh's control). */
static bool cetrafs_dmpath_upgrade_drops_first;
cetrafs_test_param(dmpath_upgrade_drops_first, cetrafs_dmpath_upgrade_drops_first, bool, 0644);
MODULE_PARM_DESC(dmpath_upgrade_drops_first, "TEST ONLY: an ALUA upgrade drops the working path before resolving");

/* Look for a path better than 'now' beside 'slot''s working one; swap it
 * in on success, back the next look off on failure. */
static void cetrafs_dmpath_upgrade(struct block_device *bdev, struct cetrafs_dmpath_entry *slot, u8 now)
{
    struct cetrafs_dmpath_entry tmp = {0};
    unsigned int nofs;
    bool found = false;

    nofs = memalloc_nofs_save();
    if (cetrafs_dmpath_better_exists_nofs(bdev, now))
        found = cetrafs_dmpath_resolve(bdev, 0, &tmp) == 0;
    memalloc_nofs_restore(nofs);
    if (found && tmp.rank >= now) {
        cetrafs_dmpath_drop_refs(&tmp); /* the "better" one did not pass: same rank or worse */
        found = false;
    }

    mutex_lock(&cetrafs_dmpath_mutex);
    if (found && slot->dm_dev == bdev->bd_dev && slot->sdev && !slot->resolving) {
        pr_info("dm path: %s is %s and %s passed as %s -- moving CAW there\n", slot->name,
                cetrafs_dmpath_rank_name[min_t(u8, now, CETRAFS_DMPATH_RANK_BLOCKED)], tmp.name, cetrafs_dmpath_rank_name[tmp.rank]);
        cetrafs_dmpath_drop_refs(slot);
        *slot = tmp;
        cetrafs_dmpath_announce(bdev, slot);
        found = false; /* the slot holds the references now */
    } else if (slot->dm_dev == bdev->bd_dev) {
        unsigned int up = max(READ_ONCE(cetrafs_dmpath_upgrade_secs), 1u);

        slot->upgrade_backoff = min(max(up, slot->upgrade_backoff) * 2, 600u);
        slot->resolved_at = jiffies;
    }
    mutex_unlock(&cetrafs_dmpath_mutex);
    if (found)
        cetrafs_dmpath_drop_refs(&tmp); /* the slot moved on meanwhile */
}

/*
 * The scsi_device to send 'bdev's passthrough commands to, when 'bdev'
 * itself is not SCSI (a dm node). Returns a REFERENCED sdev the caller
 * must scsi_device_put(), or NULL.
 *
 * Cached: a sysfs walk plus an open and a READ per CAW would be absurd
 * on the cluster hot path. A cached path is revalidated with
 * scsi_device_online(), which is a field test and costs nothing -- so a
 * path that goes offline (cable, controller, fabric) is dropped and the
 * next call re-walks the slaves and picks another. A path that stays
 * "online" while failing every command -- an ALUA transition, a flaky
 * link -- is handled by cetrafs_dmpath_failed() below, which caw.c calls
 * on a transport error so the rotation is driven by the failure itself.
 */
struct scsi_device *cetrafs_dmpath_sdev(struct block_device *bdev, bool killable)
{
    struct cetrafs_dmpath_entry *slot = NULL, *free_slot = NULL, tmp = {0};
    struct cetrafs_dmpath_slot *s;
    struct scsi_device *sdev = NULL;
    dev_t avoid = 0;
    u64 my_claim = 0;
    bool resolved, waited = false, grew = false;

    /* A partition addresses from bd_start_sect; every path below
     * addresses from 0 (see cetrafs_caw_get_sdev()). */
    if (!bdev || !bdev->bd_disk || bdev_is_partition(bdev))
        return NULL;
    if (unlikely(READ_ONCE(cetrafs_dmpath_no_path_once)) && cetrafs_test_take(cetrafs_dmpath_no_path_once))
        return NULL;

retry:
    slot = NULL;
    free_slot = NULL;
    mutex_lock(&cetrafs_dmpath_mutex);

    list_for_each_entry(s, &cetrafs_dmpath_cache, link) {
        struct cetrafs_dmpath_entry *e = &s->e;

        if (!e->dm_dev) {
            if (!free_slot)
                free_slot = e;
            continue;
        }
        if (e->dm_dev == bdev->bd_dev) {
            slot = e;
            break;
        }
    }

    /* Someone is already resolving this device: wait for their answer
     * rather than walking the slaves a second time. Once -- if the
     * whole timeout passes with them still at it, resolve separately
     * instead of waiting again, so no caller can be parked here
     * indefinitely by one stuck path. */
    if (slot && slot->resolving) {
        struct cetrafs_dmpath_entry *busy = slot;

        mutex_unlock(&cetrafs_dmpath_mutex);
        if (!waited) {
            waited = true;
            /* Killable for a caller that can give up: a CAS that has
             * issued nothing, whose -EINTR its caller handles as any
             * command that did not happen. Not the probe at mount, and
             * not a give-back, which nothing may abandon. */
            if (killable) {
                if (wait_event_killable_timeout(cetrafs_dmpath_wq, !READ_ONCE(busy->resolving),
                                                CETRAFS_DMPATH_RESOLVE_WAIT) < 0)
                    return ERR_PTR(-EINTR);
            } else {
                wait_event_timeout(cetrafs_dmpath_wq, !READ_ONCE(busy->resolving), CETRAFS_DMPATH_RESOLVE_WAIT);
            }
            goto retry;
        }
        pr_warn_ratelimited("dm path: %s has had a path resolution in flight for %us -- resolving separately\n",
                            bdev->bd_disk->disk_name, CETRAFS_DMPATH_RESOLVE_WAIT / HZ);
        slot = NULL;    /* uncached, one-shot: never write into their slot */
        avoid = 0;
        goto resolve;
    }

    if (slot && slot->sdev) {
        /* Cheap liveness: a field test, no I/O. Catches the path the
         * SCSI layer has given up on; a path that fails commands while
         * still reading "online" is caught instead by
         * cetrafs_dmpath_failed(), driven by the error itself. */
        /* And a path the array has since moved to a worse ALUA state (a
         * controller failover made it standby) is re-resolved too: the
         * active one is where the swap belongs, not a refusal and a
         * rotation away. Only when worse than when it was chosen -- the
         * best there was is kept, whatever its rank. */
        u8 now = scsi_device_online(slot->sdev) ? cetrafs_dmpath_rank(slot->sdev) : U8_MAX;
        unsigned int up = READ_ONCE(cetrafs_dmpath_upgrade_secs);

        /* A path that is not optimised -- the best there was, or where a
         * failure on the optimised one sent us -- is looked past again
         * now and then: after a failback the optimised port is back, and
         * nothing else would ever return to it. */
        if (now != U8_MAX && now && up &&
            time_after(jiffies, slot->resolved_at + (unsigned long) max(up, slot->upgrade_backoff) * HZ)) {
            if (READ_ONCE(cetrafs_dmpath_upgrade_drops_first)) {
                /* TEST ONLY: the path dropped before a better one is
                 * found, as 04c7d49 did (F-24's control) */
                slot->resolved_at = jiffies;
                mutex_unlock(&cetrafs_dmpath_mutex);
                if (cetrafs_dmpath_better_exists_nofs(bdev, now)) {
                    mutex_lock(&cetrafs_dmpath_mutex);
                    if (slot->dm_dev == bdev->bd_dev && slot->sdev && !slot->resolving) {
                        slot->avoid = 0;
                        cetrafs_dmpath_drop_refs(slot);
                    }
                    mutex_unlock(&cetrafs_dmpath_mutex);
                }
                goto retry;
            }
            /* Resolved BESIDE the working path, which every other caller
             * keeps using meanwhile, and swapped in only once a better
             * one has passed the identity check. Dropping the working
             * path first sent every CAW of the volume -- the heartbeat's
             * renewal too -- to wait out the new resolution, up to the
             * identity READ's timeout, every look, and for good when the
             * "better" path reports optimal and does not answer (audit
             * F-24). A look that finds nothing better backs
             * off, doubling to ten minutes. */
            slot->resolved_at = jiffies;
            mutex_unlock(&cetrafs_dmpath_mutex);
            cetrafs_dmpath_upgrade(bdev, slot, now);
            goto retry;
        }
        if (now <= slot->rank) {
            if (scsi_device_get(slot->sdev) == 0)
                sdev = slot->sdev;
            goto out;
        }
        if (now != U8_MAX)
            pr_warn("dm path: %s is now %s -- re-resolving a path for CAW\n", slot->name,
                    cetrafs_dmpath_rank_name[cetrafs_dmpath_rank(slot->sdev)]);
        else
            pr_warn("dm path: %s went offline -- re-resolving a path for CAW\n", slot->name);
        /* 'avoid' is for a path that FAILED; a demoted one still works,
         * and the ranking already puts it after a better one (F-24). */
        slot->avoid = now == U8_MAX ? slot->path_dev : 0;
        cetrafs_dmpath_drop_refs(slot);
    }

    if (slot) {
        avoid = slot->avoid;
    } else if (!free_slot && !grew) {
        /* Every slot belongs to another mounted device: add one. NOFS,
         * for the reason the resolution below is (audit L23). A failed
         * allocation resolves once, uncached, as before. */
        struct cetrafs_dmpath_slot *ns;

        mutex_unlock(&cetrafs_dmpath_mutex);
        grew = true;
        ns = kzalloc(sizeof(*ns), GFP_NOFS);
        if (ns) {
            mutex_lock(&cetrafs_dmpath_mutex);
            list_add_tail(&ns->link, &cetrafs_dmpath_cache);
            mutex_unlock(&cetrafs_dmpath_mutex);
        }
        goto retry;
    } else {
        slot = free_slot;
    }

    /* Claim the slot before dropping the mutex, so it is not handed to
     * another device while we are off resolving, and so a second caller
     * for THIS device finds it and waits above. */
    if (slot) {
        slot->dm_dev = bdev->bd_dev;
        slot->avoid = avoid;
        slot->resolving = true;
        slot->claim = my_claim = ++cetrafs_dmpath_claims;
    }
    mutex_unlock(&cetrafs_dmpath_mutex);

resolve:
    /*
     * NOFS for the whole resolution (audit L23): it allocates, and a
     * GFP_KERNEL allocation may enter reclaim, evict an inode of this
     * very volume, and need a compare-and-swap -- which comes back here
     * and waits CETRAFS_DMPATH_RESOLVE_WAIT on the resolving flag this
     * call itself set.
     */
    {
        unsigned int nofs = memalloc_nofs_save();

        resolved = cetrafs_dmpath_resolve(bdev, avoid, &tmp) == 0;
        memalloc_nofs_restore(nofs);
    }

    mutex_lock(&cetrafs_dmpath_mutex);
    if (!slot) {
        /* No slot (one could not be allocated, or another resolution of
         * this device is stuck): use this resolution once and release
         * it, rather than refuse CAW. */
        if (resolved) {
            pr_info_ratelimited("dm path: %s -> this COMPARE AND WRITE goes via %s, %s (resolved for this one "
                                "command)\n",
                                bdev->bd_disk->disk_name, tmp.name, cetrafs_dmpath_rank_name[tmp.rank]);
            if (scsi_device_get(tmp.sdev) == 0)
                sdev = tmp.sdev;
            cetrafs_dmpath_drop_refs(&tmp);
        }
        goto out;
    }

    if (slot->dm_dev != bdev->bd_dev || !slot->resolving || slot->claim != my_claim) {
        /* The slot was taken from us while unlocked -- an unmount
         * (cetrafs_dmpath_forget) cleared it, and possibly a new
         * resolution of the same device claimed it again since: the
         * device and the flag alone cannot tell that claim from ours,
         * the claim number can. Do not write into it; hand this
         * resolution to the caller once. */
        if (resolved) {
            if (scsi_device_get(tmp.sdev) == 0)
                sdev = tmp.sdev;
            cetrafs_dmpath_drop_refs(&tmp);
        }
        goto out;
    }

    if (!resolved) {
        memset(slot, 0, sizeof(*slot)); /* release the claim: no path found */
        goto out;
    }

    tmp.avoid = avoid;
    *slot = tmp;
    slot->resolving = false;
    cetrafs_dmpath_announce(bdev, slot);
    if (scsi_device_get(slot->sdev) == 0)
        sdev = slot->sdev;

out:
    mutex_unlock(&cetrafs_dmpath_mutex);
    wake_up_all(&cetrafs_dmpath_wq); /* harmless when nothing was claimed */
    return sdev;
}

/*
 * caw.c reports that 'sdev' just failed a command with a TRANSPORT error
 * (never a MISCOMPARE, which is a legitimate lost race). Evict it so the
 * next resolution picks a different path, and remember which one failed.
 *
 * This is what makes a path failure a hiccup rather than an outage. The
 * scsi_device_online() test above only fires once the SCSI layer has
 * given up on a path, which can take tens of seconds (dev_loss_tmo /
 * fast_io_fail_tmo) -- and cetrafs_node_renew_heartbeat() is itself a
 * compare-and-swap, so a CAW path that stays broken for longer than the
 * staleness window gets this node declared dead by its peers, reclaimed
 * and self-fenced. A single path failure must not take a node out when
 * multipath has another path sitting right there, so the error itself
 * drives the rotation rather than the SCSI layer's eventual verdict.
 */
void cetrafs_dmpath_failed(struct block_device *bdev, struct scsi_device *sdev)
{
    struct cetrafs_dmpath_slot *s;

    if (!bdev || !sdev)
        return;

    mutex_lock(&cetrafs_dmpath_mutex);
    list_for_each_entry(s, &cetrafs_dmpath_cache, link) {
        struct cetrafs_dmpath_entry *e = &s->e;

        if (e->dm_dev != bdev->bd_dev || e->sdev != sdev)
            continue;
        pr_warn("dm path: %s failed a COMPARE AND WRITE -- dropping it and trying another path\n", e->name);
        e->avoid = e->path_dev;
        cetrafs_dmpath_drop_refs(e);
        break;
    }
    mutex_unlock(&cetrafs_dmpath_mutex);
}

/* Whether a path for 'bdev' is cached (or being resolved): the on-demand
 * probe leaves such a slot alone -- it belongs to a mount, and dropping
 * it would also drop the failed path that mount is avoiding. */
bool cetrafs_dmpath_cached(struct block_device *bdev)
{
    struct cetrafs_dmpath_slot *s;
    bool hit = false;

    if (!bdev)
        return false;
    mutex_lock(&cetrafs_dmpath_mutex);
    list_for_each_entry(s, &cetrafs_dmpath_cache, link)
        if (s->e.dm_dev == bdev->bd_dev)
            hit = true;
    mutex_unlock(&cetrafs_dmpath_mutex);
    return hit;
}

/* Release anything cached for 'bdev' -- called at unmount so a departed
 * volume stops holding its path device open. */
void cetrafs_dmpath_forget(struct block_device *bdev)
{
    struct cetrafs_dmpath_slot *s;
    bool waited = false;

    if (!bdev)
        return;

restart:
    mutex_lock(&cetrafs_dmpath_mutex);
    list_for_each_entry(s, &cetrafs_dmpath_cache, link) {
        struct cetrafs_dmpath_entry *e = &s->e;

        if (e->dm_dev != bdev->bd_dev)
            continue;
        /* A resolution is in flight for this device. Give it one
         * resolve-wait to finish and cache its path, which is then
         * dropped below like any other. Not more: the wait was repeated
         * for as long as the resolution ran, and a resolution stuck on
         * a dead path held the unmount in D state with it.
         * Clearing the slot under it is safe -- the resolver re-checks
         * its claim number when it finishes, finds the slot cleared or
         * claimed by a later resolution, and hands what it opened to its
         * caller once instead of writing it in (cetrafs_dmpath_sdev()). */
        if (e->resolving && !waited) {
            mutex_unlock(&cetrafs_dmpath_mutex);
            wait_event_timeout(cetrafs_dmpath_wq, !READ_ONCE(e->resolving), CETRAFS_DMPATH_RESOLVE_WAIT);
            waited = true;
            goto restart;
        }
        cetrafs_dmpath_drop_refs(e);
        memset(e, 0, sizeof(*e));
    }
    mutex_unlock(&cetrafs_dmpath_mutex);
}

/*
 * TEST ONLY: drop the cached path of a mounted dm device ("dm-N"), as a
 * failed command does, so the next CAW resolves it again -- from the
 * task that issues it (tests/kernel/dmpath_many_volumes.sh).
 */
static int cetrafs_dmpath_test_forget_do(const char *val, const struct kernel_param *kp)
{
    struct cetrafs_dmpath_slot *s;
    char path[48], name[32];
    dev_t dev;
    int ret = -ENOENT;

    if (sscanf(val, "%31s", name) != 1 || strchr(name, '/'))
        return -EINVAL;
    snprintf(path, sizeof(path), "/dev/%s", name);
    /* The device number only, no open: the suite writes this from a
     * process whose device cgroup refuses every open but /dev/null. */
    ret = lookup_bdev(path, &dev);
    if (ret)
        return ret;
    ret = -ENOENT;
    mutex_lock(&cetrafs_dmpath_mutex);
    list_for_each_entry(s, &cetrafs_dmpath_cache, link) {
        if (s->e.dm_dev != dev || s->e.resolving)
            continue;
        s->e.avoid = 0;
        cetrafs_dmpath_drop_refs(&s->e);
        ret = 0;
    }
    mutex_unlock(&cetrafs_dmpath_mutex);
    pr_warn("dm path: TEST forgot the path of %s: %d\n", name, ret);
    return ret;
}
static int cetrafs_dmpath_test_forget_set(const char *val, const struct kernel_param *kp)
{
    return cetrafs_test_param_set(val, kp, cetrafs_dmpath_test_forget_do);
}
static const struct kernel_param_ops cetrafs_dmpath_test_forget_ops = {.set = cetrafs_dmpath_test_forget_set};
module_param_cb(dmpath_test_forget, &cetrafs_dmpath_test_forget_ops, NULL, CETRAFS_TEST_PARAM_PERM(0200));
MODULE_PARM_DESC(dmpath_test_forget, "TEST ONLY: \"dm-N\" drops that device's cached CAW path");
