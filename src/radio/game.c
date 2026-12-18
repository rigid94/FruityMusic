// game.c - FruityFish's view of GTA VI: the process, the radio object, tuning, the on-foot radio, the TV mute and
// what the phone shows of the game's stations. Our station on the wheel (its name, row, label, song line, picture and
// the wheel's buttons) is the SDK's station library (FruitBasket's fbstation.c), driven from main.c.
// Copyright (C) 2026 hadobedo. GPL-3.0-or-later (see LICENSE).
//
// Addresses are runtime VAs (image at 0x400000) of PPSA38500 v01.002.001. Every "(game fact: ...)" below
// was checked in the game code; NOTES.md lists the function and instructions for each.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/user.h>
#include <ps5/kernel.h>
#include "game.h"
#include <fbcode.h>
#include "cover.h"
#include "haptics.h"
#include "hapcave.h"
#include "../config.h"

#define GAME_TITLE   "PPSA38500"
#define GAME_COMM    "eboot.bin"

// radio object
#define RADIO_PTR    0xE0EC6C0ull   // (game fact: [RADIO_PTR] = radio object, e.g. 0xB12189)
#define R_UI_ROWS    0x8u           // (game fact: UI rows {u32 station hash, u32 text key, u64 icon key, u32}, 0x18 B)
#define R_UI_COUNT   0x10u          // (game fact: u16 number of UI rows, 0x6ECFE20)
#define R_LIST       0x40u          // (game fact: station pointer list, 256 slots up to +0x840, 0x6A9FC10)
#define R_COUNT      0x840u         // (game fact: u32 station count, 0x6A9FC09; 141 = all stations loaded)
#define R_WHEEL      0x964u         // (game fact: u32 stations on the wheel, sorted first in the list, 0x6A9FD4E)
#define WHEEL_MAX    256u           // wheel entries / UI rows we handle: the station list's 256 slots (the game has no lower cap: scratch/wheel-capacity-re.md)
#define R_CALLBACKS  0xD88u         // (game fact: callback list {u32 cap, u32 count, u64 entries} = holder +0xD78 +0x10)
#define R_TUNED      0xF68u         // (game fact: tuned station, 0 = none; our heap dump, no code site found)
#define R_ON         0x1008u        // (game fact: u8 radio active, set every frame at 0x6C8BDE)
#define ST_ASSET     0x368u         // (game fact: station +0x368 = asset; asset +8 = u32 name hash, 0x1241D57)
#define AS_HASH      0x8u

// wheel open
#define TIME_FLAGS   0xB1B71ACull   // (game fact: u16 time flags, rebuilt per frame in 0x152C790; bit 0x04 at 0x152D512)
#define CB_VTABLE    0xA6EE5A8ull   // (game fact: callback entry vtable, constructor 0x4CFC1E0)
#define SCRIPT_CTX   0xAFC28B8ull   // (game fact: 3 script context pointers, read at 0x14178CF)
#define DELEGATE_VT  0xA6AD150ull   // (game fact: delegate +8, set at 0x71EE4D6)
#define WHEEL_FN     0x0010A92Eu    // the radio wheel's station callback function (live probe, not a binary fact)

// text: a station name is a text object {vtable TEXT_VT, char *} found by its key in the text store
#define TEXT_VT      0xA7B7D20ull   // (game fact: vfunc +0x10 returns [obj+8]; vfunc +0 frees it, 0x8FCDBA0)
#define TX_SETS      0xEB6B2F8ull   // (game fact: text dictionary sets, lookup 0x236B340)
#define TX_ORDER     0xEB6B318ull   //   u64 search order (hi 32 = set index), count u32 at 0xEB6B314
#define TX_ORDER_N   0xEB6B314ull
#define TX_ID_BASE   0xEB6B208ull   //   handle = ((id - [BASE]) & 0x3FFFFF) | ([GEN] & 0x3F) << 22
#define TX_ID_GEN    0xEB6B20Cull
#define TX_POOL      0xEB6B238ull   // (game fact: store lookup 0x8FE9B30: pool, stride, count, loaded bitmap)
#define TX_STRIDE    0xEB6B240ull
#define TX_COUNT     0xEB6B244ull
#define TX_LOADED    0xEB6B258ull
// Our data in the game (phoned's data space, fb_data_alloc: one block per game run, by tag): the on-foot radio mailbox
// (+0x40, the wheel gate's flag at +0x7C), the on-foot mix policy (+0x80). (+0 and +0x100..0x280 held the song-line
// station and the label buffers before the station library: unused now.)
static uint64_t data_ptr(uint32_t off);

// wheel icon
#define ICON_BUCKETS 0xE779C10ull   // (game fact: icon map lookup 0x101E2A0)
#define ICON_COUNTS  0xE777C00ull
#define ICON_PAGES   0xE776C00ull
#define ICON_SLOTS   0xEB6F230ull   // (game fact: [ICON_SLOTS] + (u16 [obj + 6] << 4), 0x4ADE5E)
#define TEX_VTABLE   0xA798C50ull   // (game fact: texture constructor 0x1081BD0)
#define TEX_BC7      0x62
#define TEX_BC1      0x47           // (game fact: the streamed-in station icons not in BC7 report 0x47; 256x256 = 32,768 bytes)
#define TEX_BC1S     0x48
#define ICON_BYTES   65536

static game_log_fn L;
// attach steps to leave out (radio.txt skip=, for finding a crash): b song-line blank, l label, i picture (main.c),
// m TV mute, L the wheel icons' load, h the haptics hook
char g_skip[8];
static pid_t g_pid = -1;
static uint64_t g_radio, g_station;

static int rd(uint64_t a, void *v, size_t n) { return g_pid > 0 && a ? kernel_proc_copyout(g_pid, (intptr_t)a, v, n) : -1; }
static int wr(uint64_t a, const void *v, size_t n) { return g_pid > 0 && a ? kernel_proc_copyin(g_pid, v, (intptr_t)a, n) : -1; }
static uint64_t r64(uint64_t a) { uint64_t v = 0; return rd(a, &v, 8) ? 0 : v; }
static uint32_t r32(uint64_t a) { uint32_t v = 0; return rd(a, &v, 4) ? 0 : v; }
static uint16_t r16(uint64_t a) { uint16_t v = 0; return rd(a, &v, 2) ? 0 : v; }
static double now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + t.tv_nsec / 1e9; }

// code pages are execute-only: lift to +RW around the access, as the SDK's test_privileges sample does
// Code and read-only pages: written through the game's page tables (physical memory via the kernel's direct map), never
// by changing page protection: a protection change is per page, and other payloads' caves run from the same pages
// (a moment without X there kills the game). Same method as FruitBasket's host (prw).
static uint64_t g_dmap, g_cr3; static pid_t g_cr3_pid = -1;
static int cr3_of_game(void) {
    if (g_cr3_pid == g_pid && g_cr3) return 0;
    intptr_t proc = kernel_get_proc(g_pid); if (!proc || !KERNEL_OFFSET_VMSPACE_VM_PMAP) return -1;
    uint64_t vms = (uint64_t)kernel_getlong(proc + KERNEL_OFFSET_PROC_P_VMSPACE), d[2];
    if (!vms || kernel_copyout((intptr_t)(vms + KERNEL_OFFSET_VMSPACE_VM_PMAP + 32), d, sizeof d)) return -1;
    g_dmap = d[0] - d[1]; g_cr3 = d[1]; g_cr3_pid = g_pid;
    return 0;
}
static uint64_t v2p(uint64_t va, uint64_t *lim) {
    uint64_t e = g_cr3 & 0x000ffffffffff000ull;
    for (int sh = 39; sh >= 12; sh -= 9) {
        e = (uint64_t)kernel_getlong((intptr_t)(g_dmap + e + ((va >> sh) & 0x1ff) * 8));
        if (!(e & 1)) return (uint64_t)-1;
        if ((e & 0x80) || sh == 12) {
            e &= (1ull << 52) - (1ull << sh); e |= va & ((1ull << sh) - 1);
            if (lim) *lim = (e | ((1ull << sh) - 1)) + 1;
            return e;
        }
        e &= 0x000ffffffffff000ull;
    }
    return (uint64_t)-1;
}
static int code_rw(uint64_t a, void *v, size_t n, int write) {
    if (g_pid <= 0 || !a || cr3_of_game()) return -1;
    uint8_t *p = v;
    while (n) {
        uint64_t lim = 0, pa = v2p(a, &lim);
        if (pa == (uint64_t)-1 || lim <= pa) return -1;
        size_t c = (size_t)(lim - pa); if (c > n) c = n;
        if (write ? kernel_copyin(p, (intptr_t)(g_dmap + pa), c) : kernel_copyout((intptr_t)(g_dmap + pa), p, c)) return -1;
        a += c; p += c; n -= c;
    }
    return 0;
}

// Data the radio writer touches every pass (decoder headers and rings), through the page tables too, so the writer
// never goes through the SDK's cross-process copy and its pipe fallback (kwrap.c; FruitBasket#15).
int game_phys_rw(uint64_t a, void *v, size_t n, int write) { return code_rw(a, v, n, write); }

// ---- code and data space from phoned (FruitBasket 0.2+, fbcode.h) ----
// Code blocks come from phoned's pool (rel32 reach to near checked), never from fixed places in the eboot's padding;
// a new block holds ud2 (0f 0b). Code pages are execute-only: no cave reads data from a code block (data: data_ptr).
// Same tag, same address for the game's run (a restarted radio finds its caves). Asked again 10 s after a failure.
static uint64_t cave_at(int k, const char *tag, uint32_t len, uint64_t near) {
    static uint64_t at[8]; static pid_t pid[8]; static double fail_t[8];
    if (g_pid <= 0 || k < 0 || k >= 8) return 0;
    if (pid[k] == g_pid && at[k]) return at[k];
    if (pid[k] == g_pid && now_s() - fail_t[k] < 10) return 0;
    int st = 0; uint64_t a = fb_code_alloc(tag, len, near, &st);
    if (a && fb_game_pid() && fb_game_pid() != g_pid) { L("code space: %s: game changed", tag); return 0; }
    pid[k] = g_pid; at[k] = a;
    if (a) L("code space: %s at %llx (%u bytes)", tag, (unsigned long long)a, len);
    else { fail_t[k] = now_s(); L("code space: %s: %s", tag, fb_code_err(st)); }
    return a;
}
static uint64_t data_ptr(uint32_t off) {
    static uint64_t at; static pid_t pid = -1; static double fail_t;
    if (g_pid <= 0) return 0;
    if (pid == g_pid && at) return at + off;
    if (pid == g_pid && now_s() - fail_t < 10) return 0;
    int st = 0; uint64_t a = fb_data_alloc("fruitymusic.data", 0x280, &st);
    if (a && fb_game_pid() && fb_game_pid() != g_pid) { L("data space: game changed"); return 0; }
    pid = g_pid; at = a;
    if (a) L("data space: fruitymusic.data at %llx (0x280 bytes)", (unsigned long long)a);
    else { fail_t = now_s(); L("data space: %s", fb_code_err(st)); }
    return a ? a + off : 0;
}
static int blk_free(const uint8_t *b, size_t n) {   // a fresh block: ud2 (0f 0b) throughout (or zeros)
    int ud = 1, z = 1;
    for (size_t i = 0; i < n; i++) { if (b[i] != (i & 1 ? 0x0B : 0x0F)) ud = 0; if (b[i]) z = 0; }
    return ud || z;
}

// ---- the process ----
int sceKernelGetAppInfo(pid_t pid, void *info);
static int is_title(pid_t pid) {   // the title id is found by its shape (4 capitals, 5 digits): its offset in the info isn't fixed
    uint8_t info[0x100]; memset(info, 0, sizeof info);
    if (sceKernelGetAppInfo(pid, info)) return 0;
    for (size_t i = 0; i + 9 <= sizeof info; i++) {
        size_t k;
        for (k = 0; k < 9; k++) { uint8_t c = info[i + k]; if (k < 4 ? (c < 'A' || c > 'Z') : (c < '0' || c > '9')) break; }
        if (k == 9) return !memcmp(info + i, GAME_TITLE, 9);
    }
    return 0;
}

static pid_t find_game(void) {
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0 };
    size_t sz = 0;
    if (sysctl(mib, 4, NULL, &sz, NULL, 0)) return -1;
    sz += 16 * sizeof(struct kinfo_proc);
    uint8_t *buf = malloc(sz);
    if (!buf) return -1;
    pid_t found = -1;
    if (!sysctl(mib, 4, buf, &sz, NULL, 0)) {
        for (uint8_t *p = buf; p + sizeof(struct kinfo_proc) <= buf + sz; ) {
            struct kinfo_proc *k = (struct kinfo_proc *)p;
            if (k->ki_structsize <= 0) break;
            p += k->ki_structsize;
            if (k->ki_pid > 0 && !strncmp(k->ki_comm, GAME_COMM, sizeof GAME_COMM - 1) && is_title(k->ki_pid)) { found = k->ki_pid; break; }
        }
    }
    free(buf);
    return found;
}

int game_attach(game_log_fn log) {
    L = log;
    g_pid = find_game();
    g_radio = g_station = 0;
    if (g_pid < 0) return -1;
    L("game: %s pid %d", GAME_TITLE, (int)g_pid);
    return 0;
}
pid_t game_pid(void) { return g_pid; }
int game_alive(void) { return g_pid > 0 && find_game() == g_pid; }
double game_age(void) {   // seconds since the game process started (kinfo_proc ki_start), -1 if unknown
    if (g_pid <= 0) return -1;
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, (int)g_pid }; uint8_t b[8192]; size_t len = sizeof b;
    if (sysctl(mib, 4, b, &len, NULL, 0) || len < sizeof(struct kinfo_proc)) return -1;
    const struct kinfo_proc *k = (const struct kinfo_proc *)b; struct timeval now; gettimeofday(&now, NULL);
    return (double)(now.tv_sec - k->ki_start.tv_sec) + (now.tv_usec - k->ki_start.tv_usec) / 1e6;
}

int game_radio_ready(void) {
    uint64_t r = r64(RADIO_PTR);
    uint32_t n = r ? r32(r + R_COUNT) : 0;
    if (!r || n < 141 || n > 256) return 0;
    if (r != g_radio) L("game: radio object %llx, %u stations", (unsigned long long)r, n);
    g_radio = r;
    return 1;
}

// ---- our station: made and shown by the SDK's station library (fbstation.c, from main.c); its object here, for the
// tune, on-foot and pocket-radio code below ----
static uint64_t station_asset(uint64_t st) { return st ? r64(st + ST_ASSET) : 0; }
void game_station_set(uint64_t st) { g_station = st; }

int game_mute_hook(int on);
int game_haptics_hook(int on);
static void foot_unhook(void);
static void wheel_gate_out(void);
int game_car_power(int on);
static void parked_restore(void);
void game_restore(void) {   // on stop: what we changed in the game back (the station itself: fb_station_close)
    game_car_power(1);   // the vehicle's radio as the game had it
    parked_restore();    // a parked car's radio we kept on: off again, as the game wanted it when you got out
    game_mute_hook(0);
    game_haptics_hook(0);
    wheel_gate_out();
    foot_unhook();
}

// ---- the game's text (a station's name, a song's title and artist) ----
// Text lookup as 0x236B340 does it: search order list (last first) -> dictionary set -> dictionaries (last first)
// -> store lookup (0x8FE9B30): open-addressed table of 0x110-byte groups, 16 control bytes (hash & 0x7F; bit 7 set =
// empty 0x80 or deleted: the probe stops in that group) then 16 entries {u32 hash, u32, u64 text object};
// group = (hash >> 7) & (capacity - 1). A dictionary object is {u32 capacity, u64 groups at +8}.
static uint64_t text_dict(uint32_t handle, uint32_t *idx_out) {   // a loaded dictionary's object, else 0
    uint32_t idx = handle & 0x3FFFFF;
    if (idx == 0x3FFFFF || idx >= r32(TX_COUNT)) return 0;
    uint64_t bits = r64(TX_LOADED), pool = r64(TX_POOL);
    uint8_t b = 0;
    if (!bits || !pool || rd(bits + (idx >> 3), &b, 1) || !(b & (1u << (idx & 7)))) return 0;
    uint64_t p = r64(pool + (uint64_t)idx * r32(TX_STRIDE));
    p = p ? r64(p) : 0;
    if (idx_out) *idx_out = idx;
    return p;
}
static uint64_t dict_find(uint64_t p, uint32_t hash) {
    uint32_t cap = p ? r32(p) : 0;
    uint64_t groups = p ? r64(p + 8) : 0;
    if (!cap || !groups || (cap & (cap - 1)) || cap > 0x10000) return 0;
    for (uint32_t g = (hash >> 7) & (cap - 1), probes = 0; probes < cap; g = (g + 1) & (cap - 1), probes++) {
        uint8_t ctl[16];
        uint64_t gb = groups + (uint64_t)g * 0x110;
        if (rd(gb, ctl, 16)) return 0;
        int empty = 0;
        for (int s = 0; s < 16; s++) {
            if (ctl[s] & 0x80) empty = 1;
            if (ctl[s] == (hash & 0x7F) && r32(gb + 0x10 + s * 16) == hash) return r64(gb + 0x18 + s * 16);
        }
        if (empty) return 0;
    }
    return 0;
}
// the text object of key hash (and the dictionary it is in: object, pool index), else 0
static uint64_t text_find_ex(uint32_t hash, uint64_t *dict, uint32_t *didx) {
    uint32_t n = r32(TX_ORDER_N), base = r32(TX_ID_BASE), gen = (r32(TX_ID_GEN) & 0x3F) << 22;
    uint64_t order = r64(TX_ORDER), sets = r64(TX_SETS);
    if (!order || !sets || n > 256) return 0;
    for (uint32_t i = n; i-- > 0; ) {
        uint64_t set = r64(sets + (r64(order + i * 8ull) >> 32) * 8);
        uint32_t m = set ? r32(set + 4) : 0;
        uint64_t arr = set ? r64(set + 8) : 0;
        if (!arr || m > 4096) continue;
        for (uint32_t k = m; k-- > 0; ) {
            uint32_t id = r32(arr + k * 8ull + 4), idx = 0;
            if (!(~id & 0xFFFFFFF)) id = 0xFFFFFFF;
            uint64_t D = text_dict(((id - base) & 0x3FFFFF) | gen, &idx), o = dict_find(D, hash);
            if (o) { if (dict) *dict = D; if (didx) *didx = idx; return o; }
        }
    }
    return 0;
}
static uint64_t text_find(uint32_t hash) { return text_find_ex(hash, NULL, NULL); }

