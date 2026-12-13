#!/bin/sh
# Multi-volume, selective extraction, add/remove, recovery records.
# sh tests/modify_test.sh build/hel-compress
BIN=$(realpath "$1")
T=$(mktemp -d /tmp/helc-mod-XXXXXX)
cd "$T" || exit 2
pass=0; fail=0
ok()  { pass=$((pass+1)); }
bad() { fail=$((fail+1)); echo "  FAIL: $1"; }
chk() { if eval "$2"; then ok; else bad "$1"; fi; }
avail() { "$BIN" formats | awk -v f="$1" '$1==f {print $3}'; }

mkdir -p src/sub src/docs; echo hello > src/a.txt; echo world > src/sub/b.txt; echo doc > src/docs/d.md
head -c 700000 /dev/urandom > src/rand.bin
seq 1 200000 > src/numbers.txt
printf s3cret > pw
echo extra > extra.txt; mkdir newdir; echo n > newdir/n.txt

# ---------- multi-volume ----------
"$BIN" compress -q src -o v.hc --split 200K
chk "split by --split makes parts" '[ -f v.hc.001 ] && [ -f v.hc.002 ] && [ ! -f v.hc ]'
chk "parts have the requested size" '[ "$(stat -c %s v.hc.001)" = 204800 ]'
chk "list reads a volume set" '"$BIN" list v.hc.001 | grep -q numbers.txt'
chk "test reads a volume set" '"$BIN" test -q v.hc.001'
chk "any part works as entry point" '"$BIN" test -q v.hc.002'
mkdir x1; "$BIN" extract -q v.hc.001 -C x1; chk "extract volume set" 'diff -r src x1/src >/dev/null'
"$BIN" join -q v.hc.001 -o joined.hc && chk "join" '"$BIN" test -q joined.hc'
cat v.hc.* | cmp -s - joined.hc && ok || bad "join equals cat"
rm v.hc.002; chk "missing part is detected" '! "$BIN" test -q v.hc.001 2>/dev/null'
"$BIN" compress -q -F zip src -o z.zip && "$BIN" split -q z.zip 100K && chk "split zip then extract" 'mkdir x2 && "$BIN" extract -q z.zip.001 -C x2 && diff -r src x2/src >/dev/null'
"$BIN" split -q z.zip 100K 2>/dev/null && bad "split overwrote parts" || ok
"$BIN" split -q -f z.zip 100K && ok || bad "split --force"
"$BIN" compress -q -e --password-file pw src -o ev.hc --split 150K 2>/dev/null
chk "encrypted volume set" '"$BIN" test -q --password-file pw ev.hc.001'

# ---------- selective extraction ----------
"$BIN" compress -q src -o s.hc
for f in s.hc; do
    rm -rf sel; mkdir sel
    "$BIN" extract -q s.hc -C sel -i 'src/sub' ; chk "only dir ($f)" '[ -f sel/src/sub/b.txt ] && [ ! -e sel/src/a.txt ] && [ ! -e sel/src/rand.bin ]'
    rm -rf sel; mkdir sel
    "$BIN" extract -q s.hc -C sel -i '*.md' -i 'src/a.txt'; chk "only globs ($f)" '[ -f sel/src/docs/d.md ] && [ -f sel/src/a.txt ] && [ ! -e sel/src/sub ]'
    chk "list with --only ($f)" '[ "$("$BIN" list s.hc -i src/sub | grep -c b.txt)" = 1 ] && ! "$BIN" list s.hc -i src/sub | grep -q numbers'
done
for fm in zip tar.zst 7z; do
    [ "$(avail $fm)" = yes ] || continue
    "$BIN" compress -q -F $fm src -o s.$fm
    rm -rf sel; mkdir sel
    "$BIN" extract -q s.$fm -C sel -i 'src/sub'; chk "only dir ($fm)" '[ -f sel/src/sub/b.txt ] && [ ! -e sel/src/a.txt ]'
done

