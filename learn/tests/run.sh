#!/bin/sh
# uso: run.sh <kintsugictl> <esta carpeta>
set -u
CTL=$1; SRC=$2
TMP=$(mktemp -d "${TMPDIR:-/tmp}/kintsugi-learn.XXXXXX"); trap 'rm -rf "$TMP"' EXIT
cp "$SRC"/*.pz "$TMP/"
bad() { grep -qE '^FAIL|ERROR|❌|Sanitizer' "$TMP/out"; }
timeout 70 "$CTL" "$TMP/learn_test.pz" > "$TMP/out" 2>&1; r=$?
cat "$TMP/out"
[ $r -eq 0 ] && grep -q '^ok ' "$TMP/out" && ! bad || exit 1
# Sin Vulkan (ninguna gráfica): se aprende en la CPU y se dice por qué.
printf '!# import "neural" in neural\n!# import "learn"\nvar o = {epochs: 1, batch: 64};\nvar x = [];\nfor (var i = 0; i < 64; i += 1) { x.push([i / 64]); }\nvar n = neural.create([1, 20000, 1]);\nvar a = await learn.train(n, x, x, o);\nvar b = await learn.train(n, x, x, {...o, device: "gpu"});\nconsole.log(learn.gpu().name, a.ok, a.device, b.ok, b.error);\n' > "$TMP/none.pz"
VK_DRIVER_FILES=/dev/null VK_ICD_FILENAMES=/dev/null timeout 30 "$CTL" "$TMP/none.pz" > "$TMP/out" 2>&1
grep -q 'true cpu false .*Vulkan' "$TMP/out" || { echo "FAIL without a graphics card"; cat "$TMP/out"; exit 1; }
timeout 30 "$CTL" "$TMP/mistakes.pz" > "$TMP/out" 2>&1
fails=0
while read -r want; do
    grep -qF -- "$want" "$TMP/out" || { echo "FAIL no message: $want"; fails=1; }
done <<'W'
learn.train: give a network of neural.create
learn.train: give the inputs and the targets
learn.train: there are 1 inputs and 2 targets
learn.train: inputs[1] must be a list of 2 numbers
learn.train: targets[0][0] is not a number
learn.train: unknown option "epoch" (there are: epochs, batch, rate, device, seed)
learn.train: batch must be a number from 1 to 65536
learn.train: device must be "auto", "gpu" or "cpu"
learn.train: the network has 2 weights and its layers need 13
learn.train: a neuron with the code "sin(sum)" cannot learn
results: 0
W
[ $fails -eq 0 ] || cat "$TMP/out"
# Salir cuesta ~7 s con TSan (abrir la gráfica); sin cortarlo, tardaría mucho más de 20.
start=$(date +%s)
timeout 20 "$CTL" "$TMP/leave.pz" > "$TMP/out" 2>&1; r=$?
[ $r -eq 0 ] && [ $(($(date +%s) - start)) -lt 15 ] && ! bad || { echo "FAIL leaving halfway ($r)"; cat "$TMP/out"; fails=1; }
exit $fails
