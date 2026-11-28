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

/* Automatic background defragmentation (defrag.c): on by
 * default -- the target workload (long-lived VM images) is exactly the
 * one that fragments over months with nobody watching. auto_defrag=0
 * turns the janitor off entirely (the explicit defrag.cetra ioctl keeps
 * working); auto_defrag_extents is the last-writer-close extent count
 * that queues a file for background relocation. */
bool cetrafs_auto_defrag = true;
module_param_named(auto_defrag, cetrafs_auto_defrag, bool, 0644);
MODULE_PARM_DESC(auto_defrag, "automatically defragment files in the background (default 1)");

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

unsigned int cetrafs_auto_defrag_min_extents = 4;
module_param_named(auto_defrag_min_extents, cetrafs_auto_defrag_min_extents, uint, 0644);
MODULE_PARM_DESC(
    auto_defrag_min_extents,
    "absolute minimum extent count below which a file never auto-defrags, regardless of index (default 4)");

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

    ret = cetrafs_proc_module_init();
    if (ret) {
        pr_err("Failed to create /proc/fs/cetrafs\n");
        goto err_inode;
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
