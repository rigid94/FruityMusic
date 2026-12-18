// main.c - plays your music (Jellyfin, Plex, local files) on GTA VI's radio (PS5 payload).
// Copyright (C) 2026 hadobedo. GPL-3.0-or-later (see LICENSE).
//
// The player: the track list from the enabled sources (sources/), the play order and queue, the control protocol
// (UDP 9112 and cmd.txt, see PROTOCOL.md) and the feed into the game's radio (radio/passthru.c). Every source hands
// over 48 kHz stereo PCM.
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>

#include "config.h"
#include "jellyfin/jf.h"
#include "sources/source.h"
#include "radio/cover.h"
#include "radio/game.h"
#include "radio/passthru.h"
#include "radio/haptics.h"
#include "parked.h"
#include "inet/inet.h"
#include "inet/live.h"

// HD Haptics (radio.txt haptics=, haptics_strength=): off (the default) or on with a strength. No rumble fallback: the
// old SET_CONTROL_SHAKE path (rumble.c) is never started; only its detector runs, inside the waveform (hwave.c)
static int g_haptics = 0, g_hap_str = 60, g_hap_lead[2] = { 150, 250 }, g_hap_sync = 0;
static int g_hap_veh = 0;   // haptics_vehicle=1: only from vehicles' radios, fading with distance (haptics.h)
#include "fbstation.h"
#include "spk/proto.h"
#include "spk/spk.h"

#define MAXT  4096                  // tracks
#define MAXQ  256                   // play queue (an album fits)
#define PKT   512                   // frames per push
#define HIGH  (RATE * 8 / 10)       // keep ~0.8 s queued for the radio

enum { C_NONE, C_NEXT, C_PREV, C_STOP, C_JUMP, C_GONE, C_WAIT, C_INET };   // C_JUMP: play g_override next; C_GONE: the game exited;
                                                                  // C_INET: internet radio starts, changes station or ends (g_inet_go);
                                                                  // C_WAIT: a picked track is looked for again (pick_open)

// ---------------- log, notifications ----------------
static FILE *g_logf;
static double now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + t.tv_nsec / 1e9; }
static void L(const char *fmt, ...) {
    if (!g_logf) return;
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    fprintf(g_logf, "[%ld.%03ld] ", (long)t.tv_sec, t.tv_nsec / 1000000);
    va_list a;
    va_start(a, fmt);
    vfprintf(g_logf, fmt, a);
    va_end(a);
    fputc('\n', g_logf);
    fflush(g_logf);
}
struct notify_req { char pad[45]; char message[3075]; };   // the SDK hello_world sample's layout
int sceKernelSendNotificationRequest(int, struct notify_req *, size_t, int);
static void notify(const char *fmt, ...) {
    struct notify_req r;
    memset(&r, 0, sizeof r);
    va_list a;
    va_start(a, fmt);
    vsnprintf(r.message, sizeof r.message, fmt, a);
    va_end(a);
    sceKernelSendNotificationRequest(0, &r, sizeof r, 0);
    L("NOTE %s", r.message);
}

// ---------------- settings (radio.txt) ----------------
static int g_shuffle = 1, g_volume = 35, g_mode_car = 1, g_track_notify, g_station_mode = 1, g_attach_after = 60;
static char g_srcs[64] = "jellyfin,plex,local";   // radio.txt sources=: the enabled sources, in library order
static int g_pocket;   // the phone shows the game station the car plays (pocket radio)
static int g_foot = 1, g_foot_out = SPK_TV, g_pad_car, g_foot_vol = 60, g_sync_ms, g_car_lead = -30, g_our_lead = 0;   // the speaker service (spk/)
static int g_headphone_muffle;
static int g_car = 1;   // Settings "In a vehicle": Off (0) pauses the music and turns the vehicle's radio off when you get in
static int g_live;      // live=1: live radio, what plays is worked out from the clock (below: "live radio")
// car_lead_ms / our_lead_ms: measured by ear in the car (controller vs the car radio): all stations / ours on top
// Its volume follows the game's Media level (Settings > Audio: the radio everywhere) times Overall; foot_volume is a
// trim on top (60: the game's radio plays our PCM quieter than full scale, so 10 here sounds like the car radio).
// Without the game's levels (not attached yet): VI-Patch's Radio Volume row (/data/vi-patch/radiovol.txt), if any.
static int g_game_ok;           // (attached to the game: below)
static int g_radiovol = -1;   // VI-Patch's row, -1 = no file
static int g_media = -1, g_overall = -1;   // the game's levels, -1 = unknown
// split_volume=1: one Media level on foot (media_foot) and one in a vehicle (media_car), put into the game's Media
// setting whenever you get in / out; a change of Media made in the pause menu is kept as the level of where you are
static int g_split, g_lvl_foot = -1, g_lvl_car = -1, g_lvl_want = -1;
// FruitBasket's App audio page (/data/fruitbasket/audio.settings, FruitBasket sdk/runtime/audio_settings.h v3): the TV
// and controller volume (0..100) and the controller delay, shared by every app. No file: FruitBasket's defaults.
static int g_tv_pct = 100, g_pad_pct = 30;
static int fb_audio_read(void) {   // 1 when something changed
    struct { uint8_t version, tv_volume, pad_volume, unused; uint16_t pad_ms; } p = {3, 100, 30, 0, 220};
    FILE *f = fopen("/data/fruitbasket/audio.settings", "rb");
    if (f) { if (fread(&p, 1, sizeof p, f) != sizeof p) p.version = 0; fclose(f); }
    if (p.version != 3 || p.tv_volume > 100 || p.pad_volume > 100 || p.pad_ms > 500) p = (__typeof__(p)){3, 100, 30, 0, 220};
    int sync = -(int)p.pad_ms;
    if (p.tv_volume == g_tv_pct && p.pad_volume == g_pad_pct && sync == g_sync_ms) return 0;
    g_tv_pct = p.tv_volume; g_pad_pct = p.pad_volume; g_sync_ms = sync;
    L("speaker: App audio TV %d%%, controller %d%%, controller delay %d ms", g_tv_pct, g_pad_pct, -g_sync_ms);
    return 1;
}
static double g_our_gain_db;   // our_gain_db: our music into the game's radio, in dB (<= 0; diagnostics: "level:" lines)
static void apply_gain(void) { pt_gain((int)(32768.0 * pow(10.0, g_our_gain_db / 20.0))); }
static int spk_volume(void) {
    int v = g_media >= 0 ? g_foot_vol * g_media * g_overall / 100 : g_radiovol < 0 ? g_foot_vol : g_foot_vol * g_radiovol / 10;
    return v * g_tv_pct / 100;
}
static int pad_volume(void) {   // the controller's port: the TV's level with App audio's controller volume for Overall and TV
    if (g_media >= 0) return g_foot_vol * g_media * g_pad_pct / 1000;
    return (g_radiovol < 0 ? g_foot_vol : g_foot_vol * g_radiovol / 10) * g_pad_pct / 100;
}
static void read_radiovol(void) {
    FILE *f = fopen("/data/vi-patch/radiovol.txt", "r"); int v = -1;
    if (f) { if (fscanf(f, "%d", &v) != 1) v = -1; fclose(f); }
    if (v > 10) v = 10; if (v < -1) v = -1;
    if (v != g_radiovol) { g_radiovol = v; if (v >= 0) L("speaker: VI-Patch radio volume %d / 10", v); }
}
static int read_media(void) {   // 1: changed
    int m = -1, o = -1;
    if (!g_game_ok || game_media(&m, &o)) m = o = -1;
    if (m == g_media && o == g_overall) return 0;
    g_media = m; g_overall = o;
    if (m >= 0) L("volume: the game's Media %d / 10, Overall %d / 10", m, o);
    return 1;
}
static int out_of(const char *v) { return !strncmp(v, "both", 4) ? SPK_TV | SPK_PAD : !strncmp(v, "pad", 3) ? SPK_PAD : SPK_TV; }
static const char *out_name(int o) { return o == (SPK_TV | SPK_PAD) ? "both" : o == SPK_PAD ? "pad" : "tv"; }
static void load_settings(void) {
    FILE *f = fopen(CFG_RADIO, "r");
    if (!f) {
        if ((f = fopen(CFG_RADIO, "w"))) {
            fputs("# " APP_NAME " settings. Servers: jellyfin.txt, plex.txt; local files: music/ here or on a USB drive.\n"
                  "# sources: where the music comes from (any of jellyfin, plex, local), in library order\n"
                  "sources=jellyfin,plex,local\n"
                  "shuffle=1\n"
                  "# track_notify=1: a notification for every song\n"
                  "track_notify=0\n"
                  "# station=vault: " APP_NAME " is its own station on the wheel; tuned: plays over any station\n"
                  "station=vault\n"
                  "# foot=1: keep playing on foot (without the game's headphones), through foot_out: tv, pad (the controller\n"
                  "# speaker) or both. pad_car=1: the controller speaker also plays in the car, 2: only it (the TV silent). foot_volume: 0..100\n"
                  "# headphone_muffle=1: keep the game's muffling of the world while the radio plays on in-game headphones\n"
                  "headphone_muffle=0\n"
                  "# the TV and controller volume and the controller delay: FruitBasket > Settings\n"
                  "# car=0: in a vehicle the music pauses and the vehicle's radio goes off (foot=0: the same on foot)\n"
                  "foot=1\ncar=1\nfoot_out=tv\npad_car=0\nfoot_volume=60\npocket=1\n"
                  "# HD Haptics: the controller's haptics follow your music and game stations (0 off, 1 on; strength 1..100)\n"
                  "# haptics_vehicle=1: only from vehicles' radios, like the car's speakers (fades as you walk away)\nhaptics=0\nhaptics_strength=60\nhaptics_vehicle=0\n"
                  "# live=1: live radio: the station is always on air, tuning in joins the song that's on now part-way through\n"
                  "live=0\n", f);
            fclose(f);
        }
        return;
    }
    char l[128]; int has_pocket = 0;
    while (fgets(l, sizeof l, f)) {   // also read: the old player's volume= / mode= (kept for "status"; no effect)
        if (!strncmp(l, "shuffle=", 8)) g_shuffle = atoi(l + 8) != 0;
        else if (!strncmp(l, "volume=", 7)) g_volume = atoi(l + 7);
        else if (!strncmp(l, "mode=", 5)) g_mode_car = strncmp(l + 5, "always", 6) != 0;
        else if (!strncmp(l, "track_notify=", 13)) g_track_notify = atoi(l + 13) != 0;
        else if (!strncmp(l, "attach_after=", 13)) g_attach_after = atoi(l + 13);
        else if (!strncmp(l, "sources=", 8)) { snprintf(g_srcs, sizeof g_srcs, "%s", l + 8); g_srcs[strcspn(g_srcs, " \r\n")] = 0; }
        else if (!strncmp(l, "skip=", 5)) { snprintf(g_skip, sizeof g_skip, "%.7s", l + 5); g_skip[strcspn(g_skip, "\r\n")] = 0; }
        else if (!strncmp(l, "station=", 8)) g_station_mode = strncmp(l + 8, "tuned", 5) != 0;
        else if (!strncmp(l, "foot=", 5)) g_foot = atoi(l + 5) != 0;
        else if (!strncmp(l, "car=", 4)) g_car = atoi(l + 4) != 0;
        else if (!strncmp(l, "live=", 5)) g_live = atoi(l + 5) != 0;
        else if (!strncmp(l, "headphone_muffle=", 17)) g_headphone_muffle = atoi(l + 17) != 0;
        else if (!strncmp(l, "foot_out=", 9)) g_foot_out = out_of(l + 9);
        else if (!strncmp(l, "pad_car=", 8)) { g_pad_car = atoi(l + 8); if (g_pad_car < 0 || g_pad_car > 2) g_pad_car = 1; }
        else if (!strncmp(l, "pocket=", 7)) { g_pocket = atoi(l + 7) != 0; has_pocket = 1; }
        else if (!strncmp(l, "car_lead_ms=", 12)) g_car_lead = atoi(l + 12);
        else if (!strncmp(l, "our_lead_ms=", 12)) g_our_lead = atoi(l + 12);
        else if (!strncmp(l, "haptics=", 8)) g_haptics = atoi(l + 8) != 0;   // (the old rumble= keys: ignored)
        else if (!strncmp(l, "haptics_strength=", 17)) { g_hap_str = atoi(l + 17); g_hap_str = g_hap_str < 1 ? 1 : g_hap_str > 100 ? 100 : g_hap_str; }
        else if (!strncmp(l, "haptics_lead_ms=", 16)) sscanf(l + 16, "%d,%d", &g_hap_lead[0], &g_hap_lead[1]);
        else if (!strncmp(l, "haptics_sync_ms=", 16)) g_hap_sync = atoi(l + 16);
        else if (!strncmp(l, "haptics_vehicle=", 16)) g_hap_veh = atoi(l + 16) != 0;
        else if (!strncmp(l, "auto_level=", 11)) pt_autolevel(atoi(l + 11) != 0);
        else if (!strncmp(l, "our_gain_db=", 12)) { g_our_gain_db = atof(l + 12); if (g_our_gain_db > 0) g_our_gain_db = 0; if (g_our_gain_db < -30) g_our_gain_db = -30; }
        else if (!strncmp(l, "split_volume=", 13)) g_split = atoi(l + 13) != 0;
        else if (!strncmp(l, "media_foot=", 11)) { g_lvl_foot = atoi(l + 11); if (g_lvl_foot > 10) g_lvl_foot = 10; if (g_lvl_foot < -1) g_lvl_foot = -1; }
        else if (!strncmp(l, "media_car=", 10)) { g_lvl_car = atoi(l + 10); if (g_lvl_car > 10) g_lvl_car = 10; if (g_lvl_car < -1) g_lvl_car = -1; }
        else if (!strncmp(l, "foot_volume=", 12)) { g_foot_vol = atoi(l + 12); if (g_foot_vol < 0) g_foot_vol = 0; if (g_foot_vol > 100) g_foot_vol = 100; }
    }
    if (has_pocket) g_foot = g_pocket;   // one switch (pocket radio): the newer key wins
    fclose(f);
}
static void save_setting(const char *key, const char *val) {   // rewrites the key= line, keeps the rest
    FILE *f = fopen(CFG_RADIO, "r");
    if (!f) return;
    static char buf[8192];
    size_t n = 0, kl = strlen(key); char l[256]; int found = 0;
    while (fgets(l, sizeof l, f) && n + strlen(l) + 64 < sizeof buf) {
        if (!strncmp(l, key, kl) && l[kl] == '=') { n += (size_t)snprintf(buf + n, sizeof buf - n, "%s=%s\n", key, val); found = 1; }
        else { memcpy(buf + n, l, strlen(l)); n += strlen(l); }
    }
    fclose(f);
    if (!found) n += (size_t)snprintf(buf + n, sizeof buf - n, "%s=%s\n", key, val);
    if ((f = fopen(CFG_RADIO, "w"))) { fwrite(buf, 1, n, f); fclose(f); }
}
static void save_shuffle(void) { save_setting("shuffle", g_shuffle ? "1" : "0"); }
static void save_level(int car) { char v[8]; snprintf(v, sizeof v, "%d", car ? g_lvl_car : g_lvl_foot); save_setting(car ? "media_car" : "media_foot", v); }
static void apply_spk(void);
static void split_tick(int v) {   // every 50 ms (v: in a vehicle): the level of where you are into the game's Media
    static int last_v = -1;
    if (!g_split || !g_game_ok || g_media < 0) { last_v = -1; return; }
    int *cur = v ? &g_lvl_car : &g_lvl_foot;
    if (v != last_v) {
        last_v = v;
        if (*cur < 0) { *cur = g_media; save_level(v); }
        g_lvl_want = *cur;
    }
    if (g_lvl_want >= 0) {
        if (g_media == g_lvl_want) { g_lvl_want = -1; return; }
        static double try_t; double t = now_s();
        if (t - try_t < 0.2 || pt_game_paused()) return;   // (not under the pause menu's own slider)
        try_t = t;
        if (!game_media_set(g_lvl_want)) { L("volume: %s level %d", v ? "vehicle" : "on-foot", g_lvl_want); if (read_media()) apply_spk(); }
        return;
    }
    if (g_media != *cur) { *cur = g_media; save_level(v); L("volume: the %s level is now %d (Media changed in the game)", v ? "vehicle" : "on-foot", g_media); }
}
static void apply_spk(void) { haptics_tv_delay(-g_sync_ms); spk_padvol(pad_volume()); spk_set(g_foot, g_foot_out, g_pad_car, spk_volume(), g_sync_ms); spk_carlead(g_car_lead); spk_ourlead(g_our_lead); }

// ---------------- the library ----------------
// A track: its source and the source's key, plus what the lists and the wheel show. One allocation per track (strs).
struct track { const source *src; char *key, *album_key, *title, *artist, *album, *label; int no, secs; };   // label: "Artist - Title"
static struct track *g_t;
static int g_nt;
static int g_lib_ok;                // a source answered
static int g_src_n[8];              // tracks per source (g_sources order), -1 = not loaded / failed

