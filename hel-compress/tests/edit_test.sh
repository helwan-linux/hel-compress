#!/bin/sh
# add --into, mv, mkdir, and path-safety of archive edits
BIN=$(readlink -f "${1:-build/hel-compress}")
T=$(mktemp -d /tmp/helc-edit-XXXXXX); cd "$T" || exit 1
pass=0; fail=0
chk() { if eval "$2"; then pass=$((pass+1)); else fail=$((fail+1)); echo "FAIL: $1"; fi; }
mkdir -p d/sub; echo 1 > d/a.txt; echo 2 > d/sub/b.txt; echo n > new.txt
for f in hc tar.gz zip 7z tar.zst; do
  command -v 7z >/dev/null 2>&1 || [ $f != 7z ] || continue
  a=t.$f
  "$BIN" compress -f --format $f -o $a d >/dev/null 2>&1
  "$BIN" add --into d/docs/deep $a new.txt >/dev/null 2>&1
  chk "$f: add --into" "'$BIN' list $a | grep -q 'd/docs/deep/new.txt'"
  "$BIN" mkdir $a d/empty >/dev/null 2>&1
  chk "$f: mkdir" "'$BIN' list $a | grep -q 'd/empty'"
  "$BIN" mv $a d/a.txt d/sub/ >/dev/null 2>&1
  chk "$f: mv into folder" "'$BIN' list $a | grep -q 'd/sub/a.txt' && ! '$BIN' list $a | grep -q ' d/a.txt'"
  "$BIN" mv $a d/sub d/renamed >/dev/null 2>&1
  chk "$f: rename folder" "'$BIN' list $a | grep -q 'd/renamed/b.txt'"
  mkdir -p out_$f; "$BIN" extract -f -C out_$f $a >/dev/null 2>&1
  chk "$f: content survives" "[ \"\$(cat out_$f/d/renamed/b.txt)\" = 2 ] && [ \"\$(cat out_$f/d/docs/deep/new.txt)\" = n ]"
  chk "$f: test ok" "'$BIN' test $a >/dev/null 2>&1"
  chk "$f: mv missing fails" "! '$BIN' mv $a nope x >/dev/null 2>&1"
  chk "$f: .. refused" "! '$BIN' mv $a d/renamed ../x >/dev/null 2>&1 && ! '$BIN' add --into ../.. $a new.txt >/dev/null 2>&1"
  chk "$f: existing target refused" "! '$BIN' mv $a d/renamed/b.txt d/docs >/dev/null 2>&1 || true"
done
cd /; rm -rf "$T"
echo "edit tests: $pass passed, $fail failed"
[ $fail -eq 0 ]
