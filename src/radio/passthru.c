// Radio passthrough (from GTA6-FM-jellyfin, same author). Copyright (C) 2026 hadobedo. GPL-3.0-or-later.
// The game decodes each radio station's song into a stream decoder whose PCM ring
// (30,720 bytes = 160 ms of 48 kHz stereo int16) is committed in 40/80 ms chunks and played >= 64 ms later.
// This thread follows the chain
//   radio [+0xF68] station -> pairs (+0xA20 owner / +0xA28 record, i < 8) whose owner is one of the
//   station's track objects (station +0x20..+0x38) -> record +0x48 streaming slot -> stream player
//   (pool [0xE133F80], +0x68 == slot index) -> decoder (+0x60) -> ring (+0x100) + header (+0x138)
// and, every time the target station's decoder commits n new bytes, overwrites them with n bytes from our
// queue (or silence on underrun). The game does everything else: emitter position, muffling, volume, fades,
// and the car keeps "playing" when left running. Only PCM bytes inside the ring are written, never code.
// Target: the station the radio is tuned to; after getting out, the last tuned station (the parked car).
// Other mono streams of the target (DJ / link speech) are overwritten with silence.
//
// Two threads. The decoder commits a chunk with only ~64 ms of audio queued in front of it (an 80 ms chunk at ~64 ms:
// radio-cut-1.log's "ahead" ~142 ms right after one), and it fills the ring past its write position itself (a decode
// request, 0xB8AC1F..0xB8ACB9, NOTES.md), so our audio can't go in early: every chunk has to be replaced within ~64 ms.
// The writer (high priority) does only that, every millisecond: each stream's header, our audio over what was just
// committed (late.h counts what the mixer took first), the TV mute, the controller copy. The follower does the rest
// (the 10 Hz chain walk, new streams, the DJ table, which stream gets our music, diagnostics) and writes every log line.
// T[], g_hv, primary, station, g_tuned, gp and robj_c are under g_tl: the writer holds it for its pass (~1 ms), the
// follower only while it changes them, after its game reads.
#include <math.h>
#include <stdarg.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>
#include <ps5/kernel.h>
#include "../config.h"
#include "passthru.h"
#include "haptics.h"
#include "game.h"
#include "pcm_history.h"
#include "play_clock.h"
#include "handover.h"
#include "late.h"

// Game facts (runtime VAs; NOTES.md gives the function and instructions for each):
//   radio +0xF68 tuned station (data, hdump1), +0x1008 radio active (0x6C8BDE), +0xA20/+0xA28 pairs (0x491D6FF);
//   station +0x20..+0x38 track objects (data, hdump1); record +0x48 streaming slot (0x491DAF1);
//   slot stride 0x870 (0x493F15); pool u32 count +8 (0xEDA1D5), u32 stride +0xC (0xAD8266);
//   player +0x60 decoder, +0x68 s16 slot index (0xAD8470), +0x78 u16 channels (0xEF339B);
//   decoder +0x100 ring, +0x10C size, +0x134 header present, +0x138 header; header +4 write, +0xC base (0xB8AB13).
#define OBJ_VA     0xE0EC6C0ull       // (game fact: radio object pointer, 357 rip refs, e.g. 0x6A9F369)
#define SLOTS_VA   0xE179E00ull       // (game fact: streaming slots, [SLOTS_VA] + slot * 0x870, 0x493F15)
#define POOL_VA    0xE133F80ull       // (game fact: stream player pool base, 0xAD8257)
#define PLAYER_VT  0xA795598ull       // (game fact: stream player vtable, set at 0xAD8495)
#define PAUSE_VA   0xE0DB644ull       // (game probe: u32, 0 while playing, non-zero while the pause menu is open)
#define RUN_VA     0xE130E64ull       // (game probe: u32, bit 0x100000 set while the game runs, clear while paused)
#define QCAP       (48000 * 2)        // 2 s queue, frames

static pid_t g_pid;
static void (*g_log)(const char *fmt, ...);
static int16_t g_q[QCAP * 2];
static atomic_long g_rd, g_wr;        // frames, monotonic
static atomic_int g_flush, g_paused, g_active, g_state, g_ours, g_divert, g_tee, g_on, g_game, g_gpause, g_inveh, g_keep;
static pthread_mutex_t g_qm = PTHREAD_MUTEX_INITIALIZER;   // pop() and pt_take() (two consumers)
#define TCAP 16384                    // tee ring, frames (~0.34 s)
static int16_t g_tq[TCAP * 2];
static double g_tt[TCAP];             // when the game's mixer took each tee frame (play_clock.h; CLOCK_MONOTONIC s)
static long g_trd, g_twr;
static pthread_mutex_t g_tm = PTHREAD_MUTEX_INITIALIZER;
static _Atomic uint64_t g_only;
static long g_fed, g_under, g_commits;   // frames fed / frames of silence on underrun / chunks replaced
static pthread_mutex_t g_tl;             // T[] and the rest (top of the file)
static int g_tl_mine;                    // the follower holds g_tl (its own flag)
static pthread_t g_fth;                  // the follower
void kwrap_name(const char *name);
void kwrap_stats(char *out, int n, const char *who, double secs);
#ifdef __PROSPERO__
int scePthreadSetprio(pthread_t, int);
int scePthreadGetprio(pthread_t, int *);
#endif
#ifdef PT_TEST
void pt_test_point(int where);           // tests/passthru_stall.c: where it stalls a thread
#define TP(w) pt_test_point(w)
#else
#define TP(w) ((void)0)
#endif
enum { TP_WRITER, TP_FOLLOW, TP_FOLLOW_READ, TP_FOLLOW_LOG };

// Log lines: queued (a line costs a write and a flush to /data, which can take tens of ms), written by the follower
// when it doesn't hold g_tl. Lines from the follower itself go out at once then (after what is queued).
#define LQ 192
#define LQ_LEN 640
static char g_lq[LQ][LQ_LEN];
static unsigned g_lq_r, g_lq_w, g_lq_lost;
static pthread_mutex_t g_lqm = PTHREAD_MUTEX_INITIALIZER;
static void lq_drain(void) {
    static char line[LQ_LEN];
    for (;;) {
        pthread_mutex_lock(&g_lqm);
        if (g_lq_r == g_lq_w) {
            unsigned lost = g_lq_lost; g_lq_lost = 0;
            pthread_mutex_unlock(&g_lqm);
            if (lost && g_log) g_log("passthru: %u log lines dropped (the queue was full)", lost);
            return;
        }
        memcpy(line, g_lq[g_lq_r % LQ], LQ_LEN); g_lq_r++;
        pthread_mutex_unlock(&g_lqm);
        if (g_log) g_log("%s", line);
    }
}
__attribute__((format(printf, 1, 2))) static void plog(const char *fmt, ...) {
    if (!g_log) return;
    char line[LQ_LEN];
    va_list a; va_start(a, fmt); vsnprintf(line, sizeof line, fmt, a); va_end(a);
    pthread_mutex_lock(&g_lqm);
    if (g_lq_w - g_lq_r < LQ) { memcpy(g_lq[g_lq_w % LQ], line, LQ_LEN); g_lq_w++; } else g_lq_lost++;
    pthread_mutex_unlock(&g_lqm);
    if (pthread_equal(pthread_self(), g_fth) && !g_tl_mine) lq_drain();
}

static int rd(uint64_t a, void *v, size_t n) { return kernel_proc_copyout(g_pid, (intptr_t)a, v, n); }
static uint64_t rq(uint64_t a) { uint64_t v = 0; rd(a, &v, 8); return v; }
static uint32_t rdw(uint64_t a) { uint32_t v = 0; rd(a, &v, 4); return v; }
static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000000ull + t.tv_nsec; }

// Auto level: our music is brought to the loudness of the game's stations (measured: -14 dBFS RMS as the game is given
// them; masters of commercial music run -8..-13), so the radio sits in the game's mix as its own stations do. A slow
// loudness estimate (3 s attack, 12 s release, mean square) sets a gain of 0..-12 dB that moves at most 2 dB a second:
// never a boost, no pumping within a song. pt_autolevel(0): as decoded (the manual trim, pt_gain, applies either way).
static atomic_int g_auto = 1;
static double g_al_ms = -1, g_al_db;   // the estimate (mean square, full scale 1), the gain in use (dB)
#define AL_TARGET_DB -14.0
void pt_autolevel(int on) { atomic_store(&g_auto, on); }
double pt_autolevel_db(void) { return g_al_db; }
void pt_push(const int16_t *pcm, int frames) {
    long w = atomic_load(&g_wr);
    double ss = 0;
    for (int i = 0; i < 2 * frames; i++) ss += (double)pcm[i] * pcm[i];
    double ms = frames > 0 ? ss / (2.0 * frames) / (32768.0 * 32768.0) : 0;
    if (g_al_ms < 0) g_al_ms = pow(10.0, AL_TARGET_DB / 10.0);
    double tc = ms > g_al_ms ? 3.0 : 12.0, a = exp(-(double)frames / (48000.0 * tc));
    if (ms > 1e-7) g_al_ms = g_al_ms * a + ms * (1 - a);   // (silence: not counted)
    double want = atomic_load(&g_auto) ? AL_TARGET_DB - 10.0 * log10(g_al_ms + 1e-12) : 0;
    if (want > 0) want = 0; if (want < -12) want = -12;
    double step = 2.0 * frames / 48000.0, g0 = g_al_db;
    g_al_db += want > g_al_db ? (want - g_al_db < step ? want - g_al_db : step) : -(g_al_db - want < step ? g_al_db - want : step);
    double ga = pow(10.0, g0 / 20.0), gb = pow(10.0, g_al_db / 20.0);   // across the chunk: no step
    for (int i = 0; i < frames; i++) {
        long k = (w + i) % QCAP; double g = ga + (gb - ga) * i / (frames > 0 ? frames : 1);
        int l = (int)lrint(pcm[2 * i] * g), r = (int)lrint(pcm[2 * i + 1] * g);
        g_q[2 * k] = (int16_t)(l > 32767 ? 32767 : l < -32768 ? -32768 : l); g_q[2 * k + 1] = (int16_t)(r > 32767 ? 32767 : r < -32768 ? -32768 : r);
    }
    atomic_store(&g_wr, w + frames);
}
long pt_buffered(void) { return atomic_load(&g_wr) - atomic_load(&g_rd); }
long pt_read_pos(void) { return atomic_load(&g_rd); }
void pt_flush(void) { atomic_store(&g_flush, 1); }
void pt_pause(int on) { atomic_store(&g_paused, on); }
int pt_active(void) { return atomic_load(&g_active); }
void pt_only(uint64_t st) { atomic_store(&g_only, st); }
void pt_keep(int on) { atomic_store(&g_keep, on); }
int pt_state(void) { return atomic_load(&g_state); }
int pt_ours(void) { return atomic_load(&g_ours); }
int pt_radio_on(void) { return atomic_load(&g_on); }
int pt_paused(void) { return atomic_load(&g_paused); }
int pt_game_car(void) { return atomic_load(&g_game) && atomic_load(&g_inveh); }   // (headphones on foot play the station too)
int pt_in_vehicle(void) { return atomic_load(&g_inveh); }
int pt_game_paused(void) { return atomic_load(&g_gpause); }
static atomic_int g_dump;
void pt_dump(void) { atomic_store(&g_dump, 1); }
void pt_divert(int on) { atomic_store(&g_divert, on); }
static atomic_int g_tvmute;
void pt_tvmute(int on) { atomic_store(&g_tvmute, on); }
static _Atomic uint64_t g_mlist;          // the game's TV mute list (the Read hook in): mute by list, the rings untouched
void pt_mute_list(uint64_t addr) { atomic_store(&g_mlist, addr); }
void pt_tee(int on) {
    if (on == atomic_load(&g_tee)) return;
    pthread_mutex_lock(&g_tm);
    g_trd = g_twr;
    atomic_store(&g_tee, on);
    pthread_mutex_unlock(&g_tm);
}

