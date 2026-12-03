/*
 * Wallpaper: generated at boot at half resolution (drawn pixel-doubled: a quarter of the PSRAM
 * reads per frame), plus the glass backdrop — the same picture blurred and darkened once, so
 * frosted panels cost a plain copy per frame instead of a blur — and the steps in between
 * (the switcher blurs the home screen in gradually), also precomputed: a copy per frame again.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "os_internal.h"

#define WW WALLPAPER_W
#define WH WALLPAPER_H
#define BLUR_RADIUS     10      /* source pixels (20 on screen), three box passes ~ gaussian */
#define GLASS_DARKEN    0.55f
#define GLASS_RAISE     0.14f   /* raised glass = glass + (white - glass) * k */   /* glass = blurred * (1 - k) + GLASS_TINT * k */
#define GLASS_TINT_R    16.0f
#define GLASS_TINT_G    16.0f
#define GLASS_TINT_B    22.0f

static const char *TAG = "os.wallpaper";
static uint16_t *s_levels[WALLPAPER_LEVELS + 1];   /* 0: sharp .. WALLPAPER_LEVELS: glass */
static uint16_t *s_raised;                          /* glass lightened: platters on the glass */
static uint16_t *s_dimmed;                          /* sharp, darkened: the lock screen */
#define LOCK_DIM        0.30f

typedef struct {
    float x, y, r;              /* source pixels */
    float cr, cg, cb;           /* colour, 0..255 */
} blob_t;

/* Night sky over a dusky horizon: a vertical gradient with soft colour glows */
static const blob_t BLOBS[] = {
    { 40, 40, 150, 120, 70, 200 },
    { 210, 90, 140, 230, 90, 140 },
    { 120, 230, 170, 40, 140, 190 },
};

/* 8-bit colour -> RGB565 with 4x4 ordered dithering: smooth gradients without bands */
static uint16_t to_px(size_t i, float r, float g, float b)
{
    static const uint8_t BAYER[4][4] = { { 0, 8, 2, 10 }, { 12, 4, 14, 6 }, { 3, 11, 1, 9 }, { 15, 7, 13, 5 } };
    const float d = (BAYER[(i / WW) & 3][(i % WW) & 3] + 0.5f) / 16.0f;
    r += 8 * d - 4;     /* 5-bit red and blue: steps of 8; 6-bit green: steps of 4 */
    g += 4 * d - 2;
    b += 8 * d - 4;
    const int ri = r < 0 ? 0 : r > 255 ? 255 : (int)(r + 0.5f);
    const int gi = g < 0 ? 0 : g > 255 ? 255 : (int)(g + 0.5f);
    const int bi = b < 0 ? 0 : b > 255 ? 255 : (int)(b + 0.5f);
    return OS_RGB(ri, gi, bi);
}

static void box_blur(float *img, float *tmp, int radius)
{
    const float k = 1.0f / (2 * radius + 1);
    for (int pass = 0; pass < 2; pass++) {          /* rows into tmp (transposed), then back */
        const int w = pass ? WH : WW, h = pass ? WW : WH;
        float *src = pass ? tmp : img, *dst = pass ? img : tmp;
        for (int y = 0; y < h; y++) {
            const float *row = src + (size_t)y * w;
            float sum = 0;
            for (int i = -radius; i <= radius; i++) {
                sum += row[i < 0 ? 0 : i >= w ? w - 1 : i];
            }
            for (int x = 0; x < w; x++) {
                dst[(size_t)x * h + y] = sum * k;
                const int out = x - radius < 0 ? 0 : x - radius;
                const int in = x + radius + 1 >= w ? w - 1 : x + radius + 1;
                sum += row[in] - row[out];
            }
        }
    }
}

