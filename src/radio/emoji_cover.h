// emoji_cover.h - a cover from a name's emoji, for a song or station with no art of its own. The game's fonts have no
// emoji (FruitBasket takes them out of the text), so "Lo-fi 🌙☕" would show no trace of them; its cover shows them
// instead, big, on the plain radio picture's dark tile. Needs FruitBasket's sdk/emoji (emoji.mk); without it, none.
#pragma once
#include <stdint.h>
// name's first emoji (up to 3) on an n x n dark tile -> rgba (n x n x 4). 0: drawn; -1: no emoji (or no emoji kit)
int emoji_cover(const char *name, uint8_t *rgba, int n);
