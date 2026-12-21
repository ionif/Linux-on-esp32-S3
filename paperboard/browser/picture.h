// picture.h - decode a downloaded picture (JPEG, PNG or GIF) straight into a small 1-bit picture
// for browse, without ever holding it at full size: decoders hand over pixels about in row order,
// a box filter shrinks them a band of rows at a time, and each finished row is dithered
// (Floyd-Steinberg) into the result. Memory: the band (R rows of the output width) and the result.
// JPEG: TJpgDec (img/tjpgd, also shrinks 2/4/8 times while decoding; baseline JPEG only).
// PNG: pngle (img/pngle, with miniz's inflate; not interlaced). GIF: gifdec (img/gifdec, the first
// frame; not interlaced). Anything else, or a decoder error: -1 and a reason.
#ifndef PB_PICTURE_H
#define PB_PICTURE_H
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "img/tjpgd/tjpgd.h"
#include "img/pngle/pngle.h"
#include "img/gifdec/gifdec.h"

struct picture { int w, h; uint8_t* bits; };   // rows of (w+7)/8 bytes, bit 7 first, 1 = black

// ---- the scaler ------------------------------------------------------------------------------------
static struct {
    int sw, sh, tw, th, R, base, bad;
    uint32_t* sum; uint16_t* cnt;   // R output rows, a ring
    int16_t *e0, *e1;               // dithering error, this row and the next (tw + 2)
    uint8_t* out; int rb;
} S;
static void sc_free(void) { free(S.sum); free(S.cnt); free(S.e0); free(S.e1); S.sum = NULL; S.cnt = NULL; S.e0 = S.e1 = NULL; }
// Fit sw x sh into maxw x maxh (and want_w, the page's width for it, if any); never enlarged.
static void sc_fit(int sw, int sh, int maxw, int maxh, int want_w, int* tw, int* th) {
    int w = sw;
    if (want_w > 0 && want_w < w) w = want_w;
    if (w > maxw) w = maxw;
    int h = (int)((long long)sh * w / sw);
    if (h < 1) h = 1;
    if (h > maxh) { h = maxh; w = (int)((long long)sw * h / sh); if (w < 1) w = 1; }
    *tw = w; *th = h;
}
static int sc_begin(int sw, int sh, int tw, int th) {
    memset(&S, 0, sizeof(S));
    S.sw = sw; S.sh = sh; S.tw = tw; S.th = th;
    S.R = (int)((long long)16 * th / sh) + 3;   // output rows a band of 16 source rows (a JPEG MCU row) can touch
    if (S.R > th) S.R = th;
    S.rb = (tw + 7) / 8;
    S.sum = calloc((size_t)S.R * tw, sizeof(*S.sum));
    S.cnt = calloc((size_t)S.R * tw, sizeof(*S.cnt));
    S.e0 = calloc((size_t)tw + 2, sizeof(*S.e0));
    S.e1 = calloc((size_t)tw + 2, sizeof(*S.e1));
    S.out = calloc((size_t)th * S.rb, 1);
    if (!S.sum || !S.cnt || !S.e0 || !S.e1 || !S.out) { sc_free(); free(S.out); S.out = NULL; return -1; }
    return 0;
}
static inline void sc_put(int x, int y, int g) {   // g: 0 black .. 255 white
    if ((unsigned)x >= (unsigned)S.sw || (unsigned)y >= (unsigned)S.sh) return;
    int oy = (int)((long long)y * S.th / S.sh), ox = (int)((long long)x * S.tw / S.sw);
    if (oy < S.base || oy >= S.base + S.R) return;
    int i = (oy % S.R) * S.tw + ox;
    S.sum[i] += (uint32_t)g; S.cnt[i]++;
}
static void sc_emit(int oy) {   // output row oy: average, dither, into the result; clear its ring row
    int r = (oy % S.R) * S.tw;
    uint8_t* row = S.out + (size_t)oy * S.rb;
    for (int x = 0; x < S.tw; ++x) {
        int v = S.cnt[r + x] ? (int)(S.sum[r + x] / S.cnt[r + x]) : 255;
        v += S.e0[x + 1] / 16;
        int o = v < 128 ? 0 : 255, e = v - o;
        if (!o) row[x >> 3] |= (uint8_t)(0x80 >> (x & 7));
        S.e0[x + 2] += (int16_t)(e * 7); S.e1[x] += (int16_t)(e * 3); S.e1[x + 1] += (int16_t)(e * 5); S.e1[x + 2] += (int16_t)e;
        S.sum[r + x] = 0; S.cnt[r + x] = 0;
    }
    int16_t* t = S.e0; S.e0 = S.e1; S.e1 = t;
    memset(S.e1, 0, ((size_t)S.tw + 2) * sizeof(*S.e1));
}
static void sc_rows_done(int ylast) {   // source rows 0..ylast are complete
    while (S.base < S.th) {
        long long maxy = ((long long)(S.base + 1) * S.sh + S.th - 1) / S.th - 1;   // last source row of this output row
        if (maxy > ylast) break;
        sc_emit(S.base++);
    }
}
static void sc_end(void) { while (S.base < S.th) sc_emit(S.base++); sc_free(); }

