# learn

Una red de `neural` aprende de ejemplos, en la gráfica (con Vulkan: Intel, AMD o
NVIDIA) o en la CPU.

```js
!# import "neural" in neural
!# import "learn"

var net = neural.create([2, 16, 1], {code: "tanh"});
var inputs = [[0, 0], [0, 1], [1, 0], [1, 1]];
var targets = [[0], [1], [1], [0]];

var r = await learn.train(net, inputs, targets, {epochs: 1500, rate: 0.02});
if (r.ok) {
    net.weights = r.weights;               // la red no cambia hasta aquí
    console.log(r.device, r.loss, neural.run(net, [0, 1]));
} else {
    console.log(r.error);
}
```

El programa sigue mientras aprende (es una espera: `cancel(...)` lo deja).

| Opción | Qué es | Si no se pone |
|---|---|---|
| `epochs` | Vueltas a todos los ejemplos | 100 |
| `batch` | Ejemplos por cada cambio de los pesos | 32 |
| `rate` | Cuánto cambian los pesos cada vez | 0.003 |
| `device` | `"auto"`, `"gpu"` (o error) o `"cpu"` | `"auto"` |
| `seed` | El orden al azar de los ejemplos; con el mismo, el mismo resultado | otro cada vez |

Da `{ok, weights, loss, losses, device, seconds, error}`: `loss` es el error
cuadrático medio de la última vuelta y `losses`, el de todas. `learn.gpu()` da
`{name, error}`: la gráfica que se usaría o por qué no hay.

- Aprende con Adam y propagación hacia atrás, en números de 32 bits.
- Valen los códigos `softsign`, `tanh`, `sigmoid`, `relu`, `leaky` y `linear`, también
  mezclados. `step`, las fórmulas propias y los bloques de código no: no se sabe su pendiente.
- Los números de entradas y salidas, mejor entre -1 y 1. Si la salida puede ser
  cualquiera, la última capa en `linear`: `neural.set_code(net, 2, null, "linear")`.
- Hasta 33 capas de 65536 neuronas y 64 millones de pesos.
- No sirve para aprender por evolución (`neural.child`): ahí no hay ejemplos.

## Cuándo compensa

Por cada lote, en una Iris Xe integrada y un núcleo de un i7-1360P:

| Red | Lote | CPU | Gráfica | |
|---|---|---|---|---|
| 7-8-3 | 32 | 0,018 ms | 0,043 ms | ×0,4 |
| 16-64-64-4 | 32 | 0,20 ms | 0,07 ms | ×2,9 |
| 64-256-256-10 | 256 | 14 ms | 1,9 ms | ×7,3 |
| 256-512-512-10 | 256 | 61 ms | 6,8 ms | ×9,0 |
| 784-1024-1024-10 | 256 | 433 ms | 41 ms | ×10,5 |

Con `"auto"`, la gráfica desde 100 000 pesos por ejemplos de un lote (`GPU_WORK` en
`src/learn.c`). Un lote mayor la aprovecha más. La primera vez tarda un poco en abrirse.

## Por dentro

- `src/learn.c`: lo que llega del programa, el hilo y el resultado.
- `src/gpu.c` y `src/layer.comp`: la gráfica. El trabajo va en tandas de unos 40 ms:
  el escritorio usa la misma, y si una tarda segundos el sistema la reinicia.
- `src/cpu.c`: lo mismo, en un núcleo.
- `src/layer_spv.h` es `layer.comp` compilado; al cambiarlo, `src/shader.sh` (con `glslc`).

Necesita las cabeceras de Vulkan para compilarse. `libvulkan` se abre al usarlo: sin
ella, o sin gráfica, aprende en la CPU.
