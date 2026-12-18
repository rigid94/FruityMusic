// emoji_cover.c: a cover from a name's emoji (built with FruitBasket's sdk/emoji). Writes build/emoji_cover.rgba to look at.
#include <assert.h>
#include <stdio.h>
#include "../src/radio/emoji_cover.h"
enum { N = 256 };
static uint8_t px[N * N * 4];
int main(void) {
    assert(emoji_cover("Plain name", px, N) == -1);
    assert(emoji_cover(NULL, px, N) == -1);
    const char *names[] = { "Lo-fi \xf0\x9f\x8c\x99", "Hot \xf0\x9f\x94\xa5 Mix \xf0\x9f\x8e\xb6", "\xf0\x9f\x87\xaf\xf0\x9f\x87\xb5 Tokyo \xe2\x98\x95\xf0\x9f\x8c\xb8\xf0\x9f\x8e\xb5" };
    FILE *f = fopen("build/emoji_cover.rgba", "wb");
    for (int i = 0; i < 3; i++) {
        assert(emoji_cover(names[i], px, N) == 0);
        int lit = 0; for (int j = 0; j < N * N; j++) { assert(px[j * 4 + 3] == 255); lit += px[j * 4] != 28 || px[j * 4 + 1] != 28; }
        assert(lit > N * N / 20);                                  // the emoji are there, on an opaque tile
        fwrite(px, 1, sizeof px, f);
    }
    fclose(f);
    puts("emoji cover: passed");
    return 0;
}
