// cover.h - album art for our station's picture, fetched and encoded per track in a background thread.
// Copyright (C) 2026 hadobedo. GPL-3.0-or-later (see LICENSE).
#pragma once
int  cover_start(void (*log)(const char *fmt, ...));
struct source;
void cover_track(const struct source *src, const char *item_id, const char *album_id, const char *name);   // new track: its picture, else the album's, else name's emoji
void cover_stop(void);
int  cover_take(unsigned char *bc7);              // 1: a new picture (256x256 BC7, 65,536 bytes) copied to bc7
void cover_publish(const unsigned char *bc7);    // the picture the phone app shows (COVER_FILE); NULL: none (main thread)
const unsigned char *cover_plain(void);           // the plain radio picture (BC7)
void cover_bc1_to_bc7(const unsigned char *bc1, unsigned char *bc7);   // a 256x256 BC1 icon (tiled) -> BC7 (tiled)
