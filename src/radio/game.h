// game.h - what FruityFish reads and writes in GTA VI (PPSA38500 v01.002.001), besides its station (fbstation.h).
// Copyright (C) 2026 hadobedo. GPL-3.0-or-later (see LICENSE).
#pragma once
#include <stdint.h>
#include <sys/types.h>

typedef void (*game_log_fn)(const char *fmt, ...);

int   game_attach(game_log_fn log);   // finds the game process: 0 ok, -1 not running
pid_t game_pid(void);
int   game_alive(void);               // 1 while the attached process is still the game
double game_age(void);              // seconds since the game started (-1 unknown)
int   game_radio_ready(void);         // 1 once the radio object and its station list exist
// Our station is the SDK's station library's (fbstation.h, main.c); its game object here, for tuning, the on-foot radio
// and the stations list (0: none)
void  game_station_set(uint64_t st);
// On stop: the vehicle's radio, the TV mute hook, the on-foot hooks back as the game had them
void  game_restore(void);
int   game_wheel_open(void);          // 1: the radio wheel is open (or was in the last 2 s: the check flickers). Poll ~50 ms
void  game_tune_tick(void);           // ~50 ms while there is a station: a pending tune finished
uint64_t game_tuned(void);
uint64_t game_wheel_station(int idx);
int   game_media(int *media, int *overall);   // Settings > Audio: Media and Overall (0..10); -1 unknown
int   game_radio_duck(float *gain);           // in-world radio ducking, linear 0..1; -1 unavailable
void  game_beat_diag(void); void game_beat_genre(int idx); void game_beat_bpm(float bpm); void game_dance_diag(int reset); void game_dancewatch(int secs); void game_dancewatch_tick(void);   // diagnostics: the dance checks' fields on our, the tuned and the wheel stations
void  game_catwatch(int secs); void game_catwatch_tick(void);   // diagnostics: mix category levels that move
void  game_radio_duck_info(int *why, float *db, float *media);   // last read (why: 0 ok, 1 category, 2 dB, 3 Media gain, 4 no Media patch and slider not 10)
int   game_media_set(int level);           // Media (0..10): the radio everywhere, the TV; 0 ok   // the wheel's station idx (0: none)
int   game_station_name(uint64_t st, char *name, size_t n);
void  game_track_diag(void);
void  game_peek(uint64_t a, int n);
int   game_mute_hook(int on);          // the TV mute hook in (1) / out (0): 0 ok
uint64_t game_mute_list_addr(void);
#define GAME_MUTE_DECODERS 10
int   game_phys_rw(uint64_t a, void *v, size_t n, int write);   // through the game's page tables (0 ok; -1: not mapped)
int   game_mute_write(const uint64_t *list);   // GAME_MUTE_DECODERS decoder pointers, zero-filled (0 ok)
// HD Haptics: our ring added into the game's PadHaptics output (haptics.c fills the ring). In (1) / out (0): 0 ok.
int   game_haptics_hook(int on);
int   game_station_now(char *station, size_t sn, char *title, size_t tn, char *artist, size_t an, int *el_ms, int *len_ms);
// A game station's wheel art as 256x256 BC7 (the pocket radio's picture): 0 its live icon, 1 the copy saved when it
// was last loaded (DATA_DIR/icons), -1 none. game_icon_cache_tick (~1 s, self-limited) saves the loaded ones.
int   game_station_art(uint64_t st, uint8_t *out);
void  game_icon_cache_tick(void);
// Station picker: the wheel's stations (tab-separated names; *cur = tuned index or -1), the count or -1. game_tune
// switches the player's radio (vehicle, or on foot with foot = 1) to wheel station idx: 0 ok. tunediag logs both radios.
int   game_stations(char *out, size_t n, int *cur);
int   game_tune(int idx, int foot);
uint64_t game_car_station(void);   // in a vehicle: the station its radio wants (0: none)
int   game_foot_adopt(void);   // on foot: the game wheel's newer pick taken over as ours (1)
int   game_overall_set(int v);   // the game's Overall level 0..10 (0 ok)
int   game_car_power(int on);   // 0: the vehicle's radio off, and silent (0 ok); 1: given back as the game had it
// Settings "On foot" Off, out of a car playing our station: that car keeps playing it. game_parked_arm (in a vehicle,
// a few times a second): remembers its radio when it plays st (1). game_parked (on foot): 1 it plays st, 0 its radio is
// off, -1 gone, -2 retuned, -3 none remembered; *dist in metres (-1 unknown). game_parked_same: in that car again.
int   game_parked_arm(uint64_t st);
int   game_parked(uint64_t st, float *dist);
int   game_parked_same(void);
void  game_parked_drop(void);
int   game_prearm(uint64_t st, int veh);   // the radio not in use pre-tuned to st (1 written, 0 already there)
int   game_follow(uint64_t st, int veh);
void  game_icon_stat(void);   // diagnostics: the wheel rows' icons (loaded or not) and our icon requests
int   game_icon_load(void);   // every wheel icon requested (kept in), once per run: 0 done   // getting in / out: the radio you get to plays st (veh: the vehicle's, else on foot)
void  game_tune_diag(void);
extern char g_skip[8];          // attach steps left out (radio.txt skip=): b l i m L h
int   game_foot_radio(int on);       // the game's on-foot (headphones) radio on / off: 0 ok
void  game_foot_mix(int on_foot, uint64_t speaker_station);   // skip the headphone mix for our on-foot playback
void  game_foot_mix_restore(void);   // stock mix again (on stop)
int   game_native(uint64_t fn, int argc, const uint64_t *args, uint64_t ret[3]);   // diagnostic (pedswap): 0 ok