# ---------- add / remove ----------
upd() { # format [enc-args...]
    fm=$1; shift
    a="u.$fm"
    case $fm in hc) in=src ;; *) in=src ;; esac
    rm -f "$a"
    rm -f "$a.hce"
    "$BIN" compress -q -F $fm $in -o "$a" "$@" 2>err || { bad "create $fm: $(head -1 err)"; return; }
    [ -f "$a.hce" ] && a="$a.hce"
    "$BIN" add -q "$a" extra.txt newdir "$@" 2>err || { bad "add $fm: $(head -1 err)"; return; }
    rm -rf ux; mkdir ux
    "$BIN" extract -q "$a" -C ux "$@" 2>err || { bad "extract after add $fm: $(head -1 err)"; return; }
    if [ -f ux/extra.txt ] && [ -f ux/newdir/n.txt ] && diff -r src ux/src >/dev/null; then ok; else bad "add content $fm"; fi
    echo changed > extra.txt
    "$BIN" add -q "$a" extra.txt "$@" 2>err || { bad "replace $fm: $(head -1 err)"; return; }
    rm -rf ux; mkdir ux; "$BIN" extract -q "$a" -C ux "$@"
    [ "$(cat ux/extra.txt)" = changed ] && ok || bad "replace content $fm"
    echo extra > extra.txt
    "$BIN" rm -q "$a" 'src/sub' extra.txt "$@" 2>err || { bad "rm $fm: $(head -1 err)"; return; }
    rm -rf ux; mkdir ux; "$BIN" extract -q "$a" -C ux "$@"
    if [ ! -e ux/src/sub ] && [ ! -e ux/extra.txt ] && [ -f ux/src/a.txt ] && [ -f ux/newdir/n.txt ]; then ok; else bad "rm content $fm"; fi
    "$BIN" rm -q "$a" 'no/such/path' "$@" 2>/dev/null && bad "rm of a missing path succeeded ($fm)" || ok
    "$BIN" test -q "$a" "$@" 2>/dev/null && ok || bad "test after update $fm"
}
for fm in hc zip tar.zst tar.xz 7z; do
    [ "$(avail $fm)" = yes ] || continue
    upd $fm
done
upd hc --password-file pw -e 2>/dev/null
upd zip --password-file pw -e 2>/dev/null
upd tar.zst --password-file pw -e 2>/dev/null
chk "add without password fails (encrypted)" '[ ! -f u.tar.zst.hce ] || ! "$BIN" add -q --no-prompt u.tar.zst.hce extra.txt 2>/dev/null'
"$BIN" compress -q -F gz extra.txt -o one.gz && "$BIN" add -q one.gz newdir 2>/dev/null && bad "add to gz accepted" || ok
"$BIN" add -q s.hc.001 extra.txt 2>/dev/null && bad "add to volume accepted" || ok
# failed update leaves the archive untouched
cp s.hc keep.hc; "$BIN" add -q keep.hc /no/such/file 2>/dev/null && bad "add of missing file accepted" || cmp -s s.hc keep.hc && ok || bad "failed add damaged the archive"
chk "no temp dirs left behind" '[ -z "$(ls -A | grep helc-upd)" ]'
# read-only extracted trees (iso/squashfs) must not break cleanup
if [ "$(avail squashfs)" = yes ]; then
    "$BIN" compress -q -F squashfs src -o r.squashfs && "$BIN" add -q r.squashfs extra.txt 2>err && "$BIN" list r.squashfs | grep -q extra.txt && ok || bad "update squashfs: $(head -1 err)"
    chk "no temp dirs after read-only tree" '[ -z "$(ls -A | grep helc-upd)" ]'
fi

# ---------- recovery records ----------
"$BIN" compress -q src -o r.hc --recovery 10
chk "--recovery writes the record" '[ -f r.hc.hcr ]'
chk "repair on an intact archive" '"$BIN" repair -q r.hc && cmp -s r.hc r.hc'
cp r.hc r.orig
size=$(stat -c %s r.hc)
# flip bytes in several places
for off in 100 50000 300000 $((size - 500)); do
    printf '\377\377\377\377' | dd of=r.hc bs=1 seek=$off conv=notrunc 2>/dev/null
