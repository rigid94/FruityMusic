# FruityMusic - PS5 payload. `make` -> fruitymusic.elf, `make release` -> release/install-fruitymusic.elf (the phone app and the radio in one installer).
# The two names below are the only place the product name lives (APP_NAME reaches the code as -DAPP_NAME).
NAME     ?= fruitymusic
APP_NAME ?= FruityMusic
FRUITBASKET ?= $(abspath FruitBasket)
export FRUITBASKET

# PS5 payload SDK: $(PS5_PAYLOAD_SDK), else the first of these that exists
SDK     ?= $(or $(PS5_PAYLOAD_SDK),$(firstword $(wildcard $(HOME)/.local/opt/ps5-payload-sdk /opt/ps5-payload-sdk)))
ifeq ($(SDK),)
ifneq ($(MAKECMDGOALS),check)
$(error PS5 payload SDK not found: set PS5_PAYLOAD_SDK)
endif
endif
# the SDK runs the host's clang/lld through llvm-config; prefer the unversioned (main) LLVM, which has its lld
LLVM_CONFIG ?= $(shell command -v llvm-config 2>/dev/null)
export LLVM_CONFIG
CC      := $(SDK)/bin/prospero-clang
CFLAGS  := -target x86_64-sie-ps5 -Wl,--build-id=sha1 -O2 -Wall -Wextra -Wno-unused-parameter -DAPP_NAME='"$(APP_NAME)"'

OUT     := $(NAME).elf
SRCS    := src/main.c \
           src/net/net.c \
           src/jellyfin/jf.c src/jellyfin/json.c src/jellyfin/jf_pcm.c \
           src/sources/sources.c src/sources/jellyfin.c src/sources/plex.c src/sources/local.c \
           src/sources/decode.c src/sources/tags.c src/sources/httpio.c \
           src/radio/passthru.c src/radio/game.c src/radio/cover.c src/radio/kwrap.c src/radio/rumble.c \
           src/radio/haptics.c src/radio/hwave.c \
           src/spk/spk.c src/spk/inject.c src/spk/blob.S
# internet radio (src/inet/): its own TLS (BearSSL) and decoders (FFmpeg: sh tools/ffmpeg-libs.sh ps5, once)
include tests/inet/inet.mk
SRCS    += src/inet/inet.c $(INET_SRCS)
# our station on the radio wheel: the SDK's station library (shared with other FruitBasket apps' stations)
include $(FRUITBASKET)/sdk/station.mk
SRCS    += $(FB_STATION_SRC)
# a song or station with no cover but emoji in its name: those as its cover (src/radio/emoji_cover.c), with a FruitBasket
# that has sdk/emoji (the game's fonts have none); without it, the plain radio picture as before
-include $(FRUITBASKET)/sdk/emoji.mk
SRCS    += src/radio/emoji_cover.c $(FB_EMOJI_SRC)
EMOJI_CFLAGS := $(if $(FB_EMOJI_SRC),-DFM_EMOJI $(FB_EMOJI_CFLAGS))
# the speaker service: its own payload ELF, run inside SceShellUI (src/spk/service.c), linked in by blob.S
SPK_ELF := build/spk_service.elf
HDRS    := $(wildcard src/*.h src/*/*.h) $(FRUITBASKET)/sdk/runtime/fbcode.h $(FRUITBASKET)/sdk/runtime/proto.h $(FRUITBASKET)/sdk/runtime/fbstation.h
# every kernel_* call goes through kwrap.c's mutex (the SDK's kernel r/w primitive is not thread-safe)
WRAP    := -Wl,--wrap=kernel_copyin,--wrap=kernel_copyout,--wrap=kernel_proc_copyin,--wrap=kernel_proc_copyout,--wrap=kernel_getlong,--wrap=kernel_get_proc,--wrap=kernel_get_vmem_protection,--wrap=kernel_set_vmem_protection
LIBS    := build/libbearssl.a -L$(FF_PS5)/lib $(FF_LIBS) -lSceNet -lSceSsl -lSceHttp -lSceRandom -lkernel_sys -lpthread -lkernel