// ---- wheel open ----
// (game fact: a script function handle h is valid with bit 31 set; bits 28..30 = heap id (u32 at context +0x17E8,
//  0x36DB8A0), bits 0..3 = table, bits 4..19 = slot. Table t at context +0x15A0 + t * 0x40: +8 u64 base, +0x10 u32
//  capacity, +0x14 u32 stride; slot value masked to 56 bits = the delegate (0x137D8AC). Delegate +8 = DELEGATE_VT,
//  +0x10 = 0, +0x18 = function reference (0x71EE4CF).)
static uint32_t script_function(uint32_t h) {
    if (!(h & 0x80000000u)) return 0;
    uint64_t ctx[3];
    if (rd(SCRIPT_CTX, ctx, sizeof ctx)) return 0;
    uint32_t heap = (h >> 28) & 7, table = h & 0xF, slot = (h >> 4) & 0xFFFF;
    for (int i = 0; i < 3; i++) {
        if (!ctx[i] || r32(ctx[i] + 0x17E8) != heap) continue;
        struct { uint64_t base; uint32_t cap, stride; } t;
        if (rd(ctx[i] + 0x15A8 + table * 0x40ull, &t, sizeof t) || !t.base || t.stride != 8 || slot >= t.cap) return 0;
        uint64_t d = r64(t.base + slot * 8ull) & 0x00FFFFFFFFFFFFFFull, del[4];
        if (!d || rd(d, del, sizeof del) || del[1] != DELEGATE_VT || del[2]) return 0;
        return (uint32_t)del[3];
    }
    return 0;
}
// (game fact: callback entry = {u64 vtable CB_VTABLE, +8 i32 kind, +0xC u32 thread id, +0x10 u32 function handle,
//  +0x14 u32 id from a global counter}, 0x4CFC3D5..0x4CFC3FB)
static volatile int g_wheel_seen;        // radio_wheel_open's last answer (the main thread asks 20x a second)
static int radio_wheel_open_(void);
static volatile double g_wheel_t;        // last time radio_wheel_open said open
static int radio_wheel_open(void) { int o = radio_wheel_open_(); if (o) g_wheel_t = now_s(); g_wheel_seen = o; return o; }
static int wheel_recent(void) { return g_wheel_seen || now_s() - g_wheel_t < 2.0; }   // (the open check flickers closed
                                                                                     //  for a moment while it is open)
static int radio_wheel_open_(void) {
    static uint32_t known_id;                // the wheel callback's id, once resolved (saves the handle walk)
    uint8_t tf[2];
    static int said;                         // (a few lines on why it reads closed right after open: the flicker)
    if (rd(TIME_FLAGS, tf, 2) || !(tf[0] & 0x04) || tf[1]) {
        if (known_id && said < 20) { said++; L("wheel: reads closed (time flags %02x %02x)", tf[0], tf[1]); }
        known_id = 0; return 0;
    }
    struct { uint32_t cap, count; uint64_t arr; } cb;
    uint64_t ent[16];
    if (rd(g_radio + R_CALLBACKS, &cb, sizeof cb) || !cb.count || cb.count > 16 || cb.count > cb.cap || !cb.arr ||
        rd(cb.arr, ent, 8ull * cb.count)) return 0;
    for (uint32_t i = 0; i < cb.count; i++) {
        struct { uint64_t vt; int32_t kind; uint32_t thread, fn, id; } e;
        if (!ent[i] || rd(ent[i], &e, sizeof e) || e.vt != CB_VTABLE || e.kind != 1 || !e.id) continue;
        if (e.id == known_id) return 1;
        if (script_function(e.fn) == WHEEL_FN) { known_id = e.id; return 1; }
    }
    return 0;
}
int game_wheel_open(void) { if (!g_radio) return 0; radio_wheel_open(); return wheel_recent(); }

// ---- wheel icon ----
// (game fact, 0x101E2A0: bucket [ICON_BUCKETS + (key & 0xFFF) * 8], u16 count [ICON_COUNTS + (key & 0xFFF) * 2],
// sorted u64 entries whose low 41 bits == key >> 23; object = [[ICON_PAGES + bits 41..48 * 8]] + bits 49..63 * 8;
// texture = [[ICON_SLOTS] + (u16 [object + 6] << 4)]; texture u16 width / height at +0x38 / +0x3A, u8 format at
// +0x3F, pixel memory at +0x18.) The UI row's icon key is row +8.
static uint64_t icon_obj(uint64_t key) {   // an icon's catalog record (u16 +6: its slot, 0 = not loaded), else 0
    if (!key) return 0;
    uint32_t b = (uint32_t)(key & 0xFFF);
    uint64_t bucket = r64(ICON_BUCKETS + b * 8ull), ent = 0;
    uint16_t cnt = r16(ICON_COUNTS + b * 2ull);
    for (uint16_t i = 0; bucket && i < cnt && i < 512 && !ent; i++) {
        uint64_t e = r64(bucket + i * 8ull);
        if ((e & ((1ull << 41) - 1)) == key >> 23) ent = e;
    }
    if (!ent) return 0;
    uint64_t page = r64(ICON_PAGES + ((ent >> 41) & 0xFF) * 8);
    return page ? r64(page) + (ent >> 49) * 8 : 0;
}
static uint64_t icon_texture_f(uint64_t key, uint8_t *fmt_out);
static uint64_t icon_texture(uint64_t key) { uint8_t f = 0; uint64_t t = icon_texture_f(key, &f); return f == TEX_BC7 ? t : 0; }
// a 256x256 icon texture by its key (BC7, or BC1: some stations' icons are), else 0
static uint64_t icon_texture_f(uint64_t key, uint8_t *fmt_out) {
    if (!key) return 0;
    uint32_t b = (uint32_t)(key & 0xFFF);
    uint64_t bucket = r64(ICON_BUCKETS + b * 8ull), ent = 0;
    uint16_t cnt = r16(ICON_COUNTS + b * 2ull);
    for (uint16_t i = 0; bucket && i < cnt && i < 512 && !ent; i++) {
        uint64_t e = r64(bucket + i * 8ull);
        if ((e & ((1ull << 41) - 1)) == key >> 23) ent = e;
    }
    if (!ent) return 0;
    uint64_t page = r64(ICON_PAGES + ((ent >> 41) & 0xFF) * 8), obj = page ? r64(page) + (ent >> 49) * 8 : 0;
    uint64_t slots = r64(ICON_SLOTS);
    if (!obj || !slots) return 0;
    uint16_t slot = r16(obj + 6);   // 0: the icon isn't loaded (slots[0] is the free list's marker: it held another
    if (!slot) return 0;            // texture, FruitBasket's phone icon, which got our cover, 2026-12-10)
    uint64_t tex = r64(slots + ((uint64_t)slot << 4));
    uint16_t wh[2] = { 0, 0 }; uint8_t fmt = 0;
    if (!tex || r64(tex) != TEX_VTABLE || rd(tex + 0x38, wh, 4) || rd(tex + 0x3F, &fmt, 1) ||
        wh[0] != 256 || wh[1] != 256 || (fmt != TEX_BC7 && fmt != TEX_BC1 && fmt != TEX_BC1S)) return 0;
    *fmt_out = fmt;
    return tex;
}
static uint64_t station_texture_f(uint64_t st, uint8_t *fmt) {     // a station's wheel icon (its UI row by the asset's name hash)
    uint32_t h = r32(station_asset(st) + AS_HASH);
    uint64_t rows = g_radio ? r64(g_radio + R_UI_ROWS) : 0;
    uint16_t c = g_radio ? r16(g_radio + R_UI_COUNT) : 0;
    for (uint16_t i = 0; h && rows && i < c && i < 256; i++)
        if (r32(rows + i * 0x18ull) == h) return icon_texture_f(r64(rows + i * 0x18ull + 8), fmt);
    return 0;
}
// a station's icon as BC7 (ours is a BC7 texture): BC1 converted (cover.c). 0 ok, -1 not loaded
static int station_icon(uint64_t st, uint8_t *out) {
    uint8_t f = 0; uint64_t tx = station_texture_f(st, &f), px = tx ? r64(tx + 0x18) : 0;
    if (!px) return -1;
    if (f == TEX_BC7) return rd(px, out, ICON_BYTES) ? -1 : 0;
    static uint8_t bc1[ICON_BYTES / 2];
    if (rd(px, bc1, sizeof bc1)) return -1;
    cover_bc1_to_bc7(bc1, out);
    return 0;
}

// Station icons: the game keeps only some loaded (the radio wheel loads them all while it is open). Each one seen
// loaded is saved as DATA_DIR/icons/<asset name hash>.bc7 (the console's own copy of the game's texture) for later.
static int icon_cache_load(uint32_t h, uint8_t *out) {
    char p[96]; snprintf(p, sizeof p, DATA_DIR "/icons/%08x.bc7", h);
    FILE *f = h ? fopen(p, "rb") : NULL; if (!f) return -1;
    size_t n = fread(out, 1, ICON_BYTES, f); fclose(f);
    return n == ICON_BYTES ? 0 : -1;
}
void game_icon_cache_tick(void) {          // ~1 s: save the wheel stations' loaded icons not saved yet
    static uint32_t saved[WHEEL_MAX]; static int nsaved, dir_ok; static double last;
    double t = now_s(); if (t - last < 2.0) return; last = t;
    uint32_t w = g_radio ? r32(g_radio + R_WHEEL) : 0; static uint64_t st[WHEEL_MAX]; static uint8_t buf[ICON_BYTES];
    if (w < 1 || w > WHEEL_MAX || rd(g_radio + R_LIST, st, w * 8ull)) return;
    for (uint32_t i = 0; i < w; i++) {
        if (!st[i] || st[i] == g_station) continue;
        uint32_t h = r32(station_asset(st[i]) + AS_HASH); int k;
        for (k = 0; k < nsaved && saved[k] != h; k++) {}
        if (!h || k < nsaved) continue;
        char p[96]; snprintf(p, sizeof p, DATA_DIR "/icons/%08x.bc7", h);
        FILE *f = fopen(p, "rb"); if (f) { fclose(f); if (nsaved < (int)WHEEL_MAX) saved[nsaved++] = h; continue; }
        if (station_icon(st[i], buf)) continue;
        if (!dir_ok) { mkdir(DATA_DIR "/icons", 0777); dir_ok = 1; }
        if (!(f = fopen(p, "wb"))) continue;
        size_t n = fwrite(buf, 1, ICON_BYTES, f); fclose(f);
        if (n == ICON_BYTES) { if (nsaved < (int)WHEEL_MAX) saved[nsaved++] = h; L("icon: saved station %08x's icon", h); } else remove(p);
    }
}
// a game station's wheel art as BC7 (pocket radio: the phone's art): 0 its live icon, 1 the saved copy, -1 none
int game_station_art(uint64_t st, uint8_t *out) {
    if (!st || !g_radio) return -1;
    if (!station_icon(st, out)) return 0;
    return icon_cache_load(r32(station_asset(st) + AS_HASH), out) ? -1 : 1;
}

// ---- a station's name and its current song (the phone's "pocket radio") ----
// Song text as the game's natives build it (0x6ED3E37 / 0x6ED6877): the station's current track object (TRACK_FN's
// walk: station +0x14 count, +0x18 array, last first; type +0x90 & 0x1F == 1, state +0x54), its text markers
// {u32 ms, u32 id} (count +0xBC, array +0xC0): the last one at or before the play time; texts "<id>S" (title) and
// "<id>A" (artist), keyed by the game's lowercase one-at-a-time hash.
static uint32_t atstr_hash(const char *s) {
    uint32_t h = 0;
    for (; *s; s++) { unsigned char c = (unsigned char)*s; if (c >= 'A' && c <= 'Z') c += 32; if (c == '\\') c = '/';
                      h += c; h += h << 10; h ^= h >> 6; }
    h += h << 3; h ^= h >> 11; h += h << 15;
    return h;
}
static int text_str(uint32_t key, char *out, size_t n) {
    out[0] = 0;
    uint64_t o = key ? text_find(key) : 0, vt = 0, str = 0;
    if (!o || rd(o, &vt, 8) || vt != TEXT_VT || rd(o + 8, &str, 8) || !str) return -1;
    if (rd(str, out, n - 1)) { out[0] = 0; return -1; }
    out[n - 1] = 0;
    return 0;
}
uint64_t game_tuned(void) { return g_radio ? r64(g_radio + R_TUNED) : 0; }
static uint64_t station_track(uint64_t st) {
    uint32_t n = r32(st + 0x14);
    uint64_t arr = r64(st + 0x18);
    if (!arr || n > 64) return 0;
    for (uint32_t i = n; i-- > 0; ) {
        uint64_t t = r64(arr + i * 8ull);
        if (!t || (r32(t + 0x90) & 0x1F) != 1) continue;
        uint32_t s = r32(t + 0x54);
        uint8_t live = 0; rd(t + 0x62, &live, 1);
        if (s == 5 || (s >= 2 && s <= 4 && live)) return t;
    }
    return 0;
}
int game_station_name(uint64_t st, char *name, size_t n) {
    name[0] = 0;
    uint32_t h = r32(station_asset(st) + AS_HASH);
    uint64_t rows = g_radio ? r64(g_radio + R_UI_ROWS) : 0;
    uint16_t c = g_radio ? r16(g_radio + R_UI_COUNT) : 0;
    for (uint16_t i = 0; h && rows && i < c && i < 256; i++)
        if (r32(rows + i * 0x18ull) == h) return text_str(r32(rows + i * 0x18ull + 4), name, n);
    return -1;
}
void game_track_diag(void) {
    uint64_t st = game_tuned();
    char nm[64];
    game_station_name(st, nm, sizeof nm);
    L("trackinfo: tuned %llx \"%s\", %u tracks", (unsigned long long)st, nm, st ? r32(st + 0x14) : 0);
    uint64_t arr = st ? r64(st + 0x18) : 0;
    for (uint32_t i = 0; arr && i < r32(st + 0x14) && i < 16; i++) {
        uint64_t t = r64(arr + i * 8ull);
        if (!t) continue;
        double d[4]; rd(t + 0x70, d, sizeof d);
        uint8_t live = 0; rd(t + 0x62, &live, 1);
        uint64_t vt = r64(t), as = r64(t + 0x2F8);
        L("  %u: %llx vt %llx (+0x90 %llx) type %x state %u live %u asset %llx hash %08x  70 %.3f 78 %llx 80 %.3f 88 %.3f markers %u",
          i, (unsigned long long)t, (unsigned long long)vt, (unsigned long long)r64(vt + 0x90), r32(t + 0x90) & 0x1F, r32(t + 0x54),
          live, (unsigned long long)as, r32(as + 8), d[0], (unsigned long long)r64(t + 0x78), d[2], d[3], r32(t + 0xBC));
        uint64_t m = r64(t + 0xC0);
        for (uint32_t k = 0; m && k < r32(t + 0xBC) && k < 6; k++) {
            uint32_t e[2]; rd(m + k * 8ull, e, 8);
            char key[16], ti[96], ar[96];
            snprintf(key, sizeof key, "%uS", e[1]); text_str(atstr_hash(key), ti, sizeof ti);
            snprintf(key, sizeof key, "%uA", e[1]); text_str(atstr_hash(key), ar, sizeof ar);
            L("     marker %u: %u ms id %u \"%s\" / \"%s\"", k, e[0], e[1], ti, ar);
        }
    }
    uint64_t cur = st ? station_track(st) : 0;
    L("trackinfo: current track %llx", (unsigned long long)cur);
}

// The tuned game station now (not ours; radio on): its name, song title / artist (cached: a text lookup reads ~60 KB
// of the game's memory), elapsed and length of the song in ms. 0 ok, -1 none.
// Play time as the track's vfunc +0x90 (0x135FB60): max(0, clock - start + offset) s, start +0x80 (< 0: not
// started), offset +0x88, clock = [CLOCKS] + i * 0x468 + 0x45A8 for i = u16 [[track +0x78] +8] (valid while +0x4A08 == 1).
#define CLOCKS 0xEBBB860ull
static double track_secs(uint64_t t) {
    double st = 0, off = 0, clk = 0;
    rd(t + 0x80, &st, 8); rd(t + 0x88, &off, 8);
    if (st < 0) return off;
    uint16_t i = r16(r64(t + 0x78) + 8);
    uint64_t c = r64(CLOCKS);
    uint8_t ok = 0;
    if (!c || i > 0xCC || rd(c + i * 0x468ull + 0x4A08, &ok, 1) || ok != 1 || rd(c + i * 0x468ull + 0x45A8, &clk, 8)) return off;
    double s = clk - st + off;
    return s > 0 ? s : 0;
}
int game_station_now(char *station, size_t sn, char *title, size_t tn, char *artist, size_t an, int *el_ms, int *len_ms) {
    static uint64_t c_st; static char c_name[64];
    static uint32_t c_id; static char c_ti[128], c_ar[128];
    uint8_t on = 0;
    uint64_t st = game_tuned();
    if (!g_radio || rd(g_radio + R_ON, &on, 1) || !on || !st || st == g_station) return -1;
    if (st != c_st) { c_st = st; game_station_name(st, c_name, sizeof c_name); c_id = 0; c_ti[0] = c_ar[0] = 0; }
    uint64_t t = station_track(st);
    if (!t) {                                       // between two tracks: the station, its last song, no time
        snprintf(station, sn, "%s", c_name); snprintf(title, tn, "%s", c_ti); snprintf(artist, an, "%s", c_ar);
        *el_ms = -1; *len_ms = -1; return 0;
    }
    uint32_t n = r32(t + 0xBC), ms = (uint32_t)(track_secs(t) * 1000.0), id = 1, from = 0, to = 0;
    uint64_t m = r64(t + 0xC0);
    if (n > 512) n = 0;
    for (uint32_t k = 0; m && k < n; k++) {         // the last marker at or before the play time (as 0x6ED3F74)
        uint32_t e[2];
        if (rd(m + k * 8ull, e, 8)) break;
        if (e[0] > ms) { to = e[0]; break; }
        id = e[1]; from = e[0];
    }
    if (id != c_id) {
        char key[16];
        c_id = id;
        snprintf(key, sizeof key, "%uS", id); text_str(atstr_hash(key), c_ti, sizeof c_ti);
        snprintf(key, sizeof key, "%uA", id); text_str(atstr_hash(key), c_ar, sizeof c_ar);
    }
    snprintf(station, sn, "%s", c_name);
    snprintf(title, tn, "%s", c_ti);
    snprintf(artist, an, "%s", c_ar);
    *el_ms = (int)(ms - from);
    *len_ms = to > from ? (int)(to - from) : -1;
    return 0;
}