done
chk "damage is detected" '! "$BIN" test -q --no-auto-repair r.hc 2>/dev/null'
"$BIN" test --no-auto-repair r.hc 2>&1 | grep -q "repair" && ok || bad "damaged archive hints at repair"
"$BIN" repair -q r.hc 2>err && cmp -s r.hc r.orig && ok || bad "repair bit flips: $(head -2 err)"
chk "repaired archive tests clean" '"$BIN" test -q r.hc'
# truncation
head -c $((size - 20000)) r.orig > r.hc
"$BIN" repair -q r.hc 2>err && cmp -s r.hc r.orig && ok || bad "repair truncation: $(head -2 err)"
# zeroed block
dd if=/dev/zero of=r.hc bs=1 seek=200000 count=9000 conv=notrunc 2>/dev/null
"$BIN" repair -q r.hc 2>err && cmp -s r.hc r.orig && ok || bad "repair zeroed block: $(head -2 err)"
# trailing junk
cp r.orig r.hc; echo junk >> r.hc
"$BIN" repair -q r.hc 2>err && cmp -s r.hc r.orig && ok || bad "repair trailing junk: $(head -2 err)"
# damaged first head of the record: the copy at the end is used
cp r.hc.hcr r.hcr.orig
printf '\377\377\377' | dd of=r.hc.hcr bs=1 seek=20 conv=notrunc 2>/dev/null
printf '\377\377\377\377' | dd of=r.hc bs=1 seek=1000 conv=notrunc 2>/dev/null
"$BIN" repair -q r.hc 2>err && cmp -s r.hc r.orig && ok || bad "repair with damaged record head: $(head -2 err)"
cp r.hcr.orig r.hc.hcr
# damaged parity shard + damaged data shard
printf '\377\377\377\377' | dd of=r.hc.hcr bs=1 seek=3000 conv=notrunc 2>/dev/null
printf '\377\377\377\377' | dd of=r.hc bs=1 seek=5000 conv=notrunc 2>/dev/null
"$BIN" repair -q r.hc 2>err && cmp -s r.hc r.orig && ok || bad "repair with damaged parity: $(head -2 err)"
cp r.hcr.orig r.hc.hcr
# too much damage must fail and leave the file alone
dd if=/dev/urandom of=r.hc bs=1 seek=0 count=$((size / 2)) conv=notrunc 2>/dev/null
cp r.hc r.broken
"$BIN" repair -q r.hc 2>/dev/null && bad "repair claimed success on hopeless damage" || cmp -s r.hc r.broken && ok || bad "failed repair modified the file"
# protect command, different percentages, tiny file
cp r.orig p.hc; "$BIN" protect -q p.hc --recovery 30 && ok || bad "protect 30"
echo tiny > tiny.txt; "$BIN" protect -q tiny.txt --recovery 50 && printf 'X' | dd of=tiny.txt bs=1 seek=2 conv=notrunc 2>/dev/null && "$BIN" repair -q tiny.txt && [ "$(cat tiny.txt)" = tiny ] && ok || bad "tiny file repair"
# recovery works for non-hc formats and encrypted wrappers
if [ "$(avail zip)" = yes ]; then
    "$BIN" compress -q -F zip src -o rz.zip --recovery 15; cp rz.zip rz.orig
    printf '\377\377\377\377\377\377' | dd of=rz.zip bs=1 seek=4000 conv=notrunc 2>/dev/null
    "$BIN" repair -q rz.zip && cmp -s rz.zip rz.orig && "$BIN" test -q rz.zip && ok || bad "zip repair"
fi
"$BIN" compress -q -e --password-file pw src -o re.hc --recovery 10; cp re.hc re.orig
printf '\377\377\377\377' | dd of=re.hc bs=1 seek=70000 conv=notrunc 2>/dev/null
"$BIN" repair -q re.hc && cmp -s re.hc re.orig && "$BIN" test -q --password-file pw re.hc && ok || bad "encrypted hc repair"
# update keeps the record fresh
cp r.orig r.hc && cp r.hcr.orig r.hc.hcr && "$BIN" add -q r.hc extra.txt && "$BIN" repair r.hc 2>&1 | grep -q "intact" && ok || bad "record refreshed after add"
# recovery with split: protect covers the whole file
"$BIN" compress -q src -o rs.hc --recovery 10 --split 100K
chk "recovery + split" '[ -f rs.hc.hcr ] && [ -f rs.hc.001 ]'

echo "modify: $pass passed, $fail failed"
cd /; chmod -R u+rwX "$T" 2>/dev/null; rm -rf "$T"
[ "$fail" -eq 0 ]
