#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a mount watching a registry row is not abandoned for a signal its process handles
#
# A mount re-attaching this machine's row, left uncleanly, watches it
# first (5 s under the harness). The watch slept with
# msleep_interruptible(), so ANY pending signal ended it with -EINTR and
# failed the mount -- a mount helper that caught a SIGCHLD or a SIGUSR1
# lost its mount for it (audit N-199). Only a fatal signal ends the
# watch now.
#
#   1. SIGUSR1, handled by the mounting process, mid-watch: the mount
#      completes;
#   2. control: SIGKILL mid-watch still ends it -- nothing mounted.
#
# DISCRIMINATION: msleep_interruptible() back in cetrafs_node_row_quiet()
# -- 1 fails with EINTR.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
NPOKE="$(ct_helper node_poke)"

DEV="$(ct_dev 560 mwsig)"
MNT="$(ct_mnt mwsig)"
ct_track mnt "$MNT"
ct_mkfs_small "$DEV" >/dev/null

# Leave this machine's row uncleanly, so the next mount watches it.
unclean() {
    local me
    ct_mount "$DEV" "$MNT"
    me="$(sed -n 's/^this_node_id: //p' "$(ct_procdir "$DEV")/info")"
    ct_umount "$MNT"
    "$NPOKE" "$DEV" "$me" --depart 0 >/dev/null
    blockdev --flushbufs "$DEV"
}

# mount(2) from a process with a SIGUSR1 handler; prints "ok" or the errno name.
# exec: run in the background, the function is a subshell, and the signal
# must reach the process doing the mount, not a bash that dies of it.
pymount() {
    exec python3 -I - "$DEV" "$MNT" <<'EOF'
import ctypes, errno, os, signal, sys
signal.signal(signal.SIGUSR1, lambda s, f: None)
libc = ctypes.CDLL(None, use_errno=True)
print("ready", flush=True)
r = libc.mount(sys.argv[1].encode(), sys.argv[2].encode(), b"cetrafs", 0, None)
print("ok" if r == 0 else errno.errorcode.get(ctypes.get_errno(), ctypes.get_errno()), flush=True)
EOF
}

log "1: SIGUSR1, handled, mid-watch"
unclean
OUT="$(mktemp)"
ct_track file "$OUT"
MARK="$(dmesg_mark)"
pymount >"$OUT" 2>&1 &
PID=$!
wait_for 20 'grep -q "watching it" <<<"$(dmesg_since "$MARK")"' ||
    { kill -9 "$PID" 2>/dev/null; fail "setup: the mount never started watching its row"; ct_exit; }
kill -USR1 "$PID"
wait "$PID" || true
R="$(tail -1 "$OUT")"
[ "$R" = ok ] && pass "1: the mount completed through a handled SIGUSR1" ||
    fail "1: the mount ended with $R -- a handled signal abandoned the watch"
awk '$3 == "cetrafs" { print $2 }' /proc/self/mounts | grep -qx "$MNT" && ct_umount "$MNT"

log "2: control -- SIGKILL mid-watch ends it"
unclean
MARK="$(dmesg_mark)"
pymount >"$OUT" 2>&1 &
PID=$!
wait_for 20 'grep -q "watching it" <<<"$(dmesg_since "$MARK")"' ||
    { kill -9 "$PID" 2>/dev/null; fail "control setup: the mount never started watching its row"; ct_exit; }
kill -9 "$PID"
wait "$PID" 2>/dev/null || true
if awk '$3 == "cetrafs" { print $2 }' /proc/self/mounts | grep -qx "$MNT"; then
    ct_umount "$MNT"
    fail "control: a SIGKILLed mount still mounted"
else
    pass "control: a fatal signal still ends the watch, nothing mounted"
fi
ct_exit