// ---- TV mute: the stream decoder's Read wrapped ----
// The mixer takes a stream's audio through the decoder's Read (vtable 0xA7959A0 +0x50 = 0x8790A20: copies samples
// from the ring at the play position, returns the count; Advance at +0x58 then moves the play position). The vtable
// slot goes to a cave that calls Read, then zeros what it copied when the decoder is one of its immediates: the
// TV gets silence, the ring keeps the audio (the controller's copy reads it). One 8-byte write puts it in or out.
#define DEC_VT_READ  0xA7959F0ull   // (game fact: decoder vtable 0xA7959A0 +0x50, the only reference to Read)
#define DEC_READ     0x8790A20ull
#define MUTE_ROOM    0xD0u          // the cave's block (phoned's code space). Code pages are execute-only: the cave must never READ from here
#define MUTE_CAVE    cave_at(1, "fruitymusic.mute", MUTE_ROOM, DEC_READ)
#define OLD_MUTE_CAVE 0x936B780ull  // (older builds: page padding after the code segment)
#define MUTE_N       GAME_MUTE_DECODERS // (a list kept in this padding faulted the game, SYSTEM_XO_VIOLATION, 2026-12-10):
                                    // the muted decoders are immediates in the cave's own instructions, rewritten in place
// cave: push rbx/r12/r13; rbx = this; r12 = out; call Read; count <= 0: out; then per decoder "mov rcx, imm64; cmp rcx,
// rbx; je Z" (10 x 15 bytes, Z in the middle so every je is rel8); Z zeros 2 x count bytes of out; pop; ret
static uint8_t  g_mc[MUTE_ROOM]; static unsigned g_mc_n, g_mc_imm[MUTE_N];
static void mute_build(void) {
    uint8_t *c = g_mc; unsigned n = 0, jz[MUTE_N], jle, jskip, jout, z, c2, out;
#define B(...) do { const uint8_t t_[] = { __VA_ARGS__ }; memcpy(c + n, t_, sizeof t_); n += sizeof t_; } while (0)
    memset(g_mc, 0, sizeof g_mc);
    B(0x53, 0x41, 0x54, 0x41, 0x55, 0x48, 0x89, 0xFB, 0x49, 0x89, 0xF4);           // push rbx, r12, r13; rbx = rdi; r12 = rsi
    B(0xE8, 0, 0, 0, 0); { int32_t r = (int32_t)(DEC_READ - (MUTE_CAVE + n)); memcpy(c + n - 4, &r, 4); }   // call Read
    B(0x85, 0xC0, 0x0F, 0x8E, 0, 0, 0, 0); jle = n;                                // test eax, eax; jle out (rel32)
    for (int i = 0; i < MUTE_N; i++) {
        if (i == MUTE_N / 2) {
            B(0xEB, 0); jskip = n;                                                 // jmp C2
            z = n;                                                                 // Z: mov r13d, eax; mov rdi, r12; lea ecx,
            B(0x41, 0x89, 0xC5, 0x4C, 0x89, 0xE7, 0x8D, 0x0C, 0x00, 0x31, 0xC0, 0xF3, 0xAA, 0x44, 0x89, 0xE8);   // [rax+rax];
            B(0xEB, 0); jout = n;                                                  // xor eax, eax; rep stosb; mov eax, r13d; jmp out
            c2 = n;
        }
        B(0x48, 0xB9); g_mc_imm[i] = n; B(0, 0, 0, 0, 0, 0, 0, 0);                 // mov rcx, imm64
        B(0x48, 0x39, 0xD9, 0x74, 0); jz[i] = n;                                   // cmp rcx, rbx; je Z
    }
    out = n;
    B(0x41, 0x5D, 0x41, 0x5C, 0x5B, 0xC3);                                         // pop r13, r12, rbx; ret
#undef B
    { int32_t r = (int32_t)(out - jle); memcpy(c + jle - 4, &r, 4); }
    c[jskip - 1] = (uint8_t)(int8_t)(c2 - jskip); c[jout - 1] = (uint8_t)(int8_t)(out - jout);
    for (int i = 0; i < MUTE_N; i++) { int d = (int)z - (int)jz[i]; c[jz[i] - 1] = (uint8_t)(int8_t)d; if (d < -128 || d > 127) n = MUTE_ROOM + 1; }
    g_mc_n = n;
}
static int g_mute_on;
static uint64_t g_mute_have[MUTE_N], g_mute_cave;
int game_mute_hook(int on) {        // 0 ok (in / out), -1 not done
    if (on && strchr(g_skip, 'm')) return -1;
    uint64_t cur = 0;
    if (code_rw(DEC_VT_READ, &cur, 8, 0)) { L("tv mute: vtable unreadable"); return -1; }
    if (!on) {
        if (cur == g_mute_cave || cur == OLD_MUTE_CAVE) { uint64_t o = DEC_READ; if (code_rw(DEC_VT_READ, &o, 8, 1)) { L("tv mute: restore failed"); return -1; } }
        if (g_mute_on) { uint64_t z[MUTE_N] = {0}; game_mute_write(z); L("tv mute: hook out"); }
        g_mute_on = 0;
        return 0;
    }
    uint64_t cave = MUTE_CAVE;
    if (!cave) { L("tv mute: no code space: not hooked"); return -1; }
    g_mute_cave = cave;
    if (cur != DEC_READ && cur != cave && cur != OLD_MUTE_CAVE) { L("tv mute: Read slot holds %llx (someone else's): not hooked", (unsigned long long)cur); return -1; }
    mute_build();
    if (g_mc_n > MUTE_ROOM) { L("tv mute: cave too big (%u)", g_mc_n); return -1; }
    uint8_t have[MUTE_ROOM];
    if (code_rw(cave, have, sizeof have, 0)) { L("tv mute: cave area unreadable"); return -1; }
    int ours = !memcmp(have, g_mc, g_mc_imm[0]);     // (ours: the same prologue; the decoders get rewritten)
    if (!ours && !blk_free(have, sizeof have)) { L("tv mute: cave block holds something else"); return -1; }
    if (code_rw(cave, g_mc, g_mc_n, 1) || code_rw(cave, have, g_mc_n, 0) || memcmp(have, g_mc, g_mc_n)) { L("tv mute: cave write failed"); return -1; }
    memset(g_mute_have, 0, sizeof g_mute_have);
    if (cur != cave) { uint64_t n = cave; if (code_rw(DEC_VT_READ, &n, 8, 1)) { L("tv mute: vtable write failed"); return -1; } }
    g_mute_on = 1;
    L("tv mute: hook in (decoder Read -> cave %llx, %u bytes, %d decoders as immediates)", (unsigned long long)cave, g_mc_n, MUTE_N);
    return 0;
}
uint64_t game_mute_list_addr(void) { return g_mute_on ? g_mute_cave : 0; }   // (non-zero: the hook is in)
int game_mute_write(const uint64_t *list) {   // each changed immediate written alone (a torn one
    if (!g_mute_on && list[0]) return -1;     // mutes or misses one Read, nothing worse)
    for (int i = 0; i < MUTE_N; i++) if (list[i] != g_mute_have[i]) {
        if (code_rw(g_mute_cave + g_mc_imm[i], (void *)&list[i], 8, 1)) return -1;
        g_mute_have[i] = list[i];
    }
    return 0;
}
void game_peek(uint64_t a, int n) {   // diagnostics: n x 32 bytes at a
    for (int i = 0; i < n; i++) {
        uint64_t q[4] = {0}; rd(a + i * 32ull, q, sizeof q);
        L("peek %llx: %016llx %016llx %016llx %016llx", (unsigned long long)(a + i * 32ull), (unsigned long long)q[0],
          (unsigned long long)q[1], (unsigned long long)q[2], (unsigned long long)q[3]);
    }
}

// ---- tune: pick the station the player hears (docs: scratch RE, emitter request lists) ----
// Each radio emitter (one per vehicle radio, one for the player on foot) keeps a request list sorted by priority; the
// game copies list[0] into +0x1D0 every frame (0x48DF270) and retunes when it differs from +0x1C0 (0x1243BC5). R_TUNED
// is recomputed from the emitter every frame (0x6C8E12), so writing it is useless.
#define PLAYER_PED_PTR 0xE0DBCB0ull   // (game fact: [..]+0x20 -> +0x60 = u64 key of the player's ped emitter, 0x6C83F6)
#define R_PEDMAP_N     0xFA8u         // (game fact: u32 groups (pow2), groups of 0x110 at +0xFB0, 0x6C8417)
#define R_PEDMAP       0xFB0u
#define R_VEH          0xF98u         // (game fact: player's vehicle entity, 0x6C8491)
#define R_IN_VEH       0x1007u        // (game fact: u8 bit 0 = the player drives R_VEH: driver == player, 0x6C8CD1)
#define R_VEH_ANY      0x1006u        // (game fact: u8 1 = the player is in a vehicle, any seat, 0x6C8CBE / 0x6CA836)
#define PLAYER_VEH     0xE0EBCE0ull   // (game fact: the player's current vehicle, any seat, 0 on foot: read at 0x6C8C82,
                                      //  set 0x2DDC410 / 0x436E1D2 getting in, cleared 0x5FA436B getting out)
// in a vehicle, driver or passenger (the radio's own flag is the driver's only: a passenger read as on foot and the
// pocket radio played beside the car's)
static int in_vehicle(void) {
    uint8_t f[2] = {0}; if (g_radio) rd(g_radio + R_VEH_ANY, f, 2);
    return (f[1] & 1) || (f[0] & 1) || r64(PLAYER_VEH) != 0;
}
#define ENT_IDX_MUL    0xE0DBC74ull   // (game fact: entity id -> info, 0x68BD60)
#define ENT_IDX_TAB    0xE0DBC80ull
#define ENT_POOL       0xE0DBC90ull
#define HOLDER_FN      0x19B1F90ull   // (game fact: vfunc +0x170 fast path = obj+0x1B0, 0x6C80D8)
#define COMP_POOL      0xB194E20ull   // (game fact: component handle pool, 0x6C85AB)
#define RADIO_COMP     0x6E24E5B7u
#define EM_PED_VT      0xA750D40ull   // (game fact: 0x6AA0CFD)
#define EM_VEH_VT      0xA750FA0ull   // (game fact: 0x4DBB79B, component +0x70)
#define EM_ON          0x3D7u
#define EM_PLAYING     0x1C0u
#define EM_WANTED      0x1D0u
#define EM_ST_LIST     0x290u         // {u32 cap, u32 count, u64 data}; entries 0x18 {u64 st, u32 t, u32 owner, i32 prio, u8, u8}
#define EM_ON_LIST     0x2B0u         // entries 0x14 {u32 1 = on / 2 = off, u32 t, u32 owner, i32 prio, u8, u8}
#define GAME_TIME      0xEB99610ull   // (game fact: u32 stamped into requests, 0x364969B)

static uint64_t ped_emitter(void) {
    uint64_t p = r64(PLAYER_PED_PTR), q = p ? r64(p + 0x20) : 0, key = q ? r64(q + 0x60) : 0;
    uint32_t n = r32(g_radio + R_PEDMAP_N); uint64_t grp = r64(g_radio + R_PEDMAP);
    if (!key || !n || (n & (n - 1)) || n > 64 || !grp) return 0;
    uint8_t g[0x110];
    for (uint32_t i = 0, gi = ((uint32_t)key >> 7) & (n - 1); i < n; i++, gi = (gi + 1) & (n - 1)) {
        if (rd(grp + gi * 0x110ull, g, sizeof g)) return 0;
        int empty = 0;
        for (int s = 0; s < 16; s++) {
            if (g[s] & 0x80) { empty = 1; continue; }
            uint64_t k, v; memcpy(&k, g + 0x10 + s * 16, 8); memcpy(&v, g + 0x18 + s * 16, 8);
            if (g[s] == ((uint32_t)key & 0x7F) && k == key) return v && r64(v) == EM_PED_VT ? v : 0;
        }
        if (empty) return 0;
    }
    return 0;
}
static uint64_t veh_emitter(int log) {
#define VF(...) do { if (log) L("tune: vehicle: " __VA_ARGS__); return 0; } while (0)
    uint64_t veh = r64(g_radio + R_VEH); if (!veh) VF("none");
    uint32_t id = r32(veh + 0x9C); if ((id & 0x3E0000) != 0x40000) VF("id %x", id);
    uint32_t mul = r32(ENT_IDX_MUL), i = (id & 0x1FFFF) * mul + 9;
    uint64_t tab = r64(ENT_IDX_TAB);
    uint16_t s = r16(tab + 2ull * i); if (s == 0xFFFF) VF("id %x mul %u tab %llx slot ffff", id, mul, (unsigned long long)tab);
    uint64_t ep = r64(ENT_POOL), info = s * r64(ep + 0x98) + r64(ep + 0x90);
    uint64_t obj = r64(info + 0x28), fn = obj ? r64(r64(obj) + 0x170) : 0;
    if (!obj || fn != HOLDER_FN) VF("id %x slot %u info %llx obj %llx holder vfunc %llx", id, s, (unsigned long long)info, (unsigned long long)obj, (unsigned long long)fn);
    uint64_t h = obj + 0x1B0; uint8_t f = 0; rd(h + 0x3E, &f, 1); if (!(f & 8)) VF("holder %llx flags %x", (unsigned long long)h, f);
    uint16_t n = r16(h + 0x18); uint64_t arr = r64(h + 0x10); if (!n || n > 256 || !arr) VF("components %u at %llx", n, (unsigned long long)arr);
    for (uint16_t k = 0; k < n; k++) {
        struct { uint32_t type; uint16_t idx, pad; } e;
        if (rd(arr + 8ull * k, &e, 8) || e.type != RADIO_COMP) continue;
        uint64_t P = r64(COMP_POOL), base = P ? r64(P) : 0;
        uint32_t gen = base ? r32(r64(P + 0x20) + 4ull * e.idx) : 0, mask = r32(P + 0x28);
        if (!base || (~gen & mask)) VF("pool %llx idx %u gen %x mask %x", (unsigned long long)base, e.idx, gen, mask);
        uint64_t slot = base + (uint64_t)e.idx * r32(P + 8), c = r64(slot);   // pointer or inline: whichever holds the emitter
        if (r64(slot + 0x70) == EM_VEH_VT) return slot + 0x70;
        if (c && r64(c + 0x70) == EM_VEH_VT) return c + 0x70;
        VF("pool %llx idx %u stride %u slot %llx [slot] %llx [slot+70] %llx", (unsigned long long)base, e.idx, r32(P + 8),
           (unsigned long long)slot, (unsigned long long)c, (unsigned long long)r64(slot + 0x70));
    }
    if (log) { L("tune: vehicle: no radio component among %u:", n); for (uint16_t k = 0; k < n && k < 24; k++) { uint32_t e[2]; rd(arr + 8ull * k, e, 8); L("tune:   %08x %x", e[0], e[1]); } }
    return 0;
#undef VF
}
static uint64_t player_emitter(int foot, int log) {   // foot = 1: the on-foot emitter even while it is off
    uint64_t E = ped_emitter(); uint8_t on = 0, inv = 0;
    if (E) rd(E + EM_ON, &on, 1);
    inv = (uint8_t)in_vehicle();
    if (inv & 1) { uint64_t V = veh_emitter(log); if (V) return V; }   // in a vehicle: its radio (the on-foot one can be
    if (E && (on || (foot && !(inv & 1)))) return E;                   // on too, pre-tuned: it follows, see game_prearm)
    return 0;
}
uint64_t game_car_station(void) {   // in a vehicle: the station its radio wants (0: none / not known)
    if (!g_radio || !in_vehicle()) return 0;
    uint64_t V = veh_emitter(0); if (!V) return 0;
    uint8_t on = 0; rd(V + EM_ON, &on, 1); if (!on) return 0;
    uint64_t w = r64(V + EM_WANTED); return w ? w : r64(V + EM_PLAYING);
}
// write the top request of list l: 0 ok, 1 appended into spare room, < 0 failed
static int req_top(uint64_t E, uint32_t l, const void *val, size_t vlen, uint32_t stride, int32_t prio) {
    struct { uint32_t cap, count; uint64_t data; } h;
    if (rd(E + l, &h, sizeof h) || !h.data || h.count > 64 || h.cap > 64) return -1;
    if (h.count) {
        if (wr(h.data, val, vlen)) return -2;
        return r64(E + l + 8) == h.data ? 0 : -3;
    }
    if (!h.cap) return -4;
    uint8_t ent[0x18] = {0}; uint32_t t = r32(GAME_TIME), own = 0xFFFFFFFFu;
    memcpy(ent, val, vlen); memcpy(ent + vlen, &t, 4); memcpy(ent + vlen + 4, &own, 4); memcpy(ent + vlen + 8, &prio, 4);
    uint32_t one = 1;
    if (wr(h.data, ent, stride) || wr(E + l + 4, &one, 4)) return -5;
    return 1;
}
static void em_dump(const char *what, uint64_t E, int names) {
    if (!E) { L("tune: %s emitter none", what); return; }
    uint8_t on = 0; rd(E + EM_ON, &on, 1);
    struct { uint32_t cap, count; uint64_t data; } s, o;
    rd(E + EM_ST_LIST, &s, sizeof s); rd(E + EM_ON_LIST, &o, sizeof o);
    L("tune: %s E %llx vt %llx on %u playing %llx wanted %llx; station list %u/%u %llx, on list %u/%u %llx", what,
      (unsigned long long)E, (unsigned long long)r64(E), on, (unsigned long long)r64(E + EM_PLAYING),
      (unsigned long long)r64(E + EM_WANTED), s.count, s.cap, (unsigned long long)s.data, o.count, o.cap, (unsigned long long)o.data);
    for (uint32_t i = 0; s.data && i < s.count && i < 8; i++) {
        struct { uint64_t st; uint32_t t, owner; int32_t prio; uint8_t a, b; uint16_t pad; } e;
        if (rd(s.data + i * 0x18ull, &e, sizeof e)) break;
        char nm[64] = ""; if (names) game_station_name(e.st, nm, sizeof nm);
        L("tune:   st[%u] %llx \"%s\" t %u owner %x prio %d %u %u", i, (unsigned long long)e.st, nm, e.t, e.owner, e.prio, e.a, e.b);
    }
    for (uint32_t i = 0; o.data && i < o.count && i < 8; i++) {
        uint32_t e[5]; if (rd(o.data + i * 0x14ull, e, sizeof e)) break;
        L("tune:   on[%u] value %u t %u owner %x prio %d", i, e[0], e[1], e[2], (int32_t)e[3]);
    }
}
static uint64_t g_tw_E, g_tw_st; static double g_tw_until, g_tw_last; static uint64_t g_tw_prev[3];
void game_tune_diag(void) {
    if (!g_radio) { L("tune: no radio"); return; }
    uint8_t inv = 0, on = 0; rd(g_radio + R_IN_VEH, &inv, 1); rd(g_radio + R_ON, &on, 1);
    L("tune: veh %llx/%llx in %x (any seat %d, current %llx) radio on %u tuned %llx", (unsigned long long)r64(g_radio + R_VEH),
      (unsigned long long)r64(g_radio + 0xFA0), inv, in_vehicle(), (unsigned long long)r64(PLAYER_VEH), on, (unsigned long long)game_tuned());
    em_dump("foot", ped_emitter(), 1);
    em_dump("vehicle", veh_emitter(1), 1);
}
// The wheel's stations, in wheel order: n names (tab separated) into out; returns the count, -1 none
int game_stations(char *out, size_t n, int *cur) {
    static uint64_t st[WHEEL_MAX];
    out[0] = 0; *cur = -1;
    uint32_t w = g_radio ? r32(g_radio + R_WHEEL) : 0;
    if (w < 1 || w > WHEEL_MAX || rd(g_radio + R_LIST, st, w * 8ull)) return -1;
    uint64_t tn = game_tuned(); size_t o = 0;
    for (uint32_t i = 0; i < w; i++) {
        static uint64_t c_st[WHEEL_MAX]; static char c_nm[WHEEL_MAX][48];   // a name lookup reads ~60 KB of the game: once per station
        if (c_st[i] != st[i]) {
            if (st[i] == g_station) snprintf(c_nm[i], sizeof c_nm[i], "%s", APP_NAME);
            else if (game_station_name(st[i], c_nm[i], sizeof c_nm[i])) snprintf(c_nm[i], sizeof c_nm[i], "Station %u", i + 1);
            c_st[i] = st[i];
        }
        const char *nm = c_nm[i];
        if (st[i] == tn) *cur = (int)i;
        int m = snprintf(out + o, n - o, "%s%s", i ? "\t" : "", nm);
        if (m < 0 || (size_t)m >= n - o) break;
        o += m;
    }
    return (int)w;
}
// Tune the player's radio to wheel station idx (and switch it on). foot = 1: the on-foot radio when out of a vehicle.
// 0 ok (watched for 3 s in the log), < 0 failed.
static int foot_request(uint64_t E, uint64_t st, int on);
static int wheel_gate(int on);
// The game's audio levels (Settings > Audio, 0..10): Media scales the radio (every station, car and on foot) and the
// TV; Overall scales everything. The settings struct is what the menu shows and saves; the .bss copy (written by the
// settings listener 0x2FAE7D0 on a change) is what the engine reads each frame: a write goes to both
// (docs: scratch/radio-volume-re.md; checked live 2026-12-10: the Media slider moved both)
#define SET_OBJ     0xEB6F510ull   // [[it]+8]: the settings object U ([[U]+0x50] == SET_VT50)
#define SET_VT50    0x212B6B0ull
#define U_OVERALL   0x834
#define U_MEDIA     0x848
#define LVL_MEDIA   0xB27A094ull
#define LVL_OVERALL 0xB27A0A8ull   // (the listener's array: sfx, media, dialogue, music, ui, audio description, overall)

