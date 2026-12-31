#!/bin/sh
# picture_test.pz, los colores de una copia y las llamadas mal escritas.
# uso: run.sh <kintsugictl> <esta carpeta>
set -u
CTL=$1; SRC=$2
TMP=$(mktemp -d "${TMPDIR:-/tmp}/kintsugi-picture.XXXXXX")
trap 'rm -rf "$TMP"' EXIT
cp "$SRC"/*.pz "$SRC"/*.png "$SRC"/*.jpg "$TMP/"
timeout 40 "$CTL" "$TMP/picture_test.pz" > "$TMP/out" 2>&1; r=$?
cat "$TMP/out"
[ $r -eq 0 ] && grep -q '^ok ' "$TMP/out" && ! grep -qE '^FAIL|ERROR|❌' "$TMP/out" || exit 1
timeout 20 "$CTL" "$TMP/mistakes.pz" > "$TMP/out" 2>&1
while read -r want; do
    grep -qF -- "$want" "$TMP/out" || { echo "FAIL no message: $want"; cat "$TMP/out"; exit 1; }
done <<'W'
picture.resize: the second argument must be the path of a file
picture.resize: the first argument must be the path of a file
picture.resize: the name of the copy must end in .webp
picture.resize: width must be a number from 1 to 16383
picture.resize: unknown option "size"
end
W
