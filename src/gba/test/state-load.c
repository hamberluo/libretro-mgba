/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

// Loading a state must give the same machine whatever ran before the load.

#include <mgba/core/core.h>
#include <mgba/gba/core.h>
#include <mgba/internal/gba/audio.h>
#include <mgba/internal/gba/dma.h>
#include <mgba/internal/gba/gba.h>
#include <mgba/internal/gba/io.h>
#include <mgba/internal/gba/serialize.h>
#include <mgba-util/vfs.h>

#include <stdio.h>
#include <stdlib.h>

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { ++failures; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

int main(void) {
	static uint32_t rom[0x80];
	struct mCore* core = GBACoreCreate();
	core->init(core);
	mCoreInitConfig(core, NULL);
	core->loadROM(core, VFileFromConstMemory(rom, sizeof(rom)));
	core->reset(core);
	GBASkipBIOS(core->board);
	struct GBA* gba = core->board;
	struct GBASerializedState* state = malloc(sizeof(*state));

	gba->memory.biosPrefetch = 0;
	GBASerialize(gba, state);
	gba->memory.biosPrefetch = 0xE3A02004;
	GBADeserialize(gba, state);
	CHECK(gba->memory.biosPrefetch == 0, "biosPrefetch %08X after loading a state with 0", gba->memory.biosPrefetch);

	// A sound DMA the game programmed as 16-bit with an incrementing destination,
	// saved mid-burst after the FIFO forced it to 32-bit and a fixed destination.
	struct GBADMA* dma = &gba->memory.dma[1];
	GBAIOWrite32(gba, GBA_REG_DMA1SAD_LO, 0x02000000);
	GBAIOWrite32(gba, GBA_REG_DMA1DAD_LO, GBA_BASE_IO | GBA_REG_FIFO_A_LO);
	GBAIOWrite(gba, GBA_REG_DMA1CNT_HI, 0x8000 | (GBA_DMA_TIMING_CUSTOM << 12) | 0x0200);
	GBAAudioScheduleFifoDma(&gba->audio, 1, dma);
	struct GBADMA saved = *dma;
	GBASerialize(gba, state);
	GBADeserialize(gba, state);
	CHECK(dma->reg == saved.reg, "DMA1 reg %04X after load, %04X before", dma->reg, saved.reg);
	CHECK(dma->sourceOffset == saved.sourceOffset, "DMA1 sourceOffset %d after load, %d before", dma->sourceOffset, saved.sourceOffset);
	CHECK(dma->destOffset == saved.destOffset, "DMA1 destOffset %d after load, %d before", dma->destOffset, saved.destOffset);

	// A bootleg cart's flags (2 bytes) sit right before the SIO event.
	gba->memory.unl.type = GBA_UNL_CART_VFAME;
	mTimingSchedule(&gba->timing, &gba->sio.completeEvent, 0x1234);
	GBASerialize(gba, state);
	gba->memory.unl.type = GBA_UNL_CART_NONE;
	uint32_t sioWhen = state->hw.sioNextEvent;
	CHECK(sioWhen == 0x1234, "sioNextEvent %X saved, 0x1234 scheduled", sioWhen);

	free(state);
	mCoreConfigDeinit(&core->config);
	core->deinit(core);
	printf("state-load: %d failures\n", failures);
	return failures != 0;
}
