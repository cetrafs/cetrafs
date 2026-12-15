#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# every userspace tool ships in cetrafs-tools with a man page naming all its options
#
# A tool added to userspace/ reached users only if someone also added it
# to debian/rules, and nothing said so; nor did anything make it carry a
# man page, or keep the page in step with the options. Checked here, from
# the tree, without building a package:
#   1. every tool userspace/ builds or carries (the Makefile's binaries,
#      the *.cetra scripts) is installed into cetrafs-tools by
#      debian/rules;
#   2. every installed tool has userspace/<tool>.8, listed in
#      debian/cetrafs-tools.manpages (dh_installman), and every listed
#      page exists;
#   3. every page renders without a groff warning;
#   4. every option a tool accepts has an entry under the page's OPTIONS:
#      getopt's letters
#      for the C tools, the long options fsck.cetra compares by hand.
#      Internal options (fsck's --live-pass, which only fsck passes to
#      itself) are listed below and exempt.
#   5. debian/check-packaging.sh, the check `make deb` runs before it
#      builds: every program the Makefile builds (cetrafs_id too, not only
#      the *.cetra tools) and every udev rule is installed, every *.cetra
#      tool, rule and helper is named in debian/control, and nothing
#      debian/rules installs from userspace/ is missing. It lived in
#      `make deb` alone, so a package built any other way skipped it and
#      label.cetra went out of debian/control unnoticed.
#
# DISCRIMINATION: each check is run once more on a copy with one fault --
# a rules file missing a tool's install line, a page missing an option, a
# page with an undefined macro -- and must refuse it.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"

U="$ROOT/userspace"
RULES="$ROOT/debian/rules"
LIST="$ROOT/debian/cetrafs-tools.manpages"
INTERNAL_OPTS="--live-pass"

# The tools userspace/ provides: the Makefile's binaries and the scripts git tracks.
tools() {
    sed -n 's/^[A-Z]* *= *\([a-z-]*\.cetra\)$/\1/p' "$U/Makefile"
    # The scripts: a *.cetra that starts with #! (a built one is ELF).
    # Not git ls-files: the gate also runs in trees copied without .git.
    local f
    for f in "$U"/*.cetra; do
        if [ "$(head -c2 "$f" 2>/dev/null | tr -d '\0')" = '#!' ]; then basename "$f"; fi
    done
}
TOOLS="$(tools | sort -u)"
n="$(printf '%s\n' "$TOOLS" | grep -c .)"
[ "$n" -ge 5 ] && pass "setup: $n userspace tools found ($(echo $TOOLS))" ||
    { fail "setup: only $n tools found: $TOOLS"; ct_exit; }

# 1: installed by this rules file?
installed() { grep -qE "^[[:space:]]+install -m 0755 userspace/$1 +debian/cetrafs-tools/usr/sbin/" "$2"; }
# 2: a page, listed?
listed() { [ -f "$U/$1.8" ] && grep -qx "userspace/$1.8" "$2"; }
# 3: renders clean?
lints() { [ -z "$(LC_ALL=C.UTF-8 groff -man -ww -z "$1" 2>&1)" ]; }
# 4: the options a tool takes, one per line as the page writes them (\-z, \-\-live).
opts_of() {
    case "$1" in
    *.cetra)
        local src="$U/${1%.cetra}.c" g
        [ -f "$src" ] || return 0
        # getopt() or getopt_long(): its letters, then getopt_long's long
        # options ({"discard", no_argument, ...}). mkfs.cetra moved to
        # getopt_long for --discard and this matched getopt( alone, so
        # every mkfs option went unchecked ("all 0 options") until the
        # control below noticed.
        g="$(sed -n 's/.*getopt\(_long\)\{0,1\}([^"]*"\([^"]*\)".*/\2/p' "$src" | head -1)"
        [ -z "$g" ] || printf '%s\n' "$g" | tr -d ':' | fold -w1 | sed 's/^/\\-/'
        grep -o '{"[a-z][a-z-]*", *[a-z_]*_argument' "$src" | sed 's/{"\([^"]*\)".*/--\1/; s/-/\\-/g'
        grep -o 'strcmp(argv\[i\], "-[^"]*")' "$src" | sed 's/.*"\(.*\)")/\1/' | sort -u |
            while read -r o; do
                case " $INTERNAL_OPTS " in *" $o "*) continue ;; esac
                printf '%s\n' "$o" | sed 's/-/\\-/g'
            done
        ;;
    esac
}
# The OPTIONS section's entries: the line after each .TP, where an option
# is described (the synopsis names options too, but explains none).
entries() { awk '/^\.SH /{in_opts = ($2 == "OPTIONS")} in_opts && tp {print; tp = 0} in_opts && /^\.TP/{tp = 1}' "$1"; }
missing_opts() { # tool page -> the options with no entry under OPTIONS
    local o e
    e="$(entries "$2")"
    while read -r o; do
        [ -n "$o" ] || continue
        grep -qF -- "$o" <<<"$e" || printf '%s ' "$o"
    done < <(opts_of "$1")
}