static int src_enabled(const source *s) {
    size_t n = strlen(s->id);
    for (const char *p = g_srcs; *p; ) {
        const char *e = strchr(p, ','); size_t l = e ? (size_t)(e - p) : strlen(p);
        if (l == n && !strncmp(p, s->id, n)) return 1;
        if (!e) break;
        p = e + 1;
    }
    return 0;
}
static void track_free(struct track *t) { free(t->key); memset(t, 0, sizeof *t); }
static char *clean_dup(char *d, const char *s) {   // copy without tabs / newlines (the lists are tab and line separated)
    for (; *s; s++) *d++ = *s == '\n' || *s == '\r' || *s == '\t' ? ' ' : *s;
    *d++ = 0;
    return d;
}
struct load_ctx { struct track *t; int n, max; const source *src; };
static int add_cb(const src_item *it, void *ud) {
    struct load_ctx *c = ud;
    if (c->n >= c->max) return 1;
    const char *ti = it->title && it->title[0] ? it->title : it->key, *ar = it->artist ? it->artist : "", *al = it->album ? it->album : "";
    const char *ak = it->album_key ? it->album_key : "";
    size_t lab = strlen(ar) + 3 + strlen(ti) + 1;
    char *b = malloc(strlen(it->key) + strlen(ak) + strlen(ti) + strlen(ar) + strlen(al) + 5 + lab);
    if (!b) return 1;
    struct track *t = &c->t[c->n];
    t->src = c->src; t->no = it->track_no; t->secs = it->secs;
    char *p = b;
    t->key = p;       p = clean_dup(p, it->key);
    t->album_key = p; p = clean_dup(p, ak);
    t->title = p;     p = clean_dup(p, ti);
    t->artist = p;    p = clean_dup(p, ar);
    t->album = p;     p = clean_dup(p, al);
    t->label = p;
    if (ar[0]) snprintf(p, lab, "%s - %s", t->artist, t->title); else snprintf(p, lab, "%s", t->title);
    c->n++;
    return 0;
}
// The tracks of every enabled source into out; returns the count, or -1 when none answered. login goes to login_src
// (its sign-in fields), the others load with their saved settings. src_n: the count per source (g_src_n's layout).
// Also runs on its own thread (bg_load), so it touches no player state.
static int load_library(struct track *out, const source *login_src, const char *login, int *src_n) {
    struct load_ctx c = { out, 0, MAXT, NULL };
    int any = 0;
    for (int i = 0; g_sources[i]; i++) {
        const source *s = g_sources[i];
        src_n[i] = -1;
        if (!src_enabled(s) && s != login_src) continue;
        int before = c.n;
        c.src = s;
        int n = s->load(L, s == login_src ? login : NULL, add_cb, &c, MAXT - c.n);
        if (n < 0) {
            for (int k = before; k < c.n; k++) track_free(&out[k]);
            c.n = before;
            L("%s: not loaded (%s)", s->id, s->status());
            continue;
        }
        src_n[i] = c.n - before;
        any = 1;
    }
    if (!any) return -1;
    L("library: %d tracks", c.n);
    return c.n;
}
// ---- albums and artists (the phone's Library views), built after every load. g_at: the tracks by album (album name,
// then which album, then disc order); g_alb[a] = its run in g_at. g_ar: the albums by artist; g_art[r] = its run in g_ar.
struct album { int start, n; };
struct artist { int start, n, tracks; };
static int *g_at, *g_ar, g_na, g_nr;
static struct album *g_alb;
static struct artist *g_art;
static const char *t_album(const struct track *t) { return t->album[0] ? t->album : "(no album)"; }
static const char *t_artist(const struct track *t) { return t->artist[0] ? t->artist : "Unknown artist"; }
static int same_album(const struct track *a, const struct track *b) {
    if (a->src != b->src) return 0;
    if (a->album_key[0] || b->album_key[0]) return !strcmp(a->album_key, b->album_key);
    return !strcmp(a->album, b->album) && !strcmp(a->artist, b->artist);
}
static int at_cmp(const void *x, const void *y) {
    const struct track *a = &g_t[*(const int *)x], *b = &g_t[*(const int *)y];
    int c = strcasecmp(t_album(a), t_album(b));
    if (!c && a->src != b->src) c = a->src < b->src ? -1 : 1;
    if (!c) c = a->album_key[0] || b->album_key[0] ? strcmp(a->album_key, b->album_key) : strcasecmp(a->artist, b->artist);
    if (!c) c = (a->no ? a->no : 1 << 30) - (b->no ? b->no : 1 << 30);
    if (!c) c = strcasecmp(a->title, b->title);
    return c ? c : *(const int *)x - *(const int *)y;
}
static int ar_cmp(const void *x, const void *y) {
    const struct track *a = &g_t[g_at[g_alb[*(const int *)x].start]], *b = &g_t[g_at[g_alb[*(const int *)y].start]];
    int c = strcasecmp(t_artist(a), t_artist(b));
    if (!c) c = strcasecmp(t_album(a), t_album(b));
    return c ? c : *(const int *)x - *(const int *)y;
}
static void build_index(void) {
    free(g_at); free(g_ar); free(g_alb); free(g_art);
    g_at = g_ar = NULL; g_alb = NULL; g_art = NULL; g_na = g_nr = 0;
    if (!g_nt) return;
    g_at = malloc((size_t)g_nt * sizeof *g_at); g_alb = malloc((size_t)g_nt * sizeof *g_alb);
    g_ar = malloc((size_t)g_nt * sizeof *g_ar); g_art = malloc((size_t)g_nt * sizeof *g_art);
    if (!g_at || !g_alb || !g_ar || !g_art) { L("library index: out of memory"); free(g_at); free(g_alb); free(g_ar); free(g_art); g_at = g_ar = NULL; g_alb = NULL; g_art = NULL; return; }
    for (int i = 0; i < g_nt; i++) g_at[i] = i;
    qsort(g_at, (size_t)g_nt, sizeof *g_at, at_cmp);
    for (int i = 0; i < g_nt; i++) {
        if (!g_na || !same_album(&g_t[g_at[i]], &g_t[g_at[g_alb[g_na - 1].start]])) g_alb[g_na++] = (struct album){ i, 0 };
        g_alb[g_na - 1].n++;
    }
    for (int a = 0; a < g_na; a++) g_ar[a] = a;
    qsort(g_ar, (size_t)g_na, sizeof *g_ar, ar_cmp);
    for (int k = 0; k < g_na; k++) {
        const struct album *al = &g_alb[g_ar[k]];
        const char *name = t_artist(&g_t[g_at[al->start]]);
        if (!g_nr || strcasecmp(name, t_artist(&g_t[g_at[g_alb[g_ar[g_art[g_nr - 1].start]].start]])))
            g_art[g_nr++] = (struct artist){ k, 0, 0 };
        g_art[g_nr - 1].n++;
        g_art[g_nr - 1].tracks += al->n;
    }
    L("library: %d albums, %d artists", g_na, g_nr);
}

static const char *src_summary(void) {   // "Jellyfin 2397, Local 120"
    static char b[160]; size_t m = 0; b[0] = 0;
    for (int i = 0; g_sources[i]; i++)
        if (g_src_n[i] >= 0) m += (size_t)snprintf(b + m, sizeof b - m, "%s%s %d", m ? ", " : "", g_sources[i]->name, g_src_n[i]);
    return b;
}

// ---------------- play order and queue ----------------
static int g_ord[MAXT], g_pos;      // g_ord[g_pos] = the track in order; shuffle off = library order
static int g_q[MAXQ], g_nq, g_override = -1, g_cur;
static void set_order(int shuffle, int keep) {   // keep = track to stay at g_pos, -1 = none
    for (int k = 0; k < g_nt; k++) g_ord[k] = k;
    if (shuffle) {
        for (int k = g_nt - 1; k > 0; k--) { int j = rand() % (k + 1), x = g_ord[k]; g_ord[k] = g_ord[j]; g_ord[j] = x; }
        if (keep >= 0) for (int k = 0; k < g_nt; k++) if (g_ord[k] == keep) { g_ord[k] = g_ord[g_pos]; g_ord[g_pos] = keep; break; }
    } else if (keep >= 0) g_pos = keep;
}

// ---------------- live radio (radio.txt live=1) ----------------
// Like a real station (gta-radio.app): it is always on air. What plays is worked out from the clock, so tuning in,
// Play, a restart or a new game joins the song that's on now, part-way through, at the same place every time. The
// schedule: rounds of the whole library back to back from LIVE_EPOCH, each round in its own order (shuffle on: a hash
// of each track's key and the round number, so the order doesn't depend on how a server lists its tracks; off: library
// order), each track as long as the library says (unknown: 4 minutes). g_live_ms (live.txt): this console's shift of
// the clock. While you listen songs are never cut: when one ends (or R2 / L2), the next / previous one starts from the
// top now and the shift moves by the difference, so the station goes on from what you heard. Tracks added or removed
// change the round's length and order: live_realign keeps the last song in its slot (see live.txt below).
#define LIVE_EPOCH 1767225600LL     // 2026-01-01 00:00 UTC
#define LIVE_FILE  DATA_DIR "/live.txt"
static long long g_live_ms;
struct lpos { long long r, start; int k, t; };   // round, the entry's start (ms on the shifted clock), its index, track
static uint64_t g_lh[MAXT];
static long long l_dur(int t) { return (g_t[t].secs > 0 ? g_t[t].secs : 240) * 1000LL; }
static uint64_t l_mix(uint64_t x) {   // splitmix64
    x += 0x9e3779b97f4a7c15ULL; x = (x ^ x >> 30) * 0xbf58476d1ce4e5b9ULL; x = (x ^ x >> 27) * 0x94d049bb133111ebULL; return x ^ x >> 31; }
static int l_cmp(const void *a, const void *b) {
    int x = *(const int *)a, y = *(const int *)b;
    return g_lh[x] < g_lh[y] ? -1 : g_lh[x] > g_lh[y] ? 1 : x - y;
}
static void l_order(long long r) {   // round r's order into g_ord
    uint64_t rm = l_mix((uint64_t)r);
    for (int t = 0; t < g_nt; t++) {
        uint64_t h = 1469598103934665603ULL;   // FNV-1a of the source and the key
        for (const char *q = g_t[t].src->id; *q; q++) h = (h ^ (unsigned char)*q) * 1099511628211ULL;
        for (const char *q = g_t[t].key; *q; q++) h = (h ^ (unsigned char)*q) * 1099511628211ULL;
        g_lh[t] = g_shuffle ? l_mix(h ^ rm) : (uint64_t)t;
        g_ord[t] = t;
    }
    qsort(g_ord, (size_t)g_nt, sizeof g_ord[0], l_cmp);
}
static long long l_clock(void) {   // ms since LIVE_EPOCH, shifted
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    return ((long long)ts.tv_sec - LIVE_EPOCH) * 1000LL + ts.tv_nsec / 1000000 + g_live_ms;
}
static void l_at(long long x, struct lpos *p) {   // the entry on at x; g_ord / g_pos: its round (Up Next shows it)
    long long R = 0;
    for (int t = 0; t < g_nt; t++) R += l_dur(t);
    long long r = x / R; if (x % R < 0) r--;
    long long o = x - r * R, c = 0; int k = 0;
    l_order(r);
    while (k < g_nt - 1 && c + l_dur(g_ord[k]) <= o) c += l_dur(g_ord[k++]);
    *p = (struct lpos){ r, r * R + c, k, g_ord[k] };
    g_pos = k;
}
static void l_step(struct lpos *p, int d) {   // the next (d 1) / previous (d -1) entry; g_ord holds p's round
    if (d > 0) { p->start += l_dur(p->t); if (++p->k >= g_nt) { p->k = 0; l_order(++p->r); } }
    else { if (--p->k < 0) { l_order(--p->r); p->k = g_nt - 1; } p->start -= l_dur(g_ord[p->k]); }
    p->t = g_ord[p->k]; g_pos = p->k;
}
// live.txt: "<shift ms>\n<anchor ms>\n<key>\n". The anchor: the song live radio last started (its key) and when its
// slot began (ms since LIVE_EPOCH, not shifted). At start and after the library or shuffle changes, live_realign moves
// the clock so that song keeps its slot: the same song at the same place over a restart even when the library came
// back different (a server not reached, tracks added: another round length and order).
static char g_anc_key[512];
static long long g_anc_ms;
static void live_save(void) {
    FILE *f = fopen(LIVE_FILE ".new", "w");
    if (!f) return;
    fprintf(f, "%lld\n%lld\n%s\n", g_live_ms, g_anc_ms, g_anc_key);
    if (!fclose(f)) rename(LIVE_FILE ".new", LIVE_FILE);
}
static void live_anchor(const struct lpos *p) {   // p (on the clock as it is now) is the song live radio plays
    snprintf(g_anc_key, sizeof g_anc_key, "%s", g_t[p->t].key);
    g_anc_ms = p->start - g_live_ms;
    live_save();
}
static void live_load(void) {
    FILE *f = fopen(LIVE_FILE, "r");
    g_live_ms = g_anc_ms = 0; g_anc_key[0] = 0;
    if (!f) return;
    if (fscanf(f, "%lld\n%lld\n", &g_live_ms, &g_anc_ms) < 1) g_live_ms = 0;
    if (!fgets(g_anc_key, sizeof g_anc_key, f)) g_anc_key[0] = 0;
    g_anc_key[strcspn(g_anc_key, "\r\n")] = 0;
    fclose(f);
}
static void live_realign(const char *why) {   // the anchor's song back in its slot (the nearest of its round and the two around)
    if (!g_live || !g_nt || !g_anc_key[0]) return;
    int K = 0;
    while (K < g_nt && strcmp(g_t[K].key, g_anc_key)) K++;
    if (K >= g_nt) { L("live: %s: the last song isn't in the library now, the clock stays", why); return; }
    long long R = 0;
    for (int t = 0; t < g_nt; t++) R += l_dur(t);
    long long xo = g_anc_ms + g_live_ms, r0 = xo / R, best = 0; int found = 0;
    if (xo % R < 0) r0--;
    for (long long r = r0 - 1; r <= r0 + 1; r++) {
        l_order(r);
        long long c = r * R;
        for (int k = 0; k < g_nt && g_ord[k] != K; k++) c += l_dur(g_ord[k]);
        if (!found || llabs(c - xo) < llabs(best - xo)) { best = c; found = 1; }
    }
    if (best != xo) {
        g_live_ms += best - xo; live_save();
        L("live: %s: clock %+lld s (now %+lld s) so track %d keeps its place", why, (best - xo) / 1000, g_live_ms / 1000, K);
    }
}
static void live_fill(const char *why) {   // the library or the order changed: Up Next from the schedule again
    struct lpos p;
    if (!g_live || !g_nt) return;
    live_realign(why);
    l_at(l_clock(), &p);
}

static void update_label(void);
static void toggle_shuffle(void) {
    g_shuffle = !g_shuffle;
    if (g_nt) set_order(g_shuffle, g_ord[g_pos]);
    live_fill("shuffle");   // (live: a new schedule, around the song playing)
    save_shuffle();
    update_label();
    L("shuffle %s", g_shuffle ? "on (reshuffled)" : "off (library order)");
    if (g_track_notify) notify(g_shuffle ? "Shuffle on" : "Shuffle off");
}
// ---- after a reload: the same song in the new library. Its key, else (the server gave it a new id: the file was added
// again) the same source, title, artist and album, the length within 2 s, the same track number first. hint: the
// index to try first (the lists mostly keep their order)
static int same_song(const struct track *a, const struct track *b) {
    if (a->src != b->src || strcmp(a->title, b->title) || strcmp(a->artist, b->artist) || strcmp(a->album, b->album)) return 0;
    return a->secs <= 0 || b->secs <= 0 || abs(a->secs - b->secs) <= 2;
}
static int find_song(const struct track *t, const struct track *in, int n, int hint) {
    if (hint >= 0 && hint < n && in[hint].src == t->src && !strcmp(in[hint].key, t->key)) return hint;
    for (int k = 0; k < n; k++) if (in[k].src == t->src && !strcmp(in[k].key, t->key)) return k;
    int f = -1;
    for (int k = 0; k < n; k++) if (same_song(&in[k], t)) { if (in[k].no == t->no) return k; if (f < 0) f = k; }
    return f;
}
// The phone's indices from before a reload (it lists albums / artists / tracks, then sends an index): old -> new
// (-1: gone), until it lists that kind again. NULL: nothing moved.
static int *g_xt, g_xt_n, *g_xa, g_xa_n, *g_xr, g_xr_n;
static int xl(const int *m, int n, int i) { return m && i >= 0 && i < n ? m[i] : i; }
static void xl_drop(int **m) { free(*m); *m = NULL; }
static void xl_set(int **x, int *xn, int *map, int n, int newn) {   // takes map (n old entries)
    if (*x) {   // a second reload before the phone listed again: old -> newer
        for (int i = 0; i < *xn; i++) (*x)[i] = (*x)[i] >= 0 && (*x)[i] < n ? map[(*x)[i]] : -1;
        free(map); return;
    }
    int same = n == newn;
    for (int i = 0; same && i < n; i++) same = map[i] == i;
    if (same) { free(map); return; }
    *x = map; *xn = n;
}
// a pick being opened (pick_open, below): the queue it goes back to; kept in step here
static struct { int tries, reloaded, pos, nq, q[MAXQ]; char first[200]; } g_pk = { .pos = -1, .nq = -1 };
static int g_ov_pick;                       // g_override is a track you picked
static int g_pre_t = -1;                    // the pick, already open (play() takes it)
// The new library in: the playing track, the queue and the phone's indices follow (by key, else the same song). fresh:
// a sign-in, nothing carried over. Old labels are leaked on purpose: a reply may be using one.
static int lib_swap(struct track *nt, int n, const int *src_n, int fresh, const char *why) {
    int was = g_nt, *map = malloc(((size_t)was + 1) * sizeof *map);
    if (!map) { L("%s: out of memory", why); for (int k = 0; k < n; k++) free(nt[k].key); free(nt); return -1; }
    for (int o = 0, d = 0; o < was; o++) { int k = fresh ? -1 : find_song(&g_t[o], nt, n, o + d); map[o] = k; if (k >= 0) d = k - o; }
    #define RE(i) ((i) >= 0 && (i) < was ? map[i] : -1)
    int map_cur = RE(g_cur), q = 0;
    for (int k = 0; k < g_nq; k++) if (RE(g_q[k]) >= 0) g_q[q++] = RE(g_q[k]);
    g_nq = q;
    if (g_pk.nq > 0) { q = 0; for (int k = 0; k < g_pk.nq; k++) if (RE(g_pk.q[k]) >= 0) g_pk.q[q++] = RE(g_pk.q[k]); g_pk.nq = q; }
    g_pk.pos = -1;   // (a new order)
    if (g_override >= 0) g_override = RE(g_override);
    if (g_override < 0) g_ov_pick = 0;
    g_pre_t = RE(g_pre_t);
    #undef RE
    // the old albums and artists, by name, for the phone's indices
    int *oat = g_at, *oar = g_ar, ona = g_na, onr = g_nr; struct album *oalb = g_alb; struct artist *oart = g_art;
    struct track *old = g_t;
    g_at = g_ar = NULL; g_alb = NULL; g_art = NULL;
    g_t = nt; g_nt = n; g_lib_ok = 1;
    memcpy(g_src_n, src_n, sizeof g_src_n);
    build_index();
    if (fresh) { xl_drop(&g_xt); xl_drop(&g_xa); xl_drop(&g_xr); free(map); }
    else {
        int *ma = malloc(((size_t)ona + 1) * sizeof *ma), *mr = malloc(((size_t)onr + 1) * sizeof *mr);
        for (int a = 0; ma && a < ona; a++) {   // the same album: its id, else its name and artist
            const struct track *f = &old[oat[oalb[a].start]];
            ma[a] = -1;
            for (int pass = 0; pass < 2 && ma[a] < 0; pass++)
                for (int b = 0; b < g_na; b++) {
                    const struct track *g = &g_t[g_at[g_alb[b].start]];
                    if (g->src != f->src) continue;
                    if (pass ? !strcasecmp(t_album(g), t_album(f)) && !strcasecmp(t_artist(g), t_artist(f)) : f->album_key[0] && !strcmp(g->album_key, f->album_key)) { ma[a] = b; break; }
                }
        }
        for (int r = 0; mr && r < onr; r++) {
            const char *name = t_artist(&old[oat[oalb[oar[oart[r].start]].start]]);
            mr[r] = -1;
            for (int b = 0; b < g_nr; b++) if (!strcasecmp(name, t_artist(&g_t[g_at[g_alb[g_ar[g_art[b].start]].start]]))) { mr[r] = b; break; }
        }
        xl_set(&g_xt, &g_xt_n, map, was, n);
        if (ma) xl_set(&g_xa, &g_xa_n, ma, ona, g_na); else xl_drop(&g_xa);
        if (mr) xl_set(&g_xr, &g_xr_n, mr, onr, g_nr); else xl_drop(&g_xr);
        if (g_xt || g_xa || g_xr) L("%s: the phone's lists moved (tracks %s, albums %s, artists %s): its next picks are matched to the new library",
                                    why, g_xt ? "moved" : "same", g_xa ? "moved" : "same", g_xr ? "moved" : "same");
    }
    free(oat); free(oar); free(oalb); free(oart);
    for (int k = 0; k < was; k++) free(old[k].key);   // (play() keeps its own copies of what it uses)
    free(old);
    if (map_cur >= 0) g_cur = map_cur; else if (g_cur >= g_nt) g_cur = 0;
    if (g_pos >= g_nt) g_pos = 0;
    set_order(g_shuffle, map_cur);
    live_fill("library changed");
    L("%s: %d -> %d tracks, playing track %d", why, was, n, map_cur);
    return 0;
}

// The library loaded again by itself, on its own thread (bg_load) so the music plays on: when a track is not on the
// server under its id (HTTP 404). At most once a minute (g_reload_gap); lib_swap runs on the player's thread (bg_poll).
static pthread_mutex_t g_load_mx = PTHREAD_MUTEX_INITIALIZER;   // one load at a time (the sources keep state while listing)
static int g_reload_gap = 60, g_bg, g_bg_stale, g_bg_n, g_bg_srcn[8];   // g_bg: 0 none, 1 loading, 2 loaded
static struct track *g_bg_t;
static pthread_t g_bg_th;
static double g_bg_at = -1e9;
static void *bg_load(void *u) {
    pthread_mutex_lock(&g_load_mx);
    g_bg_n = load_library(g_bg_t, NULL, NULL, g_bg_srcn);
    pthread_mutex_unlock(&g_load_mx);
    __atomic_store_n(&g_bg, 2, __ATOMIC_RELEASE);
    return u;
}
static int bg_reload(void) {   // 0: a reload is running (started now or before); -1: not now (one less than a minute ago)
    if (__atomic_load_n(&g_bg, __ATOMIC_ACQUIRE)) return 0;
    double t = now_s();
    if (t - g_bg_at < g_reload_gap) { L("reload: the last one by itself was %.0f s ago, not again yet", t - g_bg_at); return -1; }
    if (!(g_bg_t = calloc(MAXT, sizeof *g_bg_t))) return -1;
    g_bg_at = t; g_bg_stale = 0; g_bg = 1;
    if (pthread_create(&g_bg_th, NULL, bg_load, NULL)) { g_bg = 0; free(g_bg_t); g_bg_t = NULL; L("reload: thread could not start"); return -1; }
    L("reload: a track isn't on the server under its id: loading the library again (the music plays on)");
    return 0;
}

