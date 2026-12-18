// The radio feed (src/radio/passthru.c, src/radio/kwrap.c, as built for the console) against a fake game, in real
// time: our station's stream (radio object -> request -> slot -> player -> decoder -> ring) with a decoder that
// commits 80 / 40 ms chunks whenever 64 ms or less is queued (radio-cut-1.log: ~142 ms ahead right after a commit)
// and a mixer that takes a 256-frame grain every 5.33 ms. The decoder's audio is a marker value, ours another, so the
// mixer knows exactly how much of the game's own audio played (a cut): the instrument's count must agree with it.
//
//   1. the old stall pattern (radio-cut-1.log: ~15 gaps over 12 ms a second, the longest 64..110 ms) and stalls of up
//      to 100 ms on the follower, slow kernel calls of other threads: no late replacement, none of the game's audio
//   2. the same stalls forced on the writer (the old single loop): late replacements, counted as the mixer heard them
//   3. one writer stall longer than the ring: lost track of, found again, ours again
//   4. the game makes the stream again (hadobedo/FruitBasket#15): its header unreadable for 530 ms, then it sits a second
//      before it plays: nothing of ours goes into its ring until it plays (writing into one being set up crashed GTA VI)
// Copyright (C) 2026 hadobedo. GPL-3.0-or-later (see LICENSE).
#define _GNU_SOURCE
#include <assert.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "../src/radio/passthru.h"
#include "../src/radio/late.h"
#include "../src/radio/game.h"

struct late_stats pt_test_late(void);
void pt_test_heartbeat(void);
const char *kwrap_thread_name(void);
void kwrap_enable(void);
void kwrap_name(const char *name);
int kernel_proc_copyout(pid_t pid, intptr_t addr, void *buf, size_t len);
int kernel_copyin(const void *u, intptr_t k, size_t n);
int kernel_copyout(intptr_t k, void *u, size_t n);
uint64_t kernel_getlong(intptr_t a);
intptr_t kernel_get_proc(pid_t p);
int kernel_get_vmem_protection(pid_t p, intptr_t a, size_t n);
int kernel_set_vmem_protection(pid_t p, intptr_t a, size_t n, int prot);

// ---- fake game memory ----
#define GLO_VA  0xE0D0000ull          // OBJ, POOL, SLOTS, PAUSE, RUN, the player's vehicle
#define GLO_N   0xB0000
#define SPT_VA  0xB1D4C00ull          // the radio speech table: empty
#define HEAP_VA 0x100000000ull
#define HEAP_N  0x100000
static uint8_t glo[GLO_N], spt[0x40], heap[HEAP_N];
static pthread_mutex_t gm = PTHREAD_MUTEX_INITIALIZER;   // the game's memory (its threads and our copies)
static uint8_t *at(uint64_t a, size_t n) {
    if (a >= GLO_VA && a + n <= GLO_VA + GLO_N) return glo + (a - GLO_VA);
    if (a >= SPT_VA && a + n <= SPT_VA + sizeof spt) return spt + (a - SPT_VA);
    if (a >= HEAP_VA && a + n <= HEAP_VA + HEAP_N) return heap + (a - HEAP_VA);
    return NULL;
}
static void put64(uint64_t a, uint64_t v) { memcpy(at(a, 8), &v, 8); }
static void put32(uint64_t a, uint32_t v) { memcpy(at(a, 4), &v, 4); }
static void put16(uint64_t a, uint16_t v) { memcpy(at(a, 2), &v, 2); }

#define ROBJ  (HEAP_VA + 0x0000)
#define STN   (HEAP_VA + 0x2000)
#define TRKS  (HEAP_VA + 0x2800)
#define TRK   (HEAP_VA + 0x3000)
#define REC   (HEAP_VA + 0x4000)
#define SLOTS (HEAP_VA + 0x10000)
#define POOL  (HEAP_VA + 0x20000)
#define HDR   (HEAP_VA + 0x28000)
#define DEC   (HEAP_VA + 0x30000)
#define RINGA (DEC + 0x200)
#define SIZE  30720u
#define SIDX  2
#define GAMEV 4660                      // the copied station's audio (the marker)
#define OURV  1000                      // ours