// The game's post-mix radio gain, in dB. See NOTES.md for the category and Media slider paths.
#define RADIO_MIX_CAT  0xB1A5E90ull
#define MIX_CAT_COUNT  0xEB99768ull
#define MIX_CAT_LEVELS 0xE1548D0ull
#define MIX_SETTINGS   0xB2767B8ull
#define MIX_MODIFIERS  0xE1B0408ull

static uint64_t media_mix_gain(int radio_index) {
    uint64_t scene = r64(MIX_SETTINGS), patches[16][2];
    if (!scene || rd(scene + 0xd8, patches, sizeof patches)) return 0;
    for (int i = 0; i < 16; i++) {
        uint64_t patch = patches[i][0];
        uint64_t asset = patch ? r64(patch + 0x20) : 0;
        if (!asset || r32(asset + 0x19) != 0xc63ceff9u) continue;   // Media slider's mixer variable
        uint32_t n = r32(patch + 0x14);
        uint64_t entries = r64(patch + 0x18);
        if (!entries || !n || n > 16) return 0;
        for (uint32_t k = 0; k < n; k++) {
            uint64_t mod = r64(entries + k * 0x68ull);
            uint16_t index, slot;
            if (!mod || rd(mod + 0x92, &index, 2) || index != radio_index || r32(mod) != 0) continue;
            if (rd(mod + 0x8c, &slot, 2)) return 0;
            uint64_t pool = r64(MIX_MODIFIERS), levels = pool ? r64(pool + 8) : 0;
            return levels && slot < r32(pool + 0x20) ? levels + slot * 0x24ull : 0;
        }
    }
    return 0;
}

// One caller per cache (the speaker thread: game_radio_duck; HD Haptics' vehicle only: haptics_duck). Refresh the
// addresses when the game rebuilds its mixer.
static int g_duck_why; static float g_duck_db, g_duck_media;   // diagnostics (the speaker's): game_radio_duck_info
void game_radio_duck_info(int *why, float *db, float *media) { *why = g_duck_why; *db = g_duck_db; *media = g_duck_media; }
struct duck_cache { uint64_t radio_db, media_gain; double refreshed; int why; float db, media; };
static int radio_duck(struct duck_cache *c, float *gain);
int game_radio_duck(float *gain) {
    static struct duck_cache c;
    int r = radio_duck(&c, gain);
    g_duck_why = c.why; g_duck_db = c.db; g_duck_media = c.media;
    return r;
}
static int haptics_duck(float *gain) { static struct duck_cache c; return radio_duck(&c, gain); }
static int radio_duck(struct duck_cache *c, float *gain) {
    double now = now_s();
    if (now - c->refreshed >= 1.0) {
        c->refreshed = now;
        c->radio_db = c->media_gain = 0;
        uint64_t cat = r64(RADIO_MIX_CAT), levels = r64(MIX_CAT_LEVELS);
        uint32_t n = r32(MIX_CAT_COUNT);
        int16_t ids[2];   // parent (radio), in-world radio category
        if (!cat || !levels || r32(cat + 0xd4) != 0x9b60b77eu || rd(cat + 0x108, ids, sizeof ids) ||
            ids[0] < 0 || ids[1] < 0 || (uint32_t)ids[0] >= n || (uint32_t)ids[1] >= n) { c->why = 1; return -1; }
        c->radio_db = levels + ids[1] * 0x70ull;
        c->media_gain = media_mix_gain(ids[0]);
    }
    float db, media = 1.0f;
    if (!c->radio_db || rd(c->radio_db, &db, sizeof db) || !(db >= -200.0f && db <= 40.0f)) { c->why = 2; return -1; }

    if (c->media_gain) {
        if (rd(c->media_gain, &media, sizeof media) || !(media > 0.00001f && media <= 1.0f)) { c->why = 3; return -1; }
        c->media = media;
    } else if (r32(LVL_MEDIA) != 10 || r32(LVL_OVERALL) != 10) { c->why = 4; c->media = -1; return -1; }
    c->why = 0;
    // The in-world category and its parents total -17 dB before any mix patches. The speaker's
    // existing trim and volume settings cover the nominal level and the sliders.
    // +0x4C: the dialogue duck in dB (console catwatch 2026-12-15: 0 at rest, ramps to about -6 while a character
    // talks and back over ~2 s; the same on the in-world radio category's children)
    float duck_db = 0;
    if (rd(c->radio_db + 0x4c, &duck_db, sizeof duck_db) || !(duck_db >= -100.0f && duck_db <= 0.5f)) duck_db = 0;
    if (duck_db > 0) duck_db = 0;
    c->db = duck_db;
    *gain = fminf(1.0f, powf(10.0f, (db + 17.0f) / 20.0f) / media) * powf(10.0f, duck_db / 20.0f);
    return 0;
}

// Diagnostics ("catwatch N"): for N seconds, log every mix category level entry ([MIX_CAT_LEVELS] + i * 0x70, 28
// floats) that moves by 1 or more from its value at the start (finds what the game lowers under dialogue).
static double g_cw_until; static float *g_cw_base; static uint32_t g_cw_n; static int g_cw_lines;
void game_catwatch(int secs) {
    uint32_t n = r32(MIX_CAT_COUNT); uint64_t lv = r64(MIX_CAT_LEVELS);
    if (!lv || !n || n > 4096) { L("catwatch: no category levels (n %u)", n); return; }
    free(g_cw_base); g_cw_base = malloc(n * 0x70u); g_cw_n = n;
    if (!g_cw_base || rd(lv, g_cw_base, n * 0x70u)) { L("catwatch: unreadable"); g_cw_n = 0; return; }
    uint16_t radio[2] = { 0xffff, 0xffff }; uint64_t cat = r64(RADIO_MIX_CAT); if (cat) rd(cat + 0x108, radio, 4);
    g_cw_until = now_s() + secs; g_cw_lines = 0;
    L("catwatch: %u categories, %d s (radio parent %d, in-world %d)", n, secs, (int16_t)radio[0], (int16_t)radio[1]);
}
void game_catwatch_tick(void) {
    static double last; double t = now_s();
    if (!g_cw_n || t > g_cw_until || t - last < 0.1) { if (g_cw_n && t > g_cw_until) { L("catwatch: done"); g_cw_n = 0; } return; }
    last = t;
    static float cur[4096 * 28]; uint64_t lv = r64(MIX_CAT_LEVELS);
    if (!lv || rd(lv, cur, g_cw_n * 0x70u)) return;
    for (uint32_t i = 0; i < g_cw_n && g_cw_lines < 3000; i++)
        for (int k = 0; k < 28; k++) {
            float a = g_cw_base[i * 28 + k], b = cur[i * 28 + k];
            if (!(b == b) || !(a == a) || fabsf(b - a) < 1.0f || fabsf(b) > 1e6f || fabsf(a) > 1e6f) continue;
            L("catwatch: cat %u +%#x %.2f -> %.2f", i, k * 4, a, b); g_cw_lines++;
            g_cw_base[i * 28 + k] = b;   // (logged again when it moves on)
        }
}

// Diagnostics ("beatdiag"): what the in-car dance checks read (docs: FruitBasket docs/plans/station-dance.md):
// the station's items (+0x14 count, +0x18 pointers) with +0x90 & 0x1F == 1 are music tracks; on each: +0x54 state,
// beat markers +0xC8 capacity / +0xCC count / +0xD0 array, +0x360 BPM, +0x364 s to the next beat, +0x36C beat in
// the bar, +0x3A0 markers parsed; the station's genre +0x388 (flags byte +1 needs & 0xC, hash +8); asset byte +0x34.
static void beat_station(const char *what, uint64_t st) {
    if (!st) { L("beat: %s: none", what); return; }
    uint64_t a = station_asset(st), g = r64(st + 0x388);
    uint8_t gf = 0, ab = 0; if (g) rd(g + 1, &gf, 1); if (a) rd(a + 0x34, &ab, 1);
    uint32_t n = r32(st + 0x14); uint64_t items = r64(st + 0x18);
    L("beat: %s station %llx (%08x): genre %llx flags %02x hash %08x, asset +0x34 %u, %u items", what,
      (unsigned long long)st, a ? r32(a + 8) : 0, (unsigned long long)g, gf, g ? r32(g + 8) : 0, ab, n);
    for (uint32_t i = 0; items && i < n && i < 16; i++) {
        uint64_t t = r64(items + i * 8ull); if (!t) continue;
        uint8_t k = 0, p0 = 0; rd(t + 0x90, &k, 1); rd(t + 0x3A0, &p0, 1);
        uint32_t cap = r32(t + 0xC8), cnt = r32(t + 0xCC), bar = r32(t + 0x36C), state = r32(t + 0x54);
        float bpm = 0, nxt = 0; rd(t + 0x360, &bpm, 4); rd(t + 0x364, &nxt, 4);
        uint32_t m[4] = {0}; uint64_t arr = r64(t + 0xD0); if (arr && cnt) rd(arr, m, cnt >= 2 ? 16 : 8);
        uint64_t meta = r64(t + 0x2F0); uint8_t mf = 0; if (meta) rd(meta + 0x18, &mf, 1);
        L("beat:   item %u %llx kind %u state %u parsed %u markers %u/%u [%u ms n%u, %u ms n%u] bpm %.1f next %.2f s beat %u, meta %llx flag %u",
          i, (unsigned long long)t, k & 0x1F, state, p0, cnt, cap, m[0], m[1], m[2], m[3], bpm, nxt, bar, (unsigned long long)meta, mf & 1);
    }
}
// Diagnostics ("beatgenre N"): our station's genre (+0x388) becomes wheel station N's (a dance genre: flags byte +1
// & 0xC set). Data write on our own station object only; "beatgenre -1" puts the template's back.
void game_beat_genre(int idx) {
    static uint64_t orig;
    if (!g_radio || !g_station) return;
    uint64_t cur = r64(g_station + 0x388), g = 0;
    if (!orig) orig = cur;
    if (idx < 0) g = orig;
    else { uint32_t w = r32(g_radio + R_WHEEL); uint64_t st = idx < (int)w ? r64(g_radio + R_LIST + idx * 8ull) : 0; g = st ? r64(st + 0x388) : 0; }
    uint8_t f = 0; if (g) rd(g + 1, &f, 1);
    if (!g || wr(g_station + 0x388, &g, 8)) { L("beat: genre not set (%d)", idx); return; }
    L("beat: our genre %llx -> %llx (flags %02x, hash %08x)", (unsigned long long)cur, (unsigned long long)g, f, r32(g + 8));
}
// Diagnostics ("beatbpm X"): our station's playing track gets an even beat at X BPM: its own marker array (in place,
// within its capacity, count unchanged) rewritten as {i * 32 beats, 32}. The game turns that into +0x360 / +0x364 /
// +0x36C itself. Data writes on our own station's track only.
void game_beat_bpm(float bpm) {
    if (!g_station || bpm < 30 || bpm > 220) { L("beat: bpm %.1f: not set", bpm); return; }
    uint32_t n = r32(g_station + 0x14); uint64_t items = r64(g_station + 0x18);
    for (uint32_t i = 0; items && i < n && i < 16; i++) {
        uint64_t t = r64(items + i * 8ull); if (!t) continue;
        uint8_t k = 0, parsed = 0; rd(t + 0x90, &k, 1); rd(t + 0x3A0, &parsed, 1);
        uint32_t state = r32(t + 0x54), cap = r32(t + 0xC8), cnt = r32(t + 0xCC); uint64_t arr = r64(t + 0xD0);
        if ((k & 0x1F) != 1 || state != 5 || !parsed || !arr || cnt < 2 || cnt > cap || cnt > 4096) continue;
        static uint32_t m[4096 * 2];
        double step = 32 * 60000.0 / bpm;
        for (uint32_t j = 0; j < cnt; j++) { m[2 * j] = (uint32_t)(j * step); m[2 * j + 1] = 32; }
        int r = wr(arr, m, cnt * 8ull);
        L("beat: track %llx: %u markers at %.1f BPM %s", (unsigned long long)t, cnt, bpm, r ? "not written" : "written");
        return;
    }
    L("beat: no playing track with markers on our station");
}
// Diagnostics ("dancediag", "dancereset"): the player's in-car dance state (offline RE, FruitBasket
// docs/plans/station-dance.md section 6): player ped [0xE0DBCB0], its handle +0x9C; ped component 0x2C from the
// component tables ([0xE0ECE58] u16 slots, [0xE0ECE4C] per-entity count, pool [0xE0ECE68] +0x2C0 base / +0x2C8
// stride); the behaviour agent [[comp+0x6CE0]+0x48]; its extension list from +0x20 (count +0xC, array +0x10, next
// +0x28); the dance state has vtable 0xA5278F0: +0x20 move set, +0x2C play ms, +0x34/+0x38/+0x3C song limit
// counters (+0x38 >= +0x40: limit reached), +0x60 u8 running.
#define DANCE_VT 0xA5278F0ull
static uint64_t ped_comp(uint64_t ped, uint32_t c) {
    uint32_t id = ped ? r32(ped + 0x9C) : 0; if ((id & 0x3E0000) != 0x60000) return 0;
    uint64_t tab = r64(0xE0ECE58ull), P = r64(0xE0ECE68ull); uint32_t mul = r32(0xE0ECE4Cull);
    if (!tab || !P || !mul) return 0;
    uint16_t sl = 0xFFFF; rd(tab + 2ull * ((uint64_t)(id & 0x1FFFF) * mul + c), &sl, 2); if (sl == 0xFFFF) return 0;
    uint64_t base = r64(P + c * 0x10ull), stride = r64(P + c * 0x10ull + 8);
    return base && stride && stride < 0x100000 ? base + sl * stride : 0;
}
static uint64_t dance_state(int log) {
    uint64_t ped = r64(0xE0DBCB0ull), comp = ped_comp(ped, 0x2C);
    uint64_t a0 = comp ? r64(comp + 0x6CE0) : 0, agent = a0 ? r64(a0 + 0x48) : 0;
    if (log) L("dance: ped %llx comp2C %llx [+6CE0] %llx agent %llx", (unsigned long long)ped, (unsigned long long)comp,
               (unsigned long long)a0, (unsigned long long)agent);
    if (!agent) return 0;
    for (int form = 0; form < 2; form++) {   // the list head as a pointer, or inline at +0x20
        uint64_t node = form ? agent + 0x20 : r64(agent + 0x20);
        for (int hops = 0; node && hops < 16; hops++) {
            uint32_t cnt = r32(node + 0xC); uint64_t arr = r64(node + 0x10);
            for (uint32_t i = 0; arr && i < cnt && i < 64; i++) {
                uint64_t o = r64(arr + i * 8ull);
                if (o && r64(o) == DANCE_VT) { if (log) L("dance: state %llx (list %s, hop %d, item %u)", (unsigned long long)o, form ? "inline" : "pointer", hops, i); return o; }
            }
            if (log && hops < 4) L("dance:   list %s hop %d node %llx count %u array %llx", form ? "inline" : "pointer", hops, (unsigned long long)node, cnt, (unsigned long long)arr);
            node = r64(node + 0x28);
        }
    }
    return 0;
}
void game_dance_diag(int reset) {
    uint64_t d = dance_state(1);
    if (!d) { L("dance: no dance state found"); return; }
    uint32_t v[8]; rd(d + 0x20, v, sizeof v); uint8_t run = 0; rd(d + 0x60, &run, 1);
    L("dance: move set %u, play %u ms, limit +34 %u +38 %u +3C %u / +40 %u, running %u", v[0], v[3], v[5], v[6], v[7], r32(d + 0x40), run);
    if (reset) { uint32_t z[3] = {0}; int r = wr(d + 0x34, z, sizeof z); L("dance: song limit counters %s", r ? "not cleared" : "cleared"); }
}
// "dancewatch N": for N seconds, log each change of the dance state (running, move set) with the tuned station,
// whether the player is in a vehicle and the station's BPM: tells from the log alone when and where the player danced.
static double g_dw_until;
void game_dancewatch(int secs) { g_dw_until = now_s() + secs; L("dance: watching %d s", secs); }
void game_dancewatch_tick(void) {
    static double last; static int lrun = -1; static uint32_t lset = 7; static uint64_t lst;
    double t = now_s(); if (t > g_dw_until || t - last < 0.25) return; last = t;
    uint64_t d = dance_state(0); uint8_t run = 0; uint32_t set = 7, play = 0;
    if (d) { rd(d + 0x60, &run, 1); set = r32(d + 0x20); play = r32(d + 0x2C); }
    uint64_t st = game_tuned();
    if (run != lrun || set != lset || st != lst) {
        float bpm = 0; char nm[64] = ""; game_station_name(st, nm, sizeof nm);
        uint32_t n = st ? r32(st + 0x14) : 0; uint64_t items = st ? r64(st + 0x18) : 0;
        for (uint32_t i = 0; items && i < n && i < 16; i++) { uint64_t tr = r64(items + i * 8ull); if (tr && r32(tr + 0x54) == 5) { rd(tr + 0x360, &bpm, 4); break; } }
        L("dance: %s, move set %d, play %u ms; tuned \"%s\"%s (%.0f BPM), in a vehicle %d", run ? "DANCING" : "not dancing", (int)set, play,
          nm, st == g_station ? " (ours)" : "", bpm, in_vehicle());
        lrun = run; lset = set; lst = st;
    }
}
void game_beat_diag(void) {
    if (!g_radio) return;
    beat_station("ours", g_station);
    beat_station("tuned", game_tuned());
    uint32_t w = r32(g_radio + R_WHEEL);
    for (uint32_t i = 0; i < w && i < WHEEL_MAX; i++) {
        uint64_t st = r64(g_radio + R_LIST + i * 8ull);
        if (!st || st == g_station) continue;
        char nm[16]; snprintf(nm, sizeof nm, "wheel %u", i); beat_station(nm, st);
    }
}

