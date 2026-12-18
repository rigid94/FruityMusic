// fake_inet.c - internet radio without a network, for the player tests (tests/player.c, tests/inet/station.c): three
// stations (A, B, and "Dead", which never answers), favourites in memory, and streams that give a sample value of their
// own (A 1000, B 2000) once "connected" (after 20 reads). Counts opens and closes.
// GPL-3.0-or-later (see LICENSE).
#include <time.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "../../src/inet/inet.h"
#include "../../src/inet/live.h"

static inet_st S[3] = {
    { "uuid-a", "Station A", "http://a.test/stream", "US", "MP3", "", 128, 0 },
    { "uuid-b", "Station B", "http://b.test/stream", "GB", "AAC", "", 64, 0 },
    { "uuid-dead", "Dead", "http://dead.test/stream", "DE", "MP3", "", 128, 0 },
};
static inet_st F[8]; static int g_nf;
static inet_st g_last; static int g_have_last;
atomic_int g_fake_opens, g_fake_closes; atomic_long g_fake_reads;
char g_fake_last_url[256];

int inet_start(void (*log)(const char *, ...), const char *file) { return 0; }
void inet_stop(void) {}
int inet_find(const char *what) { return 0; }
int inet_list(int which, int off, int n, char *out, size_t on) { return snprintf(out, on, "ready 3\tFake"); }
int inet_pick(int which, int i, inet_st *st) { if (which != 1 || i < 0 || i > 2) return -1; *st = S[i]; return 1; }
static int at(const char *u) { for (int i = 0; i < g_nf; i++) if (!strcmp(F[i].uuid, u)) return i; return -1; }
int inet_fav_st(const inet_st *s) {
    int k = at(s->uuid);
    if (k >= 0) { memmove(F + k, F + k + 1, (size_t)(g_nf - k - 1) * sizeof *F); g_nf--; return 0; }
    F[g_nf++] = *s; return 1;
}
int inet_fav(int i) { return i >= 0 && i < 3 ? inet_fav_st(&S[i]) : -1; }
int inet_is_fav(const char *u) { return at(u) >= 0; }
int inet_fav_step(const char *u, int dir, inet_st *o) {
    if (!g_nf) return -1;
    int k = at(u); k = k < 0 ? (dir > 0 ? 0 : g_nf - 1) : (k + dir + g_nf) % g_nf; *o = F[k]; return 0;
}
int inet_last(inet_st *o) { if (!g_have_last) return -1; *o = g_last; return 0; }
void inet_playing(const inet_st *s) { if (s) { g_last = *s; g_have_last = 1; } }
const char *inet_sub(const inet_st *s, char *o, size_t n) { snprintf(o, n, "%s \xc2\xb7 %s", s->cc, s->codec); return o; }
const source src_inet = { .id = "inet", .name = "Internet radio" };

struct live { char url[256]; long reads; int dead; struct timespec t0; };   // (t0: ready 0.2 s after, read or not, like live.c)
live *live_open(const char *url, void (*log)(const char *, ...)) {
    live *l = calloc(1, sizeof *l); snprintf(l->url, sizeof l->url, "%s", url); l->dead = strstr(url, "dead") != NULL;
    clock_gettime(CLOCK_MONOTONIC, &l->t0);
    snprintf(g_fake_last_url, sizeof g_fake_last_url, "%s", url); atomic_fetch_add(&g_fake_opens, 1);
    return l;
}
void live_close(live *l) { if (l) { atomic_fetch_add(&g_fake_closes, 1); free(l); } }
long live_read(live *l, int16_t *out, long n) {
    usleep(1000); l->reads++; atomic_fetch_add(&g_fake_reads, 1);
    int16_t v = l->dead || l->reads < 20 ? 0 : strstr(l->url, "a.test") ? 1000 : 2000;
    for (long i = 0; i < 2 * n; i++) out[i] = v;
    return v ? n : 0;
}
int live_state(live *l, char *why, int wn) {
    if (l->dead) { snprintf(why, (size_t)wn, "it isn't answering"); return l->reads < 10 ? LIVE_CONNECTING : LIVE_FAILED; }
    if (wn) why[0] = 0;
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (t.tv_sec - l->t0.tv_sec) + (t.tv_nsec - l->t0.tv_nsec) / 1e9 < 0.2 ? LIVE_CONNECTING : LIVE_PLAYING;
}
int live_title(live *l, char *o, int n) {
    if (o && n) snprintf(o, (size_t)n, "%s", !l->dead && l->reads >= 40 ? "Some Artist - Some Song" : "");
    return !l->dead && l->reads >= 40;
}
void live_info(live *l, char *o, int n) { snprintf(o, (size_t)n, "fake"); }
void live_stat(live *l, live_stats *s) { memset(s, 0, sizeof *s); }
int live_threads(void) { return 0; }
