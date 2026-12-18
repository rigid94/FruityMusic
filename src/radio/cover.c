// cover.c - album art on the radio wheel: for each track, get its picture (else its album's) from its source
// (sources/: a server, or a file next to the music), make it 256x256 and encode it as BC7 for main.c, which puts it on our
// station (fb_station_icon: the station library's calls stay on main's thread). Runs in its own thread so the audio
// never waits. (From GTA6-FM-jellyfin's cover.c, same author.)
// Copyright (C) 2026 hadobedo. GPL-3.0-or-later (see LICENSE).
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <unistd.h>

#include "cover.h"
#include "../sources/source.h"
#include "../config.h"

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#define STBI_NO_LINEAR
#define STBI_NO_HDR
#include "../third_party/stb_image.h"

#define N 256

static void (*g_log)(const char *fmt, ...);
#include "emoji_cover.h"
static pthread_mutex_t g_mx = PTHREAD_MUTEX_INITIALIZER;
#define KEYN 512
#define NAMEN 400
static const source *g_want_src;
static char g_want[KEYN], g_want_album[KEYN], g_want_name[NAMEN];   // the track whose cover is wanted, and its album
static int g_seq, g_done_seq;
static atomic_int g_quit, g_running;
static pthread_t g_th;

// ---- BC7 mode 6 (one subset, RGBA 7+7 bit endpoints with a p-bit each, 4-bit indices) ----
static const int W4[16] = { 0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64 };

