/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

// A GameShark code 9nVVLLHH writes WRAM bank n, not the bank that happens to be mapped.

#include <mgba/core/cheats.h>
#include <mgba/core/core.h>
#include <mgba/gb/core.h>
#include <mgba/internal/gb/gb.h>
#include <mgba-util/vfs.h>

#include <stdio.h>
#include <string.h>

static int failures = 0;

static void expect(struct mCore* core, const char* what, uint16_t address, int bank, uint8_t want) {
	uint8_t got = core->rawRead8(core, address, bank);
	if (got != want) {
		++failures;
		printf("FAIL: %s: bank %d has %02X, not %02X\n", what, bank, got, want);
	}
}

int main(void) {
	static uint8_t rom[0x8000];
	static const uint8_t logoStart[4] = { 0xCE, 0xED, 0x66, 0x66 };
	memcpy(&rom[0x104], logoStart, sizeof(logoStart));
	rom[0x143] = 0xC0;
	struct mCore* core = GBCoreCreate();
	core->init(core);
	mCoreInitConfig(core, NULL);
	core->loadROM(core, VFileFromConstMemory(rom, sizeof(rom)));
	core->reset(core);
	if (((struct GB*) core->board)->model < GB_MODEL_CGB) {
		printf("FAIL: not a Game Boy Color\n");
		return 1;
	}

	struct mCheatDevice* device = core->cheatDevice(core);
	struct mCheatSet* set = device->createSet(device, NULL);
	mCheatAddSet(device, set);
	mCheatAddLine(set, "91A3EADC", 0);
	mCheatAddLine(set, "925510D0", 0);
	mCheatAddLine(set, "017720D0", 0);
	mCheatAddLine(set, "916600C1", 0);
	mCheatAddLine(set, "C101:0D", 0);

	int bank;
	for (bank = 1; bank < 8; ++bank) {
		core->rawWrite8(core, 0xDCEA, bank, 0);
		core->rawWrite8(core, 0xD010, bank, 0);
		core->rawWrite8(core, 0xD020, bank, 0);
	}
	core->busWrite8(core, 0xFF70, 4);
	mCheatRefresh(device, set);
	for (bank = 1; bank < 8; ++bank) {
		expect(core, "91 code", 0xDCEA, bank, bank == 1 ? 0xA3 : 0);
		expect(core, "92 code", 0xD010, bank, bank == 2 ? 0x55 : 0);
		expect(core, "01 code", 0xD020, bank, bank == 4 ? 0x77 : 0);
	}
	expect(core, "91 code below D000", 0xC100, 0, 0x66);
	expect(core, "VBA code", 0xC101, 0, 0x0D);

	mCoreConfigDeinit(&core->config);
	core->deinit(core);
	printf("cheat-bank: %d failures\n", failures);
	return failures != 0;
}
