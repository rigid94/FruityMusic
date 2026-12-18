// emoji_cover.c - see emoji_cover.h
#include <string.h>
#include "emoji_cover.h"
#ifdef FM_EMOJI
#include "fb_emoji.h"
int emoji_cover(const char *name, uint8_t *rgba, int n) {
    uint32_t keys[3]; char text[4];   // (only the keys are wanted)
    int k = name ? fb_emoji_split(name, text, sizeof text, keys, 3) : 0, have = 0;
    for (int i = 0; i < k; i++) if (fb_emoji_known(keys[i])) keys[have++] = keys[i];
    if (!have) return -1;
    for (int i = 0; i < n * n; i++) { uint8_t *p = rgba + 4 * i; p[0] = 28; p[1] = 28; p[2] = 30; p[3] = 255; }   // (cover.c's plain tile)
    int size = have == 1 ? n * 7 / 16 : have == 2 ? n * 11 / 32 : n * 17 / 64, gap = size / 8;   // (32-pixel emoji: not blown up far)
    int w = have * size + (have - 1) * gap, x = (n - w) / 2, y = (n - size) / 2;
    for (int i = 0; i < have; i++) fb_emoji_rgba(keys + i, 1, rgba, n, n, x + i * (size + gap), y, size);
    return 0;
}
#else
int emoji_cover(const char *name, uint8_t *rgba, int n) { (void)name; (void)rgba; (void)n; return -1; }
#endif
