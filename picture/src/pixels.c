#include "pixels.h"

#include <math.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <jpeglib.h>
#include <png.h>
#include <webp/decode.h>
#include <webp/encode.h>

void picture_free(Pixels* image) {
    free(image->rgba);
    image->rgba = NULL;
}

const char* picture_kind(const uint8_t* d, size_t n) {
    if (n > 3 && d[0] == 0xFF && d[1] == 0xD8 && d[2] == 0xFF) return "jpeg";
    if (n > 8 && memcmp(d, "\x89PNG\r\n\x1a\n", 8) == 0) return "png";
    if (n > 12 && memcmp(d, "RIFF", 4) == 0 && memcmp(d + 8, "WEBP", 4) == 0) return "webp";
    return NULL;
}

// ---------------------------------------------------------------- JPEG

// Cómo se sostuvo el móvil (EXIF 0x0112): de 1, derecha, a 8.
static int orientation(const uint8_t* d, size_t n) {
    for (size_t at = 2; at + 4 <= n && d[at] == 0xFF && d[at + 1] != 0xDA;) {
        size_t len = (size_t)d[at + 2] << 8 | d[at + 3];
        if (len < 2 || at + 2 + len > n) return 1;
        const uint8_t* p = d + at + 4;
        size_t left = len - 2;
        if (d[at + 1] == 0xE1 && left > 14 && memcmp(p, "Exif\0\0", 6) == 0) {
            const uint8_t* t = p + 6;
            left -= 6;
            bool little = t[0] == 'I';
            #define U16(i) (little ? t[i] | t[(i) + 1] << 8 : t[i] << 8 | t[(i) + 1])
            size_t dir = little ? (size_t)t[4] | (size_t)t[5] << 8 | (size_t)t[6] << 16 | (size_t)t[7] << 24
                                : (size_t)t[7] | (size_t)t[6] << 8 | (size_t)t[5] << 16 | (size_t)t[4] << 24;
            if (dir + 2 > left) return 1;
            for (size_t i = 0, count = (size_t)U16(dir); i < count; i++) {
                size_t e = dir + 2 + i * 12;
                if (e + 12 > left) return 1;
                if (U16(e) == 0x0112) { int v = U16(e + 8); return v >= 1 && v <= 8 ? v : 1; }
            }
            #undef U16
            return 1;
        }
        at += 2 + len;
    }
    return 1;
}

typedef struct { struct jpeg_error_mgr base; jmp_buf out; } JpegError;
static void jpeg_stop(j_common_ptr c) { longjmp(((JpegError*)c->err)->out, 1); }
static void jpeg_quiet(j_common_ptr c, int level) { (void)c; (void)level; }

static bool jpeg_open(struct jpeg_decompress_struct* c, JpegError* e, const uint8_t* d, size_t n) {
    c->err = jpeg_std_error(&e->base);
    e->base.error_exit = jpeg_stop;
    e->base.emit_message = jpeg_quiet;
    jpeg_create_decompress(c);
    if (setjmp(e->out)) return false;
    jpeg_mem_src(c, d, (unsigned long)n);
    return jpeg_read_header(c, TRUE) == JPEG_HEADER_OK;
}

