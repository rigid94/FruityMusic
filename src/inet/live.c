// live.c - see live.h
// GPL-3.0-or-later (see LICENSE).
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswresample/swresample.h>
#include "hls.h"
#include "live.h"
#include "web.h"

#define RATE  48000
#define CAP   (RATE * 20)           // sound kept ahead at most, in frames (a slow or bursty connection rides on it)
#define START (RATE * 3)            // sound there must be before it starts
#define AGAIN (RATE * 5)            // and before it goes on after running dry
#define STALL 10000                 // ms without a byte: the station is gone
#define SLOW 15000                  // ms connecting without enough sound: live_state says so
#define TITLE 192

enum { E_QUIT, E_DROP, E_TRY, E_NEVER };   // what ended a connection. DROP: it played. TRY: later perhaps. NEVER: can't be played

struct live {
    pthread_mutex_t mu; pthread_cond_t cv; int refs, quit;   // (mu) from here to `log`
    int state; char why[120], info[96];
    long w, r; int primed; long dry, drops; int64_t dial_t;   // dial_t: when the last try began (ms)
    struct { long at; char s[TITLE]; } t[8]; int tn, tseq; char now[TITLE], last[TITLE];   // titles due at a frame; heard; last seen
    int16_t *q;                     // CAP frames
    // the thread's own
    void (*log)(const char *, ...); char url[WEB_URL]; long got; char err[120];
    nconn *c; uint8_t in[16384]; int at, n, chunked, metaint, meta_left; long chunk_left; long long body_left;   // body_left: -1 unknown
    int hls, bad; web *w2; char list[WEB_URL]; long next; hls_list *pl; char *text; int64_t loaded, moved; uint8_t *piece; size_t piece_n, piece_at;
};
static atomic_int g_threads;
int live_threads(void) { return atomic_load(&g_threads); }
static int64_t now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000; }
static int quit(live *l) { pthread_mutex_lock(&l->mu); int q = l->quit; pthread_mutex_unlock(&l->mu); return q; }
static void nap(live *l, int ms) { for (int64_t end = now_ms() + ms; now_ms() < end && !quit(l); ) usleep(20000); }
static void state(live *l, int s, const char *why) { pthread_mutex_lock(&l->mu); l->state = s; snprintf(l->why, sizeof l->why, "%s", why); pthread_mutex_unlock(&l->mu); }
#define LOG(...) do { if (l->log && !quit(l)) l->log(__VA_ARGS__); } while (0)
#define ERR(...) snprintf(l->err, sizeof l->err, __VA_ARGS__)

