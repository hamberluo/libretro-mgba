/* Copyright (c) 2013-2015 Jeffrey Pfau
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#include "libretro.h"
#include "cheat-split.h"

#include <mgba-util/common.h>

#include <mgba/core/cheats.h>
#include <mgba/core/core.h>
#include <mgba/core/log.h>
#include <mgba/core/serialize.h>
#include <mgba/core/version.h>
#include <mgba-util/audio-buffer.h>
#include <mgba-util/audio-resampler.h>
#ifdef M_CORE_GB
#include <mgba/gb/core.h>
#include <mgba/internal/gb/gb.h>
#include <mgba/internal/gb/mbc.h>
#include <mgba/internal/gb/overrides.h>
#endif
#ifdef M_CORE_GBA
#include <mgba/gba/core.h>
#include <mgba/gba/interface.h>
#include <mgba/internal/gba/gba.h>
#include <mgba/internal/gba/gxa.h>
#endif
#include <mgba-util/memory.h>
#include <mgba-util/vfs.h>

#include <dirent.h>

#include <stdatomic.h>

#ifndef __LIBRETRO__
#error "Can't compile the libretro core as anything other than libretro."
#endif

#ifdef _3DS
#include <3ds.h>
FS_Archive sdmcArchive;
#endif

#ifdef HAVE_LIBNX
#include <switch.h>
#endif

#include "libretro_core_options.h"
#include "libretro_bgm.h"
#include "libretro_gxa.h"
#include "libretro_link.h"
#include "libretro_rewind.h"
#include "realtime-bgm.h"
#include "realtime-bgm-engine.h"
#include "realtime-bgm-gb.h"
#include "realtime-bgm-gba.h"
#include "rewind.h"
#include "link.h"

#ifdef HAVE_LINK_CORE_ID_H
#include "link_core_id.h"
#else
#define RETRO_LINK_CORE_ID 0
#endif

#define GBA_RESAMPLED_RATE 65536
static unsigned targetSampleRate = GBA_RESAMPLED_RATE;
#define GB_SAMPLES 512
/* An alpha factor of 1/180 is *somewhat* equivalent
 * to calculating the average for the last 180
 * frames, or 3 seconds of runtime... */
#define SAMPLES_PER_FRAME_MOVING_AVG_ALPHA (1.0f / 180.0f)
#define EVENT_RATE 60

#define VIDEO_WIDTH_MAX  256
#define VIDEO_HEIGHT_MAX 224
#define VIDEO_BUFF_SIZE  (VIDEO_WIDTH_MAX * VIDEO_HEIGHT_MAX * sizeof(mColor))

static retro_environment_t environCallback;
static retro_video_refresh_t videoCallback;
static retro_audio_sample_batch_t audioCallback;
static retro_input_poll_t inputPollCallback;
static retro_input_state_t inputCallback;
static retro_log_printf_t logCallback;
static retro_set_rumble_state_t rumbleCallback;
static retro_sensor_get_input_t sensorGetCallback;
static retro_set_sensor_state_t sensorStateCallback;

static bool libretro_supports_bitmasks = false;

static void GBARetroLog(struct mLogger* logger, int category, enum mLogLevel level, const char* format, va_list args);

static void _postAudioBuffer(struct mAVStream*, struct mAudioBuffer*);
static void _linkEnd(void);
static void _audioRateChanged(struct mAVStream*, unsigned rate);
static struct mCore* _outputCore(void);
static void _setRumble(struct mRumbleIntegrator*, float level);
static uint8_t _readLux(struct GBALuminanceSource* lux);
static void _updateLux(struct GBALuminanceSource* lux);
static void _updateCamera(const uint32_t* buffer, unsigned width, unsigned height, size_t pitch);
static void _startImage(struct mImageSource*, unsigned w, unsigned h, int colorFormats);
static void _stopImage(struct mImageSource*);
static void _requestImage(struct mImageSource*, const void** buffer, size_t* stride, enum mColorFormat* colorFormat);
static void _updateRotation(struct mRotationSource* source);
static int32_t _readTiltX(struct mRotationSource* source);
static int32_t _readTiltY(struct mRotationSource* source);
static int32_t _readGyroZ(struct mRotationSource* source);
static void _setupMaps(struct mCore* core);
static size_t _GBSaveRTCSuffixSize(struct mCore* core);

static struct mCore* core;
// Music at 1x during fast-forward (realtime-bgm.h): GBA games with a driver we know, Pokémon GB.
static struct RealtimeBgm* realtimeBgm;
// GB main audio for one frame, which the realtime BGM may replace at its end.
static struct mAudioBuffer gbFrameAudio;
static bool gbFrameAudioInit;
static _Atomic int bgmStatus = RETRO_BGM_NO_GAME;
static mColor* outputBuffer = NULL;
struct mAudioBuffer audioResampleBuffer;
struct mAudioResampler audioResampler;
static int16_t *audioSampleBuffer = NULL;
static size_t audioSampleBufferSize;
static void* data;
static size_t dataSize;
static void* savedata;
static size_t savedataSize;

// GXA (libretro_gxa.h): attached to every main core, a pack or not.
static struct GXA* gxa;
static int gxaStatus;
static struct GXA* gxaBeforeLink;   // a linked machine has none: kept here, packs and all, until the link ends
static int gxaStatusBeforeLink;
static float gxaVolume = 1.f;
static bool gxaAudible = true;
static struct mAudioBuffer gxaMix;
static bool gxaMixReady;
// The game gain glides to GXAGameGain per sample (~8 ms at 65 kHz): stepped at a chunk, a voice's start or end
// clicked whenever the music was loud there
struct GainGlide { int32_t now; bool set; };
static struct GainGlide gxaGameGlide, gxaBgmGlide;
static double gxaLaneDue;   // output frames the lane owes (retro_bgm_run's frames at the output rate)
static bool gxaLane;        // fast-forward with the realtime lane on: kept across game loads
static inline int32_t _glide(struct GainGlide* g, int32_t target) {
	if (!g->set) {
		g->now = target << 16;
		g->set = true;
	}
	int32_t step = ((target << 16) - g->now) >> 9;
	g->now = step ? g->now + step : target << 16;   // the last steps round to nothing: arrive
	return g->now >> 8;   // 65536 = unity
}
static void _gxaDetach(void);
static struct mAudioBuffer* _gxaMixInto(struct mAudioBuffer* game);
static struct RetroLink* activeLink; // not `link`: that would clash with POSIX link() from <unistd.h>
static struct RetroRewind rewindRing;
static void* linkSaves[RETRO_LINK_MAX_PLAYERS]; // remote players' save buffers
static void* linkRoms[RETRO_LINK_MAX_PLAYERS];  // remote players' ROMs when they differ from the loaded game
static size_t linkRomSizes[RETRO_LINK_MAX_PLAYERS];
static struct mAVStream stream;
static bool sensorsInitDone;
static bool rumbleInitDone;
static struct mRumbleIntegrator rumble;
static struct GBALuminanceSource lux;
static struct mRotationSource rotation;
static bool tiltEnabled;
static bool gyroEnabled;
static int luxLevelIndex;
static uint8_t luxLevel;
static bool luxSensorEnabled;
static bool luxSensorUsed;
static struct mLogger logger;
static struct retro_camera_callback cam;
static struct mImageSource imageSource;
static uint32_t* camData = NULL;
static unsigned camWidth;
static unsigned camHeight;
static unsigned imcapWidth;
static unsigned imcapHeight;
static size_t camStride;
static bool envVarsUpdated;
static unsigned frameskipType;
static unsigned frameskipThreshold;
static uint16_t frameskipCounter;
static bool retroAudioBuffActive;
static unsigned retroAudioBuffOccupancy;
static bool retroAudioBuffUnderrun;
static unsigned retroAudioLatency;
static bool updateAudioLatency;
static bool updateAudioRate;
static bool deferredSetup = false;
static bool useBitmasks = true;
static int32_t tiltX = 0;
static int32_t tiltY = 0;
static int32_t gyroZ = 0;
static bool audioLowPassEnabled = false;
static int32_t audioLowPassRange = 0;
static int32_t audioLowPassLeftPrev = 0;
static int32_t audioLowPassRightPrev = 0;

static const int keymap[] = {
	RETRO_DEVICE_ID_JOYPAD_A,
	RETRO_DEVICE_ID_JOYPAD_B,
	RETRO_DEVICE_ID_JOYPAD_SELECT,
	RETRO_DEVICE_ID_JOYPAD_START,
	RETRO_DEVICE_ID_JOYPAD_RIGHT,
	RETRO_DEVICE_ID_JOYPAD_LEFT,
	RETRO_DEVICE_ID_JOYPAD_UP,
	RETRO_DEVICE_ID_JOYPAD_DOWN,
	RETRO_DEVICE_ID_JOYPAD_R,
	RETRO_DEVICE_ID_JOYPAD_L,
};

#ifndef GIT_VERSION
#define GIT_VERSION ""
#endif
const char* const projectVersion = "0.11-dev" GIT_VERSION;
const char* const projectName = "mGBA";

/* Maximum number of consecutive frames that
 * can be skipped */
#define RETRO_FRAMESKIP_MAX 30

/* Frame skipping functions */

static void _retroAudioBuffStatusCallback(bool active, unsigned occupancy, bool underrunLikely) {
	retroAudioBuffActive    = active;
	retroAudioBuffOccupancy = occupancy;
	retroAudioBuffUnderrun  = underrunLikely;
}

// The renderer sits out the next frame; emulation state is untouched.
static void _skipRender(struct mCore* shown) {
	switch (shown->platform(shown)) {
#ifdef M_CORE_GBA
	case mPLATFORM_GBA:
		((struct GBA*) shown->board)->video.frameskipCounter = 1;
		break;
#endif
#ifdef M_CORE_GB
	case mPLATFORM_GB: {
		struct GB* gb = shown->board;
		// SGB VRAM transfers (PAL_TRN...) are read back from the drawn frame.
		if (!(gb->model & GB_MODEL_SGB)) {
			gb->video.frameskipCounter = 1;
		}
		break;
	}
#endif
	default:
		break;
	}
}

static void _initFrameskip(void) {

	if (frameskipType > 0) {

		bool calculateAudioLatency = true;

		if (frameskipType == 3) { /* Fixed Interval */
			environCallback(RETRO_ENVIRONMENT_SET_AUDIO_BUFFER_STATUS_CALLBACK, NULL);
		} else {

			struct retro_audio_buffer_status_callback BuffStatusCb;
			BuffStatusCb.callback = _retroAudioBuffStatusCallback;

			if (!environCallback(RETRO_ENVIRONMENT_SET_AUDIO_BUFFER_STATUS_CALLBACK, &BuffStatusCb)) {

				if (logCallback)
					logCallback(RETRO_LOG_WARN, "Frameskip disabled - frontend does not support audio buffer status monitoring.\n");

				retroAudioBuffActive    = false;
				retroAudioBuffOccupancy = 0;
				retroAudioBuffUnderrun  = false;
				retroAudioLatency       = 0;
				calculateAudioLatency   = false;
			}
		}

		if (calculateAudioLatency) {

			/* Frameskip is enabled - increase frontend
			 * audio latency to minimise potential
			 * buffer underruns */
			float frameTimeMsec = 1000.0f * (float)core->frameCycles(core) /
					(float)core->frequency(core);

			/* Set latency to 6x current frame time... */
			retroAudioLatency = (unsigned)((6.0f * frameTimeMsec) + 0.5f);

			/* ...then round up to nearest multiple of 32 */
			retroAudioLatency = (retroAudioLatency + 0x1F) & ~0x1F;
		}

	} else {
		environCallback(RETRO_ENVIRONMENT_SET_AUDIO_BUFFER_STATUS_CALLBACK, NULL);
		retroAudioLatency = 0;
	}

	updateAudioLatency = true;
}

