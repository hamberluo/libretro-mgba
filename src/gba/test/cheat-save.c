/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

// A code without a master code writes at every frame end. A game checksums and
// copies its save over several frames, so a write in between breaks the save.

#include <mgba/core/cheats.h>
#include <mgba/core/core.h>
#include <mgba/gba/core.h>
#include <mgba/internal/arm/arm.h>
#include <mgba/internal/gba/gba.h>
#include <mgba-util/vfs.h>

#include <stdio.h>
#include <string.h>

#define TARGET 0x02001330

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { ++failures; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

enum Access { NONE, SRAM_WRITE, SRAM_READ, FLASH_READ, EEPROM_READ, TILT_READ };

// Runs one frame and returns whether the code wrote.
static bool frame(struct GBA* gba, enum Access access) {
	struct ARMCore* cpu = gba->cpu;
	cpu->memory.store8(cpu, TARGET, 0, 0);
	switch (access) {
	case NONE:
		break;
	case SRAM_WRITE:
		cpu->memory.store8(cpu, GBA_BASE_SRAM, 1, 0);
		break;
	case SRAM_READ:
	case FLASH_READ:
		cpu->memory.load8(cpu, GBA_BASE_SRAM, 0);
		break;
	case EEPROM_READ:
		cpu->memory.load16(cpu, 0x0D000000, 0);
		break;
	case TILT_READ:
		cpu->memory.load8(cpu, GBA_BASE_SRAM + 0x8200, 0);
		break;
	}
	++gba->video.frameCounter;
	GBAFrameEnded(gba);
	return cpu->memory.load8(cpu, TARGET, 0) == 0x64;
}

static int framesUntilWrite(struct GBA* gba, enum Access access, int limit) {
	int i;
	for (i = 0; i < limit && !frame(gba, access); ++i) {
	}
	return i;
}

int main(void) {
	static uint32_t rom[0x80];
	struct mCore* core = GBACoreCreate();
	core->init(core);
	mCoreInitConfig(core, NULL);
	core->loadROM(core, VFileFromConstMemory(rom, sizeof(rom)));
	core->loadSave(core, VFileMemChunk(NULL, 0));
	core->reset(core);
	struct GBA* gba = core->board;

	struct mCheatDevice* device = core->cheatDevice(core);
	struct mCheatSet* set = device->createSet(device, "code");
	mCheatAddSet(device, set);
	set->enabled = true;
	CHECK(mCheatAddLine(set, "02001330:64", 0), "code rejected");
	CHECK(frame(gba, NONE), "code does not write at all");

	static const struct {
		const char* name;
		enum GBASavedataType type;
		enum Access access;
	} saves[] = {
		{ "SRAM write", GBA_SAVEDATA_SRAM, SRAM_WRITE },
		{ "SRAM read", GBA_SAVEDATA_SRAM, SRAM_READ },
		{ "Flash read", GBA_SAVEDATA_FLASH512, FLASH_READ },
		{ "EEPROM read", GBA_SAVEDATA_EEPROM, EEPROM_READ },
	};
	size_t i;
	for (i = 0; i < sizeof(saves) / sizeof(*saves); ++i) {
		GBASavedataForceType(&gba->memory.savedata, saves[i].type);
		CHECK(!frame(gba, saves[i].access), "%s: code wrote in the frame of the access", saves[i].name);
		CHECK(!frame(gba, NONE), "%s: code wrote between two blocks", saves[i].name);
		int n = framesUntilWrite(gba, NONE, 60);
		CHECK(n < 60, "%s: code never came back", saves[i].name);
	}

	// Save memory used as work RAM must not disable codes for good.
	GBASavedataForceType(&gba->memory.savedata, GBA_SAVEDATA_SRAM);
	CHECK(framesUntilWrite(gba, SRAM_WRITE, 3600) < 3600, "code never writes while SRAM is in constant use");
	CHECK(frame(gba, SRAM_WRITE), "code stopped again while SRAM is in constant use");

	// The tilt sensor answers at save addresses and is polled every frame.
	framesUntilWrite(gba, NONE, 60);
	GBASavedataForceType(&gba->memory.savedata, GBA_SAVEDATA_FORCE_NONE);
	gba->memory.hw.devices |= HW_TILT;
	CHECK(frame(gba, TILT_READ), "tilt read held the code");
	gba->memory.hw.devices &= ~HW_TILT;

	mCoreConfigDeinit(&core->config);
	core->deinit(core);
	printf("cheat-save: %d failures\n", failures);
	return failures != 0;
}
