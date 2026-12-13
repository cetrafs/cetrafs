#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Example between-phases hook for run.sh -B: empty the storage array's
# write cache on every node, so the next phase starts clean and every
# filesystem pays for its own writes instead of the previous phase's.
#
#   run.sh -B 'hooks/drain-cache.sh' ...
#
# It needs ssh as root to every node (VB_DRAIN_HOSTS) and the block device
# of each filesystem, the same path on every node (VB_DRAIN_DEV_<name>,
# for example VB_DRAIN_DEV_cetrafs=/dev/disk/by-id/wwn-...):
#
#   export VB_DRAIN_HOSTS="node1 node2 node3"
#   export VB_DRAIN_DEV_cetrafs=/dev/disk/by-id/... VB_DRAIN_DEV_ocfs2=/dev/disk/by-id/...
#
# On each node it fsyncs the block device, which sends one SCSI SYNCHRONIZE
# CACHE: the array writes out what it holds in memory. If the device is
# declared "write through" in /sys/block/X/queue/write_cache (so the kernel
# drops every flush the filesystems send), it is switched to "write back"
# for that one flush and switched back afterwards.
#
# This only works if the array honours the flush: some arrays have a
# setting for it (often called "FUA and sync cache" support). With it off,
# the flush returns at once and the cache is never emptied.
set -euo pipefail

# Which filesystem just finished a phase (run.sh tells us), and its device
# (the user's VB_DRAIN_DEV_<name>). A filesystem with no device listed is
# skipped, not an error.
: "${VB_FS:?run by run.sh -B, which sets VB_FS}"
: "${VB_DRAIN_HOSTS:?set VB_DRAIN_HOSTS to the nodes, space-separated}"
var="VB_DRAIN_DEV_$VB_FS"
dev=${!var:-}
[ -n "$dev" ] || { echo "drain-cache: no $var -- nothing to drain for $VB_FS" >&2; exit 0; }

# What runs on each node, with the device as $1:
#   1. find the device's write-cache setting in sysfs;
#   2. if it is "write through", the kernel would drop our flush: switch
#      it to "write back" for the moment;
#   3. fsync the block device: the kernel sends the array one cache flush;
#   4. put the setting back as it was.
drain='
d=$(readlink -f "$1"); wc=/sys/block/$(basename "$d")/queue/write_cache
mode=$(cat "$wc")
[ "$mode" = "write through" ] && echo "write back" > "$wc"
python3 -c "import os, sys; fd = os.open(sys.argv[1], os.O_WRONLY); os.fsync(fd)" "$d"; rc=$?
[ "$mode" = "write through" ] && echo "write through" > "$wc"
exit $rc'

# Every node at once, then wait for all of them; any node failing fails
# the hook, which stops run.sh.
pids=()
for h in $VB_DRAIN_HOSTS; do
    ssh -o BatchMode=yes "root@$h" "bash -c '$drain' drain '$dev'" &
    pids+=($!)
done
rc=0
for p in "${pids[@]}"; do wait "$p" || rc=1; done
echo "drain-cache: $VB_FS after $VB_PHASE (pass $VB_PASS) on $dev: rc $rc"
exit $rc
