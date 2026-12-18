// live.h - one station playing: its own thread connects, follows redirects and playlists, takes the song titles out of
// the stream, decodes it (FFmpeg) to 48 kHz stereo and connects again when it drops. The reader never waits.
// GPL-3.0-or-later (see LICENSE).
#pragma once
#include <stdint.h>

typedef struct live live;
enum { LIVE_CONNECTING, LIVE_PLAYING, LIVE_AGAIN, LIVE_FAILED };   // AGAIN: dropped or not answering, tried again by itself.
                                                                   // FAILED: it can't be played; it has given up
live *live_open(const char *url, void (*log)(const char *fmt, ...));   // NULL: no memory, no thread
void  live_close(live *l);      // returns at once (its thread ends and frees the rest by itself)
// n frames, silence for what isn't there yet. Returns how many of them are the station's
long  live_read(live *l, int16_t *out, long n);
int   live_state(live *l, char *why, int wn);         // why: for AGAIN and FAILED, in plain words
int   live_title(live *l, char *out, int n);          // the song heard now ("" unknown). Returns a number that changes with it
void  live_info(live *l, char *out, int n);           // "mp3float 44100 Hz 2 ch"
typedef struct { long dry, drops; double ahead; long got; } live_stats;   // times it ran dry, connections lost, seconds buffered, bytes in
void  live_stat(live *l, live_stats *s);
int   live_threads(void);       // stations' threads still about (tests)
