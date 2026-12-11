/* Copyright (c) 2013-2026 Jeffrey Pfau
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

// Headless GXA probe, the PROBE of gba-gxa's examples/binary-hook/test/run.sh.
//   ROM=<file.gba> (its .gxa beside it) FRAMES=<n, default 400> gxa-probe
// prints "f <frame> ch <n> track <id> state <bits> pos <ms>" when a channel's track or state changes and
// "f <frame> music <bits>" when MUSIC changes. Without ROM it checks itself on the conformance ROM:
// channel 0 must be seen playing track 1 and then ended.

#include "../libretro_gxa.h"

#include <mgba/core/core.h>
#include <mgba-util/common.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct mCore* RetroCoreForTesting(void);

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

#define GXA 0x04FFFA00
#define GXA_PLAYING 1
#define GXA_ENDED 4

int main(void) {
	char self[1024];
	const char* rom = getenv("ROM");
	bool check = !rom;
	if (check) {
		const char* slash = strrchr(__FILE__, '/');
		snprintf(self, sizeof(self), "%.*s/../../../gba/test/gxa/conformance.gba", (int) (slash - __FILE__), __FILE__);
		rom = self;
	}
	int frames = getenv("FRAMES") ? atoi(getenv("FRAMES")) : 400;
	retro_set_environment(env);
	retro_set_video_refresh(video);
	retro_set_audio_sample_batch(audio);
	retro_set_input_poll(poll);
	retro_set_input_state(inputState);
	retro_init();
	struct retro_game_info info = { .path = rom, .data = NULL, .size = 0 };
	if (!retro_load_game(&info)) {
		printf("FAIL cannot load %s\n", rom);
		return 1;
	}
	fprintf(stderr, "pack status %d\n", retro_gxa_status());
	struct mCore* core = RetroCoreForTesting();
	unsigned last[4][2] = { { ~0u, ~0u }, { ~0u, ~0u }, { ~0u, ~0u }, { ~0u, ~0u } };
	unsigned lastMusic = ~0u;
	bool played = false, ended = false;
	int f, ch;
	for (f = 0; f < frames; ++f) {
		retro_run();
		for (ch = 0; ch < 4; ++ch) {
			uint32_t base = GXA + 0x10 + 0x10 * ch;
			unsigned track = core->busRead16(core, base), state = core->busRead16(core, base + 8);
			if (track == last[ch][0] && state == last[ch][1]) {
				continue;
			}
			unsigned pos = core->busRead16(core, base + 0xC) | core->busRead16(core, base + 0xE) << 16;
			if (!check) {
				printf("f %d ch %d track %u state %u pos %u\n", f, ch, track, state, pos);
			} else if (ch == 0 && track == 1) {
				played = played || (state & GXA_PLAYING);
				ended = ended || (played && (state & GXA_ENDED));
			}
			last[ch][0] = track;
			last[ch][1] = state;
		}
		unsigned music = core->busRead16(core, GXA + 0x60);
		if (music != lastMusic) {
			if (!check) {
				printf("f %d music %u\n", f, music);
			}
			lastMusic = music;
		}
	}
	retro_unload_game();
	retro_deinit();
	if (!check) {
		return 0;
	}
	printf("gxa-probe: %s (track 1 on channel 0: played %d, ended %d)\n", played && ended ? "ok" : "FAILED", played,
	    ended);
	return played && ended ? 0 : 1;
}