// "reload" / "login": the library again, here and now. login: the queue and the playing track start over. Returns 0 ok.
static void want_drop(void);
static int reload_library(const source *login_src, const char *login) {
    struct track *nt = calloc(MAXT, sizeof *nt);
    if (!nt) { L("reload: out of memory"); return -1; }
    int src_n[8];
    pthread_mutex_lock(&g_load_mx);
    int n = load_library(nt, login_src, login, src_n);
    pthread_mutex_unlock(&g_load_mx);
    if (n < 0) { free(nt); if (!login) notify("%s: refresh failed (see radio.log)", APP_NAME); return -1; }
    if (g_bg == 1) g_bg_stale = 1;   // (one of its own still loading: this one is newer)
    int fresh = login || !n;
    if (fresh) { g_cur = g_pos = g_nq = 0; g_override = -1; g_ov_pick = 0; g_pk.nq = -1; want_drop(); }
    if (lib_swap(nt, n, src_n, fresh, "reload")) return -1;
    notify("%s: %d tracks", APP_NAME, n);
    return 0;
}

// ---------------- player state ----------------
static long long g_outf;            // frames handed to the radio for this track
static long g_lastq;                // frames still queued at the last check
static int g_user_pause, g_paused, g_active;
static double g_follow_t;
static int g_heard = 1;              // the queue drains: someone plays it (else: another station, radio off, the pause menu)
static const char *state_str(void) { return g_paused ? "paused" : g_heard ? "playing" : "idle"; }
static char g_title[330], g_artist[160], g_song[200];   // now playing: "Artist - Title", and the two parts
// Internet radio (inet/): a station plays instead of the music (play_station). It never enters the library, the order, Up
// Next or live radio; next / previous step through the favourites; a song, an album or Up Next picked ends it.
static int g_inet;                  // a station plays
static int g_inet_go;               // 1: play g_ist_next (C_INET), -1: back to the music
static inet_st g_ist, g_ist_next;   // the station playing; the one to play next
static live *g_lv;                  // its stream
static char g_ist_state[16] = "off", g_ist_why[120], g_ist_song[200];   // what the phone shows for it
static uint64_t g_station;          // our station's game object (the feed plays on it), 0: none (over the tuned station)
static fb_station *g_fbst;          // our station (the SDK's station library: fbstation.h)
static const char *g_kind = "none (station=tuned)";   // "status": own, or why there is none
static int g_cover;
static double g_start;
static int g_played, g_errors;

// The station's wheel label: APP_NAME / title / artist, an empty line, the controls with the game's button glyphs
// (fb_station_song shares the room and turns '~' in the song into '-')
static void update_label(void) {
    if (!g_fbst || strchr(g_skip, 'l')) return;
    char ctl[112];
    if (g_inet) snprintf(ctl, sizeof ctl, "~INPUT_SCRIPT_LT~ ~INPUT_SCRIPT_RT~ Favourites   Internet radio");
    else snprintf(ctl, sizeof ctl, "~INPUT_SCRIPT_LT~ ~INPUT_SCRIPT_RT~ Skip   ~INPUT_SCRIPT_LS~ Shuffle: %s", g_shuffle ? "On" : "Off");
    int r = fb_station_song(g_fbst, g_song[0] ? g_song : g_title, g_song[0] ? g_artist : "", ctl);
    if (r) L("label: %s", fb_station_err(r));
}

static void write_nowplaying(const char *s) {
    FILE *f = fopen(NOWPLAYING, "w");
    if (f) { fprintf(f, "%.30s", s); fclose(f); }
}
// Paused on foot: the on-foot radio goes off too (else the station's own audio, or a game station, plays on); resumed:
// on again with its station. g_pause_off: we turned it off (only then is it turned on again).
static int g_pause_off;
static int g_pause_hand;   // paused with Pause (not the paused start): only then does the on-foot radio go / stay off
// Stop (a game station: Now Playing / the widget show Stop for it): the radio of where you are off, the station kept to
// show ("S <name>" from gs) and for Play. Cleared when a radio plays again (Play, the wheel, getting in a running car).
static uint64_t g_rstop; static char g_rstop_name[64];
static void pause_foot(int pause) {
    if (!g_game_ok || pt_in_vehicle()) return;
    if (pause && pt_radio_on()) { if (!game_foot_radio(0)) { g_pause_off = 1; L("paused: the on-foot radio off"); } }
    else if (!pause && g_pause_off) { g_pause_off = 0; if (!game_foot_radio(1)) L("playing: the on-foot radio on again"); }
}
static int g_place_off, g_place_resume;   // where you are is set to Off (Settings); it paused the music (play again elsewhere)
static double g_place_t;
static int g_live_sync;   // live radio: played again / tuned in / heard again: join the song on now (wait_room)
static int g_cur_pick;    // the song playing is one you picked (play, an album, the queue): live radio leaves it alone

// Where in which song: resume.txt, written every few seconds while it changes and at stop, read at the next start
// (a stop and start, an update, the next game): the song goes on from there. "<pid> <time> <playing> <s>\n<key>\n"
static int g_cur_open;   // g_cur's audio is open (play()), so g_outf is its position
static void save_resume(int force) {   // force: also unchanged (a fresh time: an update, playing, goes on playing)
    static long long last_at = -1; static int last_cur = -1, last_play = -1;
    if (!g_cur_open || !g_nt || g_cur < 0 || g_cur >= g_nt) return;
    long long at = (g_outf - pt_buffered()) / RATE;
    if (at < 0) at = 0;
    if (!force && at == last_at && g_cur == last_cur && (!g_user_pause) == last_play) return;
    FILE *f = fopen(RESUME_FILE ".new", "w");
    if (!f) return;
    fprintf(f, "%d %lld %d %lld\n%s\n", (int)game_pid(), (long long)time(NULL), !g_user_pause, at, g_t[g_cur].key);
    if (fclose(f) || rename(RESUME_FILE ".new", RESUME_FILE)) return;
    last_at = at; last_cur = g_cur; last_play = !g_user_pause;
}

static void apply_pause(void) {
    int eff = g_user_pause;
    if (eff == g_paused) return;
    g_paused = eff;
    pt_pause(eff);                  // paused: the station's own audio plays (in a vehicle; on foot the radio goes off)
    if (g_pause_hand || !eff) pause_foot(eff);
    L("%s", eff ? "paused" : "playing");
    if (!eff && g_title[0]) write_nowplaying(g_title);
    if (!eff) g_live_sync = 1;
    save_resume(0);
}

// Live radio: the song on now and how far into it. C_JUMP (g_override, g_start_at set) unless that's already what plays.
static int g_start_at;   // the next track opens here (s): a resume, live radio
static int live_join(void) {
    g_live_sync = 0;
    if (!g_live || !g_nt || g_cur_pick || g_inet) return C_NONE;   // (your pick plays on; the live radio after your picks end)
    long long x = l_clock(); struct lpos p; l_at(x, &p);
    int at = (int)((x - p.start) / 1000);
    long long here = (g_outf - pt_buffered()) / RATE;
    if (g_cur_open && p.t == g_cur && here >= at - 3 && here <= at + 3) return C_NONE;
    g_override = p.t; g_start_at = at; g_ov_pick = 0;
    live_anchor(&p);
    L("live: on now: track %d at %d s", p.t, at);
    return C_JUMP;
}
// Live radio, after track cur: the next (d 1) or previous (d -1) song from the top, now; the clock moves to match unless
// keep (tracks failing one after another: a server down).
static void live_next(int cur, int d, int keep) {
    long long x = l_clock(); struct lpos p; l_at(x, &p);
    if (p.t == cur) l_step(&p, d);   // (else: a song you picked, or the clock already on the next: that one)
    long long dms = keep ? 0 : p.start - x;
    g_live_ms += dms;
    live_anchor(&p);
    g_override = p.t; g_start_at = 0; g_ov_pick = 0;
    L("live: %s track %d from the top (clock %+.1f s, now %+lld s)", d > 0 ? "next" : "previous", p.t, dms / 1000.0, g_live_ms / 1000);
}

// ---------------- a track you picked ----------------
// play, playalbum, playq and the queue's next are opened before anything else stops, so a song that won't open never
// quietly turns into another one. A note says which one it couldn't play; then the next of the album / queue plays (at
// most PICK_TRIES songs in a row), else the song playing goes on (nothing playing: the live radio / the order). On an
// HTTP 404 (the server gave the song a new id: the file was added again) the library loads again first (bg_reload) and
// the same song is tried once more, found by its title, artist, album and length (g_want).
#define PICK_TRIES 5
static void *g_pre; static const source *g_pre_src;   // the pick, open (g_pre_t)
static struct { int on; struct track t; double at; } g_want;   // the pick looked for once the reload is in (its own copy)
static void want_drop(void) { if (g_want.on) track_free(&g_want.t); g_want.on = 0; }
static void want_set(int t) {
    want_drop();
    struct load_ctx c = { &g_want.t, 0, 1, g_t[t].src };
    const struct track *x = &g_t[t];
    src_item it = { x->key, x->album_key, x->title, x->artist, x->album, x->no, x->secs };
    if (!add_cb(&it, &c)) { g_want.on = 1; g_want.at = now_s(); }
}
static void pre_close(void) { if (g_pre) g_pre_src->close(g_pre); g_pre = NULL; g_pre_t = -1; }
// A new pick (a command, the queue's next). pos / save_q: the order's place and the queue to go back to if nothing
// opens (playalbum and playq replace the queue; drop: the entry picked, not put back)
static void pick_begin(int save_q, int drop) {
    pre_close();
    if (g_want.on) { L("pick: no longer looking for %s", g_want.t.label); want_drop(); }
    g_pk.tries = g_pk.reloaded = 0; g_pk.first[0] = 0; g_pk.pos = g_pos; g_pk.nq = -1;
    if (save_q) { g_pk.nq = 0; for (int k = 0; k < g_nq; k++) if (k != drop) g_pk.q[g_pk.nq++] = g_q[k]; }
}
static void pick_failed(const char *title) { if (!g_pk.tries++) snprintf(g_pk.first, sizeof g_pk.first, "%s", title); }
static void pick_note(void) {
    if (g_pk.tries == 1) notify("Couldn't play %.80s", g_pk.first);
    else if (g_pk.tries > 1) notify("Couldn't play %.80s or the next %d song%s", g_pk.first, g_pk.tries - 1, g_pk.tries > 2 ? "s" : "");
    g_pk.tries = 0;
}
static int pick_end(int have) {   // nothing opened: back to what was (the order's place, the queue before)
    pick_note();
    if (g_pk.pos >= 0 && g_pk.pos < g_nt) g_pos = g_pk.pos;
    if (g_pk.nq >= 0) { memcpy(g_q, g_pk.q, (size_t)g_pk.nq * sizeof g_q[0]); g_nq = g_pk.nq; }
    g_pk.nq = -1; g_override = -1; g_ov_pick = 0;
    L("pick: nothing opened: %s goes on", have ? "the song playing" : g_live ? "the live radio" : "the play order");
    return C_NONE;
}
static int pick_more(int have) {   // after one that won't open: the queue's next, else the end
    if (g_pk.tries >= PICK_TRIES) { L("pick: %d songs in a row won't open, stopped trying", g_pk.tries); return pick_end(have); }
    if (!g_nq) return pick_end(have);
    g_override = g_q[0]; g_ov_pick = 1;
    memmove(g_q, g_q + 1, (size_t)(g_nq - 1) * sizeof g_q[0]); g_nq--;
    L("pick: trying the next queued track %d", g_override);
    return C_JUMP;
}
// Opens g_override (a pick). have: a song plays meanwhile (it goes on if nothing opens). C_JUMP: open (g_pre);
// C_NONE: nothing opened; C_WAIT: looked for again once the library is in (bg_poll)
static int pick_open(int have) {
    char why[160];
    while (g_override >= 0) {
        int t = g_override; const source *s = g_t[t].src;
        pre_close();
        void *p = s->open(g_t[t].key, 0, why, sizeof why);
        if (p) { g_pre = p; g_pre_src = s; g_pre_t = t; g_start_at = 0; pick_note(); g_pk.nq = -1; return C_JUMP; }
        g_errors++;
        L("track %d (%s %s): cannot open: %s", t, s->id, g_t[t].key, why);
        if (!g_pk.reloaded && strstr(why, "HTTP 404") && !bg_reload()) {
            g_pk.reloaded = 1; want_set(t); g_override = -1; g_ov_pick = 0;
            L("track %d (%s): looking for it again once the library is in", t, g_t[t].label);
            return have ? C_NONE : C_WAIT;
        }
        pick_failed(g_t[t].title);
        if (pick_more(have) != C_JUMP) return C_NONE;
    }
    return C_NONE;
}
// The library loaded by itself is in (the player's thread): swapped in, then the song looked for. C_JUMP: g_override
// is a pick to open (that song, or the queue's next); C_NONE: nothing to do (or nothing left: the note is out).
static int bg_poll(int have) {
    if (__atomic_load_n(&g_bg, __ATOMIC_ACQUIRE) != 2) {
        if (!g_want.on || now_s() - g_want.at < 30) return C_NONE;
        L("pick: the library is taking too long, %s not played", g_want.t.label);   // (it goes on loading)
    } else {
        pthread_join(g_bg_th, NULL);
        g_bg = 0;
        if (g_bg_n >= 0 && !g_bg_stale) lib_swap(g_bg_t, g_bg_n, g_bg_srcn, 0, "reload (by itself)");
        else { L("reload (by itself): %s", g_bg_n < 0 ? "no source answered" : "a newer load came first"); for (int k = 0; k < g_bg_n; k++) free(g_bg_t[k].key); free(g_bg_t); }
        g_bg_t = NULL;
        if (!g_want.on) return C_NONE;
        int k = find_song(&g_want.t, g_t, g_nt, -1);
        if (k >= 0) {
            L("track found again: %s is track %d (%s %s), trying it once more", g_want.t.label, k, g_t[k].src->id, g_t[k].key);
            want_drop(); g_override = k; g_ov_pick = 1;
            return C_JUMP;
        }
        L("pick: %s isn't in the library now", g_want.t.label);
    }
    pick_failed(g_want.t.title); want_drop();
    return pick_more(have);
}

// ---------------- control protocol (PROTOCOL.md) ----------------
static int g_ctl = -1;
static double g_cmd_t;