static void put(uint8_t *o, int *bit, uint32_t v, int n) {
    for (int i = 0; i < n; i++, (*bit)++) if ((v >> i) & 1) o[*bit >> 3] |= (uint8_t)(1 << (*bit & 7));
}
// endpoint v[4] (0..255) -> 7-bit c[4] + p, chosen for the smallest error; e = the decoded endpoint
static void quant(const float v[4], int c[4], int *p, int e[4]) {
    int best = 1 << 30;
    for (int pp = 0; pp < 2; pp++) {
        int cc[4], ee[4], err = 0;
        for (int k = 0; k < 4; k++) {
            int q = (int)((v[k] - pp) / 2.0f + 0.5f);
            if (q < 0) q = 0; if (q > 127) q = 127;
            cc[k] = q; ee[k] = (q << 1) | pp;
            int d = ee[k] - (int)(v[k] + 0.5f); err += d * d;
        }
        if (err < best) { best = err; *p = pp; memcpy(c, cc, sizeof cc); memcpy(e, ee, sizeof ee); }
    }
}
static void bc7_block(const uint8_t px[16][4], uint8_t out[16]) {
    float mean[4] = {0}, cov[4][4] = {{0}};
    for (int i = 0; i < 16; i++) for (int k = 0; k < 4; k++) mean[k] += px[i][k] / 16.0f;
    for (int i = 0; i < 16; i++) for (int a = 0; a < 4; a++) for (int b = 0; b < 4; b++)
        cov[a][b] += (px[i][a] - mean[a]) * (px[i][b] - mean[b]);
    float ax[4] = { 1, 1, 1, 0.25f };                       // principal axis by power iteration
    for (int it = 0; it < 8; it++) {
        float nx[4] = {0}, m = 0;
        for (int a = 0; a < 4; a++) for (int b = 0; b < 4; b++) nx[a] += cov[a][b] * ax[b];
        for (int a = 0; a < 4; a++) if (nx[a] * nx[a] > m) m = nx[a] * nx[a];
        if (m < 1e-6f) break;
        float s = 1.0f / __builtin_sqrtf(m);
        for (int a = 0; a < 4; a++) ax[a] = nx[a] * s;
    }
    float tmin = 1e9f, tmax = -1e9f, l2 = 0;
    for (int a = 0; a < 4; a++) l2 += ax[a] * ax[a];
    for (int i = 0; i < 16; i++) {
        float t = 0;
        for (int a = 0; a < 4; a++) t += (px[i][a] - mean[a]) * ax[a];
        t /= l2 > 1e-6f ? l2 : 1;
        if (t < tmin) tmin = t; if (t > tmax) tmax = t;
    }
    if (l2 <= 1e-6f) tmin = tmax = 0;
    float v0[4], v1[4];
    for (int a = 0; a < 4; a++) {
        v0[a] = mean[a] + tmin * ax[a]; v1[a] = mean[a] + tmax * ax[a];
        if (v0[a] < 0) v0[a] = 0; if (v0[a] > 255) v0[a] = 255;
        if (v1[a] < 0) v1[a] = 0; if (v1[a] > 255) v1[a] = 255;
    }
    int c0[4], c1[4], p0, p1, e0[4], e1[4];
    quant(v0, c0, &p0, e0); quant(v1, c1, &p1, e1);
    int pal[16][4], idx[16];
    for (int j = 0; j < 16; j++) for (int a = 0; a < 4; a++) pal[j][a] = ((64 - W4[j]) * e0[a] + W4[j] * e1[a] + 32) >> 6;
    for (int i = 0; i < 16; i++) {
        int best = 1 << 30, bj = 0;
        for (int j = 0; j < 16; j++) {
            int d = 0;
            for (int a = 0; a < 4; a++) { int x = pal[j][a] - px[i][a]; d += x * x; }
            if (d < best) { best = d; bj = j; }
        }
        idx[i] = bj;
    }
    if (idx[0] & 8) {                                       // anchor index has 3 bits: its top bit must be 0
        int t[4]; memcpy(t, c0, sizeof t); memcpy(c0, c1, sizeof t); memcpy(c1, t, sizeof t);
        int tp = p0; p0 = p1; p1 = tp;
        for (int i = 0; i < 16; i++) idx[i] = 15 - idx[i];
    }
    memset(out, 0, 16);
    int bit = 0;
    put(out, &bit, 1u << 6, 7);
    for (int a = 0; a < 4; a++) { put(out, &bit, (uint32_t)c0[a], 7); put(out, &bit, (uint32_t)c1[a], 7); }
    put(out, &bit, (uint32_t)p0, 1); put(out, &bit, (uint32_t)p1, 1);
    put(out, &bit, (uint32_t)idx[0], 3);
    for (int i = 1; i < 16; i++) put(out, &bit, (uint32_t)idx[i], 4);
}
// The Vault's icon texture is GPU-swizzled: block (x, y) of the 64x64 blocks sits at block address bits
// y0 y1 x0 x1 y2 x2 y3 x3 x4 x5 y4 y5 (bit 0 first). Found from the game's own icon (decodes cleanly only this way).
static uint32_t swz(uint32_t x, uint32_t y) {
    return ((y & 1) << 0) | ((y >> 1 & 1) << 1) | ((x & 1) << 2) | ((x >> 1 & 1) << 3) | ((y >> 2 & 1) << 4) |
           ((x >> 2 & 1) << 5) | ((y >> 3 & 1) << 6) | ((x >> 3 & 1) << 7) | ((x >> 4 & 1) << 8) | ((x >> 5 & 1) << 9) |
           ((y >> 4 & 1) << 10) | ((y >> 5 & 1) << 11);
}
static void bc7_encode(const uint8_t *rgba, uint8_t *out) {   // N x N RGBA -> (N/4)^2 blocks in the texture's order
    uint8_t px[16][4];
    for (int by = 0; by < N / 4; by++)
        for (int bx = 0; bx < N / 4; bx++) {
            for (int y = 0; y < 4; y++) for (int x = 0; x < 4; x++)
                memcpy(px[y * 4 + x], rgba + ((by * 4 + y) * N + bx * 4 + x) * 4, 4);
            bc7_block(px, out + swz((uint32_t)bx, (uint32_t)by) * 16);
        }
}

