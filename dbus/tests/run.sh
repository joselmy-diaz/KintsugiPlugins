#!/bin/sh
# dbus_test.pz en un bus propio con el servicio de prueba (service.c).
# uso: run.sh <kintsugictl> <esta carpeta> <dbus-daemon> <servicio>
set -u
CTL=$1; SRC=$2; DAEMON=$3; SERVICE=$4
TMP=$(mktemp -d "${TMPDIR:-/tmp}/kintsugi-dbus.XXXXXX"); BUS=; PID=
trap 'kill $PID $BUS 2>/dev/null; rm -rf "$TMP"' EXIT
cat > "$TMP/bus.conf" <<C
<busconfig><type>session</type><listen>unix:path=$TMP/bus</listen>
<policy context="default"><allow send_destination="*" eavesdrop="true"/><allow eavesdrop="true"/><allow own="*"/></policy></busconfig>
C
"$DAEMON" --config-file="$TMP/bus.conf" --nofork --nopidfile 2>"$TMP/bus.log" & BUS=$!
n=0; while [ ! -S "$TMP/bus" ] && [ $n -lt 100 ]; do sleep 0.05; n=$((n + 1)); done
export DBUS_SESSION_BUS_ADDRESS="unix:path=$TMP/bus"
# El bus del sistema, uno que no existe: aquí no se habla con el de verdad.
export DBUS_SYSTEM_BUS_ADDRESS="unix:path=$TMP/none"
"$SERVICE" & PID=$!
timeout 12 "$CTL" "$SRC/dbus_test.pz" > "$TMP/out" 2>&1; r=$?
cat "$TMP/out"
[ $r -eq 0 ] && grep -q '^ok ' "$TMP/out" && ! grep -qE '^FAIL|ERROR' "$TMP/out" || { tail -n 5 "$TMP/bus.log"; exit 1; }

# Llamadas mal escritas: null y un mensaje que lo dice.
timeout 12 "$CTL" "$SRC/mistakes.pz" > "$TMP/out" 2>&1
fails=0
while read -r want; do
    grep -qF -- "$want" "$TMP/out" || { echo "FAIL no message: $want"; fails=1; }
done <<'W'
dbus.call: service is missing
dbus.call: "not a path" is not a valid path
dbus.call: bus must be "session" or "system"
dbus.call: args[0]: not a whole number that fits for the type "y"
dbus.call: args[1]: not true or false for the type "b"
dbus.call: there are fewer args than types in the signature "ss"
dbus.call: there are more args than types in the signature "s"
dbus.call: args[0]: not a valid text for the type "g"
dbus.call: args[0]: null or a function cannot be sent
dbus.call: args[0]: too deep
dbus.call: unknown option "metod"
dbus.next: there is no listener with that id
results: []
W
[ $fails -eq 0 ] && ! grep -q Sanitizer "$TMP/out" || { cat "$TMP/out"; exit 1; }
