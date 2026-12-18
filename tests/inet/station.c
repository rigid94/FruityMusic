// station.c - internet radio in the player (src/main.c's play_station) against fake stations (fake_inet.c), no network:
//  - a station picked while a song plays: the song stops, the station plays; nothing of the library opens meanwhile
//  - next / previous with no favourites: the station plays on (not reopened); with two: they take turns, each within 300 ms
//  - a station that never answers: it stays on (silence), no song of the library starts in its place, for 2 s
//  - a station picked while nothing is heard (paused, or a car radio that isn't playing it): its state still reaches
//    "playing" (the phone said "Connecting" for good)
//  - not heard (paused) for longer than INET_HOLD: the stream is opened again on play (joined live)
//  - a song picked: the station ends, that song plays; "inet stop": back to the music; "inet last": the last station
//  - with no library at all ("empty"): a station still plays, and stop leaves the player idle
// GPL-3.0-or-later (see LICENSE).
#define INET_HOLD 1
#define main fruitymusic_main
#include "../../src/main.c"
#undef main
#include <stdatomic.h>

extern atomic_int g_fake_opens, g_fake_closes; extern atomic_long g_fake_reads; extern char g_fake_last_url[256];

// the library: two endless songs, paced
static int g_opens; static char g_opened[64];
static int f_load(src_log_fn log, const char *login, src_add_fn add, void *ud, int max) {
    static const char *const k[] = { "s1", "s2" };
    for (int i = 0; i < 2 && i < max; i++) { src_item it = { k[i], "alb", k[i], "Artist", "Album", i + 1, 0 }; if (add(&it, ud)) break; }
    return 2;
}
static const char *f_status(void) { return "ok fake"; }
static void *f_open(const char *key, int start_s, char *why, int wn) { g_opens++; snprintf(g_opened, sizeof g_opened, "%s", key); return strdup(key); }
static long f_read(void *h, int16_t *out, long frames) { usleep(1000); memset(out, 0, (size_t)frames * 4); return frames; }
static void f_info(void *h, char *out, int n) { snprintf(out, (size_t)n, "fake"); }
static void f_close(void *h) { free(h); }
static const source src_fake = { "fake", "Fake", f_load, f_status, f_open, f_read, f_info, f_close, NULL, NULL };
const source src_jellyfin = { .id = "jellyfin-unused", .name = "Jellyfin" }, src_plex = { .id = "plex-unused", .name = "Plex" };
const source *const g_sources[] = { &src_fake, NULL };
const source *src_by_id(const char *id, size_t n) { return n == 4 && !strncmp(id, "fake", 4) ? &src_fake : NULL; }
const char *jf_status(void) { return "ok fake"; }
int jf_error(const char *reason) { return -1; }
void jf_wipe(void *buf, size_t n) { memset(buf, 0, n); }
int sceKernelSendNotificationRequest(int x, struct notify_req *r, size_t n, int y) { return 0; }

