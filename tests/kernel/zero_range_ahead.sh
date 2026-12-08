#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a sequence of ZERO_RANGE calls inside i_size preallocates a chunk at a time, not a call at a time
#
# qemu turns a guest's zero writes into ZERO_RANGE, and a guest database
# zeroes a WAL segment front to back: sixteen 1 MiB calls, each starting
# where the last ended. Each preallocated exactly its megabyte -- a full
# publish of the extent map under the image's exclusive locks -- so a
# segment cost sixteen publishes and qemu's other writes queued behind
# every one. A range inside i_size now preallocates from its start to the
# next 8 MiB boundary (zero_range_ahead_kib), and the rest of the sequence
# finds its blocks preallocated (cetrafs_zero_range_prealloc()).
#
#  1. 32 sequential 1 MiB ZERO_RANGEs over a sparse file: 4 preallocation
#     publishes (one per 8 MiB chunk), the file reads zeros, the 32 MiB
#     are allocated and nothing else is.
#  2. written data inside the reach but outside the request is untouched
#     (the reach preallocates holes only), and nothing BEFORE the request
#     is allocated (the reach is forward only).
#  3. a range near EOF: the reach stops at i_size -- the size does not
#     move and nothing is allocated past EOF or before the request.
#  4. a range reaching past i_size (no KEEP_SIZE) is preallocated exactly,
#     as before, and grows the size to its end.
#  5. a reach that does not fit falls back to the request alone: on a
#     nearly full volume a 1 MiB ZERO_RANGE in the MIDDLE of a chunk still
#     succeeds and its range is allocated (zero_range_ahead_fallbacks +1).
#     A reach that started at the chunk's start would spend the free
#     blocks below the request first and fail it.
#  6. CONTROL: zero_range_ahead_kib=0 gives case 1 one publish per call
#     (32) -- the count in 1 discriminates.
#  7. fsck is clean.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
command -v fallocate >/dev/null || { skip "no fallocate(1)"; ct_exit; }
[ -w /sys/module/cetrafs/parameters/zero_range_ahead_kib ] || { skip "zero_range_ahead_kib is missing"; ct_exit; }

DEV="$(ct_dev 560 zrah)"
MNT="$(ct_mnt zrah)"
[ "$(cat "/sys/block/$(basename "$(readlink -f "$DEV")")/queue/write_zeroes_max_bytes")" != 0 ] ||
    { skip "this loop device cannot zero in place (backing fs?)"; ct_exit; }
ct_param_set auto_defrag 0
ct_param_set scrub 0
ct_param_set zero_range_ahead_kib 8192
ct_mkfs_small "$DEV" >/dev/null
ct_mount "$DEV" "$MNT"
require_cetrafs_mount "$MNT"
PROC="$(ct_procdir "$DEV")"
F="$MNT/img"
ERR="$(ct_tmp zraherr)"
MB=$((1 << 20))

