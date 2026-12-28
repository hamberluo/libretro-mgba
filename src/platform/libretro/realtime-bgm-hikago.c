/* Copyright (c) 2013-2026 Jeffrey Pfau
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#include "realtime-bgm-gba.h"

#include <mgba/core/core.h>
#include <mgba/internal/arm/isa-inlines.h>
#include <mgba/internal/gba/io.h>

#include <stdlib.h>
#include <string.h>

// Konami's sequencer in Hikaru no Go 1 and 2: the music tracks, the effect tracks, then the driver's own
// fields in one block of IWRAM.
// The game's main loop calls start(), which picks up the song and effect asked for, and VBlank tick().
// The DMA1 interrupt, every 16 samples, mixes in game 2 and in game 1 counts them to start the buffer
// over, so a shadow keeps that one interrupt and spins between our calls instead of halting. Game 1
// mixes in tick(), which takes longer than 16 samples: there the interrupt stays on during our calls.

// From the flags on.
#define FLAGS 0x0
#define SONG_ASKED 0x2
#define SONG 0x6
#define FADE_STEP 0xA // u8, then u8: the level faded to
#define FADE_TARGET 0xB

#define FLAG_STOP_MUSIC 0x0001
#define FLAG_STOP_EFFECTS 0x0004
#define FLAG_EFFECTS 0x0040 // some effect track plays
#define FLAG_PLAYING 0x0080
#define FLAG_PAUSED 0x0100
#define FLAG_SEEKING 0x2000 // the game ticks a song forward to where it left it
#define FLAG_TICKED 0x4000 // since the song started

#define NO_SONG 0xFFFF

#define DMA_IRQ_ON 0xC000

struct Hikago {
	struct GBA* main;
	struct RealtimeBgmHikago d;
	uint32_t sp[2]; // per shadow (RealtimeBgmShadow.sfx)
	unsigned starts;
	unsigned startsDone;
	bool resumed; // the last start went to the middle of the song
	uint16_t song; // main's, NO_SONG while none plays
	uint8_t fadeIn;
	uint8_t fadeTarget; // main's, as of the last sync
};

#define COUNT(a) (sizeof(a) / sizeof(a[0]))

static const uint16_t startSig1[] = { 0xB510, 0xF000, 0xF800, 0x4800, 0x4684, 0x22C5, 0x0052, 0x4462, 0x2300, 0x5ED4,
	0x2C00, 0xDB78, 0x20C4, 0x0040, 0x4460, 0x8801, 0x2080, 0x4008, 0x2800, 0xD022 };
static const uint16_t tickSig1[] = { 0xB500, 0x4A00, 0x21C4, 0x0049, 0x1850, 0x8801, 0x2080, 0x0180, 0x4008, 0x2800,
	0xD104, 0x1C10, 0xF000, 0xF800, 0xF000, 0xF800, 0xBC01, 0x4700 };
static const uint16_t startSig2[] = { 0xB530, 0xF000, 0xF800, 0x4D00, 0x4800, 0x182A, 0x2100, 0x5E54, 0x2C00, 0xDA00,
	0xE07D, 0x238F, 0x009B, 0x18E8, 0x8801, 0x2080, 0x4008, 0x2800, 0xD020 };
static const uint16_t tickSig2[] = { 0xB500, 0x4A00, 0x218F, 0x0089, 0x1850, 0x8801, 0x2080, 0x0180, 0x4008, 0x2800,
	0xD102, 0x1C10, 0xF000, 0xF800, 0xBC01, 0x4700 };

static const struct {
	const uint16_t* start;
	size_t startCount;
	const uint16_t* tick;
	size_t tickCount;
	struct RealtimeBgmHikagoLayout layout;
} games[] = {
	{ startSig1, COUNT(startSig1), tickSig1, COUNT(tickSig1),
	  { .songData = 0x04, .effects = 0xF8, .effectCount = 6, .effectSize = 0x18, .control = 0x188, .fadeIn = 0x0C,
	    .mixesInTick = true } },
	{ startSig2, COUNT(startSig2), tickSig2, COUNT(tickSig2),
	  { .songData = 0x08, .effects = 0x15C, .effectCount = 8, .effectSize = 0x1C, .control = 0x23C, .fadeIn = 0x0D } },
};

bool RealtimeBgmHikagoLocate(const uint8_t* rom, size_t romSize, struct RealtimeBgmHikago* out) {
	long start = -1, tick = -1;
	size_t game = 0;
	for (; game < COUNT(games); ++game) {
		start = RealtimeBgmGbaFind(rom, romSize, games[game].start, games[game].startCount);
		tick = start < 0 ? -1 : RealtimeBgmGbaFind(rom, romSize, games[game].tick, games[game].tickCount);
		if (tick >= 0) {
			break;
		}
	}
	if (game == COUNT(games)) {
		return false;
	}
	uint32_t state = RealtimeBgmGbaLiteral(rom, romSize, tick + 2);
	if (state < 0x03000000 || state >= 0x03007000) {
		return false;
	}
	for (size_t off = 0xC0; off + 2 <= romSize; off += 2) {
		if (rom[off] == 0xFE && rom[off + 1] == 0xE7) {
			*out = (struct RealtimeBgmHikago) {
				.start = GBA_BASE_ROM0 + (uint32_t) start,
				.tick = GBA_BASE_ROM0 + (uint32_t) tick,
				.state = state,
				.park = GBA_BASE_ROM0 + (uint32_t) off,
				.layout = games[game].layout,
			};
			return true;
		}
	}
	return false;
}

static uint32_t control(const struct Hikago* m, uint32_t field) {
	return m->d.state + m->d.layout.control + field;
}

static uint16_t get16(struct Hikago* m, struct GBA* g, uint32_t field) {
	return RealtimeBgmBus16(g, control(m, field));
}

static uint8_t get8(struct Hikago* m, struct GBA* g, uint32_t field) {
	return RealtimeBgmBus8(g, control(m, field));
}

static void set16(struct Hikago* m, struct GBA* g, uint32_t field, uint16_t value) {
	g->cpu->memory.store16(g->cpu, control(m, field), value, NULL);
}

static void set8(struct Hikago* m, struct GBA* g, uint32_t field, uint8_t value) {
	g->cpu->memory.store8(g->cpu, control(m, field), value, NULL);
}

static void spin(struct Hikago* m, struct RealtimeBgmShadow* s) {
	struct GBA* g = RealtimeBgmGba(s);
	struct ARMCore* cpu = g->cpu;
	cpu->halted = 0;
	ARMSetPrivilegeMode(cpu, MODE_SYSTEM);
	cpu->gprs[ARM_SP] = m->sp[s->sfx];
	cpu->cpsr.t = 1;
	_ARMSetMode(cpu, MODE_THUMB);
	cpu->gprs[ARM_PC] = m->d.park;
	ThumbWritePC(cpu);
	cpu->cpsr.i = 0;
	// Again every time: the game's handler turns others on.
	GBAIOWrite(g, GBA_REG_IE, 1 << GBA_IRQ_DMA1);
	GBAIOWrite(g, GBA_REG_IME, 1);
}

static bool call(struct Hikago* m, struct RealtimeBgmShadow* s, uint32_t fn) {
	if (m->d.layout.mixesInTick) {
		return RealtimeBgmGbaCallFromLoop(s, m->d.park, fn);
	}
	bool ok = RealtimeBgmGbaCall(s, m->sp[s->sfx], fn, 0, 0);
	spin(m, s);
	return ok;
}

// Every main frame: at Nx the music shadow only looks at every Nth.
static void observe(void* state) {
	struct Hikago* m = state;
	uint16_t flags = get16(m, m->main, FLAGS);
	if (flags & FLAG_SEEKING) {
		return;
	}
	uint16_t song = flags & FLAG_PLAYING ? get16(m, m->main, SONG) : NO_SONG;
	bool fresh = !(flags & FLAG_TICKED);
	if (song != NO_SONG && (fresh || song != m->song)) {
		++m->starts;
		m->resumed = !fresh;
		m->fadeIn = get8(m, m->main, m->d.layout.fadeIn);
	}
	m->song = song;
}

// The game's own resume ticks the song through from its start; main's tracks have that done.
static void resumeMusic(struct Hikago* m, struct GBA* g) {
	const uint16_t taken = FLAG_PLAYING | FLAG_PAUSED | FLAG_TICKED;
	const struct RealtimeBgmHikagoLayout* l = &m->d.layout;
	RealtimeBgmGbaCopy(g, m->main, m->d.state, l->effects);
	RealtimeBgmGbaCopy(g, m->main, control(m, SONG), l->fadeIn + 1 - SONG);
	m->fadeTarget = get8(m, m->main, FADE_TARGET);
	set16(m, g, FLAGS, (get16(m, g, FLAGS) & ~(taken | FLAG_STOP_MUSIC)) | (get16(m, m->main, FLAGS) & taken));
}

static void syncMusic(struct Hikago* m, struct GBA* g) {
	bool started = m->startsDone != m->starts && m->song != NO_SONG;
	m->startsDone = m->starts;
	if (started && m->resumed) {
		resumeMusic(m, g);
		return;
	}
	uint16_t flags = get16(m, m->main, FLAGS);
	uint8_t target = get8(m, m->main, FADE_TARGET);
	if (target != m->fadeTarget) {
		m->fadeTarget = target;
		set8(m, g, FADE_TARGET, target);
		set8(m, g, FADE_STEP, get8(m, m->main, FADE_STEP));
	}
	uint16_t own = (get16(m, g, FLAGS) & ~FLAG_PAUSED) | (flags & FLAG_PAUSED);
	if (started) {
		set16(m, g, SONG_ASKED, m->song);
		set8(m, g, m->d.layout.fadeIn, m->fadeIn);
	} else if (!(flags & FLAG_PLAYING) && (own & FLAG_PLAYING)) {
		own |= FLAG_STOP_MUSIC;
	}
	set16(m, g, FLAGS, own);
}

// In lockstep, a track that differs is one the game started or stopped.
static void syncEffects(struct Hikago* m, struct GBA* g) {
	const struct RealtimeBgmHikagoLayout* l = &m->d.layout;
	for (uint32_t i = 0; i < l->effectCount; ++i) {
		uint32_t track = m->d.state + l->effects + i * l->effectSize;
		for (uint32_t b = 0; b < l->effectSize; ++b) {
			if (RealtimeBgmBus8(m->main, track + b) != RealtimeBgmBus8(g, track + b)) {
				RealtimeBgmGbaCopy(g, m->main, track, l->effectSize);
				set16(m, g, FLAGS, get16(m, g, FLAGS) | (get16(m, m->main, FLAGS) & FLAG_EFFECTS));
				break;
			}
		}
	}
}

static bool frame(void* state, struct RealtimeBgmShadow* s) {
	struct Hikago* m = state;
	if (s->sfx) {
		syncEffects(m, RealtimeBgmGba(s));
	} else {
		syncMusic(m, RealtimeBgmGba(s));
	}
	return call(m, s, m->d.start) && call(m, s, m->d.tick);
}

// A song is up and its mixer runs.
static bool ready(void* state, enum retro_bgm_status* fail) {
	struct Hikago* m = state;
	(void) fail;
	uint32_t data = RealtimeBgmBus32(m->main, m->d.state + m->d.layout.songData);
	return data >= GBA_BASE_ROM0 && data < GBA_BASE_ROM0 + GBA_SIZE_ROM0 &&
	       (get16(m, m->main, FLAGS) & FLAG_PLAYING) &&
	       (RealtimeBgmBus16(m->main, GBA_BASE_IO | GBA_REG_DMA1CNT_HI) & DMA_IRQ_ON) == DMA_IRQ_ON;
}

static void cloned(void* state, struct RealtimeBgmShadow* s) {
	struct Hikago* m = state;
	struct GBA* g = RealtimeBgmGba(s);
	m->sp[s->sfx] = RealtimeBgmGbaPark(s, m->main);
	if (!s->sfx) {
		m->startsDone = m->starts;
		m->fadeTarget = get8(m, m->main, FADE_TARGET);
	}
	set16(m, g, FLAGS, get16(m, g, FLAGS) | (s->sfx ? FLAG_STOP_MUSIC : FLAG_STOP_EFFECTS));
	set16(m, g, SONG_ASKED, 0xFFFF); // main's; its start reaches the shadow through observe()
	spin(m, s);
}

// No tempo compensation to wait for.
static bool settled(void* state, const struct RealtimeBgmShadow* bgm, const struct RealtimeBgmShadow* sfx) {
	(void) state;
	(void) bgm;
	(void) sfx;
	return true;
}

bool RealtimeBgmHikagoEngine(struct mCore* main, const struct RealtimeBgmHikago* d, struct RealtimeBgmEngine* out) {
	struct Hikago* m = calloc(1, sizeof(*m));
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