static bool jpeg_read(const uint8_t* d, size_t n, int want, Pixels* out) {
    struct jpeg_decompress_struct c;
    JpegError e;
    uint8_t* volatile rgba = NULL;
    if (!jpeg_open(&c, &e, d, n)) { jpeg_destroy_decompress(&c); return false; }
    if (setjmp(e.out)) {
        free(rgba);
        jpeg_destroy_decompress(&c);
        return false;
    }
    c.out_color_space = JCS_RGB;
    // Hasta un octavo, sin bajar del doble de lo que se quiere: la media de después queda igual de bien.
    int side = (int)(c.image_width < c.image_height ? c.image_width : c.image_height);
    while (want > 0 && c.scale_denom < 8 && side / (int)(c.scale_denom * 2) >= want * 2) c.scale_denom *= 2;
    jpeg_start_decompress(&c);
    size_t w = c.output_width, h = c.output_height;
    rgba = malloc(w * h * 4);
    if (!rgba || c.output_components != 3) { free(rgba); jpeg_destroy_decompress(&c); return false; }
    while (c.output_scanline < h) {
        uint8_t* row = rgba + (size_t)c.output_scanline * w * 4;
        JSAMPROW rows[1] = { row };
        jpeg_read_scanlines(&c, rows, 1);
        for (size_t x = w; x-- > 0;) {   // de 3 a 4 en su sitio, desde el final
            uint8_t r = row[x * 3], g = row[x * 3 + 1], b = row[x * 3 + 2];
            row[x * 4] = r; row[x * 4 + 1] = g; row[x * 4 + 2] = b; row[x * 4 + 3] = 255;
        }
    }
    jpeg_finish_decompress(&c);
    jpeg_destroy_decompress(&c);
    *out = (Pixels){ rgba, (int)w, (int)h, false };
    return true;
}

// Girada según la orientación.
static bool upright(Pixels* p, int how) {
    if (how <= 1) return true;
    int w = p->width, h = p->height, W = how >= 5 ? h : w, H = how >= 5 ? w : h;
    uint32_t *from = (uint32_t*)(void*)p->rgba, *to = malloc((size_t)w * (size_t)h * 4);
    if (!to) return false;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            int X = how == 2 || how == 3 ? w - 1 - x : how == 5 || how == 8 ? y : how == 6 || how == 7 ? h - 1 - y : x;
            int Y = how == 3 || how == 4 ? h - 1 - y : how == 5 || how == 6 ? x : how == 7 || how == 8 ? w - 1 - x : y;
            to[(size_t)Y * (size_t)W + (size_t)X] = from[(size_t)y * (size_t)w + (size_t)x];
        }
    }
    free(from);
    *p = (Pixels){ (uint8_t*)to, W, H, p->alpha };
    return true;
}

// ---------------------------------------------------------------- todas

bool picture_size(const uint8_t* d, size_t n, int* width, int* height) {
    const char* kind = picture_kind(d, n);
    if (!kind) return false;
    if (*kind == 'w') return WebPGetInfo(d, n, width, height) != 0;
    if (*kind == 'p') {
        if (n < 24 || memcmp(d + 12, "IHDR", 4) != 0) return false;
        uint32_t w = png_get_uint_32(d + 16), h = png_get_uint_32(d + 20);
        if (!w || !h || w > INT32_MAX || h > INT32_MAX) return false;
        *width = (int)w;
        *height = (int)h;
        return true;
    }
    struct jpeg_decompress_struct c;
    JpegError e;
    bool ok = jpeg_open(&c, &e, d, n) && c.image_width && c.image_height;
    if (ok) {
        bool turned = orientation(d, n) >= 5;
        *width = (int)(turned ? c.image_height : c.image_width);
        *height = (int)(turned ? c.image_width : c.image_height);
    }
    jpeg_destroy_decompress(&c);
    return ok;
}

