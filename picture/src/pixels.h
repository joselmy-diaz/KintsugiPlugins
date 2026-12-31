// Leer, encoger y guardar una imagen. No sabe nada de Kintsugi: picture.c lo llama desde un hilo.
#ifndef PIXELS_H
#define PIXELS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint8_t* rgba;       // sin premultiplicar; NULL si solo se miró la cabecera
    int      width, height;
    bool     alpha;
} Pixels;

/** "jpeg", "png" o "webp", por sus primeros bytes y no por el nombre; NULL si no es ninguna. */
const char* picture_kind(const uint8_t* data, size_t size);
/** El tamaño, como se ve (con la orientación de la foto), sin abrirla entera. false si no vale. */
bool picture_size(const uint8_t* data, size_t size, int* width, int* height);
/** La imagen, derecha. `want`: con ese ancho basta (0: entera); un JPEG grande se lee ya reducido.
 *  Si no puede, false y por qué en `error`. */
bool picture_read(const uint8_t* data, size_t size, double max_pixels, int want, Pixels* out, char* error, size_t error_size);
/** Encoge a width x height haciendo la media de lo que cae en cada punto. */
bool picture_shrink(Pixels* image, int width, int height);
/** En WebP; se suelta con WebPFree. 0 si no se pudo. */
size_t picture_webp(const Pixels* image, float quality, uint8_t** out);
void picture_free(Pixels* image);

#endif // PIXELS_H