// Diverted: the speaker service takes our queue (on foot); the game's rings get silence.
static void lv_add(int k, const int16_t *o, long n2);
long pt_take(int16_t *out, long frames) {
    if (!atomic_load(&g_divert) || atomic_load(&g_paused)) return 0;
    pthread_mutex_lock(&g_qm);
    if (atomic_exchange(&g_flush, 0)) atomic_store(&g_rd, atomic_load(&g_wr));
    long r = atomic_load(&g_rd), have = atomic_load(&g_wr) - r, n = frames < have ? frames : have;
    for (long i = 0; i < n; i++) { long k = (r + i) % QCAP; out[2 * i] = g_q[2 * k]; out[2 * i + 1] = g_q[2 * k + 1]; }
    atomic_store(&g_rd, r + n);
    if (n > 0) { lv_add(0, out, 2 * n); haptics_feed(1, out, n); }   // (as decoded: the speaker service sets its own volume)
    pthread_mutex_unlock(&g_qm);
    return n;
}
long pt_tee_avail(void) {
    pthread_mutex_lock(&g_tm);
    long n = g_twr - g_trd;
    pthread_mutex_unlock(&g_tm);
    return n;
}
// The tee: a copy of what the game was given (the controller speaker in the car). Oldest dropped when full.
// Frames back to back in the game's timeline only: a block stops where the timeline jumps (a gap between clips).
long pt_tee_take(int16_t *out, long frames, double *due) {
    pthread_mutex_lock(&g_tm);
    long have = g_twr - g_trd, n = frames < have ? frames : have;
    if (n > 0) *due = g_tt[g_trd % TCAP];
    for (long i = 1; i < n; i++) if (fabs(g_tt[(g_trd + i) % TCAP] - (*due + i / 48000.0)) > 0.0005) { n = i; break; }
    for (long i = 0; i < n; i++) { long k = (g_trd + i) % TCAP; out[2 * i] = g_tq[2 * k]; out[2 * i + 1] = g_tq[2 * k + 1]; }
    g_trd += n;
    pthread_mutex_unlock(&g_tm);
    return n;
}

// Levels (diagnostics: our music vs the game's stations as the game is given them): RMS and peak per 20 s, logged by
// pt_levels(). Our gain (pt_gain, Q15: 32768 = as decoded) scales our PCM before the game gets it.
static double g_lv_ss[2]; static long g_lv_n[2]; static int g_lv_pk[2];
static atomic_int g_gain = 32768, g_duckq = 32768;
void pt_gain(int q15) { atomic_store(&g_gain, q15 < 0 ? 0 : q15 > 32768 ? 32768 : q15); }
// under dialogue: our station's music goes to the game this much lower, on top of the game's own duck (set by spk)
void pt_duck(int q15) { atomic_store(&g_duckq, q15 < 0 ? 0 : q15 > 32768 ? 32768 : q15); }
static void lv_add(int k, const int16_t *o, long n2) {
    for (long i = 0; i < n2; i++) { int v = o[i]; g_lv_ss[k] += (double)v * v; if (v < 0) v = -v; if (v > g_lv_pk[k]) g_lv_pk[k] = v; }
    g_lv_n[k] += n2;
}
void pt_levels(void) {
    static const char *nm[2] = { "ours", "game station" };
    for (int k = 0; k < 2; k++) if (g_lv_n[k] > 48000) {
        double rms = sqrt(g_lv_ss[k] / g_lv_n[k]) / 32768.0, pk = g_lv_pk[k] / 32768.0;
        if (g_log) g_log("level: %s %.1f dBFS RMS, peak %.1f dBFS (%.1f s; auto level %.1f dB, trim %.1f dB)", nm[k], rms > 0 ? 20 * log10(rms) : -99.0,
                         pk > 0 ? 20 * log10(pk) : -99.0, g_lv_n[k] / 96000.0, g_al_db, 20 * log10(atomic_load(&g_gain) / 32768.0 + 1e-9));
        g_lv_ss[k] = 0; g_lv_n[k] = 0; g_lv_pk[k] = 0;
    }
}
static void tee_push(const int16_t *o, long fr, double due) {
    if (!atomic_load(&g_ours)) lv_add(1, o, fr * 2);
    pthread_mutex_lock(&g_tm);
    if (atomic_load(&g_tee)) {
        for (long i = 0; i < fr; i++) { long k = (g_twr + i) % TCAP; g_tq[2 * k] = o[2 * i]; g_tq[2 * k + 1] = o[2 * i + 1]; g_tt[k] = due + i / 48000.0; }
        g_twr += fr;
        if (g_twr - g_trd > TCAP) g_trd = g_twr - TCAP;
    }
    pthread_mutex_unlock(&g_tm);
}

// HD Haptics' share of what the writer hands the game (path 0) and of the game station it copies (path 2): the waveform
// is made on the follower (hwave takes a while for an 80 ms chunk), stamped with when the writer handed it over.
// One producer (the writer), one consumer (the follower); dropped when the follower is that far behind.
#define HQF 32768
#define HQR 64
static int16_t g_hq[HQF * 2];
static struct { int path; long at, n; double t; } g_hqr[HQR];
static atomic_long g_hq_w, g_hq_r, g_hqr_w, g_hqr_r;   // frames / records, monotonic
static void hq_put(int path, const int16_t *pcm, long n, double t) {
    if (n <= 0 || n > HQF || !haptics_on()) return;
    long w = atomic_load(&g_hq_w), rw = atomic_load(&g_hqr_w);
    if (w + n - atomic_load(&g_hq_r) > HQF || rw - atomic_load(&g_hqr_r) >= HQR) return;
    for (long i = 0; i < n; i++) { long k = (w + i) % HQF; g_hq[2 * k] = pcm[2 * i]; g_hq[2 * k + 1] = pcm[2 * i + 1]; }
    g_hqr[rw % HQR].path = path; g_hqr[rw % HQR].at = w; g_hqr[rw % HQR].n = n; g_hqr[rw % HQR].t = t;
    atomic_store(&g_hq_w, w + n);
    atomic_store(&g_hqr_w, rw + 1);
}
static void hq_drain(void) {
    static int16_t tmp[HQF * 2];
    for (long r = atomic_load(&g_hqr_r); r < atomic_load(&g_hqr_w); r++) {
        long at = g_hqr[r % HQR].at, n = g_hqr[r % HQR].n;
        for (long i = 0; i < n; i++) { long k = (at + i) % HQF; tmp[2 * i] = g_hq[2 * k]; tmp[2 * i + 1] = g_hq[2 * k + 1]; }
        haptics_feed_at(g_hqr[r % HQR].path, tmp, n, g_hqr[r % HQR].t);
        atomic_store(&g_hq_r, at + n);
        atomic_store(&g_hqr_r, r + 1);
    }
}

// fill out[0..n) bytes from the queue (silence past what's queued); returns the frames taken, *q0 the first one's number
static uint32_t pop(uint8_t *out, uint32_t n, long *q0) {
    *q0 = atomic_load(&g_rd);
    if (atomic_load(&g_divert)) { memset(out, 0, n); return 0; }   // the speaker service has the queue
    pthread_mutex_lock(&g_qm);
    if (atomic_exchange(&g_flush, 0)) atomic_store(&g_rd, atomic_load(&g_wr));
    long r = atomic_load(&g_rd), have = atomic_load(&g_wr) - r, fr = n / 4;
    *q0 = r;
    g_fed += fr < have ? fr : have; g_under += fr > have ? fr - have : 0;
    int16_t *o = (int16_t *)out; int g = (int)((long)atomic_load(&g_gain) * atomic_load(&g_duckq) >> 15);
    for (long i = 0; i < fr; i++) {
        if (i < have) { long k = (r + i) % QCAP; o[2 * i] = (int16_t)(g_q[2 * k] * g >> 15); o[2 * i + 1] = (int16_t)(g_q[2 * k + 1] * g >> 15); }
        else o[2 * i] = o[2 * i + 1] = 0;
    }
    if (have > 0) lv_add(0, o, 2 * (fr < have ? fr : have));   // (HD Haptics: feed() hands it over, with its time)
    atomic_store(&g_rd, r + (fr < have ? fr : have));
    pthread_mutex_unlock(&g_qm);
    return (uint32_t)(fr < have ? fr : have);
}
// A handover (handover.h): frames given to a stream that never played them are given again, to the next one. Only
// while nothing else took from the queue since (expect: where the read position should be), no skip is pending and
// the frames are still in the queue (pt_push writes up to 0.5 s ahead of what the caller keeps queued).
static long q_rewind(long to, long expect) {
    pthread_mutex_lock(&g_qm);
    long r = atomic_load(&g_rd), d = 0;
    if (!atomic_load(&g_flush) && !atomic_load(&g_divert) && r == expect && to < r && atomic_load(&g_wr) - to <= QCAP - 24000) {
        atomic_store(&g_rd, to); d = r - to;
    }
    pthread_mutex_unlock(&g_qm);
    return d;
}

struct tgt { uint64_t key[3], d, pl, hdr, ring; uint32_t lw, lr, size; int16_t sidx; uint8_t ch;   // lr: play position seen
             uint64_t wt, rt;             // bytes committed / played since the decoder was found
             uint8_t fresh, mem, muted;   // fresh: just resolved; mem: in the controller's mix; muted: queue silenced
             uint64_t stn;                // its station: the owner is a track object, +0x78 its station (set at once)
             uint32_t nr, rmin, rmax, nw, wmin, wmax; uint64_t rt0, rt1;
             uint32_t hid_n, hid_late, hid_bad, lead_min; uint64_t t_res, t_check;
             long fifo_frames;
             struct play_clock clk;       // when the mixer took each frame (fed every pass; reset with the stream)
             uint8_t owned, ours, adopt;  // owned: owned_by our station (10 Hz); ours: our station's (stn or owned);
                                          // adopt: just taken to feed: fill it from its play position (handover.h)
             double t_adv;                // when its play position last moved (s)
             uint64_t t_look;             // when the writer last read its header (ns)
             uint32_t hdr_fail;           // header reads that failed since the last one that worked (unmapped: being rebuilt)
             uint8_t moved; };            // its play position has moved since it was found (it plays)
#define NB 16            // streams followed by request: the radio's 8 slots, then up to 8 more of the tuned station's tracks
#define NDJ 24           // then up to 8 more players on those requests (a DJ over the music: a mono player of its own)
#define RT 24            // then the stream we fed whose request was let go, while it plays out what it has (handover.h)
#define NT 25
static struct tgt T[NT];
static int primary = -1;                  // the stream fed with our music (-1: none)
static uint64_t station;                  // our station (0: tuned to another one)
static struct handover g_hv;
// Lost track of a stream of ours (not looked at for longer than its ring holds, or its decoder reset: on the console the
// game was making the stream again, its header unreadable or moved): until this time, a stream found since is not written until its play position moves. Writing
// into one the game was still setting up crashed GTA VI in its decoder (rip 0xB8ACE9, hadobedo/FruitBasket#15).
static uint64_t g_lost_until;
#define LOST_HOLD_NS 5000000000ull
#define DEC_JOBS 0x7960u   // decoder +0x7960: its decode jobs (NOTES.md, 0xB8ACB9): a ring past them is logged (where it is: unverified)
static double now_s(void) { return now_ns() / 1e9; }
// (the stream we fed: none until the follower picks one, so one found again on the same request is taken as new and
// filled from its play position, from where our music stopped, handover.h, not left with what the game put in it)
static void drop_stream(int i) { T[i].ring = 0; hv_gone(&g_hv, i); if (i == primary) primary = -1; }
static struct pcm_history g_history[NT];
static uint8_t g_zero[RING];
static uint8_t g_pool[4096 * 0x300];