// BC1's tiled order (8-byte blocks): block address bits x0 y0 y1 x1 x2 y2 x3 y3 x4 x5 y4 y5 (bit 0 first; found from
// the game's own BC1 station icons: the only order that decodes them cleanly)
static uint32_t swz1(uint32_t x, uint32_t y) {
    return ((x & 1) << 0) | ((y & 1) << 1) | ((y >> 1 & 1) << 2) | ((x >> 1 & 1) << 3) | ((x >> 2 & 1) << 4) |
           ((y >> 2 & 1) << 5) | ((x >> 3 & 1) << 6) | ((y >> 3 & 1) << 7) | ((x >> 4 & 1) << 8) | ((x >> 5 & 1) << 9) |
           ((y >> 4 & 1) << 10) | ((y >> 5 & 1) << 11);
}
// A BC1 texture -> BC7 in our texture's order: some stations' icons are BC1
void cover_bc1_to_bc7(const uint8_t *bc1, uint8_t *bc7) {
    static uint8_t rgba[N * N * 4];
    for (int by = 0; by < N / 4; by++)
        for (int bx = 0; bx < N / 4; bx++) {
            const uint8_t *b = bc1 + swz1((uint32_t)bx, (uint32_t)by) * 8;
            uint16_t c0 = (uint16_t)(b[0] | b[1] << 8), c1 = (uint16_t)(b[2] | b[3] << 8);
            uint8_t c[4][4];
            for (int k = 0; k < 2; k++) { uint16_t v = k ? c1 : c0;
                c[k][0] = (uint8_t)((v >> 11 & 31) * 255 / 31); c[k][1] = (uint8_t)((v >> 5 & 63) * 255 / 63); c[k][2] = (uint8_t)((v & 31) * 255 / 31); c[k][3] = 255; }
            for (int j = 0; j < 3; j++) {
                if (c0 > c1) { c[2][j] = (uint8_t)((2 * c[0][j] + c[1][j]) / 3); c[3][j] = (uint8_t)((c[0][j] + 2 * c[1][j]) / 3); }
                else { c[2][j] = (uint8_t)((c[0][j] + c[1][j]) / 2); c[3][j] = 0; }
            }
            c[2][3] = 255; c[3][3] = c0 > c1 ? 255 : 0;
            uint32_t idx = (uint32_t)(b[4] | b[5] << 8 | b[6] << 16 | (uint32_t)b[7] << 24);
            for (int i = 0; i < 16; i++) memcpy(rgba + ((by * 4 + i / 4) * N + bx * 4 + i % 4) * 4, c[idx >> (2 * i) & 3], 4);
        }
    bc7_encode(rgba, bc7);
}

// ---- fetch + decode ----
// cover of the track, else of its album (the source decides) -> N x N RGBA (centre square, bilinear)
static int fetch(const source *src, const char *id, const char *album, uint8_t *rgba) {
    size_t len = 0;
    uint8_t *img = src && src->cover ? src->cover(id, album, &len) : NULL;
    if (!img || !len) { free(img); return -2; }
    int w = 0, h = 0, n = 0;
    uint8_t *px = stbi_load_from_memory(img, (int)len, &w, &h, &n, 4);
    free(img);
    if (!px || w < 1 || h < 1) { if (px) stbi_image_free(px); return -3; }
    int s = w < h ? w : h, ox = (w - s) / 2, oy = (h - s) / 2;
    for (int y = 0; y < N; y++)
        for (int x = 0; x < N; x++) {
            float fx = (x + 0.5f) * s / N - 0.5f + ox, fy = (y + 0.5f) * s / N - 0.5f + oy;
            if (fx < 0) fx = 0;
            if (fy < 0) fy = 0;
            int x0 = (int)fx, y0 = (int)fy;
            int x1 = x0 + 1 < w ? x0 + 1 : x0, y1 = y0 + 1 < h ? y0 + 1 : y0;
            float ax = fx - x0, ay = fy - y0;
            for (int c = 0; c < 3; c++) {
                float v = (1 - ay) * ((1 - ax) * px[(y0 * w + x0) * 4 + c] + ax * px[(y0 * w + x1) * 4 + c]) +
                          ay * ((1 - ax) * px[(y1 * w + x0) * 4 + c] + ax * px[(y1 * w + x1) * 4 + c]);
                rgba[(y * N + x) * 4 + c] = (uint8_t)(v + 0.5f);
            }
            rgba[(y * N + x) * 4 + 3] = 255;
        }
    stbi_image_free(px);
    return 0;
}