static void src_set(const source *x, int on);
static const char *src_result(const source *x);
// Next / previous while a game station plays (radio on, tuned away from ours): step along the wheel instead of
// skipping our track. 1 = tuned, 0 = not on a game station (skip tracks as usual).
static int g_st_target = -1; static double g_st_due, g_st_t;   // the station pill: target, when to tune, last press
static int st_pending(double t) { return g_st_target >= 0 && (g_st_due || t - g_st_t < 3.0); }   // (3 s for the game to settle)
static int station_step(int d) {
    if (!g_game_ok || !g_station || !pt_radio_on()) return 0;
    uint64_t tn = game_tuned();
    if (!tn || tn == g_station) return 0;
    static char nm[1400]; int cur, n = game_stations(nm, sizeof nm, &cur);
    if (n < 2 || cur < 0) return 0;
    int k = (cur + d + n) % n, r = game_tune(k, 1);
    L("%s station: wheel %d -> %d (%s)", d > 0 ? "next" : "previous", cur, k, r ? "failed" : "ok");
    return !r;
}
static int do_cmd(const char *c) {
    // Pause / Play meant for what you hear: a game station is stopped / started again, not our (unheard) music. The
    // phone sends pause while its screen still shows ours (a station picked a moment before: its gs not seen yet)
    if (!strcmp(c, "pause") && g_game_ok && pt_radio_on()) { uint64_t tn = game_tuned(); if (tn && tn != g_station) { L("pause on a game station: stop it"); c = "radiostop"; } }
    if (!strcmp(c, "resume") && g_rstop) { L("play on a stopped game station: on again"); c = "radioplay"; }
    if (!strncmp(c, "mode", 4)) {   // accepted for compatibility: the radio plays only where the game's radio does
        const char *m = c + 4; while (*m == ' ') m++;
        g_mode_car = strncmp(m, "always", 6) != 0;
        L("mode %s (no effect)", g_mode_car ? "car" : "always");
        return C_NONE;
    }
    if (!strncmp(c, "vehicle", 7)) {   // "vehicle on|off": Settings "In a vehicle" Off
        g_car = strstr(c + 7, "on") != NULL || strchr(c + 7, '1') != NULL;
        save_setting("car", g_car ? "1" : "0");
        L("in a vehicle: %s", g_car ? "plays" : "off");
        return C_NONE;
    }
    if (!strncmp(c, "muffle", 6)) {   // "muffle on|off": the game's headphones muffle the world while its radio plays on foot
        g_headphone_muffle = strstr(c + 6, "on") != NULL || strchr(c + 6, '1') != NULL;
        save_setting("headphone_muffle", g_headphone_muffle ? "1" : "0");
        L("headphones muffle %s", g_headphone_muffle ? "on" : "off");
        return C_NONE;
    }
    if (!strncmp(c, "live", 4)) {   // "live on|off": live radio; "live reset": its clock back to everyone's (skips undone)
        if (strstr(c + 4, "reset")) { g_live_ms = 0; g_anc_key[0] = 0; live_save(); L("live: clock reset"); }
        else {
            g_live = strstr(c + 4, "on") != NULL || strchr(c + 4, '1') != NULL;
            save_setting("live", g_live ? "1" : "0");
            L("live radio %s", g_live ? "on" : "off");
        }
        if (g_live) { live_fill("on"); g_live_sync = 1; }   // (on: joins what's on now if it plays; off: the song plays on)
        else if (g_nt) set_order(g_shuffle, g_cur);
        return C_NONE;
    }
    if (!strncmp(c, "split", 5)) {   // "split on|off": separate on-foot / vehicle levels (both start at the current Media)
        g_split = strstr(c + 5, "on") != NULL || strchr(c + 5, '1') != NULL;
        save_setting("split_volume", g_split ? "1" : "0");
        if (g_split && g_media >= 0) { g_lvl_foot = g_lvl_car = g_media; save_level(0); save_level(1); }
        L("volume: separate on-foot / vehicle levels %s", g_split ? "on" : "off");
        return C_NONE;
    }
    if (!strncmp(c, "mediafoot ", 10) || !strncmp(c, "mediacar ", 9)) {   // "mediafoot|mediacar <0..10>": that level
        int car = c[5] == 'c', v = atoi(c + (car ? 9 : 10));
        if (v < 0) v = 0; if (v > 10) v = 10;
        *(car ? &g_lvl_car : &g_lvl_foot) = v; save_level(car);
        if (g_game_ok && (pt_in_vehicle() != 0) == car) g_lvl_want = v;   // where you are: into the game's Media now
        L("volume: %s level %d", car ? "vehicle" : "on-foot", v);
        return C_NONE;
    }
    if (!strcmp(c, "radiostop") || !strcmp(c, "radioplay")) {   // a game station: off / on again
        int play = c[5] == 'p', v = g_game_ok ? pt_in_vehicle() : 0, r = -9;
        if (g_game_ok && !play) {
            uint64_t tn = game_tuned();
            if (tn && pt_radio_on()) {
                r = v ? game_car_power(0) : game_foot_radio(0);
                if (v && !r) game_foot_radio(0);   // (the on-foot radio, pre-tuned, would come on when you get out)
                if (!r) { g_rstop = tn; if (game_station_name(tn, g_rstop_name, sizeof g_rstop_name)) snprintf(g_rstop_name, sizeof g_rstop_name, "Radio"); }
            } else r = -2;
        } else if (g_game_ok && g_rstop) { r = game_follow(g_rstop, v); if (!r) g_rstop = 0; }
        L("%s: %s (%d)", c, v ? "in a vehicle" : "on foot", r);
        return C_NONE;
    }
    if (!strncmp(c, "autolevel", 9)) {   // "autolevel on|off": our music levelled to the game stations' loudness
        int on = strstr(c, "off") == NULL; pt_autolevel(on); save_setting("auto_level", on ? "1" : "0");
        L("volume: auto level %s", on ? "on" : "off"); return C_NONE;
    }
    if (!strncmp(c, "ourgain ", 8)) {   // "ourgain <dB>": our music into the game's radio (-30..0)
        g_our_gain_db = atof(c + 8); if (g_our_gain_db > 0) g_our_gain_db = 0; if (g_our_gain_db < -30) g_our_gain_db = -30;
        char v[16]; snprintf(v, sizeof v, "%.1f", g_our_gain_db); save_setting("our_gain_db", v); apply_gain();
        L("volume: our music %.1f dB into the game's radio", g_our_gain_db);
        return C_NONE;
    }
    if (!strncmp(c, "overall ", 8)) {   // "overall <0..10>": the game's Overall level (master: the TV and the controller)
        int v = atoi(c + 8), r = !g_game_ok ? -9 : pt_game_paused() ? -8 : game_overall_set(v);
        L("volume: Overall %d (%s)", v, r ? "not set" : "set");
        if (!r && read_media()) apply_spk();
        return C_NONE;
    }
    if (!strncmp(c, "media ", 6)) {   // "media <0..10>": the game's Media level (the radio everywhere, the TV)
        int v = atoi(c + 6), r = !g_game_ok ? -9 : pt_game_paused() ? -8 : game_media_set(v);   // (not under the pause menu's own)
        L("volume: Media %d (%s)", v, r ? "not set" : "set");
        if (!r && read_media()) apply_spk();
        return C_NONE;
    }
    if (!strncmp(c, "shuffle", 7)) { toggle_shuffle(); return C_NONE; }
    if (!strncmp(c, "footout", 7) || !strncmp(c, "footvol", 7) || !strncmp(c, "foot", 4) || !strncmp(c, "padcar", 6) || !strncmp(c, "carlead", 7) || !strncmp(c, "ourlead", 7)) {
        char v[16];
        if (!strncmp(c, "ourlead", 7)) { g_our_lead = atoi(c + 7); if (g_our_lead > 300) g_our_lead = 300; if (g_our_lead < -300) g_our_lead = -300;
                                          snprintf(v, sizeof v, "%d", g_our_lead); save_setting("our_lead_ms", v); }
        else if (!strncmp(c, "carlead", 7)) { g_car_lead = atoi(c + 7); if (g_car_lead > 300) g_car_lead = 300; if (g_car_lead < -300) g_car_lead = -300;
                                          snprintf(v, sizeof v, "%d", g_car_lead); save_setting("car_lead_ms", v); }
        else if (!strncmp(c, "footout", 7)) { g_foot_out = out_of(c + 8); save_setting("foot_out", out_name(g_foot_out)); }
        else if (!strncmp(c, "footvol", 7)) { g_foot_vol = atoi(c + 7); if (g_foot_vol < 0) g_foot_vol = 0; if (g_foot_vol > 100) g_foot_vol = 100;
                                              snprintf(v, sizeof v, "%d", g_foot_vol); save_setting("foot_volume", v); }
        else if (!strncmp(c, "padcar", 6)) { const char *a = c + 6; while (*a == ' ') a++;
                                             g_pad_car = !strncmp(a, "only", 4) || *a == '2' ? 2 : *a ? !strncmp(a, "on", 2) || *a == '1' : !g_pad_car;
                                             save_setting("pad_car", g_pad_car == 2 ? "2" : g_pad_car ? "1" : "0"); }
        else { const char *a = c + 4; while (*a == ' ') a++;
               g_foot = *a ? !strncmp(a, "on", 2) || *a == '1' : !g_foot; save_setting("foot", g_foot ? "1" : "0");
               g_pocket = g_foot; save_setting("pocket", g_pocket ? "1" : "0"); }   // one switch: pocket radio = playing on foot
        apply_spk();
        L("speaker: foot %d (%s), pad_car %d, volume %d, sync %d ms, car lead %d ms (ours %+d)", g_foot, out_name(g_foot_out), g_pad_car, g_foot_vol, g_sync_ms, g_car_lead, g_our_lead);
        return C_NONE;
    }
    // play / playq / playalbum: a pick (pick_open). Track and album numbers from before a reload: lib_swap's g_xt / g_xa
    if (!strncmp(c, "playq ", 6)) {
        int j = atoi(c + 6);
        if (j < 0 || j >= g_nq) return C_NONE;
        pick_begin(1, j); g_ov_pick = 1;
        g_override = g_q[j];
        memmove(g_q, g_q + j + 1, (size_t)(g_nq - j - 1) * sizeof g_q[0]);
        g_nq -= j + 1;
        L("play queue entry %d: track %d", j, g_override);
        return C_JUMP;
    }
    if (!strncmp(c, "play ", 5)) {
        int i = atoi(c + 5), i0 = i;
        if ((i = xl(g_xt, g_xt_n, i)) != i0) L("play track %d: track %d since the reload", i0, i);
        if (i < 0 || i >= g_nt) return C_NONE;
        pick_begin(0, -1); g_ov_pick = 1;
        for (int k = 0; k < g_nt; k++) if (g_ord[k] == i) { g_pos = k; break; }
        g_override = i;
        L("play track %d", i);
        return C_JUMP;
    }
    if (!strncmp(c, "playalbum ", 10) || !strncmp(c, "enqueuealbum ", 13)) {   // "playalbum <a> <k>": its track k now, the rest queued
        int play = c[0] == 'p', a = -1, k = 0, a0;                            // (in place of the queue); "enqueuealbum <a>": all of it queued
        sscanf(c + (play ? 10 : 13), "%d %d", &a, &k);
        a0 = a;
        if ((a = xl(g_xa, g_xa_n, a)) != a0) L("album %d: album %d since the reload", a0, a);
        if (a < 0 || a >= g_na || k < 0 || k >= g_alb[a].n) return C_NONE;
        const struct album *al = &g_alb[a];
        if (play) {
            pick_begin(1, -1); g_ov_pick = 1;
            g_nq = 0;
            for (int j = k + 1; j < al->n && g_nq < MAXQ; j++) g_q[g_nq++] = g_at[al->start + j];
            g_override = g_at[al->start + k];
            L("play album %d (%s) from track %d, %d queued", a, t_album(&g_t[g_override]), k, g_nq);
            return C_JUMP;
        }
        int was = g_nq;
        for (int j = 0; j < al->n && g_nq < MAXQ; j++) g_q[g_nq++] = g_at[al->start + j];
        notify("Queued: %.80s (%d tracks)", t_album(&g_t[g_at[al->start]]), g_nq - was);
        return C_NONE;
    }
    if (!strncmp(c, "enqueue ", 8)) {
        int i = xl(g_xt, g_xt_n, atoi(c + 8));
        if (i >= 0 && i < g_nt && g_nq < MAXQ) { g_q[g_nq++] = i; notify("Queued: %.80s", g_t[i].label); }
        return C_NONE;
    }
    if (!strncmp(c, "login", 5)) {   // "login <url>\t<user>\t<pass>" (Jellyfin) or "login <source> <fields>"
        const source *ls = &src_jellyfin; const char *f = c[5] ? c + 6 : c + 5;
        { const char *sp = strchr(f, ' '), *tb = strchr(f, '\t'); const source *x;
          if (sp && (!tb || sp < tb) && (x = src_by_id(f, (size_t)(sp - f)))) { ls = x; f = sp + 1; } }
        if (c[5] != ' ') jf_error("invalid Jellyfin login fields");
        else {
            if (!src_enabled(ls)) src_set(ls, 1);   // (signing in to a source turns it on)
            if (!reload_library(ls, f)) {
                g_title[0] = g_song[0] = 0;
                g_outf = g_lastq = 0;
                write_nowplaying("");
                update_label();
                return C_JUMP;
            }
        }
        return C_NONE;
    }
    if (!strncmp(c, "reload", 6)) {
        if (!reload_library(NULL, NULL) && !g_nt) {
            g_title[0] = g_song[0] = 0;
            write_nowplaying("");
            update_label();
            return C_JUMP;
        }
        return C_NONE;
    }
    if (!strncmp(c, "next", 4)) return station_step(1) ? C_NONE : C_NEXT;
    if (!strncmp(c, "prev", 4)) return station_step(-1) ? C_NONE : C_PREV;
    if (!strncmp(c, "stop", 4)) return C_STOP;
    if (!strncmp(c, "streams", 7)) { pt_dump(); return C_NONE; }
    if (!strncmp(c, "pocket", 6)) { const char *a = c + 6; while (*a == ' ') a++;
                                     g_pocket = *a ? !strncmp(a, "on", 2) || *a == '1' : !g_pocket; save_setting("pocket", g_pocket ? "1" : "0");
                                     g_foot = g_pocket; save_setting("foot", g_foot ? "1" : "0"); apply_spk();   // off: music only in the car
                                     L("pocket radio %s (on foot %s)", g_pocket ? "on" : "off", g_foot ? "plays" : "held"); return C_NONE; }
    if (!strncmp(c, "peek ", 5)) { unsigned long long a = strtoull(c + 5, NULL, 16); const char *sp = strchr(c + 5, ' ');
                                   if (g_game_ok) game_peek(a, sp ? atoi(sp + 1) : 4); return C_NONE; }
    if (!strncmp(c, "pcap", 4)) { pt_pcap(); return C_NONE; }
    if (!strncmp(c, "capture", 7)) { spk_capture(); return C_NONE; }
    if (!strncmp(c, "dancewatch", 10)) { if (g_game_ok) game_dancewatch(atoi(c + 10) > 0 ? atoi(c + 10) : 3600); return C_NONE; }
    if (!strncmp(c, "dancediag", 9) || !strncmp(c, "dancereset", 10)) { if (g_game_ok) game_dance_diag(c[5] == 'r'); return C_NONE; }
    if (!strncmp(c, "beatbpm", 7)) { if (g_game_ok) game_beat_bpm((float)atof(c + 7)); return C_NONE; }
    if (!strncmp(c, "beatgenre", 9)) { if (g_game_ok) game_beat_genre(atoi(c + 9)); return C_NONE; }
    if (!strncmp(c, "beatdiag", 8)) { if (g_game_ok) game_beat_diag(); return C_NONE; }
    if (!strncmp(c, "catwatch", 8)) { if (g_game_ok) game_catwatch(atoi(c + 8) > 0 ? atoi(c + 8) : 120); return C_NONE; }
    if (!strncmp(c, "voices", 6)) { pt_watch(atoi(c + 6) > 0 ? atoi(c + 6) : 60); return C_NONE; }
    if (!strncmp(c, "iconstat", 8)) { if (g_game_ok) game_icon_stat(); return C_NONE; }
    if (!strncmp(c, "iconload", 8)) { if (g_game_ok) { int r = game_icon_load(); L("icons: load %d", r); } return C_NONE; }
    if (!strncmp(c, "tunediag", 8)) { if (g_game_ok) game_tune_diag(); return C_NONE; }
    if (!strncmp(c, "trackinfo", 9)) { if (g_game_ok) game_track_diag(); return C_NONE; }
    if (!strncmp(c, "pause", 5) || !strncmp(c, "resume", 6)) g_place_resume = 0;   // by hand: kept where you go
    if (!strncmp(c, "pause", 5)) { g_user_pause = 1; g_pause_hand = 1; apply_pause(); notify("%s paused", APP_NAME); }
    else if (!strncmp(c, "resume", 6)) { g_user_pause = 0; g_pause_hand = 0; apply_pause(); notify("%s playing", APP_NAME); }
    else if (!strncmp(c, "vol", 3)) { g_volume = atoi(c + 3); L("volume %d (stored; the game's radio volume applies)", g_volume); }
    return C_NONE;
}

static const char *label_of(int i) { return i >= 0 && i < g_nt ? g_t[i].label : ""; }

static int list_reply(const char *c, char *a, size_t an) {
    if (c[0] == 'n' && g_inet)      // np, a station: no times; "<station> - <its song>", else "Internet radio - <station>"
        return snprintf(a, an, "-1 -1 %s %d/%d vol %d sh %d q %d %s", state_str(), g_nt ? g_cur + 1 : 1, g_nt ? g_nt : 1, g_volume, g_shuffle, g_nq, g_title);
        // (an empty library: 1/1, so a phone app shows the station, not its "No music yet")
    if (c[0] == 'n') {              // np
        int el = (int)((g_outf - g_lastq) / RATE), tot = g_nt ? g_t[g_cur].secs : 0;
        if (el < 0) el = 0;
        if (tot > 0 && el > tot) el = tot;
        return snprintf(a, an, "%d %d %s %d/%d vol %d sh %d q %d %s", tot > 0 ? el : -1, tot > 0 ? tot : -1,
                        state_str(), g_nt ? g_cur + 1 : 0, g_nt, g_volume, g_shuffle, g_nq, g_title);
    }
    if (!strncmp(c, "albums", 6) || !strncmp(c, "artists", 7) || !strncmp(c, "album ", 6)) {
        // "albums <off> <n> [<artist>]": "<total>" then "a<album>\t<name>\t<artist · n tracks>" lines;
        // "artists <off> <n>": "r<artist>\t<name>\t<n albums · n tracks>"; "album <a> <off> <n>": "t<k> <track>\t<title>\t<no · artist>"
        int off = 0, n = 8, x = -1, total, m;
        // (from before a reload: an artist or album number is matched to the new library; listing them again ends that)
        if (c[5] == 's') { sscanf(c + 6, "%d %d %d", &off, &n, &x); if (x >= 0 && (x = xl(g_xr, g_xr_n, x)) < 0) return snprintf(a, an, "0"); xl_drop(&g_xa); }
        else if (c[1] == 'r') { sscanf(c + 7, "%d %d", &off, &n); xl_drop(&g_xr); }
        else { sscanf(c + 6, "%d %d %d", &x, &off, &n); x = xl(g_xa, g_xa_n, x); if (x < 0 || x >= g_na) return snprintf(a, an, "0"); }
        if (n > 12) n = 12;
        int arts = c[1] == 'r', alb = c[5] == ' ', byart = !arts && !alb && x >= 0 && x < g_nr;
        total = arts ? g_nr : alb ? g_alb[x].n : byart ? g_art[x].n : g_na;
        m = snprintf(a, an, "%d", total);
        for (int k = off; k >= 0 && k < off + n && k < total && (size_t)m < an - 1; k++) {
            char l2[96];
            if (arts) {
                const struct artist *r = &g_art[k];
                snprintf(l2, sizeof l2, "%d album%s \xc2\xb7 %d track%s", r->n, r->n == 1 ? "" : "s", r->tracks, r->tracks == 1 ? "" : "s");
                m += snprintf(a + m, an - (size_t)m, "\nr%d\t%.60s\t%s", k, t_artist(&g_t[g_at[g_alb[g_ar[r->start]].start]]), l2);
            } else if (alb) {
                const struct track *t = &g_t[g_at[g_alb[x].start + k]];
                if (t->no) snprintf(l2, sizeof l2, "%d \xc2\xb7 %.60s", t->no, t_artist(t)); else snprintf(l2, sizeof l2, "%.60s", t_artist(t));
                m += snprintf(a + m, an - (size_t)m, "\nt%d %d %d\t%.60s\t%s", k, g_at[g_alb[x].start + k], t->secs > 0 ? t->secs : 0, t->title, l2);
            } else {
                int ai = byart ? g_ar[g_art[x].start + k] : k;
                const struct track *t = &g_t[g_at[g_alb[ai].start]];
                snprintf(l2, sizeof l2, "%.50s \xc2\xb7 %d track%s", t_artist(t), g_alb[ai].n, g_alb[ai].n == 1 ? "" : "s");
                m += snprintf(a + m, an - (size_t)m, "\na%d\t%.60s\t%s", ai, t_album(t), l2);
            }
        }
        return m < (int)an ? m : (int)an - 1;
    }
    int up = c[0] == 'u', off = 0, n = 8;
    sscanf(c + (up ? 6 : 3), "%d %d", &off, &n);
    xl_drop(&g_xt);   // (the phone has the new track numbers now)
    if (n > 12) n = 12;
    int total = up ? g_nq + (g_nt > 1 ? g_nt - 1 : 0) : g_nt;
    int m = snprintf(a, an, "%d", total);
    for (int k = off; k >= 0 && k < off + n && k < total; k++) {
        int isq = up && k < g_nq, idx = isq ? g_q[k] : up ? g_ord[(g_pos + 1 + (k - g_nq)) % g_nt] : k;
        char t[64];
        snprintf(t, sizeof t, "%s", label_of(idx));
        m += snprintf(a + m, an - (size_t)m, "\n%c%d %d\t%s", isq ? 'q' : 'o', isq ? k : idx, g_t[idx].secs > 0 ? g_t[idx].secs : 0, t);
        if ((size_t)m >= an - 1) { m = (int)an - 1; break; }
    }
    return m;
}

static int diag(char *d, size_t n) {
    return snprintf(d, n,
        "=== %s diag ===\n"
        "version: %s\n"
        "uptime: %.0fs\n"
        "state: %s\n"
        "track: %d/%d  \"%s\"\n"
        "library: %d tracks (%s), shuffle=%d, queued %d, live radio %s (clock %+lld s)\n"
        "game: pid %d, %s, station %s\n"
        "radio feed: %s, buffered %.2f s\n"
        "tracks played: %d\n"
        "errors: %d\n",
        APP_NAME, APP_VERSION, now_s() - g_start, g_paused ? "paused" : "playing",
        g_nt ? g_cur + 1 : 0, g_nt, g_title,
        g_nt, g_lib_ok ? src_summary() : "no source answered", g_shuffle, g_nq, g_live ? "on" : "off", g_live_ms / 1000,
        (int)game_pid(), g_game_ok ? "attached" : "waiting", g_kind,
        g_active ? "active" : "idle", pt_buffered() / (double)RATE,
        g_played, g_errors);
}