info() { awk -v k="$1:" '$1 == k { print $2 }' "$PROC/info"; }
# blocks FIEMAP reports allocated in [<off>, <off>+<len>), written or not
alloc_in() {
    python3 -I - "$F" "$1" "$2" <<'PY'
import fcntl, struct, sys
off, ln = int(sys.argv[2]), int(sys.argv[3])
req = bytearray(struct.pack("=QQIIII", off, ln, 0, 0, 512, 0) + bytes(56 * 512))
with open(sys.argv[1], "rb") as f:
    fcntl.ioctl(f, 0xC020660B, req, True)
got = 0
for i in range(struct.unpack_from("=I", req, 20)[0]):
    lo, _, ln_e = struct.unpack_from("=QQQ", req, 32 + 56 * i)
    a, b = max(lo, off), min(lo + ln_e, off + ln)
    if b > a:
        got += b - a
print(got // 4096)
PY
}
zero_seq() { # <first MiB> <count>: sequential 1 MiB ZERO_RANGE | KEEP_SIZE
    local i
    for i in $(seq "$1" $(($1 + $2 - 1))); do
        fallocate -z -n -o $((i * MB)) -l $MB "$F" 2>"$ERR" || { fail "ZERO_RANGE at $i MiB: $(cat "$ERR")"; return 1; }
    done
}
all_zero() { python3 -I -c 'import sys; d=open(sys.argv[1],"rb").read(); print("ok" if not any(d) else "NONZERO")' "$F"; }

# ------------------------------------------------------------------- 1
log "1: 32 sequential 1 MiB ZERO_RANGEs"
rm -f "$F"; truncate -s $((64 * MB)) "$F"
P0="$(info fallocate_publishes)"
zero_seq 0 32
P1="$(($(info fallocate_publishes) - P0))"
[ "$P1" = 4 ] && pass "1: 4 preallocation publishes for 32 calls (one per 8 MiB chunk)" || fail "1: $P1 publishes, want 4"
[ "$(all_zero)" = ok ] && pass "1: the file reads zeros" || fail "1: the file is not all zeros"
[ "$(alloc_in 0 $((32 * MB)))" = $((32 * 256)) ] && [ "$(alloc_in $((32 * MB)) $((32 * MB)))" = 0 ] &&
    pass "1: [0, 32 MiB) allocated and nothing after it" ||
    fail "1: $(alloc_in 0 $((32 * MB))) blocks in [0, 32) MiB, $(alloc_in $((32 * MB)) $((32 * MB))) after"

# ------------------------------------------------------------------- 2
log "2: written data in the reach, outside the request"
rm -f "$F"; truncate -s $((64 * MB)) "$F"
python3 -I - "$F" <<'PY'
import os, sys
fd = os.open(sys.argv[1], os.O_WRONLY)
os.pwrite(fd, bytes((i * 13 + 7) & 0xff for i in range(1 << 20)), 38 << 20)
os.fsync(fd); os.close(fd)
PY
A0="$(info zero_range_ahead)"
fallocate -z -n -o $((36 * MB)) -l $MB "$F" 2>"$ERR" || fail "2: ZERO_RANGE failed: $(cat "$ERR")"
[ "$(($(info zero_range_ahead) - A0))" = 1 ] || fail "2 setup: the call did not reach ahead"
R="$(python3 -I - "$F" <<'PY'
import sys
d = open(sys.argv[1], "rb").read()
want = bytes((i * 13 + 7) & 0xff for i in range(1 << 20))
ok = d[38 << 20:39 << 20] == want and not any(d[:38 << 20]) and not any(d[39 << 20:])
print("ok" if ok else "BAD")
PY
)"
[ "$R" = ok ] && pass "2: the written MiB is intact, the rest reads zeros" || fail "2: contents differ"
[ "$(alloc_in $((36 * MB)) $((4 * MB)))" = 1024 ] && pass "2: the reach [36, 40) MiB is allocated" ||
    fail "2: $(alloc_in $((36 * MB)) $((4 * MB))) of 1024 blocks of the reach allocated"
[ "$(alloc_in $((32 * MB)) $((4 * MB)))" = 0 ] && pass "2: nothing before the request is allocated (forward only)" ||
    fail "2: $(alloc_in $((32 * MB)) $((4 * MB))) blocks allocated before the request"

# ------------------------------------------------------------------- 3
log "3: near EOF, the reach stops at i_size"
rm -f "$F"; truncate -s $((20 * MB + 100 * 1024)) "$F"
fallocate -z -n -o $((19 * MB)) -l $MB "$F" 2>"$ERR" || fail "3: ZERO_RANGE failed: $(cat "$ERR")"
[ "$(stat -c %s "$F")" = $((20 * MB + 100 * 1024)) ] && pass "3: the size did not move" || fail "3: size $(stat -c %s "$F")"
[ "$(alloc_in $((21 * MB)) $((8 * MB)))" = 0 ] && pass "3: nothing allocated past EOF" ||
    fail "3: $(alloc_in $((21 * MB)) $((8 * MB))) blocks allocated past EOF"
