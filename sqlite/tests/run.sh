#!/bin/sh
# sqlite_test.pz, los permisos del archivo y las llamadas mal escritas.
# uso: run.sh <kintsugictl> <esta carpeta>
set -u
CTL=$1; SRC=$2
TMP=$(mktemp -d "${TMPDIR:-/tmp}/kintsugi-sqlite.XXXXXX")
trap 'rm -rf "$TMP"' EXIT
cp "$SRC"/*.pz "$TMP/"
timeout 40 "$CTL" "$TMP/sqlite_test.pz" > "$TMP/out" 2>&1; r=$?
cat "$TMP/out"
[ $r -eq 0 ] && grep -q '^ok ' "$TMP/out" && ! grep -qE '^FAIL|ERROR|❌' "$TMP/out" || exit 1
[ "$(stat -c %a "$TMP/a.db")" = 600 ] || { echo "FAIL others can read the database"; exit 1; }
[ ! -e "$TMP/a.db-wal" ] || { echo "FAIL it was not closed at the end"; exit 1; }
timeout 20 "$CTL" "$TMP/mistakes.pz" > "$TMP/out" 2>&1
while read -r want; do
    grep -qF -- "$want" "$TMP/out" || { echo "FAIL no message: $want"; cat "$TMP/out"; exit 1; }
done <<'W'
sqlite.open: the first argument must be the path of a file
sqlite.open: unknown option "mode"
none/a.db: No such file or directory
mistakes.pz: file is not a database
none.db: unable to open database file
sqlite.run: the second argument must be the SQL
the SQL has 3 parameters and 2 values came
with an object, the parameters of the SQL have a name
parameter 1: it must be a text
the parameters must be a list or an object
sqlite.run: the database is not open
sqlite.script: the database is not open
end
W
