#!/bin/sh
# pick con un zenity de mentira: nunca abre un diálogo de verdad.
# uso: run.sh <kintsugictl> <esta carpeta>
set -u
CTL=$1; SRC=$2
TMP=$(mktemp -d "${TMPDIR:-/tmp}/kintsugi-pick.XXXXXX")
trap 'rm -rf "$TMP"' EXIT
fails=0
fail() { echo "FAIL $1"; cat "$TMP/out"; fails=1; }
mkdir "$TMP/bin"
cat > "$TMP/bin/zenity" <<'Z'
#!/bin/sh
echo "$*" >> "$PICK_DIR/calls"
case "$ANSWER" in
    cancel) exit 1 ;;
    wait) echo $$ > "$PICK_DIR/pid"; exec sleep 60 ;;
esac
case "$*" in
    *--save*) echo "$PICK_DIR/copy.txt" ;;
    *--multiple*) printf '%s\n' "$PICK_DIR/a b.txt" "$PICK_DIR/two.md" "$PICK_DIR/gone" ;;
    *) echo "$PICK_DIR/a b.txt" ;;
esac
Z
chmod +x "$TMP/bin/zenity"
export PATH="$TMP/bin:$PATH" PICK_DIR="$TMP" ANSWER=
printf 'hola' > "$TMP/a b.txt"; printf '2' > "$TMP/two.md"

timeout 20 "$CTL" "$SRC/pick_test.pz" > "$TMP/out" 2>&1
printf '%s\n' 'a b.txt 4' 'hola' 'aG9sYQ== b2w= true' '2 a b.txt,two.md' 'saved true' > "$TMP/want"
cmp -s "$TMP/out" "$TMP/want" || fail "choosing"
[ "$(cat "$TMP/copy.txt")" = "saved ñ" ] || fail "what was saved"
grep -q -- '--title=A file --file-filter=\*.txt \*.md' "$TMP/calls" || { cat "$TMP/calls"; fail "the options of the dialog"; }

ANSWER=cancel timeout 20 "$CTL" "$SRC/pick_test.pz" > "$TMP/out" 2>&1
printf '%s\n' '' '0 ' 'saved false' > "$TMP/want"
cmp -s "$TMP/out" "$TMP/want" || fail "choosing nothing"

timeout 20 "$CTL" "$SRC/mistakes.pz" > "$TMP/out" 2>&1
while read -r want; do grep -qF -- "$want" "$TMP/out" || fail "no message: $want"; done <<'W'
pick.file: types must be a list of extensions
pick.file: unknown option "typo" (there are: title, types)
pick.text: give a file from pick.file or pick.files
pick.base64: could not read /nothing/here
pick.save: give a name for the file, without folders
pick.save: give the text to save
W

# Terminar con el diálogo abierto lo cierra.
rm -f "$TMP/pid"
ANSWER=wait timeout 20 "$CTL" "$SRC/leave.pz" > "$TMP/out" 2>&1 || fail "leaving with the dialog open"
[ ! -f "$TMP/pid" ] || ! kill -0 "$(cat "$TMP/pid")" 2>/dev/null || fail "the dialog is still open"
grep -q Sanitizer "$TMP/out" && fail "sanitizer"

# Sin ningún programa de diálogos.
mkdir "$TMP/none"
PATH="$TMP/none" "$CTL" "$SRC/leave.pz" > "$TMP/out" 2>&1
grep -q "there is no file dialog" "$TMP/out" || fail "no message without a dialog"
exit $fails
