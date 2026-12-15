// SPDX-License-Identifier: GPL-2.0-or-later
#define pr_fmt(fmt) "cetrafs: " fmt

#include <linux/debugfs.h>
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/module.h>

#include "kmod.h"

/* The ops behind cetrafs_test_param() (kmod.h).
 *
 * A release build (make CETRAFS_RELEASE=1: the DKMS and Debian packages)
 * refuses every set, at load as at run time: each knob reads its safe
 * default and nothing can bend it. They were root-writable in every
 * build -- skip the single-mounter gate on a no-CAW LUN, switch off the
 * lease, the publish flushes, the error policy -- and a copied
 * troubleshooting recipe or a modprobe.d line was all it took (audit
 * 2026-11-15 M-30). A modprobe option for one now fails the load. */
int cetrafs_test_param_set(const char *val, const struct kernel_param *kp,
                           int (*set)(const char *, const struct kernel_param *))
{
    int ret;

#ifndef CETRAFS_TESTING
    pr_err("TEST ONLY parameter %s cannot be set: this is a release build\n", kp->name);
    return -EPERM;
#endif
    ret = set(val, kp);

    if (!ret) {
        pr_warn("TEST ONLY parameter %s set to '%.*s' -- it bends a safety check; not for production\n",
                kp->name, val ? (int)strcspn(val, "\n") : 0, val ? val : "");
        add_taint(TAINT_USER, LOCKDEP_STILL_OK);
    }
    return ret;
}

#define CETRAFS_TEST_PARAM_OPS(type, fl)                                                                       \
    static int cetrafs_test_param_set_##type(const char *val, const struct kernel_param *kp)                  \
    {                                                                                                          \
        return cetrafs_test_param_set(val, kp, param_set_##type);                                              \
    }                                                                                                          \
    const struct kernel_param_ops cetrafs_test_param_ops_##type = {                                            \
        .flags = (fl),                                                                                         \
        .set = cetrafs_test_param_set_##type,                                                                  \
        .get = param_get_##type,                                                                               \
    }

CETRAFS_TEST_PARAM_OPS(bool, KERNEL_PARAM_OPS_FL_NOARG);
CETRAFS_TEST_PARAM_OPS(uint, 0);
CETRAFS_TEST_PARAM_OPS(int, 0);
CETRAFS_TEST_PARAM_OPS(ullong, 0);

/* The Makefile stamps this from `git describe` (printed at load, exposed
 * as MODULE_VERSION). Fall back if the module was built without our
 * Makefile, so the symbol always resolves. */
#ifndef CETRAFS_BUILD_VERSION
#define CETRAFS_BUILD_VERSION "unknown"
#endif

/* Routine space-management events -- a Block Group claimed into a Zone
 * Group or handed back, a Zone Group claimed on demand or released --
 * are pr_debug by default: on a busy volume they are one line every few
 * seconds, which is noise in a production dmesg. log_events=1 prints
 * them at info again (troubleshooting, and the suites that wait for
 * them). See cetrafs_event() and docs/LOGGING.md. */
bool cetrafs_log_events;
module_param_named(log_events, cetrafs_log_events, bool, 0644);
MODULE_PARM_DESC(log_events, "log routine zone/block group claims and hand-backs at info level (default 0: debug only)");

/* Automatic background defragmentation (defrag.c): OFF by default.
 * Contiguity pays on spinning disks; on SSD/NVMe and on arrays that
 * place blocks themselves it buys nothing, and the mover's copying is
 * not free: under a guest database's load in the default lock mode it
 * copied the image the VM was still filling, one exclusive-lock step at
 * a time, and the load took more than twice as long (2026-12-08). When
 * it is on, it is meant to be rare: a file qualifies only when it is
 * large AND badly fragmented (the gates below), and at most once per
 * auto_defrag_interval_secs. auto_defrag=1 turns it on; the per-mount
 * controls switch can still turn it off for one volume, and the explicit
 * defrag.cetra ioctl works either way. */
bool cetrafs_auto_defrag;
module_param_named(auto_defrag, cetrafs_auto_defrag, bool, 0644);
MODULE_PARM_DESC(auto_defrag, "automatically defragment large, badly fragmented files in the background (default 0)");

