// kwrap.c (from GTA6-FM-jellyfin, same author). Copyright (C) 2026 hadobedo. GPL-3.0-or-later (see LICENSE).
// The SDK's kernel read/write primitive is process-global and not thread-safe: two threads using it at once
// left the player stuck in the kernel (state LOCK, unkillable). Every kernel_* call the player makes is routed
// through one recursive mutex (linked with -Wl,--wrap=<fn>).
//
// Since every thread's game reads and writes queue on this one lock, it also keeps the numbers that say who held it
// and for how long (kwrap_stats, logged every 30 s by passthru), and it inherits priority: passthru's ring writer
// runs at a high priority, and a thread holding the lock when the writer wants it runs at the writer's priority until
// it lets go (else the game's own threads could keep that thread, and with it the writer, off the CPU).
#include <pthread.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <sys/types.h>

// libkernel_sys uses the primitive in its own start-up code, before main and before pthread is usable, so
// locking is off until main calls kwrap_enable() (the process is single-threaded until then).
static pthread_mutex_t g_km;
static volatile int g_on, g_pi;

// ---- who holds it (per named thread; the stats are approximate: plain counters, read without the lock) ----
#define KW_T 16
struct kw_thread { pthread_t th; const char *name; uint64_t hold_max, hold_sum, wait_max, wait_sum, calls, waits2; int wait_behind; };
static struct kw_thread g_kt[KW_T];
static volatile int g_ktn;
static volatile int g_owner = -1;   // the thread holding it (index), -1 none
static int g_last = -1;             // the last thread that let go of it (who a long wait was behind)
static int g_depth;                 // (recursive: under the lock)
static uint64_t g_t_acq;
// the last hold or wait over 100 ms (who, how long), for one log line at once (kwrap_long)
static volatile const char *g_lh_what; static volatile uint64_t g_lh_a, g_lh_n;   // the long hold's call
static const char *volatile g_lh_step;
const char *volatile kwrap_step;   // what the follower is doing (named in a long hold)
static const char *t_what; static uint64_t t_a, t_n;   // (the call in progress: set and read under the lock; no TLS in a payload)
static volatile int g_lh_who = -1, g_lw_who = -1, g_lw_behind = -1; static volatile uint64_t g_lh_ns, g_lw_ns; static volatile unsigned g_long_seq;
static uint64_t kw_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000000ull + t.tv_nsec; }
static int kw_find(pthread_t s) {
    int n = g_ktn;
    for (int i = 0; i < n; i++) if (pthread_equal(g_kt[i].th, s)) return i;
    return -1;
}
static int kw_self(void) {   // (under g_km: registration can't race)
    pthread_t s = pthread_self();
    int i = kw_find(s);
    if (i >= 0 || g_ktn >= KW_T) return i;
    i = g_ktn; g_kt[i].th = s; g_kt[i].name = NULL; g_kt[i].wait_behind = -1; g_ktn = i + 1;
    return i;
}
// the calling thread's name in kwrap_stats
void kwrap_name(const char *name) {
    if (!g_on) return;
    pthread_mutex_lock(&g_km);
    int i = kw_self();
    if (i >= 0) g_kt[i].name = name;
    pthread_mutex_unlock(&g_km);
}
const char *kwrap_thread_name(void) {   // (tests: who is calling)
    int i = kw_find(pthread_self());
    return i >= 0 && g_kt[i].name ? g_kt[i].name : "?";
}

void kwrap_enable(void) {
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    g_pi = !pthread_mutexattr_setprotocol(&a, PTHREAD_PRIO_INHERIT);
    if (pthread_mutex_init(&g_km, &a)) {   // (priority inheritance refused: a plain recursive lock, as before)
        g_pi = 0;
        pthread_mutexattr_destroy(&a);
        pthread_mutexattr_init(&a);
        pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
        pthread_mutex_init(&g_km, &a);
    }
    pthread_mutexattr_destroy(&a);
    g_on = 1;
    kwrap_name("main");
}

