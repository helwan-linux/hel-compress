#!/bin/sh
# exclude patterns across the writers: hc, libarchive (tar.gz, zip), 7z, rar, squashfs
BIN=${1:-build/hel-compress}
BIN=$(readlink -f "$BIN")
T=$(mktemp -d /tmp/helc-excl-XXXXXX)
pass=0; fail=0
ok()  { pass=$((pass+1)); }
bad() { fail=$((fail+1)); echo "FAIL: $1"; }
chk() { if eval "$2"; then ok; else bad "$1"; fi; }
cd "$T" || exit 1
mkdir -p proj/src proj/node_modules/m proj/build proj/.git/x proj/docs/build
echo m > proj/main.c; echo o > proj/main.o; echo s > proj/src/a.c; echo o > proj/src/a.o
echo n > proj/node_modules/m/i.js; echo b > proj/build/out; echo g > proj/.git/x/h
echo d > proj/docs/build/keep.html; echo k > proj/keep.o; echo l > proj/app.log; echo "x" > proj/docs/note.txt
printf '*.log\nbuild/\n' > proj/.gitignore

names() { "$BIN" list "$1" 2>/dev/null | tr -s ' ' | tr '\t' ' '; }
has()  { names "$1" | grep -q -- "$2"; }

for fmt in hc tar.gz zip 7z squashfs rar; do
    case $fmt in
      7z) command -v 7z >/dev/null 2>&1 || command -v 7zz >/dev/null 2>&1 || { echo "skip $fmt"; continue; } ;;
      rar) command -v rar >/dev/null 2>&1 || { echo "skip $fmt"; continue; } ;;
      squashfs) command -v mksquashfs >/dev/null 2>&1 || { echo "skip $fmt"; continue; } ;;
    esac
    a="x.$fmt"
    "$BIN" compress -f -F $fmt -o "$a" --exclude '*.o' --exclude 'node_modules/' --exclude '/build' --exclude '!keep.o' --exclude-vcs proj >/dev/null 2>&1 \
        || "$BIN" compress -f --format $fmt -o "$a" --exclude '*.o' --exclude 'node_modules/' --exclude '/build' --exclude '!keep.o' --exclude-vcs proj >/dev/null 2>&1
    chk "$fmt: archive created" "[ -s $a ]"
    chk "$fmt: main.c kept" "has $a main.c"
    chk "$fmt: src/a.c kept" "has $a a.c"
    chk "$fmt: *.o excluded" "! has $a main.o && ! has $a a.o"
    chk "$fmt: node_modules excluded" "! has $a node_modules"
    chk "$fmt: .git excluded (vcs)" "! has $a '\.git'"
    chk "$fmt: docs/build kept (anchored /build)" "has $a keep.html"
    chk "$fmt: top build excluded" "! has $a 'build/out'"
    chk "$fmt: negation keeps keep.o" "has $a keep.o"
done

# gitignore + exclude-from
"$BIN" compress -f -F tar.gz -o g.tar.gz --gitignore --exclude-vcs proj >/dev/null 2>&1
chk "gitignore: app.log excluded" "! has g.tar.gz app.log"
chk "gitignore: build/ excluded everywhere" "! has g.tar.gz 'build/out' && ! has g.tar.gz keep.html"
chk "gitignore: main.c kept" "has g.tar.gz main.c"
printf '# comment\n\n*.c\ndocs\n' > ex.txt
"$BIN" compress -f -F hc -o f.hc --exclude-from ex.txt proj >/dev/null 2>&1
chk "exclude-from: *.c and docs gone" "! has f.hc main.c && ! has f.hc note.txt"
chk "exclude-from: others kept" "has f.hc app.log"
"$BIN" compress -f -F hc -o m.hc --exclude-from /nonexistent proj >/dev/null 2>&1
chk "missing exclude file is an error" "[ $? -ne 0 ] || [ ! -s m.hc ]"
"$BIN" compress -f -F hc -o t.hc --exclude '*.c' proj/main.c >/dev/null 2>&1
chk "explicit input file is never excluded" "has t.hc main.c"
"$BIN" test f.hc >/dev/null 2>&1; chk "excluded archive tests ok" "[ $? -eq 0 ]"

cd /; rm -rf "$T"
echo "exclude tests: $pass passed, $fail failed"
[ $fail -eq 0 ]
