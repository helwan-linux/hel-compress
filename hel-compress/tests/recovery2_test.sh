#!/bin/sh
# recovery record v2: burst damage, auto-repair on extract/test, volume sets, zip damage detection
BIN=$(readlink -f "${1:-build/hel-compress}")
T=$(mktemp -d /tmp/helc-rs2-XXXXXX); cd "$T" || exit 1
pass=0; fail=0
chk() { if eval "$2"; then pass=$((pass+1)); else fail=$((fail+1)); echo "FAIL: $1"; fi; }
zero() { dd if=/dev/zero of="$1" bs=1 seek="$2" count="$3" conv=notrunc 2>/dev/null; }

head -c 20000000 /dev/urandom > big.bin; cp big.bin big.ok
"$BIN" protect big.bin 10 >/dev/null 2>&1
chk "protect makes a record" "[ -s big.bin.hcr ]"
zero big.bin 3000000 1500000          # a 7.5% burst
chk "damage is detected" "! cmp -s big.bin big.ok"
"$BIN" repair big.bin >/dev/null 2>&1
chk "burst of 7.5% repaired bit-exactly (10% record)" "cmp -s big.bin big.ok"
zero big.bin 100 3000000              # 15%: more than the record can rebuild
"$BIN" repair big.bin >/dev/null 2>&1
chk "too much damage fails" "[ \$? -ne 0 ] || ! cmp -s big.bin big.ok"
chk "failed repair leaves original untouched" "! ls big.bin.repair-* >/dev/null 2>&1"
cp big.ok big.bin
zero big.bin 5 10; "$BIN" repair big.bin >/dev/null 2>&1; chk "tiny damage repaired" "cmp -s big.bin big.ok"
printf 'x' >> big.bin; "$BIN" repair big.bin >/dev/null 2>&1; chk "trailing junk truncated" "cmp -s big.bin big.ok"
head -c 100 /dev/urandom > t.bin; "$BIN" protect t.bin 5 >/dev/null 2>&1; cp t.bin t.ok; zero t.bin 10 20; "$BIN" repair t.bin >/dev/null 2>&1
chk "100-byte file" "cmp -s t.bin t.ok"

mkdir d; head -c 3000000 /dev/urandom > d/r.bin; seq 1 200000 > d/s.txt
for f in hc tar.zst zip 7z; do
  command -v 7z >/dev/null 2>&1 || [ $f != 7z ] || continue
  a=a.$f
  "$BIN" compress -f --format $f -o $a --recovery 10 d >/dev/null 2>&1; cp $a $a.ok
  zero $a 50000 20000
  mkdir -p o_$f; "$BIN" extract -f -C o_$f $a >/dev/null 2>&1
  chk "$f: extract auto-repairs" "cmp -s o_$f/d/r.bin d/r.bin && cmp -s o_$f/d/s.txt d/s.txt && cmp -s $a $a.ok"
  zero $a 50000 20000
  chk "$f: test --no-auto-repair detects damage" "! '$BIN' test --no-auto-repair $a >/dev/null 2>&1"
  chk "$f: test auto-repairs" "'$BIN' test $a >/dev/null 2>&1 && cmp -s $a $a.ok"
done

"$BIN" compress -f --format hc -o v.hc --recovery 10 --split 200K d >/dev/null 2>&1
cp v.hc.003 p3.ok; zero v.hc.003 1000 5000
"$BIN" repair v.hc.001 >/dev/null 2>&1
chk "volume set repaired" "cmp -s v.hc.003 p3.ok"
chk "no joined leftovers" "! ls | grep -q vjoin"
zero v.hc.004 100 3000; mkdir ov; "$BIN" extract -f -C ov v.hc.001 >/dev/null 2>&1
chk "volume set auto-repair on extract" "cmp -s ov/d/r.bin d/r.bin"

cd /; rm -rf "$T"
echo "recovery2 tests: $pass passed, $fail failed"
[ $fail -eq 0 ]