static int g_pool_want;   // a finder needs a fresher copy: the follower reads the next slice before it takes g_tl
static uint64_t g_pool_t; static uint32_t g_pool_n, g_pool_at;   // the pool (1 MB, ~60 ms to read at once: a stall splices the
static void pool_read(uint64_t base, uint32_t cnt, uint32_t stride) {   // controller copy): an eighth a call, at most one call a
    uint64_t t = now_ns();                                               // pass (finders use what is there: up to ~8 passes old)
    if (t - g_pool_t < 1000000ull) return;
    g_pool_t = t; g_pool_n++;
    uint32_t step = (cnt + 7) / 8; if (g_pool_at >= cnt) g_pool_at = 0;
    uint32_t n = cnt - g_pool_at < step ? cnt - g_pool_at : step;
    if (!rd(base + (uint64_t)g_pool_at * stride, g_pool + (size_t)g_pool_at * stride, (size_t)n * stride)) g_pool_at += n;
}
static uint64_t g_pairs[16];   // robj+0xA20: own / rec x 8
static uint64_t g_recs[NB];   // the requests followed (resolved or not)
static uint64_t pend_key[NT], pend_t[NT]; static int pend_why[NT];   // diagnostics: a slot seen but not resolved yet
// 8..15: the tuned station's tracks that are not in the radio's slots: a track object's request is at +0x318 (as the
// radio's pairs: owner = the track, record = its request); the music is in the slots, the others (a DJ) are not
static uint64_t g_xown[8], g_xrec[8];
static uint64_t g_tuned;                  // the station the car stereo plays (0: none)
static int valid(struct tgt *g) {   // (two reads: player +0x60..+0x6F, decoder +0x10C..+0x13F)
    uint8_t p[0x10], d[0x34]; uint64_t dd, hh; int16_t ps; uint32_t sz;
    if (rd(g->pl + 0x60, p, sizeof p) || rd(g->d + 0x10c, d, sizeof d)) return 0;
    memcpy(&dd, p, 8); memcpy(&ps, p + 8, 2); memcpy(&sz, d, 4); memcpy(&hh, d + 0x2c, 8);
    return ps == g->sidx && dd == g->d && hh == g->hdr && sz == g->size;
}
// the writer's own reads and writes (headers, rings): through the game's page tables (game_phys_rw), the normal copy if
// a page isn't mapped
static uint64_t g_phys_ok, g_phys_fb;
static void phys_said(int ok, uint64_t a) {
    static int s_ok, s_fb;
    if (ok && !s_ok) { s_ok = 1; plog("passthru: the writer reaches the game through its page tables (first at %lx)", (unsigned long)a); }
    if (!ok && !s_fb) { s_fb = 1; plog("passthru: %lx not mapped in the page tables: the normal copy there", (unsigned long)a); }
}
static int frd(uint64_t a, void *v, size_t n) { if (!game_phys_rw(a, v, n, 0)) { if (!g_phys_ok++) phys_said(1, a); return 0; } if (!g_phys_fb++) phys_said(0, a); return rd(a, v, n); }
static int fwr(uint64_t a, const void *v, size_t n) {
    if (!game_phys_rw(a, (void *)v, n, 1)) { if (!g_phys_ok++) phys_said(1, a); return 0; }
    if (!g_phys_fb++) phys_said(0, a); return kernel_proc_copyin(g_pid, v, (intptr_t)a, n);
}
static int ring_read(const struct tgt *g, uint32_t at, uint8_t *data, uint32_t n) {
    uint32_t a = n < g->size - at ? n : g->size - at;
    return frd(g->ring + at, data, a) || (n > a && frd(g->ring, data + a, n - a));
}
static int ring_write(const struct tgt *g, uint32_t at, const uint8_t *data, uint32_t n) {
    uint32_t a = n < g->size - at ? n : g->size - at;
    return fwr(g->ring + at, data, a) || (n > a && fwr(g->ring, data + a, n - a));
}
static int stream_start(int i) {
    struct tgt *g = &T[i];
    uint32_t pos[2];
    if (!valid(g) || rd(g->hdr, pos, sizeof pos) || pos[0] >= g->size || pos[1] >= g->size) {
        g->ring = 0;
        return -1;
    }
    g->lr = pos[0]; g->lw = pos[1];
    g->wt = (g->lw + g->size - g->lr) % g->size;
    g->fresh = 1; g->t_res = g->t_check = now_ns();
    g_history[i].first = g_history[i].end = 0;
    return 0;
}
static void extra_tracks(uint64_t st) {   // (the follower, g_pairs read before; st: the tuned station)
    static uint64_t ta_c[256];
    uint64_t ta = st ? rq(st + 0x18) : 0;
    uint32_t nt = st ? rdw(st + 0x14) : 0, k = 0;
    if (nt > 256) nt = 256;
    if (ta && nt && rd(ta, ta_c, 8ull * nt)) nt = 0;   // (the track list in one read)
    for (uint32_t j = 0; ta && j < nt && k < 8; j++) {
        uint64_t tr = ta_c[j], rec = tr ? rq(tr + 0x318) : 0;
        if (!rec) continue;
        int dup = 0; for (int i = 0; i < 8; i++) if (g_pairs[2 * i + 1] == rec) dup = 1;
        if (!dup) { g_xown[k] = tr; g_xrec[k] = rec; k++; }
    }
    for (; k < 8; k++) g_xown[k] = g_xrec[k] = 0;
}
// The stream we feed lost its request (the game let it go: a new clip, the car's sound requested again) while its player
// still plays: followed on as RT until it stops, so the next one knows where it stopped (handover.h)
static void retire(int i) {
    if (T[RT].ring) drop_stream(RT);
    if (g_hv.prev.idx == RT) g_hv.prev.idx = -1;
    T[RT] = T[i]; memcpy(&g_history[RT], &g_history[i], sizeof g_history[RT]);
    T[RT].fifo_frames = 0; T[RT].adopt = 0; T[RT].t_check = now_ns();
    if (T[RT].t_adv <= 0) T[RT].t_adv = now_s();
    if (g_hv.cur.idx == i) g_hv.cur.idx = RT;
    if (g_hv.prev.idx == i) g_hv.prev.idx = RT;
    primary = RT;
    if (g_log) plog("passthru: slot %d (stream %d) let go by the game: followed while it plays out", T[RT].sidx, i);
}
static void resolve(int i) {   // (under g_tl; g_pairs / g_xown read before)
    struct tgt *g = &T[i];
    uint64_t own = i < 8 ? g_pairs[2 * i] : g_xown[i - 8], rec = i < 8 ? g_pairs[2 * i + 1] : g_xrec[i - 8];
    g_recs[i] = own ? rec : 0;
    if (g->ring && own == g->key[0] && rec == g->key[1]) {
        uint64_t t = now_ns();
        if (t - g->t_check < 100000000ull) return;
        g->t_check = t;
        if (rq(rec + 0x48) == g->key[2] && valid(g)) return;
    }
    uint64_t slot = own && rec ? rq(rec + 0x48) : 0;
    if (g->ring && i == primary && valid(g)) retire(i);   // (its voice may still be playing out what we gave it)
    else if (g->ring) hv_gone(&g_hv, i);
    memset(g, 0, sizeof *g);
    if (!slot) return;
    if (pend_key[i] != (own ^ rec ^ slot)) { pend_key[i] = own ^ rec ^ slot; pend_t[i] = now_ns(); pend_why[i] = 0; }
    #define FAIL(n) do { pend_why[i] = (n); return; } while (0)
    uint64_t slots = rq(SLOTS_VA), base = rq(POOL_VA);
    uint32_t cnt = rdw(POOL_VA + 8), stride = rdw(POOL_VA + 0xC);
    if (slot < slots || stride < 0x80 || stride > 0x300 || cnt > 4096) FAIL(1);
    long sidx = (long)((slot - slots) / 0x870);
    g_pool_want = 1;
    pend_why[i] = 7;   // (no player for the slot yet)
    { static uint64_t said[NB]; uint64_t tn = now_ns();   // stuck past 300 ms: why (once a second)
      if (tn - pend_t[i] > 300000000ull && tn - said[i] > 1000000000ull && g_log) {
          said[i] = tn; int m = 0; char b[400]; int bn = 0; b[0] = 0;
          for (uint32_t k = 0; k < cnt && bn < 380; k++) {
              uint8_t *p = g_pool + (size_t)k * stride; uint64_t vt; int16_t s16; memcpy(&vt, p, 8); memcpy(&s16, p + 0x68, 2);
              if (s16 != sidx) continue;
              m++; uint64_t pl = base + (uint64_t)k * stride, d = rq(pl + 0x60); int16_t ls = -1; rd(pl + 0x68, &ls, 2); uint16_t ch = 0; rd(pl + 0x78, &ch, 2);
              bn += snprintf(b + bn, sizeof b - bn, " [%u vt%s live sidx %d ch %u d %s act %u size %u]", k, vt == PLAYER_VT ? "ok" : "X", ls, ch,
                             d ? "set" : "0", d ? rdw(d + 0x134) : 0, d ? rdw(d + 0x10c) : 0);
          }
          plog("passthru: slot %d waits %.0f ms for slot index %ld: %d players in the copy:%s", i, (tn - pend_t[i]) / 1e6, sidx, m, b);
      } }
    for (uint32_t k = 0; k < cnt; k++) {
        uint8_t *p = g_pool + (size_t)k * stride;
        uint64_t vt; int16_t s16; uint16_t ch;
        memcpy(&vt, p, 8); memcpy(&s16, p + 0x68, 2); memcpy(&ch, p + 0x78, 2);
        if (vt != PLAYER_VT || s16 != sidx || (ch != 1 && ch != 2)) continue;
        uint64_t pl = base + (uint64_t)k * stride, d = rq(pl + 0x60);
        uint32_t size = d ? rdw(d + 0x10c) : 0;
        if (!d) { pend_why[i] = 2; continue; }
        if (!rdw(d + 0x134)) { pend_why[i] = 3; continue; }
        if (!size || size > RING || size % (2u * ch)) { pend_why[i] = 4; continue; }
        uint64_t h = rq(d + 0x138), r = rq(d + 0x100);
        if (r < d || r > d + 0x400) { pend_why[i] = 5; continue; }
        if (!h || rdw(h + 0xc) != 0) { pend_why[i] = 6; continue; }
        if (T[RT].ring && T[RT].pl == pl && T[RT].d == d) {   // the stream we fed, back under a request: as it was
            *g = T[RT]; memcpy(&g_history[i], &g_history[RT], sizeof g_history[i]);
            g->key[0] = own; g->key[1] = rec; g->key[2] = slot; g->stn = rq(own + 0x78); g->fifo_frames = 0;
            T[RT].ring = 0;
            if (g_hv.cur.idx == RT) g_hv.cur.idx = i;
            if (g_hv.prev.idx == RT) g_hv.prev.idx = i;
            if (primary == RT) primary = i;
            if (g_log) plog("passthru: slot %ld is the stream we fed (back under request %d)", sidx, i);
            return;
        }
        g->key[0] = own; g->key[1] = rec; g->key[2] = slot;
        g->d = d; g->pl = pl; g->hdr = h; g->ring = r; g->size = size; g->sidx = (int16_t)sidx; g->ch = (uint8_t)ch;
        g->stn = rq(own + 0x78);
        g->ours = station && g->stn == station;   // (the track's station link is there at once; owned_by comes later)
        if (stream_start(i)) continue;
        if (g_log) plog("passthru: %s %d resolved %.0f ms after it appeared (last wait: %d), %s, play %u write %u ahead %u (ring %lx = +0x%lx, %u B, header +0x%lx%s)%s",
                         i < 8 ? "slot" : "station track", i, (now_ns() - pend_t[i]) / 1e6, pend_why[i], ch == 2 ? "stereo" : "mono", g->lr, g->lw, rdw(h + 8),
                         (unsigned long)r, (unsigned long)(r - d), size, (unsigned long)(h - d), r - d + size > DEC_JOBS ? " - PAST ITS DECODE JOBS (+0x7960)" : "",
                         now_ns() < g_lost_until ? ": not written until it plays (track lost just now)" : "");
        return;
    }
}

#undef FAIL

static int owned_by(uint64_t st, uint64_t own) {
    if (!st || !own) return 0;
    for (int m = 0; m < 4; m++) if (rq(st + 0x20 + 8ull * m) == own) return 1;
    return 0;
}

