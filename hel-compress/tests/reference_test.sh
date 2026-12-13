#!/bin/sh
# conformance: the independent Python reader (tools/hc_reference.py, written from docs/FORMAT.md only)
# must decode what the C writer produces: every method, solid / non-solid, encrypted.
BIN=$(readlink -f "${1:-build/hel-compress}")
REF=$(readlink -f "${2:-tools/hc_reference.py}")
python3 -c "import zstandard, nacl" 2>/dev/null || { echo "reference tests: skipped (needs python zstandard + pynacl)"; exit 0; }
T=$(mktemp -d /tmp/helc-ref-XXXXXX); cd "$T" || exit 1
pass=0; fail=0
chk() { if eval "$2"; then pass=$((pass+1)); else fail=$((fail+1)); echo "FAIL: $1"; fi; }
mkdir -p src/sub/deep; seq 1 50000 > src/a.txt; head -c 300000 /dev/urandom > src/rnd.bin
echo hi > src/sub/deep/z.txt; ln -s a.txt src/link; : > src/empty; printf 'عربي' > "src/اسم عربي.txt"
for opts in "-a zstd" "-a deflate" "-a bzip2" "-a xz" "-a store" "-a zstd --no-solid" "-a zstd --chunk 4K" "-a zstd -l 19"; do
  "$BIN" compress -f -o t.hc $opts src >/dev/null 2>&1
  rm -rf out; mkdir out
  python3 "$REF" extract t.hc out
  chk "reference decodes [$opts]" "diff -r src out/src >/dev/null 2>&1 && [ \"\$(readlink out/src/link)\" = a.txt ]"
done
"$BIN" compress -f -o e.hc -e --password-file /dev/stdin src >/dev/null 2>&1 <<PW
correct horse
PW
rm -rf out; mkdir out
python3 "$REF" extract e.hc out -p "correct horse"
chk "reference decrypts an encrypted archive" "diff -r src out/src >/dev/null 2>&1"
chk "reference rejects a wrong password" "! python3 '$REF' list e.hc -p wrong >/dev/null 2>&1"
cp t.hc bad.hc; printf '\377' | dd of=bad.hc bs=1 seek=200 conv=notrunc 2>/dev/null
chk "reference rejects a flipped byte" "! python3 '$REF' list bad.hc >/dev/null 2>&1"
head -c 500 t.hc > trunc.hc
chk "reference rejects truncation" "! python3 '$REF' list trunc.hc >/dev/null 2>&1"
cd /; rm -rf "$T"
echo "reference tests: $pass passed, $fail failed"
[ $fail -eq 0 ]
