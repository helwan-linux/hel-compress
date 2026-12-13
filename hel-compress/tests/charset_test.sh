#!/bin/sh
# Names stored in legacy code pages (zip without the UTF-8 flag).
BIN=$(realpath "$1")
command -v python3 >/dev/null || { echo "charset: skipped (no python3)"; exit 0; }
T=$(mktemp -d /tmp/helc-cs-XXXXXX); cd "$T" || exit 2
pass=0; fail=0
ok() { pass=$((pass+1)); }
bad() { fail=$((fail+1)); echo "  FAIL: $1"; }
python3 - <<'PY'
import zipfile, re, struct
def make(name, enc, names):
    class Z(zipfile.ZipInfo):
        def _encodeFilenameFlags(self):
            return self.filename.encode(enc), self.flag_bits
    with zipfile.ZipFile(name, 'w') as z:
        for n in names:
            zi = Z(n); zi.flag_bits = 0
            z.writestr(zi, "data of " + n)
    d = bytearray(open(name, 'rb').read())
    for pat, off in ((b'PK\x03\x04', 6), (b'PK\x01\x02', 8)):          # clear the UTF-8 flag like old tools
        for m in re.finditer(pat, bytes(d)):
            i = m.start() + off
            d[i:i+2] = struct.pack('<H', struct.unpack('<H', d[i:i+2])[0] & ~0x800)
    open(name, 'wb').write(d)
ar = ["الكتاب.txt", "ملفات/تقرير سنوي 2024.doc", "صورة.jpg"]
make("cp1256.zip", "cp1256", ar)
make("cp720.zip", "cp720", ar)
make("cp437.zip", "cp437", ["café.txt", "naïve/ça va.txt"])
make("cp1251.zip", "cp1251", ["Привет.txt", "Документы/отчёт.doc"])
PY
LANG=C.UTF-8
export LANG
for z in cp1256 cp720; do
    "$BIN" list $z.zip | grep -q "تقرير سنوي 2024.doc" && ok || bad "$z auto-detected"
    mkdir x-$z; "$BIN" extract -q $z.zip -C x-$z
    [ -f "x-$z/ملفات/تقرير سنوي 2024.doc" ] && [ "$(cat x-$z/الكتاب.txt)" = "data of الكتاب.txt" ] && ok || bad "$z extract names"
done
"$BIN" list cp437.zip | grep -q "café.txt" && "$BIN" list cp437.zip | grep -q "naïve/ça va.txt" && ok || bad "cp437 auto-detected"
"$BIN" list cp1251.zip | grep -q "Документы/отчёт.doc" && ok || bad "cp1251 auto-detected"
"$BIN" list --charset CP720 cp720.zip | grep -q "صورة.jpg" && ok || bad "--charset override"
"$BIN" list --charset CP437 cp720.zip | grep -q "صورة.jpg" && bad "wrong --charset should not give Arabic" || ok
"$BIN" test -q cp1256.zip && ok || bad "test legacy zip"
# UTF-8 archives are never touched
mkdir u; echo x > "u/ملف.txt"; "$BIN" compress -q -F zip u -o u.zip && "$BIN" list u.zip | grep -q "u/ملف.txt" && ok || bad "utf-8 zip untouched"
echo "charset: $pass passed, $fail failed"
cd /; rm -rf "$T"
[ "$fail" -eq 0 ]
