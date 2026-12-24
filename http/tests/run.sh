#!/bin/sh
# http_test.pz contra un servidor local (server.py), sin salir a la red.
# uso: run.sh <kintsugictl> <esta carpeta> <python3>
set -u
CTL=$1; SRC=$2; PY=$3
TMP=$(mktemp -d "${TMPDIR:-/tmp}/kintsugi-http.XXXXXX"); PID=
trap '[ -z "$PID" ] || kill "$PID" 2>/dev/null; rm -rf "$TMP"' EXIT
unset http_proxy https_proxy all_proxy HTTP_PROXY HTTPS_PROXY ALL_PROXY
"$PY" "$SRC/server.py" "$TMP/port" & PID=$!
n=0; while [ ! -f "$TMP/port" ] && [ $n -lt 100 ]; do sleep 0.05; n=$((n + 1)); done
[ -f "$TMP/port" ] || { echo "the test server did not start"; exit 1; }
cp "$SRC"/*.pz "$TMP/"
export HTTP_TEST="http://127.0.0.1:$(cat "$TMP/port")"
timeout 30 "$CTL" "$TMP/http_test.pz" > "$TMP/out" 2>&1; r=$?
cat "$TMP/out"
[ $r -eq 0 ] && grep -q '^ok ' "$TMP/out" && ! grep -qE '^FAIL|ERROR' "$TMP/out" || exit 1
[ -z "$(find "$TMP" -name '*.part')" ] || { echo "FAIL a partial file was left"; exit 1; }

# Llamadas mal escritas: null y un mensaje que lo dice.
timeout 30 "$CTL" "$TMP/mistakes.pz" > "$TMP/out" 2>&1
fails=0
while read -r want; do
    grep -qF -- "$want" "$TMP/out" || { echo "FAIL no message: $want"; fails=1; }
done <<'W'
http.get: unknown option "timout" (there are: headers, timeout, max_size, follow, method, body)
http.get: timeout must be a number from 0 to 86400
http.get: the header "X-A" is not valid
http.post: the body must be a text (for an object, to_json(object))
http.get: give the url
http.get: for a method or a body use http.request
http.query: list must be a text
results: []
W
[ $fails -eq 0 ] || cat "$TMP/out"
# Terminar con una petición a medias no se cuelga.
start=$(date +%s)
timeout 20 "$CTL" "$TMP/leave.pz" > "$TMP/out" 2>&1; r=$?
[ $r -eq 0 ] && [ $(($(date +%s) - start)) -lt 5 ] && ! grep -q Sanitizer "$TMP/out" || { echo "FAIL leaving with a request ($r)"; cat "$TMP/out"; fails=1; }
exit $fails
