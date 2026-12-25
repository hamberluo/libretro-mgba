/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

// A state saved between a TIMA overflow and its interrupt keeps the TIMA period.

#include <mgba/core/core.h>
#include <mgba/gb/core.h>
#include <mgba/internal/gb/gb.h>
#include <mgba/internal/gb/serialize.h>
#include <mgba-util/vfs.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(void) {
	static uint8_t rom[0x8000];
	static const uint8_t logoStart[4] = { 0xCE, 0xED, 0x66, 0x66 };
	memcpy(&rom[0x104], logoStart, sizeof(logoStart));
	struct mCore* core = GBCoreCreate();
	core->init(core);
	mCoreInitConfig(core, NULL);
	core->loadROM(core, VFileFromConstMemory(rom, sizeof(rom)));
	core->reset(core);
	struct GB* gb = core->board;

	GBTimerUpdateTAC(&gb->timer, 0x5);
	uint32_t period = gb->timer.timaPeriod;
	mTimingSchedule(&gb->timing, &gb->timer.irq, 4);
	struct GBSerializedState* state = malloc(sizeof(*state));
	GBSerialize(gb, state);
	GBDeserialize(gb, state);

	int failures = gb->timer.timaPeriod != period;
	if (failures) {
		printf("FAIL: timaPeriod %X after load, %X before\n", gb->timer.timaPeriod, period);
	}
	free(state);
	mCoreConfigDeinit(&core->config);
	core->deinit(core);
	printf("timer-state: %d failures\n", failures);
	return failures;
}
