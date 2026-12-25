/* Copyright (c) 2013-2026 Jeffrey Pfau
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#include "realtime-bgm-gba.h"

#include <mgba/core/core.h>
#include <mgba/internal/gba/io.h>

#include <stdlib.h>

// Banpresto's own sequencer (Super Robot Taisen A, R, D, J): six music and six effect tracks, four PSG
// channels and two Direct Sound ones each. An effect track covers the music track of its channel.
// play() and stop() reset both sets; the game calls them and starts effects from its main loop, and
// update() from VBlank. A core's frame ends at VBlank before that interrupt, so what the game started
// during a frame is still untouched there: track data set, wait counter 0.

#define TRACKS 6
#define PSG_TRACKS 4
#define TRACK_DATA 0x04
#define UPDATE_RANGE 0x3000 // update() sits this close behind play()

struct Srw {
	struct GBA* main;
	struct RealtimeBgmSrw d;
	uint32_t sp[2]; // per shadow (RealtimeBgmShadow.sfx)
	unsigned starts;    // songs main started
	unsigned startsDone; // of those, played by the music shadow
	uint32_t song[TRACKS]; // the last one's track data
};

static const uint16_t playSig[] = { // A, R, D
	0xB5F0, 0x1C07, 0x2400, 0x4E00, 0x4D00, 0xCE01, 0xF000, 0xF800, 0xCD01, 0xF000, 0xF800, 0x3401, 0x2C05, 0xDDF6,
	0xF000, 0xF800, 0x2007, 0x2107, 0xF000, 0xF800, 0x4800, 0x6007 };
static const uint16_t seSig[] = {
	0xB570, 0x4900, 0x6008, 0x2500, 0x4E00, 0x4800, 0x6801, 0x0068, 0x1840, 0x8840, 0x1844, 0x7820, 0x28FF, 0xD008,
	0x6830, 0xF000, 0xF800, 0x0628, 0x0E00, 0xF000, 0xF800 };
static const uint16_t stopSig[] = {
	0xB570, 0x2400, 0x4E00, 0x4D00, 0xCE01, 0xF000, 0xF800, 0xCD01, 0xF000, 0xF800, 0x3401, 0x2C05, 0xDDF6, 0xF000,
	0xF800, 0x2000, 0xF000, 0xF800, 0x2001, 0xF000, 0xF800, 0xBC70 };
static const uint16_t playSigJ[] = {
	0xB5F0, 0x1C07, 0x2500, 0x4E00, 0x00AC, 0xCE01, 0x2100, 0xF000, 0xF800, 0x4800, 0x1824, 0x6820, 0x2101, 0xF000,
	0xF800, 0x3501, 0x2D05, 0xDDF1, 0xF000, 0xF800, 0x2007, 0x2107, 0xF000, 0xF800, 0x4800, 0x6007 };
static const uint16_t seSigJ[] = {
	0xB570, 0x4900, 0x6008, 0x2500, 0x4800, 0x6801, 0x0068, 0x1840, 0x8840, 0x1846, 0x7830, 0x28FF, 0xD00C, 0x4800,
	0x00AC, 0x1824, 0x6820, 0x2101, 0xF000, 0xF800, 0x0628, 0x0E00, 0xF000, 0xF800 };
static const uint16_t stopSigJ[] = {
	0xB570, 0x2500, 0x4E00, 0x00AC, 0xCE01, 0x2100, 0xF000, 0xF800, 0x4800, 0x1824, 0x6820, 0x2101, 0xF000, 0xF800,
	0x3501, 0x2D05, 0xDDF1, 0xF000, 0xF800, 0x2000, 0xF000, 0xF800, 0x2001, 0xF000, 0xF800, 0x4900 };
static const uint16_t updateSig[] = { 0xB500, 0xF000, 0xF800, 0xF000, 0xF800, 0xF000, 0xF800, 0xF000, 0xF800 };

#define COUNT(a) (sizeof(a) / sizeof(a[0]))

// Halfword positions inside the signatures.
struct Variant {
	const uint16_t* play;
	const uint16_t* se;
	const uint16_t* stop;
	uint8_t playCount, seCount, stopCount;
	uint8_t musicTable, sfxTable; // literal loads in play
	uint8_t setVolume;            // BL in play
	uint8_t channelOn;            // BL in se
	uint8_t stopSample;           // BL in stop
	uint8_t trackWait;            // offset in a track
};

static const struct Variant variants[] = {
	{ playSig, seSig, stopSig, COUNT(playSig), COUNT(seSig), COUNT(stopSig), 3, 4, 18, 19, 16, 0x18 },
	{ playSigJ, seSigJ, stopSigJ, COUNT(playSigJ), COUNT(seSigJ), COUNT(stopSigJ), 3, 9, 22, 22, 20, 0x1A },
};

static bool inIwram(uint32_t a) {
	return a >= 0x03000000 && a < 0x03008000;
}

// A Chinese translation of A rewrote setVolume(), so only this much of it is relied on.
static uint32_t firstLiteral(const uint8_t* rom, size_t romSize, uint32_t fn) {
	size_t start = fn - GBA_BASE_ROM0;
	for (size_t off = start; off < start + 0x10 && off + 2 <= romSize; off += 2) {
		if (rom[off + 1] >> 3 == 0x09) {
			return RealtimeBgmGbaLiteral(rom, romSize, off);
		}
	}
	return 0;
}

// Its first call ticks the music, from track 0.
static uint32_t findUpdate(const uint8_t* rom, size_t romSize, size_t play, uint32_t track0) {
	for (size_t off = play; off < play + UPDATE_RANGE; off += 4) {
		if (!RealtimeBgmGbaMatches(rom, romSize, off, updateSig, COUNT(updateSig))) {
			continue;
		}
		size_t tick = RealtimeBgmGbaBlTarget(rom, romSize, off + 2) - GBA_BASE_ROM0;
		for (size_t i = 0; i < 0x20 && tick + i + 2 <= romSize; i += 2) {
			if (rom[tick + i + 1] >> 3 == 0x09 && RealtimeBgmGbaLiteral(rom, romSize, tick + i) == track0) {
				return GBA_BASE_ROM0 + (uint32_t) off;
			}
		}
	}
	return 0;
}

bool RealtimeBgmSrwLocate(const uint8_t* rom, size_t romSize, struct RealtimeBgmSrw* out) {
	for (size_t n = 0; n < COUNT(variants); ++n) {
		const struct Variant* v = &variants[n];
		long play = RealtimeBgmGbaFind(rom, romSize, v->play, v->playCount);
		if (play < 0) {
			continue;
		}
		long se = RealtimeBgmGbaFind(rom, romSize, v->se, v->seCount);
		long stop = RealtimeBgmGbaFind(rom, romSize, v->stop, v->stopCount);
		if (se < 0 || stop < 0) {
			return false;
		}
		struct RealtimeBgmSrw d = {
			.play = GBA_BASE_ROM0 + (uint32_t) play,
			.stop = GBA_BASE_ROM0 + (uint32_t) stop,
			.channelOn = RealtimeBgmGbaBlTarget(rom, romSize, se + v->channelOn * 2),
			.stopSample = RealtimeBgmGbaBlTarget(rom, romSize, stop + v->stopSample * 2),
			.trackWait = v->trackWait,
			.setVolume = RealtimeBgmGbaBlTarget(rom, romSize, play + v->setVolume * 2),
		};
		uint32_t tables[2] = { RealtimeBgmGbaLiteral(rom, romSize, play + v->musicTable * 2),
			                   RealtimeBgmGbaLiteral(rom, romSize, play + v->sfxTable * 2) };
		for (int sfx = 0; sfx < 2; ++sfx) {
			for (int i = 0; i < TRACKS; ++i) {
				d.track[sfx][i] = RealtimeBgmGbaRom32(rom, romSize, tables[sfx] + i * 4);
				if (!inIwram(d.track[sfx][i])) {
					return false;
				}
			}
		}
		d.trackSize = d.track[0][1] - d.track[0][0];
		if (d.trackSize > 0x100) {
			return false;
		}
		d.volume = firstLiteral(rom, romSize, d.setVolume);
		d.update = findUpdate(rom, romSize, play, d.track[0][0]);
		if (!d.update || !inIwram(d.volume)) {
			return false;
		}
		*out = d;
		return true;
	}
	return false;
}

static uint32_t data(struct GBA* g, uint32_t track) {
	return RealtimeBgmBus32(g, track + TRACK_DATA);
}

static void setData(struct GBA* g, uint32_t track, uint32_t value) {
	g->cpu->memory.store32(g->cpu, track + TRACK_DATA, value, NULL);
}

// Started, and no update() since.
static bool fresh(const struct Srw* m, uint32_t track) {
	return data(m->main, track) && (int16_t) RealtimeBgmBus16(m->main, track + m->d.trackWait) <= 0;
}

static bool anyPlaying(struct GBA* g, const uint32_t tracks[TRACKS]) {
	for (int i = 0; i < TRACKS; ++i) {
		if (data(g, tracks[i])) {
			return true;
		}
	}
	return false;
}

static bool call(struct Srw* m, struct RealtimeBgmShadow* s, uint32_t fn, uint32_t r0, uint32_t r1) {
	return RealtimeBgmGbaCall(s, m->sp[s->sfx], fn, r0, r1);
}

// Every main frame: at Nx the music shadow only looks at every Nth.
static void observe(void* state) {
	struct Srw* m = state;
	for (int i = 0; i < TRACKS; ++i) {
		if (fresh(m, m->d.track[0][i])) {
			++m->starts;
			for (int t = 0; t < TRACKS; ++t) {
				m->song[t] = data(m->main, m->d.track[0][t]);
			}
			return;
		}
	}
}

static bool syncMusic(struct Srw* m, struct RealtimeBgmShadow* s) {
	struct GBA* g = RealtimeBgmGba(s);
	if (m->startsDone != m->starts) {
		m->startsDone = m->starts;
		// For its resets; the tracks it sets from this address are replaced.
		if (!call(m, s, m->d.play, m->d.play, 0)) {
			return false;
		}
		for (int i = 0; i < TRACKS; ++i) {
			setData(g, m->d.track[0][i], m->song[i]);
		}
	} else if (!anyPlaying(m->main, m->d.track[0]) && anyPlaying(g, m->d.track[0])) {
		return call(m, s, m->d.stop, 0, 0);
	}
	return true;
}

static bool syncEffects(struct Srw* m, struct RealtimeBgmShadow* s) {
	struct GBA* g = RealtimeBgmGba(s);
	for (int i = 0; i < TRACKS; ++i) {
		uint32_t track = m->d.track[1][i];
		// In lockstep an effect ends in both at once: this one was cut by play() or stop().
		if (data(g, track) && !data(m->main, track)) {
			if (!call(m, s, m->d.stop, 0, 0)) {
				return false;
			}
			break;
		}
	}
	for (int i = 0; i < TRACKS; ++i) {
		if (fresh(m, m->d.track[1][i])) {
			if (!call(m, s, m->d.channelOn, i, 0)) {
				return false;
			}
			RealtimeBgmGbaCopy(g, m->main, m->d.track[1][i], m->d.trackSize);
		}
	}
	return true;
}

static bool frame(void* state, struct RealtimeBgmShadow* s) {
	struct Srw* m = state;
	struct GBA* g = RealtimeBgmGba(s);
	if (!(s->sfx ? syncEffects(m, s) : syncMusic(m, s))) {
		return false;
	}
	uint8_t left = RealtimeBgmBus8(m->main, m->d.volume), right = RealtimeBgmBus8(m->main, m->d.volume + 1);
	if ((left != RealtimeBgmBus8(g, m->d.volume) || right != RealtimeBgmBus8(g, m->d.volume + 1)) &&
	    !call(m, s, m->d.setVolume, left, right)) {
		return false;
	}
	return call(m, s, m->d.update, 0, 0);
}

// Something plays and every track is one of ours: before the driver's reset the BIOS uses this RAM.
static bool ready(void* state, enum retro_bgm_status* fail) {
	struct Srw* m = state;
	(void) fail;
	bool playing = false;
	for (int i = 0; i < TRACKS * 2; ++i) {
		uint32_t d = data(m->main, m->d.track[i / TRACKS][i % TRACKS]);
		if (d && (d < GBA_BASE_ROM0 || d >= GBA_BASE_ROM0 + GBA_SIZE_ROM0)) {
			return false;
		}
		playing |= d != 0;
	}
	return playing;
}

// Each shadow keeps its own six tracks and silences what the other's had sounding.
static void cloned(void* state, struct RealtimeBgmShadow* s) {
	static const uint32_t dac[PSG_TRACKS] = { GBA_REG_SOUND1CNT_HI, GBA_REG_SOUND2CNT_LO, GBA_REG_SOUND3CNT_LO,
		                                      GBA_REG_SOUND4CNT_LO };
	struct Srw* m = state;
	struct GBA* g = RealtimeBgmGba(s);
	m->sp[s->sfx] = RealtimeBgmGbaPark(s, m->main);
	if (!s->sfx) {
		m->startsDone = m->starts;
	}
	for (int i = 0; i < TRACKS; ++i) {
		bool effect = data(g, m->d.track[1][i]) != 0;
		setData(g, m->d.track[!s->sfx][i], 0);
		if (effect == s->sfx) {
			continue;
		}
		if (i < PSG_TRACKS) {
			GBAIOWrite(g, dac[i], 0);
			if (i == 2) {
				g->audio.psg.ch3.sample = 0; // loading the state left one, and off holds it
			}
		} else {
			call(m, s, m->d.stopSample, i - PSG_TRACKS, 0);
			RealtimeBgmGbaDropSample(g, i - PSG_TRACKS);
		}
	}
}

// No tempo compensation to wait for.
static bool settled(void* state, const struct RealtimeBgmShadow* bgm, const struct RealtimeBgmShadow* sfx) {
	(void) state;
	(void) bgm;
	(void) sfx;
	return true;
}

bool RealtimeBgmSrwEngine(struct mCore* main, const struct RealtimeBgmSrw* d, struct RealtimeBgmEngine* out) {
	struct Srw* m = calloc(1, sizeof(*m));
	if (!m) {
		return false;
	}
	m->main = main->board;
	m->d = *d;
	*out = (struct RealtimeBgmEngine) {
		.state = m,
		.ready = ready,
		.cloned = cloned,
		.frame = frame,
		.settled = settled,
		.observe = observe,
		.destroy = free,
	};
	return true;
}