// ---- titles
static int utf8_ok(const char *s) {
    for (const unsigned char *p = (const unsigned char *)s; *p; ) {
        int k = *p < 0x80 ? 0 : *p >= 0xC2 && *p < 0xE0 ? 1 : *p >= 0xE0 && *p < 0xF0 ? 2 : *p >= 0xF0 && *p < 0xF5 ? 3 : -1;
        if (k < 0) return 0;
        for (p++; k; k--, p++) if ((*p & 0xC0) != 0x80) return 0;
    }
    return 1;
}
// heard once what is decoded by now has played
static void title(live *l, const char *s) {
    char raw[TITLE * 2], o[TITLE]; size_t n = 0;
    while (*s == ' ' || *s == '-') s++;              // (" - " alone: nothing known)
    snprintf(raw, sizeof raw, "%s", s);
    char *x = strstr(raw, "text=\"");                // an ad server's: Artist - text="Song" song_spot="M" ...
    if (x) { char *q = strchr(x + 6, '"'); if (q) *q = 0; memmove(x, x + 6, strlen(x + 6) + 1); }
    int utf8 = utf8_ok(raw);
    for (const unsigned char *p = (const unsigned char *)raw; *p && n + 4 < sizeof o; p++) {
        if (*p < ' ' || *p == 0x7F) { o[n++] = ' '; continue; }
        if (utf8 || *p < 0x80) o[n++] = (char)*p;
        else { o[n++] = (char)(0xC0 | *p >> 6); o[n++] = (char)(0x80 | (*p & 63)); }   // Latin-1
    }
    if (n + 4 >= sizeof o) while (n && ((unsigned char)o[n - 1] & 0x80)) { if (((unsigned char)o[--n] & 0xC0) == 0xC0) break; }   // (no half letter)
    while (n && (o[n - 1] == ' ' || o[n - 1] == '-')) n--;
    o[n] = 0;
    int letters = 0;                                 // ("2015 - 2015", "289486 - 407886": a station's numbers, not a song)
    for (size_t i = 0; i < n && !letters; i++) letters = ((unsigned char)o[i] >= 0x80) || ((o[i] | 32) >= 'a' && (o[i] | 32) <= 'z');
    if (!letters) n = 0, o[0] = 0;
    pthread_mutex_lock(&l->mu);
    if (strcmp(o, l->last)) {
        memcpy(l->last, o, n + 1);
        if (l->tn == 8) { memmove(l->t, l->t + 1, 7 * sizeof l->t[0]); l->tn--; }
        l->t[l->tn].at = l->w; memcpy(l->t[l->tn++].s, o, n + 1);
    }
    pthread_mutex_unlock(&l->mu);
}
static void id3_text(const uint8_t *p, size_t n, char *o, size_t on) {   // a text frame's body -> UTF-8
    size_t k = 0; o[0] = 0; if (!n) return;
    int enc = p[0]; p++; n--;
    if (enc == 1 || enc == 2) {
        int be = enc == 2;
        if (n >= 2 && p[0] == 0xFF && p[1] == 0xFE) { be = 0; p += 2; n -= 2; } else if (n >= 2 && p[0] == 0xFE && p[1] == 0xFF) { be = 1; p += 2; n -= 2; }
        for (; n >= 2 && k + 4 < on; p += 2, n -= 2) {
            unsigned c = be ? (unsigned)p[0] << 8 | p[1] : (unsigned)p[1] << 8 | p[0]; if (!c) break;
            if (c >= 0xD800 && c < 0xE000) c = '?';
            if (c < 0x80) o[k++] = (char)c;
            else if (c < 0x800) { o[k++] = (char)(0xC0 | c >> 6); o[k++] = (char)(0x80 | (c & 63)); }
            else { o[k++] = (char)(0xE0 | c >> 12); o[k++] = (char)(0x80 | (c >> 6 & 63)); o[k++] = (char)(0x80 | (c & 63)); }
        }
    } else for (; n && *p && k + 1 < on; p++, n--) o[k++] = (char)*p;
    o[k] = 0;
}
static void id3(live *l, const uint8_t *p, size_t n) {   // HLS: the song as an ID3 tag
    if (n < 20 || memcmp(p, "ID3", 3) || p[3] < 3 || p[3] > 4) return;
    size_t len = (size_t)(p[6] & 127) << 21 | (size_t)(p[7] & 127) << 14 | (size_t)(p[8] & 127) << 7 | (p[9] & 127);
    if (len + 10 < n) n = len + 10;
    char t[TITLE] = "", a[TITLE] = "", o[TITLE * 2 + 4]; int v4 = p[3] == 4;
    for (size_t i = 10; i + 10 < n && p[i]; ) {
        const uint8_t *f = p + i;
        size_t k = v4 ? (size_t)(f[4] & 127) << 21 | (size_t)(f[5] & 127) << 14 | (size_t)(f[6] & 127) << 7 | (f[7] & 127)
                      : (size_t)f[4] << 24 | (size_t)f[5] << 16 | (size_t)f[6] << 8 | f[7];
        if (k > n - i - 10) break;
        if (!memcmp(f, "TIT2", 4)) id3_text(f + 10, k, t, sizeof t);
        if (!memcmp(f, "TPE1", 4)) id3_text(f + 10, k, a, sizeof a);
        i += 10 + k;
    }
    if (!t[0]) return;
    snprintf(o, sizeof o, "%s%s%s", a, a[0] ? " - " : "", t); title(l, o);
}