static uint8_t g_plain[N * N];               // the plain radio picture (BC7): no album art, a station's icon not loaded
// The picture the phone app shows (phone/app.c: Now Playing and the home screen card): COVER_FILE, the same 64 KB BC7
// (picture.bc7()'s tiled order), replaced whole (a rename). NULL removes it. The main thread only (main.c art_tick,
// cover_start / cover_stop): it follows the station picture, album art or a game station's.
void cover_publish(const uint8_t *bc7) {
    static uint8_t last[N * N]; static int have = -1;   // -1: not known (an old run's file may be there)
    if (!bc7) { if (have) remove(COVER_FILE); have = 0; return; }
    if (have > 0 && !memcmp(last, bc7, sizeof last)) return;
    FILE *f = fopen(COVER_FILE ".tmp", "wb"); if (!f) return;
    size_t n = fwrite(bc7, 1, sizeof last, f); fclose(f);
    if (n != sizeof last || rename(COVER_FILE ".tmp", COVER_FILE)) { remove(COVER_FILE ".tmp"); return; }
    memcpy(last, bc7, sizeof last); have = 1;
}
static uint8_t g_pic[N * N]; static int g_pic_seq, g_pic_taken;   // the picture for main.c (under g_mx), new while seq != taken
static void pic_put(const uint8_t *bc7) {
    pthread_mutex_lock(&g_mx); memcpy(g_pic, bc7, sizeof g_pic); g_pic_seq++; pthread_mutex_unlock(&g_mx);
}
int cover_take(unsigned char *bc7) {
    pthread_mutex_lock(&g_mx);
    int r = g_pic_seq != g_pic_taken;
    if (r) { memcpy(bc7, g_pic, sizeof g_pic); g_pic_taken = g_pic_seq; }
    pthread_mutex_unlock(&g_mx);
    return r;
}
const unsigned char *cover_plain(void) { return g_plain; }
void kwrap_name(const char *name) __attribute__((weak));   // (kwrap.c: the console build only)
static void *thread(void *arg) {
    if (kwrap_name) kwrap_name("cover");
    static uint8_t rgba[N * N * 4], bc7[N * N];
    while (!atomic_load(&g_quit)) {
        static char id[KEYN], album[KEYN], name[NAMEN]; const source *src; int seq;
        pthread_mutex_lock(&g_mx);
        seq = g_seq; src = g_want_src; memcpy(id, g_want, sizeof id); memcpy(album, g_want_album, sizeof album); memcpy(name, g_want_name, sizeof name);
        pthread_mutex_unlock(&g_mx);
        if (seq != g_done_seq && id[0]) {
            g_done_seq = seq;
            int r = fetch(src, id, album, rgba);
            if (seq != g_seq) continue;                     // already skipped to another track
            if (r == 0) { bc7_encode(rgba, bc7); pic_put(bc7); if (g_log) g_log("cover: album art ready"); }
            else if (!emoji_cover(name, rgba, N)) { bc7_encode(rgba, bc7); pic_put(bc7); if (g_log) g_log("cover: none for this track (%d): its name's emoji", r); }
            else { pic_put(g_plain); if (g_log) g_log("cover: none for this track (%d): the plain radio picture", r); }
        }
        usleep(100000);
    }
    return arg;
}

// A plain radio picture (dark tile, a dot and two pairs of broadcast arcs in the phone's red) for a game station whose
// own icon the game hasn't loaded (it loads them as the radio wheel shows them).
static void generic_radio(uint8_t *rgba) {
    const float cx = 127.5f, cy = 127.5f;
    for (int y = 0; y < N; y++)
        for (int x = 0; x < N; x++) {
            float dx = x - cx, dy = y - cy, r = sqrtf(dx * dx + dy * dy), a = 0;
            float side = fabsf(dx) / (r + 1e-3f);             // cos of the angle to the horizontal
            if (r < 18) a = 1;
            for (int k = 1; k <= 2; k++) {                     // arcs at 48 / 84 px, 12 px thick, +-50 degrees
                float d = fabsf(r - (k == 1 ? 48.0f : 84.0f));
                if (d < 6.5f && side > 0.64f) { float e = 6.5f - d; a = a > e ? a : (e > 1 ? 1 : e); }
            }
            if (a > 1) a = 1;
            uint8_t *p = rgba + (y * N + x) * 4;
            p[0] = (uint8_t)(28 + a * (255 - 28)); p[1] = (uint8_t)(28 + a * (59 - 28)); p[2] = (uint8_t)(30 + a * (48 - 30)); p[3] = 255;
        }
}

int cover_start(void (*log)(const char *fmt, ...)) {
    g_log = log;
    { static uint8_t rgba[N * N * 4]; generic_radio(rgba); bc7_encode(rgba, g_plain); }
    cover_publish(NULL);   // (an old run's picture)
    atomic_store(&g_quit, 0);
    if (pthread_create(&g_th, NULL, thread, NULL)) return -1;
    atomic_store(&g_running, 1);
    return 0;
}
void cover_track(const source *src, const char *item_id, const char *album_id, const char *name) {
    pthread_mutex_lock(&g_mx);
    g_want_src = src;
    snprintf(g_want_name, sizeof g_want_name, "%s", name ? name : "");
    snprintf(g_want, sizeof g_want, "%s", item_id);
    snprintf(g_want_album, sizeof g_want_album, "%s", album_id ? album_id : "");
    g_seq++;
    pthread_mutex_unlock(&g_mx);
}
void cover_stop(void) {
    if (!atomic_load(&g_running)) return;
    atomic_store(&g_quit, 1);
    pthread_join(g_th, NULL);
    atomic_store(&g_running, 0);
    cover_publish(NULL);   // the phone app's own picture again
}
