// Un aprendizaje: la red, los ejemplos y cómo va. Lo comparten el plugin (learn.c)
// y los dos sitios donde se puede calcular: la gráfica (gpu.c) y la CPU (cpu.c).
// Los dos hacen lo mismo: propagación hacia atrás por lotes, con Adam y el error
// cuadrático medio, en float de 32 bits.
#ifndef LEARN_TRAIN_H
#define LEARN_TRAIN_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MAX_LAYERS 32
#define MAX_SIZE   65536u               // neuronas de una capa, y ejemplos de un lote
#define MAX_WEIGHTS (64u << 20)
#define MAX_NUMBERS (256u << 20)        // de los ejemplos

#define ADAM_B1 0.9f
#define ADAM_B2 0.999f
#define ADAM_E  1e-8f

// Las fórmulas de neural.PRESETS que tienen pendiente. Los números van en layer.comp.
enum { CODE_SOFTSIGN, CODE_TANH, CODE_SIGMOID, CODE_RELU, CODE_LEAKY, CODE_LINEAR };
enum { DEVICE_AUTO, DEVICE_GPU, DEVICE_CPU };

typedef struct {
    // La red. weights: como en neural.pz, neurona a neurona (sesgo y pesos).
    uint32_t layers;                    // sin contar las entradas
    uint32_t sizes[MAX_LAYERS + 1];
    uint32_t* codes;                    // CODE_* de cada neurona, sin las entradas
    float* weights;
    size_t weight_count, code_count;
    // Los ejemplos, seguidos.
    float *inputs, *targets;
    uint32_t samples;
    // Cómo.
    uint32_t epochs, batch;
    float rate;
    uint64_t seed;
    int device;
    // Lo que va saliendo.
    uint32_t* order;                    // el orden de los ejemplos en esta vuelta
    float* losses;                      // de cada vuelta hecha
    uint32_t done_epochs;
    double seconds;
    char used[272];                     // dónde se calculó
    char error[320];                    // vacío si fue bien
    atomic_bool cancel, done;
    atomic_int references;
} Job;

/** ¿Hay que dejarlo ya? (lo cancelaron o el programa termina) */
bool job_stopped(const Job* job);
/** Prepara el orden de la vuelta siguiente: el mismo en la gráfica y en la CPU. */
void job_shuffle(Job* job);
/** Apunta el error de una vuelta. false si ya no es un número (y deja dicho por qué). */
bool job_epoch(Job* job, double squares);
/** El paso de Adam en la vez `t` (desde 1), con su corrección del principio. */
float job_rate(const Job* job, uint64_t t);

void cpu_train(Job* job);

typedef enum { GPU_DONE, GPU_NONE, GPU_FAILED } GpuResult;
/** Aprende en la gráfica. GPU_NONE: no hay o no cabe; GPU_FAILED: falló a medias. En los
 *  dos casos job->error dice por qué y los pesos siguen como estaban. */
GpuResult gpu_train(Job* job);
/** El nombre de la gráfica, o NULL si no hay (y por qué en `why`). */
const char* gpu_name(char* why, size_t size);

#endif
