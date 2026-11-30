#ifndef ZELDA3_EMU_STANDALONE_H_
#define ZELDA3_EMU_STANDALONE_H_

// Standalone emulation mode: runs an actual SNES ROM (e.g. an ALttP
// Randomizer seed built from the Japanese 1.0 ROM) on the bundled SNES core
// instead of the C reimplementation. The emulated work RAM *is* g_ram, so
// everything that reads game state from g_ram (the second screen's map,
// dungeon and inventory views) keeps working, as long as the ROM keeps the
// vanilla RAM layout, which randomizers do.
//
// This file is deliberately free of SDL so it can be built into a headless
// test harness; file access lives in the frontend (main.c).

#include <stddef.h>
#include "types.h"

enum {
  kEmuScreenWidth = 256,
  kEmuScreenHeight = 224,
  kEmuSamplesPerFrame = 534,  // native DSP samples per frame (32040 Hz / 60)
};

extern bool g_emu_standalone;

// |ram| is the 128kb work RAM to emulate on (normally g_ram).
bool EmuStandalone_Init(uint8 *ram, const uint8 *rom, size_t rom_size);
void EmuStandalone_Reset(void);

// |inputs| uses zelda3's joypad bit layout (same value ZeldaRunFrame takes).
void EmuStandalone_RunFrame(uint16 inputs);

// The last finished frame, 256x224 XRGB8888.
const uint32 *EmuStandalone_GetFrame(void);
void EmuStandalone_CopyFrame(uint8 *dst, size_t pitch);

// Audio produced by RunFrame is queued; this pops one frame's worth,
// resampled to |samples| frames. Returns false (and writes silence) on underrun.
bool EmuStandalone_RenderAudio(int16 *out, int samples, int channels);

// Battery-backed cartridge RAM (the game's save files).
uint8 *EmuStandalone_GetSram(size_t *size);
// True once per change to SRAM (checked at most every |interval| frames),
// so the frontend knows when to flush it to disk.
bool EmuStandalone_SramDirty(int interval);

// Save states: a self-contained snapshot of the whole machine.
// MSU-1 audio: tracks are read from <track_prefix><n>.pcm (the usual MSU-1
// pack layout, e.g. ".../msu/alttp_msu-"). NULL leaves the chip out, so the
// game sees a plain cartridge. output_rate is the audio device's rate.
void EmuStandalone_SetMsu(const char *track_prefix, int volume_percent, int output_rate);
// Blank the game's HUD on the top screen during gameplay (the second screen
// shows hearts, magic and counters already).
void EmuStandalone_SetHideHud(bool hide);
// The loaded cartridge ROM (randomizer settings like quickswap live in it).
uint8 *EmuStandalone_GetRom(size_t *size);

size_t EmuStandalone_StateSize(void);
void EmuStandalone_SaveState(uint8 *dst);
bool EmuStandalone_LoadState(const uint8 *src, size_t size);

#endif  // ZELDA3_EMU_STANDALONE_H_