static int g_empty, g_step, g_fails, g_mark_opens, g_mark_lib; static double g_ts, g_go;
static long g_mark_reads;
#define CHECK(c, ...) do { if (!(c)) { fprintf(stderr, "station test, step %d: ", g_step); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); g_fails++; } } while (0)
static const char *go(int s, const char *cmd) { g_step = s; g_ts = now_s(); return cmd; }
static double since(void) { return now_s() - g_ts; }
static char g_reply[1400];
static void ask(const char *c) { int r = 0; inet_cmd(c, g_reply, sizeof g_reply, &r); }
static const char *fm_test_cmd(void) {
    if (!g_go) g_go = g_ts = now_s();
    if (since() > 10) { fprintf(stderr, "station test: stuck at step %d\n", g_step); exit(1); }
    long reads = atomic_load(&g_fake_reads); int opens = atomic_load(&g_fake_opens);
    if (g_empty) switch (g_step) {
    case 0: if (since() > 0.2) return go(1, "inet pick 1 0");
        break;
    case 1: if (g_inet && reads > 40) { CHECK(!strcmp(g_ist.name, "Station A"), "not Station A: %s", g_ist.name); return go(2, "inet stop"); }
        break;
    case 2: if (!g_inet && since() > 0.3) { CHECK(g_opens == 0, "a library song opened"); return go(3, "stop"); }
        break;
    }
    else switch (g_step) {
    case 0: if (g_opens == 1 && since() > 0.2) return go(1, "inet pick 1 0");                    // a song plays: Station A
        break;
    case 1: if (g_inet && (strstr(g_title, "Some Song") || since() > 3)) {                    // (its state is looked at 4 times a second)
            CHECK(opens == 1 && !strcmp(g_fake_last_url, "http://a.test/stream"), "Station A not open (%d)", opens);
            CHECK(strstr(g_title, "Some Song") != NULL, "no song title in \"%s\"", g_title);
            ask("state"); CHECK(!strncmp(g_reply, "1 0 playing\tStation A\tSome Artist - Some Song", 44), "state: %s", g_reply);
            g_mark_opens = opens; return go(2, "next"); }
        break;
    case 2: if (since() > 0.3) {                                                             // no favourites: plays on
            CHECK(opens == g_mark_opens && g_inet, "next without favourites reopened (%d)", opens);
            ask("fav 0"); CHECK(!strcmp(g_reply, "on"), "fav 0: %s", g_reply); ask("fav 1");
            g_mark_opens = opens; return go(3, "next"); }
        break;
    case 3: if (opens > g_mark_opens) {                                                      // A -> B
            CHECK(since() < 0.3, "next took %.0f ms", since() * 1000);
            CHECK(!strcmp(g_fake_last_url, "http://b.test/stream"), "next: %s", g_fake_last_url);
            g_mark_opens = opens; return go(4, "prev"); }
        break;
    case 4: if (opens > g_mark_opens) {                                                      // B -> A
            CHECK(since() < 0.3, "previous took %.0f ms", since() * 1000);
            CHECK(!strcmp(g_fake_last_url, "http://a.test/stream"), "previous: %s", g_fake_last_url);
            g_mark_lib = g_opens; return go(5, "inet pick 1 2"); }
        break;
    case 5: if (since() > 2) {                                                               // Dead: silence, never a song
            CHECK(g_inet && !strcmp(g_ist.name, "Dead"), "Dead isn't on");
            CHECK(g_opens == g_mark_lib, "a library song opened while the station failed");
            ask("state"); CHECK(!strncmp(g_reply, "1 0 failed\tDead", 15), "state: %s", g_reply);
            CHECK(strstr(g_title, "not answering") != NULL, "title: %s", g_title);
            return go(6, "inet pick 1 1"); }
        break;
    case 6: if (g_inet && !strcmp(g_ist.name, "Station B") && reads > 0) { g_mark_opens = opens; return go(7, "pause"); }
        break;
    case 7: if (since() > 0.3) { g_mark_opens = opens; return go(70, "inet pick 1 0"); }      // Station A, picked while paused
        break;
    case 70: if (opens > g_mark_opens && since() > 1.5) {                                    // held 1.5 s > INET_HOLD
            ask("state"); CHECK(!strncmp(g_reply, "1 1 playing\tStation A", 20), "picked while paused: %s", g_reply);
            CHECK(g_paused, "the pick unpaused");
            g_mark_opens = atomic_load(&g_fake_opens); return go(8, "resume"); }
        break;
    case 8: if (opens > g_mark_opens) {
            CHECK(!strcmp(g_fake_last_url, "http://a.test/stream"), "rejoined %s", g_fake_last_url);
            g_mark_lib = g_opens; return go(9, "play 1"); }
        if (since() > 1) { CHECK(0, "not reopened after the hold"); return go(9, "play 1"); }
        break;
    case 9: if (g_opens > g_mark_lib) {                                                      // a song picked: the station ends
            CHECK(!g_inet && !strcmp(g_opened, "s2"), "picked song: inet %d, %s", g_inet, g_opened);
            CHECK(atomic_load(&g_fake_opens) == atomic_load(&g_fake_closes), "streams left open: %d / %d", atomic_load(&g_fake_opens), atomic_load(&g_fake_closes));
            return go(10, "inet last"); }
        break;
    case 10: if (g_inet && reads > 0) {
            CHECK(!strcmp(g_ist.name, "Station A"), "last: %s", g_ist.name);
            g_mark_lib = g_opens; return go(11, "inet stop"); }
        break;
    case 11: if (g_opens > g_mark_lib) { CHECK(!g_inet, "still on a station"); return go(12, "stop"); }
        break;
    }
    (void)g_mark_reads;
    return NULL;
}

int main(int argc, char **argv) {
    g_empty = argc > 1 && !strcmp(argv[1], "empty");
    mkdir(DATA_DIR, 0777);
    g_logf = fopen(LOG_FILE, "w");
    snprintf(g_srcs, sizeof g_srcs, "fake");
    g_shuffle = 0; g_user_pause = g_paused = 0;
    g_t = calloc(MAXT, sizeof *g_t);
    g_nt = g_empty ? 0 : load_library(g_t, NULL, NULL, g_src_n);
    if (g_nt) build_index();
    set_order(0, -1);
    int c = player_loop();
    CHECK(c == C_STOP, "the player ended with %d", c);
    CHECK(atomic_load(&g_fake_opens) == atomic_load(&g_fake_closes), "streams left open at the end");
    if (g_fails) { fprintf(stderr, "station test%s: %d failed (log: %s)\n", g_empty ? " (no library)" : "", g_fails, LOG_FILE); return 1; }
    printf("station test%s: passed\n", g_empty ? " (no library)" : "");
    return 0;
}
