#!/bin/sh
# watch_test.pz y las llamadas mal escritas.
# uso: run.sh <kintsugictl> <esta carpeta>
set -u
CTL=$1; SRC=$2
TMP=$(mktemp -d "${TMPDIR:-/tmp}/kintsugi-watch.XXXXXX")
trap 'rm -rf "$TMP"' EXIT
cp "$SRC"/*.pz "$TMP/"
mkdir "$TMP/away"; echo 1 > "$TMP/away/target.txt"; ln -s away/target.txt "$TMP/link.txt"
timeout 40 "$CTL" "$TMP/watch_test.pz" > "$TMP/out" 2>&1; r=$?
cat "$TMP/out"
[ $r -eq 0 ] && grep -q '^ok ' "$TMP/out" && ! grep -qE '^FAIL|ERROR|❌' "$TMP/out" || exit 1
timeout 20 "$CTL" "$TMP/mistakes.pz" > "$TMP/out" 2>&1
while read -r want; do
    grep -qF -- "$want" "$TMP/out" || { echo "FAIL no message: $want"; cat "$TMP/out"; exit 1; }
done <<'W'
watch.changes: give a path, or a list of paths
watch.changes: give from 1 to 4096 paths
watch.changes: since must be a text of watch.now()
watch.changes: timeout must be a number from 0
watch.changes: unknown option "tiemout"
end
W