// The DJ: a station's speech line (a type-2 track) plays on one of the game's RADIO_SPEECH_<n> slots, not through the
// radio's slot pairs. The table (game fact, built at 0x48C98F8; allocator 0x4CDC650): base [0xB1D4C00], u16 count
// [0xB1D4C08], 0x28 an entry: +8 u32 lease handle (0x1FFFF: free), +0x10 the slot, +0x20 the requester (the track's
// object: vtable 0xA316360, +0x10 vtable 0xA731468, +0x88 its station, +0xE8 its handle). [slot+0xB4] u16 = the
// players' slot index (+0x68). A player on a leased entry's index is that station's DJ: followed like the rest (muted
// with the TV, mixed to the controller when it is the tuned station's).
#define SPEECH_TAB  0xB1D4C00ull
#define SPEECH_REQ_VT 0xA316360ull
#define SPEECH_TRK_VT 0xA731468ull
struct speech { int16_t idx; uint32_t h; uint64_t stn; };
static uint8_t g_sp_tab[16 * 0x28]; static uint16_t g_sp_n; static uint64_t g_sp_base;
static int speech_read(struct speech *sp, int max) {
    static struct speech cv[16];
    static uint64_t slots[16], requesters[16];
    if (!g_sp_base) {
        uint64_t base = rq(SPEECH_TAB);
        uint16_t n;
        if (!base || rd(SPEECH_TAB + 8, &n, sizeof n) || !n || n > 16) return -1;
        g_sp_base = base; g_sp_n = n;
    }
    if (rd(g_sp_base, g_sp_tab, 0x28u * g_sp_n)) return -1;
    int k = 0;
    for (int i = 0; i < g_sp_n && k < max; i++) {
        uint8_t *e = g_sp_tab + 0x28 * i; uint32_t h; uint64_t slot, req;
        memcpy(&h, e + 8, 4); memcpy(&slot, e + 0x10, 8); memcpy(&req, e + 0x20, 8);
        if (h == 0x1FFFF || !slot) { cv[i].h = 0x1FFFF; continue; }
        if (slots[i] != slot) {
            if (rd(slot + 0xB4, &cv[i].idx, sizeof cv[i].idx)) continue;
            slots[i] = slot;
            cv[i].stn = 0;
        }
        if (cv[i].h != h || req != requesters[i]) cv[i].stn = 0;
        cv[i].h = h; requesters[i] = req;
        // The slot is already known to belong to radio speech. Mute it while the requester is
        // still being published, and check again before adding it to the tuned station's copy.
        if (!cv[i].stn && req && rq(req) == SPEECH_REQ_VT && rq(req + 0x10) == SPEECH_TRK_VT && rdw(req + 0xE8) == h)
            cv[i].stn = rq(req + 0x88);
        sp[k++] = cv[i];
    }
    return k;
}
// The table, read by the follower before it takes g_tl (speech_scan uses it), and every lease change logged raw
// (whether a DJ line passes the checks)
static struct speech g_sp[8]; static int g_sp_cnt = -1, g_sp_changed;
static void speech_poll(void) {
    static struct speech last[8]; static int last_n;
    int n = speech_read(g_sp, 8);
    g_sp_cnt = n;
    if (n < 0) return;
    int changed = n != last_n;
    for (int i = 0; i < n; i++) if (last[i].h != g_sp[i].h || last[i].idx != g_sp[i].idx) changed = 1;
    memcpy(last, g_sp, n * sizeof *g_sp); last_n = n;
    if (!changed) return;
    g_sp_changed = 1;
    uint64_t b = rq(SPEECH_TAB); uint16_t ne = 0; rd(SPEECH_TAB + 8, &ne, 2);
    for (int i = 0; b && i < ne && i < 8; i++) {
        uint64_t e = b + 0x28ull * i, req = rq(e + 0x20); uint32_t h = rdw(e + 8);
        if (h == 0x1FFFF) continue;
        plog("passthru: speech %d leased: handle %x, requester %lx vt %lx/%lx, its handle %x, station %lx (tuned %lx)", i, h,
             (unsigned long)req, (unsigned long)(req ? rq(req) : 0), (unsigned long)(req ? rq(req + 0x10) : 0), req ? rdw(req + 0xE8) : 0,
             (unsigned long)(req ? rq(req + 0x88) : 0), (unsigned long)g_tuned);
    }
}
static void speech_scan(void) {   // (under g_tl)
    if (g_sp_cnt < 0) return;
    int n = g_sp_cnt, changed = g_sp_changed; struct speech *sp = g_sp;
    g_sp_changed = 0;
    unsigned found = 0;
    for (int v = NB; v < NDJ; v++) {
        struct tgt *g = &T[v]; if (!g->ring) continue;
        int i = 0;
        while (i < n && (sp[i].idx != g->sidx || sp[i].h != (uint32_t)g->key[1])) i++;
        if (i == n) { if (g_log) plog("passthru: DJ stream %d done", v); g->ring = 0; continue; }
        found |= 1u << i;
        g->stn = sp[i].stn;
        g->mem = g_tuned && g->stn == g_tuned;
    }
    static uint64_t t_last, t_chg; uint64_t t = now_ns();
    if (changed) t_chg = t;
    // Sweep one slice per fast pass while a new lease is waiting for its player. After that,
    // keep looking at a lower rate while a relevant lease lives (it can be reused without changing handles).
    unsigned missing = ((1u << n) - 1) & ~found;
    if (!missing) return;
    if (t - t_chg >= 250000000ull) {
        if (t - t_last < 25000000ull) return;
        for (int i = 0; i < n; i++)
            if (sp[i].stn && sp[i].stn != g_tuned && !atomic_load(&g_tvmute)) missing &= ~(1u << i);
        if (!missing) return;
    }
    t_last = t;
    uint64_t base = rq(POOL_VA);
    uint32_t cnt = rdw(POOL_VA + 8), stride = rdw(POOL_VA + 0xC);
    if (!base || cnt > 4096 || stride < 0x80 || stride > 0x300) return;
    g_pool_want = 1;
    for (uint32_t k = 0; k < cnt && missing; k++) {
        uint8_t *p = g_pool + (size_t)k * stride;
        uint64_t vt, d; uint16_t ch; int16_t s16;
        memcpy(&vt, p, 8); memcpy(&d, p + 0x60, 8); memcpy(&s16, p + 0x68, 2); memcpy(&ch, p + 0x78, 2);
        if (vt != PLAYER_VT || !d || (ch != 1 && ch != 2)) continue;
        int e = -1; for (int i = 0; i < n && e < 0; i++) if ((missing & (1u << i)) && sp[i].idx == s16) e = i;
        if (e < 0) continue;
        uint64_t pl = base + (uint64_t)k * stride; int dup = 0, fr = -1;
        for (int i = 0; i < NT; i++) { if (T[i].ring && T[i].pl == pl) dup = 1; if (i >= NB && i < NDJ && !T[i].ring && fr < 0) fr = i; }
        if (dup || fr < 0) continue;
        uint32_t size = rdw(d + 0x10c); uint64_t h = rq(d + 0x138), r = rq(d + 0x100);
        if (!rdw(d + 0x134) || !size || size > RING || size % (2u * ch) || r < d || r > d + 0x400 || !h || rdw(h + 0xc) != 0) continue;
        struct tgt *g = &T[fr]; memset(g, 0, sizeof *g);
        g->key[0] = 0; g->key[1] = sp[e].h; g->key[2] = pl;
        g->d = d; g->pl = pl; g->hdr = h; g->ring = r; g->size = size; g->sidx = s16; g->ch = (uint8_t)ch;
        g->stn = sp[e].stn;
        if (stream_start(fr)) continue;
        missing &= ~(1u << e);
        if (g_log) plog("passthru: DJ stream %d: slot %d, %s, ring %u B, station %lx%s", fr, s16, ch == 2 ? "stereo" : "mono", size,
                         (unsigned long)sp[e].stn, sp[e].stn == g_tuned ? " (tuned)" : "");
    }
}
static void speech_log(void) {   // once: the table (verifies the addresses)
    uint64_t base = rq(SPEECH_TAB); uint16_t n = 0; rd(SPEECH_TAB + 8, &n, 2);
    if (g_log) plog("passthru: radio speech table %lx, %u entries", (unsigned long)base, n);
    for (int i = 0; base && i < n && i < 8; i++) {
        uint64_t e = base + 0x28ull * i, slot = rq(e + 0x10); uint16_t idx = 0; rd(slot + 0xB4, &idx, 2);
        if (g_log) plog("passthru:   speech %d: slot %lx (vtable %lx) index %u, handle %x", i, (unsigned long)slot, (unsigned long)rq(slot), idx, rdw(e + 8));
    }
}
// The controller's mix: every stream the car stereo plays (music, a DJ over it, the next clip fading in), each played
// chunk into a FIFO of its own; the master (the tee's stream, else the one that played last) sets the pace: each frame it
// plays goes out with what the others played meanwhile mixed in (their steps come in the same mixer ticks, 5.3 ms).
#define FCAP 8192
static int16_t g_fifo[NT][FCAP * 2];
static double g_fifo_pos[NT];   // the stream's frame number of each FIFO's first frame (its play clock gives the time)
static int g_master = -1;
static void fifo_put(int i, const int16_t *s, long fr, int ch, double pos) {
    long *frames = &T[i].fifo_frames;
    if (fr > FCAP) { s += (fr - FCAP) * ch; pos += fr - FCAP; fr = FCAP; }
    if (!*frames) g_fifo_pos[i] = pos;
    if (*frames + fr > FCAP) { long d = *frames + fr - FCAP; memmove(g_fifo[i], g_fifo[i] + 2 * d, (size_t)(*frames - d) * 4); *frames -= d; g_fifo_pos[i] += d; }
    int16_t *o = g_fifo[i] + 2 * *frames;
    for (long k = 0; k < fr; k++) { o[2 * k] = s[ch * k]; o[2 * k + 1] = s[ch * k + ch - 1]; }
    *frames += fr;
}
// diagnostics ("pcap"): 10 s of the tee before the mix (the master stream alone) and after it, two WAVs
#define PC_FR (48000 * 10)
static int16_t g_pc[2][PC_FR * 2]; static long g_pcn = -1; static atomic_int g_pc_req, g_pc_done; static uint32_t g_pc_sw, g_pc_mem, g_pc_trim;
void pt_pcap(void) { atomic_store(&g_pc_req, 1); }
static void pc_wav(const char *fn, const int16_t *b) {
    FILE *f = fopen(fn, "wb"); if (!f) return;
    uint32_t db = PC_FR * 4, v; uint16_t w;
    fwrite("RIFF", 1, 4, f); v = 36 + db; fwrite(&v, 4, 1, f); fwrite("WAVEfmt ", 1, 8, f); v = 16; fwrite(&v, 4, 1, f);
    w = 1; fwrite(&w, 2, 1, f); w = 2; fwrite(&w, 2, 1, f); v = 48000; fwrite(&v, 4, 1, f); v = 48000 * 4; fwrite(&v, 4, 1, f);
    w = 4; fwrite(&w, 2, 1, f); w = 16; fwrite(&w, 2, 1, f); fwrite("data", 1, 4, f); fwrite(&db, 4, 1, f);
    fwrite(b, 4, PC_FR, f); fclose(f);
}
static void pc_write(void) {   // (the follower)
    if (!atomic_load(&g_pc_done)) return;
    pc_wav(DATA_DIR "/pc_master.wav", g_pc[0]); pc_wav(DATA_DIR "/pc_mix.wav", g_pc[1]);
    plog("passthru: pcap written: master switches %u, ticks with another stream mixed %u, trims %u", g_pc_sw, g_pc_mem, g_pc_trim);
    atomic_store(&g_pc_done, 0);
}
static void mix_out(int ti) {
    int m = ti >= 0 && T[ti].ring ? ti : g_master >= 0 && T[g_master].ring && (T[g_master].mem || g_master == ti) ? g_master : -1;
    if (m < 0) for (int i = 0; i < NT && m < 0; i++) if (T[i].ring && T[i].mem && T[i].fifo_frames) m = i;
    g_master = m;
    for (int i = 0; i < NT; i++) if (!T[i].ring || (i != m && !T[i].mem)) T[i].fifo_frames = 0;
    if (m < 0 || !T[m].fifo_frames) return;
    if (!play_clock_ready(&T[m].clk)) return;   // (a new stream: its frames wait a few ms for its clock)
    long k = T[m].fifo_frames;
    static int16_t out[FCAP * 2];
    for (long f = 0; f < 2 * k; f++) out[f] = g_fifo[m][f];
    static int last_m = -1;
    if (!atomic_load(&g_pc_done) && atomic_exchange(&g_pc_req, 0)) { g_pcn = 0; g_pc_sw = g_pc_mem = g_pc_trim = 0; if (g_log) plog("passthru: pcap (10 s)"); }
    if (g_pcn >= 0) {
        if (m != last_m) g_pc_sw++;
        for (int i = 0; i < NT; i++) if (i != m && T[i].ring && T[i].mem && T[i].fifo_frames) { g_pc_mem++; break; }
        long c = k < PC_FR - g_pcn ? k : PC_FR - g_pcn; memcpy(g_pc[0] + 2 * g_pcn, out, (size_t)c * 4);
    }
    last_m = m;
    for (int i = 0; i < NT; i++) {
        if (i == m || !T[i].fifo_frames) continue;
        long t = T[i].fifo_frames < k ? T[i].fifo_frames : k;
        for (long f = 0; f < 2 * t; f++) { int v = out[f] + g_fifo[i][f]; out[f] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v); }
        long left = T[i].fifo_frames - t;
        if (left > 512) { t += left - 512; left = 512; if (g_pcn >= 0) g_pc_trim++; }   // ahead of the master (a tick early): keep at most 512
        memmove(g_fifo[i], g_fifo[i] + 2 * t, (size_t)left * 4); T[i].fifo_frames = left; g_fifo_pos[i] += t;
    }
    T[m].fifo_frames = 0;
    if (g_pcn >= 0) {
        long c = k < PC_FR - g_pcn ? k : PC_FR - g_pcn; memcpy(g_pc[1] + 2 * g_pcn, out, (size_t)c * 4); g_pcn += c;
        if (g_pcn >= PC_FR) { g_pcn = -1; atomic_store(&g_pc_done, 1); }   // (the follower writes the files)
    }
    tee_push(out, k, play_clock_at(&T[m].clk, g_fifo_pos[m]));
}