static void setup(void) {
    put64(0xE0EC6C0ull, ROBJ); put64(0xE179E00ull, SLOTS); put64(0xE133F80ull, POOL);
    put32(0xE133F88ull, 4); put32(0xE133F8Cull, 0x100);
    put32(0xE130E64ull, 0x100000);
    put64(ROBJ + 0xA20, TRK); put64(ROBJ + 0xA28, REC);    // pair 0: our station's track, its request
    put64(ROBJ + 0xF68, STN); heap[ROBJ - HEAP_VA + 0x1008] = 1; heap[ROBJ - HEAP_VA + 0x1006] = 1; heap[ROBJ - HEAP_VA + 0x1007] = 1;
    put32(STN + 0x14, 1); put64(STN + 0x18, TRKS); put64(STN + 0x20, TRK); put64(TRKS, TRK);
    put64(TRK + 0x78, STN); put64(TRK + 0x318, REC);
    put64(REC + 0x48, SLOTS + SIDX * 0x870ull);
    uint64_t pl = POOL + 0x100;
    put64(pl, 0xA795598ull); put64(pl + 0x60, DEC); put16(pl + 0x68, SIDX); put16(pl + 0x78, 2);
    put64(DEC + 0x100, RINGA); put32(DEC + 0x10C, SIZE); put32(DEC + 0x134, 1); put64(DEC + 0x138, HDR);
}

// ---- the kernel calls (linked with --wrap as on the console: callers reach kwrap.c's __wrap_*, and its __real_* these) ----
static atomic_int slow_kernel;          // 1: some of the follower's calls take 3 ms inside the lock
static atomic_int hdr_gone, setting_up; // scenario 4: the header unreadable; the stream being set up (it doesn't play)
static atomic_long setup_writes;        // our writes into its ring while it was being set up
static int hits(uint64_t a, size_t n, uint64_t lo, size_t len) { return a < lo + len && a + n > lo; }
static unsigned rnd(unsigned *s) { *s = *s * 1103515245u + 12345u; return *s >> 8; }
static void sleep_ms(double ms) { struct timespec t = { (time_t)(ms / 1000), (long)(fmod(ms, 1000) * 1e6) }; nanosleep(&t, NULL); }
static int one_page(uint64_t a, const void *l, size_t n) {   // (kwrap.c's pieces: never across a 4 KB page, either side)
    return !n || ((a & ~0xfffull) == ((a + n - 1) & ~0xfffull) && ((uintptr_t)l & ~(uintptr_t)0xfff) == (((uintptr_t)l + n - 1) & ~(uintptr_t)0xfff));
}
int kernel_proc_copyout(pid_t p, intptr_t a, void *b, size_t n) {
    (void)p;
    assert(one_page((uint64_t)a, b, n));
    if (atomic_load(&slow_kernel) && !strcmp(kwrap_thread_name(), "radio follower")) {
        static unsigned s = 7; if (rnd(&s) % 100 == 0) sleep_ms(3);   // (a big copy: the pool, a station's tracks)
    }
    if (atomic_load(&hdr_gone) && hits((uint64_t)a, n, HDR, 16)) return -1;
    pthread_mutex_lock(&gm);
    uint8_t *m = at((uint64_t)a, n);
    if (m) memcpy(b, m, n);
    pthread_mutex_unlock(&gm);
    return m ? 0 : -1;
}
int kernel_proc_copyin(pid_t p, const void *b, intptr_t a, size_t n) {
    (void)p;
    assert(one_page((uint64_t)a, b, n));
    if (atomic_load(&setting_up) && hits((uint64_t)a, n, RINGA, SIZE)) atomic_fetch_add(&setup_writes, 1);
    pthread_mutex_lock(&gm);
    uint8_t *m = at((uint64_t)a, n);
    if (m) memcpy(m, b, n);
    pthread_mutex_unlock(&gm);
    return m ? 0 : -1;
}
int kernel_copyin(const void *u, intptr_t k, size_t n) { (void)u; (void)k; (void)n; return -1; }
int kernel_copyout(intptr_t k, void *u, size_t n) { (void)k; (void)u; (void)n; return -1; }
uint64_t kernel_getlong(intptr_t a) { (void)a; return 0; }
intptr_t kernel_get_proc(pid_t p) { (void)p; return 0; }
int kernel_get_vmem_protection(pid_t p, intptr_t a, size_t n) { (void)p; (void)a; (void)n; return -1; }
int kernel_set_vmem_protection(pid_t p, intptr_t a, size_t n, int prot) { (void)p; (void)a; (void)n; (void)prot; return -1; }

