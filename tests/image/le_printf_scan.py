#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# le_printf_scan.py -- find on-disk __le* values handed to a printf-style
# format unconverted (audit 2026-11-22 N-269). Prints one "file:line: arg"
# per violation.
#
# Why: a raw __le field printed with %u/%llu reads right on a
# little-endian host and byte-swapped on a big-endian one -- in exactly
# the messages an operator acts on (fsck's ERR lines). sparse
# (make endian-check) flags a raw field in arithmetic or a cast, but a
# variadic argument has no parameter type to check against, so a bare
# field passed straight to printf goes through.
#
# How: the type is resolved, not matched by name, with le_const_scan.py's
# machinery. Every call whose argument list carries a string literal with
# a '%' is a format call (printf, fprintf, snprintf and the tools' own
# die/log wrappers alike); each argument after that literal, stripped of
# leading casts, that is a bare identifier or member chain is resolved --
# the base against its nearest declaration, each member against the
# struct definitions of include/cetrafs.h -- and reported when it is an
# __le16/32/64. An argument wrapped in cetrafs_le*() is a call, not a
# chain, and is never reported.
#
# Usage: le_printf_scan.py <tree-root> [subdir ...]   (default: userspace)
# Exit 0 with no output when clean; exit 1 with the violations otherwise.
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from le_const_scan import (KEYWORDS, find_decl_type, match_brace, parse_structs,  # noqa: E402
                           strip_comments, struct_type_of)


def match_paren(text, i):
    """text[i] == '('; index of its matching ')', skipping string and char literals, or -1."""
    depth = 0
    j = i
    while j < len(text):
        c = text[j]
        if c in '"\'':
            q = c
            j += 1
            while j < len(text) and text[j] != q:
                j += 2 if text[j] == '\\' else 1
        elif c == '(':
            depth += 1
        elif c == ')':
            depth -= 1
            if depth == 0:
                return j
        j += 1
    return -1


def split_args(body):
    """Top-level comma split of a call's argument text."""
    args, depth, cur, j = [], 0, "", 0
    while j < len(body):
        c = body[j]
        if c in '"\'':
            q = c
            k = j + 1
            while k < len(body) and body[k] != q:
                k += 2 if body[k] == '\\' else 1
            cur += body[j:k + 1]
            j = k + 1
            continue
        if c in '([{':
            depth += 1
        elif c in ')]}':
            depth -= 1
        if c == ',' and depth == 0:
            args.append(cur)
            cur = ""
        else:
            cur += c
        j += 1
    args.append(cur)
    return args


CAST = re.compile(r'^\(\s*(?:const\s+|unsigned\s+|signed\s+|long\s+|short\s+|struct\s+)*[A-Za-z_]\w*\s*\**\s*\)\s*')
CHAIN = re.compile(r'^([A-Za-z_]\w*)((?:\s*\[[^\]]*\])*(?:\s*(?:\.|->)\s*[A-Za-z_]\w*(?:\s*\[[^\]]*\])*)*)$')


def scan_file(path, structs, violations):
    src = strip_comments(open(path, errors="replace").read())

    def lineno(pos):
        return src.count("\n", 0, pos) + 1

    def le_of(tname, member):
        fields = structs.get(tname)
        return fields.get(member) if fields else None

    for m in re.finditer(r'\b([A-Za-z_]\w*)\s*\(', src):
        if m.group(1) in KEYWORDS:
            continue
        open_at = m.end() - 1
        close = match_paren(src, open_at)
        if close < 0:
            continue
        args = split_args(src[open_at + 1:close])
        fmt_at = None
        for i, a in enumerate(args):
            if re.match(r'\s*"', a) and '%' in a:
                fmt_at = i
                break
        if fmt_at is None:
            continue
        cands = []
        for a in args[fmt_at + 1:]:
            # each arm of a top-level conditional is printed as it stands
            parts = split_args(re.sub(r'[?:]', ',', a)) if re.search(r'[?:]', a) else [a]
            cands.extend(parts)
        for a in cands:
            e = a.strip()
            while True:
                c = CAST.match(e)
                if not c or c.group(0).strip("() \t\n") in ("", ):
                    break
                e = e[c.end():].strip()
            while e.startswith("(") and match_paren(e, 0) == len(e) - 1:
                e = e[1:-1].strip()
            cm = CHAIN.match(e)
            if not cm:
                continue
            base = cm.group(1)
            members = re.findall(r'(?:\.|->)\s*([A-Za-z_]\w*)', cm.group(2))
            found = find_decl_type(src, m.start(), base)
            if not found:
                continue
            tname = struct_type_of(found[0])
            if not members:
                if tname in ("__le16", "__le32", "__le64") and not found[1]:
                    violations.append((path, lineno(m.start()), e))
                continue
            ok = True
            for mem in members[:-1]:
                nxt = le_of(tname, mem)
                if nxt is None:
                    ok = False
                    break
                tname = struct_type_of(nxt.replace("ptr:", ""))
            if not ok:
                continue
            final = le_of(tname, members[-1])
            if final and final.startswith("le"):
                violations.append((path, lineno(m.start()), re.sub(r'\s+', '', e)))


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    root = sys.argv[1]
    subs = sys.argv[2:] or ["userspace"]
    structs = parse_structs(strip_comments(open(os.path.join(root, "include", "cetrafs.h"), errors="replace").read()))
    files = []
    for sub in subs:
        for dp, _, fns in os.walk(os.path.join(root, sub)):
            for fn in fns:
                if fn.endswith((".c", ".h")):
                    files.append(os.path.join(dp, fn))
    violations = []
    for f in sorted(files):
        scan_file(f, structs, violations)
    seen = set()
    for path, line, text in violations:
        key = (path, line, text)
        if key in seen:
            continue
        seen.add(key)
        print("%s:%d: %s" % (os.path.relpath(path, root), line, text))
    return 1 if violations else 0


if __name__ == "__main__":
    sys.exit(main())