// ---- the stream's bytes: straight from the server
static int raw_fill(live *l) {                       // 1, 0: the end
    for (int64_t t0 = now_ms(); !quit(l); ) {
        int k = net_read(l->c, l->in, sizeof l->in, 200);
        if (k > 0) { l->at = 0; l->n = k; return 1; }
        if (k == NET_TIMEOUT) { if (now_ms() - t0 < STALL) continue; ERR("it stopped sending"); return 0; }
        ERR("%s", k == NET_CLOSED ? "it closed the connection" : net_strerror(k)); return 0;
    }
    return 0;
}
static int raw(live *l, uint8_t *o, int n) {
    if (l->at == l->n && !raw_fill(l)) return 0;
    if (n > l->n - l->at) n = l->n - l->at;
    if (o) memcpy(o, l->in + l->at, (size_t)n);
    l->at += n; return n;
}
static int line(live *l, char *o, int n) {           // without its end. 0, -1: the end or too long
    int k = 0; uint8_t b;
    while (raw(l, &b, 1)) {
        if (b == '\n') { while (k && o[k - 1] == '\r') k--; o[k] = 0; return 0; }
        if (k + 1 >= n) return -1;
        o[k++] = (char)b;
    }
    return -1;
}
static int body(live *l, uint8_t *o, int n) {
    if (l->chunked) {
        if (!l->chunk_left) {
            char s[64]; if (line(l, s, sizeof s)) return 0;
            if (!s[0] && line(l, s, sizeof s)) return 0;   // (the last chunk's line end)
            char *e; l->chunk_left = strtol(s, &e, 16);
            if (e == s || l->chunk_left < 0) { ERR("a bad answer"); l->chunk_left = 0; return 0; }
            if (!l->chunk_left) { ERR("it ended the stream"); return 0; }
        }
        if (n > l->chunk_left) n = (int)l->chunk_left;
    }
    if (l->body_left >= 0) { if (!l->body_left) { ERR("it ended the stream"); return 0; } if (n > l->body_left) n = (int)l->body_left; }
    n = raw(l, o, n);
    if (l->chunked) l->chunk_left -= n;
    if (l->body_left >= 0) l->body_left -= n;
    return n;
}
static int sound(live *l, uint8_t *o, int n) {       // the song titles taken out: after every metaint bytes, a length / 16 and text
    if (!l->metaint) return body(l, o, n);
    if (!l->meta_left) {
        uint8_t b; if (!body(l, &b, 1)) return 0;
        char m[255 * 16 + 1]; int want = b * 16, k = 0;
        while (k < want) { int g = body(l, (uint8_t *)m + k, want - k); if (!g) return 0; k += g; }
        m[k] = 0;
        char *s = strstr(m, "StreamTitle='");
        if (s) { s += 13; char *e = strstr(s, "';"); if (!e) e = strrchr(s, '\''); if (e) *e = 0; title(l, s); }
        l->meta_left = l->metaint;
    }
    if (n > l->meta_left) n = l->meta_left;
    n = body(l, o, n); l->meta_left -= n; return n;
}

// ---- the stream's bytes: HLS, piece by piece
static int hls_next(live *l) {                       // the next piece into l->piece. 1, 0: the end
    free(l->piece); l->piece = NULL; l->piece_n = l->piece_at = 0;
    while (!quit(l)) {
        for (int i = 0; l->text && i < l->pl->n && !quit(l); i++) {
            hls_piece *p = &l->pl->p[i]; if (p->seq < l->next) continue;
            char ref[WEB_URL], u[WEB_URL]; http_resp r; int e = NET_EPROTO;
            l->next = p->seq + 1; l->moved = now_ms();
            if (p->url_n >= (int)sizeof ref) continue;
            memcpy(ref, l->text + p->url_at, (size_t)p->url_n); ref[p->url_n] = 0; web_join(l->list, ref, u, sizeof u);
            for (int k = 0; k < 2 && !quit(l); k++) { e = web_get(l->w2, u, NULL, &r, 8 << 20, NULL); if (e == NET_OK) break; nap(l, 200); }
            if (e != NET_OK || r.status / 100 != 2 || !r.len) {
                if (e == NET_OK) { ERR("a piece: HTTP %d", r.status); http_resp_free(&r); } else ERR("a piece: %s", net_strerror(e));
                if (++l->bad >= 6) return 0;
                continue;
            }
            l->bad = 0; free(r.headers); l->piece = (uint8_t *)r.body; l->piece_n = r.len; l->got += (long)r.len;
            if (p->title[0]) title(l, p->title); else id3(l, l->piece, l->piece_n);
            return 1;
        }
        if (quit(l)) break;
        if (l->text && l->pl->ended) { ERR("the stream ended"); return 0; }
        if (now_ms() - l->moved > 30000) { ERR("its playlist stands still"); return 0; }
        int64_t due = l->loaded + (int64_t)(l->pl->target * 500); if (due > now_ms()) nap(l, (int)(due - now_ms()));
        if (quit(l)) break;
        http_resp r; int e = web_get(l->w2, l->list, NULL, &r, 1 << 20, NULL); l->loaded = now_ms();
        if (e != NET_OK || r.status != 200) {
            if (e == NET_OK) { ERR("its playlist: HTTP %d", r.status); http_resp_free(&r); } else ERR("its playlist: %s", net_strerror(e));
            if (++l->bad >= 6) return 0;
            nap(l, 1000); continue;
        }
        free(l->text); l->text = r.body; free(r.headers); hls_parse(l->text, l->pl);
        if (l->pl->n && (l->next < l->pl->p[0].seq || l->next > l->pl->p[l->pl->n - 1].seq + 60)) l->next = l->pl->p[0].seq;   // (missed some; the count began again)
    }
    return 0;
}
static int feed(void *a, uint8_t *o, int n) {        // FFmpeg asks for bytes
    live *l = a; int k;
    if (l->hls) {
        if (l->piece_at == l->piece_n && !hls_next(l)) return AVERROR_EOF;
        size_t left = l->piece_n - l->piece_at; k = left < (size_t)n ? (int)left : n;
        memcpy(o, l->piece + l->piece_at, (size_t)k); l->piece_at += (size_t)k; l->got += k; return k;
    }
    k = sound(l, o, n); l->got += k;
    return k > 0 ? k : AVERROR_EOF;
}