// The follower's hold on g_tl (tl_lock / tl_unlock), and two lookups for its diagnostics
static uint64_t g_tl_t, g_tl_hold_max;
static void tl_lock(void) { pthread_mutex_lock(&g_tl); g_tl_mine = 1; g_tl_t = now_ns(); }
static void tl_unlock(void) {
    uint64_t h = now_ns() - g_tl_t;
    if (h > g_tl_hold_max) g_tl_hold_max = h;
    g_tl_mine = 0;
    pthread_mutex_unlock(&g_tl);
}
static int pl_stream(uint64_t pl) {   // the stream followed on this player (-1: none)
    int r = -1;
    tl_lock();
    for (int i = 0; i < NT; i++) if (T[i].ring && T[i].pl == pl) r = i;
    tl_unlock();
    return r;
}
static uint32_t radio_size(void) {    // the radio's ring size (0: no stream followed)
    uint32_t rsz = 0;
    tl_lock();
    for (int i = 0; i < NT && !rsz; i++) if (T[i].ring) rsz = T[i].size;
    tl_unlock();
    return rsz;
}

// diagnostics ("voices <s>"): every active stream player of the game's pool, logged when it first plays (radio slots or not)
static atomic_int g_watch_s;
void pt_watch(int secs) { atomic_store(&g_watch_s, secs); }
static uint64_t g_orph_until;   // "voices" also turns the untracked-voice log on for its seconds
static void watch_tick(uint64_t t) {
    static uint64_t until, last; static uint32_t lp[4096]; static uint8_t seen[4096]; static int on;
    int w = atomic_exchange(&g_watch_s, 0);
    if (w > 0) g_orph_until = t + (uint64_t)w * 1000000000ull;
    if (w > 0) { until = t + (uint64_t)w * 1000000000ull; on = 1; memset(seen, 0, sizeof seen); memset(lp, 0xFF, sizeof lp);
                 if (g_log) plog("voices: watching %d s", w); }
    if (!on) return;
    if (t > until) { on = 0; if (g_log) plog("voices: done"); return; }
    if (t - last < 50000000ull) return;
    last = t;
    uint64_t base = rq(POOL_VA), slots = rq(SLOTS_VA);
    uint32_t cnt = rdw(POOL_VA + 8), stride = rdw(POOL_VA + 0xC);
    if (!base || cnt > 4096 || stride < 0x80 || stride > 0x300) return;
    rd(base, g_pool, (size_t)cnt * stride);
    for (uint32_t k = 0; k < cnt; k++) {
        uint8_t *p = g_pool + (size_t)k * stride;
        uint64_t vt, d; int16_t sidx; uint16_t ch;
        memcpy(&vt, p, 8); memcpy(&d, p + 0x60, 8); memcpy(&sidx, p + 0x68, 2); memcpy(&ch, p + 0x78, 2);
        if (vt != PLAYER_VT || !d) continue;
        uint64_t h = rq(d + 0x138);
        uint32_t r = h ? rdw(h) : 0, size = rdw(d + 0x10c);
        static uint64_t sd[4096];   // a player is reused: a new decoder / slot logs again
        uint64_t key = d ^ ((uint64_t)(uint16_t)sidx << 48) ^ size;
        if (sd[k] != key) { sd[k] = key; seen[k] = 0; }
        if (lp[k] != 0xFFFFFFFFu && r != lp[k] && !seen[k]) {
            seen[k] = 1;
            uint64_t pl = base + (uint64_t)k * stride;
            int radio = pl_stream(pl);
            uint64_t sl = slots + (uint64_t)sidx * 0x870, q[8]; rd(sl, q, sizeof q);
            if (g_log) plog("voices: player %u plays: slot %d, %u ch, ring %u B, radio stream %d; slot %lx: %lx %lx %lx %lx %lx %lx %lx %lx",
                             k, sidx, ch, size, radio, (unsigned long)sl, (unsigned long)q[0], (unsigned long)q[1], (unsigned long)q[2],
                             (unsigned long)q[3], (unsigned long)q[4], (unsigned long)q[5], (unsigned long)q[6], (unsigned long)q[7]);
            // a radio-sized stream we don't follow: where does it point? (the tuned station, its tracks / recs, the radio)
            uint32_t rsz = radio_size();
            if (radio < 0 && rsz && size == rsz && g_log) {
                uint64_t robj = rq(OBJ_VA), st = g_tuned, ta = st ? rq(st + 0x18) : 0; uint32_t nt = st ? rdw(st + 0x14) : 0;
                uint64_t ref[40]; const char *rn[40]; int nr = 0;
                ref[nr] = robj; rn[nr++] = "radio"; ref[nr] = st; rn[nr++] = "station";
                for (uint32_t j = 0; ta && j < nt && nr < 38; j++) { uint64_t t2 = rq(ta + 8ull * j); if (t2) { ref[nr] = t2; rn[nr++] = "track"; uint64_t rc = rq(t2 + 0x318); if (rc) { ref[nr] = rc; rn[nr++] = "rec"; } } }
                static uint64_t o[0x80]; uint64_t obs[3] = { pl, d, sl }; const char *on[3] = { "player", "decoder", "slot" };
                for (int b2 = 0; b2 < 3; b2++) {
                    rd(obs[b2], o, sizeof o); char hit[300]; int hn = 0; hit[0] = 0;
                    for (int j = 0; j < 0x80 && hn < 280; j++) for (int r2 = 0; r2 < nr; r2++) if (o[j] && o[j] == ref[r2]) hn += snprintf(hit + hn, sizeof hit - hn, " +%x=%s", j * 8, rn[r2]);
                    plog("voices:   %s %lx refs:%s", on[b2], (unsigned long)obs[b2], hn ? hit : " none");
                    for (int j = 0; j < 0x40; j += 4) plog("voices:   %s +%03x: %016lx %016lx %016lx %016lx", on[b2], j * 8, (unsigned long)o[j], (unsigned long)o[j + 1], (unsigned long)o[j + 2], (unsigned long)o[j + 3]);
                }
            }
        }
        lp[k] = r;
    }
}


// Players outside our table that play while the car's TV is muted: logged once each (slot), with where the tuned
// station keeps them if anywhere (its whole track list, any type), to find a DJ / voice the table misses.
static void orphans(void) {
    static uint32_t lp[4096]; static int16_t said[4096]; static int init, n_said; static uint64_t t0, win;
    uint64_t now = now_ns();
    if (!init) { memset(lp, 0xFF, sizeof lp); memset(said, 0xFF, sizeof said); init = 1; t0 = win = now; }
    if (now - win > 10000000000ull) { win = now; n_said = 0; }
    uint32_t rsz = radio_size();   // the radio's ring size
    uint64_t base = rq(POOL_VA), slots = rq(SLOTS_VA), st = g_tuned;
    uint32_t cnt = rdw(POOL_VA + 8), stride = rdw(POOL_VA + 0xC);
    if (!base || !slots || cnt > 4096 || stride < 0x80 || stride > 0x300) return;
    rd(base, g_pool, (size_t)cnt * stride);
    for (uint32_t k = 0; k < cnt; k++) {
        uint8_t *p = g_pool + (size_t)k * stride;
        uint64_t vt, d; int16_t sidx; uint16_t ch;
        memcpy(&vt, p, 8); memcpy(&d, p + 0x60, 8); memcpy(&sidx, p + 0x68, 2); memcpy(&ch, p + 0x78, 2);
        if (vt != PLAYER_VT || !d || (ch != 1 && ch != 2)) { lp[k] = 0xFFFFFFFFu; continue; }
        uint64_t h = rq(d + 0x138); uint32_t r = h ? rdw(h) : 0;
        int moved = lp[k] != 0xFFFFFFFFu && r != lp[k]; lp[k] = r;
        if (!moved || said[k] == sidx) continue;
        said[k] = sidx;
        if (now - t0 < 3000000000ull || !rsz || rdw(d + 0x10c) != rsz || n_said >= 20) continue;   // new ones, radio-sized, 20 / 10 s
        uint64_t pl = base + (uint64_t)k * stride;
        if (pl_stream(pl) >= 0) continue;
        n_said++;
        uint64_t slot = slots + (uint64_t)sidx * 0x870, ta = st ? rq(st + 0x18) : 0; uint32_t nt = st ? rdw(st + 0x14) : 0;
        int at = -1; uint64_t tr = 0;
        for (uint32_t j = 0; ta && j < nt && j < 256 && at < 0; j++) {
            uint64_t t = rq(ta + 8ull * j), rec = t ? rq(t + 0x318) : 0;
            if (rec && rq(rec + 0x48) == slot) { at = (int)j; tr = t; }
        }
        if (g_log) {
            if (at >= 0) plog("passthru: untracked voice: player %u slot %d, %u ch - the tuned station's track %d of %u (type %x, owner %lx)",
                               k, sidx, ch, at, nt, rdw(tr + 0x90) & 0x1F, (unsigned long)rq(tr + 0x78));
            else plog("passthru: untracked voice: player %u slot %d, %u ch - not in the tuned station's %u tracks", k, sidx, ch, nt);
        }
    }
}
// Our audio for n ring bytes of stream i (at: their position, counted as its bytes played): from the queue (mixed
// down for a mono ring), faded in after a handover; silence when quiet. Noted for the next handover.
static void feed(int i, uint8_t *out, uint32_t n, uint64_t at, int quiet) {
    struct tgt *g = &T[i]; long q0 = atomic_load(&g_rd); uint32_t got = 0, fr = n / (g->ch * 2u);
    static int16_t st2[RING];
    const int16_t *hp = (const int16_t *)out;   // what HD Haptics gets: stereo
    if (quiet) memset(out, 0, n);
    else if (g->ch == 2) got = pop(out, n, &q0);
    else {
        got = pop((uint8_t *)st2, 2 * n, &q0); hp = st2;
        int16_t *o = (int16_t *)out;
        for (uint32_t k = 0; k < fr; k++) o[k] = (int16_t)(((int32_t)st2[2 * k] + st2[2 * k + 1]) / 2);
    }
    // HD Haptics, timed by when the mixer takes these frames (the play clock, as the controller copy): the commit plays
    // 56..160 ms after it is replaced, so "now + a fixed lead" put the buzz off by tens of ms, and unevenly
    if (got) {
        if (play_clock_ready(&g->clk)) hq_put(3, hp, got, play_clock_at(&g->clk, at / (double)(g->ch * 2u)));
        else hq_put(0, hp, got, now_ns() / 1e9);
    }
    g_commits++;
    if (i != g_hv.cur.idx) return;
    if (!quiet) hv_fade(&g_hv, (int16_t *)out, fr, g->ch);
    hv_fed(&g_hv, i, at, n, q0, got);
}

// Which stream gets our music (handover.h): our station's stereo stream (a mono one if that's all there is), one that
// plays over one that waits, never the one let go (RT) while there is another. A new one is filled from its play
// position at its next pass, starting where the one before stopped. (Under g_tl: owned and stn are read before.)
static void choose(void) {
    double now = now_s();
    struct hv_cand c[NT]; memset(c, 0, sizeof c);
    for (int i = 0; i < NT; i++) {
        struct tgt *g = &T[i];
        if ((i >= NB && i != RT) || !g->ring) continue;
        g->ours = station && (g->stn == station || g->owned);
        c[i] = (struct hv_cand){ 1, g->ours, g->ch, i == RT, g->t_adv };
    }
    int np = hv_pick(c, NT, primary, now);
    if (np == primary) return;
    if (np >= 0) {
        long expect = hv_q_end(&g_hv), rd = atomic_load(&g_rd);
        long o = hv_take(&g_hv, np, T[np].sidx, T[np].ch * 2, rd, now);
        long back = o < rd ? q_rewind(o, expect) : 0;
        if (!back) g_hv.origin = rd;
        T[np].adopt = 1;
        if (g_log && g_hv.prev.idx != -1)
            plog("passthru: handover slot %d -> %d (stream %d -> %d), fed from frame %ld (%.1f ms given again: the old one %s)",
                  g_hv.prev.sidx, T[np].sidx, g_hv.prev.idx, np, g_hv.origin, back / 48.0,
                  !g_hv.prev.alive ? "is gone" : hv_playing(&g_hv.prev, now) ? "plays out what it has" : "stopped");
    }
    if (g_log) plog("passthru: stream %d (slot %d, %s)", np, np >= 0 ? T[np].sidx : -1, np < 0 ? "none" : T[np].ch == 2 ? "stereo" : "mono");
    primary = np;
}

