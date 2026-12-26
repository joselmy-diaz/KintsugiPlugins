// El aprendizaje en la CPU, en un núcleo: para redes pequeñas (la gráfica tarda más en
// empezar que en hacerlas) y donde no hay gráfica.
#include "train.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Ocho sumas a la vez: así el compilador usa los registros vectoriales.
static float product(const float* a, const float* b, uint32_t n) {
    float sum[8] = { 0 };
    uint32_t i = 0;
    for (; i + 8 <= n; i += 8) for (int k = 0; k < 8; k++) sum[k] += a[i + k] * b[i + k];
    for (; i < n; i++) sum[0] += a[i] * b[i];
    return ((sum[0] + sum[1]) + (sum[2] + sum[3])) + ((sum[4] + sum[5]) + (sum[6] + sum[7]));
}

static void add_scaled(float* restrict to, const float* restrict from, float by, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) to[i] += from[i] * by;
}

static float value(uint32_t code, float s) {
    switch (code) {
        case CODE_SOFTSIGN: return s / (1 + fabsf(s));
        case CODE_TANH:     return tanhf(s);
        case CODE_SIGMOID:  return 1 / (1 + expf(-fminf(fmaxf(s, -80), 80)));
        case CODE_RELU:     return s > 0 ? s : 0;
        case CODE_LEAKY:    return s > 0 ? s : s * 0.01f;
        default:            return s;
    }
}

static float slope(uint32_t code, float a) {
    switch (code) {
        case CODE_SOFTSIGN: return (1 - fabsf(a)) * (1 - fabsf(a));
        case CODE_TANH:     return 1 - a * a;
        case CODE_SIGMOID:  return a * (1 - a);
        case CODE_RELU:     return a > 0 ? 1 : 0;
        case CODE_LEAKY:    return a > 0 ? 1 : 0.01f;
        default:            return 1;
    }
}

// Un ejemplo, ida y vuelta: suma su parte a `gradient` y da su error al cuadrado.
static double sample(const Job* job, uint32_t which, float** values, float** errors, float* gradient) {
    uint32_t last = job->layers;
    values[0] = job->inputs + (size_t)which * job->sizes[0];
    const float* w = job->weights;
    const uint32_t* code = job->codes;
    for (uint32_t l = 1; l <= last; l++) {
        uint32_t in = job->sizes[l - 1];
        for (uint32_t n = 0; n < job->sizes[l]; n++, w += in + 1)
            values[l][n] = value(*code++, w[0] + product(w + 1, values[l - 1], in));
    }
    const float* target = job->targets + (size_t)which * job->sizes[last];
    double squares = 0;
    for (uint32_t n = 0; n < job->sizes[last]; n++) {
        float e = values[last][n] - target[n];
        squares += (double)e * e;
        errors[last][n] = e * 2 / (float)job->sizes[last];
    }
    float* g = gradient + job->weight_count;
    for (uint32_t l = last; l >= 1; l--) {
        uint32_t in = job->sizes[l - 1], out = job->sizes[l];
        w -= (size_t)out * (in + 1);
        g -= (size_t)out * (in + 1);
        code -= out;
        if (l > 1) memset(errors[l - 1], 0, in * sizeof(float));
        for (uint32_t n = 0; n < out; n++) {
            float d = errors[l][n] * slope(code[n], values[l][n]);
            if (d == 0) continue;
            size_t row = (size_t)n * (in + 1);
            g[row] += d;
            add_scaled(g + row + 1, values[l - 1], d, in);
            if (l > 1) add_scaled(errors[l - 1], w + row + 1, d, in);
        }
    }
    return squares;
}

void cpu_train(Job* job) {
    size_t neurons = job->code_count, count = job->weight_count;
    float* memory = calloc(neurons * 2 + count * 3, sizeof(float));
    if (!memory) {
        snprintf(job->error, sizeof job->error, "not enough memory");
        return;
    }
    snprintf(job->used, sizeof job->used, "cpu");
    float *values[MAX_LAYERS + 1], *errors[MAX_LAYERS + 1], *at = memory;
    for (uint32_t l = 1; l <= job->layers; l++) {
        values[l] = at;
        errors[l] = at + neurons;
        at += job->sizes[l];
    }
    float *gradient = memory + neurons * 2, *m = gradient + count, *v = m + count;
    uint64_t t = 0;
    for (uint32_t epoch = 0; epoch < job->epochs; epoch++) {
        job_shuffle(job);
        double squares = 0;
        for (uint32_t from = 0; from < job->samples; from += job->batch) {
            uint32_t n = job->samples - from < job->batch ? job->samples - from : job->batch;
            memset(gradient, 0, count * sizeof(float));
            for (uint32_t i = 0; i < n; i++) {
                if (job_stopped(job)) goto out;
                squares += sample(job, job->order[from + i], values, errors, gradient);
            }
            float rate = job_rate(job, ++t), part = 1 / (float)n;
            for (size_t i = 0; i < count; i++) {
                float g = gradient[i] * part;
                m[i] = m[i] * ADAM_B1 + g * (1 - ADAM_B1);
                v[i] = v[i] * ADAM_B2 + g * g * (1 - ADAM_B2);
                job->weights[i] -= rate * m[i] / (sqrtf(v[i]) + ADAM_E);
            }
        }
        if (!job_epoch(job, squares)) break;
    }
out:
    free(memory);
}