// ---- sign-in page: http://127.0.0.1:9114/ (loopback only), opened in the PS5 browser by the phone app: its text
// fields get the system keyboard. GET: the form and the current state (jf_status). POST /login: url, user, pass
// (urlencoded) -> the same path as the UDP "login" command, run after the reply is sent.
#define WEB_PORT 9114
static int g_web = -1;
static char g_web_login[JF_LOGIN_MAX + 1];
static void web_open(void) {
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET; a.sin_port = htons(WEB_PORT); a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int one = 1;
    g_web = socket(AF_INET, SOCK_STREAM, 0);
    if (g_web < 0) return;
    setsockopt(g_web, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (bind(g_web, (struct sockaddr *)&a, sizeof a) || listen(g_web, 2)) { L("sign-in page: port %d busy", WEB_PORT); close(g_web); g_web = -1; return; }
    fcntl(g_web, F_SETFL, fcntl(g_web, F_GETFL) | O_NONBLOCK);   // polled; an accepted socket inherits it (cleared there)
    L("sign-in page: http://127.0.0.1:%d/", WEB_PORT);
}
static int hexv(int c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }
static int form_field(const char *body, const char *key, char *out, size_t cap) {   // urlencoded; 0: found, fits
    size_t kl = strlen(key);
    for (const char *p = body; p && *p; p = strchr(p, '&') ? strchr(p, '&') + 1 : NULL) {
        if (strncmp(p, key, kl) || p[kl] != '=') continue;
        size_t o = 0;
        for (const char *q = p + kl + 1; *q && *q != '&'; q++) {
            int c = (unsigned char)*q;
            if (c == '+') c = ' ';
            else if (c == '%' && hexv(q[1]) >= 0 && hexv(q[2]) >= 0) { c = hexv(q[1]) * 16 + hexv(q[2]); q += 2; }
            if (c == '\t' || c == '\r' || c == '\n' || !c || o + 1 >= cap) return -1;
            out[o++] = (char)c;
        }
        out[o] = 0; return 0;
    }
    return -1;
}
static void html_esc(char *o, size_t cap, const char *s) {
    size_t n = 0;
    for (; *s && n + 7 < cap; s++) {
        const char *e = *s == '<' ? "&lt;" : *s == '>' ? "&gt;" : *s == '&' ? "&amp;" : *s == '"' ? "&quot;" : NULL;
        if (e) { size_t l = strlen(e); memcpy(o + n, e, l); n += l; } else o[n++] = *s;
    }
    o[n] = 0;
}
static char g_web_url[JF_URL_MAX + 1], g_web_user[JF_USER_MAX + 1];   // the last attempt's (prefilled; never the password)
static int g_web_state;   // 0 nothing sent, 1 signing in, 2 done: g_web_res
static char g_web_res[300];
static void web_send(int s, const char *type, const char *b, int n) {
    char hd[200]; int hl = snprintf(hd, sizeof hd, "HTTP/1.0 200 OK\r\nContent-Type: %s\r\nCache-Control: no-store\r\nContent-Length: %d\r\nConnection: close\r\n\r\n", type, n);
    send(s, hd, hl, 0); send(s, b, n, 0);
}
// The sources page: a card per source (sources/), each with its switch and status (GET /src, polled). Jellyfin's
// card has the sign-in form (R2 on the PS5 keyboard submits: with a field still empty the page moves to it
// instead), Plex's the plex.tv/link code, Local files where to put them and a rescan.
static const char WEB_PAGE[] =
    "<!doctype html><html><head><meta charset=utf-8><meta name=viewport content='width=device-width'><title>" APP_NAME "</title>"
    "<style>body{background:#101114;color:#eee;font:24px sans-serif;margin:0;display:flex;justify-content:center}"
    "main{width:min(720px,92vw);margin:5vh 0}h1{color:#e88ab4;font-size:34px;margin:0 0 18px}"
    ".c{background:#17181c;border:2px solid #24262c;border-radius:18px;padding:18px 22px;margin:0 0 18px}"
    ".h{display:flex;align-items:center;justify-content:space-between}.h b{font-size:28px}"
    ".st{color:#aaa;margin:6px 0 4px;min-height:30px}.ok{color:#8fe3a0}.er{color:#ff8f8f}"
    "input{display:block;width:100%%;box-sizing:border-box;font:24px sans-serif;padding:12px;margin:10px 0 0;border-radius:10px;"
    "border:2px solid #333;background:#1c1d22;color:#fff}input:focus,button:focus{border-color:#e88ab4;outline:0}"
    "button{font:24px sans-serif;padding:12px 26px;border:2px solid transparent;border-radius:30px;background:#e88ab4;color:#111;margin:12px 10px 0 0}"
    "button.g{background:#2a2c33;color:#eee}.sw{min-width:110px;margin:0}.off{background:#2a2c33;color:#999}"
    ".code{font:bold 56px monospace;letter-spacing:10px;color:#fff;margin:8px 0}details{margin-top:8px;color:#aaa}"
    "small{color:#888}</style></head><body><main><h1>Music sources</h1>"
    "<div class=c id=c-jellyfin><div class=h><b>Jellyfin</b><button class=sw>On</button></div><div class=st></div>"
    "<form id=jf autocomplete=off><input name=url placeholder='Server, e.g. 192.168.1.10:8096' value=\"%s\" autocapitalize=off enterkeyhint=next>"
    "<input name=user placeholder=Username value=\"%s\" autocapitalize=off enterkeyhint=next>"
    "<input name=pass type=password placeholder=Password enterkeyhint=go><button>Sign in</button></form></div>"
    "<div class=c id=c-plex><div class=h><b>Plex</b><button class=sw>On</button></div><div class=st></div>"
    "<div id=px></div><button id=pl>Link with plex.tv</button><button id=pf class=g>Forget</button>"
    "<details><summary>Server address and token instead</summary><form id=pm autocomplete=off>"
    "<input name=url placeholder='Server, e.g. 192.168.1.10:32400' autocapitalize=off enterkeyhint=next>"
    "<input name=token placeholder='X-Plex-Token' autocapitalize=off enterkeyhint=go><button>Use this server</button></form></details></div>"
    "<div class=c id=c-local><div class=h><b>Local files</b><button class=sw>On</button></div><div class=st></div>"
    "<small>MP3, FLAC, WAV or Ogg in " DATA_DIR "/music/ (FTP) or a music folder on a USB drive. Folders become albums: "
    "Artist/Album/01 Title.flac.</small><br><button id=lr class=g>Scan again</button></div>"
    "<small>Changes apply right away. Press the PS button to go back to the game.</small></main>"
    "<script>function $(q,e){return(e||document).querySelector(q)}"
    "function rq(m,u,b,f){var x=new XMLHttpRequest();x.open(m,u);x.onload=function(){f&&f(x.responseText)};"
    "x.onerror=function(){f&&f('error The radio is not answering')};x.send(b||null)}"
    "function say(id,t,c){var e=$('#c-'+id+' .st');e.textContent=t;e.className='st '+(c||'')}"
    "var busy={};function refresh(){rq('GET','/src?'+Date.now(),0,function(t){t.split('\\n').forEach(function(l){"
    "var f=l.split('\\t');if(f.length<4||busy[f[0]])return;var c=$('#c-'+f[0]);if(!c)return;var on=f[1]=='1',sw=$('.sw',c);"
    "sw.textContent=on?'On':'Off';sw.className='sw'+(on?'':' off');sw.dataset.on=on?1:0;"
    "say(f[0],on?(+f[2]>=0?f[2]+' tracks \\u2014 ':'')+f[3].replace(/^(ok|error|err) /,''):'Off',on&&+f[2]>0?'ok':on&&+f[2]<0?'er':'')})})}"
    "document.querySelectorAll('.sw').forEach(function(b){b.onclick=function(){var id=b.closest('.c').id.slice(2);"
    "say(id,'Loading\\u2026');rq('POST','/toggle','id='+id+'&on='+(b.dataset.on=='1'?0:1),function(){setTimeout(refresh,1500)})}});"
    "function wait(id,ok){busy[id]=1;rq('GET','/status?'+Date.now(),0,function(t){if(t.indexOf('wait')==0)return setTimeout(function(){wait(id,ok)},700);"
    "busy[id]=0;if(t.indexOf('ok')==0){say(id,ok,'ok');setTimeout(refresh,800)}else say(id,t.replace(/^(error|err) /,''),'er')})}"
    "var f=$('#jf'),i=f.querySelectorAll('input');f.onsubmit=function(e){e.preventDefault();"
    "for(var k=0;k<2;k++)if(!i[k].value.trim()){i[k].focus();return}if(!i[2].value&&document.activeElement!==i[2]){i[2].focus();return}"
    "var u=i[0].value.trim();if(!/^https?:\\/\\//i.test(u))u='http://'+u;say('jellyfin','Signing in\\u2026');"
    "rq('POST','/login','url='+encodeURIComponent(u)+'&user='+encodeURIComponent(i[1].value.trim())+'&pass='+encodeURIComponent(i[2].value),"
    "function(){wait('jellyfin','Signed in \\u2713')})};"
    "var pm=$('#pm'),pi=pm.querySelectorAll('input');pm.onsubmit=function(e){e.preventDefault();if(!pi[0].value.trim()){pi[0].focus();return}"
    "if(!pi[1].value.trim()){pi[1].focus();return}var u=pi[0].value.trim();if(!/^https?:\\/\\//i.test(u))u='http://'+u;say('plex','Connecting\\u2026');"
    "rq('POST','/plex/login','url='+encodeURIComponent(u)+'&token='+encodeURIComponent(pi[1].value.trim()),function(){wait('plex','Connected \\u2713')})};"
    "var px=$('#px'),pt=0;$('#pl').onclick=function(){busy.plex=1;say('plex','Asking plex.tv for a code\\u2026');rq('POST','/plex/pin',0,function(t){"
    "if(t.indexOf('code ')){busy.plex=0;return say('plex',t.replace(/^err /,''),'er')}"
    "px.innerHTML='<div>On your phone or computer, open <b>plex.tv/link</b> and enter</div><div class=code></div>';$('.code',px).textContent=t.slice(5);"
    "say('plex','Waiting for plex.tv\\u2026');clearTimeout(pt);(function poll(){rq('POST','/plex/poll',0,function(t){"
    "if(t.indexOf('wait')==0){pt=setTimeout(poll,2500);return}px.innerHTML='';busy.plex=0;"
    "if(t.indexOf('ok')==0){say('plex','Linked to '+t.slice(3)+' \\u2713 Loading the library\\u2026','ok');setTimeout(refresh,3000)}else say('plex',t.replace(/^err /,''),'er')})})()})};"
    "$('#pf').onclick=function(){clearTimeout(pt);px.innerHTML='';busy.plex=0;rq('POST','/plex/forget',0,function(){setTimeout(refresh,1000)})};"
    "$('#lr').onclick=function(){say('local','Scanning\\u2026');busy.local=1;rq('POST','/rescan',0,function(){setTimeout(function(){busy.local=0;refresh()},2500)})};"
    "refresh();setInterval(refresh,5000)</script></body></html>";
static void web_reply(int s) {
    char u[JF_URL_MAX * 6 + 1], n[JF_USER_MAX * 6 + 1];
    static char h[sizeof WEB_PAGE + sizeof u + sizeof n];
    html_esc(u, sizeof u, g_web_url); html_esc(n, sizeof n, g_web_user);
    int b = snprintf(h, sizeof h, WEB_PAGE, u, n);
    web_send(s, "text/html; charset=utf-8", h, b);
}
static int src_list(char *a, size_t cap) {   // "<id>\t<on 0/1>\t<tracks, -1 = none>\t<status>" per source, one per line
    int m = 0;
    for (int i = 0; g_sources[i] && m < (int)cap; i++)
        m += snprintf(a + m, cap - (size_t)m, "%s%s\t%d\t%d\t%s", i ? "\n" : "", g_sources[i]->id,
                      src_enabled(g_sources[i]), g_src_n[i], g_sources[i]->status());
    return m < (int)cap ? m : (int)cap - 1;
}
static void src_set(const source *x, int on) {   // enable / disable a source in sources= (the library: "reload")
    char nl[64] = ""; size_t k = 0;
    for (int i = 0; g_sources[i]; i++)
        if (g_sources[i] == x ? on : src_enabled(g_sources[i])) k += (size_t)snprintf(nl + k, sizeof nl - k, "%s%s", k ? "," : "", g_sources[i]->id);
    snprintf(g_srcs, sizeof g_srcs, "%s", nl); save_setting("sources", g_srcs);
    L("sources: %s", g_srcs[0] ? g_srcs : "(none)");
}
static const char *src_result(const source *x) {   // "ok <status>" when x loaded, else "error <status>"
    static char b[200]; int i = 0;
    while (g_sources[i] && g_sources[i] != x) i++;
    snprintf(b, sizeof b, "%s %s", g_sources[i] && g_src_n[i] >= 0 ? "ok" : "error", x->status());
    return b;
}
static char g_web_job[16];   // a command to run once the reply is sent ("reload")
static int web_poll(void) {   // C_JUMP after a sign-in (the library changed), else C_NONE
    if (g_web < 0) return C_NONE;
    int s = accept(g_web, NULL, NULL);
    if (s < 0) {
        if (g_web_login[0]) {
            int plex = !strncmp(g_web_login, "login plex ", 11);
            int r = do_cmd(g_web_login); jf_wipe(g_web_login, sizeof g_web_login);
            snprintf(g_web_res, sizeof g_web_res, "%s", plex ? src_result(&src_plex) : jf_status()); g_web_state = 2;
            L("sign-in page: %s", !strncmp(g_web_res, "ok", 2) ? "signed in" : "sign-in failed");
            return r;
        }
        if (g_web_job[0]) {
            char j[sizeof g_web_job]; snprintf(j, sizeof j, "%s", g_web_job); g_web_job[0] = 0;
            int r = do_cmd(j);
            if (g_web_state == 1) { snprintf(g_web_res, sizeof g_web_res, "%s", src_result(&src_plex)); g_web_state = 2; }   // (a Plex sign-in waits for this load)
            return r;
        }
        return C_NONE;
    }
    fcntl(s, F_SETFL, fcntl(s, F_GETFL) & ~O_NONBLOCK);
    struct timeval tv = { 2, 0 }; setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    static char rq[4096]; size_t n = 0; ssize_t k; char *body = NULL; long cl = 0;
    while (n + 1 < sizeof rq && (k = recv(s, rq + n, sizeof rq - 1 - n, 0)) > 0) {
        n += (size_t)k; rq[n] = 0;
        if (!body && (body = strstr(rq, "\r\n\r\n"))) {
            body += 4;
            const char *c = strcasestr(rq, "\r\ncontent-length:"); cl = c ? atol(c + 17) : 0;
        }
        if (body && (size_t)(body - rq) + (size_t)cl <= n) break;
    }
    if (!strncmp(rq, "POST /login", 11) && body) {
        char url[JF_URL_MAX + 1], user[JF_USER_MAX + 1], pass[JF_PASS_MAX + 1];
        if (form_field(body, "url", url, sizeof url) || form_field(body, "user", user, sizeof user) || form_field(body, "pass", pass, sizeof pass) || !url[0] || !user[0]) {
            snprintf(g_web_res, sizeof g_web_res, "error fill in the server, username and password"); g_web_state = 2;
        } else {
            snprintf(g_web_url, sizeof g_web_url, "%s", url); snprintf(g_web_user, sizeof g_web_user, "%s", user);
            snprintf(g_web_login, sizeof g_web_login, "login %s\t%s\t%s", url, user, pass);
            g_web_state = 1;
        }
        jf_wipe(pass, sizeof pass);
        web_send(s, "text/plain", "sent", 4);
    } else if (!strncmp(rq, "POST /plex/login", 16) && body) {   // the address and token by hand
        char url[256], tok[200];
        if (form_field(body, "url", url, sizeof url) || form_field(body, "token", tok, sizeof tok) || !url[0] || !tok[0]) {
            snprintf(g_web_res, sizeof g_web_res, "error fill in the server and the token"); g_web_state = 2;
        } else {
            snprintf(g_web_login, sizeof g_web_login, "login plex %s\t%s", url, tok);
            g_web_state = 1;
        }
        jf_wipe(tok, sizeof tok);
        web_send(s, "text/plain", "sent", 4);
    } else if (!strncmp(rq, "POST /plex/", 11)) {   // pin / poll / forget: plex.c's commands, answered here
        char cmd[16] = "", a[200] = "";
        sscanf(rq + 11, "%15[a-z]", cmd);
        int reload = src_plex.ctl(cmd, a, (int)sizeof a);
        if (strcmp(cmd, "poll") || strncmp(a, "wait", 4)) L("sign-in page: plex %s: %s", cmd, a);
        if (reload) { if (!src_enabled(&src_plex)) src_set(&src_plex, 1); snprintf(g_web_job, sizeof g_web_job, "reload"); }
        web_send(s, "text/plain; charset=utf-8", a, (int)strlen(a));
    } else if (!strncmp(rq, "POST /toggle", 12) && body) {
        char id[16], on[4];
        const source *x = !form_field(body, "id", id, sizeof id) && !form_field(body, "on", on, sizeof on) ? src_by_id(id, strlen(id)) : NULL;
        if (x) { src_set(x, on[0] == '1'); snprintf(g_web_job, sizeof g_web_job, "reload"); }
        web_send(s, "text/plain", x ? "ok" : "err", x ? 2 : 3);
    } else if (!strncmp(rq, "POST /rescan", 12)) {
        snprintf(g_web_job, sizeof g_web_job, "reload");
        web_send(s, "text/plain", "ok", 2);
    } else if (!strncmp(rq, "GET /src", 8)) {
        static char a[1400]; int m = src_list(a, sizeof a);
        web_send(s, "text/plain; charset=utf-8", a, m);
    } else if (!strncmp(rq, "GET /status", 11)) {
        const char *t = g_web_state == 1 ? "wait" : g_web_state == 2 ? g_web_res : jf_status();
        web_send(s, "text/plain; charset=utf-8", t, (int)strlen(t));
    } else if (!strncmp(rq, "GET / ", 6) || !strncmp(rq, "GET /?", 6)) web_reply(s);
    else { const char *nf = "HTTP/1.0 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"; send(s, nf, strlen(nf), 0); }
    jf_wipe(rq, sizeof rq);
    close(s);
    return C_NONE;
}
#ifdef FM_TEST
static const char *fm_test_cmd(void);   // the offline test's commands (tests/player.c), as if from the phone
#endif
// "inet ...": internet radio's commands (PROTOCOL.md). *rc: C_INET when a station is to start or end
static int inet_cmd(const char *c, char *a, size_t an, int *rc) {
    int w = 0, i = 0, off = 0, n = 6; inet_st st;
    if (!strncmp(c, "list ", 5)) { sscanf(c + 5, "%d %d %d", &w, &off, &n); if (n > 12) n = 12; return inet_list(w, off, n, a, an); }
    if (!strncmp(c, "find ", 5)) return snprintf(a, an, inet_find(c + 5) ? "err" : "ok");
    if (!strncmp(c, "pick ", 5)) {
        sscanf(c + 5, "%d %d", &w, &i);
        int k = inet_pick(w, i, &st);
        if (k == 1) { g_ist_next = st; g_inet_go = 1; *rc = C_INET; L("inet: play %s", st.name); }
        return snprintf(a, an, k == 1 ? "play" : k == 0 ? "list" : "err");
    }
    if (!strncmp(c, "fav ", 4)) { int k = inet_fav(atoi(c + 4)); return snprintf(a, an, k < 0 ? "err" : k ? "on" : "off"); }
    if (!strcmp(c, "favnow")) { int k = g_inet ? inet_fav_st(&g_ist) : -1; return snprintf(a, an, k < 0 ? "err" : k ? "on" : "off"); }
    if (!strcmp(c, "last")) {
        if (inet_last(&st)) return snprintf(a, an, "err none");
        g_ist_next = st; g_inet_go = 1; *rc = C_INET; L("inet: play the last station, %s", st.name);
        return snprintf(a, an, "play");
    }
    if (!strcmp(c, "stop")) { if (g_inet) { g_inet_go = -1; *rc = C_INET; L("inet: back to the music"); } return snprintf(a, an, "ok"); }
    if (!strcmp(c, "state")) {   // "<on> <favourite> <off|connecting|playing|again|failed>\t<station>\t<song>\t<why>\t<the last station>"
        int have = !inet_last(&st);
        return snprintf(a, an, "%d %d %s\t%.90s\t%.150s\t%.110s\t%.90s", g_inet, g_inet && inet_is_fav(g_ist.uuid), g_inet ? g_ist_state : "off",
                        g_inet ? g_ist.name : "", g_inet ? g_ist_song : "", g_inet ? g_ist_why : "", have ? st.name : "");
    }
    return snprintf(a, an, "err");
}
static ssize_t ctl_recv(char *c, size_t n, struct sockaddr_in *from, socklen_t *fl) {
#ifdef FM_TEST
    const char *t = fm_test_cmd();
    if (t) { size_t k = strlen(t) < n ? strlen(t) : n; memcpy(c, t, k); memset(from, 0, sizeof *from); return (ssize_t)k; }
#endif
    return g_ctl < 0 ? -1 : recvfrom(g_ctl, c, n, MSG_DONTWAIT, (struct sockaddr *)from, fl);
}
static int poll_cmd(void) {
    int r = C_NONE;
    if ((r = web_poll()) != C_NONE) return r;
    if (!access(FB_STOP, F_OK)) { unlink(FB_STOP); L("stop: uninstalled from FruitBasket"); return C_STOP; }
    char c[JF_LOGIN_MAX + 4];
    struct sockaddr_in from;
    socklen_t fl = sizeof from;
    ssize_t n;
    while (r == C_NONE && (n = ctl_recv(c, sizeof c - 1, &from, &fl)) > 0) {
        if (n >= 5 && !memcmp(c, "login", 5)) {
            if (from.sin_addr.s_addr == htonl(INADDR_LOOPBACK)) {
                if (n > JF_LOGIN_MAX + 2) jf_error("Jellyfin login command too long");
                else if (memchr(c, 0, (size_t)n)) jf_error("invalid Jellyfin login fields");
                else {
                    while (n && (c[n - 1] == '\n' || c[n - 1] == '\r')) n--;
                    if (n > JF_LOGIN_MAX) jf_error("Jellyfin login command too long");
                    else { c[n] = 0; r = do_cmd(c); }
                }
            }
            jf_wipe(c, sizeof c);
            fl = sizeof from;
            continue;
        }
        if (n > 127) n = 127;
        c[n] = 0;
        while (n && (c[n - 1] == '\n' || c[n - 1] == '\r')) c[--n] = 0;
        if (strncmp(c, "np", 2) && strncmp(c, "status", 6) && strncmp(c, "spk", 3) && strncmp(c, "gs", 2) && strcmp(c, "jf") && strcmp(c, "src") && strcmp(c, "stations") &&
            strncmp(c, "lib", 3) && strncmp(c, "upnext", 6) && strncmp(c, "album", 5) && strncmp(c, "artists", 7) &&
            strncmp(c, "inet list", 9) && strncmp(c, "inet state", 10)) L("ctl: %s", c);
        char a[1400];
        int m = -1, then_reload = 0;
        if (!strcmp(c, "jf")) m = snprintf(a, sizeof a, "%s", jf_status());
        else if (!strncmp(c, "srcctl ", 7)) {   // a source's own command: "srcctl plex pin" (see sources/source.h)
            const char *id = c + 7, *sp = strchr(id, ' ');
            const source *x = sp ? src_by_id(id, (size_t)(sp - id)) : NULL;
            if (!x || !x->ctl) m = snprintf(a, sizeof a, "err source");
            else { a[0] = 0; then_reload = x->ctl(sp + 1, a, (int)sizeof a); m = (int)strlen(a); L("%s: %s", x->id, a); }
        }
        else if (!strcmp(c, "src")) m = src_list(a, sizeof a);
        else if (!strncmp(c, "srcon ", 6) || !strncmp(c, "srcoff ", 7)) {   // enable / disable a source: "ok" (then "reload")
            int on = c[4] == 'n'; const char *id = c + (on ? 6 : 7); const source *x = src_by_id(id, strlen(id));
            if (x) src_set(x, on);
            m = snprintf(a, sizeof a, x ? "ok" : "err source");
        }
        else if (!strncmp(c, "status", 6))
            m = snprintf(a, sizeof a, "%s %d/%d vol %d mode %s %s", state_str(),
                         g_nt ? g_cur + 1 : 0, g_nt, g_volume, g_mode_car ? "car" : "always", g_title);
        else if (!strncmp(c, "gs", 2)) {   // pocket radio: "<elapsed ms> <length ms> <station>\t<title>\t<artist>", or "-"
            char sn[64], ti[128], ar[128]; int el, len;
            uint64_t pend = g_game_ok && st_pending(now_s()) ? game_wheel_station(g_st_target) : 0;
            if (g_rstop && !(g_game_ok && pt_radio_on())) m = snprintf(a, sizeof a, "S %s", g_rstop_name);   // stopped (first: a
            else if (pend && pend != game_tuned()) {   // a station being switched to: its name now, the song once it plays   // switch
                                                                                                                       // still pending)
                if (pend == g_station || game_station_name(pend, sn, sizeof sn)) m = snprintf(a, sizeof a, "-");
                else m = snprintf(a, sizeof a, "-1 -1 %s\t\t", sn);
            }
            else if (g_game_ok && !game_station_now(sn, sizeof sn, ti, sizeof ti, ar, sizeof ar, &el, &len))
                m = snprintf(a, sizeof a, "%d %d %s\t%s\t%s", el, len, sn, ti, ar);
            else m = snprintf(a, sizeof a, "-");
        }
        else if (!strncmp(c, "np", 2) || !strncmp(c, "upnext", 6) || !strncmp(c, "lib", 3) || !strncmp(c, "albums", 6) ||
                 !strncmp(c, "artists", 7) || !strncmp(c, "album ", 6)) m = list_reply(c, a, sizeof a);
        else if (!strcmp(c, "stations")) {   // station picker: "<tuned index> <count>\n<name>\t<name>..." or "-"
            static char nm[1400]; int cur, k = g_game_ok ? game_stations(nm, sizeof nm, &cur) : -1;
            if (k > 0 && g_rstop && !pt_radio_on()) {   // a game station stopped: still the station shown (not ours)
                for (int i = 0; i < k; i++) if (game_wheel_station(i) == g_rstop) { cur = i; break; }
            }
            else if (k > 0 && st_pending(now_s()) && g_st_target < k) cur = g_st_target;   // (a station being switched to: its name)
            else if (k > 0 && cur < 0 && g_foot && !g_paused && !pt_in_vehicle()) {   // the game's radio off, ours playing on foot (the controller /
                int i = 0;                                        // TV through the service): ours is the station, not "Off"
                for (char *q = nm; q; q = strchr(q, '\t'), q = q ? q + 1 : NULL, i++)
                    if (!strncmp(q, APP_NAME, strlen(APP_NAME)) && (q[strlen(APP_NAME)] == '\t' || !q[strlen(APP_NAME)])) { cur = i; break; }
            }
            m = k < 0 ? snprintf(a, sizeof a, "-") : snprintf(a, sizeof a, "%d %d\n%s", cur, k, nm);
        }
        else if (!strncmp(c, "nat ", 4)) {   // diagnostic: "nat <handler hex> [args: hex, or float with f suffix]" -> "ok r0 r1 r2" / "err n"
            uint64_t fn, args[16], ret[3]; int n = 0; char *p = c + 4, *e;
            fn = strtoull(p, &e, 16); p = e;
            while (n < 16) {
                while (*p == ' ') p++;
                if (!*p) break;
                char *q = p; while (*q && *q != ' ') q++;
                if (q > p && q[-1] == 'f') { float f = strtof(p, NULL); uint32_t u; memcpy(&u, &f, 4); args[n++] = u; }
                else args[n++] = strtoull(p, NULL, 16);
                p = q;
            }
            int k = g_game_ok ? game_native(fn, n, args, ret) : -9;
            if (k) m = snprintf(a, sizeof a, "err %d", k);
            else m = snprintf(a, sizeof a, "ok %llx %llx %llx", (unsigned long long)ret[0], (unsigned long long)ret[1], (unsigned long long)ret[2]);
            L("nat %llx (%d args): %.*s", (unsigned long long)fn, n, m, a);
        }
        else if (!strncmp(c, "footradio", 9)) {   // the game's on-foot radio: "footradio on|off" -> "ok" / "err"
            int k = g_game_ok ? game_foot_radio(strstr(c + 9, "off") == NULL) : -9;
            m = snprintf(a, sizeof a, k ? "err" : "ok");
        }
        else if (!strncmp(c, "station ", 8)) {   // "station <+1|-1>": the next / previous station on the wheel (ours included),
            static char nm[1400]; int cur = -1, d = atoi(c + 8) < 0 ? -1 : 1, rnd = c[8] == 'r';   // "station r": a random game station
            int n = g_game_ok ? game_stations(nm, sizeof nm, &cur) : -1, k = -9;      // (not ours, not the one playing)
            if (n > 0 && rnd) {
                int ours = -1, i = 0; for (char *q = nm; q; q = strchr(q, '\t'), q = q ? q + 1 : NULL, i++) if (!strncmp(q, APP_NAME, strlen(APP_NAME)) && (q[strlen(APP_NAME)] == '\t' || !q[strlen(APP_NAME)])) ours = i;
                int left = n - (cur >= 0) - (ours >= 0 && ours != cur);
                if (left > 0) { int r = (int)(((unsigned)rand()) % (unsigned)left); for (k = 0; k < n; k++) { if (k == cur || k == ours) continue; if (!r--) break; } }
                if (k >= 0 && k < n) k = game_tune(k, 1) ? -1 : k; else k = -1;
            }
            else if (n > 0) {   // quick presses add up: each moves the target (shown at once by "stations"), the tune
                                // waits for 0.4 s without a press (a tune per press retuned the game faster than it settles)
                if (st_pending(now_s())) cur = g_st_target;
                else if (cur < 0 && g_foot && !g_paused && !pt_in_vehicle()) {   // ours playing on foot (the game's radio off): step from ours
                    int i = 0;
                    for (char *q = nm; q; q = strchr(q, '\t'), q = q ? q + 1 : NULL, i++)
                        if (!strncmp(q, APP_NAME, strlen(APP_NAME)) && (q[strlen(APP_NAME)] == '\t' || !q[strlen(APP_NAME)])) { cur = i; break; }
                }
                k = cur < 0 ? (d > 0 ? 0 : n - 1) : (cur + d + n) % n;
                g_st_target = k; g_st_due = now_s() + 0.4; g_st_t = now_s();
            }
            if (k >= 0) L("station %s: wheel %d -> %d", rnd ? "shuffle" : d > 0 ? "+1" : "-1", cur, k);
            m = k >= 0 ? snprintf(a, sizeof a, "ok %d", k) : snprintf(a, sizeof a, "err");
        }
        else if (!strncmp(c, "tune ", 5)) {   // station picker: "ok", or "err <why>" (car: no vehicle radio / foot: no on-foot radio)
            int k = g_game_ok ? game_tune(atoi(c + 5), 1) : -9;
            m = snprintf(a, sizeof a, k ? "err %s" : "ok", k == -2 ? "vehicle" : k == -9 ? "game" : "failed");
        }
        else if (!strncmp(c, "diag", 4)) m = diag(a, sizeof a);
        else if (!strncmp(c, "haptics", 7) || !strncmp(c, "rumble", 6)) {   // HD Haptics ("rumble": the 0.3.1 phone app's name):
            // "haptics" (stats), "haptics on|off", "haptics <strength 1..100>" (turns it on), "haptics lead <car ms> <foot ms>",
            // "haptics sync <ms>" (> 0: the controller later), "haptics port" (the game's haptics port now),
            // "haptics vehicle on|off" (only from vehicles' radios), "haptics rec <s>" (record what the controller gets; 0: stop)
            const char *x = c + (c[0] == 'h' ? 7 : 6); while (*x == ' ') x++;
            char v[24];
            if (!strncmp(x, "lead", 4)) { sscanf(x + 4, "%d %d", &g_hap_lead[0], &g_hap_lead[1]); haptics_lead(g_hap_lead[0], g_hap_lead[1]);
                                          snprintf(v, sizeof v, "%d,%d", g_hap_lead[0], g_hap_lead[1]); save_setting("haptics_lead_ms", v); }
            else if (!strncmp(x, "sync", 4)) { g_hap_sync = atoi(x + 4); haptics_sync(g_hap_sync); snprintf(v, sizeof v, "%d", g_hap_sync); save_setting("haptics_sync_ms", v); }
            else if (!strncmp(x, "port", 4)) { if (g_game_ok) haptics_port_text(a, sizeof a); else snprintf(a, sizeof a, "no game"); }
            else if (!strncmp(x, "rec", 3)) haptics_rec(atoi(x + 3), "/data/fruitymusic", a, sizeof a);   // "haptics rec <s>": a recording for videos
            else if (!strncmp(x, "vehicle", 7)) {
                const char *y = x + 7; while (*y == ' ') y++;
                if (!strncmp(y, "on", 2) || !strncmp(y, "off", 3)) {
                    g_hap_veh = !strncmp(y, "on", 2); save_setting("haptics_vehicle", g_hap_veh ? "1" : "0");
                    haptics_vehicle(g_hap_veh); L("haptics: vehicle only %s", g_hap_veh ? "on" : "off");
                }
            }
            else if (*x) {
                if (!strncmp(x, "on", 2)) g_haptics = 1; else if (!strncmp(x, "off", 3)) g_haptics = 0;
                else { g_hap_str = atoi(x); g_hap_str = g_hap_str < 1 ? 1 : g_hap_str > 100 ? 100 : g_hap_str; g_haptics = 1;
                       snprintf(v, sizeof v, "%d", g_hap_str); save_setting("haptics_strength", v); }
                save_setting("haptics", g_haptics ? "1" : "0");
                haptics_set(g_haptics, g_hap_str);
                L("haptics: %s, strength %d%%", g_haptics ? "HD Haptics on" : "off", g_hap_str);
            }
            if (strncmp(x, "port", 4) && strncmp(x, "rec", 3)) haptics_stats(a, sizeof a);
            m = (int)strlen(a);
        }
        else if (!strncmp(c, "inet ", 5)) m = inet_cmd(c + 5, a, sizeof a, &r);   // internet radio (PROTOCOL.md)
        else if (!strncmp(c, "spk", 3))   // the speaker settings (phone app's Settings page)
            m = snprintf(a, sizeof a, "foot %d out %s padcar %d vol %d sync %d svc %d carlead %d pocket %d mode %d radio %d veh %d media %d split %d mf %d mc %d overall %d pad %d psvc %d muffle %d car %d live %d bass %d hveh %d", g_foot,
                         out_name(g_foot_out), g_pad_car, g_foot_vol, g_sync_ms, spk_connected(), g_car_lead, g_pocket, spk_mode(),
                         g_game_ok ? pt_radio_on() : -1, g_game_ok ? pt_in_vehicle() : 0, g_media, g_split, g_lvl_foot, g_lvl_car, g_overall, g_pad_pct / 10, spk_version() >= 7, g_headphone_muffle, g_car, g_live, g_haptics ? g_hap_str : 0, g_hap_veh);
        if (m >= 0) {
            if (m > (int)sizeof a - 1) m = (int)sizeof a - 1;
            sendto(g_ctl, a, (size_t)m, 0, (struct sockaddr *)&from, fl);
            fl = sizeof from;
            if (then_reload) r = do_cmd("reload");
            continue;
        }
        r = do_cmd(c);
        fl = sizeof from;
    }
    if (r != C_NONE || now_s() - g_cmd_t < 0.5) return r;
    g_cmd_t = now_s();
    FILE *f = fopen(CMD_FILE, "r");
    if (!f) return C_NONE;
    if (!fgets(c, 128, f)) c[0] = 0;
    fclose(f);
    unlink(CMD_FILE);
    c[strcspn(c, "\r\n")] = 0;
    if (!strncmp(c, "login", 5)) { jf_wipe(c, sizeof c); return C_NONE; }
    L("cmd.txt: %s", c);
    return do_cmd(c);
}

// ---------------- the game ----------------
static double g_pad_t, g_feed_t, g_alive_t;
// Our station's picture: the album art (cover.c), or as the pocket radio the game station the car plays (g_art_st: the
// phone's art is our picture), never while the radio wheel is open (there our slot shows ours, the station its own).
// Only changes are written (64 KB each), none while the game is paused. The phone (cover_publish: Now Playing and the
// home screen card) follows g_art_st whether the wheel is open or not: the station's art while one plays, else the
// album art.
static uint64_t g_art_st;
static void art_tick(void) {
    static uint8_t cov[FB_STATION_ICON_BYTES], stn[FB_STATION_ICON_BYTES];
    static int have_cov, stn_saved, last_r; static uint64_t shown = 1, stn_of; static double retry_t, fail_t;   // shown: 0 ours, else that station (1: nothing in); stn_of: the station in stn
    if (!g_fbst || !g_cover) return;
    int nc = cover_take(cov), sn = 0; if (nc) { have_cov = 1; if (!shown) shown = 1; }
    double t = now_s();
    uint64_t st = g_art_st;
    if (st && !pt_game_paused() && (st != stn_of || (stn_saved && t - retry_t >= 1))) {   // (the saved copy or the plain picture: the live one tried each second)
        retry_t = t;
        int r = game_station_art(st, stn);
        if (st != stn_of || r == 0) {
            if (r < 0 && st != stn_of) L("pocket radio: station %llx's art isn't loaded or saved: the plain radio picture", (unsigned long long)st);
            if (r < 0) memcpy(stn, cover_plain(), sizeof stn);
            stn_of = st; stn_saved = r != 0; sn = 1;
        }
    }
    {   // the phone: only on a change (cover_publish also skips the same picture)
        static uint64_t ph = 1;
        uint64_t k = st && st == stn_of ? st : 0;
        if (k != ph || (k ? sn : nc)) { ph = k; cover_publish(k ? stn : have_cov ? cov : NULL); }
    }
    if (strchr(g_skip, 'i') || pt_game_paused() || (last_r && t - fail_t < 5)) return;   // (refused: asked again every 5 s)
    uint64_t want = st && st == stn_of && !game_wheel_open() ? st : 0;
    const uint8_t *pic = NULL;
    if (!want) { if (shown) pic = have_cov ? cov : cover_plain(); }
    else if (want != shown || sn) pic = stn;
    if (!pic) return;
    int r = fb_station_icon(g_fbst, pic);
    if (r != last_r) L("picture: %s", r ? fb_station_err(r) : "in");
    last_r = r; shown = r ? 1 : want; if (r) fail_t = t;
}

static void station_due(double t) {   // the station pill's target, once the presses stopped
    if (!g_st_due || t < g_st_due) return;
    g_st_due = 0;
    int r = g_game_ok ? game_tune(g_st_target, 1) : -9;
    L("station: tune wheel %d (%s)", g_st_target, r ? "failed" : "ok");
    if (r) g_st_t = 0;
}
static int poll_game(void) {
    double t = now_s();
    if (g_game_ok && t - g_alive_t >= 5.0) {
        g_alive_t = t;
        if (!game_alive()) { L("game: the process is gone"); return C_GONE; }
    }
    station_due(t);
    {   // the wheel's icons in without the wheel (the station art on the phone): once per run, 10 s after attaching
        static double seen_t; static int done;
        if (!g_game_ok || !g_station) seen_t = 0;
        else if (!seen_t) seen_t = t;
        else if (!done && t - seen_t > 10) { done = 1; L("icons: load %d", game_icon_load()); }
    }
    if (g_game_ok && g_fbst && t - g_pad_t >= 0.05) {
        g_pad_t = t;
        game_tune_tick();
        art_tick();
        fb_station_event ev;
        while (fb_station_poll(g_fbst, &ev) > 0) {
            if (ev.type == FB_STATION_EV_NEXT) { L("wheel: R2, next"); return C_NEXT; }
            if (ev.type == FB_STATION_EV_PREV) { L("wheel: L2, previous"); return C_PREV; }
            if (ev.type == FB_STATION_EV_L3) toggle_shuffle();
            if (ev.type == FB_STATION_EV_TUNED || ev.type == FB_STATION_EV_UNTUNED) L("wheel: our station %s", ev.type == FB_STATION_EV_TUNED ? "tuned" : "tuned away");
            if (ev.type == FB_STATION_EV_GONE) {
                fb_station_close(g_fbst); g_fbst = NULL;
                if (!game_alive()) { L("game: the process is gone"); return C_GONE; }
                L("station: the game's radio was made again (our station went with it): stopping; start %s again", APP_NAME);
                return C_STOP;
            }
        }
    }
    if (t - g_feed_t >= 0.25) {
        g_feed_t = t;
        static double lv_t; if (t - lv_t >= 20) { lv_t = t; pt_levels(); }
        static double rv_t; if (t - rv_t >= 1) { rv_t = t; int o = g_radiovol; read_radiovol(); int fb = fb_audio_read(); if (read_media() || o != g_radiovol || fb) apply_spk(); }
        static int hook_in, hook_tries; static double hook_t;   // the TV mute hook (controller only in the car): put in when
        if ((g_pad_car == 2 || (g_foot && (g_foot_out & 3) == SPK_PAD)) && g_game_ok && g_station && !hook_in && hook_tries < 20 && t - hook_t >= 3) {   // wanted; retried (a
            hook_t = t; hook_tries++;                                                                       // read can fail at start)
            if (!game_mute_hook(1)) { pt_mute_list(game_mute_list_addr()); hook_in = 1; }
            else if (strchr(g_skip, 'm')) hook_tries = 20;
            else L("tv mute: no hook yet (try %d of 20), zeroing the rings meanwhile", hook_tries);
        }
        if (g_game_ok && g_fbst) {   // pocket radio: the art shows the game station the car plays
            uint64_t tn = game_tuned(), pend = st_pending(t) ? game_wheel_station(g_st_target) : 0;
            if (pend) g_art_st = pend != g_station ? pend : 0;   // a station being switched to: its art at once
            else if (g_rstop && !pt_radio_on()) g_art_st = g_rstop;   // stopped: its art stays
            else g_art_st = pt_radio_on() && tn && tn != g_station ? tn : 0;
            game_icon_cache_tick();
        }
        static long rd0 = -1; static double moved_t;
        long rp = pt_read_pos();
        if (rp != rd0 || pt_buffered() < HIGH / 2) { rd0 = rp; moved_t = t; }   // (a short queue: still filling, not stuck)
        int h = t - moved_t < 1.0;
        if (h != g_heard) { g_heard = h; L("%s", h ? "heard again" : "not heard: holding the track (another station, radio off or paused)"); if (h) g_live_sync = 1; }
        int a = pt_active();
        if (a != g_active) {
            g_active = a;
            L("radio feed %s", a ? "on (station playing)" : "off (station not streaming)");
            if (a && g_track_notify && g_title[0]) notify("\xe2\x99\xaa %s", g_title);
        }
    }
    if (g_game_ok) { game_catwatch_tick(); game_dancewatch_tick(); }
    int bass = HAPTICS_OFF;
    if (g_game_ok && !pt_game_paused() && g_media != 0) {
        if (pt_radio_on() && !pt_ours()) bass = HAPTICS_STATION;
        else if (g_heard && !g_paused) bass = HAPTICS_LIBRARY;
    }
    haptics_active(bass);
    haptics_tick(t, g_haptics && g_game_ok);
    if (t - g_follow_t >= 0.05) {   // getting in / out: checked 20 times a second (the switch is heard at once)
        g_follow_t = t;
        int v = pt_in_vehicle();
        if (g_game_ok) {
            // on foot: no headphone muffle for the station playing (ours through the speaker service, or a game
            // station on the game's own headphones), unless headphone_muffle=1 (then only our no-headphones radio)
            uint64_t st = 0;
            if (!v && !g_headphone_muffle) {
                int ours = !g_paused && spk_mode() == 1 && spk_connected();
                st = ours && g_station ? g_station : game_tuned();
            }
            game_foot_mix(!v, st);
        }
        if (g_game_ok && g_station) {   // in / out of a vehicle: one station. The station the radio you left played (the car's
            // radio, or the on-foot one) goes to the radio you get to, once the game has switched (it picks its own: the
            // car's last station, or the on-foot one's). Retried for 3 s; a station change of your own in that time wins
            static int veh = -1; static uint64_t last_st, carry; static double sw_t; static int tries;
            int on = pt_radio_on(); uint64_t tn = game_tuned();
            int got_out = veh == 1 && !v;
            if (veh >= 0 && v != veh) {
                carry = last_st; sw_t = t; tries = 0; L("follow: %s, carry %llx", v ? "in a vehicle" : "on foot", (unsigned long long)carry);
                if (g_place_off) g_place_t = t;          // Off here too (on foot and in a vehicle): this radio off as well
                if (!v && g_place_off) game_car_power(1);   // out: the vehicle's radio given back to the game
                if (carry && carry != g_station) spk_hold(1);   // in / out with a game station: ours waits for it (a car radio
                                                                // off when you get in is not "nothing playing")
            }
            veh = v;
            split_tick(v);
            {   // On foot Off, out of a car playing ours: it keeps playing from the parked car (parked.h)
                static parked pk; static int armed, pk_car; static double arm_t, pk_t; static float pk_d = -1;
                // (the car's own radio decides, not the player's tuned station: getting out, that one reads "tuned away"
                // a few hundred ms before we see you're out, while the car plays on)
                if (v && t - arm_t >= 0.2) {
                    arm_t = t; int was = armed;
                    armed = game_parked_arm(g_station) && !g_user_pause;
                    if (armed != was) L("parked car: %s", armed ? "this car's radio plays ours (it goes on if you get out)" : "this car's radio isn't on ours");
                }
                static int last_foot = -1; int foot_off = last_foot == 1 && !g_foot && !v; last_foot = g_foot;
                if (pk.state != PK_NONE || got_out || foot_off) {
                    if (!v && (got_out || foot_off || t - pk_t >= 0.2)) { pk_t = t; float d; pk_car = game_parked(g_station, &d); if (d >= 0) pk_d = d; }   // (5x a second)
                    pk_in in = { v, got_out, g_foot, g_car, armed, g_user_pause, v ? -3 : pk_car, pt_active(), on, foot_off };
                    int a = pk_step(&pk, &in, t);
                    if (a & PK_A_START) {
                        g_place_off = 1; g_place_t = t; carry = 0; g_place_resume = 0;
                        if (got_out) L("out of the car: it keeps playing %s (on foot is Off; the parked car %.1f m away)", APP_NAME, pk_d);
                        else L("on foot set to Off: the parked car %.1f m away keeps playing %s, only the on-foot radio goes off", pk_d, APP_NAME);
                    }
                    else if (foot_off && pk.state == PK_NONE) L("on foot set to Off: the car you left isn't playing %s (%d), so the music pauses", APP_NAME, pk_car);
                    if (a & PK_A_FOOT_OFF) { if (!game_foot_radio(0)) L("out of the car: the on-foot radio off (on foot is Off)"); }
                    if (a & PK_A_PAUSE) {
                        static const char *why[] = { "", "gone (despawned, or its radio left our station)", "its radio went off",
                                                     "retuned to another station", "out of earshot (no sound of ours for 3 s)" };
                        L("parked car %s%s: paused", pk.why == PK_WHY_FAR ? "" : "stopped playing ours: ", why[pk.why < 5 ? pk.why : 0]);
                        g_user_pause = 1; g_pause_hand = 1; apply_pause(); g_place_resume = 1;
                    } else if ((a & PK_A_END) && pk.why <= PK_WHY_RETUNED) {
                        L("parked car stopped playing ours (%s): stays paused", pk.why == PK_WHY_RETUNED ? "retuned" : pk.why == PK_WHY_OFF ? "radio off" : "gone");
                    }
                    if (a & PK_A_PLAY) {
                        L("parked car in earshot again (%.0f m): playing", pk_d);
                        if (g_user_pause) { g_user_pause = 0; g_pause_hand = 0; apply_pause(); }
                        g_place_resume = 0;
                    }
                    if ((a & PK_A_END) && pk.why == PK_WHY_IN) L("back in %s", game_parked_same() ? "the parked car: still on our station" : "a vehicle (not the parked one)");
                    if ((a & PK_A_END) && pk.why == PK_WHY_HAND) L("played by hand away from the parked car: plays on (on foot is Off)");
                    if (a & PK_A_FOOT_ON) {   // (the Off block below plays it again if we paused it)
                        int r = game_follow(g_station, 0);
                        L("on foot is On again: the on-foot radio plays %s (%d)", APP_NAME, r);
                    }
                    if (a & PK_A_END) { game_parked_drop(); pk_d = -1; }
                }
                // the radio feed keeps the parked car's stream ours whatever the player's radio does: from the car you
                // are getting out of (passthru sees you out before this does) to the end of parked mode
                pt_keep(v ? armed : pk.state != PK_NONE);
            }
            {   // Settings "Off" for where you are: the music pauses and that radio goes off (retried 3 s: getting in, the
                // game turns the vehicle's radio on itself); where it's on again, the music plays again if this paused it
                int off = v ? !g_car : !g_foot;
                if (off && !g_place_off) {
                    g_place_off = 1; g_place_t = t; carry = 0;
                    if (!g_user_pause) { g_user_pause = 1; g_pause_hand = 1; apply_pause(); g_place_resume = 1; }
                    L("%s is set to Off: paused, its radio off", v ? "in a vehicle" : "on foot");
                } else if (!off && g_place_off) {
                    g_place_off = 0; game_car_power(1);   // (the vehicle's radio given back, if we turned it off)
                    if (g_place_resume && g_user_pause) { g_user_pause = 0; g_pause_hand = 0; apply_pause(); L("%s: playing again", v ? "in a vehicle" : "on foot"); }
                    g_place_resume = 0;
                }
                if (g_place_off && !g_user_pause) game_car_power(1);   // Play while Off: the vehicle's radio given back
                static double po_t;
                if (g_place_off && g_user_pause && t - g_place_t < 3 && on && t - po_t > 0.3) {
                    po_t = t; carry = 0; if (!(v ? game_car_power(0) : game_foot_radio(0))) { if (!v) g_pause_off = 1; L("off here: the %s radio off", v ? "vehicle's" : "on-foot"); }
                }
            }
            if (g_rstop && on && tn) g_rstop = 0;   // a radio plays again (the wheel, a running car): not stopped
            {   // the game's radio comes on our station (picked on the wheel, a car tuned to it): ours plays
                static int was = -1; int now = on && tn == g_station;
                if (was == 0 && now && g_user_pause) { g_user_pause = 0; g_pause_hand = 0; apply_pause(); L("our station tuned: playing"); }
                if (was < 0 && now && g_user_pause) { g_user_pause = 0; g_pause_hand = 0; apply_pause(); L("our station on at the start: playing"); }
                if (was == 0 && now) g_live_sync = 1;   // (live radio: tuned in, join what's on now)
                was = now;
            }
            if (g_pause_hand && !v && t - sw_t < 2) {   // paused, just out of a vehicle: the on-foot radio off (nothing carried;
                carry = 0; spk_hold(g_rstop != 0);                  // for 2 s: the radio turned on later by hand stays on)
                static double po_t; if (on && t - po_t > 0.3) { po_t = t; if (!game_foot_radio(0)) { g_pause_off = 1; L("paused: the on-foot radio off (out of a vehicle)"); } }
            }
            if (!v && !carry) { static double ad_t; if (t - ad_t >= 0.2) { ad_t = t; game_foot_adopt(); } }   // headphones: the game's wheel
            if (carry) {
                // as soon as the game has switched radios (the one it left off, or on with its own pick), then retried
                int switched = !on || tn != carry;
                if (t - sw_t > 4 || st_pending(t) || (on && tn == carry && t - sw_t >= 0.3)) {
                    if (on && tn == carry) L("follow: %llx plays %s", (unsigned long long)carry, v ? "in the vehicle" : "on foot");
                    carry = 0; spk_hold(g_rstop != 0);
                } else if (switched && t - sw_t >= 0.15 + tries * 0.5 && tries < 6) {
                    tries++; int r = game_follow(carry, v);
                    L("follow: tune %llx %s (%d, try %d)", (unsigned long long)carry, v ? "in the vehicle" : "on foot", r, tries);
                }
            }
            if (!carry && on && tn && t - sw_t > 0.8) {   // (not while the game still switches)
                last_st = tn;
                if (g_foot && !g_pause_hand) { uint64_t pa = v ? game_car_station() : tn; if (pa) game_prearm(pa, v); }   // in a vehicle: from its own radio   // the other radio (on foot / the vehicle's) waits on this station
            }
            else if (!carry && !on && t - sw_t > 0.8) last_st = 0;    // (a radio off: nothing to carry)
            if (!carry) spk_hold(g_rstop != 0);   // a game station stopped: ours stays quiet (Stop is not "play mine")
        }
    }
    return C_NONE;
}

// commands and game while the queue is full or paused; returns a command, or C_NONE when there is room
// The checks (commands, the game) at most every 20 ms while the queue fills: each one waits on the kernel lock the
// ring writer keeps busy, and run before every packet they held the fill under the playing rate (gaps in the music).
// The 20 ms count from the end of a check: in a car a check can take 80 ms, and counted from its start the next one
// came after a single packet (11 ms of music a check: choppy). Running low (under half the queue), 60 ms of filling.
static struct { double t0, sum, mx; long n; } g_pollst;   // check time, logged every 30 s
static void station_tick(int reset);   // (the station's state and song on the phone, while nothing is heard too)
static int wait_room(void) {
    static double poll_t;
    for (;;) {
        double t0 = now_s();
        long qd = pt_buffered();
        if (qd >= HIGH || t0 - poll_t >= (qd < HIGH / 2 ? 0.06 : 0.02)) {
            int c = poll_cmd();
            if (!c) c = poll_game();
            if (!c) c = bg_poll(1);   // (the library loaded by itself: a picked song found again)
            double d = now_s() - t0;
            g_pollst.sum += d; g_pollst.n++; if (d > g_pollst.mx) g_pollst.mx = d;
            poll_t = now_s();   // (from its end: see above)
            if (!g_pollst.t0) g_pollst.t0 = t0;
            if (t0 - g_pollst.t0 >= 30) {
                L("music feed: checks took %.1f ms on average, %.1f ms at most (%ld), queued %.2f s",
                  g_pollst.sum * 1000 / g_pollst.n, g_pollst.mx * 1000, g_pollst.n, pt_buffered() / (double)RATE);
                g_pollst.t0 = t0; g_pollst.sum = g_pollst.mx = 0; g_pollst.n = 0;
            }
            if (c) return c;
        }
        static double sv_t; double t = now_s();
        if (t - sv_t >= 5) { sv_t = t; save_resume(0); }
        if (g_inet && g_lv) station_tick(0);
        if (g_paused) { usleep(20000); continue; }
        { int c; if (g_live_sync && (c = live_join())) return c; }
        g_lastq = pt_buffered();
        if (g_lastq < HIGH) return C_NONE;
        usleep(20000);
    }
}

static int g_open_failed;   // play() returned because the track would not open
// A command while a song plays. A pick (or next with a queue) is opened first: if nothing opens, C_NONE (the song
// plays on), else C_JUMP (g_pre). Others as they are.
static int pick_take(int cmd) {
    if (cmd == C_NEXT && g_nq) {
        pick_begin(0, -1); g_override = g_q[0]; g_ov_pick = 1; cmd = C_JUMP;
        memmove(g_q, g_q + 1, (size_t)(g_nq - 1) * sizeof g_q[0]); g_nq--;
        L("next: queued track %d", g_override);
    }
    if (cmd != C_JUMP || !g_ov_pick) return cmd;
    return pick_open(1);
}
// nothing plays while a picked song is looked for again (the library loading): commands and the game meanwhile
static int wait_find(void) {
    for (;;) {
        int c = poll_cmd();
        if (!c) c = poll_game();
        if (c) { if (c != C_JUMP) want_drop(); return c; }   // (a new pick drops it itself: pick_begin)
        if ((c = bg_poll(0)) || !g_want.on) return c;
        usleep(20000);
    }
}
// The stream is read on its own thread, up to 3 s ahead: the checks in wait_room (the game, through the kernel lock)
// can take tens of ms, and read in the same loop they kept the radio's queue from filling (gaps, crackle).
#define RD_CAP (RATE * 3)
static struct {
    const source *src; void *p; pthread_t th; int on; long last;   // last: what read returned at the end (0, <0)
    atomic_int stop, done; atomic_long w, r;                        // frames, from 0 at each open
    int16_t q[RD_CAP * 2];
} g_rdr;
static void *rdr_main(void *a) {
    static int16_t tmp[PKT * 2];
    while (!atomic_load(&g_rdr.stop)) {
        long w = atomic_load(&g_rdr.w);
        if (w - atomic_load(&g_rdr.r) > RD_CAP - PKT) { usleep(5000); continue; }
        long k = g_rdr.src->read(g_rdr.p, tmp, PKT);
        if (k <= 0) { g_rdr.last = k; atomic_store(&g_rdr.done, 1); break; }
        for (long j = 0; j < k; j++) { long s = (w + j) % RD_CAP; g_rdr.q[2 * s] = tmp[2 * j]; g_rdr.q[2 * s + 1] = tmp[2 * j + 1]; }
        atomic_store(&g_rdr.w, w + k);
    }
    return a;
}
static void rdr_start(const source *src, void *p) {
    g_rdr.src = src; g_rdr.p = p; g_rdr.last = 0;
    atomic_store(&g_rdr.stop, 0); atomic_store(&g_rdr.done, 0); atomic_store(&g_rdr.w, 0); atomic_store(&g_rdr.r, 0);
    pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 512 * 1024);
    g_rdr.on = !pthread_create(&g_rdr.th, &at, rdr_main, NULL);
    pthread_attr_destroy(&at);
    if (!g_rdr.on) L("stream reader: thread could not start, reading in the player loop");
}
static void rdr_stop(void) {   // (before the stream is closed)
    if (!g_rdr.on) return;
    atomic_store(&g_rdr.stop, 1);
    pthread_join(g_rdr.th, NULL);
    g_rdr.on = 0;
}
// up to n frames read ahead. 0 with *wait: nothing yet; else as src->read (0 the end, <0 an error) once all is taken
static long rdr_get(int16_t *out, long n, int *wait) {
    *wait = 0;
    if (!g_rdr.on && !atomic_load(&g_rdr.done)) return g_rdr.src->read(g_rdr.p, out, n);   // (no thread)
    int done = atomic_load(&g_rdr.done);   // (before w: once done, w is final)
    long r = atomic_load(&g_rdr.r), have = atomic_load(&g_rdr.w) - r;
    if (have <= 0) { *wait = !done; return done ? g_rdr.last : 0; }
    long k = n < have ? n : have;
    for (long j = 0; j < k; j++) { long s = (r + j) % RD_CAP; out[2 * j] = g_rdr.q[2 * s]; out[2 * j + 1] = g_rdr.q[2 * s + 1]; }
    atomic_store(&g_rdr.r, r + k);
    return k;
}

