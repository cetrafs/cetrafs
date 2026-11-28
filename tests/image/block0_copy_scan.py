#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""A buffer of block 0 or its copy is read only through a copy taken
under its buffer lock (cetrafs_bh_copy_stable()): a local swap of block 0
-- the damage mark, a grow -- patches the cached buffer in place under
that lock (cetrafs_cache_region_after_cas()), so an unlocked memcpy or
memcmp of b_data can see it half-patched (audit 2026-11-22 N-78).

usage: block0_copy_scan.py <file>...
Prints file:function for each block-0 buffer whose b_data is touched."""
import re
import sys


def strip(src):
    src = re.sub(r"/\*.*?\*/", lambda m: "\n" * m.group(0).count("\n"), src, flags=re.S)
    src = re.sub(r"//[^\n]*", "", src)
    return re.sub(r'"(\\.|[^"\\])*"', '""', src)


def functions(src):
    for m in re.finditer(r"^[A-Za-z_][^;{}\n]*?\b([A-Za-z_]\w*)\s*\([^;{}]*\)\s*\{", src, flags=re.M):
        depth, i = 0, m.end() - 1
        while i < len(src):
            if src[i] == "{":
                depth += 1
            elif src[i] == "}":
                depth -= 1
                if depth == 0:
                    break
            i += 1
        yield m.group(1), src[m.end():i]


READ = re.compile(r"\b(\w+)\s*=\s*(?:[^;]*\?\s*)?(?:cetrafs_bread_uncached|sb_bread|__bread)\s*\(\s*\w+\s*,\s*"
                  r"CETRAFS_SB_(?:BLOCK|REPLICA)_NR\s*\)")
for path in sys.argv[1:]:
    for name, body in functions(strip(open(path).read())):
        for v in sorted(set(READ.findall(body))):
            # A read of it; a store into it (a test-only scribble) is not one.
            uses = re.finditer(r"\b" + re.escape(v) + r"\s*->\s*b_data\b(\s*\)\s*->\s*\w+\s*=(?!=))?", body)
            if any(not u.group(1) for u in uses):
                print(f"{path}:{name}")