for t in $TOOLS; do
    installed "$t" "$RULES" && pass "1: $t is installed into cetrafs-tools" ||
        fail "1: $t is not installed by debian/rules"
    listed "$t" "$LIST" && pass "2: $t has userspace/$t.8, listed for dh_installman" ||
        fail "2: $t has no page, or $LIST does not list it"
    [ -f "$U/$t.8" ] || continue
    if command -v groff >/dev/null 2>&1; then
        lints "$U/$t.8" && pass "3: $t.8 renders without warnings" ||
            fail "3: $t.8: $(LC_ALL=C.UTF-8 groff -man -ww -z "$U/$t.8" 2>&1 | head -3)"
    fi
    m="$(missing_opts "$t" "$U/$t.8")"
    k="$(opts_of "$t" | grep -c . || true)"
    [ -z "$m" ] && pass "4: $t.8 describes all $k options $t takes under OPTIONS" || fail "4: $t.8 has no OPTIONS entry for: $m"
done
while read -r p; do
    [ -n "$p" ] || continue
    [ -f "$ROOT/$p" ] || fail "2: $LIST lists $p, which does not exist"
done <"$LIST"

# --- controls: each check refuses its fault ---
T="$(mktemp -d)"
ct_track cmd "rm -rf '$T'"
grep -v 'userspace/caw-probe.cetra' "$RULES" >"$T/rules"
installed caw-probe.cetra "$T/rules" && fail "control 1: a rules file without caw-probe.cetra passed" ||
    pass "control 1: a rules file without a tool's install line is refused"
grep -v 'caw-probe' "$LIST" >"$T/list"
listed caw-probe.cetra "$T/list" && fail "control 2: a list without caw-probe.cetra.8 passed" ||
    pass "control 2: a page missing from the list is refused"
sed '/^\.BR \\-U /,/^changes it later\.$/d' "$U/mkfs.cetra.8" >"$T/mkfs.cetra.8"
m="$(missing_opts mkfs.cetra "$T/mkfs.cetra.8")"
[ "$m" = '\-U ' ] && pass "control 4: a page without -U is refused for exactly -U" ||
    fail "control 4: a page without -U gave missing '$m'"
if command -v groff >/dev/null 2>&1; then
    { cat "$U/defrag.cetra.8"; echo ".NOSUCHMACRO"; } >"$T/defrag.cetra.8"
    lints "$T/defrag.cetra.8" && fail "control 3: a page with an undefined macro rendered clean" ||
        pass "control 3: a page with an undefined macro is refused"
else
    skip "groff is not installed: the render checks did not run"
fi

# 5: the packaging check, on the tree and on one faulty copy per kind
CP="$ROOT/debian/check-packaging.sh"
out="$("$CP" 2>&1)" && pass "5: the package installs and describes everything userspace/ builds (debian/check-packaging.sh)" ||
    fail "5: debian/check-packaging.sh: $(echo "$out" | tr '\n' ' ')"
grep -v 'label.cetra' "$ROOT/debian/control" >"$T/control"
out="$("$CP" "$RULES" "$T/control" 2>&1)" && fail "control 5a: a control file without label.cetra passed" ||
    { [[ "$out" == *"label.cetra is installed but not named"* ]] &&
        pass "control 5a: a control file that does not name label.cetra is refused" ||
        fail "control 5a: refused, but not for label.cetra: $out"; }
grep -v 'userspace/cetrafs_id' "$RULES" >"$T/rules-noid"
out="$("$CP" "$T/rules-noid" "$ROOT/debian/control" 2>&1)" && fail "control 5b: a rules file not installing cetrafs_id passed" ||
    pass "control 5b: a rules file that does not install the udev helper (not a *.cetra) is refused"
grep -v '61-cetrafs.rules' "$RULES" >"$T/rules-norule"
out="$("$CP" "$T/rules-norule" "$ROOT/debian/control" 2>&1)" && fail "control 5c: a rules file not installing the udev rule passed" ||
    pass "control 5c: a rules file that does not install the udev rule is refused"
sed 's#userspace/label.cetra #userspace/lable.cetra #' "$RULES" >"$T/rules-typo"
out="$("$CP" "$T/rules-typo" "$ROOT/debian/control" 2>&1)" && fail "control 5d: a rules file installing a misspelt file passed" ||
    { [[ "$out" == *"lable.cetra, which is neither in the tree"* ]] &&
        pass "control 5d: a rules file installing a file that does not exist is refused" ||
        fail "control 5d: refused, but not for the misspelt file: $out"; }
ct_exit