static void _loadFrameskipSettings(struct mCoreOptions *opts) {

	struct retro_variable var;
	unsigned oldFrameskipType;
	unsigned frameskipInterval;

	var.key   = "mgba_frameskip";
	var.value = 0;

	oldFrameskipType = frameskipType;
	frameskipType    = 0;

	if (environCallback(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value) {
		if (strcmp(var.value, "auto") == 0) {
			frameskipType = 1;
		} else if (strcmp(var.value, "auto_threshold") == 0) {
			frameskipType = 2;
		} else if (strcmp(var.value, "fixed_interval") == 0) {
			frameskipType = 3;
		}
	}

	var.key   = "mgba_frameskip_threshold";
	var.value = 0;

	frameskipThreshold = 33;

	if (environCallback(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
		frameskipThreshold = strtol(var.value, NULL, 10);

	var.key   = "mgba_frameskip_interval";
	var.value = 0;

	frameskipInterval = 0;

	if (environCallback(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
		frameskipInterval = strtol(var.value, NULL, 10);

	/* Update internal (mGBA config) frameskip value */
	if (opts) {
		opts->frameskip = (frameskipType == 3) ?
				frameskipInterval : 0;
	} else {
		mCoreConfigSetUIntValue(&core->config, "frameskip",
				(frameskipType == 3) ? frameskipInterval : 0);
		mCoreLoadConfig(core);
	}

	/* (Re)initialise frameskipping, if required */
	if (opts || (frameskipType != oldFrameskipType)) {
		_initFrameskip();
	}
}

/* Audio post processing */
static void _audioLowPassFilter(int16_t *buffer, int count) {

	int samples  = count;
	int16_t *out = buffer;

	/* Restore previous samples */
	int32_t audioLowPassLeft  = audioLowPassLeftPrev;
	int32_t audioLowPassRight = audioLowPassRightPrev;

	/* Single-pole low-pass filter (6 dB/octave) */
	int32_t factorA = audioLowPassRange;
	int32_t factorB = 0x10000 - factorA;

	do {
		/* Apply low-pass filter */
		audioLowPassLeft  = (audioLowPassLeft  * factorA) + (*out       * factorB);
		audioLowPassRight = (audioLowPassRight * factorA) + (*(out + 1) * factorB);

		/* 16.16 fixed point */
		audioLowPassLeft  >>= 16;
		audioLowPassRight >>= 16;

		/* Update sound buffer */
		*out++ = (int16_t) audioLowPassLeft;
		*out++ = (int16_t) audioLowPassRight;
	} while (--samples);

	/* Save last samples for next frame */
	audioLowPassLeftPrev  = audioLowPassLeft;
	audioLowPassRightPrev = audioLowPassRight;
}

static void _loadAudioLowPassFilterSettings(void) {

	struct retro_variable var;
	audioLowPassEnabled = false;
	audioLowPassRange = (60 * 0x10000) / 100;

	var.key = "mgba_audio_low_pass_filter";
	var.value = 0;

	if (environCallback(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value) {
		if (strcmp(var.value, "enabled") == 0) {
			audioLowPassEnabled = true;
		}
	}

	var.key = "mgba_audio_low_pass_range";
	var.value = 0;

	if (environCallback(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value) {
		audioLowPassRange = (strtol(var.value, NULL, 10) * 0x10000) / 100;
	}
}

/* Video post processing */
#if defined(COLOR_16_BIT) && defined(COLOR_5_6_5)

/* Colour correction */
#define CC_TARGET_GAMMA   2.2f
#define CC_RGB_MAX        31.0f

/* > Note: GBC and GBA share almost identical
 *   colour space, but we maintain independent
 *   values in case of future adjustments */
#define GBC_CC_LUM        0.94f
#define GBC_CC_R          0.82f
#define GBC_CC_G          0.665f
#define GBC_CC_B          0.73f
#define GBC_CC_RG         0.125f
#define GBC_CC_RB         0.195f
#define GBC_CC_GR         0.24f
#define GBC_CC_GB         0.075f
#define GBC_CC_BR        -0.06f
#define GBC_CC_BG         0.21f
#define GBC_CC_GAMMA_ADJ -0.5f

#define GBA_CC_LUM        0.94f
#define GBA_CC_R          0.82f
#define GBA_CC_G          0.665f
#define GBA_CC_B          0.73f
#define GBA_CC_RG         0.125f
#define GBA_CC_RB         0.195f
#define GBA_CC_GR         0.24f
#define GBA_CC_GB         0.075f
#define GBA_CC_BR        -0.06f
#define GBA_CC_BG         0.21f
#define GBA_CC_GAMMA_ADJ  1.0f

static mColor* ccLUT               = NULL;
static unsigned ccType             = 0;
static bool colorCorrectionEnabled = false;

static void _initColorCorrection(void) {

	/* Constants */
	static const float displayGammaInv = 1.0f / CC_TARGET_GAMMA;
	static const float rgbMaxInv = 1.0f / CC_RGB_MAX;

	/* Variables */
	enum GBModel model = GB_MODEL_AUTODETECT;
	float ccLum;
	float ccR;
	float ccG;
	float ccB;
	float ccRG;
	float ccRB;
	float ccGR;
	float ccGB;
	float ccBR;
	float ccBG;
	float adjustedGamma;
	size_t color;

	/* Set colour correction parameters */
	colorCorrectionEnabled = false;
	switch (ccType) {
		case 1:
			model = GB_MODEL_AGB;
			break;
		case 2:
			model = GB_MODEL_CGB;
			break;
		case 3:
			{
				/* Autodetect
				 * (Note: This is somewhat clumsy due to the
				 *  M_CORE_GBA & M_CORE_GB defines... */
#ifdef M_CORE_GBA
				if (core->platform(core) == mPLATFORM_GBA) {
					model = GB_MODEL_AGB;
				}
#endif

#ifdef M_CORE_GB
				if (model != GB_MODEL_AGB) {
					if (core->platform(core) == mPLATFORM_GB) {

						const char* modelName = mCoreConfigGetValue(&core->config, "gb.model");
						struct GB* gb = core->board;

						if (modelName) {
							gb->model = GBNameToModel(modelName);
						} else {
							GBDetectModel(gb);
						}

						if (gb->model == GB_MODEL_CGB) {
							model = GB_MODEL_CGB;
						}
					}
				}
#endif
			}
			break;
		default:
			return;
	}

	switch (model) {
		case GB_MODEL_AGB:
			ccLum = GBA_CC_LUM;
			ccR   = GBA_CC_R;
			ccG   = GBA_CC_G;
			ccB   = GBA_CC_B;
			ccRG  = GBA_CC_RG;
			ccRB  = GBA_CC_RB;
			ccGR  = GBA_CC_GR;
			ccGB  = GBA_CC_GB;
			ccBR  = GBA_CC_BR;
			ccBG  = GBA_CC_BG;
			adjustedGamma = CC_TARGET_GAMMA + GBA_CC_GAMMA_ADJ;
			break;
		case GB_MODEL_CGB:
			ccLum = GBC_CC_LUM;
			ccR   = GBC_CC_R;
			ccG   = GBC_CC_G;
			ccB   = GBC_CC_B;
			ccRG  = GBC_CC_RG;
			ccRB  = GBC_CC_RB;
			ccGR  = GBC_CC_GR;
			ccGB  = GBC_CC_GB;
			ccBR  = GBC_CC_BR;
			ccBG  = GBC_CC_BG;
			adjustedGamma = CC_TARGET_GAMMA + GBC_CC_GAMMA_ADJ;
			break;
		default:
			return;
	}

	/* Allocate look-up table buffer, if required */
	if (!ccLUT) {
		size_t lutSize = 65536 * sizeof(mColor);
		ccLUT = malloc(lutSize);
		if (!ccLUT) {
			return;
		}
		memset(ccLUT, 0xFF, lutSize);
	}

	/* If we get this far, then colour correction is enabled... */
	colorCorrectionEnabled = true;

	/* Populate colour correction look-up table
	 * Note: This is somewhat slow (~100 ms on desktop),
	 * but using precompiled look-up tables would double
	 * the memory requirements, and make updating colour
	 * correction parameters an absolute nightmare...) */
	for (color = 0; color < 65536; color++) {
		unsigned rFinal = 0;
		unsigned gFinal = 0;
		unsigned bFinal = 0;
		/* Extract values from RGB565 input */
		const unsigned r = color >> 11 & 0x1F;
		const unsigned g = color >>  6 & 0x1F;
		const unsigned b = color       & 0x1F;
		/* Perform gamma expansion */
		float rFloat = pow((float)r * rgbMaxInv, adjustedGamma);
		float gFloat = pow((float)g * rgbMaxInv, adjustedGamma);
		float bFloat = pow((float)b * rgbMaxInv, adjustedGamma);
		/* Perform colour mangling */
		float rCorrect = ccLum * ((ccR  * rFloat) + (ccGR * gFloat) + (ccBR * bFloat));
		float gCorrect = ccLum * ((ccRG * rFloat) + (ccG  * gFloat) + (ccBG * bFloat));
		float bCorrect = ccLum * ((ccRB * rFloat) + (ccGB * gFloat) + (ccB  * bFloat));
		/* Range check... */
		rCorrect = rCorrect > 0.0f ? rCorrect : 0.0f;
		gCorrect = gCorrect > 0.0f ? gCorrect : 0.0f;
		bCorrect = bCorrect > 0.0f ? bCorrect : 0.0f;
		/* Perform gamma compression */
		rCorrect = pow(rCorrect, displayGammaInv);
		gCorrect = pow(gCorrect, displayGammaInv);
		bCorrect = pow(bCorrect, displayGammaInv);
		/* Range check... */
		rCorrect = rCorrect > 1.0f ? 1.0f : rCorrect;
		gCorrect = gCorrect > 1.0f ? 1.0f : gCorrect;
		bCorrect = bCorrect > 1.0f ? 1.0f : bCorrect;
		/* Convert back to RGB565 */
		rFinal = (unsigned)((rCorrect * CC_RGB_MAX) + 0.5f) & 0x1F;
		gFinal = (unsigned)((gCorrect * CC_RGB_MAX) + 0.5f) & 0x1F;
		bFinal = (unsigned)((bCorrect * CC_RGB_MAX) + 0.5f) & 0x1F;
		ccLUT[color] = rFinal << 11 | gFinal << 6 | bFinal;
	}
}

static void _loadColorCorrectionSettings(void) {
	struct retro_variable var;
	unsigned oldCcType = ccType;
	ccType = 0;

	var.key = "mgba_color_correction";
	var.value = 0;

	if (environCallback(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value) {
		if (strcmp(var.value, "GBA") == 0) {
			ccType = 1;
		} else if (strcmp(var.value, "GBC") == 0) {
			ccType = 2;
		} else if (strcmp(var.value, "Auto") == 0) {
			ccType = 3;
		}
	}

	if (ccType == 0) {
		colorCorrectionEnabled = false;
	} else if (ccType != oldCcType) {
		_initColorCorrection();
	}
}

/* Interframe blending */
#define LCD_RESPONSE_TIME 0.333f
/* > 'LCD Ghosting (Fast)' method does not
 *   correctly interpret the set response time,
 *   leading to an artificially subdued blur effect.
 *   We have to compensate for this by increasing
 *   the response time, hence this 'fake' value */
#define LCD_RESPONSE_TIME_FAKE 0.5f

enum frame_blend_method
{
   FRAME_BLEND_NONE = 0,
   FRAME_BLEND_MIX,
   FRAME_BLEND_MIX_SMART,
   FRAME_BLEND_LCD_GHOSTING,
   FRAME_BLEND_LCD_GHOSTING_FAST
};

static enum frame_blend_method frameBlendType = FRAME_BLEND_NONE;
static bool frameBlendEnabled                 = false;
static mColor* outputBufferPrev1              = NULL;
static mColor* outputBufferPrev2              = NULL;
static mColor* outputBufferPrev3              = NULL;
static mColor* outputBufferPrev4              = NULL;
static float* outputBufferAccR                = NULL;
static float* outputBufferAccG                = NULL;
static float* outputBufferAccB                = NULL;
static float frameBlendResponse[4]            = {0.0f};
static bool frameBlendResponseSet             = false;

static bool _allocateOutputBufferPrev(mColor** buf) {
	if (!*buf) {
		*buf = malloc(VIDEO_BUFF_SIZE);
		if (!*buf) {
			return false;
		}
	}
	memset(*buf, 0xFFFF, VIDEO_BUFF_SIZE);
	return true;
}

static bool _allocateOutputBufferAcc(void) {
	size_t i;
	size_t buf_size = VIDEO_WIDTH_MAX * VIDEO_HEIGHT_MAX * sizeof(float);

	if (!outputBufferAccR) {
		outputBufferAccR = malloc(buf_size);
		if (!outputBufferAccR) {
			return false;
		}
	}

	if (!outputBufferAccG) {
		outputBufferAccG = malloc(buf_size);
		if (!outputBufferAccG) {
			return false;
		}
	}

	if (!outputBufferAccB) {
		outputBufferAccB = malloc(buf_size);
		if (!outputBufferAccB) {
			return false;
		}
	}

	/* Cannot use memset() on arrays of floats... */
	for (i = 0; i < (VIDEO_WIDTH_MAX * VIDEO_HEIGHT_MAX); i++) {
		outputBufferAccR[i] = 1.0f;
		outputBufferAccG[i] = 1.0f;
		outputBufferAccB[i] = 1.0f;
	}
	return true;
}

static void _initFrameBlend(void) {

	frameBlendEnabled = false;

	/* Allocate interframe blending buffers, as required
	 * NOTE: In all cases, any used buffers are 'reset'
	 * (filled with 0xFF) to avoid drawing garbage on
	 * the next frame */
	switch (frameBlendType) {
		case FRAME_BLEND_MIX:
			/* Simple 50:50 blending requires a single buffer */
			if (!_allocateOutputBufferPrev(&outputBufferPrev1)) {
				return;
			}
			break;
		case FRAME_BLEND_MIX_SMART:
			/* Smart 50:50 blending requires three buffers */
			if (!_allocateOutputBufferPrev(&outputBufferPrev1)) {
				return;
			}
			if (!_allocateOutputBufferPrev(&outputBufferPrev2)) {
				return;
			}
			if (!_allocateOutputBufferPrev(&outputBufferPrev3)) {
				return;
			}
			break;
		case FRAME_BLEND_LCD_GHOSTING:
			/* 'Accurate' LCD ghosting requires four buffers */
			if (!_allocateOutputBufferPrev(&outputBufferPrev1)) {
				return;
			}
			if (!_allocateOutputBufferPrev(&outputBufferPrev2)) {
				return;
			}
			if (!_allocateOutputBufferPrev(&outputBufferPrev3)) {
				return;
			}
			if (!_allocateOutputBufferPrev(&outputBufferPrev4)) {
				return;
			}
			break;
		case FRAME_BLEND_LCD_GHOSTING_FAST:
			/* 'Fast' LCD ghosting requires three (RGB)
			 * 'accumulator' buffers */
			if (!_allocateOutputBufferAcc()) {
				return;
			}
			break;
		case FRAME_BLEND_NONE:
		default:
			/* Error condition - cannot happen
			 * > Just leave frameBlendEnabled set to false */
			return;
	}

	/* Set LCD ghosting response time factors,
	 * if required */
	if ((frameBlendType == FRAME_BLEND_LCD_GHOSTING) &&
	    !frameBlendResponseSet) {

		/* For the default response time of 0.333,
		 * only four previous samples are required
		 * since the response factor for the fifth
		 * is:
		 *    pow(LCD_RESPONSE_TIME, 5.0f) -> 0.00409
		 * ...which is less than half a percent, and
		 * therefore irrelevant.
		 * If the response time were significantly
		 * increased, we may need to rethink this
		 * (but more samples == greater performance
		 * overheads) */
		frameBlendResponse[0] = LCD_RESPONSE_TIME;
		frameBlendResponse[1] = pow(LCD_RESPONSE_TIME, 2.0f);
		frameBlendResponse[2] = pow(LCD_RESPONSE_TIME, 3.0f);
		frameBlendResponse[3] = pow(LCD_RESPONSE_TIME, 4.0f);

		frameBlendResponseSet = true;
	}

	/* If we get this far, then interframe blending is enabled... */
	frameBlendEnabled = true;
}

static void _loadFrameBlendSettings(void) {

	struct retro_variable var;
	enum frame_blend_method oldFrameBlendType = frameBlendType;
	frameBlendType = FRAME_BLEND_NONE;

	var.key = "mgba_interframe_blending";
	var.value = 0;

	if (environCallback(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value) {
		if (strcmp(var.value, "mix") == 0) {
			frameBlendType = FRAME_BLEND_MIX;
		} else if (strcmp(var.value, "mix_smart") == 0) {
			frameBlendType = FRAME_BLEND_MIX_SMART;
		} else if (strcmp(var.value, "lcd_ghosting") == 0) {
			frameBlendType = FRAME_BLEND_LCD_GHOSTING;
		} else if (strcmp(var.value, "lcd_ghosting_fast") == 0) {
			frameBlendType = FRAME_BLEND_LCD_GHOSTING_FAST;
		}
	}

	if (frameBlendType == FRAME_BLEND_NONE) {
		frameBlendEnabled = false;
	} else if (frameBlendType != oldFrameBlendType) {
		_initFrameBlend();
	}
}

/* General post processing buffers/functions */
static mColor* ppOutputBuffer = NULL;

static void (*videoPostProcess)(unsigned width, unsigned height) = NULL;

/* > Note: The individual post processing functions
 *   are somewhat WET (Write Everything Twice), in that
 *   we duplicate the entire nested for loop.
 *   This code is performance-critical, so we want to
 *   minimise logic in the inner loops where possible  */
static void videoPostProcessCc(unsigned width, unsigned height) {

	mColor *src = outputBuffer;
	mColor *dst = ppOutputBuffer;
	size_t x, y;

	for (y = 0; y < height; y++) {
		for (x = 0; x < width; x++) {
			*(dst + x) = *(ccLUT + *(src + x));
		}
		src += VIDEO_WIDTH_MAX;
		dst += VIDEO_WIDTH_MAX;
	}
}

static void videoPostProcessMix(unsigned width, unsigned height) {

	mColor *srcCurr = outputBuffer;
	mColor *srcPrev = outputBufferPrev1;
	mColor *dst     = ppOutputBuffer;
	size_t x, y;

	for (y = 0; y < height; y++) {
		for (x = 0; x < width; x++) {

			/* Get colours from current + previous frames */
			mColor rgbCurr = *(srcCurr + x);
			mColor rgbPrev = *(srcPrev + x);

			/* Store colours for next frame */
			*(srcPrev + x) = rgbCurr;

			/* Mix colours
			 * > "Mixing Packed RGB Pixels Efficiently"
			 *   http://blargg.8bitalley.com/info/rgb_mixing.html */
			mColor rgbMix  = (rgbCurr + rgbPrev + ((rgbCurr ^ rgbPrev) & 0x821)) >> 1;

			/* Assign colours for current frame */
			*(dst + x)      = colorCorrectionEnabled ?
					*(ccLUT + rgbMix) : rgbMix;
		}
		srcCurr += VIDEO_WIDTH_MAX;
		srcPrev += VIDEO_WIDTH_MAX;
		dst     += VIDEO_WIDTH_MAX;
	}
}

static void videoPostProcessMixSmart(unsigned width, unsigned height) {

	mColor *srcCurr  = outputBuffer;
	mColor *srcPrev1 = outputBufferPrev1;
	mColor *srcPrev2 = outputBufferPrev2;
	mColor *srcPrev3 = outputBufferPrev3;
	mColor *dst      = ppOutputBuffer;
	size_t x, y;

	for (y = 0; y < height; y++) {
		for (x = 0; x < width; x++) {

			/* Get colours from current + previous frames */
			mColor rgbCurr  = *(srcCurr + x);
			mColor rgbPrev1 = *(srcPrev1 + x);
			mColor rgbPrev2 = *(srcPrev2 + x);
			mColor rgbPrev3 = *(srcPrev3 + x);

			/* Store colours for next frame */
			*(srcPrev1 + x) = rgbCurr;
			*(srcPrev2 + x) = rgbPrev1;
			*(srcPrev3 + x) = rgbPrev2;

			/* Determine whether mixing is required
			 * i.e. whether alternate frames have the same pixel colour,
			 * but adjacent frames do not */
			if (((rgbCurr == rgbPrev2) || (rgbPrev1 == rgbPrev3)) &&
				 (rgbCurr != rgbPrev1) &&
				 (rgbCurr != rgbPrev3) &&
				 (rgbPrev1 != rgbPrev2)) {

				/* Mix colours
				 * > "Mixing Packed RGB Pixels Efficiently"
				 *   http://blargg.8bitalley.com/info/rgb_mixing.html */
				mColor rgbMix = (rgbCurr + rgbPrev1 + ((rgbCurr ^ rgbPrev1) & 0x821)) >> 1;

				/* Assign colours for current frame */
				*(dst + x) = colorCorrectionEnabled ?
						*(ccLUT + rgbMix) : rgbMix;

			} else {
				/* Just use colours for current frame */
				*(dst + x) = colorCorrectionEnabled ?
						*(ccLUT + rgbCurr) :	rgbCurr;
			}
		}
		srcCurr  += VIDEO_WIDTH_MAX;
		srcPrev1 += VIDEO_WIDTH_MAX;
		srcPrev2 += VIDEO_WIDTH_MAX;
		srcPrev3 += VIDEO_WIDTH_MAX;
		dst      += VIDEO_WIDTH_MAX;
	}
}

static void videoPostProcessLcdGhost(unsigned width, unsigned height) {

	mColor *srcCurr  = outputBuffer;
	mColor *srcPrev1 = outputBufferPrev1;
	mColor *srcPrev2 = outputBufferPrev2;
	mColor *srcPrev3 = outputBufferPrev3;
	mColor *srcPrev4 = outputBufferPrev4;
	mColor *dst      = ppOutputBuffer;
	float *response  = frameBlendResponse;
	size_t x, y;

	for (y = 0; y < height; y++) {
		for (x = 0; x < width; x++) {

			/* Get colours from current + previous frames */
			mColor rgbCurr  = *(srcCurr + x);
			mColor rgbPrev1 = *(srcPrev1 + x);
			mColor rgbPrev2 = *(srcPrev2 + x);
			mColor rgbPrev3 = *(srcPrev3 + x);
			mColor rgbPrev4 = *(srcPrev4 + x);

			/* Store colours for next frame */
			*(srcPrev1 + x) = rgbCurr;
			*(srcPrev2 + x) = rgbPrev1;
			*(srcPrev3 + x) = rgbPrev2;
			*(srcPrev4 + x) = rgbPrev3;

			/* Unpack colours and convert to float */
			float rCurr = (float)(rgbCurr >> 11 & 0x1F);
			float gCurr = (float)(rgbCurr >>  6 & 0x1F);
			float bCurr = (float)(rgbCurr       & 0x1F);

			float rPrev1 = (float)(rgbPrev1 >> 11 & 0x1F);
			float gPrev1 = (float)(rgbPrev1 >>  6 & 0x1F);
			float bPrev1 = (float)(rgbPrev1       & 0x1F);

			float rPrev2 = (float)(rgbPrev2 >> 11 & 0x1F);
			float gPrev2 = (float)(rgbPrev2 >>  6 & 0x1F);
			float bPrev2 = (float)(rgbPrev2       & 0x1F);

			float rPrev3 = (float)(rgbPrev3 >> 11 & 0x1F);
			float gPrev3 = (float)(rgbPrev3 >>  6 & 0x1F);
			float bPrev3 = (float)(rgbPrev3       & 0x1F);

			float rPrev4 = (float)(rgbPrev4 >> 11 & 0x1F);
			float gPrev4 = (float)(rgbPrev4 >>  6 & 0x1F);
			float bPrev4 = (float)(rgbPrev4       & 0x1F);

			/* Mix colours for current frame and convert back to mColor
			 * > Response time effect implemented via an exponential
			 *   drop-off algorithm, taken from the 'Gameboy Classic Shader'
			 *   by Harlequin:
			 *      https://github.com/libretro/glsl-shaders/blob/master/handheld/shaders/gameboy/shader-files/gb-pass0.glsl */
			rCurr += (rPrev1 - rCurr) * *response;
			rCurr += (rPrev2 - rCurr) * *(response + 1);
			rCurr += (rPrev3 - rCurr) * *(response + 2);
			rCurr += (rPrev4 - rCurr) * *(response + 3);
			mColor rMix = (mColor)(rCurr + 0.5f) & 0x1F;

			gCurr += (gPrev1 - gCurr) * *response;
			gCurr += (gPrev2 - gCurr) * *(response + 1);
			gCurr += (gPrev3 - gCurr) * *(response + 2);
			gCurr += (gPrev4 - gCurr) * *(response + 3);
			mColor gMix = (mColor)(gCurr + 0.5f) & 0x1F;

			bCurr += (bPrev1 - bCurr) * *response;
			bCurr += (bPrev2 - bCurr) * *(response + 1);
			bCurr += (bPrev3 - bCurr) * *(response + 2);
			bCurr += (bPrev4 - bCurr) * *(response + 3);
			mColor bMix = (mColor)(bCurr + 0.5f) & 0x1F;

			/* Repack colours for current frame */
			*(dst + x) = colorCorrectionEnabled ?
					*(ccLUT + (rMix << 11 | gMix << 6 | bMix)) :
							rMix << 11 | gMix << 6 | bMix;
		}
		srcCurr  += VIDEO_WIDTH_MAX;
		srcPrev1 += VIDEO_WIDTH_MAX;
		srcPrev2 += VIDEO_WIDTH_MAX;
		srcPrev3 += VIDEO_WIDTH_MAX;
		srcPrev4 += VIDEO_WIDTH_MAX;
		dst      += VIDEO_WIDTH_MAX;
	}
}

static void videoPostProcessLcdGhostFast(unsigned width, unsigned height) {

	mColor *srcCurr = outputBuffer;
	float *srcPrevR = outputBufferAccR;
	float *srcPrevG = outputBufferAccG;
	float *srcPrevB = outputBufferAccB;
	mColor *dst     = ppOutputBuffer;
	size_t x, y;

	for (y = 0; y < height; y++) {
		for (x = 0; x < width; x++) {

			/* Get colours from current + previous frames */
			mColor rgbCurr = *(srcCurr + x);
			float rPrev    = *(srcPrevR + x);
			float gPrev    = *(srcPrevG + x);
			float bPrev    = *(srcPrevB + x);

			/* Unpack current colours and convert to float */
			float rCurr = (float)(rgbCurr >> 11 & 0x1F);
			float gCurr = (float)(rgbCurr >>  6 & 0x1F);
			float bCurr = (float)(rgbCurr       & 0x1F);

			/* Mix colours for current frame */
			float rMix = (rCurr * (1.0f - LCD_RESPONSE_TIME_FAKE)) + (LCD_RESPONSE_TIME_FAKE * rPrev);
			float gMix = (gCurr * (1.0f - LCD_RESPONSE_TIME_FAKE)) + (LCD_RESPONSE_TIME_FAKE * gPrev);
			float bMix = (bCurr * (1.0f - LCD_RESPONSE_TIME_FAKE)) + (LCD_RESPONSE_TIME_FAKE * bPrev);

			/* Store colours for next frame */
			*(srcPrevR + x) = rMix;
			*(srcPrevG + x) = gMix;
			*(srcPrevB + x) = bMix;

			/* Convert and repack current frame colours */
			mColor rgbMix =   ((mColor)(rMix + 0.5f) & 0x1F) << 11
								  | ((mColor)(gMix + 0.5f) & 0x1F) << 6
								  | ((mColor)(bMix + 0.5f) & 0x1F);

			/* Assign colours for current frame */
			*(dst + x) = colorCorrectionEnabled ?
					*(ccLUT + rgbMix) : rgbMix;
		}
		srcCurr  += VIDEO_WIDTH_MAX;
		srcPrevR += VIDEO_WIDTH_MAX;
		srcPrevG += VIDEO_WIDTH_MAX;
		srcPrevB += VIDEO_WIDTH_MAX;
		dst      += VIDEO_WIDTH_MAX;
	}
}

static void _initPostProcessing(void) {

	/* Early return if all post processing elements
	 * are disabled */
	videoPostProcess = NULL;
	if (!colorCorrectionEnabled && !frameBlendEnabled) {
		return;
	}

	/* Allocate output buffer, if required */
	if (!ppOutputBuffer) {
#ifdef _3DS
		ppOutputBuffer = linearMemAlign(VIDEO_BUFF_SIZE, 0x80);
#else
		ppOutputBuffer = malloc(VIDEO_BUFF_SIZE);
#endif
		if (!ppOutputBuffer) {
			return;
		}
		memset(ppOutputBuffer, 0xFFFF, VIDEO_BUFF_SIZE);
	}

	/* Assign post processing function */
	if (frameBlendEnabled) {
		switch (frameBlendType) {
			case FRAME_BLEND_MIX:
				videoPostProcess = videoPostProcessMix;
				return;
			case FRAME_BLEND_MIX_SMART:
				videoPostProcess = videoPostProcessMixSmart;
				return;
			case FRAME_BLEND_LCD_GHOSTING:
				videoPostProcess = videoPostProcessLcdGhost;
				return;
			case FRAME_BLEND_LCD_GHOSTING_FAST:
				videoPostProcess = videoPostProcessLcdGhostFast;
				return;
			case FRAME_BLEND_NONE:
			default:
				/* Cannot happen */
				videoPostProcess = colorCorrectionEnabled ?
						videoPostProcessCc : NULL;
				return;
		}
	} else if (colorCorrectionEnabled) {
		videoPostProcess = videoPostProcessCc;
	}
}

static void _loadPostProcessingSettings(void) {

	/* Load settings and initialise individual
	 * post processing elements */
	_loadColorCorrectionSettings();
	_loadFrameBlendSettings();

	/* Initialise post processing buffers/functions
	 * based on configured options */
	_initPostProcessing();
}

static void _deinitPostProcessing(void) {

	ccType                 = 0;
	frameBlendType         = FRAME_BLEND_NONE;
	colorCorrectionEnabled = false;
	frameBlendEnabled      = false;
	videoPostProcess       = NULL;

	/* Free all allocated buffers */
	if (ppOutputBuffer) {
#ifdef _3DS
		linearFree(ppOutputBuffer);
#else
		free(ppOutputBuffer);
#endif
		ppOutputBuffer = NULL;
	}

	/* > Colour correction */
	if (ccLUT) {
		free(ccLUT);
		ccLUT = NULL;
	}

	/* > Interframe blending */
	if (outputBufferPrev1) {
		free(outputBufferPrev1);
		outputBufferPrev1 = NULL;
	}

	if (outputBufferPrev2) {
		free(outputBufferPrev2);
		outputBufferPrev2 = NULL;
	}

	if (outputBufferPrev3) {
		free(outputBufferPrev3);
		outputBufferPrev3 = NULL;
	}

	if (outputBufferPrev4) {
		free(outputBufferPrev4);
		outputBufferPrev4 = NULL;
	}

	if (outputBufferAccR) {
		free(outputBufferAccR);
		outputBufferAccR = NULL;
	}

	if (outputBufferAccG) {
		free(outputBufferAccG);
		outputBufferAccG = NULL;
	}

	if (outputBufferAccB) {
		free(outputBufferAccB);
		outputBufferAccB = NULL;
	}
}

#endif

static void _initSensors(void) {
	if (sensorsInitDone) {
		return;
	}

	struct retro_sensor_interface sensorInterface;
	if (environCallback(RETRO_ENVIRONMENT_GET_SENSOR_INTERFACE, &sensorInterface)) {
		sensorGetCallback = sensorInterface.get_sensor_input;
		sensorStateCallback = sensorInterface.set_sensor_state;

		if (sensorStateCallback && sensorGetCallback) {
			if (sensorStateCallback(0, RETRO_SENSOR_ACCELEROMETER_ENABLE, EVENT_RATE)) {
				tiltEnabled = true;
			}

			if (sensorStateCallback(0, RETRO_SENSOR_GYROSCOPE_ENABLE, EVENT_RATE)) {
				gyroEnabled = true;
			}

			if (sensorStateCallback(0, RETRO_SENSOR_ILLUMINANCE_ENABLE, EVENT_RATE)) {
				luxSensorEnabled = true;
			}
		}
	}

	sensorsInitDone = true;
}

static void _initRumble(void) {
	if (rumbleInitDone) {
		return;
	}

	struct retro_rumble_interface rumbleInterface;
	if (environCallback(RETRO_ENVIRONMENT_GET_RUMBLE_INTERFACE, &rumbleInterface)) {
		rumbleCallback = rumbleInterface.set_rumble_state;
	}

	rumbleInitDone = true;
}

#ifdef M_CORE_GB
static void _applyGbPal(struct mCore* target, const struct GBColorPreset* preset) {
	char key[16];
	int i;
	for (i = 0; i < 12; ++i) {
		snprintf(key, sizeof(key), "gb.pal[%d]", i);
		mCoreConfigSetUIntValue(&target->config, key, preset->colors[i] & 0xFFFFFF);
	}
	// Grayscale is the frontend's "Default": SGB carts keep their own colors.
	mCoreConfigSetIntValue(&target->config, "sgb.customPalette", strcmp(preset->name, "Grayscale") != 0);
	target->reloadConfigOption(target, "sgb.customPalette", NULL);
	target->reloadConfigOption(target, "gb.pal", NULL);
}

// Linked cores are built with a fresh config, and any of them can be the view.
static void _updateGbPal(void) {
	struct retro_variable var;
	var.key = "mgba_gb_colors";
	var.value = 0;
	if (!environCallback(RETRO_ENVIRONMENT_GET_VARIABLE, &var) || !var.value) {
		return;
	}
	const struct GBColorPreset* presets;
	size_t listSize = GBColorPresetList(&presets);
	size_t i;
	for (i = 0; i < listSize; ++i) {
		if (strcmp(presets[i].name, var.value) != 0) {
			continue;
		}
		if (!activeLink) {
			_applyGbPal(core, &presets[i]);
			return;
		}
		struct mCore* player;
		unsigned p;
		for (p = 0; (player = RetroLinkCore(activeLink, p)); ++p) {
			_applyGbPal(player, &presets[i]);
		}
		return;
	}
}
#endif

static void _reloadSettings(void) {
	struct mCoreOptions opts = {
		.useBios = true,
		.volume = 0x100,
	};

	struct retro_variable var;
#ifdef M_CORE_GB
	enum GBModel model;
	const char* modelName;

	var.key = "mgba_gb_model";
	var.value = 0;
	if (environCallback(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value) {
		if (strcmp(var.value, "Game Boy") == 0) {
			model = GB_MODEL_DMG;
		} else if (strcmp(var.value, "Super Game Boy") == 0) {
			model = GB_MODEL_SGB;
		} else if (strcmp(var.value, "Game Boy Color") == 0) {
			model = GB_MODEL_CGB;
		} else if (strcmp(var.value, "Super Game Boy Color") == 0) {
			model = GB_MODEL_SCGB;
		} else if (strcmp(var.value, "Game Boy Advance") == 0) {
			model = GB_MODEL_AGB;
		} else {
			model = GB_MODEL_AUTODETECT;
		}

		modelName = GBModelToName(model);
		mCoreConfigSetDefaultValue(&core->config, "gb.model", modelName);
		mCoreConfigSetDefaultValue(&core->config, "sgb.model", modelName);
		mCoreConfigSetDefaultValue(&core->config, "cgb.model", modelName);
		mCoreConfigSetDefaultValue(&core->config, "cgb.hybridModel", modelName);
		mCoreConfigSetDefaultValue(&core->config, "cgb.sgbModel", modelName);
	}

	var.key = "mgba_sgb_borders";
	var.value = 0;
	if (environCallback(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value) {
		mCoreConfigSetDefaultIntValue(&core->config, "sgb.borders", strcmp(var.value, "ON") == 0);
	}

	var.key = "mgba_gb_colors_preset";
	var.value = 0;
	if (environCallback(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value) {
		mCoreConfigSetDefaultIntValue(&core->config, "gb.colors", strtol(var.value, NULL, 10));
	}

	_updateGbPal();
#endif

	var.key = "mgba_use_bios";
	var.value = 0;
	if (environCallback(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value) {
		opts.useBios = strcmp(var.value, "ON") == 0;
	}

	var.key = "mgba_skip_bios";
	var.value = 0;
	if (environCallback(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value) {
		opts.skipBios = strcmp(var.value, "ON") == 0;
	}

#ifdef M_CORE_GB
	var.key = "mgba_sgb_borders";
	var.value = 0;
	if (environCallback(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value) {
		mCoreConfigSetDefaultIntValue(&core->config, "sgb.borders", strcmp(var.value, "ON") == 0);
	}
#endif

	_loadFrameskipSettings(&opts);
	_loadAudioLowPassFilterSettings();

	var.key = "mgba_idle_optimization";
	var.value = 0;
	if (environCallback(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value) {
		if (strcmp(var.value, "Don't Remove") == 0) {
			mCoreConfigSetDefaultValue(&core->config, "idleOptimization", "ignore");
		} else if (strcmp(var.value, "Remove Known") == 0) {
			mCoreConfigSetDefaultValue(&core->config, "idleOptimization", "remove");
		} else if (strcmp(var.value, "Detect and Remove") == 0) {
			mCoreConfigSetDefaultValue(&core->config, "idleOptimization", "detect");
		}
	}

#ifdef M_CORE_GBA
	var.key = "mgba_force_gbp";
	var.value = 0;
	if (environCallback(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value) {
		mCoreConfigSetDefaultIntValue(&core->config, "gba.forceGbp", strcmp(var.value, "ON") == 0);
	}
#endif

	mCoreConfigLoadDefaults(&core->config, &opts);
	mCoreLoadConfig(core);
}

static void _doDeferredSetup(void) {
	// Libretro API doesn't let you know when it's done copying data into the save buffers.
	// On the off-hand chance that a core actually expects its buffers to be populated when
	// you actually first get them, you're out of luck without workarounds. Yup, seriously.
	// Here's that workaround, but really the API needs to be thrown out and rewritten.
	/* savedataSize was sized in retro_load_game to the buffer actually allocated:
	 * the largest flash size for GBA (its flash autodetect keys off this VFile size)
	 * and sramSize (+RTC suffix) for GB, which is large enough for GBResizeSram()
	 * to map in-bounds -- including MBC6's concatenated 1MB flash -- instead of
	 * growing the fixed buffer and running memset() off the end. */
	struct VFile* save = VFileFromMemory(savedata, savedataSize);

    /* need to defer resetting the core on start so drivers are initialized */
    core->reset(core);
	_setupMaps(core);

#if defined(COLOR_16_BIT) && defined(COLOR_5_6_5)
	_loadPostProcessingSettings();
#endif

	if (!core->loadSave(core, save)) {
		save->close(save);
	}
	deferredSetup = false;
}

unsigned retro_api_version(void) {
	return RETRO_API_VERSION;
}

void retro_set_environment(retro_environment_t env)
{
	environCallback = env;

#ifdef M_CORE_GB
	const struct GBColorPreset* presets;
	size_t listSize = GBColorPresetList(&presets);

	size_t colorOpt;
	for (colorOpt = 0; option_defs_us[colorOpt].key; ++colorOpt) {
		if (strcmp(option_defs_us[colorOpt].key, "mgba_gb_colors") == 0) {
			break;
		}
	}
	size_t i;
	for (i = 0; i < listSize && i < RETRO_NUM_CORE_OPTION_VALUES_MAX; ++i) {
		option_defs_us[colorOpt].values[i].value = presets[i].name;
	}
#endif

	bool categoriesSupported;
	libretro_set_core_options(environCallback, &categoriesSupported);
}

void retro_set_video_refresh(retro_video_refresh_t video) {
	videoCallback = video;
}

void retro_set_audio_sample(retro_audio_sample_t audio) {
	UNUSED(audio);
}

void retro_set_audio_sample_batch(retro_audio_sample_batch_t audioBatch) {
	audioCallback = audioBatch;
}

void retro_set_input_poll(retro_input_poll_t inputPoll) {
	inputPollCallback = inputPoll;
}

void retro_set_input_state(retro_input_state_t input) {
	inputCallback = input;
}

void retro_get_system_info(struct retro_system_info* info) {
#ifdef GEKKO
	info->need_fullpath = true;
#else
	info->need_fullpath = false;
#endif
#ifdef M_CORE_GB
	info->valid_extensions = "gba|gb|gbc|sgb";
#else
	info->valid_extensions = "gba";
#endif
	info->library_version = projectVersion;
	info->library_name = projectName;
	info->block_extract = false;
}

void retro_get_system_av_info(struct retro_system_av_info* info) {
	unsigned width, height;
	core->currentVideoSize(core, &width, &height);
	info->geometry.base_width = width;
	info->geometry.base_height = height;
	info->geometry.aspect_ratio = width / (double) height;

	core->baseVideoSize(core, &width, &height);
	info->geometry.max_width = width;
	info->geometry.max_height = height;

	info->timing.fps = core->frequency(core) / (float) core->frameCycles(core);

#ifdef M_CORE_GBA
	if (core->platform(core) == mPLATFORM_GBA) {
		info->timing.sample_rate = targetSampleRate;
	} else {
#endif
		info->timing.sample_rate = core->audioSampleRate(core);
#ifdef M_CORE_GBA
	}
#endif
}

static void _realtimeBgmStatus(void) {
	if (realtimeBgm) {
		atomic_store(&bgmStatus, RealtimeBgmStatus(realtimeBgm));
	}
}

// Locates the driver in what main mapped, which also covers games opened by path.
static void _realtimeBgmLoad(void) {
	enum retro_bgm_status status = RETRO_BGM_NOT_GBA;
#ifdef M_CORE_GBA
	if (core->platform(core) == mPLATFORM_GBA) {
		struct GBA* gba = core->board;
		struct RealtimeBgmEngine engine;
		status = RealtimeBgmGbaEngine(core, (const uint8_t*) gba->memory.rom, gba->memory.romSize, &engine);
		if (status == RETRO_BGM_OK) {
			realtimeBgm = RealtimeBgmCreate(core, gba->memory.rom, gba->memory.romSize, &engine, targetSampleRate);
			if (!realtimeBgm) {
				status = RETRO_BGM_NOT_M4A;
			}
		}
	}
#endif
#ifdef M_CORE_GB
	if (core->platform(core) == mPLATFORM_GB) {
		struct GB* gb = core->board;
		struct RealtimeBgmGb engineGb;
		status = RealtimeBgmGbLocate(gb->memory.rom, gb->memory.romSize, &engineGb);
		if (status == RETRO_BGM_OK) {
			struct RealtimeBgmEngine engine;
			if (RealtimeBgmGbEngine(core, &engineGb, &engine)) {
				realtimeBgm = RealtimeBgmCreate(core, gb->memory.rom, gb->memory.romSize, &engine, core->audioSampleRate(core));
			}
			if (!realtimeBgm) {
				status = RETRO_BGM_GB_UNSUPPORTED;
			}
		}
		if (realtimeBgm && !gbFrameAudioInit) {
			mAudioBufferInit(&gbFrameAudio, GB_SAMPLES * 8, 2);
			gbFrameAudioInit = true;
		}
	}
#endif
	atomic_store(&bgmStatus, status);
}

// Before main's core and ROM go: the shadows map main's ROM.
static void _realtimeBgmUnload(void) {
	RealtimeBgmDestroy(realtimeBgm);
	realtimeBgm = NULL;
	if (gbFrameAudioInit) {
		mAudioBufferDeinit(&gbFrameAudio);
		gbFrameAudioInit = false;
	}
	atomic_store(&bgmStatus, RETRO_BGM_NO_GAME);
}

static void _realtimeBgmMainJumped(void) {
	if (realtimeBgm) {
		RealtimeBgmMainJumped(realtimeBgm);
	}
}

void retro_init(void) {
	enum retro_pixel_format fmt;
#ifdef COLOR_16_BIT
#if defined(COLOR_5_6_5) || defined(PS2)
	fmt = RETRO_PIXEL_FORMAT_RGB565;
#else
#warning This pixel format is unsupported. Please use -DCOLOR_16-BIT -DCOLOR_5_6_5
	fmt = RETRO_PIXEL_FORMAT_0RGB1555;
#endif
#else
#warning This pixel format is unsupported. Please use -DCOLOR_16-BIT -DCOLOR_5_6_5
	fmt = RETRO_PIXEL_FORMAT_XRGB8888;
#endif
	environCallback(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &fmt);

	struct retro_input_descriptor inputDescriptors[] = {
		{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_A, "A" },
		{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B, "B" },
		{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_X, "Turbo A" },
		{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_Y, "Turbo B" },
		{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_SELECT, "Select" },
		{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_START, "Start" },
		{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_RIGHT, "Right" },
		{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_LEFT, "Left" },
		{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_UP, "Up" },
		{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_DOWN, "Down" },
		{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R, "R" },
		{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L, "L" },
		{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R2, "Turbo R" },
		{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L2, "Turbo L" },
		{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R3, "Brighten Solar Sensor" },
		{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L3, "Darken Solar Sensor" },
		{ 0 }
	};
	environCallback(RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS, &inputDescriptors);

	useBitmasks = environCallback(RETRO_ENVIRONMENT_GET_INPUT_BITMASKS, NULL);

	// TODO: RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME when BIOS booting is supported

	rumbleInitDone = false;
	mRumbleIntegratorInit(&rumble);
	rumble.setRumble = _setRumble;
	rumbleCallback = 0;

	sensorsInitDone = false;
	sensorGetCallback = 0;
	sensorStateCallback = 0;

	tiltEnabled = false;
	gyroEnabled = false;
	rotation.sample = _updateRotation;
	rotation.readTiltX = _readTiltX;
	rotation.readTiltY = _readTiltY;
	rotation.readGyroZ = _readGyroZ;

	envVarsUpdated = true;
	luxSensorUsed = false;
	luxSensorEnabled = false;
	luxLevelIndex = 0;
	luxLevel = 0;
	lux.readLuminance = _readLux;
	lux.sample = _updateLux;
	_updateLux(&lux);
	if (luxSensorUsed && !luxSensorEnabled) {
		// No illuminance sensor was found during startup, but it might finish setup before the first frame
		sensorsInitDone = false;
	}

	struct retro_log_callback log;
	if (environCallback(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &log)) {
		logCallback = log.log;
	} else {
		logCallback = 0;
	}
	logger.log = GBARetroLog;
	mLogSetDefaultLogger(&logger);

	stream.videoDimensionsChanged = NULL;
	stream.postAudioFrame = NULL;
	stream.postAudioBuffer = NULL;
	stream.postVideoFrame = NULL;
	stream.audioRateChanged = _audioRateChanged;

	imageSource.startRequestImage = _startImage;
	imageSource.stopRequestImage = _stopImage;
	imageSource.requestImage = _requestImage;

	if (environCallback(RETRO_ENVIRONMENT_GET_INPUT_BITMASKS, NULL))
		libretro_supports_bitmasks = true;

	frameskipType           = 0;
	frameskipThreshold      = 0;
	frameskipCounter        = 0;
	retroAudioBuffActive    = false;
	retroAudioBuffOccupancy = 0;
	retroAudioBuffUnderrun  = false;
	retroAudioLatency       = 0;
	updateAudioLatency      = false;
	updateAudioRate         = false;
}

void retro_deinit(void) {
	RetroRewindConfigure(&rewindRing, 0);
	_realtimeBgmUnload();
	_gxaDetach();
	if (gxaMixReady) {
		mAudioBufferDeinit(&gxaMix);
		gxaMixReady = false;
	}
	gxaGameGlide.set = gxaBgmGlide.set = false;
	if (outputBuffer) {
#ifdef _3DS
		linearFree(outputBuffer);
#else
		free(outputBuffer);
#endif
		outputBuffer = NULL;
	}
#if defined(COLOR_16_BIT) && defined(COLOR_5_6_5)
	_deinitPostProcessing();
#endif

	mAudioBufferDeinit(&audioResampleBuffer);
	mAudioResamplerDeinit(&audioResampler);

	if (audioSampleBuffer) {
		free(audioSampleBuffer);
		audioSampleBuffer = NULL;
	}
	audioSampleBufferSize = 0;

	if (sensorStateCallback) {
		sensorStateCallback(0, RETRO_SENSOR_ACCELEROMETER_DISABLE, EVENT_RATE);
		sensorStateCallback(0, RETRO_SENSOR_GYROSCOPE_DISABLE, EVENT_RATE);
		sensorStateCallback(0, RETRO_SENSOR_ILLUMINANCE_DISABLE, EVENT_RATE);
		sensorGetCallback = NULL;
		sensorStateCallback = NULL;
	}

	tiltEnabled = false;
	gyroEnabled = false;
	luxSensorEnabled = false;
	sensorsInitDone = false;
	useBitmasks = false;

	audioLowPassEnabled = false;
	audioLowPassRange = 0;
	audioLowPassLeftPrev = 0;
	audioLowPassRightPrev = 0;
}

static int turboclock = 0;
static bool indownstate = true;

int16_t cycleturbo(bool a, bool b, bool l, bool r) {
	int16_t buttons = 0;
	turboclock++;
	if (turboclock >= 2) {
		turboclock = 0;
		indownstate = !indownstate;
	}

	if (a) {
		buttons |= indownstate << 0;
	}

	if (b) {
		buttons |= indownstate << 1;
	}

	if (l) {
		buttons |= indownstate << 9;
	}

	if (r) {
		buttons |= indownstate << 8;
	}

	return buttons;
}

void retro_run(void) {
	if (deferredSetup) {
		_doDeferredSetup();
	}
	uint16_t keys;
	bool skipFrame = false;

	inputPollCallback();

	bool updated = false;
	if (environCallback(RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE, &updated) && updated) {
		envVarsUpdated = true;

		struct retro_variable var = {
			.key = "mgba_allow_opposing_directions",
			.value = 0
		};
		// Emulation options are pinned while linked; one device changing them desyncs.
		if (!activeLink && environCallback(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value) {
			mCoreConfigSetIntValue(&core->config, "allowOpposingDirections", strcmp(var.value, "yes") == 0);
			core->reloadConfigOption(core, "allowOpposingDirections", NULL);
		}

		_loadFrameskipSettings(NULL);
		_loadAudioLowPassFilterSettings();

#if defined(COLOR_16_BIT) && defined(COLOR_5_6_5)
		_loadPostProcessingSettings();
#endif
#ifdef M_CORE_GB
		_updateGbPal();
#endif
	}

	if (!activeLink) {
		keys = 0;
		unsigned i;
		if (useBitmasks) {
			int16_t joypadMask = inputCallback(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_MASK);
			for (i = 0; i < sizeof(keymap) / sizeof(*keymap); ++i) {
				keys |= ((joypadMask >> keymap[i]) & 1) << i;
			}
			// XXX: turbo keys, should be moved to frontend
	#define JOYPAD_BIT(BUTTON) (1 << RETRO_DEVICE_ID_JOYPAD_ ## BUTTON)
			keys |= cycleturbo(joypadMask & JOYPAD_BIT(X), joypadMask & JOYPAD_BIT(Y), joypadMask & JOYPAD_BIT(L2), joypadMask & JOYPAD_BIT(R2));
	#undef JOYPAD_BIT
		} else {
			for (i = 0; i < sizeof(keymap) / sizeof(*keymap); ++i) {
				keys |= (!!inputCallback(0, RETRO_DEVICE_JOYPAD, 0, keymap[i])) << i;
			}
			// XXX: turbo keys, should be moved to frontend
			keys |= cycleturbo(
				inputCallback(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_X),
				inputCallback(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_Y),
				inputCallback(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L2),
				inputCallback(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R2)
			);
		}

		core->setKeys(core, keys);

		if (!luxSensorUsed) {
			static bool wasAdjustingLux = false;
			if (wasAdjustingLux) {
				wasAdjustingLux = inputCallback(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R3) ||
				                  inputCallback(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L3);
			} else {
				if (inputCallback(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R3)) {
					++luxLevelIndex;
					if (luxLevelIndex > 10) {
						luxLevelIndex = 10;
					}
					wasAdjustingLux = true;
				} else if (inputCallback(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L3)) {
					--luxLevelIndex;
					if (luxLevelIndex < 0) {
						luxLevelIndex = 0;
					}
					wasAdjustingLux = true;
				}
			}
		}

	}

	struct mCore* shown = _outputCore();

	/* Check whether current frame should
	 * be skipped */
	if ((frameskipType > 0)  &&
		 (frameskipType != 3) && /* Ignore 'Fixed Interval' - handled internally */
		 retroAudioBuffActive) {

		switch (frameskipType) {
			case 1: /* Auto */
				skipFrame = retroAudioBuffUnderrun;
				break;
			case 2: /* Auto (Threshold) */
				skipFrame = (retroAudioBuffOccupancy < frameskipThreshold);
				break;
			default:
				skipFrame = false;
				break;
		}

		if (skipFrame) {
			if(frameskipCounter < RETRO_FRAMESKIP_MAX) {
				_skipRender(shown);
				frameskipCounter++;

			} else {
				frameskipCounter = 0;
				skipFrame        = false;
			}
		} else {
			frameskipCounter = 0;
		}
	}

	/* A frontend that will drop this frame (fast-forward shows only the last of
	 * a batch) says so here; drawing it would be wasted work. */
	int avEnable;
	bool videoDisabled = environCallback(RETRO_ENVIRONMENT_GET_AUDIO_VIDEO_ENABLE, &avEnable) && !(avEnable & 1);
	if (videoDisabled) {
		_skipRender(shown);
	}

   /* If frameskip settings have changed, update
    * frontend audio latency */
   if (updateAudioLatency)
   {
      environCallback(RETRO_ENVIRONMENT_SET_MINIMUM_AUDIO_LATENCY,
            &retroAudioLatency);
      updateAudioLatency = false;
   }

	if (activeLink) {
		if (!RetroLinkRunFrame(activeLink) && logCallback) {
			logCallback(RETRO_LOG_ERROR, "Link: every machine is blocked on the cable\n");
		}
	} else {
		core->runFrame(core);
		RetroRewindFrame(&rewindRing, core);
		if (realtimeBgm) {
			RealtimeBgmAfterMainFrame(realtimeBgm);
			_realtimeBgmStatus();
		}
	}
	unsigned width, height;
	shown->currentVideoSize(shown, &width, &height);

	/* If using 'Fixed Interval' frameskipping, check
	 * whether a frame is currently available  */
	if (frameskipType == 3) {
		switch (shown->platform(shown)) {
	#ifdef M_CORE_GBA
		case mPLATFORM_GBA:
			skipFrame = ((struct GBA*) shown->board)->video.frameskipCounter > 0;
			break;
	#endif
	#ifdef M_CORE_GB
		case mPLATFORM_GB:
			skipFrame = ((struct GB*) shown->board)->video.frameskipCounter > 0;
			break;
	#endif
		default:
			break;
		}
	}

	if (!skipFrame && !videoDisabled) {
#if defined(COLOR_16_BIT) && defined(COLOR_5_6_5)
		if (videoPostProcess) {
			videoPostProcess(width, height);
			videoCallback(ppOutputBuffer, width, height, VIDEO_WIDTH_MAX * sizeof(mColor));
		} else
#endif
			videoCallback(outputBuffer, width, height, VIDEO_WIDTH_MAX * sizeof(mColor));
	} else {
		videoCallback(NULL, width, height, VIDEO_WIDTH_MAX * sizeof(mColor));
	}

	/* Check whether audio sample rate has changed */
	if (updateAudioRate) {
		if (realtimeBgm) {
			RealtimeBgmSetOutRate(realtimeBgm, core->audioSampleRate(core));
		}
		struct retro_system_av_info info;
		retro_get_system_av_info(&info);
		environCallback(RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO, &info);
		updateAudioRate = false;
	}

#ifdef M_CORE_GBA
	if (shown->platform(shown) == mPLATFORM_GBA) {
		struct mAudioBuffer *coreBuffer = shown->getAudioBuffer(shown);
		if (realtimeBgm) {
			coreBuffer = RealtimeBgmGameAudio(realtimeBgm, coreBuffer);
		}
		if (gxa) {
			coreBuffer = _gxaMixInto(coreBuffer);
		}
		struct mAudioBuffer* out = coreBuffer;
		unsigned coreSampleRate = shown->audioSampleRate(shown);
		if (coreSampleRate != targetSampleRate && mAudioBufferAvailable(coreBuffer) > 0) {
			mAudioResamplerSetSource(&audioResampler, coreBuffer, coreSampleRate, true);
			mAudioResamplerProcess(&audioResampler);
			out = &audioResampleBuffer;
		}
		// Unresampled, the source (core, shadow or mix buffer) can hold more
		// than the output buffer.
		size_t n;
		while ((n = mAudioBufferRead(out, audioSampleBuffer, audioSampleBufferSize / 2)) > 0) {
			if (audioLowPassEnabled) {
				_audioLowPassFilter(audioSampleBuffer, n);
			}
			audioCallback(audioSampleBuffer, n);
		}
	}
#endif
#ifdef M_CORE_GB
	if (realtimeBgm && shown->platform(shown) == mPLATFORM_GB) {
		struct mAudioBuffer* out = RealtimeBgmGameAudio(realtimeBgm, &gbFrameAudio);
		if (gxa) {
			out = _gxaMixInto(out);
		}
		size_t n;
		while ((n = mAudioBufferRead(out, audioSampleBuffer, GB_SAMPLES)) > 0) {
			if (audioLowPassEnabled) {
				_audioLowPassFilter(audioSampleBuffer, n);
			}
			audioCallback(audioSampleBuffer, n);
		}
	}
#endif
}

static void _setupMaps(struct mCore* core) {
#ifdef M_CORE_GBA
	if (core->platform(core) == mPLATFORM_GBA) {
		struct GBA* gba = core->board;
		struct retro_memory_descriptor descs[11];
		struct retro_memory_map mmaps;
		size_t romSize = gba->memory.romSize + (gba->memory.romSize & 1);

		memset(descs, 0, sizeof(descs));
		size_t savedataSize = retro_get_memory_size(RETRO_MEMORY_SAVE_RAM);

		/* Map internal working RAM */
		descs[0].ptr    = gba->memory.iwram;
		descs[0].start  = GBA_BASE_IWRAM;
		descs[0].len    = GBA_SIZE_IWRAM;
		descs[0].select = 0xFF000000;
		descs[0].flags  = RETRO_MEMDESC_SYSTEM_RAM; // Allow RetroArch to access this memory for cheats

		/* Map working RAM */
		descs[1].ptr    = gba->memory.wram;
		descs[1].start  = GBA_BASE_EWRAM;
		descs[1].len    = GBA_SIZE_EWRAM;
		descs[1].select = 0xFF000000;
		descs[1].flags  = RETRO_MEMDESC_SYSTEM_RAM; // Allow RetroArch to access this memory for cheats

		/* Map save RAM */
		/* TODO: if SRAM is flash, use start=0 addrspace="S" instead */
		descs[2].ptr    = savedataSize ? savedata : NULL;
		descs[2].start  = GBA_BASE_SRAM;
		descs[2].len    = savedataSize;

		/* Map ROM */
		descs[3].ptr    = gba->memory.rom;
		descs[3].start  = GBA_BASE_ROM0;
		descs[3].len    = romSize;
		descs[3].flags  = RETRO_MEMDESC_CONST;

		descs[4].ptr    = gba->memory.rom;
		descs[4].start  = GBA_BASE_ROM1;
		descs[4].len    = romSize;
		descs[4].flags  = RETRO_MEMDESC_CONST;

		descs[5].ptr    = gba->memory.rom;
		descs[5].start  = GBA_BASE_ROM2;
		descs[5].len    = romSize;
		descs[5].flags  = RETRO_MEMDESC_CONST;

		/* Map BIOS */
		descs[6].ptr    = gba->memory.bios;
		descs[6].start  = GBA_BASE_BIOS;
		descs[6].len    = GBA_SIZE_BIOS;
		descs[6].flags  = RETRO_MEMDESC_CONST;

		/* Map VRAM */
		descs[7].ptr    = gba->video.vram;
		descs[7].start  = GBA_BASE_VRAM;
		descs[7].len    = GBA_SIZE_VRAM;
		descs[7].select = 0xFF000000;

		/* Map palette RAM */
		descs[8].ptr    = gba->video.palette;
		descs[8].start  = GBA_BASE_PALETTE_RAM;
		descs[8].len    = GBA_SIZE_PALETTE_RAM;
		descs[8].select = 0xFF000000;

		/* Map OAM */
		descs[9].ptr    = &gba->video.oam; /* video.oam is a structure */
		descs[9].start  = GBA_BASE_OAM;
		descs[9].len    = GBA_SIZE_OAM;
		descs[9].select = 0xFF000000;

		/* Map mmapped I/O */
		descs[10].ptr    = gba->memory.io;
		descs[10].start  = GBA_BASE_IO;
		descs[10].len    = GBA_SIZE_IO;

		mmaps.descriptors = descs;
		mmaps.num_descriptors = sizeof(descs) / sizeof(descs[0]);

		bool yes = true;
		environCallback(RETRO_ENVIRONMENT_SET_MEMORY_MAPS, &mmaps);
		environCallback(RETRO_ENVIRONMENT_SET_SUPPORT_ACHIEVEMENTS, &yes);
	}
#endif
#ifdef M_CORE_GB
	if (core->platform(core) == mPLATFORM_GB) {
		struct GB* gb = core->board;
		struct retro_memory_descriptor descs[12];
		struct retro_memory_map mmaps;

		memset(descs, 0, sizeof(descs));
		size_t savedataSize = retro_get_memory_size(RETRO_MEMORY_SAVE_RAM);

		unsigned i = 0;

		/* Map ROM */
		descs[i].ptr    = gb->memory.rom;
		descs[i].start  = GB_BASE_CART_BANK0;
		descs[i].len    = GB_SIZE_CART_BANK0;
		descs[i].flags  = RETRO_MEMDESC_CONST;
		i++;

		descs[i].ptr    = gb->memory.rom;
		descs[i].offset = GB_SIZE_CART_BANK0;
		descs[i].start  = GB_BASE_CART_BANK1;
		descs[i].len    = GB_SIZE_CART_BANK0;
		descs[i].flags  = RETRO_MEMDESC_CONST;
		i++;

		/* Map VRAM */
		descs[i].ptr    = gb->video.vram;
		descs[i].start  = GB_BASE_VRAM;
		descs[i].len    = GB_SIZE_VRAM_BANK0;
		i++;

		/* Map working RAM */
		descs[i].ptr    = gb->memory.wram;
		descs[i].start  = GB_BASE_WORKING_RAM_BANK0;
		descs[i].len    = GB_SIZE_WORKING_RAM_BANK0;
		descs[i].flags  = RETRO_MEMDESC_SYSTEM_RAM;  // Allow RetroArch to access this memory for cheats
		i++;

		descs[i].ptr    = gb->memory.wram;
		descs[i].offset = GB_SIZE_WORKING_RAM_BANK0;
		descs[i].start  = GB_BASE_WORKING_RAM_BANK1;
		descs[i].len    = GB_SIZE_WORKING_RAM_BANK0;
		descs[i].flags  = RETRO_MEMDESC_SYSTEM_RAM; // Allow RetroArch to access this memory for cheats
		i++;

		/* Map OAM */
		descs[i].ptr    = &gb->video.oam; /* video.oam is a structure */
		descs[i].start  = GB_BASE_OAM;
		descs[i].len    = GB_SIZE_OAM;
		descs[i].select = 0xFFFFFF60;
		i++;

		/* Map mmapped I/O */
		descs[i].ptr    = gb->memory.io;
		descs[i].start  = GB_BASE_IO;
		descs[i].len    = GB_SIZE_IO;
		i++;

		/* Map High RAM */
		descs[i].ptr    = gb->memory.hram;
		descs[i].start  = GB_BASE_HRAM;
		descs[i].len    = GB_SIZE_HRAM;
		descs[i].select = 0xFFFFFF80;
		descs[i].flags  = RETRO_MEMDESC_SYSTEM_RAM; // Allow RetroArch to access this memory for cheats
		i++;

		/* Map IE Register */
		descs[i].ptr    = &gb->memory.ie;
		descs[i].start  = GB_BASE_IE;
		descs[i].len    = 1;
		i++;

		/* Map External RAM */
		if (savedataSize) {
			descs[i].ptr    = savedata;
			descs[i].start  = GB_BASE_EXTERNAL_RAM;
			descs[i].len    = savedataSize < GB_SIZE_EXTERNAL_RAM ? savedataSize : GB_SIZE_EXTERNAL_RAM;
			i++;

			if ((savedataSize & ~0xFF) > GB_SIZE_EXTERNAL_RAM) {
				descs[i].ptr    = savedata;
				descs[i].offset = GB_SIZE_EXTERNAL_RAM;
				descs[i].start  = 0x16000;
				descs[i].len    = savedataSize - GB_SIZE_EXTERNAL_RAM;
				i++;
			}
		}

		if (gb->model >= GB_MODEL_CGB) {
			/* Map working RAM */
			/* banks 2-7 of wram mapped in virtual address so it can be
			 * accessed without bank switching, GBC only */
			descs[i].ptr    = gb->memory.wram + 0x2000;
			descs[i].start  = 0x10000;
			descs[i].len    = GB_SIZE_WORKING_RAM - 0x2000;
			descs[i].flags  = RETRO_MEMDESC_SYSTEM_RAM; // Allow RetroArch to access this memory for cheats
			i++;
		}

		mmaps.descriptors = descs;
		mmaps.num_descriptors = i;

		bool yes = true;
		environCallback(RETRO_ENVIRONMENT_SET_MEMORY_MAPS, &mmaps);
		environCallback(RETRO_ENVIRONMENT_SET_SUPPORT_ACHIEVEMENTS, &yes);
	}
#endif
}

void retro_reset(void) {
	if (activeLink) {
		return;
	}
	core->reset(core);
	if (gxa) {
		GXADeserialize(gxa, NULL);   // a reset puts every register back, pack kept
	}
	RetroRewindClear(&rewindRing);
	_realtimeBgmMainJumped();
	mRumbleIntegratorReset(&rumble);
	_setupMaps(core);
}

// Where the main core keeps its GXA.
static struct GXA** _gxaSlot(void) {
#ifdef M_CORE_GB
	if (core->platform(core) == mPLATFORM_GB) {
		return &((struct GB*) core->board)->gxa;
	}
#endif
#ifdef M_CORE_GBA
	if (core->platform(core) == mPLATFORM_GBA) {
		return &((struct GBA*) core->board)->gxa;
	}
#endif
	return NULL;
}

// The rate the main core's audio leaves at: the GB's own, or the GBA's after resampling.
static unsigned _gxaOutRate(void) {
	return core->platform(core) == mPLATFORM_GB ? core->audioSampleRate(core) : targetSampleRate;
}

static void _gxaDetach(void) {
	if (!gxa) {
		return;
	}
	if (core && _gxaSlot()) {
		*_gxaSlot() = NULL;
	}
	GXADestroy(gxa);
	gxa = NULL;
	gxaStatus = RETRO_GXA_NONE;
}

static void _gxaSuspend(void) {
	if (!gxa) {
		return;
	}
	*_gxaSlot() = NULL;
	gxaBeforeLink = gxa;
	gxaStatusBeforeLink = gxaStatus;
	gxa = NULL;
	gxaStatus = RETRO_GXA_NONE;
}

static void _gxaResume(void) {
	if (!gxaBeforeLink) {
		return;
	}
	gxa = gxaBeforeLink;
	gxaStatus = gxaStatusBeforeLink;
	gxaBeforeLink = NULL;
	GXADeserialize(gxa, NULL);
	GXASetAudible(gxa, gxaAudible);
	GXASetLane(gxa, gxaLane);
	*_gxaSlot() = gxa;
}

static void _gxaAttach(const char* path) {
	gxaStatus = RETRO_GXA_NONE;
	if (!_gxaSlot()) {
		return;
	}
	gxa = GXACreate();
	GXASetAudible(gxa, gxaAudible);
	GXASetLane(gxa, gxaLane);
	*_gxaSlot() = gxa;
	if (!path) {
		return;
	}
	char pack[PATH_MAX];
	strlcpy(pack, path, sizeof(pack));
	char* dot = strrchr(pack, '.');
	char* slash = strrchr(pack, '/');
	if (dot && (!slash || dot > slash)) {
		*dot = '\0';
	}
	strlcat(pack, ".gxa", sizeof(pack));
	struct VFile* vf = VFileOpen(pack, O_RDONLY);
	if (vf) {
		vf->close(vf);
		retro_gxa_load(pack);
	}
	// <base>.*.gxa: the game's other packs (music beside voice)
	char dir[PATH_MAX];
	strlcpy(dir, pack, sizeof(dir));
	char* base = strrchr(dir, '/');
	if (!base) {
		return;
	}
	*base++ = '\0';
	size_t stem = strlen(base) - 3;   // "<base>." of "<base>.gxa"
	DIR* d = opendir(dir);
	if (!d) {
		return;
	}
	struct dirent* e;
	while ((e = readdir(d))) {
		const char* name = e->d_name;
		size_t n = strlen(name);
		if (n > stem + 3 && !strncmp(name, base, stem) && !strcmp(name + n - 4, ".gxa")) {
			char other[PATH_MAX];
			snprintf(other, sizeof(other), "%s/%s", dir, name);
			retro_gxa_add(other);
		}
	}
	closedir(d);
}

// The game's frames scaled by GXA's game gain, plus as many GXA frames: both run on the main core's clock.
static struct mAudioBuffer* _gxaMixInto(struct mAudioBuffer* game) {
	enum { CHUNK = 1024 };
	int16_t g[CHUNK * 2], x[CHUNK * 2];
	if (!gxaMixReady) {
		mAudioBufferInit(&gxaMix, 0x4000, 2);
		gxaMixReady = true;
	}
	int32_t target = GXAGameGain(gxa);
	int32_t vol = (int32_t) (gxaVolume * 256);
	size_t n;
	// Nothing to mix: a Game Boy game's frames pass as they are. (A GBA game's go on to a resampler, which wants one source.)
	if (core->platform(core) == mPLATFORM_GB && target == 256 && gxaGameGlide.set && gxaGameGlide.now == 256 << 16 &&
	    GXAQuiet(gxa) && !mAudioBufferAvailable(&gxaMix)) {
		size_t waiting = GXAAvailable(gxa);
		n = mAudioBufferAvailable(game);
		waiting = waiting > n ? waiting - n : 0;
		GXASkip(gxa, waiting < 1024 ? waiting : 1024);
		return game;
	}
	while ((n = mAudioBufferRead(game, g, CHUNK)) > 0) {
		size_t got = GXARead(gxa, x, n);
		size_t i;
		int32_t gain = 0;
		for (i = 0; i < n * 2; ++i) {
			if (!(i & 1)) {
				gain = _glide(&gxaGameGlide, target);
			}
			int32_t s = (int32_t) ((int64_t) g[i] * gain / 65536) + (i < got * 2 ? x[i] * vol / 256 : 0);
			g[i] = s > 32767 ? 32767 : s < -32768 ? -32768 : s;
		}
		mAudioBufferWrite(&gxaMix, g, n);
	}
	// GXA renders on the main core's clock; whatever the game side did not hand over this time (a shorter
	// realtime BGM lane) would only pile up as latency: keep ~1 video frame at most
	GXASkip(gxa, 1024);
	return &gxaMix;
}

struct mCore* RetroCoreForTesting(void) {
	return core;
}

static bool _readRom(const char* path, void** rom, size_t* romSize) {
	struct VFile* vf = path && path[0] ? VFileOpen(path, O_RDONLY) : NULL;
	if (!vf) {
		return false;
	}
	ssize_t size = vf->size(vf);
	void* bytes = size > 0 ? anonymousMemoryMap(size) : NULL;
	bool ok = bytes && vf->read(vf, bytes, size) == size;
	vf->close(vf);
	if (!ok) {
		mappedMemoryFree(bytes, size);
		return false;
	}
	*rom = bytes;
	*romSize = size;
	return true;
}

bool retro_load_game(const struct retro_game_info* game) {
	struct VFile* rom;

	if (!game) {
		return false;
	}

	// Ours until retro_unload_game, since BGM, link and memory maps borrow it:
	// a file mapping would be unmapped by the first write into ROM.
	if (game->data) {
		data = anonymousMemoryMap(game->size);
		dataSize = game->size;
		memcpy(data, game->data, game->size);
#ifdef ENABLE_VFS
	} else if (!_readRom(game->path, &data, &dataSize)) {
		return false;
#endif
	}
	rom = data ? VFileFromMemory(data, dataSize) : NULL;
	if (!rom) {
		mappedMemoryFree(data, dataSize);
		data = NULL;
		return false;
	}

	core = mCoreFindVF(rom);
	if (!core) {
		rom->close(rom);
		mappedMemoryFree(data, dataSize);
		data = NULL;
		return false;
	}
	mCoreInitConfig(core, NULL);
	core->init(core);

#ifdef _3DS
	outputBuffer = linearMemAlign(VIDEO_BUFF_SIZE, 0x80);
#else
	outputBuffer = malloc(VIDEO_BUFF_SIZE);
#endif
	memset(outputBuffer, 0xFFFF, VIDEO_BUFF_SIZE);
	core->setVideoBuffer(core, outputBuffer, VIDEO_WIDTH_MAX);

#ifdef M_CORE_GBA
	/* GBA emulation produces a fairly regular number
	 * of audio samples per frame that is consistent
	 * with the set sample rate. We therefore consume
	 * audio samples in retro_run() to achieve the
	 * best possible frame pacing */
	if (core->platform(core) == mPLATFORM_GBA) {
		size_t audioSamplesPerFrame, audioBufferSize;
        if (!environCallback(RETRO_ENVIRONMENT_GET_TARGET_SAMPLE_RATE, &targetSampleRate))
            targetSampleRate = GBA_RESAMPLED_RATE;
		/* Get nominal output samples per frame */
        audioSamplesPerFrame = (size_t)(
				((float) targetSampleRate * (float) core->frameCycles(core) /
						(float)core->frequency(core)) + 0.5f);
		/* Round up to nearest multiple of 1024
		 * > This is more than we need, but
		 *   no harm in being safe... */
		audioBufferSize = ((audioSamplesPerFrame + 1024 - 1) / 1024) * 1024;
		/* Initialise resample buffer */
		mAudioBufferInit(&audioResampleBuffer, audioBufferSize, 2);
		/* Initialise resampler */
		mAudioResamplerInit(&audioResampler, mINTERPOLATOR_SINC);
		mAudioResamplerSetDestination(&audioResampler, &audioResampleBuffer, targetSampleRate);
		/* Initialise output sample buffer
		 * > Multiply size by 2 (channels) */
		audioSampleBufferSize = audioBufferSize * 2;
		audioSampleBuffer = malloc(audioSampleBufferSize * sizeof(int16_t));
	} else
#endif
	{
		/* GB/GBC emulation does not produce a number
		 * of samples per frame that is consistent with
		 * the set sample rate, and so it is unclear how
		 * best to handle this. We therefore fallback to
		 * using the regular stream-set _postAudioBuffer()
		 * callback with a fixed buffer size, which seems
		 * (historically) to produce adequate results */
		stream.postAudioBuffer = _postAudioBuffer;
		audioSampleBufferSize = GB_SAMPLES * 2;
		audioSampleBuffer = malloc(audioSampleBufferSize * sizeof(int16_t));
		core->setAudioBufferSize(core, GB_SAMPLES);
	}

	core->setAVStream(core, &stream);
	core->setPeripheral(core, mPERIPH_RUMBLE, &rumble);
	core->setPeripheral(core, mPERIPH_ROTATION, &rotation);

	_reloadSettings();
	core->loadROM(core, rom);
	deferredSetup = true;

	/* Allocate the savedata buffer only as large as this ROM actually needs,
	 * rather than always reserving the MBC6 worst case (SRAM + 1MB flash =
	 * 1.1MB). loadROM has finalized sramSize by now and it never grows past this
	 * point (GBMBCInit derives it from the ROM header), so this is the lifetime
	 * maximum. GBA takes its largest flash size: its type may still be
	 * AUTODETECT here, and flash is the largest GBA save. The buffer must already fit
	 * before retro_load_game returns -- the frontend writes up to
	 * retro_get_memory_size() bytes into it before the first retro_run().
	 * Note: MBC6 ends up with savedataSize == sramSize exactly, which depends on
	 * VFileFromMemory's map() accepting size == bufferSize (see _vfmMap in
	 * src/util/vfs/vfs-mem.c); do not shrink that buffer below sramSize. */
	savedataSize = GBA_SIZE_FLASH1M;
#ifdef M_CORE_GBA
	if (core->platform(core) == mPLATFORM_GBA) {
		savedataSize = GBASavedataFlash1MSize(&((struct GBA*) core->board)->memory.savedata);
	}
#endif
#ifdef M_CORE_GB
	if (core->platform(core) == mPLATFORM_GB) {
		size_t needed = ((struct GB*) core->board)->sramSize + _GBSaveRTCSuffixSize(core);
		if (needed > savedataSize) {
			savedataSize = needed;
		}
	}
#endif
	savedata = anonymousMemoryMap(savedataSize);
	memset(savedata, 0xFF, savedataSize);

	const char* sysDir = 0;
	const char* biosName = 0;
	char biosPath[PATH_MAX];
	environCallback(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &sysDir);

#ifdef M_CORE_GBA
	if (core->platform(core) == mPLATFORM_GBA) {
		core->setPeripheral(core, mPERIPH_GBA_LUMINANCE, &lux);
		biosName = "gba_bios.bin";
	}
#endif

#ifdef M_CORE_GB
	if (core->platform(core) == mPLATFORM_GB) {
		memset(&cam, 0, sizeof(cam));
		cam.height = GBCAM_HEIGHT;
		cam.width = GBCAM_WIDTH;
		cam.caps = 1 << RETRO_CAMERA_BUFFER_RAW_FRAMEBUFFER;
		cam.frame_raw_framebuffer = _updateCamera;
		if (environCallback(RETRO_ENVIRONMENT_GET_CAMERA_INTERFACE, &cam)) {
			core->setPeripheral(core, mPERIPH_IMAGE_SOURCE, &imageSource);
		}

		const char* modelName = mCoreConfigGetValue(&core->config, "gb.model");
		struct GB* gb = core->board;

		if (modelName) {
			gb->model = GBNameToModel(modelName);
		} else {
			GBDetectModel(gb);
		}

		switch (gb->model) {
		case GB_MODEL_AGB:
		case GB_MODEL_CGB:
		case GB_MODEL_SCGB:
			biosName = "gbc_bios.bin";
			break;
		case GB_MODEL_SGB:
			biosName = "sgb_bios.bin";
			break;
		case GB_MODEL_DMG:
		default:
			biosName = "gb_bios.bin";
			break;
		}
	}
#endif

#ifdef ENABLE_VFS
	if (core->opts.useBios && sysDir && biosName) {
		snprintf(biosPath, sizeof(biosPath), "%s%s%s", sysDir, PATH_SEP, biosName);
		struct VFile* bios = VFileOpen(biosPath, O_RDONLY);
		if (bios) {
			core->loadBIOS(core, bios, 0);
		}
		// The BIOS name is derived from the detected model, so log the resolved
		// path either way to show which file the core actually looked for.
		if (logCallback) {
			logCallback(bios ? RETRO_LOG_INFO : RETRO_LOG_WARN, "BIOS %s: %s\n", bios ? "loaded" : "not found", biosPath);
		}
	}
#endif

	_gxaAttach(game->path);
	// After the BIOS: the shadows are built now and must run the same one.
	_realtimeBgmLoad();
	return true;
}

void retro_unload_game(void) {
	if (!core) {
		return;
	}
	RetroRewindConfigure(&rewindRing, 0);
	_linkEnd();
	_realtimeBgmUnload();
	_gxaDetach();
	mCoreConfigDeinit(&core->config);
	core->deinit(core);
	// deinit frees the core, so clear the pointer with the rest: the guard
	// above is what makes a second unload safe.
	core = NULL;
	mappedMemoryFree(data, dataSize);
	data = 0;
	mappedMemoryFree(savedata, savedataSize);
	savedata = 0;
}

size_t retro_serialize_size(void) {
	if (activeLink) {
		return 0;
	}
	if (deferredSetup) {
		_doDeferredSetup();
	}
	struct VFile* vfm = VFileMemChunk(NULL, 0);
	mCoreSaveStateNamed(core, vfm, SAVESTATE_SAVEDATA | SAVESTATE_RTC);
	size_t size = vfm->size(vfm);
	vfm->close(vfm);
	return size;
}

bool retro_serialize(void* data, size_t size) {
	if (activeLink) {
		return false;
	}
	if (deferredSetup) {
		_doDeferredSetup();
	}
	struct VFile* vfm = VFileMemChunk(NULL, 0);
	mCoreSaveStateNamed(core, vfm, SAVESTATE_SAVEDATA | SAVESTATE_RTC);
	if ((ssize_t) size > vfm->size(vfm)) {
		size = vfm->size(vfm);
	} else if ((ssize_t) size < vfm->size(vfm)) {
		vfm->close(vfm);
		return false;
	}
	vfm->seek(vfm, 0, SEEK_SET);
	vfm->read(vfm, data, size);
	vfm->close(vfm);
	return true;
}

bool retro_unserialize(const void* data, size_t size) {
	if (activeLink) {
		return false;
	}
	if (deferredSetup) {
		_doDeferredSetup();
	}
	struct VFile* vfm = VFileFromConstMemory(data, size);
	bool success = mCoreLoadStateNamed(core, vfm, SAVESTATE_RTC);
	vfm->close(vfm);
	if (success) {
		RetroRewindClear(&rewindRing);
		_realtimeBgmMainJumped();
	}
	return success;
}

/* Upper bound on one cheat line; the GBA parsers read at most 17 characters. */
#define MAX_CHEAT_LINE_LENGTH 64

/* GoGBA extension: see `retro_cheat_last_result` below. */
static int cheatLastAccepted = -1;

/* GoGBA extension: see `retro_cheat_last_produced` below. */
static int cheatLastProduced = -1;

void retro_cheat_reset(void) {
	if (!core) {
		return;
	}
	mCheatDeviceClear(core->cheatDevice(core));
	cheatLastAccepted = -1;
	cheatLastProduced = -1;
}

/* GoGBA extension: cheat parse feedback and explicit format selection.
 *
 * `retro_cheat_set` returns void, so a code mGBA's autodetect cannot parse
 * fails silently and the user only sees a cheat that does nothing. mGBA's
 * `mCheatAddLine` does return whether the line was understood, so the result
 * is recorded here and read back through `retro_cheat_last_result`.
 *
 * Autodetect also votes one line at a time, so a code whose lines look
 * ambiguous in isolation can be read as the wrong format.
 * `retro_cheat_set_typed` forwards an explicit `GBA_CHEAT_*` / `GB_CHEAT_*`
 * type so a user can override the guess.
 *
 * Both extras are named `retro_*` on purpose: `link.T` only exports that
 * prefix. They are additions, never changes to the standard entry points.
 */
static void _cheatSetWithType(const char* code, int type) {
	// Both cheat entry points land here; a cheat would desync a link.
	if (activeLink) {
		return;
	}
	// No core means the code was not accepted, which is what the frontend
	// should report rather than a silent success.
	if (!core) {
		cheatLastAccepted = 0;
		cheatLastProduced = 0;
		return;
	}
	struct mCheatDevice* device = core->cheatDevice(core);
	struct mCheatSet* cheatSet = NULL;
	if (mCheatSetsSize(&device->cheats)) {
		cheatSet = *mCheatSetsGetPointer(&device->cheats, 0);
	} else {
		cheatSet = device->createSet(device, NULL);
		mCheatAddSet(device, cheatSet);
	}
	bool anyLine = false;
	bool allAccepted = true;
	// The set accumulates, so what this code produced is the growth across it.
	const size_t cheatsBefore = mCheatListSize(&cheatSet->list);
	const size_t patchesBefore = mCheatPatchListSize(&cheatSet->romPatches);
// Convert the super wonky unportable libretro format to something normal.
#ifdef M_CORE_GBA
	if (core->platform(core) == mPLATFORM_GBA) {
		char realCode[MAX_CHEAT_LINE_LENGTH];
		while ((code = retroCheatNextLine(code, realCode, sizeof(realCode)))) {
			anyLine = true;
			if (!mCheatAddLine(cheatSet, realCode, type)) {
				allAccepted = false;
			}
		}
	}
#endif
#ifdef M_CORE_GB
	if (core->platform(core) == mPLATFORM_GB) {
		char realCode[] = "XXX-XXX-XXX";
		size_t len = strlen(code) + 1; // Include null terminator
		size_t i, pos;
		for (i = 0, pos = 0; i < len; ++i) {
			if (isspace((int) code[i]) || code[i] == '+') {
				realCode[pos] = '\0';
			} else {
				realCode[pos] = code[i];
			}

			if (pos == 11 || !realCode[pos]) {
				realCode[pos] = '\0';
				anyLine = true;
				if (!mCheatAddLine(cheatSet, realCode, type)) {
					allAccepted = false;
				}
				pos = 0;
				continue;
			}
			++pos;
		}
	}
#endif
	cheatLastAccepted = (anyLine && allAccepted) ? 1 : 0;
	cheatLastProduced = (int) ((mCheatListSize(&cheatSet->list) - cheatsBefore) +
	                          (mCheatPatchListSize(&cheatSet->romPatches) - patchesBefore));
	if (cheatSet->refresh) {
		cheatSet->refresh(cheatSet, device);
	}
}

void retro_cheat_set(unsigned index, bool enabled, const char* code) {
	UNUSED(index);
	UNUSED(enabled);
	_cheatSetWithType(code, 0);
}

/* GoGBA extension. Same as `retro_cheat_set`, but `type` is passed straight to
 * `mCheatAddLine` instead of 0 (autodetect). Pass a `GBA_CHEAT_*` value for a
 * GBA game or a `GB_CHEAT_*` value for a GB/GBC one; 0 is autodetect on both.
 */
RETRO_API void retro_cheat_set_typed(unsigned index, bool enabled, const char* code, int type) {
	UNUSED(index);
	UNUSED(enabled);
	_cheatSetWithType(code, type);
}

/* GoGBA extension. Result of the most recent cheat set call: 1 when every line
 * was parsed, 0 when at least one was rejected, -1 when no call has been made.
 */
RETRO_API int retro_cheat_last_result(void) {
	return cheatLastAccepted;
}

/* GoGBA extension. How many cheats and ROM patches the most recent cheat set
 * call added, or -1 when no call has been made.
 *
 * A GameShark v3 code seeds its decryption from the lines already in the set,
 * so half of one -- the master code on its own -- parses without producing
 * anything at all. That reads as success through `retro_cheat_last_result`,
 * and the frontend needs the difference to tell a user that a code is part of
 * a longer one rather than a code in its own right. Every standalone format
 * produces at least one entry.
 */
RETRO_API int retro_cheat_last_produced(void) {
	return cheatLastProduced;
}

unsigned retro_get_region(void) {
	return RETRO_REGION_NTSC; // TODO: This isn't strictly true
}

void retro_set_controller_port_device(unsigned port, unsigned device) {
	UNUSED(port);
	UNUSED(device);
}

bool retro_load_game_special(unsigned game_type, const struct retro_game_info* info, size_t num_info) {
	UNUSED(game_type);
	UNUSED(info);
	UNUSED(num_info);
	return false;
}

#ifdef M_CORE_GB
// Size of the MBC RTC state mGBA appends after the SRAM in the savedata buffer.
// Must mirror the mbcType dispatch in GBMBCInit (GB_MBC3_RTC / GB_HuC3 / GB_TAMA5),
// and the corresponding *SaveBuffer structs, so the reported size matches the bytes
// actually written by _GBMBCAppendSaveSuffix.
static size_t _GBSaveRTCSuffixSize(struct mCore* core) {
	if (core->platform(core) != mPLATFORM_GB) {
		return 0;
	}
	switch (((struct GB*) core->board)->memory.mbcType) {
	case GB_MBC3_RTC:
		return sizeof(struct GBMBCRTCSaveBuffer);
	case GB_HuC3:
		return sizeof(struct GBMBCHuC3SaveBuffer);
	case GB_TAMA5:
		return sizeof(struct GBMBCTAMA5SaveBuffer);
	default:
		return 0;
	}
}
#else
static size_t _GBSaveRTCSuffixSize(struct mCore* core) {
	UNUSED(core);
	return 0;
}
#endif

static size_t _saveRamSize(struct mCore* c) {
	switch (c->platform(c)) {
#ifdef M_CORE_GBA
	case mPLATFORM_GBA:
		switch (((struct GBA*) c->board)->memory.savedata.type) {
		case GBA_SAVEDATA_AUTODETECT:
			return savedataSize;
		default:
			return GBASavedataSize(&((struct GBA*) c->board)->memory.savedata);
		}
#endif
#ifdef M_CORE_GB
	case mPLATFORM_GB:
		// mGBA appends MBC RTC state directly after the SRAM in the savedata
		// buffer (see _GBMBCAppendSaveSuffix). Report that trailing region as
		// part of SAVE_RAM so frontends that only persist SAVE_RAM (e.g. go_gba)
		// write it to disk; otherwise the RTC is silently truncated and games
		// like Pokémon Crystal/Prism lose the clock on every reload.
		return ((struct GB*) c->board)->sramSize + _GBSaveRTCSuffixSize(c);
#endif
	default:
		return 0;
	}
}

void* retro_get_memory_data(unsigned id) {
	switch (id) {
	case RETRO_MEMORY_SAVE_RAM:
		return savedata;
	case RETRO_MEMORY_RTC:
		switch (core->platform(core)) {
#ifdef M_CORE_GB
		case mPLATFORM_GB:
			if (_GBSaveRTCSuffixSize(core)) {
				return &((uint8_t*) savedata)[((struct GB*) core->board)->sramSize];
			}
			break;
#endif
		default:
			break;
		}
		break;
	case RETRO_MEMORY_SYSTEM_RAM:
		switch (core->platform(core)) {
#ifdef M_CORE_GB
		case mPLATFORM_GB:
			return ((struct GB*)core->board)->memory.wram;
#endif
#ifdef M_CORE_GBA
		case mPLATFORM_GBA:
			return ((struct GBA*)core->board)->memory.wram;
#endif
		default:
			break;
		}
		break;
	case RETRO_MEMORY_VIDEO_RAM:
		switch (core->platform(core)) {
#ifdef M_CORE_GB
		case mPLATFORM_GB:
			return ((struct GB*)core->board)->video.renderer->vram;
#endif
#ifdef M_CORE_GBA
		case mPLATFORM_GBA:
			return ((struct GBA*)core->board)->video.renderer->vram;
#endif
		default:
			break;
		}
		break;
	default:
		break;
	}
	return NULL;
}

size_t retro_get_memory_size(unsigned id) {
	switch (id) {
	case RETRO_MEMORY_SAVE_RAM:
		return _saveRamSize(core);
	case RETRO_MEMORY_RTC:
#ifdef M_CORE_GB
		return _GBSaveRTCSuffixSize(core);
#else
		break;
#endif
	case RETRO_MEMORY_SYSTEM_RAM:
		return GB_SIZE_WORKING_RAM;
	case RETRO_MEMORY_VIDEO_RAM:
		return GBA_SIZE_VRAM;
	default:
		break;
	}
	return 0;
}

void GBARetroLog(struct mLogger* logger, int category, enum mLogLevel level, const char* format, va_list args) {
	UNUSED(logger);
	if (!logCallback) {
		return;
	}

	enum retro_log_level retroLevel = RETRO_LOG_INFO;
	switch (level) {
	case mLOG_ERROR:
	case mLOG_FATAL:
    case mLOG_ALL:
		retroLevel = RETRO_LOG_ERROR;
		break;
	case mLOG_WARN:
		retroLevel = RETRO_LOG_WARN;
		break;
	case mLOG_INFO:
		retroLevel = RETRO_LOG_INFO;
		break;
	case mLOG_GAME_ERROR:
	case mLOG_STUB:
	case mLOG_DEBUG:
#ifdef NDEBUG
		return;
#else
		retroLevel = RETRO_LOG_DEBUG;
		break;
#endif
	}
#ifdef NDEBUG
	static int biosCat = -1;
	if (biosCat < 0) {
		biosCat = mLogCategoryById("gba.bios");
	}

	if (category == biosCat) {
		return;
	}
#endif
	char message[128];
	vsnprintf(message, sizeof(message), format, args);
	logCallback(retroLevel, "%s: %s\n", mLogCategoryName(category), message);
}

/* Used only for GB/GBC content */
static void _postAudioBuffer(struct mAVStream* stream, struct mAudioBuffer* buffer) {
	UNUSED(stream);
	if (realtimeBgm) {
		// Sent at the end of the frame, once the realtime BGM had its say.
		int16_t chunk[GB_SAMPLES * 2];
		size_t n;
		while ((n = mAudioBufferRead(buffer, chunk, GB_SAMPLES)) > 0) {
			mAudioBufferWrite(&gbFrameAudio, chunk, n);
		}
		return;
	}
	if (gxa) {
		buffer = _gxaMixInto(buffer);
	}
	int produced = mAudioBufferRead(buffer, audioSampleBuffer, GB_SAMPLES);
	if (produced > 0) {
		if (audioLowPassEnabled) {
			_audioLowPassFilter(audioSampleBuffer, produced);
		}
		audioCallback(audioSampleBuffer, (size_t)produced);
	}
}

static void _audioRateChanged(struct mAVStream* stream, unsigned rate) {
	UNUSED(stream);
	/* For GBA content, audio is resampled
	 * to a fixed output rate so internal
	 * rate changes do not require frontend
	 * notification */
#ifdef M_CORE_GBA
	if (core->platform(core) != mPLATFORM_GBA) {
#endif
		updateAudioRate = true;
#ifdef M_CORE_GBA
	}
#endif
}

static void _setRumble(struct mRumbleIntegrator* rumble, float level) {
	UNUSED(rumble);
	if (!rumbleInitDone) {
		_initRumble();
	}
	if (!rumbleCallback) {
		return;
	}

	rumbleCallback(0, RETRO_RUMBLE_STRONG, level * 0xFFFF);
	rumbleCallback(0, RETRO_RUMBLE_WEAK, level * 0xFFFF);
}

static void _updateLux(struct GBALuminanceSource* lux) {
	UNUSED(lux);
	struct retro_variable var = {
		.key = "mgba_solar_sensor_level",
		.value = 0
	};
	bool luxVarUpdated = envVarsUpdated;

	if (luxVarUpdated && (!environCallback(RETRO_ENVIRONMENT_GET_VARIABLE, &var) || !var.value)) {
		luxVarUpdated = false;
	}

	if (luxVarUpdated) {
		luxSensorUsed = strcmp(var.value, "sensor") == 0;
	}

	if (luxSensorUsed) {
		_initSensors();
		float fLux = luxSensorEnabled ? sensorGetCallback(0, RETRO_SENSOR_ILLUMINANCE) : 0.0f;
		luxLevel = cbrtf(fLux) * 8;
	} else {
		if (luxVarUpdated) {
			char* end;
			int newLuxLevelIndex = strtol(var.value, &end, 10);

			if (!*end) {
				if (newLuxLevelIndex > 10) {
					luxLevelIndex = 10;
				} else if (newLuxLevelIndex < 0) {
					luxLevelIndex = 0;
				} else {
					luxLevelIndex = newLuxLevelIndex;
				}
			}
		}

		luxLevel = 0x16;
		if (luxLevelIndex > 0) {
			luxLevel += GBA_LUX_LEVELS[luxLevelIndex - 1];
		}
	}

	envVarsUpdated = false;
}

static uint8_t _readLux(struct GBALuminanceSource* lux) {
	UNUSED(lux);
	return 0xFF - luxLevel;
}

static void _updateCamera(const uint32_t* buffer, unsigned width, unsigned height, size_t pitch) {
	// The buffer is sized from the pitch, not the width, and the memcpy below writes
	// `pitch` bytes per row. pitch is an independent parameter of the camera callback,
	// so it must be part of the reallocation test as well; otherwise a frame with the
	// same width/height but a larger pitch reuses a buffer whose rows are too short.
	unsigned reqPitch = pitch / sizeof(*buffer);
	if (!camData || width > camWidth || height > camHeight || reqPitch > camStride) {
		if (camData) {
			free(camData);
			camData = NULL;
		}
		unsigned bufPitch = reqPitch;
		unsigned bufHeight = height;
		if (imcapWidth > bufPitch) {
			bufPitch = imcapWidth;
		}
		if (imcapHeight > bufHeight) {
			bufHeight = imcapHeight;
		}
		camData = malloc(sizeof(*buffer) * bufHeight * bufPitch);
		memset(camData, 0xFF, sizeof(*buffer) * bufHeight * bufPitch);
		camWidth = width;
		camHeight = bufHeight;
		camStride = bufPitch;
	}
	size_t i;
	for (i = 0; i < height; ++i) {
		memcpy(&camData[camStride * i], &buffer[pitch * i / sizeof(*buffer)], pitch);
	}
}

static void _startImage(struct mImageSource* image, unsigned w, unsigned h, int colorFormats) {
	UNUSED(image);
	UNUSED(colorFormats);

	if (camData) {
		free(camData);
	}
	camData = NULL;
	imcapWidth = w;
	imcapHeight = h;
	cam.start();
}

static void _stopImage(struct mImageSource* image) {
	UNUSED(image);
	cam.stop();
}

static void _requestImage(struct mImageSource* image, const void** buffer, size_t* stride, enum mColorFormat* colorFormat) {
	UNUSED(image);
	if (!camData) {
		cam.start();
		*buffer = NULL;
		return;
	}
	size_t offset = 0;
	if (imcapWidth < camWidth) {
		offset += (camWidth - imcapWidth) / 2;
	}
	if (imcapHeight < camHeight) {
		offset += (camHeight - imcapHeight) / 2 * camStride;
	}

	*buffer = &camData[offset];
	*stride = camStride;
	*colorFormat = mCOLOR_XRGB8;
}

static void _updateRotation(struct mRotationSource* source) {
	UNUSED(source);
	tiltX = 0;
	tiltY = 0;
	gyroZ = 0;
	_initSensors();
	if (tiltEnabled) {
		// GoGBA sends m/s^2, RetroArch g. Upstream's 3e8 per g suits MBC7 (143 steps, the
		// cartridge gives about 112) but is weak on GBA; 4.8e8 is 115 steps, as Pizza Boy.
		float scale = (core->platform(core) == mPLATFORM_GB ? 3e8f : 4.8e8f) / 9.80665f;
		tiltX = sensorGetCallback(0, RETRO_SENSOR_ACCELEROMETER_X) * scale;
		tiltY = sensorGetCallback(0, RETRO_SENSOR_ACCELEROMETER_Y) * -scale;
	}
	if (gyroEnabled) {
		// 61 steps per rad/s, as Pizza Boy's default; upstream's 5.5e8 is far too sensitive
		gyroZ = sensorGetCallback(0, RETRO_SENSOR_GYROSCOPE_Z) * -1.28e8f;
	}
}

static int32_t _readTiltX(struct mRotationSource* source) {
	UNUSED(source);
	return tiltX;
}

static int32_t _readTiltY(struct mRotationSource* source) {
	UNUSED(source);
	return tiltY;
}

static int32_t _readGyroZ(struct mRotationSource* source) {
	UNUSED(source);
	return gyroZ;
}

// Remote players' buffers; free only once their cores are gone.
static void _freeLinkBuffers(void) {
	unsigned i;
	for (i = 0; i < RETRO_LINK_MAX_PLAYERS; ++i) {
		if (linkSaves[i]) {
			mappedMemoryFree(linkSaves[i], savedataSize);
			linkSaves[i] = NULL;
		}
		if (linkRoms[i]) {
			mappedMemoryFree(linkRoms[i], linkRomSizes[i]);
			linkRoms[i] = NULL;
		}
	}
}

// The core the player sees and hears: the viewed one while linked.
static struct mCore* _outputCore(void) {
	return activeLink ? RetroLinkViewCore(activeLink) : core;
}

// Sound and rumble go with the picture.
static void _moveOutput(struct mCore* from, struct mCore* to) {
	if (from == to) {
		return;
	}
	from->setAVStream(from, NULL);
	from->setPeripheral(from, mPERIPH_RUMBLE, NULL);
	to->setAVStream(to, &stream);
	to->setPeripheral(to, mPERIPH_RUMBLE, &rumble);
#ifdef M_CORE_GB
	if (to->platform(to) == mPLATFORM_GB) {
		to->setAudioBufferSize(to, GB_SAMPLES);
	}
#endif
}

static void _setupLocalCore(void) {
	core->setAVStream(core, &stream);
	core->setPeripheral(core, mPERIPH_RUMBLE, &rumble);
#ifdef M_CORE_GB
	if (core->platform(core) == mPLATFORM_GB) {
		core->setAudioBufferSize(core, GB_SAMPLES);
	}
#endif
	_setupMaps(core);
}

RETRO_API bool retro_link_begin(unsigned players, unsigned localPlayer,
                                      const struct retro_link_player* info, int64_t rtcEpochMs) {
	if (!core || activeLink || !info || players < 2 || players > RETRO_LINK_MAX_PLAYERS || localPlayer >= players) {
		return false;
	}
	if (deferredSetup) {
		_doDeferredSetup();
	}
	struct RetroLinkCart carts[RETRO_LINK_MAX_PLAYERS];
	unsigned i;
	// ROMs first: an unreadable one must fail before any save is touched.
	for (i = 0; i < players; ++i) {
		carts[i].rom = data;
		carts[i].romSize = dataSize;
		if (info[i].rom_path) {
			if (!_readRom(info[i].rom_path, &linkRoms[i], &linkRomSizes[i])) {
				_freeLinkBuffers();
				return false;
			}
			carts[i].rom = linkRoms[i];
			carts[i].romSize = linkRomSizes[i];
		}
	}
	for (i = 0; i < players; ++i) {
		void* buffer = i == localPlayer ? savedata : (linkSaves[i] = anonymousMemoryMap(savedataSize));
		if (info[i].save != buffer) {
			memset(buffer, 0xFF, savedataSize);
			if (info[i].save) {
				memcpy(buffer, info[i].save, info[i].save_size < savedataSize ? info[i].save_size : savedataSize);
			}
		}
		carts[i].save = buffer;
		carts[i].saveSize = savedataSize;
	}
	struct RetroLink* created = RetroLinkCreate(core->platform(core), carts, players, localPlayer, rtcEpochMs,
	                                            outputBuffer, VIDEO_WIDTH_MAX);
	if (!created) {
		_freeLinkBuffers();
		return false;
	}
	// The single-player machine is replaced by the local player's linked one;
	// `savedata` stays the SAVE_RAM buffer the frontend holds.
	_realtimeBgmUnload();
	_gxaSuspend();
	mCoreConfigDeinit(&core->config);
	core->deinit(core);
	activeLink = created;
	core = RetroLinkLocalCore(activeLink);
	_setupLocalCore();
#ifdef M_CORE_GB
	_updateGbPal();
#endif
	// The snapshots belong to the machine that was just replaced.
	RetroRewindClear(&rewindRing);
	return true;
}

RETRO_API void retro_link_set_input(const uint16_t* joypadMasks) {
	if (activeLink && joypadMasks) {
		RetroLinkSetInput(activeLink, joypadMasks);
	}
}

RETRO_API uint32_t retro_link_checksum(void) {
	return activeLink ? RetroLinkChecksum(activeLink) : 0;
}

RETRO_API void retro_link_set_view(unsigned player) {
	if (!activeLink) {
		return;
	}
	struct mCore* from = RetroLinkViewCore(activeLink);
	if (RetroLinkSetView(activeLink, player)) {
		_moveOutput(from, RetroLinkViewCore(activeLink));
	}
}

RETRO_API const void* retro_link_save(unsigned player, size_t* size) {
	struct mCore* c = activeLink ? RetroLinkCore(activeLink, player) : NULL;
	if (!c || !size) {
		return NULL;
	}
	*size = _saveRamSize(c);
	return c == core ? savedata : linkSaves[player];
}

RETRO_API uint64_t retro_link_core_id(void) {
	return RETRO_LINK_CORE_ID;
}

static void _linkEnd(void) {
	if (!activeLink) {
		return;
	}
	// `core` is the local core for the whole session; give it the output back
	// while the viewed one still exists.
	_moveOutput(RetroLinkViewCore(activeLink), core);
	core = RetroLinkEnd(activeLink);
	activeLink = NULL;
	core->setPeripheral(core, mPERIPH_ROTATION, &rotation);
#ifdef M_CORE_GBA
	if (core->platform(core) == mPLATFORM_GBA) {
		core->setPeripheral(core, mPERIPH_GBA_LUMINANCE, &lux);
	}
#endif
	_freeLinkBuffers();
	_gxaResume();
}

RETRO_API void retro_link_end(void) {
	if (!activeLink) {
		return;
	}
	_linkEnd();
	// A new local core: find its driver again.
	_realtimeBgmLoad();
}

/* GoGBA extension: see libretro_rewind.h. */
RETRO_API void retro_rewind_configure(unsigned seconds) {
	RetroRewindConfigure(&rewindRing, seconds);
}

RETRO_API unsigned retro_rewind_step(unsigned seconds) {
	if (!core || activeLink) {
		return 0;
	}
	unsigned stepped = RetroRewindStep(&rewindRing, core, seconds);
	if (stepped) {
		_realtimeBgmMainJumped();
	}
	return stepped;
}

/* GoGBA extension: see libretro_bgm.h. */
RETRO_API int retro_bgm_status(void) {
	return atomic_load(&bgmStatus);
}

RETRO_API void retro_bgm_set_speed(double speed, bool enabled) {
	if (realtimeBgm) {
		RealtimeBgmSetSpeed(realtimeBgm, speed, enabled);
		_realtimeBgmStatus();
	}
	gxaLane = enabled && speed > 1;   // the ROM's MUSIC channels keep 1x too (GXA 1.2)
	gxaLaneDue = 0;
	if (gxa) {
		GXASetLane(gxa, gxaLane);
	}
}

RETRO_API void retro_bgm_run(unsigned frames) {
	if (realtimeBgm) {
		RealtimeBgmRun(realtimeBgm, frames);
		_realtimeBgmStatus();
	}
	if (gxa && GXALaneActive(gxa)) {
		// at the output rate, as the m4a lane
		gxaLaneDue += frames * (double) _gxaOutRate() * core->frameCycles(core) / core->frequency(core);
		unsigned n = (unsigned) gxaLaneDue;
		gxaLaneDue -= n;
		GXAProduceLane(gxa, n, _gxaOutRate());
	}
}

RETRO_API size_t retro_bgm_read(int16_t* out, size_t max_frames) {
	// Both lanes hand over a few frames more or less per call, a silent one too: mix only the frames both
	// have, the rest waits (padding the shorter with zeros crackled: Langrisser II's FM with its music pack)
	bool stream = realtimeBgm && RealtimeBgmActive(realtimeBgm);
	if (stream && gxa && GXALaneActive(gxa) && GXALaneAvailable(gxa) < max_frames) {
		max_frames = GXALaneAvailable(gxa);
	}
	size_t n = realtimeBgm ? RealtimeBgmRead(realtimeBgm, out, max_frames) : 0;
	if (!gxa) {
		return n;
	}
	// the m4a music is the game's own sound: GAMEVOL and DUCK apply
	int32_t target = GXAGameGain(gxa), gain = 0;
	size_t i;
	for (i = 0; i < n * 2; ++i) {
		if (!(i & 1)) {
			gain = _glide(&gxaBgmGlide, target);
		}
		out[i] = (int16_t) ((int64_t) out[i] * gain / 65536);
	}
	// the MUSIC channels at 1x (GXA 1.2), on top of it or alone
	int16_t x[1024 * 2];
	int32_t vol = (int32_t) (gxaVolume * 256);
	size_t done = 0, got;
	size_t want = stream ? n : max_frames;
	while (done < want && (got = GXAReadLane(gxa, x, want - done < 1024 ? want - done : 1024)) > 0) {
		for (i = 0; i < got * 2; ++i) {
			int32_t v = (done * 2 + i < n * 2 ? out[done * 2 + i] : 0) + x[i] * vol / 256;
			out[done * 2 + i] = v > 32767 ? 32767 : v < -32768 ? -32768 : v;
		}
		done += got;
	}
	return done > n ? done : n;
}

RETRO_API bool retro_bgm_active(void) {
	return (realtimeBgm && RealtimeBgmActive(realtimeBgm)) || (gxa && GXALaneActive(gxa));
}

/* GXA: see libretro_gxa.h. */
// Opens and matches a pack: its status, *out set on OK and HEADER_ONLY.
static int _gxaOpen(const char* path, struct GXAPack** out) {
	*out = NULL;
	if (!core || !gxa) {
		return RETRO_GXA_NOT_GBA;
	}
	struct GXAPack* pack = GXAPackOpen(path ? VFileOpen(path, O_RDONLY) : NULL);
	if (!pack) {
		return RETRO_GXA_BAD_PACK;
	}
	const void* rom;
	size_t romSize;
	if (core->platform(core) == mPLATFORM_GB) {
		rom = data;
		romSize = dataSize;
	} else {
		struct GBA* gba = core->board;
		rom = gba->memory.rom;
		romSize = gba->pristineRomSize;   // memory.romSize counts the padding
	}
	enum GXAMatch match = GXAPackMatch(pack, rom, romSize);
	if (match == GXA_MATCH_NONE) {
		GXAPackClose(pack);
		return RETRO_GXA_NO_MATCH;
	}
	*out = pack;
	return match == GXA_MATCH_HEADER ? RETRO_GXA_HEADER_ONLY : RETRO_GXA_OK;
}

RETRO_API int retro_gxa_load(const char* path) {
	if (gxa) {
		GXASetPack(gxa, NULL);
	}
	struct GXAPack* pack;
	gxaStatus = _gxaOpen(path, &pack);
	if (pack) {
		GXASetPack(gxa, pack);
	}
	return gxaStatus;
}

RETRO_API int retro_gxa_add(const char* path) {
	struct GXAPack* pack;
	int status = _gxaOpen(path, &pack);
	if (pack && !GXAAddPack(gxa, pack)) {
		GXAPackClose(pack);
		status = RETRO_GXA_OVERLAP;
	}
	if (status != RETRO_GXA_OVERLAP && pack && GXAPackCount(gxa) == 1) {
		gxaStatus = status;   // the first pack's, as retro_gxa_load's
	}
	return status;
}

RETRO_API void retro_gxa_unload(void) {
	if (gxa) {
		GXASetPack(gxa, NULL);
	}
	gxaStatus = RETRO_GXA_NONE;
}

RETRO_API void retro_gxa_set_audible(bool audible) {
	gxaAudible = audible;
	if (gxa) {
		GXASetAudible(gxa, audible);
	}
}

RETRO_API void retro_gxa_set_volume(float volume) {
	gxaVolume = volume < 0 ? 0 : volume > 1 ? 1 : volume;
}

RETRO_API int retro_gxa_status(void) {
	return gxaStatus;
}

RETRO_API bool retro_gxa_pack_info(char* title, size_t titleSize, char* version, size_t versionSize) {
	struct GXAPack* pack = gxa ? GXAGetPack(gxa) : NULL;
	if (!pack) {
		return false;
	}
	if (title && titleSize) {
		strlcpy(title, GXAPackTitle(pack), titleSize);
	}
	if (version && versionSize) {
		strlcpy(version, GXAPackVersion(pack), versionSize);
	}
	return true;
}
