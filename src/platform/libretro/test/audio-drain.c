/* Copyright (c) 2013-2026 Jeffrey Pfau
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

// At the 65536 Hz output rate (the m4a engine's rate) GBA audio skips the
// resampler. More than one output buffer waiting must reach the frontend in
// full without overrunning that buffer (run under ASan).

#include "../libretro_link.h"
#include "link-rom.h"

#include <mgba/core/core.h>
#include <mgba-util/audio-buffer.h>
#include <mgba-util/common.h>

#include <stdio.h>
#include <stdlib.h>

struct mCore* RetroCoreForTesting(void);

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

static size_t framesOut;

static bool env(unsigned cmd, void* data) {
	UNUSED(cmd);
	UNUSED(data);
	return false;
}
static void video(const void* data, unsigned w, unsigned h, size_t pitch) {
	UNUSED(data);
	UNUSED(w);
	UNUSED(h);
	UNUSED(pitch);
}
static size_t audio(const int16_t* data, size_t frames) {
	UNUSED(data);
	framesOut += frames;
	return frames;
}
static void poll(void) {}
static int16_t inputState(unsigned port, unsigned device, unsigned index, unsigned id) {
	UNUSED(port);
	UNUSED(device);
	UNUSED(index);
	UNUSED(id);
	return 0;
}

static uint8_t rom[LINK_GBA_ROM_SIZE];

int main(void) {
	retro_set_environment(env);
	retro_set_video_refresh(video);
	retro_set_audio_sample_batch(audio);
	retro_set_input_poll(poll);
	retro_set_input_state(inputState);
	retro_init();

	linkBuildGbaRom(rom);
	struct retro_game_info info = { .path = NULL, .data = rom, .size = sizeof(rom) };
	CHECK(retro_load_game(&info));
	retro_run(); // deferred setup

	struct mCore* core = RetroCoreForTesting();
	core->busWrite16(core, 0x04000088, 0x4200); // SOUNDBIAS resolution 1
	retro_run();
	CHECK(core->audioSampleRate(core) == 65536);

	// Two frames' worth past the 2048-frame output buffer.
	enum { WAITING = 3000 };
	static int16_t pending[WAITING * 2];
	struct mAudioBuffer* buffer = core->getAudioBuffer(core);
	mAudioBufferClear(buffer);
	CHECK(mAudioBufferWrite(buffer, pending, WAITING) == WAITING);
	framesOut = 0;
	retro_run();
	CHECK(framesOut > WAITING);

	retro_unload_game();
	retro_deinit();

	if (failures) {
		printf("audio-drain: %d failure(s)\n", failures);
		return 1;
	}
	printf("audio-drain: ok\n");
	return 0;
}
