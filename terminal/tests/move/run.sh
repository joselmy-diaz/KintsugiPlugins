#!/bin/sh
# terminal.move: un proceso da sus sesiones a otro, que sigue con ellas aunque el primero ya no esté.
#   run.sh KINTSUGICTL
cd "$(dirname "$0")" || exit 1
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
NO_COLOR=1; export NO_COLOR
timeout 60 "$1" move.pz -- "$1" "$TMP/second" > "$TMP/first" 2> "$TMP/errors" || { echo "FAIL exit"; cat "$TMP/first" "$TMP/errors"; exit 1; }
i=0; while ! grep -q "^the other" "$TMP/second" 2> /dev/null && [ $i -lt 200 ]; do i=$((i + 1)); sleep 0.1; done
cat "$TMP/first" "$TMP/second" | grep -v "❌" > "$TMP/all"
diff move.txt "$TMP/all" && ! grep -h "Sanitizer\|runtime error" "$TMP/errors" "$TMP/all"