// ---------------- the writer ----------------
static int gp = -1;                 // the stereo stream of a game station the car plays (read, never written)
static uint64_t robj_c;             // the radio object (0: not found yet)
static struct late_stats g_late;    // our chunks: replaced in time or not (late.h); logged and reset every 30 s
static uint64_t g_late_said; static uint32_t g_late_quiet;   // per-event lines: one each 0.5 s at most
static uint64_t g_missing_pcm;      // frames the controller copy didn't find in a stream's history
// writer timing (lock wait, mute list, commits, controller copy, mix) and its loop gaps: logged every 30 s
static struct { uint64_t mx[5], sm[5], n, gap_max; uint32_t slow; } g_wt;

static void late_event(int i, const char *what, double ms, uint32_t n, uint64_t gap, uint64_t pass_t0) {
    uint64_t t = now_ns();
    if (t - g_late_said < 500000000ull) { g_late_quiet++; return; }
    g_late_said = t;
    struct tgt *g = &T[i];
    char more[48] = "";
    if (g_late_quiet) snprintf(more, sizeof more, " (%u more since the last line)", g_late_quiet);
    plog("passthru: late replacement, stream %d (slot %d): %.1f ms of the game's audio played (%s, chunk %.1f ms); "
         "the writer last looked at it %.1f ms before, %.1f ms into this pass%s",
         i, g->sidx, ms, what, n / (g->ch * 2 * 48.0), gap / 1e6, (t - pass_t0) / 1e6, more);
    g_late_quiet = 0;
}

// Our audio (or silence) over n bytes the game committed into one of our streams: ring_at in its ring, at counted as
// its bytes played. The mixer's position is read again just before the write (the pass's own read, r / played, can
// be a few ms old): what it already took is left alone and counted (late.h).
static void write_ours(int i, uint32_t ring_at, uint64_t at, const uint8_t *buf, uint32_t n, uint32_t r, uint64_t played,
                       uint32_t queued, uint64_t gap, uint64_t pass_t0, const char *what) {
    struct tgt *g = &T[i];
    uint32_t fs = g->ch * 2u, pr;
    uint64_t now = played;
    if (!rd(g->hdr, &pr, sizeof pr) && pr < g->size && !(pr % fs)) {
        uint32_t adv = (pr + g->size - r) % g->size;
        if (adv <= queued) now += adv;
    }
    struct late_cut c = late_cut(now, at, n);
    if (c.len && ring_write(g, (ring_at + c.skip) % g->size, buf + c.skip, c.len)) {
        late_never(&g_late, n, fs);
        late_event(i, "the write failed", n / (fs * 48.0), n, gap, pass_t0);
        return;
    }
    double ms = late_note(&g_late, now, at, n, fs);
    if (ms > 0) late_event(i, what, ms, n, gap, pass_t0);
}

// One pass (under g_tl): every followed stream's header, ours first; our audio over what our streams just committed;
// the TV mute; the handover's recheck; what each stream played into the controller copy.
static void wpass(uint64_t ts0, uint64_t ts1) {
    static uint8_t buf[RING];
    uint64_t ml = atomic_load(&g_mlist);
    int mute = atomic_load(&g_tvmute), hooked = 0;
    uint64_t want[GAME_MUTE_DECODERS] = {0};
    if (ml) {
        static uint64_t last[GAME_MUTE_DECODERS], last_ml;
        int k = 0;
        // Mute the tuned and new (unlinked) streams first. The rest can use ring muting.
        for (int pass = 0; mute && pass < 3; pass++)
            for (int i = 0; i < NT && k < GAME_MUTE_DECODERS; i++) {
                if (!T[i].ring) continue;
                int cls = T[i].stn == g_tuned && i >= NB ? 0 : (!T[i].stn || T[i].stn == g_tuned) ? 1 : 2;
                if (cls != pass) continue;
                int j = 0; while (j < k && want[j] != T[i].d) j++;
                if (j == k) want[k++] = T[i].d;
            }
        hooked = ml == last_ml && !memcmp(want, last, sizeof want);
        if (!hooked && !game_mute_write(want)) {
            memcpy(last, want, sizeof want);
            hooked = 1;
        }
        // A failed update may have changed part of the list.
        last_ml = hooked ? ml : 0;
    }
    uint64_t ts2 = now_ns();
    int ti = (primary >= 0 && T[primary].ch == 2 && station) ? primary : gp;
    uint32_t play[NT];
    int ord[NT], no = 0;   // ours first: their writes are the ones with a deadline
    for (int i = 0; i < NT; i++) play[i] = T[i].lr;
    if (primary >= 0) ord[no++] = primary;
    for (int i = 0; i < NT; i++) if (i != primary && T[i].ring && T[i].ours) ord[no++] = i;
    for (int i = 0; i < NT; i++) if (i != primary && !(T[i].ring && T[i].ours)) ord[no++] = i;
    for (int oi = 0; oi < no; oi++) {
        int i = ord[oi];
        struct tgt *g = &T[i];
        if (!g->ring) continue;
        uint32_t pos[2];
        if (frd(g->hdr, pos, sizeof pos)) { g->hdr_fail++; continue; }
        uint32_t hfail = g->hdr_fail; g->hdr_fail = 0;
        uint64_t t_hdr = now_ns();
        double t_pos = t_hdr / 1e9;
        uint64_t gap = g->t_look ? t_hdr - g->t_look : 0;
        g->t_look = t_hdr;
        uint32_t r = pos[0], w = pos[1], frame = g->ch * 2;
        double ring_ms = g->size / (frame * 48.0);
        if (gap / 1e6 > ring_ms - 20) {   // away longer than its ring holds (less the decoder's chunk lead): lost track
            if ((i == primary || g->ours) && !atomic_load(&g_paused)) {
                double ahead = (g->wt > g->rt ? g->wt - g->rt : 0) / (frame * 48.0), ms = gap / 1e6 - ahead;
                late_lost(&g_late, ms);
                plog("passthru: stream %d (slot %d) of ours not looked at for %.1f ms, more than its ring holds: ~%.0f ms of the game's audio played; "
                     "it is found again; one found in the next 5 s is not written until it plays (%u header reads failed meanwhile)",
                     i, g->sidx, gap / 1e6, ms > 0 ? ms : 0, hfail);
                g_lost_until = now_ns() + LOST_HOLD_NS;
            }
            drop_stream(i);
            if (i < NB) pend_key[i] = 0;
            continue;
        }
        if (r >= g->size || w >= g->size || r % frame || w % frame) {
            drop_stream(i);
            if (i < NB) pend_key[i] = 0;
            continue;
        }
        uint32_t n = (w + g->size - g->lw) % g->size;
        uint32_t passed = (r + g->size - g->lr) % g->size;
        uint32_t queued = (w + g->size - r) % g->size;
        uint64_t played = g->rt + passed;
        if (played > g->wt + n) {   // the decoder reset underneath us (or we missed a whole ring: a stall over 160 ms)
            if ((i == primary || g->ours) && !atomic_load(&g_paused)) {
                late_never(&g_late, (uint32_t)(played - g->wt - n), frame);
                plog("passthru: stream %d (slot %d) of ours lost: its play position is %.1f ms past what we saw commit (%.1f ms since the last look)",
                     i, g->sidx, (played - g->wt - n) / (frame * 48.0), gap / 1e6);
                g_lost_until = now_ns() + LOST_HOLD_NS;
            }
            drop_stream(i);
            continue;
        }
        play_clock_seen(&g->clk, t_pos, (double)played / frame);
        if (passed) { g->t_adv = t_pos; g->moved = 1; }
        if (hv_seen(&g_hv, i, played, t_pos) && g_hv.prev.idx != -1)
            plog("passthru: handover slot %d -> %d plays: gap %.0f ms (from the old one's last frame), fed from frame %ld%s",
                 g_hv.prev.sidx, g->sidx, hv_gap(&g_hv) * 1000, g_hv.origin, g_hv.refilled ? " (filled again)" : "");
        if (i == RT && t_pos - g->t_adv > 0.3) {   // the stream let go has played out
            plog("passthru: slot %d (let go) done%s", g->sidx, i == primary ? ", nothing of ours after it" : "");
            drop_stream(i);
            continue;
        }
        if (!g->moved && t_hdr < g_lost_until) {   // (found since we lost track: the game may still be setting it up)
            play[i] = r; g->wt += n; g->lw = w;
            continue;
        }
        int hide = mute;
        if (mute && hooked) for (int k = 0; k < GAME_MUTE_DECODERS; k++) if (want[k] == g->d) { hide = 0; break; }
        if (!hide) g->muted = 0;
        int paused = atomic_load(&g_paused);
        // a parked car playing ours, paused (out of earshot, or by hand): silence, not the copied station's audio
        int quiet = paused && g->ours && atomic_load(&g_keep) && !atomic_load(&g_inveh);
        if (i == primary && g->adopt && (!paused || quiet) && !queued) g->adopt = 0;
        int fill = i == primary && g->adopt && (!paused || quiet);
        // another stream of our station (the next clip primed, the old one still going): silence, never the
        // copied station's own audio
        int other = g->ours && i != primary;
        // (any commit we can still see: what the mixer took of it while we were away is skipped, write_ours)
        int mine = (fill || (n && n < g->size)) && (!paused || quiet) &&
                   (i == primary || other || (g->ch == 1 && !(n & 3) && g->owned));
        int silence = hide && (n || (!g->muted && queued));
        int recheck = i >= NB && ts0 >= g->t_check + 100000000ull;
        if ((mine || silence || recheck) && !valid(g)) {
            drop_stream(i);
            if (silence) g->hid_bad++;
            continue;
        }
        if (mine || silence || recheck) g->t_check = now_ns();
        if ((i == primary || g->ours) && gap / 1e6 > g_late.gap_max_ms) g_late.gap_max_ms = gap / 1e6;

        // Keep commits in a longer history. In the game's ring the next commit can overwrite
        // bytes the mixer just played before this pass has copied them.
        if (g->fresh) {
            g->fresh = 0;
            g->mem = g_tuned && g->stn == g_tuned;
            uint32_t q = (uint32_t)g->wt;
            uint32_t lost = q + n > g->size ? q + n - g->size : 0;
            if (q > lost && !ring_read(g, (g->lr + lost) % g->size, buf, q - lost))
                pcm_remember(&g_history[i], lost, buf, q - lost);
            // another of our station's streams: what the game put in it before we found it doesn't play either
            if (other && !fill && (!paused || quiet) && queued && !hide && !ring_write(g, r, g_zero, queued))
                pcm_patch(&g_history[i], played, g_zero, queued);
        }
        if (n) { g->nw++; if (!g->wmin || n < g->wmin) g->wmin = n; if (n > g->wmax) g->wmax = n; }
        if (fill) {
            // just taken (handover.h): all of it from its play position on, what the game committed into it before
            // we took it too, starts where the stream before it stopped
            g->adopt = 0;
            feed(i, buf, queued, played, quiet);
            pcm_patch(&g_history[i], played, buf, queued);
            if (!hide) write_ours(i, r, played, buf, queued, r, played, queued, gap, ts0, "a stream just taken, filled from its play position");
        } else if (n) {
            if (mine && (i == primary || !hide)) {
                if (i == primary) feed(i, buf, n, g->wt, quiet);
                else memset(buf, 0, n);
                pcm_remember(&g_history[i], g->wt, buf, n);
                if (!hide) write_ours(i, g->lw, g->wt, buf, n, r, played, queued, gap, ts0, i == primary ? "our music" : "silence over another stream of ours");
            } else {
                if (i == primary && (!paused || quiet) && !hide) late_never(&g_late, n, frame);   // (n a whole ring: can't tell)
                if (!ring_read(g, g->lw, buf, n)) pcm_remember(&g_history[i], g->wt, buf, n);
            }
        }
        if (silence) {
            // Silence even the queued portion on first discovery, when enabling Controller only,
            // or when a decoder falls off the hook's list. Never zero bytes the mixer already consumed.
            uint32_t pr, read = r;
            if (!frd(g->hdr, &pr, sizeof pr) && pr < g->size && !(pr % frame)) {
                uint32_t advance = (pr + g->size - r) % g->size;
                played += advance < queued ? advance : queued;
                read = advance < queued ? pr : w;
            }
            uint32_t late = played > g->wt ? (uint32_t)(played - g->wt) : 0;
            struct pcm_span span = pcm_mute_span(g->size, read, w, n, late, g->muted);
            if (span.len && ring_write(g, span.at, g_zero, span.len)) { g->hid_bad++; g->muted = 0; }
            else {
                if (!g->muted && span.len)
                    plog("passthru: stream %d muted from now (%.1f ms queued)", i, span.len / (frame * 48.0));
                g->muted = span.len || g->muted;
                if (n) {
                    g->hid_n++;
                    if (late) {
                        g->hid_late++;
                        plog("passthru: late chunk, stream %d, %u B, play %u B into it, %.0f ms after it resolved, chunk %u of it",
                             i, n, late, (now_ns() - g->t_res) / 1e6, g->hid_n);
                    } else {
                        uint32_t lead = (g->lw + g->size - read) % g->size;
                        if (!g->lead_min || lead < g->lead_min) g->lead_min = lead;
                    }
                }
            }
        }
        play[i] = r;
        g->wt += n;
        g->lw = w;
    }
    if (primary >= 0 && primary == g_hv.cur.idx) {   // (handover.h: the old one stopped short, the new one not started)
        long f = hv_recheck(&g_hv, now_s());
        if (f >= 0) {
            long expect = hv_q_end(&g_hv), back = q_rewind(f, expect);
            hv_refill(&g_hv, f, back > 0);
            if (back) T[primary].adopt = 1;
            plog("passthru: handover: slot %d stopped %.1f ms short: slot %d %s", g_hv.prev.sidx, (expect - f) / 48.0,
                 T[primary].sidx, back ? "filled again from there" : "goes on (the queue moved on)");
        }
    }
    uint64_t ts3 = now_ns();
    // Read what the game consumed, even if its ring has already wrapped. The played and
    // committed offsets came from the same header read so the copy cannot run past its history.
    for (int i = 0; i < NT; i++) {
        struct tgt *g = &T[i];
        if (!g->ring) continue;
        uint32_t r = play[i], n = (r + g->size - g->lr) % g->size;
        if (n) { uint64_t tn = now_ns(); if (!g->nr) g->rt0 = tn; g->rt1 = tn; g->nr++; if (!g->rmin || n < g->rmin) g->rmin = n; if (n > g->rmax) g->rmax = n; }
        int copy = (i == ti || g->mem) && atomic_load(&g_tee);
        int bass = i == gp && g->ch == 2 && g->mem && robj_c && !pt_game_paused() && haptics_station();
        if ((copy || bass) && n) {
            static int16_t pcm[RING / 2];
            uint32_t got = pcm_recall(&g_history[i], g->rt, (uint8_t *)pcm, n);
            g_missing_pcm += (n - got) / (g->ch * 2);
            if (bass && got) hq_put(2, pcm, n / 4, now_ns() / 1e9);
            if (copy) fifo_put(i, pcm, n / (g->ch * 2), g->ch, (double)g->rt / (g->ch * 2));
        }
        g->rt += n;
        g->lr = r;
    }
    uint64_t ts4 = now_ns();
    if (atomic_load(&g_tee)) mix_out(ti); else for (int i = 0; i < NT; i++) T[i].fifo_frames = 0;
    uint64_t ts5 = now_ns(), dd[5] = { ts1 - ts0, ts2 - ts1, ts3 - ts2, ts4 - ts3, ts5 - ts4 };
    for (int q = 0; q < 5; q++) { if (dd[q] > g_wt.mx[q]) g_wt.mx[q] = dd[q]; g_wt.sm[q] += dd[q]; }
    g_wt.n++;
}