// ---- JPEG -------------------------------------------------------------------------------------------
static int pic_fd;
static int j_top;   // top row of the MCU band being delivered
static size_t j_in(JDEC* jd, uint8_t* buf, size_t n) {
    (void)jd;
    if (!buf) return lseek(pic_fd, (off_t)n, SEEK_CUR) < 0 ? 0 : n;
    ssize_t r = read(pic_fd, buf, n);
    return r > 0 ? (size_t)r : 0;
}
static int j_out(JDEC* jd, void* bm, JRECT* rc) {
    (void)jd;
    if (rc->top > j_top) { sc_rows_done(rc->top - 1); j_top = rc->top; }   // a new band: the one above is done
    const uint8_t* p = bm;
    for (int y = rc->top; y <= rc->bottom; ++y)
        for (int x = rc->left; x <= rc->right; ++x) sc_put(x, y, *p++);
    return 1;
}
static int dec_jpeg(int maxw, int maxh, int want_w, char* err, size_t esz) {
    static uint8_t pool[4096];
    JDEC jd;
    JRESULT r = jd_prepare(&jd, j_in, pool, sizeof(pool), NULL);
    if (r != JDR_OK) { snprintf(err, esz, r == JDR_FMT3 ? "progressive JPEG" : "bad JPEG (%d)", (int)r); return -1; }
    int tw, th, s = 0;
    sc_fit(jd.width, jd.height, maxw, maxh, want_w, &tw, &th);
    while (s < 3 && (jd.width >> (s + 1)) >= tw && (jd.height >> (s + 1)) >= th) ++s;   // let TJpgDec shrink first
    if (sc_begin((jd.width + (1 << s) - 1) >> s, (jd.height + (1 << s) - 1) >> s, tw, th)) { snprintf(err, esz, "no memory"); return -1; }
    j_top = 0;
    r = jd_decomp(&jd, j_out, (uint8_t)s);
    sc_end();
    if (r != JDR_OK && r != JDR_INTR) { free(S.out); S.out = NULL; snprintf(err, esz, "JPEG error %d", (int)r); return -1; }
    return 0;
}