// ---- what passthru.c needs from the rest of the payload ----
int game_mute_write(const uint64_t *list) { (void)list; return 0; }
int game_phys_rw(uint64_t a, void *v, size_t n, int w) { (void)a; (void)v; (void)n; (void)w; return -1; }   // (the normal copy)
int haptics_on(void) { return 1; }
int haptics_station(void) { return 0; }
void haptics_flush(void) {}
void haptics_feed(int path, const int16_t *pcm, long frames) { (void)path; (void)pcm; (void)frames; }
// HD Haptics' share, made on the follower: what it got, and how long after the writer handed it over
static atomic_long hap_frames, hap_wrong; static double hap_late_max;
static double mono_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
void haptics_feed_at(int path, const int16_t *pcm, long frames, double when) {
    if (path != 0 && path != 3) return;
    for (long i = 0; i < frames; i++) if (pcm[2 * i] == GAMEV) atomic_fetch_add(&hap_wrong, 1);
    atomic_fetch_add(&hap_frames, frames);
    if (path == 3) return;   // (when: the mixer's time, not the handover)
    double late = mono_s() - when;
    if (late > hap_late_max) hap_late_max = late;
}

// ---- stalls: the pattern of radio-cut-1.log's single loop (per 30 s: 300..530 gaps over 12 ms, the longest 64..110 ms)
enum { TP_WRITER, TP_FOLLOW, TP_FOLLOW_READ, TP_FOLLOW_LOG };
static atomic_int stall_writer, stall_follower;
static atomic_long stalls_long;         // stalls of 60 ms or more (so a run is known to have had them)
static _Atomic double commit_t;         // when the decoder last committed (s)
static atomic_int forced;               // writer stalls started right after a commit it hasn't seen (scenario 2)
static atomic_int stall_once_ms;        // scenario 3: one writer stall this long
static double mono_s(void);
static double stall_ms(unsigned *s) {
    unsigned r = rnd(s) % 1000;
    if (r < 6) return 60 + rnd(s) % 41;       // 0.6 %: 60..100 ms
    if (r < 40) return 12 + rnd(s) % 30;      // 3.4 %: 12..41 ms
    return 0;
}
void pt_test_point(int where) {
    static __thread unsigned s;
    if (!s) s = (unsigned)(uintptr_t)&s ^ 0x9e3779b9u;
    if (where == TP_WRITER && atomic_load(&stall_once_ms)) { sleep_ms(atomic_exchange(&stall_once_ms, 0)); return; }
    int on = where == TP_WRITER ? atomic_load(&stall_writer) : atomic_load(&stall_follower);
    if (!on) return;
    double ms = stall_ms(&s);
    // (the worst case, a few times for sure: the decoder committed while the writer was in its pass, then it stalls)
    if (where == TP_WRITER && mono_s() - atomic_load(&commit_t) < 0.0015 && atomic_load(&forced) < 5) { atomic_fetch_add(&forced, 1); ms = 100; }
    if (ms >= 60) atomic_fetch_add(&stalls_long, 1);
    if (ms > 0) sleep_ms(ms);
}