[ "$(alloc_in $((19 * MB)) $((MB + 100 * 1024)))" = 281 ] && pass "3: the request and the reach up to EOF are allocated" ||
    fail "3: $(alloc_in $((19 * MB)) $((MB + 100 * 1024))) of 281 blocks in [19 MiB, EOF)"
[ "$(alloc_in $((16 * MB)) $((3 * MB)))" = 0 ] && pass "3: nothing before the request" ||
    fail "3: $(alloc_in $((16 * MB)) $((3 * MB))) blocks before the request"

# ------------------------------------------------------------------- 4
log "4: a range past i_size is preallocated exactly"
rm -f "$F"; truncate -s $((10 * MB)) "$F"
A0="$(info zero_range_ahead)"
fallocate -z -o $((9 * MB)) -l $((2 * MB)) "$F" 2>"$ERR" || fail "4: ZERO_RANGE failed: $(cat "$ERR")"
[ "$(stat -c %s "$F")" = $((11 * MB)) ] && pass "4: the size grew to the range's end" || fail "4: size $(stat -c %s "$F")"
[ "$(($(info zero_range_ahead) - A0))" = 0 ] && [ "$(alloc_in 0 $((9 * MB)))" = 0 ] &&
    pass "4: no reach ahead (nothing allocated before the range)" || fail "4: the range past EOF reached ahead"

# ------------------------------------------------------------------- 5
log "5: a reach that does not fit falls back to the request"
rm -f "$F"
i=0
while python3 -I -c 'import os, sys; fd = os.open(sys.argv[1], os.O_WRONLY | os.O_CREAT); os.write(fd, b"x" * (1 << 20)); os.fsync(fd)' "$MNT/fill$i" 2>/dev/null; do
    i=$((i + 1))
done
rm -f "$MNT/fill0" "$MNT/fill1" "$MNT/fill2"
sync
FREE="$(info free_data_blocks)"
[ "$FREE" -lt 1024 ] && [ "$FREE" -ge 256 ] || { fail "5 setup: $FREE free blocks, want 256..1023 (one MiB fits, the 4 MiB reach does not)"; ct_exit; }
truncate -s $((64 * MB)) "$F"
B0="$(info zero_range_ahead_fallbacks)"
if fallocate -z -n -o $((12 * MB)) -l $MB "$F" 2>"$ERR"; then
    [ "$(($(info zero_range_ahead_fallbacks) - B0))" = 1 ] && pass "5: the chunk did not fit and the request fell back" ||
        fail "5: zero_range_ahead_fallbacks moved by $(($(info zero_range_ahead_fallbacks) - B0)), want 1"
    [ "$(alloc_in $((12 * MB)) $MB)" = 256 ] && pass "5: the requested MiB is allocated" ||
        fail "5: $(alloc_in $((12 * MB)) $MB) of 256 blocks of the request allocated"
else
    fail "5: ZERO_RANGE failed with $FREE free blocks: $(cat "$ERR")"
fi
rm -f "$MNT"/fill* "$F"
sync

# ------------------------------------------------------------------- 6
log "6: CONTROL -- zero_range_ahead_kib=0"
truncate -s $((64 * MB)) "$F"
ct_param_set zero_range_ahead_kib 0
P0="$(info fallocate_publishes)"
zero_seq 0 32
P1="$(($(info fallocate_publishes) - P0))"
ct_param_set zero_range_ahead_kib 8192
[ "$P1" = 32 ] && pass "6: one publish per call without the reach (1's count discriminates)" ||
    fail "6: $P1 publishes without the reach, want 32"

# ------------------------------------------------------------------- 7
ct_umount "$MNT"
OUT="$(ct_fsck "$DEV" 2>&1)" && pass "7: fsck clean" || fail "7: fsck: $(grep -m3 -E '^ERR' <<<"$OUT")"
ct_exit