// ---- connecting
static void hang_up(live *l) {
    net_close(l->c); l->c = NULL; l->at = l->n = 0;
    web_free(l->w2); l->w2 = NULL; free(l->text); l->text = NULL; free(l->piece); l->piece = NULL; l->piece_n = l->piece_at = 0;
}
static const char *plain(int e) {                    // for the phone
    switch (e) {
    case NET_ECERT: return "its certificate isn't trusted";
    case NET_ECLOCK: return "its certificate has expired (or the console's date is wrong)";
    case NET_EPROTO: case NET_ETLS: case NET_ETOOBIG: return "it isn't answering as a station should";
    default: return "it isn't answering";
    }
}
static int hls_start(live *l, const char *text, const char *from) {   // E_DROP: ready
    char ref[WEB_URL];
    if (!(l->w2 = web_new(6000))) return E_TRY;
    int p = hls_pick(text, ref, sizeof ref);
    snprintf(l->list, sizeof l->list, "%s", from);
    if (!p) { ERR("its playlist has no sound in it"); return E_NEVER; }
    if (p < 0) { if (!(l->text = strdup(text))) return E_TRY; }
    else {
        http_resp r; web_join(from, ref, ref, sizeof ref);
        int e = web_get(l->w2, ref, NULL, &r, 1 << 20, l->list);
        if (e != NET_OK) { ERR("%s", plain(e)); return e == NET_ECERT || e == NET_ECLOCK ? E_NEVER : E_TRY; }
        if (r.status != 200) { ERR("it answers HTTP %d", r.status); http_resp_free(&r); return E_TRY; }
        l->text = r.body; free(r.headers);
    }
    hls_parse(l->text, l->pl); l->loaded = l->moved = now_ms(); l->bad = 0; l->hls = 1;
    if (l->pl->why) { ERR("%s", l->pl->why); return E_NEVER; }
    int n = l->pl->n; l->next = !n ? 0 : l->pl->p[l->pl->ended || n <= 3 ? 0 : n - 3].seq;   // three pieces from the live end
    return E_DROP;
}
// connects to l->url. type: what the server says it sends. E_DROP: l->c (or HLS) gives the sound
static int dial(live *l, char *type, size_t tn) {
    char url[WEB_URL], host[200], path[WEB_URL], s[4096]; int tls, port, lists = 0;
    snprintf(url, sizeof url, "%s", l->url);
    for (int hop = 0; hop < 7; hop++) {
        hang_up(l); l->hls = l->chunked = l->metaint = 0; l->chunk_left = 0; l->body_left = -1; type[0] = 0;
        if (web_split(url, &tls, host, &port, path)) { ERR("it has no usable address"); return E_NEVER; }
        int e; char why[200];
        if (!(l->c = net_open(host, port, tls, 8000, &e, why, sizeof why))) {
            LOG("inet: %s", why); ERR("%s", plain(e)); return e == NET_ECERT || e == NET_ECLOCK ? E_NEVER : E_TRY;
        }
        if (quit(l)) return E_QUIT;
        char p[16] = ""; if (port != (tls ? 443 : 80)) snprintf(p, sizeof p, ":%d", port);
        int k = snprintf(s, sizeof s, "GET %s HTTP/1.1\r\nHost: %s%s\r\n" WEB_AGENT "Accept: */*\r\nIcy-MetaData: 1\r\nConnection: close\r\n\r\n", path, host, p);
        if ((e = net_write(l->c, s, (size_t)k)) != NET_OK) { ERR("%s", plain(e)); return E_TRY; }
        if (line(l, s, sizeof s)) { ERR("it isn't answering"); return quit(l) ? E_QUIT : E_TRY; }
        int st = 0;
        if (sscanf(s, "ICY %d", &st) != 1 && sscanf(s, "HTTP/%*d.%*d %d", &st) != 1) { ERR("it isn't answering as a station should"); return E_TRY; }
        char to[WEB_URL] = ""; long long len = -1;
        for (int h = 0; ; h++) {
            if (h > 200 || line(l, s, sizeof s)) { ERR("it isn't answering as a station should"); return quit(l) ? E_QUIT : E_TRY; }
            if (!s[0]) break;
            char *v = strchr(s, ':'); if (!v) continue;
            *v++ = 0; while (*v == ' ') v++;
            if (!strcasecmp(s, "Location")) snprintf(to, sizeof to, "%s", v);
            else if (!strcasecmp(s, "Content-Type")) snprintf(type, tn, "%s", v);
            else if (!strcasecmp(s, "Content-Length")) len = atoll(v);
            else if (!strcasecmp(s, "Transfer-Encoding")) l->chunked = strcasestr(v, "chunked") != NULL;
            else if (!strcasecmp(s, "icy-metaint")) { l->metaint = atoi(v); if (l->metaint < 0 || l->metaint > 1 << 20) l->metaint = 0; }
        }
        if (st >= 300 && st < 400 && to[0]) { web_join(url, to, url, sizeof url); continue; }
        if (st / 100 != 2) { ERR("it answers HTTP %d", st); return st == 404 || st == 410 || st == 401 || st == 403 ? E_NEVER : E_TRY; }
        l->body_left = len; l->meta_left = l->metaint;
        const char *q = strchr(path, '?'); size_t pl = q ? (size_t)(q - path) : strlen(path);
        int m3u = strcasestr(type, "mpegurl") || strcasestr(type, "scpls") || strcasestr(type, "pls+xml");
        if (!m3u && strncasecmp(type, "audio/", 6))
            m3u = (pl > 5 && !strncasecmp(path + pl - 5, ".m3u8", 5)) || (pl > 4 && (!strncasecmp(path + pl - 4, ".m3u", 4) || !strncasecmp(path + pl - 4, ".pls", 4)));
        if (!m3u) {
            if (!strncasecmp(type, "text/html", 9)) { ERR("its address is a web page, not a stream"); return E_NEVER; }
            return E_DROP;
        }
        l->metaint = 0;
        char *t = malloc(256 * 1024 + 1); int tl = 0, g; if (!t) return E_TRY;
        while (tl < 256 * 1024 && (g = body(l, (uint8_t *)t + tl, 256 * 1024 - tl)) > 0) tl += g;
        t[tl] = 0;
        if (quit(l)) { free(t); return E_QUIT; }
        if (strstr(t, "#EXT-X-")) { net_close(l->c); l->c = NULL; e = hls_start(l, t, url); free(t); return e; }
        char *a = strcasestr(t, "http://"), *b = strcasestr(t, "https://"); if (!a || (b && b < a)) a = b;   // .m3u, .pls: the first address
        if (!a || ++lists > 2) { free(t); ERR("its playlist is empty"); return E_NEVER; }
        a[strcspn(a, "\r\n \t\"<")] = 0; snprintf(url, sizeof url, "%s", a); free(t);
    }
    ERR("it redirects in circles"); return E_NEVER;
}