// ---- the game: decoder and mixer, real time ----
static atomic_int quit, armed;
static atomic_long game_frames, our_frames, other_frames, under_grains;
static uint16_t chunk_n;
static void *game(void *arg) {
    (void)arg;
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    const long grain_ns = 256 * 1000000000L / 48000;   // 5.33 ms
    unsigned k = 0;
    while (!atomic_load(&quit)) {
        pthread_mutex_lock(&gm);
        uint32_t *h = (uint32_t *)at(HDR, 16);
        uint8_t *ring = at(RINGA, SIZE);
        if (atomic_load(&setting_up)) ;                // (being made again: it doesn't play yet)
        else if (h[2] >= 1024) {                       // the mixer: one grain
            int16_t *s = (int16_t *)(ring + h[0]);
            for (int f = 0; f < 256; f++) {
                int v = s[2 * f];
                if (v == OURV || (v > 0 && v < OURV && s[2 * f + 1] == v)) { atomic_store(&armed, 1); atomic_fetch_add(&our_frames, 1); }
                else if (v == GAMEV) { if (atomic_load(&armed)) atomic_fetch_add(&game_frames, 1); }
                else atomic_fetch_add(&other_frames, 1);
            }
            h[0] = (h[0] + 1024) % SIZE; h[2] -= 1024;
        } else atomic_fetch_add(&under_grains, 1);
        if (h[2] <= 12288) {                           // the decoder: a chunk with 64 ms or less queued
            uint32_t n = (k++ & 1) ? 7680 : 15360;
            for (uint32_t i = 0; i < n; i += 2) { int16_t v = GAMEV; memcpy(ring + (h[1] + i) % SIZE, &v, 2); }
            h[1] = (h[1] + n) % SIZE; h[2] += n;       // (in the ring first, then committed: 0xB8AB13)
            chunk_n++;
            atomic_store(&commit_t, mono_s());
        }
        pthread_mutex_unlock(&gm);
        t.tv_nsec += grain_ns; if (t.tv_nsec >= 1000000000L) { t.tv_nsec -= 1000000000L; t.tv_sec++; }
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, NULL);
    }
    return NULL;
}
static void *producer(void *arg) {   // keeps ~0.8 s queued, as main.c
    (void)arg;
    static int16_t pcm[512 * 2];
    for (int i = 0; i < 1024; i++) pcm[i] = OURV;
    while (!atomic_load(&quit)) {
        while (pt_buffered() < 38400) pt_push(pcm, 512);
        sleep_ms(5);
    }
    return NULL;
}
// the controller copy (spk.c takes it the same way): frames back to back, all ours
static atomic_long tee_frames, tee_game;
static void *tee_reader(void *arg) {
    (void)arg;
    static int16_t b[4096 * 2];
    while (!atomic_load(&quit)) {
        double due; long n;
        while ((n = pt_tee_take(b, 4096, &due)) > 0) {
            for (long i = 0; i < n; i++) if (b[2 * i] == GAMEV) atomic_fetch_add(&tee_game, 1);
            atomic_fetch_add(&tee_frames, n);
        }
        sleep_ms(10);
    }
    return NULL;
}
// another thread of the payload reading the game: a 5 ms call now and then holds the kernel lock (the main loop's
// label, parked car and haptics reads)
static void *other_reader(void *arg) {
    (void)arg;
    kwrap_name("main");
    unsigned s = 3; uint8_t b[64];
    while (!atomic_load(&quit)) {
        kernel_proc_copyout(1, (intptr_t)ROBJ, b, sizeof b);
        if (atomic_load(&slow_kernel) && rnd(&s) % 50 == 0) {   // (inside the lock: what the writer can't avoid)
            void kwrap_lock(void), kwrap_unlock(void);
            kwrap_lock(); sleep_ms(5); kwrap_unlock();
        }
        sleep_ms(2);
    }
    return NULL;
}

