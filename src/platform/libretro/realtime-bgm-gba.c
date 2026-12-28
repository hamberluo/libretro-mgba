/* Copyright (c) 2013-2026 Jeffrey Pfau
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#include "realtime-bgm-gba.h"

#include <mgba/core/core.h>
#include <mgba/internal/arm/isa-inlines.h>
#include <mgba/internal/gba/io.h>

#include <string.h>

#define ROM_BASE 0x08000000u
// Return address for injected calls: the ROM entry, never reached by a driver.
#define SENTINEL 0x08000001u
#define CALL_BUDGET 2000000

uint32_t RealtimeBgmGbaPark(struct RealtimeBgmShadow* s, const struct GBA* main) {
	struct GBA* g = RealtimeBgmGba(s);
	// Free below SP by the ABI, and game code never runs here again.
	ARMSetPrivilegeMode(g->cpu, MODE_SYSTEM);
	g->memory.io[GBA_REG(IE)] = 0;
	g->memory.io[GBA_REG(IME)] = 0;
	GBAHalt(g);
	g->audio.masterVolume = main->audio.masterVolume;
	return g->cpu->gprs[ARM_SP];
}

bool RealtimeBgmGbaCall(struct RealtimeBgmShadow* s, uint32_t sp, uint32_t fn, uint32_t r0, uint32_t r1) {
	struct GBA* g = RealtimeBgmGba(s);
	struct ARMCore* cpu = g->cpu;
	cpu->halted = 0;
	cpu->cpsr.i = 1;
	ARMSetPrivilegeMode(cpu, MODE_SYSTEM);
	cpu->gprs[0] = r0;
	cpu->gprs[1] = r1;
	cpu->gprs[ARM_SP] = sp;
	cpu->gprs[ARM_LR] = SENTINEL;
	cpu->cpsr.t = 1;
	_ARMSetMode(cpu, MODE_THUMB);
	cpu->gprs[ARM_PC] = fn & ~1u;
	ThumbWritePC(cpu);
	for (long budget = CALL_BUDGET; budget > 0; --budget) {
		uint32_t pc = cpu->gprs[ARM_PC];
		if (pc >= (SENTINEL & ~1u) && pc <= (SENTINEL & ~1u) + 8) { // pc runs ahead by the prefetch
			GBAHalt(g);
			return true;
		}
		ARMRun(cpu);
	}
	GBAHalt(g);
	return false;
}

static bool runToLoop(struct ARMCore* cpu, uint32_t park) {
	for (long budget = CALL_BUDGET; budget > 0; --budget) {
		if (cpu->gprs[ARM_PC] == park + WORD_SIZE_THUMB) {
			return true;
		}
		ARMRun(cpu);
	}
	return false;
}

bool RealtimeBgmGbaCallFromLoop(struct RealtimeBgmShadow* s, uint32_t park, uint32_t fn) {
	struct ARMCore* cpu = RealtimeBgmGba(s)->cpu;
	if (!runToLoop(cpu, park)) {
		return false;
	}
	cpu->gprs[ARM_LR] = park | 1;
	cpu->gprs[ARM_PC] = fn & ~1u;
	ThumbWritePC(cpu);
	return runToLoop(cpu, park);
}

void RealtimeBgmGbaDropSample(struct GBA* g, int channel) {
	struct GBAAudioFIFO* fifo = channel ? &g->audio.chB : &g->audio.chA;
	memset(fifo->samples, 0, sizeof(fifo->samples));
	memset(fifo->fifo, 0, sizeof(fifo->fifo));
	fifo->internalSample = 0;
	fifo->internalRemaining = 0;
}

void RealtimeBgmGbaCopy(struct GBA* to, struct GBA* from, uint32_t address, uint32_t size) {
	for (uint32_t i = 0; i < size; ++i) {
		to->cpu->memory.store8(to->cpu, address + i, RealtimeBgmBus8(from, address + i), NULL);
	}
}

static uint16_t rom16(const uint8_t* rom, size_t off) {
	return rom[off] | rom[off + 1] << 8;
}

static uint16_t sigMask(uint16_t op) {
	switch (op >> 11) {
	case 0x1E: // BL, both halves
	case 0x1F:
		return 0xF800;
	case 0x09: // LDR rd, [pc, #]
		return 0xFF00;
	default:
		return 0xFFFF;
	}
}

bool RealtimeBgmGbaMatches(const uint8_t* rom, size_t romSize, size_t off, const uint16_t* sig, size_t count) {
	if (off > romSize || romSize - off < count * 2) {
		return false;
	}
	for (size_t i = 0; i < count; ++i) {
		if ((rom16(rom, off + i * 2) ^ sig[i]) & sigMask(sig[i])) {
			return false;
		}
	}
	return true;
}

long RealtimeBgmGbaFind(const uint8_t* rom, size_t romSize, const uint16_t* sig, size_t count) {
	long found = -1;
	for (size_t off = 0; off + count * 2 <= romSize; off += 4) {
		if (RealtimeBgmGbaMatches(rom, romSize, off, sig, count)) {
			if (found >= 0) {
				return -1;
			}
			found = (long) off;
		}
	}
	return found;
}

uint32_t RealtimeBgmGbaBlTarget(const uint8_t* rom, size_t romSize, size_t off) {
	if (off > romSize || romSize - off < 4) {
		return 0;
	}
	uint32_t hi = rom16(rom, off) & 0x7FF, lo = rom16(rom, off + 2) & 0x7FF;
	int32_t d = (int32_t) (hi << 21) >> 9;
	return ROM_BASE + (uint32_t) off + 4 + (uint32_t) d + (lo << 1);
}

uint32_t RealtimeBgmGbaRom32(const uint8_t* rom, size_t romSize, uint32_t address) {
	size_t off = address - ROM_BASE;
	if (address < ROM_BASE || off > romSize || romSize - off < 4) {
		return 0;
	}
	return rom16(rom, off) | (uint32_t) rom16(rom, off + 2) << 16;
}

uint32_t RealtimeBgmGbaLiteral(const uint8_t* rom, size_t romSize, size_t off) {
	if (off > romSize || romSize - off < 2) {
		return 0;
	}
	return RealtimeBgmGbaRom32(rom, romSize, ROM_BASE + (uint32_t) ((off + 4) & ~(size_t) 3) + (rom16(rom, off) & 0xFF) * 4);
}

enum retro_bgm_status RealtimeBgmGbaEngine(struct mCore* main, const uint8_t* rom, size_t romSize,
                                           struct RealtimeBgmEngine* out) {
	struct RealtimeBgmM4a m4a;
	struct RealtimeBgmStream stream;
	struct RealtimeBgmSrw srw;
	struct RealtimeBgmHikago hikago;
	enum retro_bgm_status status = RealtimeBgmLocate(rom, romSize, &m4a);
	bool made;
	if (status == RETRO_BGM_OK) {
		made = RealtimeBgmM4aEngine(main, rom, romSize, &m4a, out);
	} else if (RealtimeBgmStreamLocate(rom, romSize, &stream)) {
		made = RealtimeBgmStreamEngine(main, &stream, out);
	} else if (RealtimeBgmSrwLocate(rom, romSize, &srw)) {
		made = RealtimeBgmSrwEngine(main, &srw, out);
	} else if (RealtimeBgmHikagoLocate(rom, romSize, &hikago)) {
		made = RealtimeBgmHikagoEngine(main, &hikago, out);
	} else {
		return status;
	}
	return made ? RETRO_BGM_OK : RETRO_BGM_NOT_M4A;
}
