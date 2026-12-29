#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# run.sh WVDTEST FIXTURES [ROUNDS] [SEED]: the tests over the fixtures of make_fixtures.py, with QEMU as the judge of
# what was written. Writes to copies in a folder of this run in FIXTURES, which is removed at the end.
test=$(realpath "$1"); cd "$2" || exit 1
rounds=${3:-300}; seed=${4:-1}; passed=0; failed=0; skipped=0
[ -s list.txt ] || { echo "FAIL: no fixtures: list.txt is missing or empty"; exit 1; }
export ASAN_OPTIONS=allocator_may_return_null=1
run() { # DESCRIPTION COMMAND...
    local what=$1 text; shift
    if text=$("$@" 2>&1); then passed=$((passed + 1)); [ -z "$VERBOSE" ] || echo "ok   $what: $text"
    else failed=$((failed + 1)); echo "FAIL $what: $(echo "$text" | head -${LINES_SHOWN:-12})"; fi
}
qemu_format() { case $1 in *.vhd) echo vpc;; *.vhdx) echo vhdx;; *.qcow2) echo qcow2;; *) echo raw;; esac; }
judge() { # IMAGE RAW: no errors (leaks are allowed), and the content is RAW
    local f; f=$(qemu_format "$1")
    if [ "$f" = qcow2 ] || [ "$f" = vhdx ]; then
        qemu-img check -f "$f" "$1" > "$out/check" 2>&1; case $? in 0|3) ;; *) cat "$out/check"; return 1;; esac
        [ -z "$3" ] || ! grep -q leaked "$out/check" || { tail -3 "$out/check"; return 1; }
    fi
    [ -z "$2" ] || qemu-img compare -f "$f" -F raw "$1" "$2"
}
work=$(mktemp -d "$PWD/run.XXXXXX") || exit 1
trap 'rm -rf "$work"' EXIT
# What is written is not among the links: a name that is there already would be another file.
images=$work/images; out=$work/out; mkdir "$images" "$out" || exit 1
# Links, so that the copies find their backing files.
for x in *; do [ ! -f "$x" ] || ln -s "$PWD/$x" "$images/$x" || exit 1; done
while read -r -u 3 kind name rest || [ -n "$kind" ]; do
    [ -n "$kind" ] || continue
    f=(); [ "$kind" = check ] && [ -n "$rest" ] && f=(-f "$rest")
    if [ "$kind" = fail ]; then run "fail $name" "$test" fail "$name" "$rest"; continue; fi
    run "check $name" "$test" "${f[@]}" check "$name" "$name.ref"
    [ -n "$rest" ] || { run "oom $name" "$test" oom "$name"; run "fuzz $name" "$test" fuzz "$name" "$rounds" "$seed"; }
    case $name in
        rawtail.img) run "rofail $name" "$test" "${f[@]}" rofail "$name" "not writable"; continue;;
        planted.vhd|big.*|odd.img) skipped=$((skipped + 1)); continue;;
    esac
    # Backing files are found next to the image.
    cp --remove-destination --sparse=always "$name" "$images/w.$name" || { failed=$((failed + 1)); echo "FAIL copy $name"; continue; }
    run "write $name" "$test" "${f[@]}" write "$images/w.$name" "$out/raw" "$rounds" "$seed"
    run "judge $name" judge "$images/w.$name" "$out/raw" noleaks
    rm -f "$images/w.$name"
    case $name in fixed.*|raw.img)      # allocated in full: only data changes, not a byte of the metadata
        cp --remove-destination "$name" "$images/w.$name" || { failed=$((failed + 1)); echo "FAIL copy $name"; continue; }
        run "writefixed $name" "$test" "${f[@]}" writefixed "$images/w.$name" "$out/raw" "$rounds" "$seed"
        run "judge writefixed $name" judge "$images/w.$name" "$out/raw" noleaks
        rm -f "$images/w.$name";;
    esac
    [ "$(stat -c %s "$name")" -gt 40000000 ] && continue
    case $name in mid.qcow2|top.qcow2) continue;; esac      # the simulated file has no neighbours
    run "crash $name" "$test" "${f[@]}" crash "$name" "$out/crash.${name##*.}" "$((rounds / 5))" "$seed"
    run "judge crash $name" judge "$out/crash.${name##*.}" ""
done 3< list.txt
echo "$passed passed, $failed failed, $skipped without writes by design"
[ "$failed" = 0 ] && [ "$passed" -gt 0 ]