// ---- the log ----
static pthread_mutex_t lm = PTHREAD_MUTEX_INITIALIZER;
static int late_lines, hb_late_lines, hb_time_lines, hb_kernel_lines, verbose;
static char hb_late[400], hb_kernel[900], hb_time[1400];
static void logf_(const char *fmt, ...) {
    char b[2048];
    va_list a; va_start(a, fmt); vsnprintf(b, sizeof b, fmt, a); va_end(a);
    pthread_mutex_lock(&lm);
    if (strstr(b, "passthru: late replacement, ")) late_lines++;
    if (strstr(b, "passthru: late replacements ")) { hb_late_lines++; snprintf(hb_late, sizeof hb_late, "%s", b); }
    if (strstr(b, "passthru: time per pass")) { hb_time_lines++; snprintf(hb_time, sizeof hb_time, "%s", b); }
    if (strstr(b, "passthru: kernel lock: ")) { hb_kernel_lines++; snprintf(hb_kernel, sizeof hb_kernel, "%s", b); }
    if (verbose || strstr(b, "late replacement")) printf("    log: %s\n", b);
    pthread_mutex_unlock(&lm);
}

static void reset_counts(void) {
    atomic_store(&game_frames, 0); atomic_store(&our_frames, 0); atomic_store(&other_frames, 0);
    atomic_store(&under_grains, 0); atomic_store(&stalls_long, 0);
    atomic_store(&tee_frames, 0); atomic_store(&tee_game, 0); atomic_store(&hap_frames, 0); atomic_store(&hap_wrong, 0); hap_late_max = 0;
    pt_test_late();
    pthread_mutex_lock(&lm); late_lines = 0; pthread_mutex_unlock(&lm);
}