// ---- PNG ---------------------------------------------------------------------------------------------
static int p_maxw, p_maxh, p_want, p_fail;
static void p_init(pngle_t* pg, uint32_t w, uint32_t h) {
    pngle_ihdr_t* ih = pngle_get_ihdr(pg);
    if (ih && ih->interlace) { p_fail = 2; return; }
    int tw, th;
    sc_fit((int)w, (int)h, p_maxw, p_maxh, p_want, &tw, &th);
    if (sc_begin((int)w, (int)h, tw, th)) p_fail = 1;
}
static void p_draw(pngle_t* pg, uint32_t x, uint32_t y, uint32_t w, uint32_t h, const uint8_t c[4]) {
    (void)h;
    if (p_fail) return;
    int g = (c[0] * 77 + c[1] * 150 + c[2] * 29) >> 8;
    g = (g * c[3] + 255 * (255 - c[3])) / 255;   // over a white page
    sc_put((int)x, (int)y, g);
    if (x + w >= pngle_get_width(pg)) sc_rows_done((int)y);
}
static int dec_png(int maxw, int maxh, int want_w, char* err, size_t esz) {
    pngle_t* pg = pngle_new();
    if (!pg) { snprintf(err, esz, "no memory"); return -1; }
    p_maxw = maxw; p_maxh = maxh; p_want = want_w; p_fail = 0; S.out = NULL;
    pngle_set_init_callback(pg, p_init);
    pngle_set_draw_callback(pg, p_draw);
    uint8_t buf[1024]; size_t have = 0;
    int bad = 0;
    for (;;) {
        ssize_t r = read(pic_fd, buf + have, sizeof(buf) - have);
        if (r <= 0 && !have) break;
        if (r > 0) have += (size_t)r;
        int n = pngle_feed(pg, buf, have);
        if (n < 0) { bad = 1; break; }
        if (p_fail) break;
        if (n == 0 && r <= 0) break;
        memmove(buf, buf + n, have - (size_t)n); have -= (size_t)n;
    }
    if (bad) snprintf(err, esz, "PNG: %s", pngle_error(pg));
    pngle_destroy(pg);
    if (p_fail || !S.out) { sc_free(); free(S.out); S.out = NULL; if (!bad) snprintf(err, esz, p_fail == 2 ? "interlaced PNG" : "no memory"); return -1; }
    sc_end();
    return 0;   // a cut-off PNG keeps what arrived
}

// ---- GIF ---------------------------------------------------------------------------------------------
static void g_put(gd_GIF* gif, int x, int y, uint8_t i) {
    if (gif->gce.transparency && i == gif->gce.tindex) { sc_put(x, y, 255); return; }
    const uint8_t* c = &gif->palette->colors[i * 3];
    sc_put(x, y, (c[0] * 77 + c[1] * 150 + c[2] * 29) >> 8);
}
static void g_rows(gd_GIF* gif, int ylast) { (void)gif; sc_rows_done(ylast); }
static int dec_gif(const char* path, int maxw, int maxh, int want_w, char* err, size_t esz) {
    gd_no_canvas = 1;
    gd_GIF* gif = gd_open_gif(path);
    if (!gif) { snprintf(err, esz, "bad GIF"); return -1; }
    int tw, th;
    sc_fit(gif->width, gif->height, maxw, maxh, want_w, &tw, &th);
    if (sc_begin(gif->width, gif->height, tw, th)) { gd_close_gif(gif); snprintf(err, esz, "no memory"); return -1; }
    gif->put = g_put; gif->rows_done = g_rows;
    int r = gd_get_frame(gif);
    int inter = gif->interlaced;
    gd_close_gif(gif);
    if (r != 1) { sc_free(); free(S.out); S.out = NULL; snprintf(err, esz, inter ? "interlaced GIF" : "bad GIF"); return -1; }
    sc_end();
    return 0;
}

// Decode the file at path into at most maxw x maxh. 0, or -1 with a reason in err.
static int pic_decode(const char* path, int maxw, int maxh, int want_w, struct picture* pic, char* err, size_t esz) {
    uint8_t m[16] = { 0 };
    pic_fd = open(path, O_RDONLY);
    if (pic_fd < 0) { snprintf(err, esz, "no file"); return -1; }
    ssize_t n = read(pic_fd, m, sizeof(m));
    lseek(pic_fd, 0, SEEK_SET);
    int r = -1;
    memset(&S, 0, sizeof(S));
    if (n >= 3 && m[0] == 0xff && m[1] == 0xd8) r = dec_jpeg(maxw, maxh, want_w, err, esz);
    else if (n >= 8 && !memcmp(m, "\x89PNG", 4)) r = dec_png(maxw, maxh, want_w, err, esz);
    else if (n >= 6 && !memcmp(m, "GIF8", 4)) { close(pic_fd); pic_fd = -1; r = dec_gif(path, maxw, maxh, want_w, err, esz); }
    else snprintf(err, esz, n >= 12 && !memcmp(m + 8, "WEBP", 4) ? "WebP" : !memcmp(m, "<", 1) ? "SVG or HTML" : "unknown format");
    if (pic_fd >= 0) close(pic_fd);
    if (r) return -1;
    pic->w = S.tw; pic->h = S.th; pic->bits = S.out; S.out = NULL;
    return 0;
}
#endif
