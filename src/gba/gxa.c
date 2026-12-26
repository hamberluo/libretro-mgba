/* Copyright (c) 2013-2026 Jeffrey Pfau
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#include <mgba/internal/gba/gxa.h>

#include <mgba/core/serialize.h>

#define STB_VORBIS_NO_STDIO
#define STB_VORBIS_NO_PUSHDATA_API
#include "third-party/stb/stb_vorbis.c"

enum {
	REG_ID0 = 0x00,
	REG_ID1 = 0x02,
	REG_HANDSHAKE = 0x04,
	REG_VERSION = 0x06,
	REG_STATUS = 0x08,
	REG_GAMEVOL = 0x0A,
	REG_DUCK = 0x0C,
	REG_HAS = 0x0E,       // since 1.2
	REG_CHANNEL0 = 0x10,
	REG_PACKVER = 0x50,   // 16 bytes of the manifest's version, since 1.1
	REG_MUSIC = 0x60,     // the channels kept at 1x under fast-forward, since 1.2
	PACKVER_LEN = 16,
};

enum {
	CH_TRACK = 0x0,
	CH_CTRL = 0x2,
	CH_VOL = 0x4,
	CH_FADE = 0x6,
	CH_STATE = 0x8,
	CH_POS_LO = 0xC,
	CH_POS_HI = 0xE,
};

enum {
	CTRL_PLAY = 1,
	CTRL_LOOP = 2,
	CTRL_STOP = 3,
	CTRL_PAUSE = 4,
	CTRL_RESUME = 5,
};

enum {
	STATE_PLAYING = 1,
	STATE_PAUSED = 2,
	STATE_ENDED = 4,
	STATE_MISSING = 8,
	STATE_ERROR = 16,
};

#define GXA_ID 0x5847
#define GXA_ID1 0x3141
#define GXA_VERSION 0x0103
#define GXA_UNITY 256
#define GXA_CACHE 1024   // decoded source frames per channel
#define GXA_RING 8192    // rendered output frames

struct GXAChannel {
	uint16_t track;
	uint16_t vol;
	uint16_t fade;
	uint16_t state;
	bool loop;
	stb_vorbis* dec;
	unsigned srcRate;
	int srcChannels;
	int32_t loopFrame;
	float gain;
	int64_t total;      // source frames
	double pos;         // source frame being played
	double elapsedMs;   // since the play: POS
	float cur;          // volume now (0-1), ramping to target over fadeLeftMs
	float target;
	double fadeLeftMs;
	int16_t cache[GXA_CACHE * 2];
	int64_t cacheStart;
	int cacheLen;
};

struct GXARing {
	int16_t buf[GXA_RING * 2];
	size_t quiet;   // the newest frames that are silence
	size_t read;
	size_t count;
};

struct GXA {
	struct GXAPack* packs[GXA_PACKS];
	size_t nPacks;
	uint16_t has;
	uint16_t handshake;
	uint16_t gamevol;
	uint16_t duck;
	bool audible;
	uint16_t music;
	bool lane;   // fast-forward: the music channels run on the frontend's clock (GXAProduceLane), not the game's
	struct GXAChannel ch[GXA_CHANNELS];
	struct GXARing ring;
	struct GXARing laneRing;
};

static void _close(struct GXAChannel* c) {
	if (c->dec) {
		stb_vorbis_close(c->dec);
		c->dec = NULL;
	}
}

static void _stop(struct GXAChannel* c, uint16_t state) {
	_close(c);
	c->state = state;
}

// Opens c->track's decoder; on failure sets the channel's state and returns false.
static bool _open(struct GXA* gxa, struct GXAChannel* c) {
	const void* data;
	size_t size;
	int32_t loopFrame;
	float gainDb;
	size_t p = 0;
	while (p < gxa->nPacks && !GXAPackTrack(gxa->packs[p], c->track, &data, &size, &loopFrame, &gainDb)) {
		++p;
	}
	if (p == gxa->nPacks) {
		c->state = STATE_MISSING | STATE_ENDED;
		return false;
	}
	int err = 0;
	c->dec = stb_vorbis_open_memory(data, (int) size, &err, NULL);
	if (!c->dec) {
		c->state = STATE_ERROR | STATE_ENDED;
		return false;
	}
	stb_vorbis_info info = stb_vorbis_get_info(c->dec);
	c->srcRate = info.sample_rate;
	c->srcChannels = info.channels;
	c->total = stb_vorbis_stream_length_in_samples(c->dec);
	c->loopFrame = loopFrame > 0 && loopFrame < c->total ? loopFrame : 0;
	c->gain = powf(10.f, gainDb / 20.f);
	c->cacheLen = 0;
	if (!c->total || !c->srcRate) {
		_stop(c, STATE_ERROR | STATE_ENDED);
		return false;
	}
	return true;
}

static void _play(struct GXA* gxa, struct GXAChannel* c, bool loop) {
	_close(c);
	c->elapsedMs = 0;
	c->pos = 0;
	c->loop = loop;
	if (!_open(gxa, c)) {
		return;
	}
	c->cur = c->target = c->vol / (float) GXA_UNITY;
	c->fadeLeftMs = 0;
	c->state = STATE_PLAYING;
}

static void _reset(struct GXA* gxa) {
	size_t i;
	for (i = 0; i < GXA_CHANNELS; ++i) {
		_close(&gxa->ch[i]);
		memset(&gxa->ch[i], 0, sizeof(gxa->ch[i]));
		gxa->ch[i].vol = GXA_UNITY;
	}
	gxa->gamevol = GXA_UNITY;
	gxa->duck = GXA_UNITY;
	gxa->handshake = 0;
	gxa->has = 0;
	gxa->music = 0;
	gxa->ring.read = gxa->ring.count = 0;
	gxa->laneRing.read = gxa->laneRing.count = 0;
}

struct GXA* GXACreate(void) {
	struct GXA* gxa = calloc(1, sizeof(*gxa));
	gxa->audible = true;
	_reset(gxa);
	return gxa;
}

void GXADestroy(struct GXA* gxa) {
	if (!gxa) {
		return;
	}
	size_t i;
	for (i = 0; i < GXA_CHANNELS; ++i) {
		_close(&gxa->ch[i]);
	}
	GXASetPack(gxa, NULL);
	free(gxa);
}

static void _endAll(struct GXA* gxa) {
	size_t i;
	for (i = 0; i < GXA_CHANNELS; ++i) {
		if (gxa->ch[i].state & (STATE_PLAYING | STATE_PAUSED)) {
			_stop(&gxa->ch[i], STATE_ENDED);
		}
	}
}

void GXASetPack(struct GXA* gxa, struct GXAPack* pack) {
	_endAll(gxa);
	size_t i;
	for (i = 0; i < gxa->nPacks; ++i) {
		if (gxa->packs[i] != pack) {
			GXAPackClose(gxa->packs[i]);
		}
	}
	gxa->packs[0] = pack;
	gxa->nPacks = pack ? 1 : 0;
}

bool GXAAddPack(struct GXA* gxa, struct GXAPack* pack) {
	if (!pack || gxa->nPacks == GXA_PACKS) {
		return false;
	}
	size_t i;
	for (i = 0; i < gxa->nPacks; ++i) {
		if (GXAPackOverlaps(gxa->packs[i], pack)) {
			return false;
		}
	}
	_endAll(gxa);
	gxa->packs[gxa->nPacks++] = pack;
	return true;
}

struct GXAPack* GXAGetPack(const struct GXA* gxa) {
	return gxa->nPacks ? gxa->packs[0] : NULL;
}

size_t GXAPackCount(const struct GXA* gxa) {
	return gxa->nPacks;
}

struct GXAPack* GXAGetPackAt(const struct GXA* gxa, size_t i) {
	return i < gxa->nPacks ? gxa->packs[i] : NULL;
}

// The pack holding id, NULL when none does.
static struct GXAPack* _holder(const struct GXA* gxa, uint16_t id) {
	const void* data;
	size_t size;
	int32_t loop;
	float gain;
	size_t i;
	for (i = 0; i < gxa->nPacks; ++i) {
		if (GXAPackTrack(gxa->packs[i], id, &data, &size, &loop, &gain)) {
			return gxa->packs[i];
		}
	}
	return NULL;
}

// The packs' ids xored: one pack's id is its own (states of 1.1 still match).
static void _packsId(const struct GXA* gxa, uint8_t out[20]) {
	memset(out, 0, 20);
	size_t i, k;
	for (i = 0; i < gxa->nPacks; ++i) {
		uint8_t id[20];
		GXAPackId(gxa->packs[i], id);
		for (k = 0; k < 20; ++k) {
			out[k] ^= id[k];
		}
	}
}

static uint32_t _posMs(const struct GXAChannel* c) {
	return (uint32_t) (c->elapsedMs + 0.5);
}

uint16_t GXARead16(struct GXA* gxa, uint32_t offset) {
	switch (offset) {
	case REG_ID0:
		return GXA_ID;
	case REG_ID1:
		return GXA_ID1;
	case REG_HANDSHAKE:
		return gxa->handshake ^ GXA_ID;
	case REG_VERSION:
		return GXA_VERSION;
	case REG_STATUS:
		return (gxa->nPacks ? 1 : 0) | (GXA_CHANNELS << 8);
	case REG_GAMEVOL:
		return gxa->gamevol;
	case REG_DUCK:
		return gxa->duck;
	case REG_HAS:
		return _holder(gxa, gxa->has) ? 1 : 0;
	case REG_MUSIC:
		return gxa->music;
	}
	if (offset >= REG_PACKVER && offset < REG_PACKVER + PACKVER_LEN) {
		const struct GXAPack* pack = _holder(gxa, gxa->has);
		if (!pack) {
			pack = GXAGetPack(gxa);
		}
		const char* v = pack ? GXAPackVersion(pack) : "";
		size_t i = offset - REG_PACKVER, n = strnlen(v, PACKVER_LEN);
		return (i < n ? (uint8_t) v[i] : 0) | (i + 1 < n ? (uint8_t) v[i + 1] : 0) << 8;
	}
	if (offset < REG_CHANNEL0 || offset >= REG_CHANNEL0 + 0x10 * GXA_CHANNELS) {
		return 0;   // 0x62-0x7F reserved
	}
	struct GXAChannel* c = &gxa->ch[(offset - REG_CHANNEL0) >> 4];
	switch (offset & 0xF) {
	case CH_TRACK:
		return c->track;
	case CH_VOL:
		return c->vol;
	case CH_FADE:
		return c->fade;
	case CH_STATE:
		return c->state;
	case CH_POS_LO:
		return _posMs(c);
	case CH_POS_HI:
		return _posMs(c) >> 16;
	}
	return 0;
}

static uint16_t _q8(uint16_t value) {
	return value > GXA_UNITY ? GXA_UNITY : value;
}

void GXAWrite16(struct GXA* gxa, uint32_t offset, uint16_t value) {
	switch (offset) {
	case REG_HANDSHAKE:
		gxa->handshake = value;
		return;
	case REG_GAMEVOL:
		gxa->gamevol = _q8(value);
		return;
	case REG_DUCK:
		gxa->duck = _q8(value);
		return;
	case REG_HAS:
		gxa->has = value;
		return;
	case REG_MUSIC:
		gxa->music = value & ((1 << GXA_CHANNELS) - 1);
		return;
	}
	if (offset < REG_CHANNEL0 || offset >= REG_CHANNEL0 + 0x10 * GXA_CHANNELS) {
		return;
	}
	struct GXAChannel* c = &gxa->ch[(offset - REG_CHANNEL0) >> 4];
	switch (offset & 0xF) {
	case CH_TRACK:
		c->track = value;
		break;
	case CH_VOL:
		c->vol = _q8(value);
		c->target = c->vol / (float) GXA_UNITY;
		c->fadeLeftMs = c->fade;
		if (!c->fade) {
			c->cur = c->target;
		}
		break;
	case CH_FADE:
		c->fade = value;
		break;
	case CH_CTRL:
		switch (value) {
		case CTRL_PLAY:
		case CTRL_LOOP:
			_play(gxa, c, value == CTRL_LOOP);
			break;
		case CTRL_STOP:
			_stop(c, 0);
			break;
		case CTRL_PAUSE:
			if (c->state & STATE_PLAYING) {
				c->state = (c->state & ~STATE_PLAYING) | STATE_PAUSED;
			}
			break;
		case CTRL_RESUME:
			if (c->state & STATE_PAUSED) {
				c->state = (c->state & ~STATE_PAUSED) | STATE_PLAYING;
			}
			break;
		}
		break;
	}
}

int32_t GXAGameGain(const struct GXA* gxa) {
	size_t i;
	for (i = 0; i < GXA_CHANNELS; ++i) {
		if (gxa->ch[i].state & STATE_PLAYING) {
			return gxa->gamevol * gxa->duck / GXA_UNITY;
		}
	}
	return gxa->gamevol;
}

// The stereo frame at source frame idx, decoding (or seeking) when it is not cached.
static const int16_t* _frame(struct GXAChannel* c, int64_t idx) {
	static const int16_t silence[2];
	if (idx < c->cacheStart || idx >= c->cacheStart + c->cacheLen) {
		if (idx != c->cacheStart + c->cacheLen || !c->cacheLen) {
			stb_vorbis_seek(c->dec, (unsigned) idx);
		}
		c->cacheStart = idx;
		c->cacheLen = stb_vorbis_get_samples_short_interleaved(c->dec, 2, c->cache, GXA_CACHE * 2);
		if (c->cacheLen <= 0) {
			c->cacheLen = 0;
			return silence;
		}
	}
	return &c->cache[(idx - c->cacheStart) * 2];
}

// One output frame of a playing channel: adds it to mix when audible, then advances.
static void _step(struct GXAChannel* c, float mix[2], bool audible, unsigned rate) {
	if (audible) {
		int64_t i = (int64_t) c->pos;
		float f = (float) (c->pos - i);
		int64_t j = i + 1 < c->total ? i + 1 : c->loop ? c->loopFrame : i;
		const int16_t* a = _frame(c, i);
		float a0 = a[0], a1 = a[1];
		const int16_t* b = _frame(c, j);
		float g = c->gain * c->cur;
		mix[0] += (a0 + (b[0] - a0) * f) * g;
		mix[1] += (a1 + (b[1] - a1) * f) * g;
	}
	double dt = 1000.0 / rate;
	c->elapsedMs += dt;
	if (c->fadeLeftMs > 0) {
		c->cur += (c->target - c->cur) * (float) (dt < c->fadeLeftMs ? dt / c->fadeLeftMs : 1);
		c->fadeLeftMs -= dt;
		if (c->fadeLeftMs <= 0) {
			c->fadeLeftMs = 0;
			c->cur = c->target;
			if (c->target == 0) {
				_stop(c, STATE_ENDED);
				return;
			}
		}
	}
	c->pos += (double) c->srcRate / rate;
	if (c->pos >= c->total) {
		if (!c->loop) {
			_stop(c, STATE_ENDED);
			return;
		}
		c->pos = c->loopFrame + fmod(c->pos - c->total, (double) (c->total - c->loopFrame));
	}
}

static void _put(struct GXARing* r, const float mix[2]) {
	if (r->count == GXA_RING) {
		r->read = (r->read + 1) % GXA_RING;
		--r->count;
	}
	r->quiet = 0;
	size_t w = (r->read + r->count) % GXA_RING;
	r->buf[w * 2] = mix[0] > 32767 ? 32767 : mix[0] < -32768 ? -32768 : (int16_t) mix[0];
	r->buf[w * 2 + 1] = mix[1] > 32767 ? 32767 : mix[1] < -32768 ? -32768 : (int16_t) mix[1];
	++r->count;
}

// As many silent frames, oldest dropped as _put does.
static void _putSilence(struct GXARing* r, size_t frames) {
	if (frames > GXA_RING) {
		frames = GXA_RING;
	}
	size_t w = (r->read + r->count) % GXA_RING;
	size_t first = GXA_RING - w < frames ? GXA_RING - w : frames;
	memset(&r->buf[w * 2], 0, first * 2 * sizeof(*r->buf));
	memset(r->buf, 0, (frames - first) * 2 * sizeof(*r->buf));
	size_t over = r->count + frames > GXA_RING ? r->count + frames - GXA_RING : 0;
	r->read = (r->read + over) % GXA_RING;
	r->count += frames - over;
	r->quiet = r->quiet + frames > GXA_RING ? GXA_RING : r->quiet + frames;
}

// The channels in mask (playing), frames output frames at rate, into r.
static void _produce(struct GXA* gxa, struct GXARing* r, unsigned mask, unsigned frames, unsigned rate) {
	if (!rate) {
		return;
	}
	unsigned n;
	for (n = 0; n < GXA_CHANNELS && !((mask >> n & 1) && (gxa->ch[n].state & STATE_PLAYING)); ++n);
	if (n == GXA_CHANNELS) {
		_putSilence(r, frames);
		return;
	}
	for (n = 0; n < frames; ++n) {
		float mix[2] = { 0, 0 };
		size_t i;
		for (i = 0; i < GXA_CHANNELS; ++i) {
			if ((mask >> i & 1) && (gxa->ch[i].state & STATE_PLAYING)) {
				_step(&gxa->ch[i], mix, gxa->audible, rate);
			}
		}
		_put(r, mix);
	}
}

static unsigned _laneMask(const struct GXA* gxa) {
	return gxa->lane ? gxa->music : 0;
}

void GXAProduce(struct GXA* gxa, unsigned frames, unsigned rate) {
	_produce(gxa, &gxa->ring, ((1 << GXA_CHANNELS) - 1) & ~_laneMask(gxa), frames, rate);
}

void GXAProduceLane(struct GXA* gxa, unsigned frames, unsigned rate) {
	_produce(gxa, &gxa->laneRing, _laneMask(gxa), frames, rate);
}

static size_t _read(struct GXARing* r, int16_t* stereo, size_t maxFrames) {
	size_t n = 0;
	while (n < maxFrames && r->count) {
		stereo[n * 2] = r->buf[r->read * 2];
		stereo[n * 2 + 1] = r->buf[r->read * 2 + 1];
		r->read = (r->read + 1) % GXA_RING;
		--r->count;
		++n;
	}
	return n;
}

size_t GXARead(struct GXA* gxa, int16_t* stereo, size_t maxFrames) {
	return _read(&gxa->ring, stereo, maxFrames);
}

size_t GXAReadLane(struct GXA* gxa, int16_t* stereo, size_t maxFrames) {
	return _read(&gxa->laneRing, stereo, maxFrames);
}

size_t GXALaneAvailable(const struct GXA* gxa) {
	return gxa->laneRing.count;
}

void GXASetLane(struct GXA* gxa, bool lane) {
	gxa->lane = lane;
	gxa->laneRing.read = gxa->laneRing.count = 0;
}

bool GXALaneActive(const struct GXA* gxa) {
	return _laneMask(gxa) != 0;
}

void GXASkip(struct GXA* gxa, size_t keep) {
	if (gxa->ring.count > keep) {
		gxa->ring.read = (gxa->ring.read + gxa->ring.count - keep) % GXA_RING;
		gxa->ring.count = keep;
	}
}

size_t GXAAvailable(const struct GXA* gxa) {
	return gxa->ring.count;
}

bool GXAQuiet(const struct GXA* gxa) {
	return gxa->ring.quiet >= gxa->ring.count;
}

void GXASetAudible(struct GXA* gxa, bool audible) {
	gxa->audible = audible;
}

// Savestate item: version 2, the pack's id, the global registers, then per channel its
// registers and play position, then MUSIC (version 1 ends before it). Little-endian, as mGBA's states.
#define GXA_STATE_VERSION 2
#define GXA_STATE_CHANNEL (8 + 1 + 8 * 3 + 4 * 2)
#define GXA_STATE_SIZE_1 (1 + 20 + 6 + GXA_STATE_CHANNEL * GXA_CHANNELS)
#define GXA_STATE_SIZE (GXA_STATE_SIZE_1 + 2)

static uint8_t* _putv(uint8_t* p, const void* v, size_t n) {
	memcpy(p, v, n);
	return p + n;
}

static const uint8_t* _get(const uint8_t* p, void* v, size_t n) {
	memcpy(v, p, n);
	return p + n;
}

void GXASerialize(struct GXA* gxa, struct mStateExtdataItem* item) {
	uint8_t* buf = calloc(1, GXA_STATE_SIZE);
	uint8_t* p = buf;
	*p++ = GXA_STATE_VERSION;
	uint8_t id[20];
	_packsId(gxa, id);
	p = _putv(p, id, 20);
	p = _putv(p, &gxa->handshake, 2);
	p = _putv(p, &gxa->gamevol, 2);
	p = _putv(p, &gxa->duck, 2);
	size_t i;
	for (i = 0; i < GXA_CHANNELS; ++i) {
		const struct GXAChannel* c = &gxa->ch[i];
		p = _putv(p, &c->track, 2);
		p = _putv(p, &c->vol, 2);
		p = _putv(p, &c->fade, 2);
		p = _putv(p, &c->state, 2);
		*p++ = c->loop;
		p = _putv(p, &c->pos, 8);
		p = _putv(p, &c->elapsedMs, 8);
		p = _putv(p, &c->fadeLeftMs, 8);
		p = _putv(p, &c->cur, 4);
		p = _putv(p, &c->target, 4);
	}
	p = _putv(p, &gxa->music, 2);
	item->size = GXA_STATE_SIZE;
	item->data = buf;
	item->clean = free;
}

void GXADeserialize(struct GXA* gxa, const struct mStateExtdataItem* item) {
	_reset(gxa);
	if (!item) {
		return;
	}
	uint8_t version = item->size ? ((const uint8_t*) item->data)[0] : 0;
	if (!(version == 1 && item->size == GXA_STATE_SIZE_1) && !(version == 2 && item->size == GXA_STATE_SIZE)) {
		return;
	}
	const uint8_t* p = (const uint8_t*) item->data + 1;
	uint8_t id[20], ours[20];
	p = _get(p, id, 20);
	_packsId(gxa, ours);
	bool samePack = gxa->nPacks && !memcmp(id, ours, 20);
	p = _get(p, &gxa->handshake, 2);
	p = _get(p, &gxa->gamevol, 2);
	p = _get(p, &gxa->duck, 2);
	size_t i;
	for (i = 0; i < GXA_CHANNELS; ++i) {
		struct GXAChannel* c = &gxa->ch[i];
		p = _get(p, &c->track, 2);
		p = _get(p, &c->vol, 2);
		p = _get(p, &c->fade, 2);
		p = _get(p, &c->state, 2);
		c->loop = *p++;
		p = _get(p, &c->pos, 8);
		p = _get(p, &c->elapsedMs, 8);
		p = _get(p, &c->fadeLeftMs, 8);
		p = _get(p, &c->cur, 4);
		p = _get(p, &c->target, 4);
		if (c->state & (STATE_PLAYING | STATE_PAUSED)) {
			if (!samePack) {
				c->state = STATE_ENDED;
			} else {
				uint16_t state = c->state;
				if (_open(gxa, c)) {
					c->state = state;
				}
			}
		}
	}
	if (version == 2) {
		_get(p, &gxa->music, 2);
	}
}
