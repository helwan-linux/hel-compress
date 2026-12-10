#!/bin/sh
# CLI end-to-end tests: sh tests/cli_test.sh build/hel-compress
BIN=$(realpath "$1")
T=$(mktemp -d /tmp/helc-cli-XXXXXX)
cd "$T" || exit 2
pass=0; fail=0
ok()   { pass=$((pass+1)); }
bad()  { fail=$((fail+1)); echo "  FAIL: $1"; }
expect_exit() { want=$1; shift; "$@" >/dev/null 2>&1; got=$?; [ "$got" = "$want" ] && ok || bad "exit $got (wanted $want): $*"; }
expect_ok()   { "$@" >/dev/null 2>&1 && ok || bad "$*"; }

mkdir -p src/sub; echo hello > src/a.txt; echo world > src/sub/b.txt
head -c 300000 /dev/urandom > src/rand.bin
printf 'esc' > "src/bad$(printf '\033[31m')name"

# basic cycle
expect_ok "$BIN" compress -q src -o out.hc
expect_ok "$BIN" test -q out.hc
expect_ok "$BIN" extract -q out.hc -C x1
diff -r src x1/src >/dev/null && ok || bad "extract differs"

# legacy-style positional output, other languages
expect_ok "$BIN" compress -q src legacy.hc
expect_ok "$BIN" ضغط -q src -o ar.hc
expect_ok "$BIN" 压缩 -q src -o zh.hc
expect_ok "$BIN" comprimir -q src -o es.hc
expect_ok "$BIN" فك -q ar.hc -C x2
diff -r src x2/src >/dev/null && ok || bad "arabic extract differs"
expect_ok "$BIN" اختبار -q ar.hc
expect_ok "$BIN" extract -q legacy.hc x3
[ -f x3/src/a.txt ] && ok || bad "positional dest"

# default output name
expect_ok "$BIN" compress -q src
[ -f src.hc ] && ok || bad "default output name"

# overwrite protection
expect_exit 1 "$BIN" compress -q src -o out.hc
expect_ok "$BIN" compress -q -f src -o out.hc

# every algorithm
for a in store zstd deflate bzip2 xz; do
  expect_ok "$BIN" compress -q -a $a -j 2 src -o a_$a.hc
  expect_ok "$BIN" test -q a_$a.hc
done
expect_exit 2 "$BIN" compress -q -a gzip src -o g.hc
expect_exit 2 "$BIN" compress -q -a nonsense src -o g.hc
expect_exit 2 "$BIN" frobnicate
expect_exit 2 "$BIN" compress -q --chunk-size abc src -o g.hc

# listing is safe for terminals
"$BIN" list out.hc > list.txt 2>&1
grep -q 'a.txt' list.txt && ok || bad "list shows names"
grep -q "$(printf '\033')" list.txt && bad "raw ESC reached the terminal" || ok
grep -q 'x1b' list.txt && ok || bad "ESC should be escaped"

# encryption
printf 'correct horse' > pw.txt
expect_ok "$BIN" compress -q -e --kdf interactive --password-file pw.txt src -o enc.hc
expect_exit 3 "$BIN" test -q --no-prompt enc.hc
expect_exit 1 "$BIN" compress -q -e --no-prompt src -o np.hc
printf 'wrong' > pw2.txt
expect_exit 3 "$BIN" test -q --password-file pw2.txt enc.hc
expect_ok "$BIN" test -q --password-file pw.txt enc.hc
printf 'correct horse\n' | "$BIN" extract -q --password-stdin enc.hc -C x4 && ok || bad "password-stdin"
diff -r src x4/src >/dev/null && ok || bad "encrypted extract differs"
HELC_PASSWORD='correct horse' "$BIN" test -q enc.hc && ok || bad "env password"
expect_exit 2 "$BIN" compress -e --password hunter2 src -o p.hc
grep -c 'hello' enc.hc | grep -q '^0$' && ok || bad "plaintext visible in encrypted archive"

# damaged archive
cp out.hc dmg.hc; printf '\377' | dd of=dmg.hc bs=1 seek=200 conv=notrunc 2>/dev/null
expect_exit 4 "$BIN" test -q dmg.hc
head -c 100 out.hc > cut.hc
expect_exit 4 "$BIN" test -q cut.hc
printf 'Helwan\n' > hn.txt
expect_exit 4 "$BIN" test -q hn.txt
expect_exit 4 "$BIN" extract -q hn.txt -C hn_out
expect_exit 1 "$BIN" test -q /nonexistent.hc

# foreign formats through the same command
tar czf f.tar.gz src; zip -qr f.zip src
expect_ok "$BIN" extract -q f.tar.gz -C x5
expect_ok "$BIN" extract -q f.zip -C x6
diff -r src x5/src >/dev/null && ok || bad "tar.gz extract differs"
diff -r src x6/src >/dev/null && ok || bad "zip extract differs"

# language switch and help
"$BIN" --lang ar --help | grep -q 'الاستخدام' && ok || bad "arabic help"
"$BIN" --help | grep -q 'Usage' && ok || bad "english help"
"$BIN" --version | grep -q 'hel-compress 2' && ok || bad "version"

cd / && rm -rf "$T"
echo "cli: $pass passed, $fail failed"
[ "$fail" = 0 ]
