#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Class 57, block 0 (docs/internal/BUG-CLASSES.md): a tool's read of
block 0 or of its copy -- written by a peer's grow, a peer's damage mark,
another host's mkfs -- goes past this host's page cache, through
cetrafs_pread_device() (or fsck's fsck_pread_dev(), which is that and the
live walk's O_DIRECT descriptor). A plain pread()/pread_all()/read_block()
of offset 0, CETRAFS_SB_BLOCK_NR or CETRAFS_SB_REPLICA_NR is a finding.

usage: c57_block0_scan.py <file>...
Prints file:line for each cached block-0 read."""
import re
import sys


def strip(src):
    src = re.sub(r"/\*.*?\*/", lambda m: "\n" * m.group(0).count("\n"), src, flags=re.S)
    src = re.sub(r"//[^\n]*", "", src)
    return re.sub(r'"(\\.|[^"\\])*"', '""', src)


CALL = re.compile(r"(?<![\w>.])(pread|pread_all|read_block)\s*\(")
BLOCK0 = re.compile(r"CETRAFS_SB_(BLOCK|REPLICA)_NR|,\s*0\s*\)?\s*$")


def args_of(src, i):
    depth, j = 0, i
    while j < len(src):
        if src[j] == "(":
            depth += 1
        elif src[j] == ")":
            depth -= 1
            if depth == 0:
                return src[i + 1:j]
        j += 1
    return ""


for path in sys.argv[1:]:
    src = strip(open(path).read())
    for m in CALL.finditer(src):
        a = args_of(src, m.end() - 1)
        last = a.rsplit(",", 1)[-1].strip() if "," in a else ""
        if "CETRAFS_SB_BLOCK_NR" in a or "CETRAFS_SB_REPLICA_NR" in a or last == "0":
            print(f"{path}:{src.count(chr(10), 0, m.start()) + 1}")
