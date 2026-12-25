/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

// CMP/CMN/TEQ/TST with Rd=PC only set flags: unlike SUBS PC, they don't
// copy SPSR into CPSR.

#include <mgba/core/core.h>
#include <mgba/gba/core.h>
#include <mgba/internal/arm/arm.h>
#include <mgba/internal/gba/gba.h>
#include <mgba-util/vfs.h>

#include <stdio.h>

static int failures;

static void run(const char* name, uint32_t op, int z) {
	static uint32_t rom[0x80];
	rom[0] = 0xE321F0D2; // msr cpsr_c, #0xD2 (IRQ mode)
	rom[1] = 0xE369F01F; // msr spsr_fc, #0x1F (System mode, flags clear)
	rom[2] = op;

	struct mCore* core = GBACoreCreate();
	core->init(core);
	mCoreInitConfig(core, NULL);
	core->loadROM(core, VFileFromConstMemory(rom, sizeof(rom)));
	core->reset(core);
	GBASkipBIOS(core->board);
	struct ARMCore* cpu = core->cpu;
	cpu->gprs[0] = 0;
	core->step(core);
	core->step(core);
	core->step(core);

	if (cpu->cpsr.priv != MODE_IRQ || cpu->cpsr.z != z) {
		printf("FAIL: %s: mode=%02X z=%d\n", name, cpu->cpsr.priv, cpu->cpsr.z);
		++failures;
	}
	mCoreConfigDeinit(&core->config);
	core->deinit(core);
}

int main(void) {
	run("cmp", 0xE350F000, 1); // cmp r0, #0 with Rd=PC
	run("cmn", 0xE370F001, 0); // cmn r0, #1
	run("teq", 0xE330F000, 1); // teq r0, #0
	run("tst", 0xE310F001, 1); // tst r0, #1
	printf("arm-test-pc: %d failures\n", failures);
	return failures != 0;
}