// ---- decoding
typedef struct { SwrContext *s; int rate, fmt, ch; uint8_t *buf; int cap; } conv;
static int push(live *l, conv *v, const AVFrame *f) {   // 0, -1: closing
    if (!v->s || v->rate != f->sample_rate || v->fmt != f->format || v->ch != f->ch_layout.nb_channels) {
        swr_free(&v->s); v->rate = f->sample_rate; v->fmt = f->format; v->ch = f->ch_layout.nb_channels;
        AVChannelLayout in = {0}, out = v->ch == 1 ? (AVChannelLayout)AV_CHANNEL_LAYOUT_MONO : (AVChannelLayout)AV_CHANNEL_LAYOUT_STEREO;
        if (f->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC) av_channel_layout_default(&in, v->ch); else av_channel_layout_copy(&in, &f->ch_layout);
        int e = swr_alloc_set_opts2(&v->s, &out, AV_SAMPLE_FMT_S16, RATE, &in, f->format, f->sample_rate, 0, NULL);
        av_channel_layout_uninit(&in);
        if (e < 0 || swr_init(v->s) < 0) { swr_free(&v->s); return 0; }
    }
    int max = swr_get_out_samples(v->s, f->nb_samples);
    if (max > v->cap) { free(v->buf); v->cap = 0; if (!(v->buf = malloc((size_t)max * 4))) return 0; v->cap = max; }
    int n = swr_convert(v->s, &v->buf, max, (const uint8_t **)f->extended_data, f->nb_samples);
    const int16_t *p = (const int16_t *)v->buf;
    pthread_mutex_lock(&l->mu); l->state = LIVE_PLAYING; l->why[0] = 0; pthread_mutex_unlock(&l->mu);
    for (int i = 0; i < n; ) {
        pthread_mutex_lock(&l->mu);
        while (!l->quit && l->w - l->r >= CAP) pthread_cond_wait(&l->cv, &l->mu);
        if (l->quit) { pthread_mutex_unlock(&l->mu); return -1; }
        long room = CAP - (l->w - l->r);
        for (; i < n && room; i++, room--, l->w++) {
            int16_t *o = l->q + (l->w % CAP) * 2;
            if (v->ch == 1) o[0] = o[1] = p[i]; else { o[0] = p[2 * i]; o[1] = p[2 * i + 1]; }
        }
        pthread_mutex_unlock(&l->mu);
    }
    return 0;
}
static void tag_title(live *l, AVDictionary *m) {    // Ogg: each song's own tags
    AVDictionaryEntry *t = av_dict_get(m, "title", NULL, 0), *a = av_dict_get(m, "artist", NULL, 0); char o[TITLE * 2 + 4];
    if (!t || !t->value[0]) return;
    snprintf(o, sizeof o, "%.*s%s%.*s", TITLE, a ? a->value : "", a && a->value[0] ? " - " : "", TITLE, t->value); title(l, o);
}
static int decode(live *l, const char *type) {       // until the stream ends. E_*
    int res = E_TRY, idx = -1, bad = 0; long frames = 0;
    uint8_t *b = av_malloc(8192); AVIOContext *pb = b ? avio_alloc_context(b, 8192, 0, l, feed, NULL, NULL) : NULL;
    AVFormatContext *ic = avformat_alloc_context(); AVCodecContext *cc = NULL; AVPacket *pk = av_packet_alloc(); AVFrame *f = av_frame_alloc(); conv v = {0};
    if (!pb) av_free(b);
    if (!pb || !ic || !pk || !f) goto out;
    pb->seekable = 0; ic->pb = pb; ic->flags |= AVFMT_FLAG_CUSTOM_IO; ic->max_analyze_duration = AV_TIME_BASE / 2;
    const AVInputFormat *fm = NULL;
    // what the bytes look like goes before what the server calls them
    if (av_probe_input_buffer2(pb, &fm, "", NULL, 0, 96 * 1024) < 0 || !fm) {
        fm = NULL;
        if (!quit(l) && l->got > 64 * 1024 && (!strncasecmp(type, "audio/", 6) || strcasestr(type, "ogg")))
            fm = av_find_input_format(strcasestr(type, "aac") ? "aac" : strcasestr(type, "ogg") ? "ogg" : strcasestr(type, "flac") ? "flac" : "mp3");
        else if (l->got > 64 * 1024) { ERR("its stream format isn't supported"); res = E_NEVER; }
    }
    if (quit(l)) { res = E_QUIT; goto out; }
    if (!fm) goto out;
    if (avformat_open_input(&ic, "", fm, NULL) < 0) { ic = NULL; if (!l->err[0]) ERR("its stream can't be read"); goto out; }
    if (!strcmp(fm->name, "mpegts")) avformat_find_stream_info(ic, NULL);
    for (unsigned i = 0; idx < 0 && i < ic->nb_streams; i++) if (ic->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) idx = (int)i;
    if (quit(l)) { res = E_QUIT; goto out; }
    if (idx < 0) { ERR("there is no sound in its stream"); goto out; }
    const AVCodec *co = avcodec_find_decoder(ic->streams[idx]->codecpar->codec_id);
    if (!co) { ERR("its sound format isn't supported"); res = E_NEVER; goto out; }
    if (!(cc = avcodec_alloc_context3(co)) || avcodec_parameters_to_context(cc, ic->streams[idx]->codecpar) < 0 || avcodec_open2(cc, co, NULL) < 0) { ERR("its sound can't be decoded"); goto out; }
    cc->pkt_timebase = ic->streams[idx]->time_base;
    tag_title(l, ic->streams[idx]->metadata);
    while (av_read_frame(ic, pk) >= 0) {
        AVStream *st = ic->streams[pk->stream_index];
        if (st->codecpar->codec_id == AV_CODEC_ID_TIMED_ID3) id3(l, pk->data, (size_t)pk->size);
        if (st->event_flags & AVSTREAM_EVENT_FLAG_METADATA_UPDATED) { st->event_flags &= ~AVSTREAM_EVENT_FLAG_METADATA_UPDATED; tag_title(l, st->metadata); }
        if (pk->stream_index != idx) { av_packet_unref(pk); continue; }
        int e = avcodec_send_packet(cc, pk); av_packet_unref(pk);
        if (e < 0 && e != AVERROR(EAGAIN)) { if (++bad > 300) { ERR("its sound can't be decoded"); break; } continue; }
        while ((e = avcodec_receive_frame(cc, f)) >= 0) {
            bad = 0;
            if (f->sample_rate < 4000 || f->sample_rate > 384000 || f->ch_layout.nb_channels < 1) continue;
            if (!frames++ || v.rate != f->sample_rate || v.ch != f->ch_layout.nb_channels) {
                char s[96]; snprintf(s, sizeof s, "%s %d Hz %d ch%s", co->name, f->sample_rate, f->ch_layout.nb_channels, l->hls ? " (HLS)" : "");
                pthread_mutex_lock(&l->mu); memcpy(l->info, s, sizeof s); pthread_mutex_unlock(&l->mu);
                LOG("inet: playing %s", s);
            }
            if (push(l, &v, f)) { res = E_QUIT; goto out; }
        }
        if (e != AVERROR(EAGAIN) && e != AVERROR_EOF && ++bad > 300) { ERR("its sound can't be decoded"); break; }
    }
    res = quit(l) ? E_QUIT : frames > 50 ? E_DROP : E_TRY;
out:
    if (res != E_QUIT && !l->err[0]) ERR("it isn't answering as a station should");
    swr_free(&v.s); free(v.buf); av_frame_free(&f); av_packet_free(&pk); avcodec_free_context(&cc);
    if (ic) avformat_close_input(&ic);
    if (pb) { av_freep(&pb->buffer); avio_context_free(&pb); }
    return res;
}

