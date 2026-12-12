#!/bin/sh
# Round-trips every creatable format and every encryption method.
# sh tests/formats_test.sh build/hel-compress
BIN=$(realpath "$1")
T=$(mktemp -d /tmp/helc-fmt-XXXXXX)
cd "$T" || exit 2
pass=0; fail=0; skip=0
ok()  { pass=$((pass+1)); }
bad() { fail=$((fail+1)); echo "  FAIL: $1"; }

mkdir -p src/sub; echo hello > src/a.txt; echo world > src/sub/b.txt
head -c 150000 /dev/urandom > src/rand.bin; ln -s a.txt src/link
printf x > "src/$(printf '\330\263\330\271\331\212\330\257').txt"      # Arabic file name
echo single > single.txt
printf s3cret > pw; printf wrong > bad

avail() { "$BIN" formats | awk -v f="$1" '$1==f {print $3}'; }

for f in $("$BIN" formats | awk 'NR>1 && NF>=3 && $3=="yes" {print $1}'); do
    case $f in
    shar) continue ;;                                  # a shell script: not readable by design
    gz|bz2|xz|lzma|zst|lz4|lz|lzo|Z|lrz|br) in=single.txt ;;
    ar) mkdir -p flat; echo a > flat/a.txt; in=flat/a.txt ;;
    *) in=src ;;
    esac
    chmod -R u+rwX x 2>/dev/null; rm -rf x; mkdir x
    if ! "$BIN" compress -q -F "$f" $in -o "o.$f" 2>err; then bad "create $f: $(head -2 err | tr '\n' ' ')"; continue; fi
    if ! "$BIN" extract -q "o.$f" -C x 2>err; then bad "extract $f: $(head -2 err | tr '\n' ' ')"; continue; fi
    case $in in
    src) diff -r src x/src >/dev/null 2>&1 && ok || bad "content differs: $f" ;;
    flat/a.txt) [ -f x/a.txt ] && ok || bad "content differs: $f" ;;
    *) [ -n "$(ls x)" ] && cmp -s single.txt "x/$(ls x)" && ok || bad "content differs: $f" ;;
    esac
done

# format inferred from the output name; default name uses the format's extension
"$BIN" compress -q src -o auto.tar.zst && "$BIN" list auto.tar.zst >/dev/null && ok || bad "infer tar.zst"
"$BIN" compress -q -F zip single.txt && [ -f single.txt.zip ] && ok || bad "default name zip"
"$BIN" compress -q -F gz -a zstd single.txt -o x.gz 2>/dev/null && bad "-a on fixed-codec format accepted" || ok
"$BIN" compress -q -F gz src -o dir.gz 2>/dev/null && bad "gz accepted a directory" || ok

# encryption
enc() { # label, expected-file, args...
    label=$1; want=$2; shift 2
    "$BIN" compress -q -e --password-file pw "$@" src 2>err || { bad "$label create: $(head -2 err | tr '\n' ' ')"; return; }
    [ -f "$want" ] || { bad "$label: expected $want"; return; }
    chmod -R u+rwX x 2>/dev/null; rm -rf x; mkdir x
    "$BIN" extract -q --password-file pw "$want" -C x 2>err || { bad "$label extract: $(head -2 err | tr '\n' ' ')"; return; }
    diff -r src x/src >/dev/null 2>&1 || { bad "$label content differs"; return; }
    "$BIN" extract -q --no-prompt --password-file bad "$want" -C y 2>/dev/null; [ $? -eq 3 ] || { bad "$label accepted a wrong password"; return; }
    "$BIN" extract -q --no-prompt "$want" -C y 2>/dev/null; [ $? -eq 3 ] || { bad "$label opened without a password"; return; }
    ok
}
enc "hc" e0.hc -o e0.hc
enc "zip aes256" e1.zip -o e1.zip
enc "zip aes128" e2.zip -o e2.zip --encryption aes128
enc "zip zipcrypt" e3.zip -o e3.zip --encryption zipcrypt
enc "tar.zst seal" e4.tar.zst.hce -o e4.tar.zst
enc "iso seal" e5.iso.hce -o e5.iso
if [ "$(avail 7z)" = yes ] && command -v 7z >/dev/null; then enc "7z aes" e6.7z -o e6.7z; else skip=$((skip+1)); fi
if command -v rar >/dev/null && command -v unrar >/dev/null; then enc "rar aes" e7.rar -o e7.rar; else skip=$((skip+1)); fi
if command -v gpg >/dev/null; then enc "tar.xz gpg" e8.tar.xz.gpg -o e8.tar.xz --encryption gpg; else skip=$((skip+1)); fi

# a flipped bit / truncation in a sealed file is detected
cp e4.tar.zst.hce t.hce; printf '\377' | dd of=t.hce bs=1 seek=3000 conv=notrunc 2>/dev/null
"$BIN" extract -q --no-prompt --password-file pw t.hce -C z 2>/dev/null && bad "tampered .hce accepted" || ok
head -c 2000 e4.tar.zst.hce > tr.hce
"$BIN" extract -q --no-prompt --password-file pw tr.hce -C z 2>/dev/null && bad "truncated .hce accepted" || ok

echo "formats: $pass passed, $fail failed, $skip skipped"
chmod -R u+rwX "$T" 2>/dev/null; rm -rf "$T"
[ "$fail" = 0 ]