static uint64_t settings_obj(void) {
    uint64_t p = r64(SET_OBJ), u = p ? r64(p + 8) : 0, vt = u ? r64(u) : 0;
    return vt && r64(vt + 0x50) == SET_VT50 ? u : 0;
}
int game_media(int *media, int *overall) {
    uint64_t u = settings_obj(); if (!u) return -1;
    uint32_t m = r32(u + U_MEDIA), o = r32(u + U_OVERALL);
    if (m > 10 || o > 10) return -1;
    *media = (int)m; *overall = (int)o; return 0;
}
int game_media_set(int v) {
    if (v < 0) v = 0; if (v > 10) v = 10;
    uint64_t u = settings_obj(); if (!u) return -1;
    uint32_t m = r32(u + U_MEDIA), x = (uint32_t)v;
    if (m > 10 || r32(LVL_MEDIA) != m) return -2;   // the listener has not copied the last change yet: not now
    return wr(u + U_MEDIA, &x, 4) || wr(LVL_MEDIA, &x, 4) ? -3 : 0;
}
int game_overall_set(int v) {   // the game's Overall level (every sound: the TV and, through spk_volume, the controller)
    if (v < 0) v = 0; if (v > 10) v = 10;
    uint64_t u = settings_obj(); if (!u) return -1;
    uint32_t o = r32(u + U_OVERALL), x = (uint32_t)v;
    if (o > 10 || r32(LVL_OVERALL) != o) return -2;   // the listener has not copied the last change yet: not now
    return wr(u + U_OVERALL, &x, 4) || wr(LVL_OVERALL, &x, 4) ? -3 : 0;
}
uint64_t game_wheel_station(int idx) {   // the wheel's station idx (0: none)
    uint32_t w = g_radio ? r32(g_radio + R_WHEEL) : 0;
    if (w < 1 || w > WHEEL_MAX || idx < 0 || (uint32_t)idx >= w) return 0;
    return r64(g_radio + R_LIST + idx * 8ull);
}
int game_prearm(uint64_t st, int veh);
int game_tune(int idx, int foot) {
    static uint64_t st[WHEEL_MAX];
    uint32_t w = g_radio ? r32(g_radio + R_WHEEL) : 0;
    if (w < 1 || w > WHEEL_MAX || idx < 0 || (uint32_t)idx >= w || rd(g_radio + R_LIST, st, w * 8ull) || !st[idx]) return -1;
    uint64_t E = player_emitter(foot, 1);
    if (!E) { L("tune: no emitter"); game_tune_diag(); return -2; }
    em_dump("before", E, 0);
    uint32_t v = 1;
    if (r64(E) == EM_PED_VT) {               // on foot: through the helper (works before headphones; game-owned lists)
        int r = foot_request(E, st[idx], 1);
        if (r == 0) wheel_gate(1);
        g_tw_E = E; g_tw_st = st[idx]; g_tw_until = now_s() + 3; g_tw_last = 0; memset(g_tw_prev, 0, sizeof g_tw_prev);
        return r < 0 ? -3 : 0;
    }
    int ro = req_top(E, EM_ON_LIST, &v, 4, 0x14, 4), rs = req_top(E, EM_ST_LIST, &st[idx], 8, 0x18, 4);
    L("tune: %d %llx -> E %llx: on %d station %d", idx, (unsigned long long)st[idx], (unsigned long long)E, ro, rs);
    g_tw_E = E; g_tw_st = st[idx]; g_tw_until = now_s() + 3; g_tw_last = 0; memset(g_tw_prev, 0, sizeof g_tw_prev);
    return rs < 0 ? -3 : 0;
}
void game_tune_tick(void) {
    if (!g_tw_E) return;
    double t = now_s();
    if (t > g_tw_until) { em_dump("after", g_tw_E, 0); g_tw_E = 0; return; }
    if (t - g_tw_last < 0.05) return;
    g_tw_last = t;
    uint64_t c[3] = { r64(g_tw_E + EM_WANTED), r64(g_tw_E + EM_PLAYING), game_tuned() };
    if (memcmp(c, g_tw_prev, sizeof c)) {
        uint8_t on = 0, ron = 0; rd(g_tw_E + EM_ON, &on, 1); rd(g_radio + R_ON, &ron, 1);
        L("tune: +%.2fs wanted %llx playing %llx tuned %llx (%s) on %u radio %u", 3 - (g_tw_until - t), (unsigned long long)c[0],
          (unsigned long long)c[1], (unsigned long long)c[2], c[2] == g_tw_st ? "ok" : "not yet", on, ron);
        memcpy(g_tw_prev, c, sizeof c);
    }
}
// The on-foot radio on (1) / off (2): its on/off request's top entry. 0 ok, < 0 failed (watched like a tune).
static int foot_request(uint64_t E, uint64_t st, int on);
static int wheel_gate(int on);
int game_foot_radio(int on) {
    uint64_t E = g_radio ? ped_emitter() : 0;
    if (!E) return -2;
    em_dump("foot before", E, 0);
    uint64_t st = r64(E + EM_PLAYING);          // keep its station; none yet: the first on the wheel
    if (!st) st = r64(E + EM_WANTED);
    if (!st) { uint64_t w0 = 0; rd(g_radio + R_LIST, &w0, 8); st = w0; }
    int r = foot_request(E, st, on);
    if (r == 0) wheel_gate(on);
    g_tw_E = E; g_tw_st = st; g_tw_until = now_s() + 3; g_tw_last = 0; memset(g_tw_prev, 0, sizeof g_tw_prev);
    return r < 0 ? -3 : 0;
}

// ---- the on-foot radio without headphones ----
// Before the player has used headphones, the on-foot radio's station list has no storage, and only the game can allocate
// it. A helper in the code segment's page padding takes the on-foot radio's per-update method (vtable 0xA750D40 slot
// +0x80 = 0x978E40, called from the emitter update at 0x1242382 with rdi = E): it calls the original, then, if our
// mailbox (bss slack) holds a new request for this E, adds our station request and power request with the game's own
// inserts (0x3649680 station, 0x3647A00 power: list in rdi, clear in sil, the entry by value at [rsp]; see the native
// callers at 0x6ED1101 / 0x9793CE), so the game allocates them, on its own thread. Owner FOOT_OWNER replaces our earlier
// entries; priority 11 beats the game's latched prio-10 off (no headphones item, 0x978F47).
// Source: scratch/caves/foot.s (position-independent; the imm64s 0x1111.. orig, 0x2222.. mailbox, 0x3333.. station
// insert, 0x4444.. power insert are filled in by foot_code).
#define FOOT_SLOT    (EM_PED_VT + 0x80)
#define FOOT_ORIG    0x978E40ull
#define FOOT_CAVE    cave_at(2, "fruitymusic.foot", 0xB0, 0)
#define OLD_FOOT_CAVE 0x936BC00ull     // (older builds: page padding after the code segment)
#define FOOT_MB      data_ptr(0x40)    // mailbox: {u64 E, u32 seq, u32 ack, station entry 0x18, power entry 0x14}
#define FOOT_ST_INS  0x3649680ull
#define FOOT_ON_INS  0x3647A00ull
#define FOOT_OWNER   0x46460001u
#define FOOT_PRIO    11
static const uint8_t FOOT_TPL[] = { 0x53, 0x41, 0x54, 0x48, 0x83, 0xEC, 0x28, 0x48, 0x89, 0xFB, 0x48, 0xB8, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0xFF, 0xD0, 0x49, 0xBC, 0x22, 0x22, 0x22, 0x22, 0x22, 0x22, 0x22, 0x22, 0x41, 0x8B, 0x44, 0x24, 0x08, 0x41, 0x3B, 0x44, 0x24, 0x0C, 0x74, 0x73, 0x49, 0x3B, 0x1C, 0x24, 0x75, 0x6D, 0x49, 0x8B, 0x44, 0x24, 0x10, 0x48, 0x89, 0x04, 0x24, 0x49, 0x8B, 0x44, 0x24, 0x18, 0x48, 0x89, 0x44, 0x24, 0x08, 0x49, 0x8B, 0x44, 0x24, 0x20, 0x48, 0x89, 0x44, 0x24, 0x10, 0x48, 0x8D, 0xBB, 0x90, 0x02, 0x00, 0x00, 0x31, 0xF6, 0x48, 0xB8, 0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0xFF, 0xD0, 0x49, 0x8B, 0x44, 0x24, 0x28, 0x48, 0x89, 0x04, 0x24, 0x49, 0x8B, 0x44, 0x24, 0x30, 0x48, 0x89, 0x44, 0x24, 0x08, 0x41, 0x8B, 0x44, 0x24, 0x38, 0x89, 0x44, 0x24, 0x10, 0x48, 0x8D, 0xBB, 0xB0, 0x02, 0x00, 0x00, 0x31, 0xF6, 0x48, 0xB8, 0x44, 0x44, 0x44, 0x44, 0x44, 0x44, 0x44, 0x44, 0xFF, 0xD0, 0x41, 0x8B, 0x44, 0x24, 0x08, 0x41, 0x89, 0x44, 0x24, 0x0C, 0x48, 0x83, 0xC4, 0x28, 0x41, 0x5C, 0x5B, 0xC3 };
static void foot_code(uint8_t *c, uint64_t mb) {
    memcpy(c, FOOT_TPL, sizeof FOOT_TPL);
    const uint64_t magic[4] = { 0x1111111111111111ull, 0x2222222222222222ull, 0x3333333333333333ull, 0x4444444444444444ull },
                   val[4] = { FOOT_ORIG, mb, FOOT_ST_INS, FOOT_ON_INS };
    for (size_t i = 0; i + 8 <= sizeof FOOT_TPL; i++)
        for (int k = 0; k < 4; k++) if (!memcmp(c + i, &magic[k], 8)) memcpy(c + i, &val[k], 8);
}
static int g_foot_in;
static uint32_t g_foot_seq;
static uint64_t g_foot_cave;
static int foot_hook(void) {             // 0 in
    if (g_foot_in) return 0;
    uint64_t cave = FOOT_CAVE, mb = FOOT_MB, cur = 0;
    if (!cave || !mb) { L("foot radio: no code / data space"); return -1; }
    if (code_rw(FOOT_SLOT, &cur, 8, 0)) { L("foot radio: vtable unreadable"); return -1; }
    if (cur != FOOT_ORIG && cur != cave && cur != OLD_FOOT_CAVE) { L("foot radio: slot holds %llx (not the game's): not hooked", (unsigned long long)cur); return -1; }
    uint8_t code[sizeof FOOT_TPL], have[sizeof FOOT_TPL];
    foot_code(code, mb);
    if (code_rw(cave, have, sizeof have, 0)) { L("foot radio: cave block unreadable"); return -1; }
    if (memcmp(have, code, sizeof have)) {
        if (!blk_free(have, sizeof have)) { L("foot radio: cave block holds something else"); return -1; }
        if (code_rw(cave, code, sizeof code, 1) || code_rw(cave, have, sizeof have, 0) || memcmp(have, code, sizeof have)) {
            L("foot radio: cave write failed"); return -1; }
    }
    uint32_t sa[2]; if (!rd(mb + 8, sa, 8)) g_foot_seq = sa[0] > sa[1] ? sa[0] : sa[1];   // an earlier run's (same block)
    if (cur != cave) { if (code_rw(FOOT_SLOT, &cave, 8, 1)) { L("foot radio: vtable write failed"); return -1; } }
    g_foot_in = 1; g_foot_cave = cave;
    L("foot radio: helper in (slot %llx -> %llx, mailbox %llx%s)", (unsigned long long)FOOT_SLOT, (unsigned long long)cave, (unsigned long long)mb,
      cur == OLD_FOOT_CAVE ? ", an older build's helper replaced" : "");
    return 0;
}
static void foot_unhook(void) {
    uint64_t cur = 0;
    if (!g_foot_in || code_rw(FOOT_SLOT, &cur, 8, 0)) return;
    if (cur == g_foot_cave || cur == OLD_FOOT_CAVE) { uint64_t o = FOOT_ORIG; code_rw(FOOT_SLOT, &o, 8, 1); }
    g_foot_in = 0;
    L("foot radio: helper out");
}
// Our request (on = 1 / off = 2 with station st) for the on-foot radio E, applied by the helper on the game's next update.
static int foot_request(uint64_t E, uint64_t st, int on) {
    if (foot_hook()) return -1;
    struct { uint64_t st; uint32_t t, owner; int32_t prio; uint8_t a, b; uint16_t pad; } se = { st, 0xFFFFFFFFu, FOOT_OWNER, FOOT_PRIO, 0, 0, 0 };
    struct { uint32_t v, t, owner; int32_t prio; uint8_t a, b; uint16_t pad; } pe = { on ? 1u : 2u, 0xFFFFFFFFu, FOOT_OWNER, FOOT_PRIO, 0, 0, 0 };
    uint32_t seq = ++g_foot_seq;
    if (wr(FOOT_MB, &E, 8) || wr(FOOT_MB + 0x10, &se, 0x18) || wr(FOOT_MB + 0x28, &pe, 0x14) || wr(FOOT_MB + 8, &seq, 4)) return -2;
    for (int i = 0; i < 40; i++) {           // acknowledged within a few frames
        struct timespec ts = { 0, 5000000 }; nanosleep(&ts, NULL);
        if (r32(FOOT_MB + 0xC) == seq) { L("foot radio: request %u (%s, station %llx) applied", seq, on ? "on" : "off", (unsigned long long)st); return 0; }
    }
    L("foot radio: request %u not picked up in 200 ms (the on-foot radio is not updating?)", seq);
    return -3;
}