.PHONY: all check release clean

all: $(OUT)

HOST_CC ?= cc
# (set before check: its prerequisites are read as the Makefile is)
NASM := $(shell command -v nasm 2>/dev/null)
check: build/inet_test build/station_test build/handover_test build/radio_audio_test build/copy_sync_test build/speaker_test build/rumble_test build/haptics_test build/player_test build/parked_test build/passthru_stall_test $(if $(NASM),build/hapcave.bin) $(if $(FB_EMOJI_SRC),build/emoji_cover_test)
	./build/inet_test
	./build/station_test
	./build/player_test
	./build/parked_test
	./build/haptics_test $(if $(NASM),build/hapcave.bin)
	./build/rumble_test
	./build/speaker_test
	./build/radio_audio_test
	./build/copy_sync_test
	./build/handover_test
	./build/passthru_stall_test
	$(if $(FB_EMOJI_SRC),./build/emoji_cover_test)

build/rumble_test: tests/rumble.c src/radio/rumble.c src/radio/rumble.h src/radio/game.h src/radio/rumble_detect.h
	mkdir -p build
	$(HOST_CC) -std=gnu11 -O2 -Wall -Wextra -Werror -o $@ tests/rumble.c src/radio/rumble.c -lm -pthread

# the player (src/main.c) against a fake music server: picked songs that won't open (tests/player.c)
build/player_test: tests/player.c tests/player_stubs.c tests/inet/fake_inet.c src/main.c $(wildcard src/*.h src/*/*.h) Makefile
	mkdir -p build
	$(HOST_CC) -std=gnu11 -O1 -Wall -Wextra -Wno-unused-parameter -Wno-misleading-indentation -Wno-format-truncation -Werror \
		-DFM_TEST -DAPP_NAME='"$(APP_NAME)"' -DDATA_DIR='"build/player_data"' -Isrc -I$(FRUITBASKET)/sdk/runtime \
		-o $@ tests/player.c tests/player_stubs.c tests/inet/fake_inet.c -lm -pthread

# internet radio in the player: stations, favourites, a dead one, picks back to the music (tests/inet/station.c)
build/station_test: tests/inet/station.c tests/player_stubs.c tests/inet/fake_inet.c src/main.c $(wildcard src/*.h src/*/*.h) Makefile
	mkdir -p build
	$(HOST_CC) -std=gnu11 -O1 -g -Wall -Wextra -Wno-unused-parameter -Wno-misleading-indentation -Wno-format-truncation -Werror \
		-fsanitize=address,undefined -fno-omit-frame-pointer \
		-DFM_TEST -DAPP_NAME='"$(APP_NAME)"' -DDATA_DIR='"build/station_data"' -Isrc -I$(FRUITBASKET)/sdk/runtime \
		-o $@ tests/inet/station.c tests/player_stubs.c tests/inet/fake_inet.c -lm -pthread

# on foot Off, out of a car playing FruityMusic: the parked car keeps playing it (src/parked.h)
build/parked_test: tests/parked.c src/parked.h
	mkdir -p build
	$(HOST_CC) -std=gnu11 -O2 -Wall -Wextra -Werror -o $@ $<

build/radio_audio_test: tests/radio_audio.c src/radio/pcm_history.h src/spk/copy_clock.h
	mkdir -p build
	$(HOST_CC) -std=c11 -O2 -Wall -Wextra -Werror -o $@ $<

# our station's sound moving to a new stream, getting out of the car, the controller copy fading out (simulated rings)
build/handover_test: tests/handover.c src/radio/handover.h src/spk/copy_fade.h
	mkdir -p build
	$(HOST_CC) -std=c11 -O2 -Wall -Wextra -Werror -o $@ $< -lm

