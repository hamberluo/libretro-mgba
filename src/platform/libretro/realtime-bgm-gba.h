/* Copyright (c) 2013-2026 Jeffrey Pfau
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#ifndef REALTIME_BGM_GBA_H
#define REALTIME_BGM_GBA_H

#include "realtime-bgm.h"
#include "realtime-bgm-engine.h"

#include <mgba/core/core.h>
#include <mgba/internal/gba/gba.h>

CXX_GUARD_START

// What the GBA sound driver adapters share.

static inline struct GBA* RealtimeBgmGba(const struct RealtimeBgmShadow* s) {
	return s->core->board;
}

static inline uint32_t RealtimeBgmBus32(struct GBA* gba, uint32_t a) {
	return gba->cpu->memory.load32(gba->cpu, a, NULL);
}

static inline uint16_t RealtimeBgmBus16(struct GBA* gba, uint32_t a) {
	return gba->cpu->memory.load16(gba->cpu, a, NULL);
}

static inline uint8_t RealtimeBgmBus8(struct GBA* gba, uint32_t a) {
	return gba->cpu->memory.load8(gba->cpu, a, NULL);
}

// Halts a fresh clone so that only our calls wake it; returns the stack they may use.
uint32_t RealtimeBgmGbaPark(struct RealtimeBgmShadow*, const struct GBA* main);
// Runs one Thumb function of the game with interrupts masked, then halts. False past the budget.
bool RealtimeBgmGbaCall(struct RealtimeBgmShadow*, uint32_t sp, uint32_t fn, uint32_t r0, uint32_t r1);
// The same with interrupts as they are, for a shadow that spins on the `b .` at `park` between calls: an
// interrupt the last frame ended in finishes first, and the function returns to the loop.
bool RealtimeBgmGbaCallFromLoop(struct RealtimeBgmShadow*, uint32_t park, uint32_t fn);
// Drops the sample a Direct Sound channel still holds: its owner is the other shadow.
void RealtimeBgmGbaDropSample(struct GBA*, int channel);
void RealtimeBgmGbaCopy(struct GBA* to, struct GBA* from, uint32_t address, uint32_t size);

// ROM offset of the only place matching `sig` (Thumb halfwords; BL halves and the
// offset of a literal load match any target), or -1 when there is none or several.
long RealtimeBgmGbaFind(const uint8_t* rom, size_t romSize, const uint16_t* sig, size_t count);
bool RealtimeBgmGbaMatches(const uint8_t* rom, size_t romSize, size_t off, const uint16_t* sig, size_t count);
// Address the BL at `off` calls, the word a literal load at `off` reads; 0 past the ROM.
uint32_t RealtimeBgmGbaBlTarget(const uint8_t* rom, size_t romSize, size_t off);
uint32_t RealtimeBgmGbaLiteral(const uint8_t* rom, size_t romSize, size_t off);
uint32_t RealtimeBgmGbaRom32(const uint8_t* rom, size_t romSize, uint32_t address);

// Banpresto's driver in Super Robot Taisen A, R, D and J (realtime-bgm-srw.c).
struct RealtimeBgmSrw {
	uint32_t play;       // (song)
	uint32_t stop;       // music and effects
	uint32_t update;     // once per frame
	uint32_t channelOn;  // (track): an effect takes the channel over
	uint32_t stopSample; // (Direct Sound channel)
	uint32_t setVolume;  // (left, right)
	uint32_t volume;     // u8 left, u8 right
	uint32_t track[2][6]; // music, effects
	uint32_t trackSize;
	uint32_t trackWait; // u16: frames to the next command
};

bool RealtimeBgmSrwLocate(const uint8_t* rom, size_t romSize, struct RealtimeBgmSrw* out);
bool RealtimeBgmSrwEngine(struct mCore* main, const struct RealtimeBgmSrw*, struct RealtimeBgmEngine* out);

// Konami's driver in Hikaru no Go 1 and 2 (realtime-bgm-hikago.c). Offsets in its state.
struct RealtimeBgmHikagoLayout {
	uint16_t songData;
	uint16_t effects; // the music tracks end here
	uint16_t effectCount;
	uint16_t effectSize;
	uint16_t control; // the flags, and the fields after them
	uint16_t fadeIn;  // from `control`
	bool mixesInTick; // not in the DMA1 interrupt
};

struct RealtimeBgmHikago {
	uint32_t start; // starts the song and effect asked for
	uint32_t tick;  // once per frame
	uint32_t state;
	uint32_t park;  // a `b .` in the ROM
	struct RealtimeBgmHikagoLayout layout;
};

bool RealtimeBgmHikagoLocate(const uint8_t* rom, size_t romSize, struct RealtimeBgmHikago* out);
bool RealtimeBgmHikagoEngine(struct mCore* main, const struct RealtimeBgmHikago*, struct RealtimeBgmEngine* out);

// The adapter for whichever driver the game has. NOT_M4A: none we know.
enum retro_bgm_status RealtimeBgmGbaEngine(struct mCore* main, const uint8_t* rom, size_t romSize,
                                           struct RealtimeBgmEngine* out);

CXX_GUARD_END

#endif
