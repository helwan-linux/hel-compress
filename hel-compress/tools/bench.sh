#!/bin/sh
# bench.sh DIR - compare hel-compress with tar|xz and 7z on your own data and CPU
#   tools/bench.sh /usr/share/doc
BIN=${HEL_COMPRESS_BIN:-hel-compress}
DIR=${1:?usage: bench.sh DIR}
T=$(mktemp -d /tmp/helc-bench-XXXXXX)
size() { stat -c %s "$1"; }
run() { # label, command...
  label=$1; shift
  s=$(date +%s.%N); "$@" >/dev/null 2>&1; e=$(date +%s.%N)
  printf '%-34s %12s bytes  %6.1fs\n' "$label" "$(size "$OUT")" "$(echo "$e - $s" | bc)"
}
echo "input: $(du -sh "$DIR" | cut -f1)  cores: $(nproc)"
for spec in "hc zstd -l 3|hc|-a zstd -l 3" "hc zstd -l 15|hc|-a zstd -l 15" "hc xz|hc|-a xz --no-smart" "tar.zst|tar.zst|" "zip|zip|" ; do
  label=${spec%%|*}; rest=${spec#*|}; fmt=${rest%%|*}; opts=${rest#*|}
  OUT=$T/o.$fmt; rm -f "$OUT"
  # shellcheck disable=SC2086
  run "$label" "$BIN" compress -f --format "$fmt" -o "$OUT" $opts "$DIR"
done
OUT=$T/o.tar.xz; run "tar | xz -T0 -6" sh -c "tar -C '$(dirname "$DIR")' -cf - '$(basename "$DIR")' | xz -T0 -6 > '$OUT'"
if command -v 7z >/dev/null 2>&1; then OUT=$T/o.7z; rm -f "$OUT"; run "7z -mx5" 7z a -mx5 -bd "$OUT" "$DIR"; fi
echo "(kept in $T)"
