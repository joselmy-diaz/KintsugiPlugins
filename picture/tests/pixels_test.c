// Los colores: derechos, sin manchar los bordes, y archivos cortados o cambiados.
#include "../src/pixels.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t* load(const char* dir, const char* name, size_t* n) {
    char path[4096];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE* f = fopen(path, "rb");
    assert(f);
    uint8_t* d = malloc(1 << 20);
    *n = fread(d, 1, 1 << 20, f);
    fclose(f);
    return d;
}
static const uint8_t* at(const Pixels* p, int x, int y) { return p->rgba + (y * p->width + x) * 4; }

int main(int argc, char** argv) {
    (void)argc;
    char error[160];
    size_t n;
    Pixels p;
    uint8_t* d = load(argv[1], "phone.jpg", &n);
    assert(picture_read(d, n, 1e6, 0, &p, error, sizeof error) && p.width == 160 && p.height == 320);
    assert(at(&p, 150, 160)[0] > 200 && at(&p, 150, 160)[2] < 60);   // rojo a la derecha
    assert(at(&p, 10, 160)[2] > 200 && at(&p, 10, 160)[0] < 60);
    assert(picture_shrink(&p, 7, 13) && at(&p, 6, 6)[0] > 200 && at(&p, 0, 6)[2] > 200);
    picture_free(&p);
    assert(picture_read(d, n, 1e6, 20, &p, error, sizeof error) && p.width == 40);   // ya leída a un cuarto
    picture_free(&p);
    uint8_t* png = load(argv[1], "half.png", &n);
    assert(picture_read(png, n, 1e6, 0, &p, error, sizeof error) && p.alpha);
    assert(picture_shrink(&p, 3, 3));
    const uint8_t* edge = at(&p, 1, 1);
    assert(edge[0] == 255 && edge[1] == 0 && edge[3] > 120 && edge[3] < 135);   // medio transparente, sin el verde
    assert(at(&p, 0, 0)[3] == 255 && at(&p, 2, 2)[3] == 0);
    picture_free(&p);
    // Dañadas: lo dice o da algo, sin salirse de la memoria. (TSan no sabe seguir el longjmp con
    // el que avisa libjpeg: "can't find longjmp buf" también en un programa de cinco líneas.)
#if defined(__has_feature)
#if __has_feature(thread_sanitizer)
    puts("ok");
    return 0;
#endif
#endif
    srand(7);
    const char* names[] = { "phone.jpg", "half.png" };
    for (int k = 0; k < 2; k++) {
        uint8_t* good = load(argv[1], names[k], &n);
        for (int i = 0; i < 1500; i++) {
            size_t len = i % 2 ? n : (size_t)rand() % n;
            uint8_t* bad = malloc(len + 1);
            memcpy(bad, good, len);
            for (int c = 0; len && c < 1 + i % 5; c++) bad[(size_t)rand() % (i % 3 ? len : len < 200 ? len : 200)] = (uint8_t)rand();
            if (picture_read(bad, len, 1e6, i % 4 ? 0 : 20, &p, error, sizeof error)) picture_free(&p);
            free(bad);
        }
        free(good);
    }
    free(d);
    free(png);
    puts("ok");
    return 0;
}
