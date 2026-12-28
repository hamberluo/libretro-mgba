/* Copyright (c) 2013-2026 Jeffrey Pfau
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#include "../aux-core.h"
#include "../realtime-bgm-gba.h"
#include "realtime-bgm-fixtures.h"
#include "realtime-bgm-rom.h"

#include <mgba/internal/gba/io.h>
#include <mgba-util/vfs.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

static uint8_t rom[BGM_ROM_SIZE];
static mColor video[256 * 224];

static uint8_t* fixture(const char* name, size_t* size) {
	for (size_t i = 0; i < sizeof(driverFixtures) / sizeof(driverFixtures[0]); ++i) {
		const struct GbFixture* f = &driverFixtures[i];
		if (strcmp(f->name, name)) continue;
		uint8_t* image = calloc(1, f->romSize);
		for (size_t s = 0; s < f->count; ++s) {
			memcpy(image + f->slices[s].offset, f->slices[s].bytes, f->slices[s].length);
		}
		*size = f->romSize;
		return image;
	}
	abort();
}

// The translation's setVolume() is its own code.
static void locate_translated_srw_a(void) {
	size_t size;
	uint8_t* image = fixture("srw_a_zh", &size);
	struct RealtimeBgmSrw d;
	CHECK(RealtimeBgmSrwLocate(image, size, &d));
	CHECK(d.play == 0x0805D1FC && d.stop == 0x0805D2D4 && d.update == 0x0805ED98);
	CHECK(d.channelOn == 0x0805D184 && d.stopSample == 0x0805FCB0 && d.setVolume == 0x0805D30C);
	CHECK(d.volume == 0x030007A1);
	CHECK(d.track[0][0] == 0x03000068 && d.track[1][5] == 0x030006F0);
	CHECK(d.trackSize == 0x98 && d.trackWait == 0x18);
	free(image);
}

// J: other code around the same driver, and a track field moved by two bytes.
static void locate_srw_j(void) {
	size_t size;
	uint8_t* image = fixture("srw_j", &size);
	struct RealtimeBgmSrw d;
	CHECK(RealtimeBgmSrwLocate(image, size, &d));
	CHECK(d.play == 0x0807D250 && d.stop == 0x0807D33C && d.update == 0x0807EEE4);
	CHECK(d.channelOn == 0x0807D088 && d.stopSample == 0x0807FE64 && d.setVolume == 0x0807D3C4);
	CHECK(d.volume == 0x030007AC);
	CHECK(d.track[0][0] == 0x03000060 && d.track[1][5] == 0x030006E8);
	CHECK(d.trackWait == 0x1A);
	free(image);
}

static void locate_hikago1(void) {
	size_t size;
	uint8_t* image = fixture("hikago1", &size);
	struct RealtimeBgmHikago d;
	CHECK(RealtimeBgmHikagoLocate(image, size, &d));
	CHECK(d.start == 0x0805E8E0 && d.tick == 0x0805E73C && d.state == 0x030007C4);
	CHECK(d.layout.control == 0x188 && d.layout.mixesInTick);
	free(image);
}

static void locate_hikago2(void) {
	size_t size;
	uint8_t* image = fixture("hikago2", &size);
	struct RealtimeBgmHikago d;
	CHECK(RealtimeBgmHikagoLocate(image, size, &d));
	CHECK(d.start == 0x080787AC && d.tick == 0x08078554 && d.state == 0x03000770);
	CHECK(d.layout.control == 0x23C && !d.layout.mixesInTick);
	free(image);
}

static struct mCore* mainCore(void) {
	struct mCore* core = mCoreCreate(mPLATFORM_GBA);
	mCoreInitConfig(core, NULL);
	core->init(core);
	RetroAuxCoreConfigure(core);
	core->loadROM(core, VFileFromConstMemory(rom, sizeof(rom)));
	core->setVideoBuffer(core, video, 256);
	core->reset(core);
	return core;
}

static void mainFrame(struct mCore* core, struct RealtimeBgm* bgm) {
	core->runFrame(core);
	RealtimeBgmAfterMainFrame(bgm);
}

#define TRACK(sfx, i) (0x03000100 + ((sfx) * 6 + (i)) * 0x98)
#define SONG_START 0x08001000
#define SONG_LATER 0x08001040
#define EFFECT_START 0x08002000

static struct RealtimeBgm* createSrw(struct mCore* core) {
	struct RealtimeBgmSrw d = { .play = BGM_STUB_RETURN, .stop = BGM_STUB_RETURN, .update = BGM_STUB_RETURN,
		.channelOn = BGM_STUB_RETURN, .stopSample = BGM_STUB_RETURN, .setVolume = BGM_STUB_RETURN,
		.volume = 0x03000080, .trackSize = 0x98, .trackWait = 0x18 };
	for (int i = 0; i < 12; ++i) {
		d.track[i / 6][i % 6] = TRACK(i / 6, i % 6);
	}
	struct RealtimeBgmEngine engine;
	RealtimeBgmSrwEngine(core, &d, &engine);
	return RealtimeBgmCreate(core, rom, sizeof(rom), &engine, 65536);
}

static void setTrack(struct mCore* core, uint32_t track, uint32_t data, uint16_t wait) {
	core->busWrite32(core, track + 4, data);
	core->busWrite16(core, track + 0x18, wait);
}

static uint32_t trackData(struct RealtimeBgm* bgm, bool sfx, uint32_t track) {
	struct mCore* shadow = RealtimeBgmShadowForTesting(bgm, sfx);
	return shadow->busRead32(shadow, track + 4);
}

// The BIOS leaves its own data where the driver's tracks go: a clone of that plays noise.
static void srw_waits_for_the_driver(void) {
	struct mCore* core = mainCore();
	struct RealtimeBgm* bgm = createSrw(core);
	setTrack(core, TRACK(0, 0), SONG_LATER, 5);
	setTrack(core, TRACK(1, 2), 0x1234, 5);
	RealtimeBgmSetSpeed(bgm, 4, true);
	mainFrame(core, bgm);
	CHECK(!RealtimeBgmActive(bgm));
	CHECK(RealtimeBgmStatus(bgm) == RETRO_BGM_OK);
	setTrack(core, TRACK(1, 2), 0, 0);
	mainFrame(core, bgm);
	CHECK(RealtimeBgmActive(bgm));
	RealtimeBgmDestroy(bgm);
	RetroAuxCoreDestroy(core);
}

// The game starts its song over in the first of four main frames; the music shadow looks after the fourth.
static void srw_replays_a_restarted_song(void) {
	struct mCore* core = mainCore();
	struct RealtimeBgm* bgm = createSrw(core);
	setTrack(core, TRACK(0, 0), SONG_LATER, 5);
	RealtimeBgmSetSpeed(bgm, 4, true);
	mainFrame(core, bgm);
	RealtimeBgmRun(bgm, 1);
	CHECK(trackData(bgm, false, TRACK(0, 0)) == SONG_LATER);
	setTrack(core, TRACK(0, 0), SONG_START, 0);
	mainFrame(core, bgm);
	setTrack(core, TRACK(0, 0), SONG_LATER + 0x40, 5);
	mainFrame(core, bgm);
	RealtimeBgmRun(bgm, 1);
	CHECK(trackData(bgm, false, TRACK(0, 0)) == SONG_START);
	// Main running ahead is no restart.
	struct mCore* music = RealtimeBgmShadowForTesting(bgm, false);
	setTrack(music, TRACK(0, 0), SONG_LATER, 5);
	mainFrame(core, bgm);
	RealtimeBgmRun(bgm, 1);
	CHECK(trackData(bgm, false, TRACK(0, 0)) == SONG_LATER);
	RealtimeBgmDestroy(bgm);
	RetroAuxCoreDestroy(core);
}

// A constant level on the wave channel.
static void holdWave(struct mCore* core) {
	core->busWrite16(core, 0x04000084, 0x80);
	for (int bank = 0; bank < 2; ++bank) {
		core->busWrite16(core, 0x04000070, bank << 6); // the CPU writes the other one
		for (int i = 0; i < 16; i += 2) {
			core->busWrite16(core, 0x04000090 + i, 0xFFFF);
		}
	}
	core->busWrite16(core, 0x04000070, 0x80);
	core->busWrite16(core, 0x04000072, 0x2000);
	core->busWrite16(core, 0x04000074, 0x87FF);
}

// Two effects in one frame both reach the effects shadow, and only that one.
static void srw_effects_go_to_the_effects_shadow(void) {
	struct mCore* core = mainCore();
	struct RealtimeBgm* bgm = createSrw(core);
	setTrack(core, TRACK(0, 0), SONG_LATER, 5);
	holdWave(core);
	for (int i = 0; i < 4; ++i) { // loading a state replays the channel up to its clock
		core->runFrame(core);
	}
	RealtimeBgmSetSpeed(bgm, 4, true);
	mainFrame(core, bgm);
	CHECK(((struct GBA*) RealtimeBgmShadowForTesting(bgm, true)->board)->audio.psg.ch3.sample == 0);
	setTrack(core, TRACK(1, 1), EFFECT_START, 0);
	setTrack(core, TRACK(1, 4), EFFECT_START + 0x100, 0);
	mainFrame(core, bgm);
	RealtimeBgmRun(bgm, 1);
	CHECK(trackData(bgm, true, TRACK(1, 1)) == EFFECT_START);
	CHECK(trackData(bgm, true, TRACK(1, 4)) == EFFECT_START + 0x100);
	CHECK(trackData(bgm, true, TRACK(0, 0)) == 0);
	CHECK(trackData(bgm, false, TRACK(1, 1)) == 0);
	CHECK(trackData(bgm, false, TRACK(0, 0)) == SONG_LATER);
	RealtimeBgmDestroy(bgm);
	RetroAuxCoreDestroy(core);
}

#define HIKAGO 0x03000770

// Its mixer is the DMA1 interrupt: a shadow that halts, or masks it, buzzes. And an effect's track alone is
// silent without the driver's "some effect plays" flag.
static void hikago_shadow_keeps_its_mixer_and_effects(void) {
	struct mCore* core = mainCore();
	struct RealtimeBgmHikago d = { .start = BGM_STUB_RETURN, .tick = BGM_STUB_RETURN, .state = HIKAGO, .park = BGM_STUB_SPIN,
		.layout = { .songData = 0x08, .effects = 0x15C, .effectCount = 8, .effectSize = 0x1C, .control = 0x23C, .fadeIn = 0x0D } };
	struct RealtimeBgmEngine engine;
	RealtimeBgmHikagoEngine(core, &d, &engine);
	struct RealtimeBgm* bgm = RealtimeBgmCreate(core, rom, sizeof(rom), &engine, 65536);
	core->busWrite32(core, HIKAGO + 0x08, SONG_START);
	core->busWrite16(core, HIKAGO + 0x23C, 0x4080);
	((struct GBA*) core->board)->memory.io[GBA_REG(DMA1CNT_HI)] = 0xF600;
	RealtimeBgmSetSpeed(bgm, 4, true);
	mainFrame(core, bgm);
	CHECK(RealtimeBgmActive(bgm));
	core->busWrite32(core, HIKAGO + 0x15C, EFFECT_START);
	core->busWrite16(core, HIKAGO + 0x23C, 0x40C0);
	mainFrame(core, bgm);
	struct mCore* fx = RealtimeBgmShadowForTesting(bgm, true);
	struct GBA* gba = fx->board;
	CHECK(gba->memory.io[GBA_REG(IE)] == 1 << GBA_IRQ_DMA1);
	CHECK(gba->memory.io[GBA_REG(IME)] == 1);
	CHECK(!gba->cpu->halted && !gba->cpu->cpsr.i);
	CHECK(fx->busRead32(fx, HIKAGO + 0x15C) == EFFECT_START);
	CHECK(fx->busRead16(fx, HIKAGO + 0x23C) & 0x40);
	RealtimeBgmDestroy(bgm);
	RetroAuxCoreDestroy(core);
}

static struct RealtimeBgm* createHikago1(struct mCore* core, uint32_t tick) {
	struct RealtimeBgmHikago d = { .start = BGM_STUB_RETURN, .tick = tick, .state = HIKAGO, .park = BGM_STUB_SPIN,
		.layout = { .songData = 0x04, .effects = 0xF8, .effectCount = 6, .effectSize = 0x18, .control = 0x188, .fadeIn = 0x0C, .mixesInTick = true } };
	struct RealtimeBgmEngine engine;
	RealtimeBgmHikagoEngine(core, &d, &engine);
	return RealtimeBgmCreate(core, rom, sizeof(rom), &engine, 65536);
}

// Game 1 mixes for thousands of cycles in tick() while the DMA1 interrupt counts: masked there, the counter
// falls behind and the buffer plays past its end. One that lands on the return must not lose the call either.
static void hikago1_counts_through_its_mixer(void) {
	static const uint16_t slowTick[] = {
		0x2080, 0x0140, // movs r0, #0x80; lsls r0, #5: 4096 turns
		0x3801, 0xD1FD, // subs r0, #1; bne
		0x4770,         // bx lr
	};
	static const uint32_t handler[] = { // counts at 0x03000000, acknowledges DMA1
		0xE3A01403, 0xE5910000, 0xE2800001, 0xE5810000, // mov r1, #0x03000000; ldr r0, [r1]; add r0, #1; str r0, [r1]
		0xE3A01404, 0xE2811C02, 0xE3A00C02, 0xE1C100B2, // mov r1, #0x04000000; add r1, #0x200; mov r0, #0x200; strh r0, [r1, #2]
		0xE12FFF1E,                                     // bx lr
	};
	memcpy(&rom[0x140], slowTick, sizeof(slowTick));
	memcpy(&rom[0x300], handler, sizeof(handler));
	struct mCore* core = mainCore();
	struct RealtimeBgm* bgm = createHikago1(core, 0x08000140);
	core->busWrite32(core, 0x03007FFC, 0x08000300);
	core->busWrite32(core, HIKAGO + 0x04, SONG_START);
	core->busWrite16(core, HIKAGO + 0x188, 0x4080);
	// Direct Sound at 21 kHz from timer 0, fed by DMA1: an interrupt every 16 samples.
	core->busWrite16(core, 0x04000084, 0x80);
	core->busWrite16(core, 0x04000082, 0x0304);
	core->busWrite32(core, 0x040000BC, 0x03002000);
	core->busWrite32(core, 0x040000C0, 0x040000A0);
	core->busWrite32(core, 0x040000C4, 0xF6000004);
	core->busWrite16(core, 0x04000100, 0xFCE1);
	core->busWrite16(core, 0x04000102, 0x80);
	RealtimeBgmSetSpeed(bgm, 4, true);
	mainFrame(core, bgm);
	CHECK(RealtimeBgmActive(bgm));
	struct mCore* music = RealtimeBgmShadowForTesting(bgm, false);
	RealtimeBgmRun(bgm, 1); // the first refills fill an empty FIFO
	uint32_t before = music->busRead32(music, 0x03000000);
	for (int i = 0; i < 60; ++i) {
		RealtimeBgmRun(bgm, 1);
	}
	// 280896 cycles a frame / (799 * 16) a buffer refill = 21.97
	uint32_t counted = music->busRead32(music, 0x03000000) - before;
	CHECK(RealtimeBgmStatus(bgm) == RETRO_BGM_OK);
	CHECK(counted >= 1316 && counted <= 1320);
	RealtimeBgmDestroy(bgm);
	RetroAuxCoreDestroy(core);
}

// After a jingle the game goes back to its song where it left it: a start the shadow never sees as one.
static void hikago_resumes_a_song(void) {
	struct mCore* core = mainCore();
	struct RealtimeBgm* bgm = createHikago1(core, BGM_STUB_RETURN);
	core->busWrite32(core, HIKAGO + 0x04, SONG_START);
	core->busWrite16(core, HIKAGO + 0x188, 0x4080);
	core->busWrite16(core, HIKAGO + 0x18E, 24);
	((struct GBA*) core->board)->memory.io[GBA_REG(DMA1CNT_HI)] = 0xF600;
	RealtimeBgmSetSpeed(bgm, 4, true);
	mainFrame(core, bgm);
	struct mCore* music = RealtimeBgmShadowForTesting(bgm, false);
	CHECK(music->busRead16(music, HIKAGO + 0x18A) == 0xFFFF);
	core->busWrite16(core, HIKAGO + 0x188, 0); // the jingle is over
	mainFrame(core, bgm);
	core->busWrite32(core, HIKAGO, 460);
	core->busWrite32(core, HIKAGO + 0x04, SONG_LATER);
	core->busWrite16(core, HIKAGO + 0x18E, 23);
	core->busWrite16(core, HIKAGO + 0x188, 0x6080); // still ticking forward
	mainFrame(core, bgm);
	RealtimeBgmRun(bgm, 1);
	CHECK(music->busRead32(music, HIKAGO + 0x04) == SONG_START);
	core->busWrite16(core, HIKAGO + 0x188, 0x4080);
	mainFrame(core, bgm);
	RealtimeBgmRun(bgm, 1);
	CHECK(music->busRead32(music, HIKAGO) == 460);
	CHECK(music->busRead32(music, HIKAGO + 0x04) == SONG_LATER);
	CHECK(music->busRead16(music, HIKAGO + 0x18E) == 23);
	CHECK((music->busRead16(music, HIKAGO + 0x188) & 0x40C1) == 0x4080);
	CHECK(music->busRead16(music, HIKAGO + 0x18A) == 0xFFFF); // not from its start
	RealtimeBgmDestroy(bgm);
	RetroAuxCoreDestroy(core);
}

int main(void) {
	bgmBuildRom(rom);
	locate_translated_srw_a();
	locate_srw_j();
	locate_hikago1();
	locate_hikago2();
	srw_waits_for_the_driver();
	srw_replays_a_restarted_song();
	srw_effects_go_to_the_effects_shadow();
	hikago_shadow_keeps_its_mixer_and_effects();
	hikago1_counts_through_its_mixer();
	hikago_resumes_a_song();
	if (failures) {
		fprintf(stderr, "realtime-bgm-gba: %d failure(s)\n", failures);
		return 1;
	}
	printf("realtime-bgm-gba: ok\n");
	return 0;
}