int main(int argc, char **argv) {
    verbose = argc > 1 && !strcmp(argv[1], "-v");
    double secs = argc > 2 ? atof(argv[2]) : 6;
    setvbuf(stdout, NULL, _IOLBF, 0);
    setup();
    kwrap_enable();
    pthread_t g, p, o, tr;
    pthread_create(&g, NULL, game, NULL);
    pt_only(STN);
    assert(!pt_start(1, logf_));
    pthread_create(&p, NULL, producer, NULL);
    pthread_create(&o, NULL, other_reader, NULL);
    pt_tee(1);
    pthread_create(&tr, NULL, tee_reader, NULL);
    for (int i = 0; i < 300 && !atomic_load(&armed); i++) sleep_ms(10);   // (found, taken, filled)
    assert(atomic_load(&armed) && pt_active());
    sleep_ms(300);

    // 1. the follower stalls like the old loop did, up to 100 ms; slow kernel calls on other threads
    printf("passthru stalls: follower stalled (the old pattern, up to 100 ms), slow kernel calls elsewhere, %.0f s\n", secs);
    reset_counts();
    atomic_store(&slow_kernel, 1); atomic_store(&stall_follower, 1);
    sleep_ms(secs * 1000);
    atomic_store(&stall_follower, 0);
    struct late_stats a = pt_test_late();
    long gf = atomic_load(&game_frames), of = atomic_load(&our_frames);
    printf("  follower stalls of 60 ms or more: %ld; the mixer played %ld frames of ours, %ld of the game's (%.1f ms)\n",
           atomic_load(&stalls_long), of, gf, gf / 48.0);
    printf("  instrument: %u chunks, late %u (%.1f ms), never %u (%.1f ms), worst lead %.1f ms, longest between looks %.1f ms\n",
           a.chunks, a.late, a.late_ms, a.never, a.never_ms, a.lead_min_ms, a.gap_max_ms);
    assert(atomic_load(&stalls_long) >= 3);
    assert(gf == 0 && a.late == 0 && a.never == 0);
    assert(a.chunks >= (unsigned)(secs * 10) && a.lead_min_ms > 20);
    assert(of > secs * 48000 * 0.97);
    long tf = atomic_load(&tee_frames), hf = atomic_load(&hap_frames);
    printf("  controller copy: %ld frames (%ld of the game's); HD Haptics got %ld frames (%ld wrong), made up to %.0f ms after the writer handed them over\n",
           tf, atomic_load(&tee_game), hf, atomic_load(&hap_wrong), hap_late_max * 1000);
    assert(tf > secs * 48000 * 0.95 && atomic_load(&tee_game) == 0);
    assert(hf > secs * 48000 * 0.95 && atomic_load(&hap_wrong) == 0 && hap_late_max < 0.2);

    // the 30 s lines, on demand
    pt_test_heartbeat();
    for (int i = 0; i < 100 && !hb_kernel_lines; i++) sleep_ms(10);
    printf("  %s\n  %s\n  %s\n", hb_late, hb_time, hb_kernel);
    assert(hb_late_lines == 1 && hb_time_lines == 1 && hb_kernel_lines == 1);
    assert(strstr(hb_late, "late replacements 0 (0.0 ms of the game's audio played)"));
    assert(strstr(hb_kernel, "radio writer waited up to") && strstr(hb_kernel, "radio follower"));

    // 2. the same stalls on the writer (the old single loop): the instrument counts what the mixer heard
    printf("passthru stalls: writer stalled (the old pattern, forced), %.0f s\n", secs);
    atomic_store(&slow_kernel, 0);
    reset_counts();
    atomic_store(&stall_writer, 1);
    sleep_ms(secs * 1000);
    atomic_store(&stall_writer, 0);
    sleep_ms(200);   // (the last chunks out of the ring)
    struct late_stats b = pt_test_late();
    gf = atomic_load(&game_frames);
    double heard = gf / 48.0, counted = b.late_ms + b.never_ms;
    int lines; pthread_mutex_lock(&lm); lines = late_lines; pthread_mutex_unlock(&lm);
    printf("  writer stalls of 60 ms or more: %ld; the mixer played %.1f ms of the game's audio\n", atomic_load(&stalls_long), heard);
    printf("  instrument: %u chunks, late %u (%.1f ms), never %u (%.1f ms), worst lead %.1f ms, longest between looks %.1f ms; %d event lines\n",
           b.chunks, b.late, b.late_ms, b.never, b.never_ms, b.lead_min_ms, b.gap_max_ms, lines);
    assert(atomic_load(&stalls_long) >= 3 && atomic_load(&forced) == 5);
    assert(b.late >= 3 && heard > 0 && lines >= 1);
    assert(b.gap_max_ms >= 60);
    // (each event can be off by the grain the mixer took between the instrument's read and the write)
    assert(fabs(heard - counted) <= 5.4 * (b.late + b.never) + 1);

    // 3. one stall longer than the ring holds (160 ms): the stream is lost track of, counted as never replaced, found again
    printf("passthru stalls: one writer stall of 250 ms\n");
    reset_counts();
    atomic_store(&stall_once_ms, 250);
    sleep_ms(1000);
    struct late_stats c = pt_test_late();
    gf = atomic_load(&game_frames); heard = gf / 48.0; counted = c.late_ms + c.never_ms;
    printf("  the mixer played %.1f ms of the game's audio; instrument: late %u (%.1f ms), never %u (%.1f ms)\n", heard, c.late, c.late_ms, c.never, c.never_ms);
    assert(c.never == 1 && heard > 90 && fabs(heard - counted) <= 25);   // (250 ms less the 64..144 ms of ours queued)
    assert(atomic_load(&our_frames) > 0.6 * 48000 && pt_active());   // (and ours again after it)

    // 4. the game makes the stream again: header unreadable 530 ms, then a second before it plays
    printf("passthru stalls: the stream made again (header unreadable 530 ms, then 1 s before it plays)\n");
    reset_counts(); atomic_store(&setup_writes, 0);
    atomic_store(&setting_up, 1); atomic_store(&hdr_gone, 1);
    sleep_ms(530);
    atomic_store(&hdr_gone, 0);
    sleep_ms(1000);
    long sw = atomic_load(&setup_writes);
    atomic_store(&setting_up, 0);
    sleep_ms(1000);
    printf("  writes into its ring while it was set up: %ld; then %.2f s of ours played\n", sw, atomic_load(&our_frames) / 48000.0);
    assert(sw == 0);
    assert(atomic_load(&our_frames) > 0.5 * 48000 && pt_active());

    atomic_store(&quit, 1);
    pthread_join(g, NULL); pthread_join(p, NULL); pthread_join(o, NULL); pthread_join(tr, NULL);
    printf("passthru stalls: passed\n");
    return 0;
}