static void kw_lock(void) {
    uint64_t t0 = kw_ns();
    pthread_mutex_lock(&g_km);
    uint64_t t1 = kw_ns();
    int i = kw_self();
    if (g_depth++ == 0) { g_owner = i; g_t_acq = t1; }
    if (i >= 0) {
        struct kw_thread *k = &g_kt[i];
        uint64_t w = t1 - t0;
        k->calls++; k->wait_sum += w;
        if (w > 2000000ull) k->waits2++;
        if (w > k->wait_max) { k->wait_max = w; k->wait_behind = w > 100000ull ? g_last : -1; }
        if (w > 100000000ull) { g_lw_who = i; g_lw_ns = w; g_lw_behind = g_last; g_long_seq++; }
    }
}
static void kw_unlock(void) {
    if (--g_depth == 0) {
        int i = g_owner;
        uint64_t h = kw_ns() - g_t_acq;
        if (i >= 0) { g_kt[i].hold_sum += h; if (h > g_kt[i].hold_max) g_kt[i].hold_max = h; }
        if (h > 100000000ull) { g_lh_who = i; g_lh_ns = h; g_lh_what = t_what; g_lh_a = t_a; g_lh_n = t_n; g_lh_step = kwrap_step; g_long_seq++; }
        g_last = i; g_owner = -1;
    }
    pthread_mutex_unlock(&g_km);
}
#define LOCK   int on_ = g_on; if (on_) kw_lock()
#define CALL(w, a, n) do { if (g_depth == 1) { t_what = w; t_a = (uint64_t)(a); t_n = (uint64_t)(n); } } while (0)   // (the outermost call)
#define UNLOCK if (on_) kw_unlock()

int __real_kernel_copyin(const void *u, intptr_t k, size_t n);
int __real_kernel_copyout(intptr_t k, void *u, size_t n);
int __real_kernel_proc_copyin(pid_t p, const void *b, intptr_t a, size_t n);
int __real_kernel_proc_copyout(pid_t p, intptr_t a, void *b, size_t n);
uint64_t __real_kernel_getlong(intptr_t a);
intptr_t __real_kernel_get_proc(pid_t p);
int __real_kernel_get_vmem_protection(pid_t p, intptr_t a, size_t n);
int __real_kernel_set_vmem_protection(pid_t p, intptr_t a, size_t n, int prot);

int __wrap_kernel_copyin(const void *u, intptr_t k, size_t n) { LOCK; CALL("copyin", k, n); int r = __real_kernel_copyin(u, k, n); UNLOCK; return r; }
int __wrap_kernel_copyout(intptr_t k, void *u, size_t n) { LOCK; CALL("copyout", k, n); int r = __real_kernel_copyout(k, u, n); UNLOCK; return r; }
// Game memory in pieces that stay inside one 4 KB page on both sides (as FruitBasket's host, copy_bounds.h): given more,
// the SDK's copy can fall back to its pipe with whole game pages, which waits on a reader and runs past the buffer's
// end on its last page. A whole audio chunk in one call wrote past a decoder's ring into its decode jobs: GTA VI died
// in its decoder (rip 0xB8ACE9, audio samples in rax, FruitBasket#15), after a 524 ms stall in that call.
static size_t kw_piece(uint64_t a, uintptr_t l, size_t n) {
    size_t ra = 0x1000 - (a & 0xfff), la = 0x1000 - (l & 0xfff);
    return n < ra ? (n < la ? n : la) : (ra < la ? ra : la);
}
int __wrap_kernel_proc_copyin(pid_t p, const void *b, intptr_t a, size_t n) {
    LOCK; CALL("game write", a, n);
    int r = 0; const uint8_t *s = b;
    while (n && !r) { size_t c = kw_piece((uint64_t)a, (uintptr_t)s, n); r = __real_kernel_proc_copyin(p, s, a, c); a += c; s += c; n -= c; }
    UNLOCK; return r;
}
int __wrap_kernel_proc_copyout(pid_t p, intptr_t a, void *b, size_t n) {
    LOCK; CALL("game read", a, n);
    int r = 0; uint8_t *d = b;
    while (n && !r) { size_t c = kw_piece((uint64_t)a, (uintptr_t)d, n); r = __real_kernel_proc_copyout(p, a, d, c); a += c; d += c; n -= c; }
    UNLOCK; return r;
}
uint64_t __wrap_kernel_getlong(intptr_t a) { LOCK; CALL("getlong", a, 8); uint64_t r = __real_kernel_getlong(a); UNLOCK; return r; }
intptr_t __wrap_kernel_get_proc(pid_t p) { LOCK; CALL("get_proc", 0, 0); intptr_t r = __real_kernel_get_proc(p); UNLOCK; return r; }
int __wrap_kernel_get_vmem_protection(pid_t p, intptr_t a, size_t n) { LOCK; CALL("get_prot", a, n); int r = __real_kernel_get_vmem_protection(p, a, n); UNLOCK; return r; }
int __wrap_kernel_set_vmem_protection(pid_t p, intptr_t a, size_t n, int prot) { LOCK; CALL("set_prot", a, n); int r = __real_kernel_set_vmem_protection(p, a, n, prot); UNLOCK; return r; }

