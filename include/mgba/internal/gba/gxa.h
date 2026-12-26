/* Copyright (c) 2013-2026 Jeffrey Pfau
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#ifndef GBA_GXA_H
#define GBA_GXA_H

#include <mgba-util/common.h>

CXX_GUARD_START

// GXA: external audio for GBA and Game Boy ROMs (the gba-gxa repository's SPEC.md). A GBA ROM writes registers at
// 0x04FFFA00, a Game Boy ROM reaches the same registers through $FF60-$FF63 (GXA 1.3); the emulator plays
// tracks from a .gxa pack (a store-only zip).

#define GXA_BASE 0xFFFA00
#define GXA_SIZE 0x80
#define GXA_CHANNELS 4
#define GXA_GB_INDEX 0x60   // the register's offset
#define GXA_GB_LOW 0x61     // written: held until the high byte
#define GXA_GB_HIGH 0x62    // written: stores both bytes
#define GXA_GB_END 0x64
#define GXA_PACKS 4   // a game's packs (GXA 1.2: voice, music, ...)

struct VFile;
struct GXAPack;

enum GXAMatch {
	GXA_MATCH_NONE = 0,
	GXA_MATCH_SHA1,
	GXA_MATCH_HEADER,    // game code and title only: maybe another version
	GXA_MATCH_VERSION,   // game code, title and a version (0xBC) the rule names
};

// Takes ownership of vf; NULL on a bad zip, a compressed entry, a bad manifest or spec != 1.
struct GXAPack* GXAPackOpen(struct VFile* vf);
void GXAPackClose(struct GXAPack*);
enum GXAMatch GXAPackMatch(const struct GXAPack*, const void* rom, size_t size);
// False when the id is not listed or its file is not in the zip.
// True when the two packs list a track id in common.
bool GXAPackOverlaps(const struct GXAPack*, const struct GXAPack*);
bool GXAPackTrack(const struct GXAPack*, uint16_t id, const void** data, size_t* size, int32_t* loop, float* gainDb);
void GXAPackId(const struct GXAPack*, uint8_t out[20]);
const char* GXAPackTitle(const struct GXAPack*);
const char* GXAPackVersion(const struct GXAPack*);

struct GXA;

struct GXA* GXACreate(void);
void GXADestroy(struct GXA*);
// Takes ownership; NULL unloads. Replaces every pack. Every channel stops and reads ended.
void GXASetPack(struct GXA*, struct GXAPack*);
// Takes ownership on success; false (pack kept by the caller) when GXA_PACKS are loaded or a track id is
// in a loaded pack. Every channel stops and reads ended.
bool GXAAddPack(struct GXA*, struct GXAPack*);
// The first pack loaded, NULL without one.
struct GXAPack* GXAGetPack(const struct GXA*);
size_t GXAPackCount(const struct GXA*);
struct GXAPack* GXAGetPackAt(const struct GXA*, size_t);
uint16_t GXARead16(struct GXA*, uint32_t offset);
void GXAWrite16(struct GXA*, uint32_t offset, uint16_t value);
// Q8 (256 = unity): GAMEVOL, times DUCK while any channel plays.
int32_t GXAGameGain(const struct GXA*);
// Advances every channel by frames output frames at rate (emulated time) and renders them into a stereo ring;
// with the lane on, the channels MUSIC names are left to GXAProduceLane.
void GXAProduce(struct GXA*, unsigned frames, unsigned rate);
size_t GXARead(struct GXA*, int16_t* stereo, size_t maxFrames);
// Fast-forward (the frontend's realtime lane): the MUSIC channels advance by its wall clock instead, at 1x.
// Turning it on or off drops what the lane had rendered.
void GXASetLane(struct GXA*, bool lane);
bool GXALaneActive(const struct GXA*);   // the lane is on and MUSIC names a channel
void GXAProduceLane(struct GXA*, unsigned frames, unsigned rate);
size_t GXAReadLane(struct GXA*, int16_t* stereo, size_t maxFrames);
size_t GXALaneAvailable(const struct GXA*);
size_t GXAAvailable(const struct GXA*);
bool GXAQuiet(const struct GXA*);   // nothing but silence is waiting to be read
// Drops the oldest rendered frames so that at most keep remain.
void GXASkip(struct GXA*, size_t keep);
struct mStateExtdataItem;
// The state as an extdata item (GBA_SUBSYSTEM_GXA); NULL to deserialize resets GXA to idle. Channels
// of another pack (or none) read ended.
void GXASerialize(struct GXA*, struct mStateExtdataItem*);
void GXADeserialize(struct GXA*, const struct mStateExtdataItem*);
// Inaudible: channels still advance and end, nothing is decoded, the ring gets silence.
void GXASetAudible(struct GXA*, bool audible);

CXX_GUARD_END

#endif
