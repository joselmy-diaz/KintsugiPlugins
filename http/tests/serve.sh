#!/bin/sh
# http.serve y los textos (http.escape...).
# uso: serve.sh <kintsugictl> <esta carpeta> <python3> [--slow: también los plazos largos]
set -u
CTL=$1; SRC=$2; PY=$3; shift 3
TMP=$(mktemp -d "${TMPDIR:-/tmp}/kintsugi-http-serve.XXXXXX")
trap 'rm -rf "$TMP"' EXIT
cp "$SRC"/*.pz "$TMP/"
timeout 30 "$CTL" "$TMP/text_test.pz" > "$TMP/out" 2>&1; r=$?
cat "$TMP/out"
[ $r -eq 0 ] && grep -q '^ok ' "$TMP/out" && ! grep -qE '^FAIL|ERROR' "$TMP/out" || exit 1
"$PY" "$SRC/serve.py" "$CTL" "$TMP" "$@"