// A hold or a wait over 100 ms since the last call: 1 and a line in out (0: none).
int kwrap_long(char *out, int n) {
    static unsigned seen;
    unsigned s = g_long_seq;
    if (s == seen) return 0;
    seen = s;
    int nt = g_ktn;
#define KWN(x) ((x) >= 0 && (x) < nt && g_kt[x].name ? g_kt[x].name : (x) >= 0 ? "an unnamed thread" : "nobody")
    snprintf(out, n, "kernel lock: held %.0f ms by %s (%s %lx, %lu B; the follower last finished: %s); waited %.0f ms by %s (behind %s)", g_lh_ns / 1e6, KWN(g_lh_who),
             g_lh_what ? (const char *)g_lh_what : "a sequence", (unsigned long)g_lh_a, (unsigned long)g_lh_n, g_lh_step ? (const char *)g_lh_step : "-", g_lw_ns / 1e6, KWN(g_lw_who), KWN(g_lw_behind));
#undef KWN
    return 1;
}

// Held across a sequence of kernel calls that must not interleave with another thread's (spk/inject.c).
void kwrap_lock(void) { if (g_on) { kw_lock(); CALL(NULL, 0, 0); } }
void kwrap_unlock(void) { if (g_on) kw_unlock(); }

// One line: the thread named `who`'s longest wait for the lock (and who held it then), then every thread's calls a
// second, longest and total hold since the last call (secs ago); the counts start again.
void kwrap_stats(char *out, int n, const char *who, double secs) {
    int k = 0, nt = g_ktn;
    out[0] = 0;
    if (!g_on) { snprintf(out, n, "off"); return; }
    for (int i = 0; i < nt && k < n; i++) {
        struct kw_thread *t = &g_kt[i];
        if (!t->name || !who || strcmp(t->name, who)) continue;
        int b = t->wait_behind;
        k += snprintf(out + k, n - k, "%s waited up to %.1f ms (behind %s), %lu waits over 2 ms; ", who, t->wait_max / 1e6,
                      b >= 0 && b < nt && g_kt[b].name ? g_kt[b].name : b >= 0 ? "an unnamed thread" : "nobody", (unsigned long)t->waits2);
    }
    if (k < n) k += snprintf(out + k, n - k, "held (calls/s, longest, total ms):");
    for (int i = 0; i < nt && k < n; i++) {
        struct kw_thread *t = &g_kt[i];
        if (!t->calls) continue;
        k += snprintf(out + k, n - k, " %s %.0f/s %.1f %.0f,", t->name ? t->name : "?", secs > 0 ? t->calls / secs : 0.0, t->hold_max / 1e6, t->hold_sum / 1e6);
    }
    if (k >= n) k = n - 1;
    if (k > 0 && out[k - 1] == ',') out[--k] = 0;
    if (!g_pi && k < n) snprintf(out + k, n - k, " (no priority inheritance)");
    for (int i = 0; i < nt; i++) {
        struct kw_thread *t = &g_kt[i];
        t->hold_max = t->hold_sum = t->wait_max = t->wait_sum = t->calls = t->waits2 = 0; t->wait_behind = -1;
    }
}
