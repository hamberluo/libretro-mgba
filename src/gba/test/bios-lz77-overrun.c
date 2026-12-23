/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

// With a full BIOS loaded and vbaBugCompat on, LZ77 data whose last block runs
// past the declared size must stop at that size, as with the HLE BIOS.

#include <mgba/core/core.h>
#include <mgba/gba/core.h>
#include <mgba/internal/arm/arm.h>
#include <mgba/internal/gba/gba.h>
#include <mgba-util/vfs.h>

#include <stdio.h>
#include <string.h>

int main(void) {
	// GBAIsBIOS wants forward branches at the vectors; all of them park in an
	// endless loop, so a fall-through into this BIOS writes nothing.
	static uint32_t bios[0x1000];
	for (uint32_t i = 0; i < 7; ++i) {
		bios[i] = 0xEA000000 | ((0x100 - (i * 4 + 8)) >> 2); // b 0x100
	}
	bios[0x40] = 0xEAFFFFFE; // b .
	static uint8_t rom[0x200];
	static const uint32_t swi = 0xEF110000; // swi 0x110000: LZ77UnCompWram
	memcpy(rom, &swi, sizeof(swi));
	// Size 4: literal 'A', then an 18-byte back-reference (14 past the end)
	static const uint8_t lz[] = { 0x10, 0x04, 0x00, 0x00, 0x40, 'A', 0xF0, 0x00 };
	memcpy(&rom[0x100], lz, sizeof(lz));

	struct mCore* core = GBACoreCreate();
	core->init(core);
	mCoreInitConfig(core, NULL);
	core->loadROM(core, VFileFromConstMemory(rom, sizeof(rom)));
	core->loadBIOS(core, VFileFromConstMemory(bios, sizeof(bios)), 0);
	core->reset(core);
	GBASkipBIOS(core->board);

	struct GBA* gba = core->board;
	gba->vbaBugCompat = true;
	struct ARMCore* cpu = core->cpu;
	for (uint32_t a = 0x02000000; a < 0x02000020; ++a) {
		core->rawWrite8(core, a, -1, 0xEE);
	}
	cpu->gprs[0] = 0x08000100;
	cpu->gprs[1] = 0x02000000;
	core->step(core);

	int failures = 0;
	if (!gba->memory.fullBios) {
		printf("FAIL: BIOS not loaded\n");
		++failures;
	}
	// Entering the real BIOS afterwards would run its own LZ77 over again
	uint32_t pc = cpu->gprs[ARM_PC] - WORD_SIZE_ARM;
	if (pc != 0x08000004) {
		printf("FAIL: pc=%08X, want 08000004\n", pc);
		++failures;
	}
	for (uint32_t a = 0x02000000; a < 0x02000004; ++a) {
		uint8_t v = core->rawRead8(core, a, -1);
		if (v != 'A') {
			printf("FAIL: [%08X]=%02X, want 41\n", a, v);
			++failures;
		}
	}
	for (uint32_t a = 0x02000004; a < 0x02000020; ++a) {
		uint8_t v = core->rawRead8(core, a, -1);
		if (v != 0xEE) {
			printf("FAIL: overrun wrote [%08X]=%02X\n", a, v);
			++failures;
			break;
		}
	}

	mCoreConfigDeinit(&core->config);
	core->deinit(core);
	printf("lz77 overrun: %d failures\n", failures);
	return failures != 0;
}
