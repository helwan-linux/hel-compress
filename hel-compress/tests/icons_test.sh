#!/bin/sh
# integration/hel-compress-icons against a fake theme tree.
SCRIPT=$(realpath "$1")
T=$(mktemp -d /tmp/helc-ico-XXXXXX)
pass=0; fail=0
ok() { pass=$((pass+1)); }
bad() { fail=$((fail+1)); echo "  FAIL: $1"; }
R=$T/icons
mkdir -p $R/hicolor/512x512/apps $R/Fake/48x48/mimetypes $R/Fake/scalable/mimetypes $R/Fake/symbolic/mimetypes $R/Mint/mimetypes/32
for s in 16 22 24 32 48 64 96 128 256 512; do mkdir -p $R/hicolor/${s}x${s}/apps; printf "png$s" > $R/hicolor/${s}x${s}/apps/hel-compress.png; done
head -c 100 /dev/urandom > $R/hicolor/512x512/apps/hel-compress.png
printf x > $R/Fake/48x48/mimetypes/package-x-generic.png; printf '<svg/>' > $R/Fake/scalable/mimetypes/package-x-generic.svg
printf x > $R/Fake/symbolic/mimetypes/package-x-generic-symbolic.svg; printf x > $R/Mint/mimetypes/32/package-x-generic.png
touch $R/Fake/index.theme $R/Mint/index.theme
printf '<mime-info><mime-type type="application/zip"/></mime-info>' > $T/x.xml
run() { ICON_ROOT=$R BACKUP=$T/bk XML=$T/x.xml ICON_ROOT_ALLOW_USER=1 sh "$SCRIPT" "$@"; }
run >/dev/null && ok || bad "apply"
[ "$(cat $R/Fake/48x48/mimetypes/hel-compress.png)" = png48 ] && ok || bad "48px icon"
[ "$(cat $R/Mint/mimetypes/32/hel-compress.png)" = png32 ] && ok || bad "category-first layout"
grep -q "<image" $R/Fake/scalable/mimetypes/hel-compress.svg && ok || bad "svg wrapper"
[ ! -e $R/Fake/symbolic/mimetypes/hel-compress.svg ] && ok || bad "symbolic dir untouched"
[ "$(cat $R/Fake/48x48/mimetypes/package-x-generic.png)" = x ] && ok || bad "theme files not modified"
[ ! -e $R/hicolor/48x48/mimetypes ] && ok || bad "hicolor untouched"
run | grep -q " 0 icon files" && ok || bad "idempotent"
run --restore
[ ! -e $R/Fake/48x48/mimetypes/hel-compress.png ] && [ ! -e $R/Mint/mimetypes/32/hel-compress.png ] && [ ! -d $T/bk ] && ok || bad "restore"
echo "icons: $pass passed, $fail failed"
rm -rf "$T"
[ "$fail" -eq 0 ]