esp_err_t wallpaper_init(void)
{
    const size_t n = (size_t)WW * WH;
    float *ch = heap_caps_malloc(n * 3 * sizeof(float), MALLOC_CAP_SPIRAM);
    float *sharp = heap_caps_malloc(n * 3 * sizeof(float), MALLOC_CAP_SPIRAM);
    float *tmp = heap_caps_malloc(n * sizeof(float), MALLOC_CAP_SPIRAM);
    s_raised = heap_caps_malloc(n * 2, MALLOC_CAP_SPIRAM);
    s_dimmed = heap_caps_malloc(n * 2, MALLOC_CAP_SPIRAM);
    bool ok = ch && sharp && tmp && s_raised && s_dimmed;
    for (int k = 0; k <= WALLPAPER_LEVELS && ok; k++) {
        s_levels[k] = heap_caps_malloc(n * 2, MALLOC_CAP_SPIRAM);
        ok = s_levels[k] != NULL;
    }
    if (!ok) {
        free(ch);
        free(sharp);
        free(tmp);
        ESP_LOGE(TAG, "no memory");
        return ESP_ERR_NO_MEM;
    }
    float *cr = ch, *cg = ch + n, *cb = ch + 2 * n;
    for (int y = 0; y < WH; y++) {
        const float t = (float)y / (WH - 1);
        for (int x = 0; x < WW; x++) {
            float r = 14 + 30 * t, g = 16 + 14 * t, b = 40 + 30 * t;
            for (size_t i = 0; i < sizeof(BLOBS) / sizeof(BLOBS[0]); i++) {
                const blob_t *bl = &BLOBS[i];
                const float dx = x - bl->x, dy = y - bl->y;
                const float a = 0.55f * expf(-(dx * dx + dy * dy) / (bl->r * bl->r));
                r += (bl->cr - r) * a;
                g += (bl->cg - g) * a;
                b += (bl->cb - b) * a;
            }
            const size_t i = (size_t)y * WW + x;
            cr[i] = r;
            cg[i] = g;
            cb[i] = b;
        }
    }
    memcpy(sharp, ch, n * 3 * sizeof(float));
    for (size_t i = 0; i < n; i++) {
        const float k = 1.0f - LOCK_DIM;
        s_dimmed[i] = to_px(i, cr[i] * k, cg[i] * k, cb[i] * k);
    }
    for (int c = 0; c < 3; c++) {
        for (int pass = 0; pass < 3; pass++) {
            box_blur(ch + c * n, tmp, BLUR_RADIUS);
        }
    }
    /* Glass: blurred and darkened; level k: sharp -> glass at k / WALLPAPER_LEVELS (dithered) */
    for (size_t i = 0; i < n; i++) {
        cr[i] += (GLASS_TINT_R - cr[i]) * GLASS_DARKEN;
        cg[i] += (GLASS_TINT_G - cg[i]) * GLASS_DARKEN;
        cb[i] += (GLASS_TINT_B - cb[i]) * GLASS_DARKEN;
    }
    for (int k = 0; k <= WALLPAPER_LEVELS; k++) {
        const float t = (float)k / WALLPAPER_LEVELS;
        for (size_t i = 0; i < n; i++) {
            s_levels[k][i] = to_px(i, sharp[i] + (cr[i] - sharp[i]) * t, sharp[n + i] + (cg[i] - sharp[n + i]) * t,
                                   sharp[2 * n + i] + (cb[i] - sharp[2 * n + i]) * t);
        }
    }
    /* Raised: the glass with ~14% white over it (iOS module material on the Control Center) */
    for (size_t i = 0; i < n; i++) {
        s_raised[i] = to_px(i, cr[i] + (255 - cr[i]) * GLASS_RAISE, cg[i] + (255 - cg[i]) * GLASS_RAISE,
                            cb[i] + (255 - cb[i]) * GLASS_RAISE);
    }
    free(ch);
    free(sharp);
    free(tmp);
    return ESP_OK;
}

const uint16_t *wallpaper_raised(void)
{
    return s_raised;
}

const uint16_t *wallpaper_level(int k)
{
    return s_levels[k < 0 ? 0 : k > WALLPAPER_LEVELS ? WALLPAPER_LEVELS : k];
}

const uint16_t *wallpaper_dimmed(void)
{
    return s_dimmed;
}