// How often the two threads look. A pass reads every followed stream's header through the kernel (~1.5 ms); at 1 ms the
// writer alone, at the top priority, took over half a core and starved the threads that fetch the music (gaps,
// crackle). The game plays a commit 64 ms or more after making it: 4 ms is plenty.
#define WRITER_US 4000
#define FOLLOW_US 4000
static void *writer(void *arg) {
    kwrap_name("radio writer");
#ifdef __PROSPERO__
    {   // (as the speaker service's audio thread: the highest; the PI locks lend it to whoever holds what it waits for)
        int was = -1; scePthreadGetprio(pthread_self(), &was);
        int rc = scePthreadSetprio(pthread_self(), 256);
        plog("passthru: writer thread priority %s (was %d)", rc ? "not raised (refused)" : "256", was);
    }
#endif
    uint64_t prev = 0;
    for (;;) {
        TP(TP_WRITER);
        uint64_t t = now_ns(), gap = prev ? t - prev : 0;
        prev = t;
        pthread_mutex_lock(&g_tl);
        uint64_t t1 = now_ns();
        if (t1 - t > 100000000ull) plog("passthru: writer waited %.0f ms for the stream table (the follower held it %.0f ms at most)", (t1 - t) / 1e6, g_tl_hold_max / 1e6);
        if (gap > g_wt.gap_max) g_wt.gap_max = gap;
        if (gap > 12000000ull) g_wt.slow++;
        wpass(t, t1);
        pthread_mutex_unlock(&g_tl);
        usleep(WRITER_US);
    }
    return arg;
}

// ---------------- the follower ----------------
// its timing, per part: 10 Hz radio reads, extra tracks, requests, speech, links, choose; fast requests, speech,
// choose; the pool slice, the haptics waveform, the log lines
enum { F_RADIO, F_TRACKS, F_REQ, F_SPEECH, F_LINKS, F_CHOOSE, F_FREQ, F_FSPEECH, F_FCHOOSE, F_POOL, F_HAP, F_LOG, F_N };
static struct { uint64_t mx[F_N], sm[F_N], n[F_N]; } g_ft;
extern const char *volatile kwrap_step;
static const char *const FT_NAME[F_N] = { "radio", "tracks", "requests", "speech", "links", "choose", "fast requests", "fast speech", "fast choose", "pool", "haptics", "log" };
static void ft_add(int k, uint64_t t0) { kwrap_step = FT_NAME[k]; uint64_t d = now_ns() - t0; if (d > g_ft.mx[k]) g_ft.mx[k] = d; g_ft.sm[k] += d; g_ft.n[k]++; }

// 10 Hz: each followed request's station (+0x78) and whether our station owns it, read before taking g_tl
static void refresh_links(void) {
    uint64_t key[NB], stn[NB] = {0}, st; uint8_t own[NB] = {0};
    tl_lock();
    st = station;
    for (int i = 0; i < NB; i++) key[i] = T[i].ring ? T[i].key[0] : 0;
    tl_unlock();
    for (int i = 0; i < NB; i++) if (key[i]) { stn[i] = rq(key[i] + 0x78); own[i] = (uint8_t)owned_by(st, key[i]); }
    tl_lock();
    for (int i = 0; i < NB; i++) if (key[i] && T[i].ring && T[i].key[0] == key[i]) { T[i].stn = stn[i]; T[i].owned = own[i]; }
    for (int i = 0; i < NT; i++) if (T[i].ring) T[i].mem = g_tuned && T[i].stn == g_tuned;
    tl_unlock();
}
static void publish(void) {   // (under g_tl)
    atomic_store(&g_active, primary >= 0);
    atomic_store(&g_state, primary < 0 ? 0 : T[primary].ch == 2 ? 2 : 1);
    atomic_store(&g_ours, station != 0);
}
static void requests(void) {   // the radio's slots and the tuned station's extra tracks, one at a time under g_tl
    for (int i = 0; i < NB; i++) { tl_lock(); resolve(i); tl_unlock(); }
}

static void tenhz(void) {
    uint64_t t0 = now_ns();
    int gz = rdw(PAUSE_VA) && !(rdw(RUN_VA) & 0x100000);   // both agree: the pause menu, not the phone
    if (gz != atomic_load(&g_gpause)) plog("passthru: game %s", gz ? "paused" : "running");
    atomic_store(&g_gpause, gz);
    uint64_t robj = rq(OBJ_VA);
    if (!robj) {
        tl_lock();
        if (primary >= 0) plog("passthru: stream -1 (no radio)");
        primary = -1; robj_c = 0;
        publish();
        tl_unlock();
        return;
    }
    uint8_t on = 0; rd(robj + 0x1008, &on, 1);
    uint64_t cur = rq(robj + 0xF68);
    if (on != atomic_load(&g_on)) plog("passthru: radio %s, tuned 0x%lx", on ? "on" : "off", (unsigned long)cur);
    atomic_store(&g_on, on);
    // in a vehicle, any seat (game facts, game.c in_vehicle: +0x1007 bit 0 is the driver only; +0x1006 any
    // seat; [0xE0EBCE0] the player's current vehicle)
    uint8_t f2[2] = {0}; rd(robj + 0x1006, f2, 2);
    uint8_t iv = (f2[1] & 1) || (f2[0] & 1) || rq(0xE0EBCE0ull) != 0;
    if ((iv & 1) != atomic_load(&g_inveh)) plog("passthru: %s", iv & 1 ? "in a vehicle" : "on foot");
    atomic_store(&g_inveh, iv & 1);
    uint64_t only = atomic_load(&g_only), tuned = on ? cur : 0;
    // on foot with a parked car playing ours (pt_keep): it stays ours whatever the player's radio does
    int keep = atomic_load(&g_keep) && !(iv & 1);
    int pairs = !rd(robj + 0xA20, g_pairs, sizeof g_pairs);
    ft_add(F_RADIO, t0);
    uint64_t t1 = now_ns();
    if (pairs) extra_tracks(tuned);
    ft_add(F_TRACKS, t1);
    tl_lock();
    uint64_t ns = hv_station(station, only, on, cur, keep);   // (cur 0 = leaving the car: kept)
    int said = ns != station && ns, flush = g_tuned != tuned;
    station = ns; g_tuned = tuned; robj_c = robj;
    tl_unlock();
    if (said) plog("passthru: station 0x%lx%s", (unsigned long)ns, keep ? " (the parked car's)" : "");
    if (flush) haptics_flush();
    uint64_t t2 = now_ns();
    if (pairs) requests();
    ft_add(F_REQ, t2);
    uint64_t t3 = now_ns();
    { static int once; if (!once) { once = 1; speech_log(); } }
    speech_poll();
    tl_lock(); speech_scan(); tl_unlock();
    ft_add(F_SPEECH, t3);
    if (g_tuned && atomic_load(&g_tvmute) && now_ns() < g_orph_until) orphans();   // on request only: it reads the whole pool
    uint64_t t4 = now_ns();
    refresh_links();
    ft_add(F_LINKS, t4);
    uint64_t t5 = now_ns();
    tl_lock();
    uint64_t gst = on && cur && only && cur != only ? cur : 0;   // tuned to one of the game's stations
    if (gp < 0 || !gst || !T[gp].ring || T[gp].stn != gst) {     // (the station link: at once; owned_by: 0.1..0.25 s late)
        int ng = -1;
        for (int i = 0; gst && i < NT && ng < 0; i++) if (T[i].ring && T[i].ch == 2 && T[i].stn == gst) ng = i;
        if (ng != gp) plog("passthru: game station stream %d", ng);
        gp = ng;
    }
    int any = gp >= 0;                                  // (or only a mono one: talk without music)
    for (int i = 0; gst && !any && i < NT; i++) if (T[i].ring && T[i].stn == gst) any = 1;
    atomic_store(&g_game, any);
    // primary = a stereo stream of the target station (else a mono one: music mixed down), handover.h
    choose();
    publish();
    tl_unlock();
    ft_add(F_CHOOSE, t5);
}

static void fast(void) {   // 200x a second: a new stream (a new clip) found fast, fed from its first commit
    uint64_t t0 = now_ns();
    if (rd(robj_c + 0xA20, g_pairs, sizeof g_pairs)) return;
    requests();   // (the station's extra tracks: in the 10 Hz pass)
    ft_add(F_FREQ, t0);
    uint64_t t1 = now_ns();
    speech_poll();
    tl_lock(); speech_scan(); tl_unlock();
    ft_add(F_FSPEECH, t1);
    uint64_t t2 = now_ns();
    tl_lock(); choose(); publish(); tl_unlock();
    ft_add(F_FCHOOSE, t2);
}