/* A file qualifies for background defrag only when BOTH hold: its
 * fragmentation index (cetrafs_frag_index_pct: extents as a % of the
 * minimum possible for its size) is >= auto_defrag_min_pct, AND it has
 * at least auto_defrag_min_extents extents. The index gate is the real
 * one -- it never flags a contiguous file no matter how large (a
 * contiguous file scores 100) -- while the absolute floor just avoids
 * churning tiny files whose index looks high but whose gain is a handful
 * of blocks (e.g. a 2-block file in 2 extents scores 200 but isn't worth
 * moving). */
unsigned int cetrafs_auto_defrag_min_pct = 200;
module_param_named(auto_defrag_min_pct, cetrafs_auto_defrag_min_pct, uint, 0644);
MODULE_PARM_DESC(auto_defrag_min_pct,
                 "fragmentation index %% (100 = contiguous) at/above which a file auto-defrags (default 200)");

/* After a decline (sparse, or no run to move into), how long the
 * per-extent append trigger leaves the file alone -- see
 * cetrafs_lock_defrag_quiet(). 0 = re-queue on every new extent.
 * Bounded at a day: secs * HZ must stay far inside the jiffies range
 * time_before() can compare, and an unbounded value wrapped the u32
 * product to a short (or zero) quiet window (N-110). */
#define CETRAFS_DEFRAG_QUIET_MAX_SECS 86400
unsigned int cetrafs_auto_defrag_quiet_secs = 10;
static int cetrafs_defrag_quiet_set(const char *val, const struct kernel_param *kp)
{
    return param_set_uint_minmax(val, kp, 0, CETRAFS_DEFRAG_QUIET_MAX_SECS);
}
static const struct kernel_param_ops cetrafs_defrag_quiet_ops = {
    .set = cetrafs_defrag_quiet_set,
    .get = param_get_uint,
};
module_param_cb(auto_defrag_quiet_secs, &cetrafs_defrag_quiet_ops, &cetrafs_auto_defrag_quiet_secs, 0644);
MODULE_PARM_DESC(auto_defrag_quiet_secs,
                 "seconds the append trigger skips a file the janitor just declined (default 10, at most 86400)");

unsigned int cetrafs_auto_defrag_min_extents = 1024;
module_param_named(auto_defrag_min_extents, cetrafs_auto_defrag_min_extents, uint, 0644);
MODULE_PARM_DESC(
    auto_defrag_min_extents,
    "absolute minimum extent count below which a file never auto-defrags, regardless of index (default 1024)");

/* Only a LARGE file is worth a background move (0: no size gate). */
unsigned int cetrafs_auto_defrag_min_mib = 1024;
module_param_named(auto_defrag_min_mib, cetrafs_auto_defrag_min_mib, uint, 0644);
MODULE_PARM_DESC(auto_defrag_min_mib, "files smaller than this many MiB never auto-defrag (default 1024, 0: no limit)");

/* Only a BADLY fragmented one: extents averaging under this size. The
 * index above is relative to the fewest extents a file could have, which
 * for anything below the maximum extent length is one -- so on its own it
 * flags a 64 GiB image in 4 MiB extents, which no disk reads slower than
 * a contiguous one (0: no average gate). */
unsigned int cetrafs_auto_defrag_max_avg_kib = 1024;
module_param_named(auto_defrag_max_avg_kib, cetrafs_auto_defrag_max_avg_kib, uint, 0644);
MODULE_PARM_DESC(auto_defrag_max_avg_kib,
                 "files whose extents average at least this many KiB never auto-defrag (default 1024, 0: no limit)");

/* And rarely: after a background pass on a file ends, whatever its
 * outcome, no trigger queues that file again for this long (0: none). */
unsigned int cetrafs_auto_defrag_interval_secs = 3600;
module_param_cb(auto_defrag_interval_secs, &cetrafs_defrag_quiet_ops, &cetrafs_auto_defrag_interval_secs, 0644);
MODULE_PARM_DESC(auto_defrag_interval_secs,
                 "seconds before a file is defragmented in the background again (default 3600, at most 86400)");

