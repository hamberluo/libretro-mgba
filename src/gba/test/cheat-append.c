/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

// List codes append cheats while holding the cheat they continue; the list
// grows past its initial capacity, so that cheat must not be read afterwards.

#include <mgba/core/cheats.h>
#include <mgba/internal/gba/cheats.h>
#include "gba/cheats/gameshark.h"

#include <stdio.h>

static int failures;

static struct GBACheatSet* newSet(struct mCheatDevice* device) {
	struct mCheatSet* set = device->createSet(device, NULL);
	mCheatAddSet(device, set);
	return (struct GBACheatSet*) set;
}

int main(void) {
	struct mCheatDevice* device = GBACheatDeviceCreate();

	enum { FILL = 20 };
	struct GBACheatSet* cb = newSet(device);
	GBACheatAddCodeBreaker(cb, 0x52000100, FILL);
	int i;
	for (i = 0; i < FILL; i += 3) {
		GBACheatAddCodeBreaker(cb, 0x00110022, 0x0033);
	}
	if (mCheatListSize(&cb->d.list) != FILL) {
		printf("FAIL: CodeBreaker fill list has %zu cheats\n", mCheatListSize(&cb->d.list));
		++failures;
	}
	for (i = 0; i < (int) mCheatListSize(&cb->d.list); ++i) {
		struct mCheat* cheat = mCheatListGetPointer(&cb->d.list, i);
		if (cheat->address != 0x02000100u + 2 * i) {
			printf("FAIL: CodeBreaker fill entry %d at %08X\n", i, cheat->address);
			++failures;
		}
	}

	struct GBACheatSet* gs = newSet(device);
	GBACheatAddGameSharkRaw(gs, 0x30000000 | FILL, 0x02000000);
	struct mCheat* head = mCheatListGetPointer(&gs->d.list, 0);
	head->operand = 0x12345678;
	for (i = 1; i < FILL; i += 2) {
		GBACheatAddGameSharkRaw(gs, 0x02000000 + i * 4, 0x02000004 + i * 4);
	}
	for (i = 1; i < (int) mCheatListSize(&gs->d.list); ++i) {
		struct mCheat* cheat = mCheatListGetPointer(&gs->d.list, i);
		if (cheat->operand != 0x12345678) {
			printf("FAIL: GameShark list entry %d operand %08X\n", i, cheat->operand);
			++failures;
		}
	}

	mCheatDeviceDestroy(device);
	printf("cheat-append: %d failures\n", failures);
	return failures != 0;
}