static void dump(void) {   // ("streams": every stream, raw; on a copy of T, read without g_tl)
    static struct tgt S[NT];
    tl_lock();
    memcpy(S, T, sizeof S);
    int sprim = primary, sgp = gp; uint64_t sst = station;
    for (int i = 0; i < NT; i++) T[i].nr = T[i].rmin = T[i].rmax = T[i].nw = T[i].wmin = T[i].wmax = 0;
    tl_unlock();
    uint64_t robj = rq(OBJ_VA), cur = robj ? rq(robj + 0xF68) : 0;
    for (int i = 0; robj && i < 8; i++) {              // where a track object keeps its request (rec)
        uint64_t own = rq(robj + 0xA20 + 0x10ull * i), rec = rq(robj + 0xA28 + 0x10ull * i);
        if (!own || !rec) continue;
        static uint64_t o[0x80]; rd(own, o, sizeof o);
        char at[200]; int k = 0; at[0] = 0;
        for (int j = 0; j < 0x80 && k < 180; j++) if (o[j] == rec || o[j] == rq(rec + 0x48)) k += snprintf(at + k, sizeof at - k, " +%x%s", j * 8, o[j] == rec ? "=rec" : "=slot");
        plog("  radio %d: track %lx rec %lx slot %lx; in the track:%s", i, (unsigned long)own, (unsigned long)rec, (unsigned long)rq(rec + 0x48), at);
    }
    for (int i = 0; i < NT; i++) {                      // the playing objects of one stream: player, decoder (raw)
        if (!S[i].ring || S[i].ch != 2) continue;
        static uint64_t o[0x60];
        const char *nm[2] = {"player", "decoder"}; uint64_t ob[2] = {S[i].pl, S[i].d};
        for (int b2 = 0; b2 < 2; b2++) {
            rd(ob[b2], o, sizeof o);
            for (int j = 0; j < 0x60; j += 4)
                plog("  %d %s %lx +%03x: %016lx %016lx %016lx %016lx", i, nm[b2], (unsigned long)ob[b2], j * 8,
                     (unsigned long)o[j], (unsigned long)o[j + 1], (unsigned long)o[j + 2], (unsigned long)o[j + 3]);
        }
        break;
    }
    uint32_t nt = cur ? rdw(cur + 0x14) : 0; uint64_t ta = cur ? rq(cur + 0x18) : 0;
    for (uint32_t j = 0; ta && j < nt && j < 16; j++) {
        uint64_t tr = rq(ta + 8ull * j); static uint64_t o[0x80]; if (!tr) continue; rd(tr, o, sizeof o);
        plog("  track %u: %lx type %x state %u stn %lx  +200..: %lx %lx %lx %lx %lx %lx %lx %lx", j, (unsigned long)tr, rdw(tr + 0x90) & 0x1F, rdw(tr + 0x54),
             (unsigned long)o[0x78 / 8], (unsigned long)o[0x40], (unsigned long)o[0x41], (unsigned long)o[0x42], (unsigned long)o[0x43], (unsigned long)o[0x44], (unsigned long)o[0x45], (unsigned long)o[0x46], (unsigned long)o[0x47]);
    }
    plog("streams: tuned %lx, ours %lx, primary %d, game %d, tee %d", (unsigned long)cur, (unsigned long)sst, sprim, sgp, atomic_load(&g_tee));
    for (int i = 0; i < NT; i++) {
        struct tgt *g = &S[i];
        if (!g->ring) { plog("  %d: -", i); continue; }
        uint32_t r = rdw(g->hdr), w = rdw(g->hdr + 4), b = rdw(g->hdr + 8);
        double span = g->nr > 1 ? (g->rt1 - g->rt0) / 1e6 / (g->nr - 1) : 0;
        plog("  %d: owner +0x78 %lx, +0x90 type %x state %u", i, (unsigned long)rq(g->key[0] + 0x78), rdw(g->key[0] + 0x90) & 0x1F, rdw(g->key[0] + 0x54));
        plog("  %d: %s slot %d owner %lx (tuned %d ours %d) play %u write %u ahead %u B = %.1f ms (hdr+8 %u); "
             "play steps %u (%u..%u B, every %.2f ms), commits %u (%u..%u B)", i, g->ch == 2 ? "stereo" : "mono", g->sidx,
             (unsigned long)g->key[0], cur && owned_by(cur, g->key[0]), sst && owned_by(sst, g->key[0]), r, w,
             (w + g->size - r) % g->size, (w + g->size - r) % g->size / (g->ch * 2.0) / 48.0, b,
             g->nr, g->rmin, g->rmax, span, g->nw, g->wmin, g->wmax);
    }
}

// every 30 s: what the TV mute did, the loops' gaps, late replacements, the feed, where the time went, the kernel lock
static void heartbeat(uint64_t fl_max, uint32_t fl_slow) {
    struct { uint32_t n, late, bad, lead; uint8_t ch; } hid[NT];
    tl_lock();
    for (int i = 0; i < NT; i++) {
        hid[i].n = T[i].hid_n; hid[i].late = T[i].hid_late; hid[i].bad = T[i].hid_bad; hid[i].lead = T[i].lead_min; hid[i].ch = T[i].ch;
        T[i].hid_n = T[i].hid_late = T[i].hid_bad = T[i].lead_min = 0;
    }
    struct late_stats ls = g_late; late_reset(&g_late);
    uint32_t quiet = g_late_quiet;
    __typeof__(g_wt) wt = g_wt; memset(&g_wt, 0, sizeof g_wt);
    uint64_t miss = g_missing_pcm; g_missing_pcm = 0;
    int prim = primary;
    tl_unlock();
    uint64_t tlh = g_tl_hold_max; g_tl_hold_max = 0;
    for (int i = 0; i < NT; i++) if (hid[i].n || hid[i].bad)
        plog("passthru: TV mute, stream %d: %u chunks zeroed, %u late (the TV had begun them), %u skipped, least lead %.1f ms",
             i, hid[i].n, hid[i].late, hid[i].bad, hid[i].lead / (hid[i].ch * 2.0) / 48.0);
    plog("passthru: loop: longest gap %.1f ms, %u over 12 ms, pool reads %u (the writer); follower: longest gap %.1f ms, %u over 12 ms",
         wt.gap_max / 1e6, wt.slow, g_pool_n, fl_max / 1e6, fl_slow);
    g_pool_n = 0;
    char lead[40] = "none in time";
    if (ls.lead_min_ms >= 0) snprintf(lead, sizeof lead, "%.1f ms", ls.lead_min_ms);
    plog("passthru: late replacements %u (%.1f ms of the game's audio played), worst lead %s; never replaced %u (%.1f ms); "
         "%u chunks of ours, longest between two looks %.1f ms%s", ls.late, ls.late_ms, lead,
         ls.never, ls.never_ms, ls.chunks, ls.gap_max_ms, quiet ? " (some late lines left out)" : "");
    if (miss) plog("passthru: controller copy missing %.1f ms of PCM", miss / 48.0);
    plog("passthru: stream %d, %ld chunks, fed %.1f s, silence %.1f s, queued %.2f s%s", prim, g_commits,
         g_fed / 48000.0, g_under / 48000.0, pt_buffered() / 48000.0, atomic_load(&g_paused) ? ", paused" : "");
#define A_(k) (wt.n ? wt.sm[k] / 1e6 / wt.n : 0), wt.mx[k] / 1e6
#define F_(k) (g_ft.n[k] ? g_ft.sm[k] / 1e6 / g_ft.n[k] : 0), g_ft.mx[k] / 1e6
    plog("passthru: time per pass (avg / max ms): writer: waits %.2f/%.1f, mute %.2f/%.1f, commits %.2f/%.1f, tee %.2f/%.1f, mix %.2f/%.1f, %lu passes; "
         "10 Hz: radio %.2f/%.1f, tracks %.2f/%.1f, requests %.2f/%.1f, speech %.2f/%.1f, links %.2f/%.1f, choose %.2f/%.1f; "
         "fast: requests %.2f/%.1f, speech %.2f/%.1f, choose %.2f/%.1f; pool %.2f/%.1f, haptics %.2f/%.1f, log %.2f/%.1f; follower held the lock %.1f ms at most",
         A_(0), A_(1), A_(2), A_(3), A_(4), (unsigned long)wt.n,
         F_(F_RADIO), F_(F_TRACKS), F_(F_REQ), F_(F_SPEECH), F_(F_LINKS), F_(F_CHOOSE), F_(F_FREQ), F_(F_FSPEECH), F_(F_FCHOOSE),
         F_(F_POOL), F_(F_HAP), F_(F_LOG), tlh / 1e6);
#undef A_
#undef F_
    memset(&g_ft, 0, sizeof g_ft);
    static char kl[900]; static uint64_t kl_t;
    uint64_t kt = now_ns();
    kwrap_stats(kl, sizeof kl, "radio writer", kl_t ? (kt - kl_t) / 1e9 : 30);
    kl_t = kt;
    plog("passthru: kernel lock: %s", kl);
    plog("passthru: writer access through the page tables: %lu, the normal copy (not mapped): %lu", (unsigned long)g_phys_ok, (unsigned long)g_phys_fb);
}

#ifdef PT_TEST
static atomic_int g_hb_now;
void pt_test_heartbeat(void) { atomic_store(&g_hb_now, 1); }   // the 30 s lines now
struct late_stats pt_test_late(void) {                           // the counts so far (then from 0 again)
    pthread_mutex_lock(&g_tl);
    struct late_stats s = g_late; late_reset(&g_late);
    pthread_mutex_unlock(&g_tl);
    return s;
}
#define HB_NOW() atomic_exchange(&g_hb_now, 0)
#else
#define HB_NOW() 0
#endif
static void *follow(void *arg) {
    kwrap_name("radio follower");
    uint64_t last_fast = 0, last_res = 0, last_hb = now_ns(), prev = 0, fl_max = 0;
    uint32_t fl_slow = 0;
    for (;;) {
        uint64_t t = now_ns();
        if (prev) { uint64_t gap = t - prev; if (gap > fl_max) fl_max = gap; if (gap > 12000000ull) fl_slow++; }
        prev = t;
        TP(TP_FOLLOW);
        if (g_pool_want && robj_c) {   // (a finder waits for a fresher copy: the next slice, before it takes g_tl)
            uint64_t t0 = now_ns(), base = rq(POOL_VA);
            uint32_t cnt = rdw(POOL_VA + 8), stride = rdw(POOL_VA + 0xC);
            g_pool_want = 0;
            if (base && cnt <= 4096 && stride >= 0x80 && stride <= 0x300) pool_read(base, cnt, stride);
            ft_add(F_POOL, t0);
        }
        TP(TP_FOLLOW_READ);
        if (t - last_res > 100000000ull) { last_res = t; tenhz(); }         // 10x a second: follow the chain
        else if (robj_c && t - last_fast > 5000000ull) { last_fast = t; fast(); }
        if (atomic_exchange(&g_dump, 0) && g_log) dump();
        if ((t - last_hb > 30000000000ull || HB_NOW()) && g_log) { last_hb = t; heartbeat(fl_max, fl_slow); fl_max = 0; fl_slow = 0; }
        watch_tick(t);
        pc_write();
        uint64_t t1 = now_ns();
        hq_drain();
        ft_add(F_HAP, t1);
        { int kwrap_long(char *out, int n); static char kl[200]; if (kwrap_long(kl, sizeof kl)) plog("passthru: %s", kl); }
        TP(TP_FOLLOW_LOG);
        uint64_t t2 = now_ns();
        lq_drain();
        ft_add(F_LOG, t2);
        usleep(FOLLOW_US);
    }
    return arg;
}

int pt_start(pid_t pid, void (*log)(const char *fmt, ...)) {
    g_pid = pid; g_log = log;
    pthread_mutexattr_t a;   // (priority inheritance: the writer never waits behind the follower at its priority)
    pthread_mutexattr_init(&a);
    pthread_mutexattr_setprotocol(&a, PTHREAD_PRIO_INHERIT);
    if (pthread_mutex_init(&g_tl, &a)) pthread_mutex_init(&g_tl, NULL);
    pthread_mutexattr_destroy(&a);
    station = atomic_load(&g_only);   // ours from the start (on foot before any car)
    hv_init(&g_hv);
    late_reset(&g_late);
    pthread_t th;
    if (pthread_create(&g_fth, NULL, follow, NULL)) return -1;
    return pthread_create(&th, NULL, writer, NULL);
}
