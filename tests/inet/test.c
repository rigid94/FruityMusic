// test.c - internet radio's stream code (src/inet: live.c, hls.c, web.c) against fake stations on 127.0.0.1, no
// internet: every format, ICY song titles (split across reads, Latin-1, an ad server's), chunked and plain answers,
// redirects, .m3u / .pls playlists, live HLS, a drop mid-stream, a dead port, a web page, a 404, garbage. Each must give
// the tone (440 Hz) or fail in the plain words the phone shows, and close at once. Built with sanitizers (inet.mk).
// GPL-3.0-or-later (see LICENSE).
#include <arpa/inet.h>
#include <math.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include "hls.h"
#include "live.h"
#include "web.h"

static int g_fail, g_port;
#define CHECK(c, ...) do { if (!(c)) { printf("  FAIL: "); printf(__VA_ARGS__); printf("\n"); g_fail++; } } while (0)
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static void quiet(const char *fmt, ...) { (void)fmt; }

// ---- the fake stations
typedef struct { char *b; size_t n; } blob;
static blob rd(const char *name) {
    char p[256]; snprintf(p, sizeof p, "build/inet_media/%s", name); blob x = {0};
    FILE *f = fopen(p, "rb"); if (!f) { printf("no %s: run tests/inet/media.sh\n", p); exit(2); }
    fseek(f, 0, SEEK_END); x.n = (size_t)ftell(f); fseek(f, 0, SEEK_SET); x.b = malloc(x.n); if (fread(x.b, 1, x.n, f) != x.n) exit(2); fclose(f);
    return x;
}
static blob g_mp3, g_aac, g_ogg, g_flac, g_ts[6];
static int g_drop_n;                 // connections to /drop so far
static double g_hls_t0;
static int put(int s, const void *b, size_t n) {
    for (const char *p = b; n; ) { ssize_t k = send(s, p, n, MSG_NOSIGNAL); if (k <= 0) return -1; p += k; n -= (size_t)k; }
    return 0;
}
static int putf(int s, const char *fmt, ...) { char b[2048]; va_list a; va_start(a, fmt); int n = vsnprintf(b, sizeof b, fmt, a); va_end(a); return put(s, b, (size_t)n); }
// endless sound from a file. metaint: ICY titles every metaint bytes, the next title every 24000 bytes of sound (1.5 s
// at 128 kbit/s). chunked. piece: bytes per send (titles split). maxb: the connection drops after that much sound (0: never)
static void stream(int s, const blob *x, int metaint, int chunked, int piece, double secs, const char *const *titles, long maxb) {
    size_t at = 0; int since = 0, t = 0; long sent = 0; double end = now() + secs;
    while (now() < end && (!maxb || sent < maxb)) {
        char buf[16384]; int n = 0;
        while (n < 4096) {
            if (metaint && since == metaint) {
                char m[512]; int ml = titles ? snprintf(m, sizeof m, "StreamTitle='%s';", titles[t]) : 0; if (titles && titles[t + 1] && sent / 24000 > t) t++;
                int blocks = (ml + 15) / 16; buf[n++] = (char)blocks; memset(buf + n, 0, (size_t)blocks * 16); memcpy(buf + n, m, (size_t)ml); n += blocks * 16; since = 0;
                continue;
            }
            int k = metaint ? metaint - since : 4096; if (k > 4096 - n) k = 4096 - n; if ((size_t)k > x->n - at) k = (int)(x->n - at);
            memcpy(buf + n, x->b + at, (size_t)k); n += k; since += k; sent += k; at = (at + (size_t)k) % x->n;
        }
        if (chunked && putf(s, "%x\r\n", n)) return;
        for (int o = 0; o < n; o += piece) if (put(s, buf + o, (size_t)(n - o < piece ? n - o : piece))) return;
        if (chunked && put(s, "\r\n", 2)) return;
    }
}
static void *serve(void *a) {
    int s = (int)(intptr_t)a; char req[4096]; int n = 0;
    while (n < (int)sizeof req - 1) { ssize_t k = recv(s, req + n, sizeof req - 1 - (size_t)n, 0); if (k <= 0) break; n += (int)k; req[n] = 0; if (strstr(req, "\r\n\r\n")) break; }
    req[n] = 0; char path[512] = ""; sscanf(req, "GET %511s", path);
    int icy = strstr(req, "Icy-MetaData: 1") != NULL;
    static const char *const T1[] = { "Artist One - Song One", "Caf\xe9 Tacvba - Ingrata", "Artist - text=\"Real Song\" song_spot=\"M\" length=\"00:03:00\"", NULL };
    if (!strcmp(path, "/mp3")) { putf(s, "ICY 200 OK\r\nicy-name:Fake\r\ncontent-type: audio/mpeg\r\nicy-metaint: 1000\r\n\r\n"); stream(s, &g_mp3, icy ? 1000 : 0, 0, 7, 30, T1, 0); }
    else if (!strcmp(path, "/chunked")) { putf(s, "HTTP/1.1 200 OK\r\nContent-Type: audio/mpeg\r\nTransfer-Encoding: chunked\r\nicy-metaint: 333\r\n\r\n"); stream(s, &g_mp3, icy ? 333 : 0, 1, 1500, 30, T1, 0); }
    else if (!strcmp(path, "/aac")) { putf(s, "HTTP/1.0 200 OK\r\nContent-Type: audio/aacp\r\n\r\n"); stream(s, &g_aac, 0, 0, 4096, 30, NULL, 0); }
    else if (!strcmp(path, "/ogg")) { putf(s, "HTTP/1.0 200 OK\r\nContent-Type: application/ogg\r\n\r\n"); put(s, g_ogg.b, g_ogg.n); sleep(30); }
    else if (!strcmp(path, "/flac")) { putf(s, "HTTP/1.0 200 OK\r\nContent-Type: audio/flac\r\n\r\n"); put(s, g_flac.b, g_flac.n); sleep(30); }
    else if (!strcmp(path, "/redir")) putf(s, "HTTP/1.1 302 Found\r\nLocation: /redir2\r\nContent-Length: 0\r\n\r\n");
    else if (!strcmp(path, "/redir2")) putf(s, "HTTP/1.1 301 Moved\r\nLocation: http://127.0.0.1:%d/mp3\r\nContent-Length: 0\r\n\r\n", g_port);
    else if (!strcmp(path, "/loop")) putf(s, "HTTP/1.1 302 Found\r\nLocation: /loop\r\nContent-Length: 0\r\n\r\n");
    else if (!strcmp(path, "/list.m3u")) { char b[200]; int k = snprintf(b, sizeof b, "#EXTM3U\n#EXTINF:-1,Fake\nhttp://127.0.0.1:%d/aac\n", g_port); putf(s, "HTTP/1.1 200 OK\r\nContent-Type: audio/x-mpegurl\r\nContent-Length: %d\r\n\r\n%s", k, b); }
    else if (!strcmp(path, "/list.pls")) { char b[200]; int k = snprintf(b, sizeof b, "[playlist]\nFile1=http://127.0.0.1:%d/mp3\nNumberOfEntries=1\n", g_port); putf(s, "HTTP/1.1 200 OK\r\nContent-Type: audio/x-scpls\r\n\r\n%s", b); (void)k; }
    else if (!strcmp(path, "/hls/master.m3u8")) putf(s, "HTTP/1.1 200 OK\r\nContent-Type: application/vnd.apple.mpegurl\r\n\r\n#EXTM3U\n"
            "#EXT-X-STREAM-INF:BANDWIDTH=2500000,RESOLUTION=1280x720,CODECS=\"avc1.4d401f,mp4a.40.2\"\nvideo.m3u8\n"
            "#EXT-X-STREAM-INF:BANDWIDTH=96000,CODECS=\"mp4a.40.2\"\nlive.m3u8?token=1\n");
    else if (!strncmp(path, "/hls/live.m3u8", 14)) {   // a live window of 3 pieces moving on every 2 s, the six pieces round and round
        long seq = (long)((now() - g_hls_t0) / 2); char b[1024]; int k = snprintf(b, sizeof b, "#EXTM3U\n#EXT-X-TARGETDURATION:2\n#EXT-X-MEDIA-SEQUENCE:%ld\n", seq);
        for (long i = seq; i < seq + 3; i++) k += snprintf(b + k, sizeof b - (size_t)k, "#EXTINF:2.0,title=\"Piece %ld\",artist=\"HLS\"\n%sp%ld.ts\n", i, i % 2 ? "" : "/hls/", i % 6);
        putf(s, "HTTP/1.1 200 OK\r\nContent-Type: application/vnd.apple.mpegurl\r\nContent-Length: %d\r\n\r\n%s", k, b);
    }
    else if (!strncmp(path, "/hls/p", 6)) { int i = atoi(path + 6) % 6; putf(s, "HTTP/1.1 200 OK\r\nContent-Type: video/mp2t\r\nContent-Length: %zu\r\n\r\n", g_ts[i].n); put(s, g_ts[i].b, g_ts[i].n); }
    else if (!strcmp(path, "/hls/locked.m3u8")) putf(s, "HTTP/1.1 200 OK\r\nContent-Type: application/x-mpegurl\r\n\r\n#EXTM3U\n#EXT-X-TARGETDURATION:2\n#EXT-X-KEY:METHOD=AES-128,URI=\"k\"\n#EXTINF:2,\np0.ts\n");
    else if (!strcmp(path, "/drop")) { g_drop_n++; putf(s, "HTTP/1.0 200 OK\r\nContent-Type: audio/mpeg\r\n\r\n"); stream(s, &g_mp3, 0, 0, 4096, 30, NULL, g_drop_n == 1 ? 40000 : 0); }
    else if (!strcmp(path, "/html")) putf(s, "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: 20\r\n\r\n<html>hello</html>\r\n");
    else if (!strcmp(path, "/garbage")) { putf(s, "HTTP/1.0 200 OK\r\nContent-Type: application/octet-stream\r\n\r\n"); char g[4096]; unsigned x = 1;
        for (int i = 0; i < 100; i++) { for (int j = 0; j < 4096; j++) { x = x * 1103515245 + 12345; g[j] = (char)(x >> 16); } if (put(s, g, sizeof g)) break; } sleep(5); }
    else putf(s, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n");
    close(s); return NULL;
}
static void *listener(void *a) {
    int l = (int)(intptr_t)a;
    for (;;) { int s = accept(l, NULL, NULL); if (s < 0) continue; pthread_t t; pthread_create(&t, NULL, serve, (void *)(intptr_t)s); pthread_detach(t); }
    return NULL;
}

// ---- one station: up to `secs`, until `frames` of sound came (or it failed). The tone's level is checked
typedef struct { long got; int state; char why[128], title[200], info[96]; double first; int titles; char all[4][200]; long dry, drops; double rms; } run_t;
static run_t play(const char *path, double secs, long frames) {
    char url[256]; run_t r; memset(&r, 0, sizeof r); r.first = -1;
    if (strncmp(path, "http", 4)) snprintf(url, sizeof url, "http://127.0.0.1:%d%s", g_port, path); else snprintf(url, sizeof url, "%s", path);
    live *l = live_open(url, quiet); int16_t b[480 * 2]; double t0 = now(), sum = 0; long cnt = 0; int seq = 0;
    while (now() - t0 < secs && r.got < frames) {
        long k = live_read(l, b, 480);
        if (k && r.first < 0) r.first = now() - t0;
        for (long i = 0; i < k * 2; i++) { sum += (double)b[i] * b[i]; cnt++; }
        r.got += k;
        int q = live_title(l, r.title, sizeof r.title); if (q != seq) { seq = q; if (r.titles < 4) snprintf(r.all[r.titles], 200, "%s", r.title); r.titles++; }
        r.state = live_state(l, r.why, sizeof r.why);
        if (r.state == LIVE_FAILED) break;
        if (!k) usleep(5000);
    }
    live_info(l, r.info, sizeof r.info); live_stats st; live_stat(l, &st); r.dry = st.dry; r.drops = st.drops;
    r.rms = cnt ? sqrt(sum / (double)cnt) : 0;
    double c0 = now(); live_close(l);
    CHECK(now() - c0 < 0.05, "%s: closing took %.0f ms", path, (now() - c0) * 1000);
    return r;
}
static void sound(const char *path, const char *codec) {
    run_t r = play(path, 15, 48000 * 3);
    printf("%-22s %-28s first %.2f s, %.1f s of sound, level %.0f, titles %d%s%s\n", path, r.info, r.first, r.got / 48000.0, r.rms, r.titles,
           r.why[0] ? ", " : "", r.why);
    CHECK(r.got >= 48000 * 3, "%s: only %.1f s of sound", path, r.got / 48000.0);
    CHECK(strstr(r.info, codec) != NULL, "%s: decoded as \"%s\", not %s", path, r.info, codec);
    CHECK(r.rms > 1000 && r.rms < 30000, "%s: level %.0f (the tone is about 5000-23000)", path, r.rms);
}
static void fails(const char *path, const char *why, double within) {
    double t0 = now(); run_t r = play(path, within + 3, 1);
    printf("%-22s %s in %.1f s: %s\n", path, r.state == LIVE_FAILED ? "failed" : r.state == LIVE_AGAIN ? "trying again" : "?", now() - t0, r.why);
    CHECK(r.got == 0, "%s: gave sound", path);
    CHECK(strstr(r.why, why) != NULL, "%s: \"%s\", not \"%s\"", path, r.why, why);
}

int main(void) {
    g_mp3 = rd("tone.mp3"); g_aac = rd("tone.aac"); g_ogg = rd("tone.ogg"); g_flac = rd("tone.flac");
    for (int i = 0; i < 6; i++) { char n[32]; snprintf(n, sizeof n, "hls/p%d.ts", i); g_ts[i] = rd(n); }
    int l = socket(AF_INET, SOCK_STREAM, 0), one = 1; setsockopt(l, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(0x7f000001) }; socklen_t al = sizeof a;
    if (bind(l, (struct sockaddr *)&a, sizeof a) || listen(l, 64) || getsockname(l, (struct sockaddr *)&a, &al)) { perror("listen"); return 2; }
    g_port = ntohs(a.sin_port); g_hls_t0 = now() - 10;
    pthread_t lt; pthread_create(&lt, NULL, listener, (void *)(intptr_t)l); pthread_detach(lt);

    printf("== addresses and playlists\n");
    { char o[WEB_URL];
      web_join("http://h.test/a/b/list.m3u8?x=1", "p1.ts", o, sizeof o); CHECK(!strcmp(o, "http://h.test/a/b/p1.ts"), "join: %s", o);
      web_join("http://h.test/a/b/list.m3u8", "/root.ts", o, sizeof o); CHECK(!strcmp(o, "http://h.test/root.ts"), "join: %s", o);
      web_join("https://h.test/a/", "//cdn.test/x.ts", o, sizeof o); CHECK(!strcmp(o, "https://cdn.test/x.ts"), "join: %s", o);
      web_join("http://h.test", "x.ts", o, sizeof o); CHECK(!strcmp(o, "http://h.test/x.ts"), "join: %s", o);
      web_join("http://h.test/a/list.m3u8", "?token=2", o, sizeof o); CHECK(!strcmp(o, "http://h.test/a/list.m3u8?token=2"), "join: %s", o);
      int tls, port; char host[200], path[WEB_URL];
      CHECK(!web_split("https://user@h.test:8443/a b?q=é#frag", &tls, host, &port, path) && tls && port == 8443 && !strcmp(host, "h.test") &&
            !strcmp(path, "/a%20b?q=%C3%A9"), "split: %s %d %s", host, port, path);
      CHECK(web_split("ftp://h.test/x", &tls, host, &port, path) && web_split("http:///x", &tls, host, &port, path) &&
            web_split("http://h.test:99999/", &tls, host, &port, path), "split took a bad address");
      char u[512];
      CHECK(hls_pick("#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=64000,CODECS=\"mp4a.40.5\"\nlow.m3u8\n#EXT-X-STREAM-INF:BANDWIDTH=128000,CODECS=\"mp4a.40.2\"\nhi.m3u8\n"
                     "#EXT-X-STREAM-INF:BANDWIDTH=640000,CODECS=\"mp4a.40.2\"\nhuge.m3u8\n", u, sizeof u) == 1 && !strcmp(u, "hi.m3u8"), "pick: %s", u);
      CHECK(hls_pick("#EXTM3U\n#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"aud\",NAME=\"en\",URI=\"audio/en.m3u8\"\n#EXT-X-STREAM-INF:BANDWIDTH=900000,RESOLUTION=640x360,AUDIO=\"aud\"\nv.m3u8\n", u, sizeof u) == 1 &&
            !strcmp(u, "audio/en.m3u8"), "pick, sound of its own: %s", u);
      CHECK(hls_pick("#EXTM3U\n#EXT-X-TARGETDURATION:2\n#EXTINF:2,\np.ts\n", u, sizeof u) == -1, "pick took a media playlist");
      hls_list *hl = calloc(1, sizeof *hl);
      hls_parse("#EXTM3U\r\n#EXT-X-TARGETDURATION:4\r\n#EXT-X-MEDIA-SEQUENCE:7\r\n#EXTINF:4.0,title=\"Song\",artist=\"Band\"\r\np7.aac\r\n#EXTINF:4.0,live\r\np8.aac\r\n", hl);
      CHECK(hl->n == 2 && hl->p[0].seq == 7 && hl->p[1].seq == 8 && hl->target == 4 && !strcmp(hl->p[0].title, "Band - Song") && !hl->p[1].title[0] && !hl->why, "parse: n %d", hl->n);
      hls_parse("#EXTM3U\n#EXT-X-MAP:URI=\"init.mp4\"\n#EXTINF:2,\np.m4s\n", hl); CHECK(hl->why != NULL, "fMP4 not refused");
      free(hl); }

    printf("== formats\n");
    sound("/mp3", "mp3"); sound("/chunked", "mp3"); sound("/aac", "aac"); sound("/ogg", "opus"); sound("/flac", "flac");
    sound("/redir", "mp3"); sound("/list.m3u", "aac"); sound("/list.pls", "mp3"); sound("/hls/master.m3u8", "aac");

    printf("== ready while nobody reads it\n");   // (a car radio that isn't playing it: the phone said "Connecting" for good)
    { char u[256]; snprintf(u, sizeof u, "http://127.0.0.1:%d/mp3", g_port); live *l = live_open(u, quiet); char why[128]; int st = LIVE_CONNECTING;
      double t0 = now(); while (now() - t0 < 8 && (st = live_state(l, why, sizeof why)) != LIVE_PLAYING) usleep(20000);
      printf("/mp3 unread: %s after %.1f s\n", st == LIVE_PLAYING ? "playing" : "not ready", now() - t0);
      CHECK(st == LIVE_PLAYING, "unread stream never reached playing (state %d: %s)", st, why);
      live_close(l); }

    printf("== song titles\n");
    { run_t r = play("/mp3", 12, 48000 * 8);
      CHECK(r.titles >= 3, "/mp3: %d titles", r.titles);
      CHECK(!strcmp(r.all[0], "Artist One - Song One"), "first title: %s", r.all[0]);
      CHECK(r.titles > 1 && !strcmp(r.all[1], "Caf\xc3\xa9 Tacvba - Ingrata"), "Latin-1 title: %s", r.all[1]);
      CHECK(r.titles > 2 && !strcmp(r.all[2], "Artist - Real Song"), "ad server's title: %s", r.all[2]);
      printf("/mp3: %s | %s | %s\n", r.all[0], r.all[1], r.all[2]); }
    { run_t r = play("/chunked", 10, 48000 * 4); CHECK(r.titles >= 1 && !strcmp(r.all[0], "Artist One - Song One"), "chunked title: %s", r.all[0]); }
    { run_t r = play("/hls/live.m3u8", 12, 48000 * 4); CHECK(r.titles >= 1 && !strncmp(r.title, "HLS - Piece ", 12), "HLS title: %s", r.title); printf("/hls/live.m3u8: %s\n", r.title); }

    printf("== drops and failures\n");
    { run_t r = play("/drop", 20, 48000 * 6);
      printf("/drop: %.1f s of sound, dropped %ld, ran dry %ld\n", r.got / 48000.0, r.drops, r.dry);
      CHECK(r.got >= 48000 * 6 && r.drops >= 1 && g_drop_n >= 2, "/drop: no reconnect (sound %.1f s, drops %ld, connections %d)", r.got / 48000.0, r.drops, g_drop_n); }
    fails("/nothing-here", "HTTP 404", 3);
    fails("/html", "web page", 3);
    fails("/loop", "redirects", 3);
    fails("/hls/locked.m3u8", "encrypted", 3);
    fails("/garbage", "format", 8);
    { char u[64]; snprintf(u, sizeof u, "http://127.0.0.1:1/"); run_t r = play(u, 2, 1);
      printf("dead port: %s\n", r.why); CHECK(r.state == LIVE_AGAIN && strstr(r.why, "isn't answering"), "dead port: state %d, %s", r.state, r.why); }
    { run_t r = play("not a url", 2, 1); CHECK(r.state == LIVE_FAILED, "a bad address didn't fail"); }

    for (int i = 0; i < 300 && live_threads(); i++) usleep(10000);   // the closed stations' threads end by themselves
    CHECK(!live_threads(), "%d stations' threads still running", live_threads());
    if (g_fail) { printf("inet test: %d failed\n", g_fail); return 1; }
    printf("inet test: passed\n");
    return 0;
}