# the radio feed as built for the console (passthru.c, kwrap.c) against a fake game in real time: loop stalls of up to
# 100 ms on the follower never make a replacement late; the same stalls forced on the writer are counted as heard (~15 s)
build/passthru_stall_test: tests/passthru_stall.c src/radio/passthru.c src/radio/kwrap.c $(wildcard src/radio/*.h) src/config.h tests/stub/ps5/kernel.h
	mkdir -p build
	$(HOST_CC) -std=gnu11 -O2 -Wall -Wextra -Wno-unused-parameter -Wno-misleading-indentation -Wno-format-truncation -Werror \
		-DPT_TEST -DDATA_DIR='"build"' -Itests/stub -o $@ tests/passthru_stall.c src/radio/passthru.c src/radio/kwrap.c \
		$(WRAP) -lm -pthread

# the car copy against the TV: bursty game delivery, clip changes and a drifting controller clock (8 hours included)
build/copy_sync_test: tests/copy_sync.c src/radio/play_clock.h src/spk/copy_clock.h
	mkdir -p build
	$(HOST_CC) -std=c11 -O2 -Wall -Wextra -Werror -o $@ $< -lm

$(OUT): $(SRCS) $(HDRS) $(SPK_ELF) build/libbearssl.a $(FF_PS5)/lib/libavcodec.a $(FB_EMOJI_DATA) Makefile
	$(CC) $(CFLAGS) $(EMOJI_CFLAGS) -I$(FRUITBASKET)/sdk/runtime $(INET_INC) -I$(FF_PS5)/include -DSPK_ELF='"$(SPK_ELF)"' -o $@ $(SRCS) $(WRAP) $(LIBS)

$(SPK_ELF): src/spk/service.c src/spk/proto.h src/spk/mix.h Makefile
	mkdir -p build
	$(CC) $(CFLAGS) -o $@ src/spk/service.c -lSceAudioOut -lSceUserService

release: $(OUT)
	$(MAKE) -C phone release INCLUDE_ELF=$(abspath $(OUT)) INCLUDE_JSON=$(abspath radio.json)
	mkdir -p release
	cp phone/build/install-fruitymusic-phone.elf release/install-$(NAME).elf

clean:
	rm -rf $(OUT) release build

build/speaker_test: tests/speaker.c src/spk/mix.h src/spk/proto.h
	mkdir -p build
	$(HOST_CC) -std=c11 -O2 -Wall -Wextra -Werror -o $@ $<

# HD Haptics: the cave's bytes run on this PC (x86-64 with AVX, like the PS5) against a fake grain; the writer against
# a fake ring. With nasm installed the template is also checked against its source (src/radio/hapcave.s).
build/haptics_test: tests/haptics.c src/radio/haptics.c src/radio/haptics.h src/radio/hapcave.h src/radio/hwave.c src/radio/hwave.h src/radio/rumble.c src/radio/rumble_detect.h
	mkdir -p build
	$(HOST_CC) -std=gnu11 -O2 -ffp-contract=off -Wall -Wextra -Werror -o $@ tests/haptics.c src/radio/haptics.c src/radio/hwave.c src/radio/rumble.c -lm -pthread
build/hapcave.bin: src/radio/hapcave.s
	mkdir -p build
	$(NASM) -f bin -o $@ $<

# a cover from a name's emoji (src/radio/emoji_cover.c), when FruitBasket has sdk/emoji
build/emoji_cover_test: tests/emoji_cover.c src/radio/emoji_cover.c src/radio/emoji_cover.h $(FB_EMOJI_SRC) $(FB_EMOJI_DATA)
	mkdir -p build
	$(HOST_CC) -std=c11 -O2 -Wall -Wextra -fsanitize=address,undefined $(EMOJI_CFLAGS) -I$(FRUITBASKET)/sdk/runtime -o $@ tests/emoji_cover.c src/radio/emoji_cover.c $(FB_EMOJI_SRC) -lm