static void unref(live *l) {
    pthread_mutex_lock(&l->mu); int n = --l->refs; pthread_mutex_unlock(&l->mu);
    if (n) return;
    pthread_mutex_destroy(&l->mu); pthread_cond_destroy(&l->cv); free(l->q); free(l->pl); free(l);
}
static void *run(void *a) {
    live *l = a; static const int WAIT[] = { 1000, 2000, 5000, 10000, 30000 }; int k = 0, played = 0, never = 0; char type[128];
    while (!quit(l)) {
        int64_t t0 = now_ms(); l->err[0] = 0; l->got = 0;
        pthread_mutex_lock(&l->mu); l->dial_t = t0; pthread_mutex_unlock(&l->mu);
        int e = dial(l, type, sizeof type);
        if (e == E_DROP) e = decode(l, type);
        hang_up(l);
        if (e == E_QUIT || quit(l)) break;
        if (e == E_DROP) { played = 1; pthread_mutex_lock(&l->mu); l->drops++; pthread_mutex_unlock(&l->mu); }
        LOG("inet: %s after %lld s: %s", e == E_DROP ? "dropped" : "no sound", (long long)(now_ms() - t0) / 1000, l->err);
        // one that has played may be back in a moment, whatever it answers now; a first refusal is asked once more
        if (e == E_NEVER && !played && ++never > 1) { state(l, LIVE_FAILED, l->err); break; }
        state(l, LIVE_AGAIN, l->err);
        if (now_ms() - t0 > 20000 && e == E_DROP) k = 0;
        nap(l, WAIT[k]); if (k < 4) k++;
    }
    unref(l); atomic_fetch_sub(&g_threads, 1);
    return NULL;
}