// The powered ped emitter calls the local-player predicate here before starting the headphone mix scene. Returning
// false at this call alone makes the game fade out any active scene, like turning off the radio. Power stays on.
#define FOOT_MIX_CALL  0x979660ull
#define FOOT_MIX_LOCAL 0x4914E20ull
static const uint8_t foot_mix_orig[8] = { 0xE8, 0xBB, 0xB7, 0xF9, 0x03, 0x84, 0xC0, 0x0F };
static uint8_t g_foot_mix_call[8];
static uint64_t g_foot_mix_data, g_foot_mix_state;

static void foot_mix_code(uint8_t code[64], uint64_t data) {
    static const uint8_t tpl[64] = {
        0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,             // movabs rax, policy address
        0x48, 0x8B, 0x00, 0x48, 0x85, 0xC0, 0x74, 0x1E, // mov rax, [rax]; test rax, rax; jz native
        0x81, 0xBF, 0x08, 0x02, 0, 0, 0, 0, 0, 0,       // cmp dword [rdi+0x208], FOOT_OWNER (resolved power owner)
        0x75, 0x09,                                        // jne station
        0x83, 0xBF, 0xF4, 0x03, 0, 0, 0xFF, 0x75, 0x15,   // cmp dword [rdi+0x3F4], -1; jne off (no headphones)
        0x48, 0x3B, 0x87, 0xC0, 0x01, 0, 0, 0x74, 0x0C,   // station: cmp rax, [rdi+0x1C0]; je off
        0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xE0,   // native: movabs rax, FOOT_MIX_LOCAL; jmp rax
        0x31, 0xC0, 0xC3, 0xCC                            // off: xor eax, eax; ret
    };
    const uint64_t local = FOOT_MIX_LOCAL;
    const uint32_t owner = FOOT_OWNER;
    memcpy(code, tpl, sizeof tpl);
    memcpy(code + 2, &data, sizeof data);
    memcpy(code + 24, &owner, sizeof owner);
    memcpy(code + 50, &local, sizeof local);
}

static int foot_mix_hook(void) {
    uint64_t data = data_ptr(0x80), cave = cave_at(5, "fruitymusic.footmix", 64, FOOT_MIX_CALL);
    if (!data || !cave) return -1;
    uint8_t code[64], have[64], cur[8];
    foot_mix_code(code, data);
    int32_t rel = (int32_t)(cave - (FOOT_MIX_CALL + 5));
    memcpy(g_foot_mix_call, foot_mix_orig, sizeof g_foot_mix_call);
    memcpy(g_foot_mix_call + 1, &rel, sizeof rel);
    if (code_rw(FOOT_MIX_CALL, cur, sizeof cur, 0) || code_rw(cave, have, sizeof have, 0)) {
        L("foot mix: call or helper unreadable"); return -1;
    }
    if (memcmp(cur, foot_mix_orig, sizeof cur) && memcmp(cur, g_foot_mix_call, sizeof cur)) {
        L("foot mix: unexpected call at %llx", (unsigned long long)FOOT_MIX_CALL); return -1;
    }
    if (memcmp(have, code, sizeof code) && (!blk_free(have, sizeof have) ||
        code_rw(cave, code, sizeof code, 1) || code_rw(cave, have, sizeof have, 0) || memcmp(have, code, sizeof have))) {
        L("foot mix: helper could not be installed"); return -1;
    }
    if (wr(data, &(uint64_t){0}, 8) || (memcmp(cur, g_foot_mix_call, sizeof cur) &&
        (code_rw(FOOT_MIX_CALL, g_foot_mix_call, sizeof cur, 1) || code_rw(FOOT_MIX_CALL, cur, sizeof cur, 0) ||
         memcmp(cur, g_foot_mix_call, sizeof cur)))) {
        L("foot mix: call could not be installed"); return -1;
    }
    g_foot_mix_data = data;
    L("foot mix: guard in (%llx -> %llx)", (unsigned long long)FOOT_MIX_CALL, (unsigned long long)cave);
    return 0;
}

void game_foot_mix(int on_foot, uint64_t speaker_station) {
    // 0: stock mix. 1: skip it for our power request without headphones. A station pointer also skips it
    // while the on-foot radio plays that station (ours, or a game station), including with headphones equipped.
    uint64_t state = on_foot ? (speaker_station ? speaker_station : 1) : 0;
    if (state == g_foot_mix_state) return;
    if (!g_foot_mix_data) {
        static double retry;
        double now = now_s();
        if (now < retry) return;
        retry = now + 10;
        if (foot_mix_hook()) return;
    }
    if (!wr(g_foot_mix_data, &state, sizeof state)) g_foot_mix_state = state;
}

void game_foot_mix_restore(void) {
    if (!g_foot_mix_data) return;
    game_foot_mix(0, 0);
    uint8_t cur[8];
    if (!code_rw(FOOT_MIX_CALL, cur, sizeof cur, 0) && !memcmp(cur, g_foot_mix_call, sizeof cur) &&
        !code_rw(FOOT_MIX_CALL, (void *)foot_mix_orig, sizeof cur, 1)) L("foot mix: guard out");
}

// ---- HD Haptics: our waveform added into the game's own PadHaptics output ----
// The audio device ([HAP_DEV], vtable 0xA795D20) submits each 256-frame grain in 0x87870B0 (vtable +0x88). With
// AudioOut2 on (dev +0x3D155 = 1) it interleaves the "PadHaptics" submix's two channel buffers (+0x670 / +0x678 of
// submix [dev+0x18] + u16 [HAP_SUBMIX] * 0x820; the submix is made at 0x31DB450 from the string "PadHaptics",
// 2 channels) into the stereo float grain [dev+0x3CD50] clamped to -1..1 (0x87873E1..0x878744F), then hands it to
// the port [dev+0x3CF30] with sceAudioOut2PortSetAttributes at 0x87876A3. That port is the one 0x8785F60 creates per
// user with sceAudioOut2PortCreate {type 6, 0x200, 48000} (0x8785FD7), next to the pad speaker's sceAudioOutOpen
// (type 4, 0x87860C9); its "connected" byte is dev +0x3D125 (0x48DAF51, from sceAudioOut2PortGetState).
// The call at 0x87876A3 goes to a cave (src/radio/hapcave.s) that adds our ring (haptics.c fills it) into the grain,
// using only the headroom the game's own waveform leaves, then jumps to the import. One aligned 8-byte write puts it
// in or out (the word 0x87876A0: mov edx, r14d; call rel32).
#define HAP_SITE     0x87876A0ull   // (game fact: 44 89 F2 = mov edx, r14d; E8 rel32 at +3 = the PadHaptics port's SetAttributes)
#define HAP_CALL     (HAP_SITE + 3)
#define HAP_STUB     0x9366F10ull   // (game fact: sceAudioOut2PortSetAttributes' import stub, NID 8XTArSPyWHk)
#define HAP_DEV      0xEBBB860ull   // (game fact: [ ] = the audio device, set at 0x459D87B; 0x3D170 bytes)
#define HAP_SUBMIX   0xEBA7DC8ull   // (game fact: u16 the PadHaptics submix's index, stored at 0x31DB497)
#define DEV_AO2      0x3D155u       // u8 1: AudioOut2 output (set at 0x87858ED)
#define DEV_HPORT    0x3CF30u       // u64 the haptics port (-1: none)
#define DEV_HCONN    0x3D125u       // u8 the port has a device
#define DEV_HPCM     0x3CD50u       // u64 the grain (a 0x800-byte buffer on the audio thread's stack, 0x4557A78)
#define DEV_HTYPE    0x3CF50u       // u16 6 once created (0x8786001)
#define DEV_HCH      0x3CF4Cu       // u32 2 once created (0x878600A)
#define HAP_CAVE     cave_at(6, "fruitymusic.haptics", HAP_TPL_N, HAP_CALL)
static const uint8_t HAP_ORIG[8] = { 0x44, 0x89, 0xF2, 0xE8, 0x68, 0xF8, 0xBD, 0x00 };
static _Atomic uint64_t g_hap_ring;   // the ring while the hook is in (the haptics thread reads it)
static uint64_t g_hap_cave;
static uint64_t hap_data(void) {   // the ring (phoned's data space, its own tag: a ring doesn't fit fruitymusic.data)
    static uint64_t at; static pid_t pid = -1; static double fail_t;
    if (g_pid <= 0) return 0;
    if (pid == g_pid && at) return at;
    if (pid == g_pid && now_s() - fail_t < 10) return 0;
    int st = 0; uint64_t a = fb_data_alloc("fruitymusic.hapring", HAP_BYTES, &st);
    if (a && fb_game_pid() && fb_game_pid() != g_pid) { L("haptics: data space: game changed"); return 0; }
    pid = g_pid; at = a;
    if (a) L("data space: fruitymusic.hapring at %llx (%u bytes)", (unsigned long long)a, HAP_BYTES);
    else { fail_t = now_s(); L("haptics: data space: %s", fb_code_err(st)); }
    return a;
}
uint64_t game_haptics_ring(void) { return g_hap_ring; }
int game_haptics_io(uint32_t off, void *buf, uint32_t n, int write) {
    uint64_t r = g_hap_ring;
    if (!r || off + n > HAP_BYTES) return -1;
    return write ? wr(r + off, buf, n) : rd(r + off, buf, n);
}
int game_haptics_dev(hap_dev *d) {   // the game's haptics output as it is now (for the log): 0 ok
    memset(d, 0, sizeof *d); d->submix = -1;
    if (!(d->dev = r64(HAP_DEV))) return -1;
    uint16_t idx = 0xFFFF;
    if (rd(d->dev + DEV_AO2, &d->ao2, 1) || rd(d->dev + DEV_HCONN, &d->conn, 1) || rd(d->dev + DEV_HPORT, &d->port, 8) ||
        rd(d->dev + DEV_HPCM, &d->pcm, 8) || rd(d->dev + DEV_HTYPE, &d->type, 2) || rd(d->dev + DEV_HCH, &d->ch, 4) ||
        rd(HAP_SUBMIX, &idx, 2) || rd(d->dev + 0x14, &d->subs, 4)) return -1;
    d->submix = (int16_t)idx;
    return 0;
}
int game_haptics_hook(int on) {   // 0 ok (in / out), -1 not done
    uint8_t cur[8], jmp[8];
    if (code_rw(HAP_SITE, cur, 8, 0)) { L("haptics: call site unreadable: %s", on ? "not hooked" : "left as it is"); return -1; }
    if (!on) {
        uint64_t r = g_hap_ring;
        if (r) { uint32_t z = 0; wr(r, &z, 4); }   // (the ring off first: a grain in flight goes out untouched)
        g_hap_ring = 0;
        if (!g_hap_cave) return 0;
        int32_t rel = (int32_t)(g_hap_cave - (HAP_CALL + 5));
        memcpy(jmp, HAP_ORIG, 4); memcpy(jmp + 4, &rel, 4);
        if (!memcmp(cur, jmp, 8)) {
            if (code_rw(HAP_SITE, (void *)HAP_ORIG, 8, 1) || code_rw(HAP_SITE, cur, 8, 0) || memcmp(cur, HAP_ORIG, 8)) { L("haptics: restore failed"); return -1; }
            L("haptics: hook out (call %llx back to the game's)", (unsigned long long)HAP_CALL);
        } else if (memcmp(cur, HAP_ORIG, 8)) L("haptics: the call at %llx isn't ours any more: left alone", (unsigned long long)HAP_CALL);
        return 0;
    }
    if (strchr(g_skip, 'h')) { static int said; if (!said++) L("haptics: left out (skip=h)"); return -1; }
    if (memcmp(cur, HAP_ORIG, 4)) {   // (not mov edx, r14d; call: another game build, or someone else's patch)
        L("haptics: unexpected bytes at %llx (%02x %02x %02x %02x %02x %02x %02x %02x): not hooked", (unsigned long long)HAP_SITE,
          cur[0], cur[1], cur[2], cur[3], cur[4], cur[5], cur[6], cur[7]);
        return -1;
    }
    uint64_t ring = hap_data(), cave = HAP_CAVE;
    if (!ring || !cave) { L("haptics: no %s space: not hooked", ring ? "code" : "data"); return -1; }
    int64_t rel64 = (int64_t)cave - (int64_t)(HAP_CALL + 5);
    if (rel64 != (int32_t)rel64) { L("haptics: cave %llx out of call reach: not hooked", (unsigned long long)cave); return -1; }
    int32_t rel = (int32_t)rel64;
    memcpy(jmp, HAP_ORIG, 4); memcpy(jmp + 4, &rel, 4);
    if (memcmp(cur, HAP_ORIG, 8) && memcmp(cur, jmp, 8)) {   // the call goes somewhere else: someone else's hook
        int32_t r; memcpy(&r, cur + 4, 4);
        L("haptics: the call at %llx goes to %llx (someone else's): not hooked", (unsigned long long)HAP_CALL, (unsigned long long)(HAP_CALL + 5 + r));
        return -1;
    }
    uint8_t code[HAP_TPL_N], have[HAP_TPL_N];
    hap_code(code, ring, HAP_STUB);
    if (code_rw(cave, have, sizeof have, 0)) { L("haptics: cave block unreadable"); return -1; }
    if (memcmp(have, code, sizeof code)) {
        if (!blk_free(have, sizeof have)) { L("haptics: cave block holds something else: not hooked"); return -1; }
        if (code_rw(cave, code, sizeof code, 1) || code_rw(cave, have, sizeof have, 0) || memcmp(have, code, sizeof have)) { L("haptics: cave write failed"); return -1; }
    }
    uint32_t hdr[3];   // ring off, nothing queued (at the cave's read position: an earlier run's cave may still be reading)
    if (rd(ring, hdr, sizeof hdr)) { L("haptics: ring unreadable"); return -1; }
    hdr[0] = 0; hdr[1] = hdr[2];
    if (wr(ring, hdr, 8)) { L("haptics: ring unwritable"); return -1; }
    if (memcmp(cur, jmp, 8) && (code_rw(HAP_SITE, jmp, 8, 1) || code_rw(HAP_SITE, cur, 8, 0) || memcmp(cur, jmp, 8))) { L("haptics: call write failed"); return -1; }
    g_hap_cave = cave; g_hap_ring = ring;
    char port[200]; haptics_port_text(port, sizeof port);
    L("haptics: hook in (call %llx -> cave %llx, %u bytes; ring %llx, %u frames) - %s", (unsigned long long)HAP_CALL, (unsigned long long)cave,
      HAP_TPL_N, (unsigned long long)ring, HAP_RING_N, port);
    return 0;
}

