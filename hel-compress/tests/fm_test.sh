#!/bin/sh
# Tests for integration/hel-fm-action with stubbed notify-send / hel-gui.
BIN=$(realpath "$1"); ACT=$(realpath "$2")
T=$(mktemp -d /tmp/helc-fm-XXXXXX); cd "$T" || exit 2
pass=0; fail=0
ok() { pass=$((pass+1)); }; bad() { fail=$((fail+1)); echo "  FAIL: $1"; }

mkdir stubs
printf '#!/bin/sh\nshift; shift; printf "%%s\\n" "$*" >> "%s/notes.log"\n' "$T" > stubs/notify-send   # notify-send -i ICON -- TITLE BODY
printf '#!/bin/sh\nprintf "%%s\\n" "$*" >> "%s/gui.log"\n' "$T" > stubs/hel-gui
chmod +x stubs/*
export PATH="$T/stubs:$PATH" HEL_COMPRESS_BIN="$BIN" HEL_GUI_BIN="$T/stubs/hel-gui"

mkdir -p "src dir/it's \"odd\" \$(touch PWNED)"
echo hello > "src dir/it's \"odd\" \$(touch PWNED)/a b.txt"
echo top > 'src dir/top file.txt'

# compress-quick: single item -> <name>.hc next to it, never overwrites
sh "$ACT" compress-quick "$T/src dir/top file.txt"
[ -f "src dir/top file.txt.hc" ] && ok || bad "quick archive created"
sh "$ACT" compress-quick "$T/src dir/top file.txt"
[ -f "src dir/top file.txt (2).hc" ] && ok || bad "second run picks a free name"

# several items -> archive.hc, hostile directory name
sh "$ACT" compress-quick "$T/src dir/it's \"odd\" \$(touch PWNED)" "$T/src dir/top file.txt"
[ -f "src dir/archive.hc" ] && ok || bad "multi-item archive"
[ ! -e PWNED ] && [ ! -e "$T/src dir/PWNED" ] && ok || bad "command injection through file name"

# extract-here / extract-folder
mkdir out1 && cp "src dir/archive.hc" "out1/my archive.hc"
sh "$ACT" extract-here "$T/out1/my archive.hc"
[ -f "out1/top file.txt" ] && ok || bad "extract-here"
sh "$ACT" extract-folder "$T/out1/my archive.hc"
[ -f "out1/my archive/top file.txt" ] && ok || bad "extract-folder"
sh "$ACT" extract-folder "$T/out1/my archive.hc"
[ -f "out1/my archive (2)/top file.txt" ] && ok || bad "extract-folder never merges into an existing folder"
[ ! -e PWNED ] && ok || bad "injection on extract"

# encrypted archive -> handed to the GUI
printf 'pw' > pw.txt
"$BIN" compress -q -e --kdf interactive --password-file pw.txt "src dir/top file.txt" -o "out1/secret.hc"
: > gui.log
sh "$ACT" extract-here "$T/out1/secret.hc"; sleep 1
grep -q 'secret.hc' gui.log && ok || bad "encrypted archive opens the GUI"

# failure is reported, not silent
echo junk > out1/broken.hc
: > notes.log
sh "$ACT" extract-here "$T/out1/broken.hc"
[ -s notes.log ] && ok || bad "failure notification"

# GUI mode forwards to hel-gui --compress
: > gui.log
sh "$ACT" compress-gui "$T/out1/x.zip" "$T/src dir"
grep -q -- '--compress' gui.log && ok || bad "compress-gui flag"

sh "$ACT" bogus a >/dev/null 2>&1; [ $? -eq 2 ] && ok || bad "unknown mode exit code"
cd / && rm -rf "$T"
echo "file-manager: $pass passed, $fail failed"; [ "$fail" = 0 ]