static int play(int i) {
    if (g_inet_go > 0) return C_INET;   // (a station was picked while a pick was looked for)
    const source *src = g_t[i].src;
    static char key[512];             // (a reload during the track frees g_t's strings)
    int secs = g_t[i].secs;
    char why[160], inf[96];
    snprintf(key, sizeof key, "%s", g_t[i].key);
    snprintf(g_title, sizeof g_title, "%s", g_t[i].label);
    snprintf(g_artist, sizeof g_artist, "%s", g_t[i].artist);
    snprintf(g_song, sizeof g_song, "%s", g_t[i].title);
    if (g_cover) cover_track(src, key, g_t[i].album_key, g_t[i].label);
    update_label();
    int at0 = g_start_at; g_start_at = 0;
    if (secs > 0 && at0 >= secs) at0 = secs > 2 ? secs - 2 : 0;
    g_cur_open = 0; g_open_failed = 0;
    void *p;
    if (g_pre && g_pre_t == i) { p = g_pre; g_pre = NULL; g_pre_t = -1; at0 = 0; }   // a pick, opened already (pick_open)
    else { pre_close(); p = src->open(key, at0, why, sizeof why); }
    g_outf = (long long)at0 * RATE; g_lastq = 0;
    if (!p) {   // (not a pick: the order or the live radio skip it)
        g_errors++; g_open_failed = 1;
        L("track %d (%s %s): cannot open: %s", i, src->id, key, why);
        if (strstr(why, "HTTP 404")) bg_reload();   // (the library is out of date: in again for next time)
        for (int k = 0; k < 10; k++) { int c = poll_cmd(); if (!c) c = poll_game(); if (c) return c; usleep(50000); }
        return C_NEXT;
    }
    src->info(p, inf, sizeof inf);
    g_played++; g_cur_open = 1;
    if (at0) L("playing track %d %s %s (%s, %d s) from %d s", i, src->id, key, inf, secs, at0);
    else L("playing track %d %s %s (%s, %d s)", i, src->id, key, inf, secs);
    if (!g_paused) write_nowplaying(g_title);
    if (g_track_notify && pt_active()) notify("\xe2\x99\xaa %s", g_title);
    save_resume(0);
    static int16_t buf[PKT * 2];
    rdr_start(src, p);
    int cmd = C_NONE, again = 0;
    long long ok_from = g_outf, held_at = -1;   // since the last reopen; where a long hold (paused, not heard) ended
    for (;;) {
        double w0 = now_s();
        if ((cmd = wait_room()) && (cmd = pick_take(cmd))) break;
        if (now_s() - w0 > 10) held_at = g_outf;   // (the stream sat unread: a server may have dropped it meanwhile)
        int wait;
        long k = rdr_get(buf, PKT, &wait);
        if (wait) { usleep(2000); continue; }   // (the reader is behind: the network)
        // cut short (an error, or a server dropped a stream held while nobody listened): on from there. The length
        // known: anything short of it; unknown: an end right after a hold (if it really was the end, the reopened
        // stream ends at once and the next track plays)
        int cut = k < 0 || (k == 0 && (secs > 0 ? g_outf < (long long)(secs - 3) * RATE : held_at >= 0 && g_outf - held_at < 10LL * RATE));
        if (cut && again < 3) {
            int at = (int)(g_outf / RATE);
            L("track %d: stream %s at %d of %d s: opening it again from there", i, k < 0 ? "error" : "ended", at, secs);
            rdr_stop(); src->close(p);
            p = src->open(key, at, why, sizeof why);
            again++; held_at = -1; ok_from = g_outf;
            if (p) { rdr_start(src, p); continue; }
            L("track %d: cannot open again: %s", i, why);
            g_errors++; g_cur_open = 0; g_open_failed = 1;
            return C_NEXT;
        }
        if (k < 0) { g_errors++; L("track %d: stream error", i); break; }
        if (k == 0) break;
        pt_push(buf, (int)k);
        g_outf += k;
        if (again && g_outf - ok_from > 30LL * RATE) again = 0;   // (playing on fine: a later drop gets its tries again)
    }
    rdr_stop(); src->close(p);
    return cmd;
}

