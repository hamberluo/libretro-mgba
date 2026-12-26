/* Copyright (c) 2013-2026 Jeffrey Pfau
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

// GXA in libretro.c, driven the way a frontend drives it: matching on load,
// the pack beside the ROM, GXA mixed into audio_batch, DUCK on the game's own
// sound, and the frontend's volume.

#include "../libretro_gxa.h"
#include "../libretro_link.h"
#include "../libretro_bgm.h"

#include <mgba/core/core.h>
#include <mgba-util/common.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <mgba/internal/gb/gb.h>
#include <mgba/internal/sm83/sm83.h>

struct mCore* RetroCoreForTesting(void);

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #c); ++failures; } } while (0)
#define NEAR(got, want, tol) do { double g_ = (got), w_ = (want); if (fabs(g_ - w_) > (tol)) { fprintf(stderr, "%s:%d: %s = %f, want %f\n", __FILE__, __LINE__, #got, g_, w_); ++failures; } } while (0)

#define REG(off) (0x04FFFA00 + (off))
#define FULL (0.5 / sqrt(2) * 32767)

static int16_t captured[131072 * 2];
static size_t nCaptured;

static const char* gbModel;   // the mgba_gb_model option, NULL: as it comes

static bool env(unsigned cmd, void* data) {
	if (cmd == RETRO_ENVIRONMENT_GET_VARIABLE && gbModel) {
		struct retro_variable* var = data;
		var->value = strcmp(var->key, "mgba_gb_model") ? NULL : gbModel;
		return var->value != NULL;
	}
	return false;
}
static void video(const void* data, unsigned w, unsigned h, size_t pitch) {
	UNUSED(data);
	UNUSED(w);
	UNUSED(h);
	UNUSED(pitch);
}
static size_t audio(const int16_t* data, size_t frames) {
	size_t i;
	for (i = 0; i < frames && nCaptured < sizeof(captured) / sizeof(*captured); ++i) {
		captured[nCaptured++] = data[i * 2];
	}
	return frames;
}
static void poll(void) {}
static int16_t inputState(unsigned port, unsigned device, unsigned index, unsigned id) {
	UNUSED(port);
	UNUSED(device);
	UNUSED(index);
	UNUSED(id);
	return 0;
}

#define ROM_SIZE 0x80000 // past EWRAM's size: not a multiboot image
static uint8_t rom[ROM_SIZE];

static void makeRom(const char* code) {
	memset(rom, 0, sizeof(rom));
	memcpy(rom, "\xFE\xFF\xFF\xEA", 4); // b .
	memcpy(&rom[0xA0], "GXA TEST", 8);
	memcpy(&rom[0xAC], code, 4);
	rom[0xB2] = 0x96;
}

static char fixture[1024];

static void load(const char* code) {
	makeRom(code);
	struct retro_game_info info = { .path = NULL, .data = rom, .size = sizeof(rom) };
	CHECK(retro_load_game(&info));
	retro_run();
}

static double rms(const int16_t* x, size_t n) {
	double s = 0;
	size_t i;
	for (i = 0; i < n; ++i) {
		s += (double) x[i] * x[i];
	}
	return n ? sqrt(s / n) : 0;
}

static double freq(const int16_t* x, size_t n, unsigned rate) {
	size_t i, crossings = 0;
	for (i = 1; i < n; ++i) {
		crossings += (x[i - 1] < 0) != (x[i] < 0);
	}
	return crossings / 2.0 * rate / n;
}

static unsigned outRate(void) {
	struct retro_system_av_info info;
	retro_get_system_av_info(&info);
	return (unsigned) info.timing.sample_rate;
}

// Captures frames of output after `skip` frames.
static size_t runCapture(int skip, int frames) {
	int i;
	for (i = 0; i < skip; ++i) {
		retro_run();
	}
	nCaptured = 0;
	for (i = 0; i < frames; ++i) {
		retro_run();
	}
	return nCaptured;
}

static void play(int track, int vol) {
	struct mCore* core = RetroCoreForTesting();
	core->busWrite16(core, REG(0x14), vol);
	core->busWrite16(core, REG(0x10), track);
	core->busWrite16(core, REG(0x12), 1);
}

static void gxa_libretro_load(void) {
	load("GXAT");
	CHECK(retro_gxa_load(fixture) == RETRO_GXA_HEADER_ONLY);
	CHECK(retro_gxa_status() == RETRO_GXA_HEADER_ONLY);
	char title[64], version[16];
	CHECK(retro_gxa_pack_info(title, sizeof(title), version, sizeof(version)) && !strcmp(title, "GXA test fixture"));
	retro_unload_game();
	load("ZZZZ");
	CHECK(retro_gxa_load(fixture) == RETRO_GXA_NO_MATCH);
	struct mCore* core = RetroCoreForTesting();
	core->busWrite16(core, REG(4), 0x1234);
	CHECK(core->busRead16(core, REG(4)) == (0x1234 ^ 0x5847));   // GXA without a pack still answers
	CHECK(core->busRead16(core, REG(8)) == 0x0400);
	retro_unload_game();
}

static void gxa_libretro_mix(void) {
	load("GXAT");
	CHECK(retro_gxa_load(fixture) == RETRO_GXA_HEADER_ONLY);
	play(1, 256);
	size_t n = runCapture(2, 20);
	CHECK(n > 4000);
	NEAR(freq(captured, n, outRate()), 440, 440 * 0.02);
	NEAR(rms(captured, n), FULL, FULL * 0.05);
	retro_unload_game();
}

static void gxa_libretro_volume(void) {
	load("GXAT");
	retro_gxa_load(fixture);
	retro_gxa_set_volume(0.5f);
	play(1, 256);
	size_t n = runCapture(2, 20);
	NEAR(rms(captured, n), FULL * 0.5, FULL * 0.5 * 0.03);
	retro_gxa_set_volume(1.0f);
	retro_unload_game();
}

// PSG channel 1: a 440 Hz square at full envelope, as the game's own sound.
static void gameTone(struct mCore* core) {
	core->busWrite16(core, 0x04000084, 0x0080);
	core->busWrite16(core, 0x04000080, 0x1177);
	core->busWrite16(core, 0x04000082, 0x0002);
	core->busWrite16(core, 0x04000062, 0xF080);
	core->busWrite16(core, 0x04000064, 0x86D6);
}

static void gxa_libretro_duck(void) {
	load("GXAT");
	retro_gxa_load(fixture);
	struct mCore* core = RetroCoreForTesting();
	gameTone(core);
	size_t n = runCapture(4, 10);
	double game = rms(captured, n);
	CHECK(game > 500);
	core->busWrite16(core, REG(0xC), 64);
	play(1, 0);   // a channel plays, silent: only the duck shows
	n = runCapture(0, 1);
	CHECK(n > 256 && rms(captured, 64) > game / 2);   // the music glides down: stepped at once, it clicked when loud
	n = runCapture(2, 10);
	NEAR(rms(captured, n), game / 4, game / 4 * 0.05);
	retro_unload_game();
}

// a console reset puts every register back: GAMEVOL 256, channels idle
static void gxa_libretro_reset(void) {
	load("GXAT");
	retro_gxa_load(fixture);
	struct mCore* core = RetroCoreForTesting();
	core->busWrite16(core, REG(0xA), 0);
	play(1, 100);
	retro_run();
	retro_reset();
	CHECK(core->busRead16(core, REG(0xA)) == 256);
	CHECK(core->busRead16(core, REG(0x14)) == 256);
	CHECK(core->busRead16(core, REG(0x18)) == 0);
	CHECK(core->busRead16(core, REG(8)) == 0x0401);
	retro_unload_game();
}

// Fast-forward: the channels MUSIC names keep 1x on the realtime lane (GXA 1.2); the others keep the game's time
static void gxa_libretro_music_lane(void) {
	load("GXAT");
	retro_gxa_load(fixture);
	struct mCore* core = RetroCoreForTesting();
	core->busWrite16(core, REG(0x60), 1 << 3);
	core->busWrite16(core, REG(0x40), 2);   // channel 3: track 2, 880 Hz, looped
	core->busWrite16(core, REG(0x42), 2);
	retro_bgm_set_speed(4, true);
	CHECK(retro_bgm_active());
	int i;
	for (i = 0; i < 60; ++i) {
		retro_run();
	}
	CHECK(core->busRead16(core, REG(0x4C)) == 0);   // the game's frames do not move it
	static int16_t lane[0x10000 * 2];
	size_t n = 0, k;
	for (i = 0; i < 15; ++i) {   // as the frontend: a read every tick
		retro_bgm_run(2);
		n += retro_bgm_read(&lane[n * 2], 0x10000 - n);
	}
	NEAR(core->busRead16(core, REG(0x4C)), 500, 20);
	NEAR(n, outRate() / 2, outRate() / 50);
	for (k = 0; k < n; ++k) {
		lane[k] = lane[k * 2];
	}
	NEAR(freq(lane, n, outRate()), 880, 880 * 0.02);   // track 2's tone at 1x
	retro_bgm_set_speed(1, true);
	CHECK(!retro_bgm_active());
	retro_run();
	CHECK(core->busRead16(core, REG(0x4C)) > 500);   // back on the game's time
	retro_bgm_set_speed(4, false);   // the user's switch off: the game's time
	CHECK(!retro_bgm_active());
	retro_unload_game();
}

// A game with its own streamed player (realtime-bgm-stream.c) and a MUSIC channel: both lanes play, and each hands
// over a few frames more or less per read. Padding the shorter with silence put a zero into the music every read.
static void gxa_libretro_music_lane_with_stream(void) {
	makeRom("GXAT");
	static const uint8_t player[24] = { 'R', 'T', 'B', 'G', 'M', 'S', '0', '1', 0x00, 0x00, 0x03, 0x02, 0x01, 0x03,
	                                    0x00, 0x08, 0x01, 0x03, 0x00, 0x08, 0x00, 0x03, 0x00, 0x30 };
	memcpy(&rom[0x200], player, sizeof(player));   // log 0x02030000, apply = frame = 0x08000300 (Thumb)
	memcpy(&rom[0x300], "\x70\x47", 2);           // bx lr
	struct retro_game_info info = { .path = NULL, .data = rom, .size = sizeof(rom) };
	CHECK(retro_load_game(&info));
	retro_run();
	CHECK(retro_gxa_load(fixture) == RETRO_GXA_HEADER_ONLY);
	struct mCore* core = RetroCoreForTesting();
	core->busWrite32(core, 0x02030000, 0x52544247);   // the player is up
	core->busWrite16(core, REG(0x60), 1 << 3);
	core->busWrite16(core, REG(0x40), 2);   // channel 3: track 2, 880 Hz, looped
	core->busWrite16(core, REG(0x42), 2);
	retro_bgm_set_speed(4, true);
	static int16_t lane[0x10000 * 2];
	size_t n = 0, got, k;
	int i;
	for (i = 0; i < 60; ++i) {   // as GoGBA's Android loop: 4 game frames, one 1x frame, read until empty
		int f;
		for (f = 0; f < 4; ++f) {
			retro_run();
		}
		retro_bgm_run(1);
		while (n < 0x10000 && (got = retro_bgm_read(&lane[n * 2], 0x10000 - n)) > 0) {
			n += got;
		}
	}
	CHECK(retro_bgm_status() == RETRO_BGM_OK);
	NEAR(n, outRate(), outRate() / 50);
	double worst = 0;
	for (k = n / 10; k + 2 < n; ++k) {   // a smooth tone: a padded zero is a jump of its whole amplitude
		double d2 = fabs(lane[(k + 2) * 2] - 2.0 * lane[(k + 1) * 2] + lane[k * 2]);
		worst = d2 > worst ? d2 : worst;
	}
	CHECK(worst < FULL * 0.1);
	retro_bgm_set_speed(1, true);
	retro_unload_game();
}

// A Game Boy ROM: the logo, a title at 0x134, a game code at 0x13F and the version at 0x14C (GXA 1.3).
static uint8_t gbRom[0x8000];
static void makeGbRom(const char* code) {
	memset(gbRom, 0, sizeof(gbRom));
	static const uint8_t logo[48] = {
		0xCE, 0xED, 0x66, 0x66, 0xCC, 0x0D, 0x00, 0x0B, 0x03, 0x73, 0x00, 0x83, 0x00, 0x0C, 0x00, 0x0D,
		0x00, 0x08, 0x11, 0x1F, 0x88, 0x89, 0x00, 0x0E, 0xDC, 0xCC, 0x6E, 0xE6, 0xDD, 0xDD, 0xD9, 0x99,
		0xBB, 0xBB, 0x67, 0x63, 0x6E, 0x0E, 0xEC, 0xCC, 0xDD, 0xDC, 0x99, 0x9F, 0xBB, 0xB9, 0x33, 0x3E };
	memcpy(&gbRom[0x100], "\x00\xC3\x50\x01", 4);   // jp $150
	memcpy(&gbRom[0x104], logo, sizeof(logo));
	memcpy(&gbRom[0x134], "GXA TEST", 8);
	memcpy(&gbRom[0x13F], code, 4);
	gbRom[0x143] = 0xC0;
	gbRom[0x14C] = 3;
	uint8_t sum = 0;
	int i;
	for (i = 0x134; i < 0x14D; ++i) {
		sum -= gbRom[i] + 1;
	}
	gbRom[0x14D] = sum;
	memcpy(&gbRom[0x150], "\x18\xFE", 2);   // jr @
}

static void loadGb(const char* code) {
	makeGbRom(code);
	struct retro_game_info info = { .path = NULL, .data = gbRom, .size = sizeof(gbRom) };
	CHECK(retro_load_game(&info));
	retro_run();
}

static void gbWrite(int reg, int value) {
	struct mCore* core = RetroCoreForTesting();
	core->busWrite8(core, 0xFF60, reg);
	core->busWrite8(core, 0xFF61, value & 0xFF);
	core->busWrite8(core, 0xFF62, value >> 8);
}

static int gbRead(int reg) {
	struct mCore* core = RetroCoreForTesting();
	core->busWrite8(core, 0xFF60, reg);
	return core->busRead8(core, 0xFF61) | core->busRead8(core, 0xFF62) << 8;
}

static void gxa_libretro_gb(void) {
	loadGb("ZZZZ");
	CHECK(retro_gxa_load(fixture) == RETRO_GXA_NO_MATCH);
	gbWrite(4, 0x1234);
	CHECK(gbRead(4) == (0x1234 ^ 0x5847));
	CHECK(gbRead(8) == 0x0400);
	retro_unload_game();

	loadGb("GXAT");
	CHECK(retro_gxa_load(fixture) == RETRO_GXA_HEADER_ONLY);
	struct mCore* core = RetroCoreForTesting();
	CHECK(gbRead(8) == 0x0401);
	CHECK(core->busRead8(core, 0xFF60) == 8);
	CHECK(core->busRead8(core, 0xFF63) == 0xFF);
	gbWrite(0x10, 1);
	gbWrite(0x12, 1);
	size_t n = runCapture(2, 20);
	NEAR(n, outRate() * 20 / 59.73, outRate() / 50);
	NEAR(freq(captured, n, outRate()), 440, 440 * 0.02);
	NEAR(rms(captured, n), FULL, FULL * 0.05);
	NEAR(gbRead(0x1C), 23 * 1000 / 59.73, 40);

	// a state brings the channel and its place back; a reset stops it
	size_t size = retro_serialize_size();
	void* state = malloc(size);
	CHECK(retro_serialize(state, size));
	int at = gbRead(0x1C);
	runCapture(0, 20);
	CHECK(gbRead(0x1C) > at + 200);
	CHECK(retro_unserialize(state, size));
	NEAR(gbRead(0x1C), at, 20);
	CHECK(gbRead(0x18) == 1);
	free(state);
	retro_reset();
	CHECK(gbRead(0x18) == 0);
	retro_unload_game();
}

// The track's pitch is the same whatever Game Boy it runs on.
static void gxa_libretro_gb_models(void) {
	static const char* const models[] = { "Game Boy", "Super Game Boy", "Game Boy Color", "Super Game Boy Color", "Game Boy Advance" };
	size_t i;
	for (i = 0; i < sizeof(models) / sizeof(*models); ++i) {
		gbModel = models[i];
		loadGb("GXAT");
		CHECK(retro_gxa_load(fixture) == RETRO_GXA_HEADER_ONLY);
		gbWrite(0x10, 1);
		gbWrite(0x12, 1);
		size_t n = runCapture(2, 40);
		NEAR(freq(captured, n, outRate()), 440, 4);
		retro_unload_game();
	}
	gbModel = NULL;
}

// Fast-forward: a Game Boy game's MUSIC channel keeps 1x on the realtime lane too, at the GB's own output rate
static void gxa_libretro_gb_music_lane(void) {
	loadGb("GXAT");
	retro_gxa_load(fixture);
	gbWrite(0x60, 1 << 3);
	gbWrite(0x40, 2);
	gbWrite(0x42, 2);
	retro_bgm_set_speed(4, true);
	CHECK(retro_bgm_active());
	static int16_t lane[0x20000 * 2];
	size_t n = 0, k;
	int i;
	for (i = 0; i < 30; ++i) {
		retro_run();
		retro_bgm_run(1);
		n += retro_bgm_read(&lane[n * 2], 0x20000 - n);
	}
	NEAR(gbRead(0x4C), 500, 20);
	NEAR(n, outRate() / 2, outRate() / 50);
	for (k = 0; k < n; ++k) {
		lane[k] = lane[k * 2];
	}
	NEAR(freq(lane, n, outRate()), 880, 880 * 0.02);
	retro_bgm_set_speed(1, true);
	retro_unload_game();
}

static double gbTone(void) {
	gbWrite(0x10, 1);
	gbWrite(0x12, 1);
	size_t n = runCapture(2, 40);
	return freq(captured, n, outRate());
}

// Double speed changes neither the pitch nor the clock.
static void gxa_libretro_gb_double_speed(void) {
	loadGb("GXAT");
	CHECK(retro_gxa_load(fixture) == RETRO_GXA_HEADER_ONLY);
	struct mCore* core = RetroCoreForTesting();
	// ld a, 1 / ldh [$4d], a / stop / jr @
	static const uint8_t code[] = { 0x3E, 0x01, 0xE0, 0x4D, 0x10, 0x00, 0x18, 0xFE };
	size_t i;
	for (i = 0; i < sizeof(code); ++i) {
		core->busWrite8(core, 0xC000 + i, code[i]);
	}
	((struct SM83Core*) core->cpu)->pc = 0xC000;
	((struct SM83Core*) core->cpu)->memory.setActiveRegion(core->cpu, 0xC000);
	retro_run();
	CHECK(((struct GB*) core->board)->doubleSpeed);
	NEAR(gbTone(), 440, 4);
	NEAR(gbRead(0x1C), 42 * 1000 / 59.73, 40);
	retro_unload_game();
}

static int16_t raw[131072];   // the left side, as captured
static size_t nRaw;
static void rawFrame(struct mAVStream* stream, int16_t left, int16_t right) {
	UNUSED(stream);
	UNUSED(right);
	raw[nRaw++] = left;
}

// Without a pack a Game Boy game sounds and saves as it would without GXA.
static void gxa_libretro_gb_no_pack(void) {
	loadGb("ZZZZ");
	struct mCore* core = RetroCoreForTesting();
	struct GB* gb = core->board;
	core->busWrite8(core, 0xFF26, 0x80);
	core->busWrite8(core, 0xFF25, 0xFF);
	core->busWrite8(core, 0xFF24, 0x77);
	core->busWrite8(core, 0xFF12, 0xF0);
	core->busWrite8(core, 0xFF14, 0x87);
	runCapture(0, 4);
	struct mAVStream* before = gb->stream;
	struct mAVStream stream = *before;
	stream.postAudioFrame = rawFrame;
	gb->stream = &stream;
	nRaw = 0;
	size_t n = runCapture(0, 30);
	gb->stream = before;
	CHECK(rms(captured, n) > 100);
	size_t late = 0;   // frames made before the capture began
	while (late < 4096 && memcmp(&captured[late], raw, (n - 4096) * sizeof(*raw))) {
		++late;
	}
	CHECK(late < 4096);

	struct GXA* slot = gb->gxa;
	size_t size = retro_serialize_size();
	gb->gxa = NULL;
	CHECK(size == retro_serialize_size());
	gb->gxa = slot;
	retro_unload_game();
}

// A state without a GXA item (from before 1.3) puts it at rest.
static void gxa_libretro_gb_old_state(void) {
	loadGb("GXAT");
	CHECK(retro_gxa_load(fixture) == RETRO_GXA_HEADER_ONLY);
	struct GB* gb = RetroCoreForTesting()->board;
	struct GXA* slot = gb->gxa;
	gb->gxa = NULL;
	size_t size = retro_serialize_size();
	void* state = malloc(size);
	CHECK(retro_serialize(state, size));
	gb->gxa = slot;
	gbTone();
	CHECK(gbRead(0x18) == 1);
	CHECK(retro_unserialize(state, size));
	CHECK(gbRead(0x18) == 0);
	free(state);
	retro_unload_game();
}

// Linked Game Boys have no GXA; the game that goes on alone has it again.
static void gxa_libretro_gb_link(void) {
	loadGb("GXAT");
	CHECK(retro_gxa_load(fixture) == RETRO_GXA_HEADER_ONLY);
	struct retro_link_player saves[2] = { { NULL, 0 }, { NULL, 0 } };
	CHECK(retro_link_begin(2, 0, saves, 0));
	gbWrite(4, 0x1234);
	CHECK(gbRead(4) == 0xFFFF);
	retro_link_end();
	NEAR(gbTone(), 440, 4);
	retro_unload_game();
}

static void gxa_libretro_gb_version(void) {
	char pack[1024];
	snprintf(pack, sizeof(pack), "%.*s/version.gxa", (int) (strrchr(fixture, '/') - fixture), fixture);
	loadGb("GXAT");
	CHECK(retro_gxa_load(pack) == RETRO_GXA_OK);   // 3 is in [2, 5]
	retro_unload_game();
}

static void copyFile(const char* from, const char* to) {
	FILE* in = fopen(from, "rb");
	FILE* f = fopen(to, "wb");
	char buf[4096];
	size_t r;
	while ((r = fread(buf, 1, sizeof(buf), in)) > 0) {
		fwrite(buf, 1, r, f);
	}
	fclose(in);
	fclose(f);
}

// x.gxa, then every x.*.gxa beside it (GXA 1.2); y.music.gxa is another game's name
static void gxa_libretro_autoload(void) {
	char dir[] = "/tmp/gxa-libretro-XXXXXX";
	CHECK(mkdtemp(dir));
	char romPath[256], packPath[256], musicPath[256], otherPath[256], music[1024];
	snprintf(romPath, sizeof(romPath), "%s/x.gba", dir);
	snprintf(packPath, sizeof(packPath), "%s/x.gxa", dir);
	snprintf(musicPath, sizeof(musicPath), "%s/x.music.gxa", dir);
	snprintf(otherPath, sizeof(otherPath), "%s/y.music.gxa", dir);
	snprintf(music, sizeof(music), "%.*s/music.gxa", (int) (strrchr(fixture, '/') - fixture), fixture);
	makeRom("GXAT");
	FILE* f = fopen(romPath, "wb");
	fwrite(rom, 1, sizeof(rom), f);
	fclose(f);
	copyFile(fixture, packPath);
	copyFile(music, musicPath);
	copyFile(music, otherPath);
	struct retro_game_info info = { .path = romPath, .data = NULL, .size = 0 };
	CHECK(retro_load_game(&info));
	retro_run();
	struct mCore* core = RetroCoreForTesting();
	CHECK(core->busRead16(core, REG(8)) == 0x0401);
	CHECK(retro_gxa_status() == RETRO_GXA_HEADER_ONLY);
	core->busWrite16(core, REG(0xE), 20);
	CHECK(core->busRead16(core, REG(0xE)) == 1);
	core->busWrite16(core, REG(0xE), 1);
	CHECK(core->busRead16(core, REG(0xE)) == 1);
	CHECK(retro_gxa_add(musicPath) == RETRO_GXA_OVERLAP);   // loaded already: its ids are there
	retro_unload_game();
	unlink(romPath);
	unlink(packPath);
	unlink(musicPath);
	unlink(otherPath);
	rmdir(dir);
}

// The SHA-1 is the file's: a ROM whose size is not a power of two is padded
// in memory, and the padding must not change the hash (sha1-odd.gxa).
static void gxa_libretro_sha1_unpadded(void) {
	static uint8_t odd[0x80100];
	makeRom("GXAT");
	memcpy(odd, rom, sizeof(rom));
	struct retro_game_info info = { .path = NULL, .data = odd, .size = sizeof(odd) };
	CHECK(retro_load_game(&info));
	char pack[1024];
	snprintf(pack, sizeof(pack), "%.*s/sha1-odd.gxa", (int) (strrchr(fixture, '/') - fixture), fixture);
	CHECK(retro_gxa_load(pack) == RETRO_GXA_OK);
	retro_unload_game();
}

// The linked machine has no GXA: a pack mid-track must not keep ducking it.
static void gxa_libretro_link(void) {
	load("GXAT");
	retro_gxa_load(fixture);
	play(1, 100);
	retro_run();
	struct retro_link_player saves[2] = { { NULL, 0 }, { NULL, 0 } };
	CHECK(retro_link_begin(2, 0, saves, 0));
	CHECK(retro_gxa_status() == RETRO_GXA_NONE);
	retro_link_end();
	// the game goes on alone, with its pack
	CHECK(retro_gxa_status() == RETRO_GXA_HEADER_ONLY);
	struct mCore* core = RetroCoreForTesting();
	CHECK(core->busRead16(core, REG(8)) == 0x0401);
	CHECK(core->busRead16(core, REG(0x18)) == 0);
	play(1, 100);
	retro_run();
	CHECK(core->busRead16(core, REG(0x18)) == 1);
	CHECK(retro_link_begin(2, 0, saves, 0));   // and may be unloaded while linked
	retro_unload_game();
	load("GXAT");
	CHECK(retro_gxa_status() == RETRO_GXA_NONE);
	retro_unload_game();
}

int main(void) {
	const char* slash = strrchr(__FILE__, '/');
	snprintf(fixture, sizeof(fixture), "%.*s/../../../gba/test/gxa/fixture.gxa", (int) (slash - __FILE__), __FILE__);
	retro_set_environment(env);
	retro_set_video_refresh(video);
	retro_set_audio_sample_batch(audio);
	retro_set_input_poll(poll);
	retro_set_input_state(inputState);
	retro_init();
	gxa_libretro_load();
	gxa_libretro_mix();
	gxa_libretro_volume();
	gxa_libretro_duck();
	gxa_libretro_reset();
	gxa_libretro_music_lane();
	gxa_libretro_music_lane_with_stream();
	gxa_libretro_autoload();
	gxa_libretro_link();
	gxa_libretro_gb();
	gxa_libretro_gb_version();
	gxa_libretro_gb_models();
	gxa_libretro_gb_double_speed();
	gxa_libretro_gb_no_pack();
	gxa_libretro_gb_old_state();
	gxa_libretro_gb_link();
	gxa_libretro_gb_music_lane();
	gxa_libretro_sha1_unpadded();
	retro_deinit();
	printf("gxa-libretro: %s\n", failures ? "FAILED" : "ok");
	return failures ? 1 : 0;
}
