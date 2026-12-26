#!/bin/sh
# process_test.pz, las llamadas mal escritas y que no quede nada vivo al terminar.
# uso: run.sh <kintsugictl> <esta carpeta>
set -u
CTL=$1; SRC=$2
TMP=$(mktemp -d "${TMPDIR:-/tmp}/kintsugi-process.XXXXXX"); TMP=$(cd "$TMP" && pwd -P)
trap 'rm -rf "$TMP"' EXIT
cp "$SRC"/*.pz "$SRC/helper.sh" "$TMP/"
mkdir "$TMP/inside" "$TMP/bin"
echo text > "$TMP/plain.txt"
printf '#!/bin/sh\necho mine\n' > "$TMP/bin/mine"; chmod +x "$TMP/bin/mine"
export PROCESS_TEST="$TMP" PROCESS_DROP=dropped PROCESS_KEEP=kept
fails=0
problem() { echo "FAIL $1"; fails=1; }

timeout 150 "$CTL" "$TMP/process_test.pz" > "$TMP/out" 2> "$TMP/err"; r=$?
cat "$TMP/out"
[ $r -eq 0 ] && grep -q '^ok ' "$TMP/out" && ! grep -qE '^FAIL|ERROR' "$TMP/out" "$TMP/err" || { problem "process_test.pz ($r)"; head -c 4000 "$TMP/err"; }
! grep -q Sanitizer "$TMP/err" || { problem "sanitizer"; head -c 6000 "$TMP/err"; }
grep -qx 'this is noise' "$TMP/err" && grep -qx 'x@m:not an answer' "$TMP/err" || problem "the other lines go to stderr"
! grep -q '^@m:' "$TMP/err" || problem "an answer went to stderr"
# Los sleep de la prueba tienen números que nadie más usa.
left() { ps -eo pid=,stat=,args= | grep -E "$1" | grep -v grep; }
[ -z "$(left 'sleep 98765[0-9]')" ] || { problem "processes left"; left 'sleep 98765[0-9]'; }

# Llamadas mal escritas: null y un mensaje que lo dice.
timeout 30 "$CTL" "$TMP/mistakes.pz" > "$TMP/out" 2>&1
while read -r want; do
    grep -qF -- "$want" "$TMP/out" || { problem "no message: $want"; cat "$TMP/out"; }
done <<'W'
process.run: the command must be an array of texts, the program first (there is no shell)
process.run: unknown option "timout" (there are: cwd, env, drop, input, timeout)
process.run: timeout must be a number from 0 to 86400
process.run: env must be an object ({NAME: value})
process.run: env: "A=B" is not valid (a name without = and a text)
process.run: env: "A" is not valid
process.run: drop must be an array of names
process.run: cwd must be a text
process.run: input must be a text
process.run: the options must be an object
process.start: errors must be "inherit" or "output"
process.start: unknown option "input" (there are: cwd, env, drop, errors, detach)
process.start: detach must be true or false
process.start: errors cannot be used with detach
process.ask: a program started with detach cannot be asked
process.stop: a program started with detach is not stopped
process.ask: give what process.start returned
process.ask: the text must be one line (or null, to only wait)
process.ask: mark must be a text
process.ask: mark must be one line
process.alive: give what process.start returned
process.stop: give what process.start returned
process.close: give what process.start returned
results: []
W

# Al acabar el script, como sea, no queda nada suyo: ni hijos, ni nietos, ni el guardián.
n=0
for how in EXIT TERM INT HUP KILL; do
    n=$((n + 1))
    export PROCESS_NAP=$((876540 + n)) PROCESS_READY="$TMP/ready$n" PROCESS_STAY=yes
    [ $how = EXIT ] && PROCESS_STAY=no
    begin=$(date +%s)
    # En segundo plano la shell deja INT ignorada, y así la heredaría.
    env --default-signal=INT "$CTL" "$TMP/leave.pz" > "$TMP/out" 2>&1 & pid=$!
    i=0; while [ ! -f "$PROCESS_READY" ] && [ $i -lt 200 ]; do sleep 0.1; i=$((i + 1)); done
    if [ $how != EXIT ]; then
        [ -n "$(left "sleep $PROCESS_NAP")" ] || problem "$how: nothing was running"
        kids=$(ps -o pid= --ppid $pid)
        kill -$how $pid
    else
        kids=
    fi
    wait $pid 2>/dev/null; r=$?
    [ $how != EXIT ] || [ $r -eq 0 ] || problem "leaving gives $r"
    [ $(($(date +%s) - begin)) -lt 20 ] || problem "$how: too slow"
    i=0; while [ -n "$(left "sleep $PROCESS_NAP")" ] && [ $i -lt 20 ]; do sleep 0.1; i=$((i + 1)); done
    [ -z "$(left "sleep $PROCESS_NAP")" ] || { problem "$how: processes left"; left "sleep $PROCESS_NAP"; }
    for kid in $kids; do ! kill -0 "$kid" 2>/dev/null || { problem "$how: $kid is still there"; ps -p "$kid"; }; done
    ! grep -qE 'Sanitizer|ERROR' "$TMP/out" || { problem "$how"; head -c 4000 "$TMP/out"; }
done

# Lo de detach sí sigue: al acabar el script y si lo matan, con su sesión y nada nuestro abierto.
for how in EXIT TERM KILL; do
    rm -f "$TMP/pid"
    export PROCESS_STAY=yes; [ $how = EXIT ] && PROCESS_STAY=no
    "$CTL" "$TMP/detach.pz" > "$TMP/out" 2>&1 & pid=$!
    i=0; while [ ! -s "$TMP/pid" ] && [ $i -lt 200 ]; do sleep 0.1; i=$((i + 1)); done
    [ $how = EXIT ] || kill -$how $pid
    wait $pid 2>/dev/null
    sleep 0.5
    loose=$(cat "$TMP/pid" 2>/dev/null)
    if [ -n "$loose" ] && kill -0 "$loose" 2>/dev/null; then
        [ "$(ps -o sid= -p "$loose" | tr -d ' ')" = "$loose" ] || problem "detach, $how: not its own session"
        [ "$(readlink /proc/$loose/fd/* | sort | uniq -c | tr -s ' ')" = " 3 /dev/null" ] || { problem "detach, $how: open files"; ls -l "/proc/$loose/fd"; }
        kill "$loose"
    else
        problem "detach, $how: it did not survive"
    fi
    ! grep -qE 'Sanitizer|ERROR' "$TMP/out" || { problem "detach, $how"; head -c 4000 "$TMP/out"; }
done
[ $fails -eq 0 ] && echo "ok   nothing is left when the script ends"
exit $fails