// Internet radio: g_ist_next plays until a command ends it. Its stream (inet/live.c) has its own thread and never makes
// this loop wait: silence while it connects or drops. Next / previous: the next / previous favourite. Returns C_STOP,
// C_GONE, C_JUMP (a song picked) or C_NONE (back to the music)
#ifndef INET_HOLD
#define INET_HOLD 30                // s nobody heard it: the stream is opened again, to join it live (not half a minute late)
#endif
static void station_text(void) {     // g_title / g_song / g_artist and the wheel's label from the station and its song
    char t[200]; live_title(g_lv, t, sizeof t);
    snprintf(g_ist_song, sizeof g_ist_song, "%s", t);
    const char *say = !strcmp(g_ist_state, "connecting") ? (g_ist_why[0] ? "Slow to answer" : "Connecting") : !strcmp(g_ist_state, "again") ? "Reconnecting" :
                      !strcmp(g_ist_state, "failed") ? "Station not answering" : "";
    if (t[0]) { snprintf(g_title, sizeof g_title, "%.90s - %.200s", g_ist.name, t); snprintf(g_song, sizeof g_song, "%s", t); }
    else if (say[0]) { snprintf(g_title, sizeof g_title, "%s \xc2\xb7 Internet radio - %.90s", say, g_ist.name); snprintf(g_song, sizeof g_song, "%s", g_ist.name); }
    else { snprintf(g_title, sizeof g_title, "Internet radio - %.90s", g_ist.name); snprintf(g_song, sizeof g_song, "%s", g_ist.name); }
    snprintf(g_artist, sizeof g_artist, "%.90s", t[0] ? g_ist.name : say[0] ? say : "Internet radio");
    update_label();
    if (!g_paused) write_nowplaying(g_title);
}
static void station_open(void) {
    static const char *const N[] = { "connecting", "playing", "again", "failed" };
    live_close(g_lv); g_lv = live_open(g_ist.url, L);
    snprintf(g_ist_state, sizeof g_ist_state, "%s", g_lv ? N[0] : N[3]); g_ist_why[0] = 0;
    if (!g_lv) snprintf(g_ist_why, sizeof g_ist_why, "out of memory");
}
static void station_tick(int reset) {   // every 0.25 s: the station's state and song, to the log, the wheel and the phone
    static const char *const N[] = { "connecting", "playing", "again", "failed" };
    static int seq = -1; static double tick;
    if (reset) { seq = -1; tick = 0; return; }
    double t = now_s();
    if (!g_lv || t - tick < 0.25) return;
    tick = t; char why[120]; int s = live_state(g_lv, why, sizeof why), q = live_title(g_lv, NULL, 0);
    static double st_t; static long st_got = -1;                    // every 30 s: how the station keeps up
    if (t - st_t >= 30 || st_got < 0) {
        live_stats ls; live_stat(g_lv, &ls);
        if (st_got >= 0 && ls.got >= st_got) L("inet: %.1f s buffered, ran dry %ld times, %ld connections lost, %.0f kbit/s in", ls.ahead, ls.dry, ls.drops, (ls.got - st_got) * 8 / 1000.0 / (t - st_t));
        st_t = t; st_got = ls.got;
    }
    if (strcmp(g_ist_state, N[s]) || strcmp(g_ist_why, why) || q != seq) {
        if (strcmp(g_ist_state, N[s])) L("inet: %s%s%s", N[s], why[0] ? ": " : "", why);
        snprintf(g_ist_state, sizeof g_ist_state, "%s", N[s]); snprintf(g_ist_why, sizeof g_ist_why, "%s", why);
        seq = q; station_text();
    }
}
static int play_station(void) {
    static int16_t buf[PKT * 2];
    int cmd = C_NONE;
    g_cur_open = 0;   // (nothing of the music's to resume from meanwhile)
    while (g_inet_go > 0) {
        g_ist = g_ist_next; g_inet_go = 0; g_inet = 1;
        inet_playing(&g_ist);
        char sub[48]; L("inet: %s (%s) %s", g_ist.name, inet_sub(&g_ist, sub, sizeof sub), g_ist.url);
        station_open();
        if (g_cover) cover_track(&src_inet, g_ist.favicon[0] ? g_ist.favicon : "-", "", g_ist.name);
        g_outf = 0; g_lastq = 0;
        station_tick(1);
        station_text();
        if (g_track_notify && pt_active()) notify("\xe2\x99\xaa %s", g_ist.name);
        for (;;) {
            double w0 = now_s();
            if ((cmd = wait_room())) {
                if ((cmd == C_NEXT || cmd == C_PREV) && inet_fav_step(g_ist.uuid, cmd == C_NEXT ? 1 : -1, &g_ist_next)) { cmd = C_NONE; continue; }   // no favourites: it plays on
                if (cmd == C_NEXT || cmd == C_PREV) { g_inet_go = 1; cmd = C_INET; }
                break;
            }
            if (now_s() - w0 > INET_HOLD && g_lv) { L("inet: not heard for %.0f s: joining it live again", now_s() - w0); station_open(); station_tick(1); }
            if (g_lv) live_read(g_lv, buf, PKT); else memset(buf, 0, sizeof buf);
            pt_push(buf, PKT);
            g_outf += PKT;
            station_tick(0);
        }
        live_close(g_lv); g_lv = NULL;
        if (cmd == C_INET && g_inet_go > 0) { pt_flush(); spk_flush(); haptics_flush(); continue; }
    }
    if (cmd == C_INET) cmd = C_NONE;   // (back to the music)
    g_inet = 0; g_inet_go = 0; inet_playing(NULL);
    snprintf(g_ist_state, sizeof g_ist_state, "off"); g_ist_song[0] = g_ist_why[0] = 0;
    g_title[0] = g_song[0] = g_artist[0] = 0;
    L("inet: the station ends (%d)", cmd);
    return cmd;
}