// HD Haptics, vehicle only: where the vehicle radios playing the haptics' station are (NOTES.md: "HD Haptics, vehicle
// only"). Plain reads, the game's own pieces: the listeners and the emitter position as the radio emitter's priority
// (0x79EFE0) uses them, the station's emitter list (0x1243AE5..0x1243B8B), the emitter's own fade (0x124468E).
#define LST_BASE     0xD1725C0ull   // (game fact: lea at 0x79F088 / 0x79F103)
#define LST0_W       0xD173630ull   // f32 group 0's weight: used when > 1e-5 (0x79F05B)
#define LST0_N       0xD172830ull   // u32 its count (0x79F075; at most 8 used, 0x79F095)
#define LST0_POS     (LST_BASE + 0x1B0)    // vec4 positions, stride 0x80 (0x79F0A0)
#define LST1_W       0xD174690ull   // group 1 (0x79F0DF / 0x79F0F9 / 0x79F11B)
#define LST1_N       0xD173890ull
#define LST1_POS     (LST_BASE + 0x1210)
#define EM_ENTITY    0x3E8u         // u64 the vehicle (0x79EFE9)
#define EM_POS       0x3F0u         // vec4 the position with no entity (0x2C15EBD)
#define EM_FADE      0x3B8u         // f32 the radio's own linear level, 1 = full (0x124468E, 0x1243BD1)
#define ST_EM_N      0x35Cu         // u32 a station's emitters (listeners): count, u64 data at +0x360 (0x1243B8B)
#define ST_EM        0x360u
static int fin(float x) { return x > -1e30f && x < 1e30f; }   // (false for NaN and inf; the SDK's isfinite warns)
static int em_pos(uint64_t E, float p[3]) {   // the emitter's world position, as vfunc +0x48 (0x2C15E90): 0 ok
    uint64_t ent = r64(E + EM_ENTITY); uint8_t b[16];
    if (rd(ent ? ent + 0x70 : E + EM_POS, b, 16)) return -1;
    memcpy(p, b, 12);
    if (ent) { int16_t sx, sy; memcpy(&sx, b + 12, 2); memcpy(&sy, b + 14, 2); p[0] += 32.0f * sx; p[1] += 32.0f * sy; }   // (packed: 32 m cells)
    return fin(p[0]) && fin(p[1]) && fin(p[2]) ? 0 : -1;
}
static float listener_d2(const float p[3]) {   // squared distance to the nearest listener (0x79F05B..0x79F143); < 0 none
    static const struct { uint64_t w, n, pos; } G[2] = { { LST0_W, LST0_N, LST0_POS }, { LST1_W, LST1_N, LST1_POS } };
    float best = -1;
    for (int g = 0; g < 2; g++) {
        float w = 0; uint32_t n = r32(G[g].n);
        if (rd(G[g].w, &w, 4) || !(w > 1e-5f)) continue;
        for (uint32_t i = 0; i < n && i < 8; i++) {
            float l[4]; if (rd(G[g].pos + i * 0x80ull, l, 16)) break;
            float dx = p[0] - l[0], dy = p[1] - l[1], dz = p[2] - l[2], d2 = dx * dx + dy * dy + dz * dz;
            if (fin(d2) && (best < 0 || d2 < best)) best = d2;
        }
    }
    return best;
}
static float em_fade(uint64_t E) { float f = 1; if (rd(E + EM_FADE, &f, 4) || !(f >= 0 && f <= 4)) f = 1; return f; }
int game_haptics_vsense(int source, hap_vsense *s) {
    s->in_car = 0; s->dist = -1; s->fade = 1; s->duck = -1; s->cars = 0;
    if (!g_radio) return -1;
    float duck; if (!haptics_duck(&duck)) s->duck = duck;
    uint8_t on = 0;
    if (in_vehicle()) {   // your vehicle: its radio (the player's radio, which is what the haptics follow)
        uint64_t V = veh_emitter(0);
        if (V && !rd(V + EM_ON, &on, 1) && on) { s->in_car = 1; s->cars = 1; s->fade = em_fade(V); }
        return 0;
    }
    // on foot: the vehicles among the emitters playing the station the haptics follow
    uint64_t st = source == HAPTICS_STATION ? game_tuned() : source == HAPTICS_LIBRARY ? g_station : 0;
    uint32_t n = st ? r32(st + ST_EM_N) : 0; uint64_t list = n ? r64(st + ST_EM) : 0, em[64];
    if (!list || n > 64 || rd(list, em, n * 8ull)) return 0;
    float best = -1;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t E = em[i]; float p[3];
        if (!E || r64(E) != EM_VEH_VT || rd(E + EM_ON, &on, 1) || !on || r64(E + EM_PLAYING) != st || em_pos(E, p)) continue;
        float d2 = listener_d2(p);
        if (d2 < 0) continue;
        s->cars++;
        if (best < 0 || d2 < best) { best = d2; s->fade = em_fade(E); }
    }
    if (best >= 0) s->dist = sqrtf(best);
    return 0;
}

// ---- the on-foot station wheel without headphones ----
// The engine's action builder 0x637E6D0 adds the on-foot radio actions (0x585C293B wheel: hold d-pad left
// INPUT_PLAYER_MENU; 0x07C46049 on/off; 0xE6C15332 next station) only when the local ped's component 7 holds
// HeadphoneType = standard (0x6381060 / 0x638109D). The 36-byte guard after the component lookup starts with a jmp to
// a cave (phoned's code space) with the same checks plus our flag (data space): flag set -> straight to the three adds
// (0x63810A7); flag 0 -> the original exits and the native lookup with the same rax/edx (0x638108A), else on after
// the guard. rax, rdx and the flags are as the original leaves them; rcx is saved below the red zone.
// Notes: scratch/wheel-gate-re.md. Older builds rewrote the 36 bytes in place (WG_OLD: their flag at a fixed place).
#define WG_SITE      0x6380FFEull
#define WG_FLAG      data_ptr(0x7C)    // u8, the first byte after the mailbox's power entry
#define WG_ADDS      0x63810A7ull
#define WG_NATIVE    0x638108Aull
#define WG_CAVE      cave_at(3, "fruitymusic.wgate", 0x50, WG_SITE)
static const uint8_t WG_ORIG[36] = {
    0x48, 0x85, 0xC0, 0x0F, 0x84, 0xEC, 0x00, 0x00, 0x00,            // test rax, rax; je 0x63810F3
    0x83, 0xB8, 0x54, 0x01, 0x00, 0x00, 0x00, 0x0F, 0x84, 0xDF, 0x00, 0x00, 0x00,   // cmp [rax+0x154], 0; je
    0x8B, 0x90, 0xD0, 0x02, 0x00, 0x00, 0x85, 0xD2, 0x0F, 0x84, 0xD1, 0x00, 0x00, 0x00 };  // edx = [rax+0x2D0]; je
static const uint8_t WG_OLD[36] = {
    0x80, 0x3D, 0xB7, 0x5E, 0x84, 0x08, 0x00,                        // cmp byte [0xEBC6EBC], 0
    0x0F, 0x85, 0x9C, 0x00, 0x00, 0x00,                              // jne 0x63810A7 (the three adds)
    0x31, 0xD2, 0x48, 0x85, 0xC0, 0x74, 0x78,                        // xor edx, edx; test rax, rax; je 0x638108A
    0x39, 0x90, 0x54, 0x01, 0x00, 0x00, 0x74, 0x70,                  // cmp [rax+0x154], edx; je 0x638108A
    0x0B, 0x90, 0xD0, 0x02, 0x00, 0x00, 0x74, 0x68 };                // or edx, [rax+0x2D0]; je 0x638108A
static unsigned wg_code(uint8_t *c, uint64_t cave, uint64_t flag) {
    unsigned n = 0;
#define B(...) do { const uint8_t t_[] = { __VA_ARGS__ }; memcpy(c + n, t_, sizeof t_); n += sizeof t_; } while (0)
#define REL(to) do { int32_t r_ = (int32_t)((int64_t)(to) - (int64_t)(cave + n + 4)); memcpy(c + n, &r_, 4); n += 4; } while (0)
    B(0x48, 0x8D, 0x64, 0x24, 0x80);                     // lea rsp, [rsp - 0x80] (past the red zone; no flags)
    B(0x51, 0x48, 0xB9); memcpy(c + n, &flag, 8); n += 8; // push rcx; mov rcx, imm64 flag
    B(0x80, 0x39, 0x00, 0x59);                           // cmp byte [rcx], 0; pop rcx
    B(0x48, 0x8D, 0xA4, 0x24, 0x80, 0x00, 0x00, 0x00);   // lea rsp, [rsp + 0x80]
    B(0x0F, 0x85); REL(WG_ADDS);                         // jne adds
    B(0x31, 0xD2, 0x48, 0x85, 0xC0, 0x0F, 0x84); REL(WG_NATIVE);           // xor edx, edx; test rax, rax; je native
    B(0x39, 0x90, 0x54, 0x01, 0x00, 0x00, 0x0F, 0x84); REL(WG_NATIVE);     // cmp [rax+0x154], edx; je native
    B(0x0B, 0x90, 0xD0, 0x02, 0x00, 0x00, 0x0F, 0x84); REL(WG_NATIVE);     // or edx, [rax+0x2D0]; je native
    B(0xE9); REL(WG_SITE + 36);                          // on after the guard
#undef B
#undef REL
    return n;
}
static int g_wg_in;
static uint8_t g_wg_jmp[5];
static int wheel_gate(int on) {               // 0 ok; the jmp stays in (with the flag 0 the cave is the original)
    uint8_t f = on ? 1 : 0;
    if (!on) { if (g_wg_in) { wr(WG_FLAG, &f, 1); L("foot wheel: off"); } return 0; }
    if (!g_wg_in) {
        uint64_t cave = WG_CAVE, flag = WG_FLAG;
        if (!cave || !flag) { L("foot wheel: no code / data space"); return -1; }
        uint8_t code[0x50], have[0x50], cur[36];
        unsigned n = wg_code(code, cave, flag);
        int32_t r = (int32_t)(cave - (WG_SITE + 5)); g_wg_jmp[0] = 0xE9; memcpy(g_wg_jmp + 1, &r, 4);
        if (code_rw(WG_SITE, cur, sizeof cur, 0) || code_rw(cave, have, sizeof have, 0)) { L("foot wheel: site / cave unreadable"); return -1; }
        int orig = !memcmp(cur, WG_ORIG, sizeof cur), old = !memcmp(cur, WG_OLD, sizeof cur),
            ours = !memcmp(cur, g_wg_jmp, 5) && (!memcmp(cur + 5, WG_ORIG + 5, 31) || !memcmp(cur + 5, WG_OLD + 5, 31));
        if (!orig && !old && !ours) { L("foot wheel: unexpected bytes at %llx: not changed", (unsigned long long)WG_SITE); return -1; }
        if (memcmp(have, code, n)) {
            if (!blk_free(have, sizeof have)) { L("foot wheel: cave block holds something else"); return -1; }
            if (code_rw(cave, code, n, 1) || code_rw(cave, have, n, 0) || memcmp(have, code, n)) { L("foot wheel: cave write failed"); return -1; }
        }
        if (wr(flag, &f, 1)) return -1;
        if (!ours && (code_rw(WG_SITE, g_wg_jmp, 5, 1) || code_rw(WG_SITE, cur, 5, 0) || memcmp(cur, g_wg_jmp, 5))) { L("foot wheel: site write failed"); return -1; }
        L("foot wheel: guard in (%llx -> cave %llx%s)", (unsigned long long)WG_SITE, (unsigned long long)cave, old ? ", an older build's guard replaced" : "");
        g_wg_in = 1;
    }
    if (wr(WG_FLAG, &f, 1)) return -1;
    L("foot wheel: on (hold d-pad left; the game re-reads it when the on-foot actions are rebuilt)");
    return 0;
}
static void wheel_gate_out(void) {
    uint8_t z = 0, cur[36];
    if (!g_wg_in) return;
    wr(WG_FLAG, &z, 1);
    if (!code_rw(WG_SITE, cur, sizeof cur, 0) && !memcmp(cur, g_wg_jmp, 5)) {
        if (!memcmp(cur + 5, WG_ORIG + 5, 31)) code_rw(WG_SITE, (void *)WG_ORIG, 5, 1);   // the jmp out: the original again
        else code_rw(WG_SITE, (void *)WG_ORIG, sizeof WG_ORIG, 1);                         // (after an older build's guard)
    }
    g_wg_in = 0;
    L("foot wheel: guard out");
}

// ---- a script native through FruitBasket's script-thread hook (phoned's nt.asm NCREQ block) ----
// Diagnostic for pedswap: handler fn(ctx) runs on the game's script thread; 0 ok (ret filled), < 0 failed.
// The block's address is in phoned/ctl ("ctl <hex> <layout>", FruitBasket's proto.h FB_CTL_FILE). FruitBasket 0.2.3 moved
// it: 0.2.2 and older had it at 0xE7C2000, which is the game's own memory (FruitBasket issue #8), and write no
// phoned/ctl - so without it, no native calls at all.
static uint64_t g_ctl;
static uint64_t game_ctl(void) {
    if (g_ctl) return g_ctl;
    FILE *f = fopen("/data/fruitbasket/phoned/ctl", "r"); if (!f) return 0;
    unsigned long long a = 0; if (fscanf(f, "ctl %llx", &a) != 1) a = 0; fclose(f);
    return g_ctl = a;
}
#define NC_REQ   (game_ctl() + 0xe40)
#define NC_ARGC  (game_ctl() + 0xe44)
#define NC_FN    (game_ctl() + 0xe48)
#define NC_RET   (game_ctl() + 0xe50)
#define NC_ARGS  (game_ctl() + 0x650)
int game_native(uint64_t fn, int argc, const uint64_t *args, uint64_t ret[3]) {
    if (argc < 0 || argc > 16 || !fn) return -1;
    {   // phoned 0.2.9+: through its queue (it alone writes the block; ours raced it); older: the block directly
        uint64_t r3[3] = {0};
        int st = fb_native_ex("fruitymusic", fn, args, argc, r3, PH_NATIVE_ANY_TIME | PH_NATIVE_WAIT(5), 0, NULL, NULL);
        if (st == PH_NATIVE_OK) { if (ret) memcpy(ret, r3, sizeof r3); return 0; }
        if (st != PH_NATIVE_OLDHOST) { L("native call %llx: %s (%d)", (unsigned long long)fn, fb_native_err(st), st); return -4; }
    }
    if (!game_ctl()) { static int said; if (!said++) L("native calls: off (no phoned/ctl: FruitBasket 0.2.3 or newer is needed)"); return -5; }
    uint32_t r = r32(NC_REQ);
    if (r == 1 || r == 2) return -2;            // one in flight
    uint64_t z[3] = {0};
    if (wr(NC_RET, z, sizeof z) || (argc && wr(NC_ARGS, args, 8ull * argc)) || wr(NC_FN, &fn, 8)) return -3;
    uint32_t n = (uint32_t)argc, one = 1;
    if (wr(NC_ARGC, &n, 4) || wr(NC_REQ, &one, 4)) return -3;
    for (int i = 0; i < 100; i++) {
        struct timespec ts = { 0, 10000000 }; nanosleep(&ts, NULL);
        if (r32(NC_REQ) == 3) { rd(NC_RET, ret, 24); return 0; }
    }
    uint32_t zero = 0;
    if (r32(NC_REQ) == 1) wr(NC_REQ, &zero, 4);   // never picked up: withdraw it
    return -4;
}

// ---- getting in / out: the radio you get to plays the station the one you left played ----
// veh = 1: the vehicle's radio (on, tuned to st); 0: the on-foot radio (through the helper). 0 ok, < 0 not done.
int game_follow(uint64_t st, int veh) {
    if (!st || !g_radio) return -1;
    uint64_t E = veh ? veh_emitter(0) : ped_emitter();
    if (!E) return -2;
    if (!veh) { int r = foot_request(E, st, 1); if (r == 0) wheel_gate(1); return r < 0 ? -3 : 0; }
    if (r64(E) != EM_VEH_VT) return -4;
    uint32_t v = 1;
    int ro = req_top(E, EM_ON_LIST, &v, 4, 0x14, 4), rs = req_top(E, EM_ST_LIST, &st, 8, 0x18, 4);
    return ro < 0 || rs < 0 ? -3 : 0;
}

// On foot: a station picked on the game's own wheel (headphones) is the game's request beside ours; ours (priority 11,
// above the no-headphones off) would keep winning, so a game station request newer than ours is taken over as ours.
// 1 taken over, 0 nothing newer, < 0 not readable.
int game_foot_adopt(void) {
    uint8_t inv = 0;
    if (!g_radio || (inv = (uint8_t)in_vehicle())) return -1;   // (ours in the list: the helper is in)
    uint64_t E = ped_emitter(); if (!E) return -1;
    struct { uint32_t cap, count; uint64_t data; } h;
    if (rd(E + EM_ST_LIST, &h, sizeof h) || !h.data || !h.count || h.count > 8) return -1;
    struct { uint64_t st; uint32_t t, owner; int32_t prio; uint8_t a, b; uint16_t pad; } e[8];
    if (rd(h.data, e, h.count * 0x18ull)) return -1;
    int ours = -1, nw = -1;
    for (uint32_t i = 0; i < h.count; i++) if (e[i].owner == FOOT_OWNER) ours = (int)i;
    if (ours < 0) return 0;
    for (uint32_t i = 0; i < h.count; i++)
        if ((int)i != ours && e[i].st && e[i].st != e[ours].st && (int32_t)(e[i].t - e[ours].t) > 0 && (nw < 0 || (int32_t)(e[i].t - e[nw].t) > 0)) nw = (int)i;
    if (nw < 0) return 0;
    L("foot radio: the game's wheel picked %llx (owner %x): taken over", (unsigned long long)e[nw].st, e[nw].owner);
    return foot_request(E, e[nw].st, 1) == 0 ? 1 : -2;
}

// The radio you are not using, pre-tuned to the station the one you use plays, so getting in / out starts on it at once
// (no blip of the other radio's own station, no retune gap). In a vehicle: the on-foot radio gets our request (on, st)
// without waiting: it is applied on its first update (the on-foot radio is not updated in a vehicle: it is when you are
// out). On foot: the player's vehicle (the last one; R_VEH) gets its station list's top entry (its power is left alone:
// a parked car stays as it is). 1 written, 0 already there, < 0 not done.
int game_prearm(uint64_t st, int veh) {
    static uint64_t ped_E, ped_st, veh_E, veh_st; static int ped_bad;
    if (!st || !g_radio) return -1;
    if (veh) {
        uint64_t E = ped_emitter();
        if (!E || ped_bad || foot_hook()) return -2;
        if (E == ped_E && st == ped_st) return 0;
        uint32_t sa[2]; if (rd(FOOT_MB + 8, sa, 8)) return -3;
        if (sa[0] != sa[1] && E == ped_E) {   // an earlier one outstanding (the on-foot radio is not updated in a vehicle):
            struct { uint64_t st; uint32_t t, owner; int32_t prio; uint8_t a, b; uint16_t pad; } se = { st, 0xFFFFFFFFu, FOOT_OWNER, FOOT_PRIO, 0, 0, 0 };
            if (wr(FOOT_MB + 0x10, &se, 0x18)) return -3;   // its station replaced in place (not read while not updated)
            if (r32(FOOT_MB + 0xC) == sa[0]) { ped_E = 0; return -4; }   // picked up meanwhile: post anew next time
        } else {
            struct { uint64_t st; uint32_t t, owner; int32_t prio; uint8_t a, b; uint16_t pad; } se = { st, 0xFFFFFFFFu, FOOT_OWNER, FOOT_PRIO, 0, 0, 0 };
            struct { uint32_t v, t, owner; int32_t prio; uint8_t a, b; uint16_t pad; } pe = { 1u, 0xFFFFFFFFu, FOOT_OWNER, FOOT_PRIO, 0, 0, 0 };
            uint32_t seq = ++g_foot_seq;
            if (wr(FOOT_MB, &E, 8) || wr(FOOT_MB + 0x10, &se, 0x18) || wr(FOOT_MB + 0x28, &pe, 0x14) || wr(FOOT_MB + 8, &seq, 4)) { ped_bad = 1; return -3; }
        }
        ped_E = E; ped_st = st;
        L("prearm: on-foot radio -> %llx (applied when you get out)", (unsigned long long)st);
        return 1;
    }
    ped_E = 0;   // on foot: the next vehicle stint posts afresh
    uint64_t E = veh_emitter(0);
    if (!E || r64(E) != EM_VEH_VT) return -2;
    struct { uint32_t cap, count; uint64_t data; } h;
    if (rd(E + EM_ST_LIST, &h, sizeof h) || !h.data) return -3;
    uint64_t top = h.count ? r64(h.data) : 0;
    if (top == st) { veh_E = E; veh_st = st; return 0; }
    if (E == veh_E && st == veh_st) return 0;   // written once; the game put its own back: leave it (getting in follows)
    int r = req_top(E, EM_ST_LIST, &st, 8, 0x18, 4);
    veh_E = E; veh_st = st;
    L("prearm: vehicle radio %llx -> %llx (%d)", (unsigned long long)E, (unsigned long long)st, r);
    return r < 0 ? r : 1;
}