bool picture_read(const uint8_t* d, size_t n, double max_pixels, int want, Pixels* out, char* error, size_t error_size) {
    *out = (Pixels){ 0 };
    const char* kind = picture_kind(d, n);
    int w = 0, h = 0;
    if (!kind) { snprintf(error, error_size, "it is not a JPEG, PNG or WebP picture"); return false; }
    if (!picture_size(d, n, &w, &h)) { snprintf(error, error_size, "the picture is damaged"); return false; }
    // Antes de abrirla: unos pocos KB pueden decir que miden 60000 x 60000.
    if ((double)w * h > max_pixels) { snprintf(error, error_size, "the picture is too large: %d x %d", w, h); return false; }
    bool ok = false;
    if (*kind == 'j') ok = jpeg_read(d, n, want, out) && upright(out, orientation(d, n));
    else if (*kind == 'w') {
        WebPBitstreamFeatures about;
        out->rgba = malloc((size_t)w * (size_t)h * 4);
        out->width = w;
        out->height = h;
        ok = out->rgba && WebPGetFeatures(d, n, &about) == VP8_STATUS_OK && !about.has_animation &&
             WebPDecodeRGBAInto(d, n, out->rgba, (size_t)w * (size_t)h * 4, w * 4) != NULL;
        out->alpha = ok && about.has_alpha;
    } else {
        png_image png = { .version = PNG_IMAGE_VERSION };
        if (png_image_begin_read_from_memory(&png, d, n)) {
            *out = (Pixels){ malloc((size_t)w * (size_t)h * 4), w, h, (png.format & PNG_FORMAT_FLAG_ALPHA) != 0 };
            png.format = PNG_FORMAT_RGBA;
            ok = out->rgba && png.width == (png_uint_32)w && png.height == (png_uint_32)h &&
                 png_image_finish_read(&png, NULL, out->rgba, w * 4, NULL);
        }
        png_image_free(&png);
    }
    if (!ok) {
        picture_free(out);
        snprintf(error, error_size, "the picture is damaged, or it is of a kind that cannot be read");
    }
    return ok;
}

bool picture_shrink(Pixels* p, int W, int H) {
    int w = p->width, h = p->height;
    if (W == w && H == h) return true;
    // Primero a lo ancho y luego a lo alto; premultiplicado, para que un borde transparente no manche.
    float* wide = malloc((size_t)W * 4 * sizeof *wide);
    float* sum = calloc((size_t)W * 4, sizeof *sum);
    uint8_t* out = malloc((size_t)W * (size_t)H * 4);
    bool ok = wide && sum && out;
    double tall = (double)h / H, across = (double)w / W;
    int Y = 0;
    for (int y = 0; ok && y < h; y++) {
        const uint8_t* row = p->rgba + (size_t)y * (size_t)w * 4;
        for (int X = 0; X < W; X++) {
            double from = X * across, to = from + across;
            float total[4] = { 0 };
            for (int x = (int)from; x < w && x < to; x++) {
                float part = (float)(fmin(x + 1, to) - fmax(x, from)) / (float)across;
                float a = row[x * 4 + 3] / 255.0f * part;
                total[0] += row[x * 4] * a;
                total[1] += row[x * 4 + 1] * a;
                total[2] += row[x * 4 + 2] * a;
                total[3] += a;
            }
            memcpy(wide + X * 4, total, sizeof total);
        }
        // Una fila puede caer entre dos de las nuevas.
        while (Y < H) {
            double from = Y * tall, to = from + tall, part = fmin(y + 1, to) - fmax(y, from);
            if (part > 0) for (int i = 0; i < W * 4; i++) sum[i] += wide[i] * (float)(part / tall);
            if (y + 1 < to && y + 1 < h) break;
            uint8_t* line = out + (size_t)Y * (size_t)W * 4;
            for (int X = 0; X < W; X++) {
                float a = sum[X * 4 + 3];
                for (int i = 0; i < 3; i++) line[X * 4 + i] = (uint8_t)fminf(255, a > 0 ? sum[X * 4 + i] / a + 0.5f : 0);
                line[X * 4 + 3] = (uint8_t)fminf(255, a * 255 + 0.5f);
            }
            memset(sum, 0, (size_t)W * 4 * sizeof *sum);
            Y++;
            if (y + 1 <= to) break;
        }
    }
    free(wide);
    free(sum);
    if (!ok) { free(out); return false; }
    free(p->rgba);
    *p = (Pixels){ out, W, H, p->alpha };
    return true;
}

size_t picture_webp(const Pixels* p, float quality, uint8_t** out) {
    return WebPEncodeRGBA(p->rgba, p->width, p->height, p->width * 4, quality, out);
}