// nothing to play (no config, server down): commands only, "reload" tries again
static int idle(void) {
    for (;;) {
        int c = poll_cmd();
        if (!c) c = poll_game();
        if (c == C_STOP || c == C_GONE) return c;
        if (g_nt || g_inet_go > 0) return C_NONE;
        usleep(50000);
    }
}

// The player: track after track until stop. A pick with nothing playing (the last song ended, or won't open) is opened
// first too (pick_open): one that won't open is never swapped for another song without a note.
static int player_loop(void) {
    int c = C_NONE;
    for (;;) {
        if (g_inet_go > 0) {   // internet radio, until it ends
            c = play_station();
            if (c == C_STOP || c == C_GONE) break;
            pt_flush(); spk_flush(); haptics_flush();
            continue;   // (C_JUMP: the pick below; C_NONE: the music's order where it was)
        }
        g_inet_go = 0;   // ("inet stop" with no station on)
        if (!g_nt && (c = idle())) break;
        if (g_override >= 0 && g_ov_pick && g_pre_t != g_override) {
            c = pick_open(0);
            if (c == C_WAIT) c = wait_find();
            if (c == C_STOP || c == C_GONE) break;
            if (c == C_JUMP) continue;   // (open; or a new pick: opened first)
            g_override = -1; g_ov_pick = 0;   // nothing opened (or next / previous meanwhile): the live radio / the order
        }
        if (g_live && g_override < 0) { struct lpos p; long long x = l_clock(); l_at(x, &p); g_override = p.t; g_start_at = (int)((x - p.start) / 1000); live_anchor(&p); }
        int i = g_override >= 0 ? g_override : g_ord[g_pos];
        g_cur_pick = g_override >= 0 && g_ov_pick;
        g_override = -1; g_ov_pick = 0;
        g_cur = i;
        c = play(i);
        if (c == C_STOP || c == C_GONE) break;
        if (c == C_INET) { pt_flush(); spk_flush(); haptics_flush(); continue; }
        if (c == C_NEXT || c == C_PREV || c == C_JUMP) { pt_flush(); spk_flush(); haptics_flush(); }
        if (c == C_JUMP) continue;
        static int fails; fails = g_open_failed ? fails + 1 : 0;   // (live: one broken track is skipped like R2; while a
                                                                   // server is down the clock isn't run on track by track)
        int qdone = 0;
        if (c != C_PREV && g_nq) {   // the queue's next: a pick (the song before ended, or won't open)
            pick_begin(0, -1); g_ov_pick = 1;
            g_override = g_q[0]; memmove(g_q, g_q + 1, (size_t)(g_nq - 1) * sizeof g_q[0]); g_nq--;
            c = pick_open(0);
            if (c == C_WAIT) c = wait_find();
            if (c == C_STOP || c == C_GONE) break;
            if (c == C_JUMP) continue;
            g_override = -1; g_ov_pick = 0; qdone = 1;   // nothing in the queue opened: on as without one
        }
        if (g_live && (c == C_PREV || !g_nq || qdone)) {
            if (g_open_failed) L("live: track %d won't open, skipping it", i);
            live_next(g_cur, c == C_PREV ? -1 : 1, fails > 1);
            continue;
        }
        if (c == C_PREV) { if (i == g_ord[g_pos]) g_pos = (g_pos + g_nt - 1) % g_nt; }
        else g_pos = (g_pos + 1) % g_nt;
    }
    return c;
}

void kwrap_enable(void);

int main(void) {
    kwrap_enable();
    {   // settings from 0.1 (/data/fruityfish) or before (/data/gta6-fm)
        static const char *const old[] = OLD_DATA_DIRS; struct stat st;
        for (int k = 0; k < 2 && stat(DATA_DIR, &st); k++) if (!stat(old[k], &st)) rename(old[k], DATA_DIR);
    }
    mkdir(DATA_DIR, 0777);
    g_start = now_s();

    // single instance: whoever holds 127.0.0.1:9118 is the radio
    int lock = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in la;
    memset(&la, 0, sizeof la);
    la.sin_family = AF_INET;
    la.sin_port = htons(LOCK_PORT);
    la.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (lock < 0 || bind(lock, (struct sockaddr *)&la, sizeof la)) { notify("%s: the radio is already running", APP_NAME); return 1; }

    g_logf = fopen(LOG_FILE, "w");
    L("%s %s", APP_NAME, APP_VERSION);

    web_open();
    g_ctl = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in ca;
    memset(&ca, 0, sizeof ca);
    ca.sin_family = AF_INET;
    ca.sin_port = htons(CTL_PORT);
    ca.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(g_ctl, (struct sockaddr *)&ca, sizeof ca)) {
        ca.sin_port = htons(CTL_PORT_ALT);
        if (bind(g_ctl, (struct sockaddr *)&ca, sizeof ca)) { L("control ports %d / %d busy: cmd.txt only", CTL_PORT, CTL_PORT_ALT); close(g_ctl); g_ctl = -1; }
        else L("control port %d busy: using %d", CTL_PORT, CTL_PORT_ALT);
    }

    load_settings(); fb_audio_read(); apply_gain();
    // Starts paused: nothing plays on its own (on foot the speaker service would start our music at once). It plays
    // when the game's radio is tuned to our station (the wheel, a car left on it) or on Play.
    g_user_pause = 1; apply_pause();
    srand((unsigned)time(NULL));
    g_t = calloc(MAXT, sizeof *g_t);
    if (!g_t) { L("out of memory"); return 1; }
    int n = load_library(g_t, NULL, NULL, g_src_n);
    if (n >= 0) { g_nt = n; g_lib_ok = 1; build_index(); }   // (the count goes in the radio wheel notification: this runs at the game's launch)
    else notify("%s: no music found. Open the phone app for setup.", APP_NAME);
    set_order(g_shuffle, -1);

    if (g_foot || g_pad_car) spk_prepare(L);   // (the only time the speaker service may be loaded: see spk.c)

    // the game: wait for it, still taking commands (a "stop" lets a new copy take over)
    L("waiting for the game");
    while (game_attach(L)) {
        for (int w = 0; w < 50; w++) { if (poll_cmd() == C_STOP) { L("stopped"); return 0; } usleep(100000); }
    }
    g_game_ok = 1;
    while (!game_radio_ready()) {
        for (int w = 0; w < 20; w++) { if (poll_cmd() == C_STOP) { L("stopped"); return 0; } usleep(100000); }
        if (!game_alive()) { L("game: gone before the radio was ready"); return 0; }
    }
    // nothing written to the game while it loads (2026-12-09: a console crash 4 s after attaching on the loading
    // screen): wait until it has run attach_after seconds (radio.txt; it loads into the world well before). A game
    // already running that long (FruityMusic started mid-game) is attached at once.
    double age = game_age();
    if (age >= 0 && age < g_attach_after) {
        L("game: started %.0f s ago, attaching at %d s (attach_after)", age, g_attach_after);
        if (g_skip[0]) L("game: leaving out %s (skip=: b song line, l label, i icon, m TV mute)", g_skip);
        while ((age = game_age()) >= 0 && age < g_attach_after) {
            for (int w = 0; w < 10; w++) { if (poll_cmd() == C_STOP) { L("stopped"); return 0; } usleep(100000); }
            if (!game_alive()) { L("game: gone before attaching"); return 0; }
        }
    }
    remove(DATA_DIR "/vault_icon.bin"); remove(DATA_DIR "/label.txt");   // (our own picture and label before the station library)
    if (g_station_mode) {   // our station: the SDK's station library makes it (or finds it again: kept for the game's run)
        fb_station_desc d = { .slug = "fruitymusic", .id = "main", .name = APP_NAME, .log = L,
                              .flags = FB_STATION_PAD | (strchr(g_skip, 'b') ? 0 : FB_STATION_BLANK_SONG) };
        int r = FB_STATION_NOGAME;
        double prompt_at = now_s() + 60;
        while (r == FB_STATION_NOGAME || r == FB_STATION_BUSY) {
            r = fb_station_open(&d, &g_fbst);
            if (r != FB_STATION_NOGAME && r != FB_STATION_BUSY) break;
            if (!game_alive()) { L("game: gone while waiting for the radio"); return 0; }
            if (prompt_at > 0 && now_s() >= prompt_at) {
                notify("Open the in-game phone once to add %s to the radio wheel", APP_NAME);
                prompt_at = 0;
            }
            for (int w = 0; w < 30; w++) { if (poll_cmd() == C_STOP) { L("stopped"); return 0; } usleep(100000); }
            if (!game_alive()) { L("game: gone while waiting for the radio"); return 0; }
        }
        if (r) L("station: not made: %s", fb_station_err(r));
        fb_station_state ss;
        if (!r && !fb_station_state_get(g_fbst, &ss) && ss.object) {
            g_station = ss.object; g_kind = "own";
            L("station: ours on the wheel (%08x, station %llx, %d tracks, song line %s)", ss.hash, (unsigned long long)ss.object, ss.tracks,
              ss.song_blanked ? "blank" : "kept");
        } else if (!r) { fb_station_close(g_fbst); g_fbst = NULL; L("station: made, but no game object: not used"); r = FB_STATION_FAILED; }
        if (r == FB_STATION_OLDHOST) { g_kind = "none (FruitBasket too old)"; L("station: none on the wheel: FruitBasket 0.2.9 or newer is needed for it. The music plays over whichever station is tuned, and to the phone and controller as set"); }
        else if (r) g_kind = "none (not made)";
    }
    game_station_set(g_station);
    if (g_station) {
        pt_only(g_station);         // before the feed starts, so no other station is ever fed
        if (cover_start(L) == 0) g_cover = 1;
        update_label();
        notify("%s is on the radio wheel \xc2\xb7 %d tracks", APP_NAME, g_nt);
    } else { L("output: over whichever station is tuned"); if (g_nt) notify("%s: %d tracks, over the tuned station", APP_NAME, g_nt); }
    if (pt_start(game_pid(), L)) { notify("%s: the radio feed could not start", APP_NAME); return 1; }
    L("output: the game's radio, pid %d", (int)game_pid());
    apply_spk();
    if (spk_start(L)) L("speaker: thread could not start");
    haptics_set(g_haptics, g_hap_str); haptics_lead(g_hap_lead[0], g_hap_lead[1]); haptics_sync(g_hap_sync); haptics_vehicle(g_hap_veh);
    if (haptics_start(L)) L("haptics: thread could not start");
    else L("haptics: %s, strength %d%%%s", g_haptics ? "HD Haptics on" : "off", g_hap_str, g_hap_veh ? ", vehicle only" : "");

    {   // the song the last run played (resume.txt), from where it was: always (a stop and start, the next game); and
        // playing if it played in this same game moments ago (an update). Live radio: what's on now instead (the loop)
        FILE *f = fopen(RESUME_FILE, "r");
        if (f) {
            int pid = 0, playing = 0; long long when = 0, at = 0; char key[512] = "";
            int ok = fscanf(f, "%d %lld %d %lld\n", &pid, &when, &playing, &at) == 4 && fgets(key, sizeof key, f);
            fclose(f);
            key[strcspn(key, "\n")] = 0;
            long long age = (long long)time(NULL) - when;
            int same = ok && pid == (int)game_pid() && age >= 0 && age < 120, k = -1;
            if (ok && !g_live) for (k = 0; k < g_nt && strcmp(g_t[k].key, key); k++) ;
            if (k >= 0 && k < g_nt) {
                for (int j = 0; j < g_nt; j++) if (g_ord[j] == k) { g_pos = j; break; }
                if (g_t[k].secs > 0 && at >= g_t[k].secs - 3) g_pos = (g_pos + 1) % g_nt;   // (at its very end: the next one)
                else { g_override = k; g_start_at = (int)at; }
            }
            if (same && playing) { g_user_pause = 0; g_pause_hand = 0; apply_pause(); }
            if (ok && g_live) L("resume: %s, live radio: the song on now (saved %lld s ago)", same && playing ? "playing" : "paused", age);
            else if (ok) L("resume: %s, track %d at %lld s (saved %lld s ago%s)", same && playing ? "playing" : "paused", k < g_nt ? k : -1, at, age,
                           k >= g_nt ? ", not in the library now" : "");
        }
    }
    if (inet_start(L, DATA_DIR "/internet.txt")) L("inet: the directory's thread could not start");
    live_load();   // live radio's clock shift and the song it last played
    if (g_live) { L("live radio on (clock %+lld s, last track %.40s)", g_live_ms / 1000, g_anc_key[0] ? g_anc_key : "none"); live_fill("start"); }
    int c = player_loop();
    live_close(g_lv); g_lv = NULL; inet_stop();
    save_resume(1);   // the next copy goes on from here (playing, if this one was and it's the same game)
    pt_flush();
    spk_stop();
    if (c == C_GONE) { if (g_fbst) fb_station_close(g_fbst); L("game exited: stopping"); spk_upgrade(L); return 0; }   // nothing to restore in a dead process
    pt_pause(1);
    if (g_cover) cover_stop();
    pt_mute_list(0);
    game_foot_mix_restore();
    game_restore();   // the vehicle's radio, the TV mute, the on-foot hooks
    if (g_fbst) { fb_station_close(g_fbst); g_fbst = NULL; }   // hidden (kept for the game's run), its row, name, song line and picture out
    notify("%s stopped", APP_NAME);
    L("stopped");
    return 0;
}
