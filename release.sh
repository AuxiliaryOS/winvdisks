#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# release.sh OUT [BUILD]: collect what a delivery needs. OUT is a new folder outside the project: the sources as
# an archive, the licence texts, and with BUILD (the -Out folder of build.ps1) the drivers and the tool. Nothing is built or signed.
# It refuses sources that differ from the last commit or from the pinned submodules, and (when BUILD or fs/arm64 is present) writers that do not match them.
set -e -o pipefail
fail() { echo "release.sh: $*" >&2; exit 1; }
[ $# -ge 1 ] && [ $# -le 2 ] && [ ! -e "$1" ] || { echo "usage: release.sh NEW-FOLDER [BUILD-FOLDER]"; exit 2; }
out=$(realpath -m "$1"); build=${2:+$(realpath "$2")}
cd "$(dirname "$0")"
case $out/ in "$PWD"/*) fail "$out is inside the project";; esac
compiled="external/winufs external/zlib external/zstd"
paths=".gitattributes .gitignore .gitmodules .github LICENSE LICENSES README.md README.zh.md build.ps1 release.sh core include drivers tools fs tests external"
set -f
commit=$(git rev-parse --verify -q HEAD) || fail "nothing is committed"
git diff --quiet HEAD -- $paths || fail "files differ from the last commit"
[ -z "$(git ls-files --others --exclude-standard -- $paths)" ] || fail "there are files that git does not know"
if [ -n "$build" ] || [ -d fs/arm64 ]; then
    bash fs/mkkm.sh -c || fail "build the writers again, see fs/mkkm.sh"
fi

tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
src=$tmp/winvdisks; mkdir "$src"
echo "winvdisks $commit" > "$src/COMMITS"
# Gitlinks show up as folders: they are done below.
git ls-files -s -- $paths | awk '$1 != "160000"' | cut -f2- > "$tmp/list"
xargs -d '\n' cp -P --parents -t "$src" < "$tmp/list"
for m in $compiled; do
    pin=$(git ls-files -s -- "$m" | awk '$1 == "160000" {print $2}')
    [ -n "$pin" ] || continue    # plain files of the project: already copied
    [ -e "$m/.git" ] || fail "$m is not checked out: git submodule update --init $m"
    [ "$(git -C "$m" rev-parse HEAD)" = "$pin" ] || fail "$m is not at the pinned commit $pin"
    [ -z "$(git -C "$m" status --porcelain)" ] || fail "$m has changes"
    mkdir -p "$src/$m"
    git -C "$m" ls-files | (cd "$m" && xargs -d '\n' cp -P --parents -t "$src/$m")
    echo "$m $pin" >> "$src/COMMITS"
done

mkdir "$tmp/out" "$tmp/out/licenses"
l=$tmp/out/licenses
tar -C "$tmp" --sort=name --owner=0 --group=0 --numeric-owner -czf "$tmp/out/winvdisks-source.tar.gz" winvdisks
cp LICENSE "$l/winvdisks-LICENSE"
cp LICENSES/MIT.txt "$l/MIT.txt"
cp external/winufs/LICENSE "$l/winufs-LICENSE"
cp external/zlib/LICENSE "$l/zlib-LICENSE"
cp external/zstd/LICENSE "$l/zstd-LICENSE"
cp external/zstd/COPYING "$l/GPL-2.0.txt"      # the full text, word for word
cp fs/f2/utf8data.md "$l/unicode-data.md"
# Copyright lines of what is compiled
grep -rIE 'Copyright( \([cC]\)| \(C\))? [0-9]{4}' core drivers fs/e4 fs/f2 fs/shim external/winufs/src external/winufs/include |
    sed -E 's/^([^:]*):[ \t/*#;]*/\1: /' | LC_ALL=C sort > "$l/COPYRIGHTS.txt"

if [ -n "$build" ]; then
    mkdir "$tmp/out/bin"
    for f in winvdisks.sys winvdisks.inf wvdctl.exe wvdufs.sys wvdufs.inf wvdhide.sys wvdhide.inf; do
        [ -s "$build/$f" ] || fail "no $build/$f, or it is empty"
        cp "$build/$f" "$tmp/out/bin/"
    done
    signed=0
    for d in winvdisks wvdufs wvdhide; do
        cmp -s <(tr -d '\r' < "$build/$d.inf") <(tr -d '\r' < "drivers/$d/$d.inf") || fail "$d.inf of the build is not the one of these sources"
        # build.ps1 makes no catalogs, signing does. A catalog has the sum of the INF in it.
        [ -s "$build/$d.cat" ] || continue
        python3 -I -c '
import hashlib, sys
inf, cat = (open(f, "rb").read() for f in sys.argv[1:])
sys.exit(not any(hashlib.new(a, inf).digest() in cat for a in ("sha1", "sha256")))' "$build/$d.inf" "$build/$d.cat" || fail "$d.cat was made for another $d.inf"
        cp "$build/$d.cat" "$tmp/out/bin/"; signed=$((signed + 1))
    done
    [ $signed = 3 ] || { [ $signed = 0 ] || fail "not all drivers have a catalog"
        echo "NOT SIGNED: this is not for installing" | tee "$tmp/out/bin/NOT-SIGNED.txt"; }
fi
(cd "$tmp/out" && find . -type f ! -name SHA256SUMS | LC_ALL=C sort | xargs -d '\n' sha256sum > SHA256SUMS)
cp -r "$tmp/out" "$out"
echo "collected in $out"
