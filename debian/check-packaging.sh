#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Does the Debian packaging ship everything userspace/ builds, and say so?
#
# usage: debian/check-packaging.sh [rules] [control] [userspace-Makefile]
#   (defaults: debian/rules, debian/control, userspace/Makefile)
# Exit 0 when every check holds; else one line per fault and exit 1.
#
# Run by `make deb` before it builds, and by make check
# (tests/image/package_manpages.sh, which also feeds it faulty copies to
# prove each check refuses its fault). It used to live inside `make deb`
# alone, where nothing but a package build ran it: a package built with
# dpkg-buildpackage directly skipped it, and label.cetra went out of
# debian/control's description unnoticed until the next `make deb`.
#
#   1. every program userspace/Makefile builds (each NAME = program
#      variable) is installed by debian/rules -- not only the *.cetra
#      tools: cetrafs_id, the udev helper, is one too;
#   2. every *.cetra tool, built or script, is named in debian/control's
#      description, as are the udev rule and its helper;
#   3. every udev rule in userspace/ is installed by debian/rules;
#   4. every file debian/rules installs from userspace/ exists in the
#      tree or is one the Makefile builds -- a misspelt name fails here,
#      not as a missing file in a package that was meant to have it.
set -uo pipefail
cd "$(dirname "$0")/.."
RULES="${1:-debian/rules}"
CONTROL="${2:-debian/control}"
UMAKE="${3:-userspace/Makefile}"
bad=0
say() { echo "check-packaging: $*"; bad=1; }

built="$(sed -n 's/^[A-Z][A-Z]* *= *\([A-Za-z0-9_][A-Za-z0-9_.-]*\)$/\1/p' "$UMAKE")"
scripts=""
for f in userspace/*.cetra; do
    [ "$(head -c2 "$f" 2>/dev/null | tr -d '\0')" = '#!' ] && scripts="$scripts $(basename "$f")"
done
rules_files="$(ls userspace/*.rules 2>/dev/null | xargs -n1 basename 2>/dev/null)"

[ -n "$built" ] || say "found no programs in $UMAKE (NAME = program lines) -- nothing could be checked"

for t in $built $scripts; do
    grep -q "userspace/$t\b" "$RULES" || say "userspace builds $t but $RULES does not install it"
done
for t in $rules_files; do
    grep -q "userspace/$t\b" "$RULES" || say "userspace/$t is a udev rule $RULES does not install"
done
for t in $(printf '%s\n' $built $scripts | grep '\.cetra$'); do
    grep -qw -- "$t" "$CONTROL" || say "$t is installed but not named in $CONTROL's description"
done
for t in $rules_files $(printf '%s\n' $built | grep -v '\.cetra$'); do
    grep -qw -- "$t" "$CONTROL" || say "$t is installed but not named in $CONTROL's description"
done
for f in $(grep -o 'userspace/[A-Za-z0-9_.-]*' "$RULES" | sort -u); do
    n="${f#userspace/}"
    [ -e "$f" ] || printf '%s\n' $built | grep -qx -- "$n" ||
        say "$RULES installs $f, which is neither in the tree nor built by $UMAKE"
done
exit $bad
