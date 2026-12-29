#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# diff.sh WVDTEST DIR [ROUNDS] [SEED]: differencing images made by Windows (mkdiff.ps1): base.X, sub/child.X, sub/grand.X
# and what Windows reads, child.X.raw and grand.X.raw. Leaves DIR/sub/w.child.X and w.child.X.raw for mkdiff.ps1 -Judge.
test=$(realpath "$1"); cd "$2" || exit 1; rounds=${3:-300}; seed=${4:-1}; failed=0
run() { local what=$1 text; shift; if text=$("$@" 2>&1); then echo "ok   $what: $text"; else echo "FAIL $what: $(echo "$text" | head -8)"; failed=1; fi; }
for t in vhd vhdx; do
    for n in child grand; do
        run "$n.$t read" "$test" check sub/$n.$t $n.$t.raw
        run "$n.$t oom" "$test" oom sub/$n.$t
        run "$n.$t fuzz" "$test" fuzz sub/$n.$t $rounds $seed
        cp sub/$n.$t sub/w.$n.$t || { echo "FAIL $n.$t: preparation"; failed=1; continue; }
        before=$(sha256sum base.$t sub/child.$t | sha256sum)
        run "$n.$t write" "$test" write sub/w.$n.$t w.$n.$t.raw $rounds $seed
        run "$n.$t crash" "$test" crash sub/$n.$t sub/cut.$n.$t $((rounds / 4)) $seed
        [ "$before" = "$(sha256sum base.$t sub/child.$t | sha256sum)" ] || { echo "FAIL $n.$t: a parent changed"; failed=1; }
    done
    # Another disk where the parent should be: it must not be taken.
    x=$(mktemp -d x.XXXXXX) && mkdir $x/sub && cp sub/child.$t $x/sub/ &&
        qemu-img create -q -f $([ $t = vhd ] && echo vpc || echo vhdx) $x/base.$t 48M || { echo "FAIL child.$t with another parent: preparation"; failed=1; }
    run "child.$t with another parent" "$test" fail $x/sub/child.$t "parent image cannot be opened"
    [ -z "$x" ] || rm -rf "$x"
done
# A parent that was written to after its child was made, though its file did not get longer.
x=$(mktemp -d x.XXXXXX) && mkdir $x/sub && cp base.vhdx $x/ && cp sub/child.vhdx $x/sub/ || { echo "FAIL changed parent: preparation"; exit 1; }
run "child.vhdx before" "$test" check $x/sub/child.vhdx child.vhdx.raw
qemu-img convert -q -f vhdx -O raw base.vhdx $x/base.raw || { echo "FAIL changed parent: preparation"; failed=1; }
run "base.vhdx written in place" "$test" writefixed $x/base.vhdx $x/base.raw 20 $seed
run "child.vhdx with a changed parent" "$test" fail $x/sub/child.vhdx "parent image cannot be opened"
rm -rf "$x"
exit $failed