// ---- the vehicle's radio off (ours), and given back ----
// Off: the power request list's top entry (the game's own, usually the vehicle default owner 3 prio 3) set to off; its
// value before is kept to give back. With no entry: one of ours (owner -1), taken out again when given back.
// In a vehicle the game's radio-active flag (R_ON, 0x6C7FC0 -> 0x6C8BDE) latches: with the vehicle's radio not on it
// returns its own last value while robj+0x100B is set (set getting in, 0x6167FA9 / 0x616B860, and kept as long as R_VEH
// is, 0x6CCF7C), so the radio's off (E+0x3D7 0) is not heard: the station plays on. With the radio off, R_ON cleared
// once stays clear (the latch only holds a 1). Owner = (t, owner, prio) of the entries we changed.
#define CP_MAX 4
static struct { uint64_t E, data; int n, added; uint32_t id[CP_MAX][3], orig[CP_MAX]; } g_cp;
static int car_release(void) {   // our change of the vehicle's radio undone: 0 done / nothing to do, < 0 not (forgotten)
    if (!g_cp.E) return 0;
    uint64_t E = g_cp.E; int added = g_cp.added, n = g_cp.n; g_cp.E = 0;
    struct { uint32_t cap, count; uint64_t data; } h;
    if (r64(E) != EM_VEH_VT || rd(E + EM_ON_LIST, &h, sizeof h) || !h.data || h.count > 64) { L("vehicle radio: gone, nothing to give back"); return -2; }
    uint32_t e[5];
    if (added) {   // ours: on again (as it was), then out once the radio is on (count 0: the radio stays as it is)
        if (h.count != 1 || h.data != g_cp.data || rd(h.data, e, sizeof e) || memcmp(e + 1, g_cp.id[0], 12)) return 0;
        uint32_t one = 1; uint8_t on = 0;
        if (wr(h.data, &one, 4)) return -3;
        for (int i = 0; i < 40 && !on; i++) { struct timespec ts = { 0, 5000000 }; nanosleep(&ts, NULL); rd(E + EM_ON, &on, 1); }
        if (on && !rd(E + EM_ON_LIST, &h, sizeof h) && h.count == 1 && h.data == g_cp.data && !rd(h.data, e, sizeof e) &&
            !memcmp(e + 1, g_cp.id[0], 12)) { uint32_t z = 0; wr(E + EM_ON_LIST + 4, &z, 4); L("vehicle radio: given back (on, our request out)"); }
        else L("vehicle radio: given back (on; our request left in: the radio did not update)");
        return 0;
    }
    int k = 0;
    for (uint32_t i = 0; i < h.count; i++) {
        if (rd(h.data + i * 0x14ull, e, sizeof e)) return -3;
        for (int j = 0; j < n; j++)
            if (!memcmp(e + 1, g_cp.id[j], 12) && e[0] == 2 && g_cp.orig[j] != 2) { wr(h.data + i * 0x14ull, &g_cp.orig[j], 4); k++; }
    }
    L("vehicle radio: given back (%d request%s as the game had %s)", k, k == 1 ? "" : "s", k == 1 ? "it" : "them");
    return 0;
}
int game_car_power(int on) {   // 0: the player's vehicle's radio off (0 = off and silent); 1: given back to the game
    if (on) return car_release();
    uint64_t V = g_radio ? veh_emitter(0) : 0;
    if (!V || r64(V) != EM_VEH_VT) return -2;
    if (g_cp.E && g_cp.E != V) car_release();   // another vehicle's: given back first
    struct { uint32_t cap, count; uint64_t data; } h;
    if (rd(V + EM_ON_LIST, &h, sizeof h) || !h.data || h.count > 64 || h.cap > 64) return -3;
    uint32_t e[5], off = 2;
    if (h.count) {
        if (rd(h.data, e, sizeof e)) return -3;
        if (g_cp.E != V || g_cp.added) { memset(&g_cp, 0, sizeof g_cp); g_cp.E = V; }
        int j = 0;
        while (j < g_cp.n && memcmp(e + 1, g_cp.id[j], 12)) j++;
        if (j == g_cp.n) {   // a top entry not seen yet: kept (the oldest dropped when full)
            if (j == CP_MAX) { memmove(g_cp.id, g_cp.id + 1, sizeof g_cp.id[0] * (CP_MAX - 1)); memmove(g_cp.orig, g_cp.orig + 1, sizeof g_cp.orig[0] * (CP_MAX - 1)); j--; }
            else g_cp.n++;
            memcpy(g_cp.id[j], e + 1, 12); g_cp.orig[j] = e[0];
        }
        g_cp.data = h.data;
        if (e[0] != 2 && (wr(h.data, &off, 4) || r64(V + EM_ON_LIST + 8) != h.data)) return -3;
    } else {
        if (g_cp.E) car_release();
        if (req_top(V, EM_ON_LIST, &off, 4, 0x14, 4) < 0 || rd(V + EM_ON_LIST, &h, sizeof h) || rd(h.data, e, sizeof e)) return -3;
        memset(&g_cp, 0, sizeof g_cp); g_cp.E = V; g_cp.data = h.data; g_cp.added = 1; g_cp.n = 1; memcpy(g_cp.id[0], e + 1, 12);
    }
    for (int i = 0; i < 40; i++) {   // within a few frames: the radio off, then the latched flag cleared
        uint8_t eon = 1, ron = 1; rd(V + EM_ON, &eon, 1); rd(g_radio + R_ON, &ron, 1);
        if (!eon && !ron) { L("vehicle radio: off (E %llx)", (unsigned long long)V); return 0; }
        if (!eon) { uint8_t z = 0; wr(g_radio + R_ON, &z, 1); }
        struct timespec ts = { 0, 5000000 }; nanosleep(&ts, NULL);
    }
    uint8_t eon = 1; rd(V + EM_ON, &eon, 1);
    L("vehicle radio: not off within 200 ms (on %u)", eon);
    return -4;
}

// ---- the car you got out of keeps playing our station (Settings "On foot" Off) ----
// Getting out, the game's radio update (0x6C8C82 [PLAYER_VEH] = 0 -> 0x6CA836) looks up the radio of the vehicle you
// were in (R_VEH, still the old one) and asks it (vtable slot +0x60 = 0x3D1D300: [E+0x1C8] and its sound handle live,
// 0xAFC510) whether it is playing a sound. Only when it is not does it post an off request (0x6CA93E..0x6CA969: power
// 2, owner -1, priority 4 from 0x9EB1660, into 0x1B3A420 -> the power insert 0x3647A00 at 0x1B3A659). A car audibly
// playing our station is left on. Then R_VEH follows [PLAYER_VEH] (0xC79890 at 0x6C8CF3), so it is 0 on foot: the
// car's radio is remembered while you are in it (game_parked_arm) and checked by that pointer afterwards.
// If the off request was posted anyway (no live sound at that moment), it is turned back to on in the first 2 s
// (game_parked), and put back to off on stop (parked_restore).
static struct { uint64_t E, ent, st; double t0, t_arm; } g_pk;
static struct { uint64_t E, data; uint32_t id[3]; } g_pk_keep;
static int st_lists(uint64_t st, uint64_t E) {   // E among the station's emitters (0x1243B8B): 1 yes, 0 no, -1 unreadable
    uint32_t n = r32(st + ST_EM_N); uint64_t list = n ? r64(st + ST_EM) : 0, em[64];
    if (!n) return 0;
    if (!list || n > 64 || rd(list, em, n * 8ull)) return -1;
    for (uint32_t i = 0; i < n; i++) if (em[i] == E) return 1;
    return 0;
}
int game_parked_arm(uint64_t st) {   // in a vehicle: its radio remembered when it plays st (1), else forgotten (0)
    // getting out, the game's own state flips first (it says "not in a vehicle", the player's tuned station goes, the
    // car's flags move) a few hundred ms before we see you're out: the car remembered in the last 1.5 s stays
    // remembered, so the exit itself can't make us forget it
    int keep = g_pk.E && g_pk.st == st && now_s() - g_pk.t_arm < 1.5;
    if (!g_radio || !st || !in_vehicle()) return keep;
    uint64_t V = veh_emitter(0); uint8_t on = 0;
    if (!V || r64(V) != EM_VEH_VT || rd(V + EM_ON, &on, 1) || !on || r64(V + EM_PLAYING) != st) {
        if (keep) return 1;
        g_pk.E = 0; return 0;
    }
    g_pk.E = V; g_pk.ent = r64(V + EM_ENTITY); g_pk.st = st; g_pk.t0 = 0; g_pk.t_arm = now_s();
    return 1;
}
void game_parked_drop(void) { g_pk.E = 0; }
int game_parked_same(void) {   // in a vehicle: it is the one remembered (1)
    return g_radio && g_pk.E && in_vehicle() && veh_emitter(0) == g_pk.E;
}
static void parked_keep(uint64_t E) {   // the game's exit off request (see above) turned back to on, once per car
    struct { uint32_t cap, count; uint64_t data; } h; uint32_t e[5];
    if (g_pk_keep.E == E || rd(E + EM_ON_LIST, &h, sizeof h) || !h.data || !h.count || h.count > 64 || rd(h.data, e, sizeof e)) return;
    if (e[0] != 2 || e[2] != 0xFFFFFFFFu || e[3] != 4) return;   // not {off, t, owner -1, priority 4}: not the exit request
    uint32_t one = 1;
    if (wr(h.data, &one, 4) || r64(E + EM_ON_LIST + 8) != h.data) return;
    g_pk_keep.E = E; g_pk_keep.data = h.data; memcpy(g_pk_keep.id, e + 1, 12);
    L("parked car: the game turned its radio off as you got out (E %llx): turned back on", (unsigned long long)E);
}
static void parked_restore(void) {
    uint64_t E = g_pk_keep.E; g_pk_keep.E = 0; g_pk.E = 0;
    if (!E || !g_pid) return;
    struct { uint32_t cap, count; uint64_t data; } h; uint32_t e[5], off = 2;
    if (r64(E) != EM_VEH_VT || rd(E + EM_ON_LIST, &h, sizeof h) || h.data != g_pk_keep.data || !h.count || h.count > 64 ||
        rd(h.data, e, sizeof e) || e[0] != 1 || memcmp(e + 1, g_pk_keep.id, 12)) return;   // (gone, or the game moved on)
    if (!wr(h.data, &off, 4)) L("parked car: its radio off again (as the game had it when you got out)");
}
// On foot: the remembered car's radio. 1 plays st, 0 its radio is off, -1 gone (the car despawned or its radio left the
// station's emitters), -2 retuned, -3 none remembered. *dist: metres to it (the game's nearest listener), -1 unknown.
int game_parked(uint64_t st, float *dist) {
    if (dist) *dist = -1;
    uint64_t E = g_pk.E;
    if (!g_radio || !E || !st || st != g_pk.st) return -3;
    if (r64(E) != EM_VEH_VT || r64(E + EM_ENTITY) != g_pk.ent) return -1;
    double t = now_s();
    if (!g_pk.t0) g_pk.t0 = t;
    if (t - g_pk.t0 < 2) parked_keep(E);
    uint8_t on = 0; if (rd(E + EM_ON, &on, 1)) return -1;
    uint64_t pl = r64(E + EM_PLAYING), w = r64(E + EM_WANTED);
    if ((pl && pl != st) || (w && w != st)) return -2;
    if (!on) return 0;
    if (st_lists(st, E) == 0) return -1;
    float p[3];
    if (dist && !em_pos(E, p)) { float d2 = listener_d2(p); if (d2 >= 0) *dist = sqrtf(d2); }
    return 1;
}

// ---- the wheel's icons loaded without the wheel (scratch/icon-load-re.md) ----
// The game streams an icon in only while something holds it (the wheel does while open). A cave runs the request the
// game's own script native makes, 0x1BAC2F0(keys, n, 3, 8, 0), through the native-call block: args[0] = n, args[1..n]
// = keys (copied by the game before it returns), ret[0] = the request entry (0: failed). Never released: the icons
// stay in for the session (~2 MB). Once per run: re-requesting would leak entries.
#define ICONREQ_CAVE cave_at(4, "fruitymusic.iconreq", 0x30, 0)   // (phoned's code space; absolute call: any address)
static const uint8_t ICONREQ_CODE[47] = {   // push rbx; rbx = ctx; rax = [ctx] (args); esi = n; rdi = keys; edx 3; ecx 8; r8d 0;
    0x53, 0x48, 0x89, 0xFB, 0x48, 0x8B, 0x07, 0x8B, 0x30, 0x48, 0x8D, 0x78, 0x08,   // call 0x1BAC2F0; [[ctx+8]] = rax; pop; ret
    0xBA, 0x03, 0x00, 0x00, 0x00, 0xB9, 0x08, 0x00, 0x00, 0x00, 0x45, 0x31, 0xC0,
    0x48, 0xB8, 0xF0, 0xC2, 0xBA, 0x01, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xD0,
    0x48, 0x8B, 0x4B, 0x08, 0x48, 0x89, 0x01, 0x5B, 0xC3 };
static int g_iconreq_done; static uint64_t g_iconreq_entry[2];
static int iconreq_cave(void) {
    uint8_t have[sizeof ICONREQ_CODE]; uint64_t cave = ICONREQ_CAVE;
    if (!cave || code_rw(cave, have, sizeof have, 0)) return -1;
    if (!memcmp(have, ICONREQ_CODE, sizeof have)) return 0;
    if (!blk_free(have, sizeof have)) { L("icons: cave block holds something else"); return -1; }
    if (code_rw(cave, (void *)ICONREQ_CODE, sizeof ICONREQ_CODE, 1) || code_rw(cave, have, sizeof have, 0) ||
        memcmp(have, ICONREQ_CODE, sizeof have)) { L("icons: cave write failed"); return -1; }
    return 0;
}
void game_icon_stat(void) {   // diagnostics: each wheel row's icon (key, slot, texture, pixels) and our requests
    uint64_t rows = g_radio ? r64(g_radio + R_UI_ROWS) : 0; uint16_t c = g_radio ? r16(g_radio + R_UI_COUNT) : 0;
    int in = 0;
    for (uint16_t i = 0; rows && i < c && i < WHEEL_MAX; i++) {
        uint64_t k = r64(rows + i * 0x18ull + 8), o = icon_obj(k), t = icon_texture(k);
        uint16_t sl = o ? r16(o + 6) : 0; if (t && r64(t + 0x18)) in++;
        L("icons: row %2u %08x key %016llx obj %llx slot %u tex %llx px %llx", i, r32(rows + i * 0x18ull), (unsigned long long)k,
          (unsigned long long)o, sl, (unsigned long long)t, (unsigned long long)(t ? r64(t + 0x18) : 0));
    }
    for (int j = 0; j < 2; j++) if (g_iconreq_entry[j])
        L("icons: request %d entry %llx: +0 %016llx ready %u", j, (unsigned long long)g_iconreq_entry[j],
          (unsigned long long)r64(g_iconreq_entry[j]), (unsigned)(r32(g_iconreq_entry[j] + 0xC) >> 8) & 1);
    L("icons: %d of %u in", in, c);
}
int game_icon_load(void) {   // request every wheel row's icon, once per run: 0 done (or already), < 0 not done
    if (g_iconreq_done) return 0;
    if (strchr(g_skip, 'L')) return -1;
    uint64_t rows = g_radio ? r64(g_radio + R_UI_ROWS) : 0; uint16_t c = g_radio ? r16(g_radio + R_UI_COUNT) : 0;
    if (!rows || !c || c > WHEEL_MAX) return -1;
    uint64_t keys[WHEEL_MAX]; int n = 0, out = 0;
    for (uint16_t i = 0; i < c; i++) {
        uint64_t k = r64(rows + i * 0x18ull + 8); uint8_t f = 0; uint64_t t = icon_texture_f(k, &f);
        if (!(t && r64(t + 0x18))) out++;
        if (k && icon_obj(k)) keys[n++] = k;   // (known to the catalog)
    }
    if (!out) { g_iconreq_done = 1; L("icons: all %u in already (an earlier request holds them)", c); return 0; }
    if (!n || iconreq_cave()) return -1;
    g_iconreq_done = 1;   // (from here on never again this run, whatever happens: no request loops)
    for (int b = 0, j = 0; b < n && j < 2; b += 15, j++) {
        uint64_t a[16], ret[3] = {0}; int m = n - b < 15 ? n - b : 15;
        a[0] = (uint64_t)m; memcpy(a + 1, keys + b, 8ull * m);
        int r = game_native(ICONREQ_CAVE, m + 1, a, ret);
        g_iconreq_entry[j] = r ? 0 : ret[0];
        L("icons: requested %d icons (%d..%d): %s, entry %llx", m, b, b + m - 1, r ? "native call failed" : ret[0] ? "ok" : "refused",
          (unsigned long long)g_iconreq_entry[j]);
        if (r || !ret[0]) return -2;
    }
    return 0;
}