static struct file_system_type cetrafs_file_system_type = {
    .owner = THIS_MODULE,
    .name = CETRAFS_NAME,
    .init_fs_context = cetrafs_init_fs_context,
    .kill_sb = cetrafs_kill_sb,
    .fs_flags = FS_REQUIRES_DEV,
    /* .next is the VFS's own list link, managed by
     * register_filesystem(). Setting it here was redundant (static
     * initialisation already zeroes it) and became a build error the
     * moment the member moved: 7.2 has no such field, so this module
     * would not compile against it at all. A filesystem does not
     * initialise the VFS's internals. */
};

static int __init cetrafs_init(void)
{
    char buf[UUID_STRING_LEN + 1];
    const char *muuid = get_stable_machine_uuid(buf);
    int ret;

    fs_debug(info, "========================= IN %s UUID %s", __FUNCTION__, muuid);

    cetrafs_deferred_module_init();
    ret = cetrafs_init_inode_cache();
    if (ret) {
        pr_err("Failed to create inode cache\n");
        return ret;
    }

    ret = cetrafs_dmpath_module_init();
    if (ret) {
        pr_err("Failed to create the dm path workqueue\n");
        goto err_inode;
    }

    ret = cetrafs_proc_module_init();
    if (ret) {
        pr_err("Failed to create /proc/fs/cetrafs\n");
        goto err_dmpath;
    }

    ret = register_filesystem(&cetrafs_file_system_type);
    if (ret) {
        pr_err("Failed to register file system\n");
        goto err_proc;
    }

    /* Opt-in read-only ATS/CAW capability probe (caw.c) -- a no-op
     * unless the caw_probe=<device> module param is set. */
    cetrafs_caw_probe_at_load();

    pr_info(CETRAFS_NAME " module loaded (build %s)\n", CETRAFS_BUILD_VERSION);
    return 0;

err_proc:
    cetrafs_proc_module_exit();
err_dmpath:
    cetrafs_dmpath_module_exit();
err_inode:
    /* rcu_barrier() BEFORE kmem_cache_destroy(), the same order
     * cetrafs_exit() uses and the order every filesystem needs: inodes
     * are freed from an RCU callback, so destroying the cache first can
     * tear down memory a pending callback still reaches. This path had
     * them the other way round. It is reached only when registration or
     * procfs init fails, before any inode can have existed, so nothing
     * was pending in practice -- but the next person to add a step
     * above it would inherit a use-after-free, and the two paths
     * disagreeing is a trap in itself. */
    rcu_barrier();
    cetrafs_destroy_inode_cache();
    return ret;
}

static void __exit cetrafs_exit(void)
{
    fs_debug(info, "========================= IN %s", __FUNCTION__);

    int ret = unregister_filesystem(&cetrafs_file_system_type);
    if (ret)
        pr_err("Failed to unregister file system\n");

    cetrafs_proc_module_exit();
    cetrafs_nslock_exit();
    cetrafs_dmpath_module_exit(); /* after the last unmount: no slot in use, no resolution queued */

    /* The memory guaranteed to be freed only after rcu_barrier() */
    rcu_barrier();

    cetrafs_destroy_inode_cache();

    fs_debug(info, "module unloaded\n");
}

module_init(cetrafs_init);
module_exit(cetrafs_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Massimo Cetra");
MODULE_DESCRIPTION("An alternative to VMFS");
MODULE_VERSION(CETRAFS_BUILD_VERSION); /* git build stamp -- see the Makefile */
/* Publishes the "fs-cetrafs" alias, which is what get_fs_type() asks
 * modprobe for when a mount names a filesystem no registered type
 * matches. Without it, `mount -t cetrafs` on a host that has the module
 * installed but not loaded fails with "unknown filesystem type" -- so
 * every boot needed an explicit load (a modules-load.d entry, an
 * rc.local modprobe) purely to make mounting work, and an operator who
 * forgot got a confusing error rather than a working mount. With it,
 * the first mount loads the module, exactly as for any in-tree
 * filesystem; /etc/fstab entries and a cluster manager's own mount
 * calls then need no special-casing. */
MODULE_ALIAS_FS("cetrafs");