// ---- the outside
live *live_open(const char *url, void (*log)(const char *, ...)) {
    live *l = calloc(1, sizeof *l); if (!l) return NULL;
    av_log_set_level(AV_LOG_QUIET);
    l->q = malloc(CAP * 4); l->pl = calloc(1, sizeof *l->pl); l->log = log; l->refs = 2; snprintf(l->url, sizeof l->url, "%s", url);
    pthread_mutex_init(&l->mu, NULL); pthread_cond_init(&l->cv, NULL);
    pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 1024 * 1024); pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_t th; atomic_fetch_add(&g_threads, 1);
    int e = !l->q || !l->pl || pthread_create(&th, &at, run, l); pthread_attr_destroy(&at);
    if (e) { atomic_fetch_sub(&g_threads, 1); l->refs = 1; unref(l); return NULL; }
    return l;
}
void live_close(live *l) {
    if (!l) return;
    pthread_mutex_lock(&l->mu); l->quit = 1; pthread_cond_broadcast(&l->cv); pthread_mutex_unlock(&l->mu);
    unref(l);
}
long live_read(live *l, int16_t *out, long n) {
    pthread_mutex_lock(&l->mu);
    long have = l->w - l->r, k = 0;
    if (!l->primed && have >= (l->dry ? AGAIN : START)) l->primed = 1;
    if (l->primed) {
        k = have < n ? have : n;
        for (long i = 0; i < k; i++, l->r++) memcpy(out + 2 * i, l->q + (l->r % CAP) * 2, 4);
        if (k < n) { l->primed = 0; l->dry++; }
        int t = 0; while (t < l->tn && l->t[t].at <= l->r) t++;
        if (t) { memcpy(l->now, l->t[t - 1].s, TITLE); l->tseq++; l->tn -= t; memmove(l->t, l->t + t, (size_t)l->tn * sizeof l->t[0]); }
        pthread_cond_signal(&l->cv);
    }
    pthread_mutex_unlock(&l->mu);
    memset(out + 2 * k, 0, (size_t)(n - k) * 4);
    return k;
}
int live_state(live *l, char *why, int wn) {
    pthread_mutex_lock(&l->mu);
    int s = l->state; if (wn) snprintf(why, (size_t)wn, "%s", l->why);
    if (l->primed || (s == LIVE_PLAYING && l->w - l->r >= START)) { s = LIVE_PLAYING; if (wn) why[0] = 0; }   // (what is buffered still plays; ready
                                                                     // but not read: nobody hears it yet, it plays when they do)
    else if (s == LIVE_PLAYING) s = LIVE_CONNECTING;                  // (filling up)
    if (s == LIVE_CONNECTING && l->dial_t && now_ms() - l->dial_t > SLOW && wn) snprintf(why, (size_t)wn, "it's sending too slowly");   // (a trickle: no stall)
    pthread_mutex_unlock(&l->mu); return s;
}
int live_title(live *l, char *o, int n) { pthread_mutex_lock(&l->mu); int s = l->tseq; snprintf(o, (size_t)n, "%s", l->now); pthread_mutex_unlock(&l->mu); return s; }
void live_info(live *l, char *o, int n) { pthread_mutex_lock(&l->mu); snprintf(o, (size_t)n, "%s", l->info); pthread_mutex_unlock(&l->mu); }
void live_stat(live *l, live_stats *s) { pthread_mutex_lock(&l->mu); s->dry = l->dry; s->drops = l->drops; s->ahead = (double)(l->w - l->r) / RATE; s->got = l->got; pthread_mutex_unlock(&l->mu); }   // (got: the thread's, read as it stands)
