// Standalone emulation mode, see emu_standalone.h.
//
// The SNES core in snes/ comes from LakeSnes but zelda3 stripped out its
// scheduler (zelda3 only ever ran ROM code in lockstep with the C port to
// compare the two). This file puts a scanline scheduler back on top of it:
// per line the CPU runs up to the render point, the PPU draws the line with
// zelda3's renderer, HDMA runs in hblank, and NMI/IRQ/auto-joypad fire at the
// usual positions. Timing is opcode-granular, which is plenty for ALttP.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>

#include "emu_standalone.h"
#include "snes/snes.h"
#include "snes/cpu.h"
#include "snes/apu.h"
#include "snes/dsp.h"
#include "snes/dma.h"
#include "snes/ppu.h"
#include "snes/cart.h"
#include "snes/input.h"

// in snes/snes.c
extern bool g_snes_standalone;
extern uint16_t g_snes_cur_v;
extern int g_snes_cur_hcycles;
void snes_catchupApuExternal(Snes *snes);

enum {
  kMasterCyclesPerLine = 1364,
  kLinesPerFrame = 262,
  kRenderPoint = 512,   // draw the line mid-way, like LakeSnes, so mid-line writes land
  kHblankPoint = 1104,  // hdma runs at the start of hblank
  kFirstVblankLine = 225,
  kAudioFifoSize = 8192,  // native stereo samples, power of two (~15 frames)
  kAudioFifoTarget = kEmuSamplesPerFrame * 3,  // fill level the reader steers towards
};

// SPC700 cycles per master cycle, chosen (like LakeSnes) so one 60 Hz frame
// produces exactly kEmuSamplesPerFrame DSP samples.
static const double kApuCyclesPerMaster = (32040.0 * 32.0) / (1364.0 * 262.0 * 60.0);

bool g_emu_standalone;

static Snes *g_es;
static int g_es_cyc;    // master cycles into the current line
static int g_es_vpos;   // current line
// Frames are up to kPpuXPixels wide: widescreen adds columns on both sides.
static uint32 g_es_frame[kPpuXPixels * 240];    // being drawn
static uint32 g_es_display[kPpuXPixels * 240];  // last finished frame
static int g_es_extra;  // widescreen columns on each side, 0 = the normal 256
static uint8 *g_es_sram_shadow;
static int g_es_sram_counter;

// DSP output at its native rate, read back at the device rate. The reader
// nudges its step by the fill level, so small differences between the game
// loop's pace and the audio device's never under- or overflow.
static int16 g_es_fifo[kAudioFifoSize * 2];
static uint32 g_es_fifo_wr;      // samples written (wraps)
static uint64 g_es_fifo_rd;      // read position, 32.32 fixed point samples
static int16 g_es_last_l, g_es_last_r;

static bool g_es_hide_hud, g_es_hud_blanked;

// ---- MSU-1 ----
// The randomizer's MSU-1 support (msu.asm in z3randomizer) only uses the
// audio half of the chip: the "S-MSU1" id at $2002, status at $2000, track
// select ($2004/$2005), volume ($2006) and play/repeat/resume ($2007).
// Tracks are standard MSU-1 .pcm files: "MSU1", a 32-bit loop point in
// samples, then 44.1 kHz 16-bit stereo. A track loads instantly here, so the
// busy bits never show. Everything runs under the frontend's audio lock (the
// frame loop and the audio callback both hold it).
extern uint8_t (*g_snes_io2000_read)(uint16_t adr);
extern void (*g_snes_io2000_write)(uint16_t adr, uint8_t val);

enum { kMsuBufFrames = 2048 };

typedef struct EsMsu {
  char prefix[512];
  int volume_percent, out_rate;
  FILE *f;
  uint16 track, track_latch;
  bool playing, repeat, missing;
  uint8 volume;
  int mix_volume;               // ramps toward volume * volume_percent
  uint32 loop, total;           // in samples
  uint32 pos;                   // next sample to play
  uint32 frac;                  // 16.16 resampling phase
  uint16 resume_track;          // position kept by a stop with the resume bit
  uint32 resume_pos;
  uint32 buf_start, buf_len;    // samples cached in buf
  int16 buf[kMsuBufFrames * 2];
} EsMsu;

static EsMsu g_msu;

static void Msu_Close(void) {
  if (g_msu.f)
    fclose(g_msu.f);
  g_msu.f = NULL;
  g_msu.buf_len = 0;
  g_msu.playing = false;
}

static void Msu_Reset(void) {
  Msu_Close();
  g_msu.track = g_msu.track_latch = 0;
  g_msu.repeat = g_msu.missing = false;
  g_msu.volume = 0;
  g_msu.mix_volume = 0;
  g_msu.resume_track = 0xffff;
  g_msu.resume_pos = 0;
}

static void Msu_LoadTrack(uint16 track, uint32 start) {
  Msu_Close();
  g_msu.track = track;
  g_msu.repeat = false;
  g_msu.missing = true;
  char path[600];
  snprintf(path, sizeof(path), "%s%u.pcm", g_msu.prefix, (unsigned)track);
  FILE *f = fopen(path, "rb");
  if (!f)
    return;
  uint8 hdr[8];
  if (fread(hdr, 1, 8, f) != 8 || memcmp(hdr, "MSU1", 4) != 0) {
    fclose(f);
    return;
  }
  fseek(f, 0, SEEK_END);
  long size = ftell(f);
  g_msu.f = f;
  g_msu.total = size > 8 ? (uint32)((size - 8) / 4) : 0;
  g_msu.loop = hdr[4] | hdr[5] << 8 | hdr[6] << 16 | (uint32)hdr[7] << 24;
  if (g_msu.loop >= g_msu.total)
    g_msu.loop = 0;
  g_msu.pos = start < g_msu.total ? start : 0;
  g_msu.frac = 0;
  g_msu.missing = false;
}

static uint8_t Msu_Read(uint16_t adr) {
  static const char kId[] = "S-MSU1";
  if (adr == 0x2000)  // revision 2: has the resume bit
    return (g_msu.repeat ? 0x20 : 0) | (g_msu.playing ? 0x10 : 0) | (g_msu.missing ? 0x08 : 0) | 2;
  if (adr == 0x2001)
    return 0;  // data port: seeds don't use a data file
  return (uint8_t)kId[adr - 0x2002];
}

static void Msu_Write(uint16_t adr, uint8_t val) {
  switch (adr) {
  case 0x2004:
    g_msu.track_latch = val;
    break;
  case 0x2005: {
    uint16 track = g_msu.track_latch | val << 8;
    uint32 start = 0;
    if (track == g_msu.resume_track) {  // pick up where "resume" left it
      start = g_msu.resume_pos;
      g_msu.resume_track = 0xffff;
    }
    Msu_LoadTrack(track, start);
    break;
  }
  case 0x2006:
    g_msu.volume = val;
    break;
  case 0x2007:
    if (g_msu.missing || !g_msu.f)
      break;
    g_msu.playing = val & 1;
    g_msu.repeat = (val & 2) != 0;
    if (!g_msu.playing && (val & 4)) {
      g_msu.resume_track = g_msu.track;
      g_msu.resume_pos = g_msu.pos;
    }
    break;
  }  // $2000-$2003 seek the data port
}

static int16 Msu_Clamp(int v) {
  return (int16)(v < -32768 ? -32768 : v > 32767 ? 32767 : v);
}

// Mix the playing track into the device-rate output block.
static void Msu_Mix(int16 *out, int samples, int channels) {
  if (!g_msu.playing || !g_msu.f || g_msu.out_rate <= 0)
    return;
  uint32 step = (uint32)(44100.0 * 65536.0 / g_msu.out_rate);
  int target = g_msu.volume * g_msu.volume_percent;   // full scale 255 * 100
  for (int i = 0; i < samples; i++) {
    if (g_msu.pos >= g_msu.total) {
      if (!g_msu.repeat || g_msu.total == 0) {
        g_msu.playing = false;
        break;
      }
      g_msu.pos = g_msu.loop;
    }
    if (g_msu.pos < g_msu.buf_start || g_msu.pos >= g_msu.buf_start + g_msu.buf_len) {
      fseek(g_msu.f, 8 + (long)g_msu.pos * 4, SEEK_SET);
      size_t n = fread(g_msu.buf, 4, kMsuBufFrames, g_msu.f);
      g_msu.buf_start = g_msu.pos;
      g_msu.buf_len = (uint32)n;
      if (n == 0) {
        g_msu.playing = false;
        break;
      }
    }
    // smooth the game's per-frame volume steps (fades) over the block
    g_msu.mix_volume += (target - g_msu.mix_volume) / (samples - i);
    const int16 *s = &g_msu.buf[(g_msu.pos - g_msu.buf_start) * 2];
    int l = s[0] * g_msu.mix_volume / 25500, r = s[1] * g_msu.mix_volume / 25500;
    if (channels == 2) {
      out[i * 2] = Msu_Clamp(out[i * 2] + l);
      out[i * 2 + 1] = Msu_Clamp(out[i * 2 + 1] + r);
    } else {
      out[i] = Msu_Clamp(out[i] + ((l + r) >> 1));
    }
    g_msu.frac += step;
    g_msu.pos += g_msu.frac >> 16;
    g_msu.frac &= 0xffff;
  }
}

void EmuStandalone_SetMsu(const char *track_prefix, int volume_percent, int output_rate) {
  Msu_Reset();
  if (!track_prefix) {
    g_snes_io2000_read = NULL;
    g_snes_io2000_write = NULL;
    return;
  }
  snprintf(g_msu.prefix, sizeof(g_msu.prefix), "%s", track_prefix);
  g_msu.volume_percent = volume_percent;
  g_msu.out_rate = output_rate;
  g_snes_io2000_read = &Msu_Read;
  g_snes_io2000_write = &Msu_Write;
}

void EmuStandalone_SetHideHud(bool hide) {
  g_es_hide_hud = hide;
}

uint8 *EmuStandalone_GetRom(size_t *size) {
  *size = g_es->cart->romSize;
  return g_es->cart->rom;
}

// ---- calling the game's own routines ----
// The main loop of ALttP (and every seed built on the Japanese 1.0 ROM)
// spins at $00:8034 (LDA $12 : BEQ -) between frames, after the frame's game
// logic. A queued call starts there: the registers are saved, a return
// address pointing back at the spin is pushed (as a JSL would), and the CPU
// jumps to the routine. When its RTL lands back on the spin with the stack
// where it was, the registers are restored and the main loop carries on as
// if nothing happened. NMIs that come in meanwhile are handled normally.
enum { kCallQueueSize = 8, kWaitLoopPc = 0x8034 };

static EmuCall g_call_queue[kCallQueueSize];
static int g_call_count;
static bool g_call_active, g_call_supported;
static uint8 g_call_regs[64];  // Cpu fields a .. e
static uint16 g_call_sp;
static uint8 g_call_k;

static size_t Es_CpuRegsSize(void) {
  return offsetof(Cpu, irqWanted) - offsetof(Cpu, a);
}

bool EmuStandalone_QueueCall(const EmuCall *call) {
  if (!g_call_supported || g_call_count >= kCallQueueSize || call->nwrites > 3)
    return false;
  g_call_queue[g_call_count++] = *call;
  return true;
}

int EmuStandalone_PendingCalls(void) {
  return g_call_count + (g_call_active ? 1 : 0);
}

static void Es_ResetCalls(void) {
  g_call_count = 0;
  g_call_active = false;
  // only ROMs with the 1.0 main loop at the expected spot
  size_t size;
  const uint8 *rom = EmuStandalone_GetRom(&size);
  g_call_supported = size >= 0x8000 && rom[0x34] == 0xa5 && rom[0x35] == 0x12 &&
                     rom[0x36] == 0xf0 && rom[0x37] == 0xfc;
}

static bool Es_CallGateOpen(uint8 gate) {
  const uint8 *r = g_es->ram;
  uint8 module = r[0x10];
  if (!(module == 0x07 || module == 0x09 || module == 0x0b) || r[0x11] != 0)
    return false;
  // ground state ($5D), no knockback ($4D), not at a pit ($5B), not frozen ($02E4)
  if (gate == kEmuGate_LinkIdle && (r[0x5d] || r[0x4d] || r[0x5b] || r[0x2e4]))
    return false;
  return true;
}

static void Es_Push(Cpu *c, uint8 v) {
  snes_write(g_es, c->sp, v);
  c->sp--;
}

static void Es_MaybeStartCall(void) {
  Cpu *c = g_es->cpu;
  if (g_call_active || !g_call_count || c->pc != kWaitLoopPc || (c->k & 0x7f) || c->e)
    return;
  EmuCall call = g_call_queue[0];
  if (!Es_CallGateOpen(call.gate))
    return;
  memmove(g_call_queue, g_call_queue + 1, --g_call_count * sizeof(EmuCall));
  memcpy(g_call_regs, &c->a, Es_CpuRegsSize());
  g_call_sp = c->sp;
  g_call_k = c->k;
  for (int i = 0; i < call.nwrites; i++)
    g_es->ram[call.wram_addr[i] & 0x1ffff] = call.wram_val[i];
  Es_Push(c, c->k);                       // RTL returns to k:8034
  Es_Push(c, (kWaitLoopPc - 1) >> 8);
  Es_Push(c, (kWaitLoopPc - 1) & 0xff);
  c->mf = c->xf = true;
  c->d = false;
  c->a = 0;
  c->x = call.x;
  c->y = call.y;
  c->dp = 0;
  c->db = g_call_k;
  c->k = (uint8)(call.routine >> 16);
  c->pc = (uint16)call.routine;
  g_call_active = true;
}

static void Es_MaybeEndCall(void) {
  Cpu *c = g_es->cpu;
  if (g_call_active && c->pc == kWaitLoopPc && c->k == g_call_k && c->sp == g_call_sp) {
    memcpy(&c->a, g_call_regs, Es_CpuRegsSize());
    g_call_active = false;
  }
}

// ---- widescreen ----
// The renderer can draw extra columns on both sides (zelda3's widescreen),
// and the original game already keeps enough of the scene in VRAM for them:
// zelda3 never had to change its tile loading for widescreen. What it did
// change is how far out sprites stay alive, which a real ROM keeps as is, so
// enemies show up to about 48 pixels past the old right edge and 64 past the
// left. How far the picture may extend each frame (so you see black instead
// of whatever is outside the area or room) is zelda3's ConfigurePpuSideSpace
// (zelda_rtl.c), reading the same RAM, which seeds keep where 1.0 has it.
void EmuStandalone_SetWidescreen(int extra) {
  if (extra < 0) extra = 0;
  if (extra > kPpuExtraLeftRight) extra = kPpuExtraLeftRight;
  g_es_extra = extra;
  if (g_es) {
    g_es->ppu->extraLeftRight = extra;
    if (!extra)
      PpuSetExtraSideSpace(g_es->ppu, 0, 0, 0);
  }
  memset(g_es_display, 0, sizeof(g_es_display));
}

static int Es_Word(const uint8 *r, int adr) {
  return r[adr] | r[adr + 1] << 8;
}

static int Es_Max0(int v) {
  return v < 0 ? 0 : v;
}

static void Es_ConfigureSideSpace(void) {
  const uint8 *r = g_es->ram;
  int left = 0, right = 0, bottom = 0;
  int module = r[0x10], mod = module;
  if (mod == 0x0e)
    mod = r[0x10c];  // saved_module_for_menu
  // loading and transition modules follow the indoor/outdoor rules
  // (zelda3's WidescreenVisualFixes)
  if (mod == 6 || mod == 8 || mod == 10 || (mod >= 15 && mod <= 19) || (mod >= 21 && mod <= 23))
    mod = r[0x1b] ? 7 : 9;  // player_is_indoors
  int scroll_x = Es_Word(r, 0xe2), scroll_y = Es_Word(r, 0xe8);  // BG2HOFS/BG2VOFS_copy2
  if (mod == 9) {
    if (module == 0x0e && r[0x11] == 7 && r[0x200] >= 4) {  // the world map
      left = right = kPpuExtraLeftRight;
      bottom = 16;
    } else {  // outdoors: ow_scroll_vars0 = { ystart, yend, xstart, xend }
      left = scroll_x - Es_Word(r, 0x604);
      right = Es_Word(r, 0x606) - scroll_x;
      bottom = Es_Word(r, 0x602) - scroll_y;
    }
  } else if (mod == 7) {
    // indoors: room_bounds_x at $0608, room_bounds_y at $0600; nothing extra
    // in a dark room while the lantern's light cone is up
    if (!(r[0x458] && r[0x1d])) {
      int qm = r[0xa6] >> 1;
      left = scroll_x - Es_Word(r, 0x608 + qm * 2);
      right = Es_Word(r, 0x608 + (qm + 2) * 2) - scroll_x;
    }
    int qy = r[0xa7] >> 1;
    bottom = Es_Word(r, 0x600 + (qy + 2) * 2) - scroll_y;
  }
  // title, file select and cutscenes: the 4:3 picture with black sides
  PpuSetExtraSideSpace(g_es->ppu, Es_Max0(left), Es_Max0(right), Es_Max0(bottom));
}

// Hide the HUD the way zelda3 does (nmi.c): overwrite its 165 tilemap words
// in VRAM with a blank tile, right before the frame is drawn, so the copy
// the game uploads in vblank never shows. Only in normal play (dungeon,
// overworld, special overworld): menus and the map draw their own BG3
// content over those words. Turning it off has the game upload its HUD again.
static void Es_HideHud(void) {
  Snes *s = g_es;
  uint8 module = s->ram[0x10];
  bool gameplay = module == 0x07 || module == 0x09 || module == 0x0b;
  if (!gameplay)
    return;
  if (!g_es_hide_hud) {
    if (g_es_hud_blanked) {
      s->ram[0x16] = 1;  // flag_update_hud_in_nmi: the NMI copies the HUD to VRAM again
      g_es_hud_blanked = false;
    }
    return;
  }
  // a fully transparent BG3 tile (zelda3 uses 0x7f); look it up rather than
  // trust the seed's HUD sheet to match the US one
  Ppu *p = s->ppu;
  uint16 base = p->bgLayer[2].tileAdr, blank = 0xffff;
  for (int k = 0; k < 256 && blank == 0xffff; k++) {
    int t = (k + 0x7f) & 0xff, idx = (base + t * 8) & 0x7fff;
    if (idx > 0x8000 - 8)
      continue;
    const uint16 *w = &p->vram[idx];
    if (!(w[0] | w[1] | w[2] | w[3] | w[4] | w[5] | w[6] | w[7]))
      blank = (uint16)t;
  }
  if (blank == 0xffff)
    return;
  uint16 hud = s->ram[0x219] | s->ram[0x21a] << 8;  // word_7E0219: HUD VRAM address
  for (int i = 0; i < 165; i++)
    p->vram[(hud + i) & 0x7fff] = blank;
  g_es_hud_blanked = true;
}

bool EmuStandalone_Init(uint8 *ram, const uint8 *rom, size_t rom_size) {
  g_snes_standalone = true;
  g_es = snes_init(ram);
  g_es->ppu->extraLeftRight = g_es_extra;
  uint8 *copy = (uint8 *)malloc(rom_size);
  memcpy(copy, rom, rom_size);
  bool ok = snes_loadRom(g_es, copy, (int)rom_size);  // also resets
  free(copy);
  if (!ok)
    return false;
  g_es->ppu->extraLeftRight = g_es_extra;
  free(g_es_sram_shadow);
  g_es_sram_shadow = NULL;
  if (g_es->cart->ramSize) {
    g_es_sram_shadow = (uint8 *)malloc(g_es->cart->ramSize);
    memcpy(g_es_sram_shadow, g_es->cart->ram, g_es->cart->ramSize);
  }
  g_es_cyc = 0;
  g_es_vpos = 0;
  // start the audio fifo at its target fill (with silence) so the device
  // doesn't run dry while the first frames come in
  memset(g_es_fifo, 0, sizeof(g_es_fifo));
  g_es_fifo_wr = kAudioFifoTarget;
  g_es_fifo_rd = 0;
  g_es_hud_blanked = false;
  Msu_Reset();
  Es_ResetCalls();
  g_emu_standalone = true;
  return true;
}

void EmuStandalone_Reset(void) {
  // keep the battery RAM across a reset, like a real console
  size_t n = g_es->cart->ramSize;
  uint8 *keep = n ? (uint8 *)malloc(n) : NULL;
  if (keep) memcpy(keep, g_es->cart->ram, n);
  snes_reset(g_es, true);
  if (keep) {
    memcpy(g_es->cart->ram, keep, n);
    free(keep);
  }
  g_es->ppu->extraLeftRight = g_es_extra;
  g_es_cyc = 0;
  g_es_vpos = 0;
  g_es_hud_blanked = false;
  Msu_Reset();
  Es_ResetCalls();
}

// ---- scheduler ----

static void Es_Advance(int master) {
  Snes *s = g_es;
  g_es_cyc += master;
  s->apuCatchupCycles += master * kApuCyclesPerMaster;
  if (s->autoJoyTimer)
    s->autoJoyTimer = (master >= s->autoJoyTimer) ? 0 : s->autoJoyTimer - master;
  // $4212 reads the hblank flag off hPos
  s->hPos = (uint16_t)(g_es_cyc < kMasterCyclesPerLine ? g_es_cyc : kMasterCyclesPerLine - 2);
  g_snes_cur_hcycles = s->hPos;
}

static void Es_Step(void) {
  Snes *s = g_es;
  Dma *dma = s->dma;
  if (dma->dmaBusy) {
    // General purpose DMA halts the CPU; run the whole transfer at once.
    int n = 0;
    while (dma->dmaBusy) {
      dma_doDma(dma);
      n++;
    }
    Es_Advance((int)dma->dmaTimer + 2 * n);
    dma->dmaTimer = 0;
    return;
  }
  s->cpuCyclesLeft = 0;
  s->cpuMemOps = 0;
  if (g_call_count)
    Es_MaybeStartCall();
  int cycles = cpu_runOpcode(s->cpu);
  if (g_call_active)
    Es_MaybeEndCall();
  // memory accesses already added their own timing; internal cycles are 6
  int master = s->cpuCyclesLeft + (cycles > s->cpuMemOps ? (cycles - s->cpuMemOps) * 6 : 0);
  Es_Advance(master < 2 ? 2 : master);
}

static void Es_RunTo(int target) {
  Cpu *c = g_es->cpu;
  while (g_es_cyc < target) {
    // Interrupts only ever get raised at scheduler events, so a CPU sitting
    // in WAI (or STP) can skip straight to the next one.
    if (c->stopped || (c->waiting && !c->nmiWanted && !c->irqWanted)) {
      Es_Advance(target - g_es_cyc);
      break;
    }
    Es_Step();
  }
}

// Position in the current line where the h/v timer IRQ fires, or -1.
static int Es_IrqPoint(int v) {
  Snes *s = g_es;
  if (s->vIrqEnabled && !s->hIrqEnabled)
    return (v == s->vTimer) ? 0 : -1;
  if (s->hIrqEnabled && (!s->vIrqEnabled || v == s->vTimer))
    return s->hTimer * 4;
  return -1;
}

static void Es_RunLine(void) {
  Snes *s = g_es;
  int v = g_es_vpos;
  s->vPos = (uint16_t)v;
  g_snes_cur_v = (uint16_t)v;

  if (v == 0) {
    s->inVblank = false;
    s->inNmi = false;
    Es_HideHud();
    if (g_es_extra)
      Es_ConfigureSideSpace();
    // widescreen shows more of the scene at once, so lift the 32 sprites per line limit
    PpuBeginDrawing(s->ppu, (uint8 *)g_es_frame, (kEmuScreenWidth + 2 * g_es_extra) * 4,
                    kPpuRenderFlags_NewRenderer | (g_es_extra ? kPpuRenderFlags_NoSpriteLimits : 0));
    dma_initHdma(s->dma);
    Es_Advance(s->dma->hdmaTimer);
    s->dma->hdmaTimer = 0;
  } else if (v == kFirstVblankLine) {
    s->inVblank = true;
    s->inNmi = true;
    if (s->autoJoyRead) {
      s->autoJoyTimer = 4224;
      snes_doAutoJoypad(s);
    }
    if (s->nmiEnabled)
      s->cpu->nmiWanted = true;
    memcpy(g_es_display, g_es_frame, (kEmuScreenWidth + 2 * g_es_extra) * 240 * sizeof(uint32));
  }

  static const int kEvents[3] = { kRenderPoint, kHblankPoint, kMasterCyclesPerLine };
  bool irq_fired = false;
  int chunk_start = 0;
  for (int e = 0; e < 3; e++) {
    int ev = kEvents[e];
    // The IRQ registers may change while the line runs, so look again each chunk.
    int irq = irq_fired ? -1 : Es_IrqPoint(v);
    if (irq >= chunk_start && irq < ev) {
      Es_RunTo(irq);
      s->inIrq = true;
      s->cpu->irqWanted = true;
      irq_fired = true;
    }
    Es_RunTo(ev);
    chunk_start = ev;
    if (ev == kRenderPoint) {
      if (v >= 1 && v < kFirstVblankLine)
        ppu_runLine(s->ppu, v);
    } else if (ev == kHblankPoint) {
      if (v < kFirstVblankLine) {
        dma_doHdma(s->dma);
        Es_Advance(s->dma->hdmaTimer);
        s->dma->hdmaTimer = 0;
      }
    }
  }
  g_es_cyc -= kMasterCyclesPerLine;
  snes_catchupApuExternal(s);
}

static uint32 Es_FifoFill(void) {
  return g_es_fifo_wr - (uint32)(g_es_fifo_rd >> 32);
}

static void Es_QueueAudio(void) {
  Dsp *dsp = g_es->apu->dsp;
  int n = dsp->sampleOffset;
  for (int i = 0; i < n; i++) {
    uint32 k = (g_es_fifo_wr + i) & (kAudioFifoSize - 1);
    g_es_fifo[k * 2] = dsp->sampleBuffer[i * 2];
    g_es_fifo[k * 2 + 1] = dsp->sampleBuffer[i * 2 + 1];
  }
  g_es_fifo_wr += n;
  // Reader stalled (e.g. audio paused): drop the backlog down to the target.
  if (Es_FifoFill() > kAudioFifoSize - kEmuSamplesPerFrame)
    g_es_fifo_rd = (uint64)(g_es_fifo_wr - kAudioFifoTarget) << 32;
  dsp->sampleOffset = 0;
}

void EmuStandalone_RunFrame(uint16 inputs) {
  // Avoid up/down and left/right from being pressed at the same time
  if ((inputs & 0x30) == 0x30) inputs ^= 0x30;
  if ((inputs & 0xc0) == 0xc0) inputs ^= 0xc0;
  // zelda3's input word is the controller's serial order (B first), which is
  // exactly how the core shifts it out.
  g_es->input1->currentState = inputs;
  do {
    Es_RunLine();
    if (++g_es_vpos == kLinesPerFrame) {
      g_es_vpos = 0;
      g_es->frames++;
    }
  } while (g_es_vpos != 0);
  Es_QueueAudio();
}

const uint32 *EmuStandalone_GetFrame(void) {
  return g_es_display;
}

int EmuStandalone_FrameWidth(void) {
  return kEmuScreenWidth + 2 * g_es_extra;
}

void EmuStandalone_CopyFrame(uint8 *dst, size_t pitch) {
  int w = EmuStandalone_FrameWidth();
  for (int y = 0; y < kEmuScreenHeight; y++)
    memcpy(dst + y * pitch, &g_es_display[y * w], w * 4);
}

// |samples| output frames cover one emulated frame (the frontend sizes its
// blocks that way), so the nominal step is kEmuSamplesPerFrame / samples.
bool EmuStandalone_RenderAudio(int16 *out, int samples, int channels) {
  double step = (double)kEmuSamplesPerFrame / samples;
  // steer towards the target fill: up to +-0.5% speed, inaudible
  double err = ((double)Es_FifoFill() - kAudioFifoTarget) / kAudioFifoTarget;
  if (err > 1) err = 1;
  if (err < -1) err = -1;
  uint64 step_fx = (uint64)(step * (1.0 + 0.005 * err) * 4294967296.0);
  bool underrun = false;
  for (int i = 0; i < samples; i++) {
    int l = g_es_last_l, r = g_es_last_r;
    uint32 pos = (uint32)(g_es_fifo_rd >> 32);
    if ((int32)(g_es_fifo_wr - pos) > 1) {
      // linear interpolation between neighbouring native samples
      uint32 frac = (uint32)(g_es_fifo_rd >> 16) & 0xffff;
      uint32 k0 = pos & (kAudioFifoSize - 1), k1 = (pos + 1) & (kAudioFifoSize - 1);
      l = g_es_fifo[k0 * 2] + (int)(((int64)(g_es_fifo[k1 * 2] - g_es_fifo[k0 * 2]) * frac) >> 16);
      r = g_es_fifo[k0 * 2 + 1] + (int)(((int64)(g_es_fifo[k1 * 2 + 1] - g_es_fifo[k0 * 2 + 1]) * frac) >> 16);
      g_es_fifo_rd += step_fx;
      g_es_last_l = (int16)l, g_es_last_r = (int16)r;
    } else {
      underrun = true;  // hold the last sample rather than click to zero
    }
    if (channels == 2) {
      out[i * 2] = (int16)l;
      out[i * 2 + 1] = (int16)r;
    } else {
      out[i] = (int16)((l + r) >> 1);
    }
  }
  Msu_Mix(out, samples, channels);
  return !underrun;
}

uint8 *EmuStandalone_GetSram(size_t *size) {
  *size = g_es->cart->ramSize;
  return g_es->cart->ram;
}

bool EmuStandalone_SramDirty(int interval) {
  if (!g_es_sram_shadow || ++g_es_sram_counter < interval)
    return false;
  g_es_sram_counter = 0;
  size_t n = g_es->cart->ramSize;
  if (memcmp(g_es_sram_shadow, g_es->cart->ram, n) == 0)
    return false;
  memcpy(g_es_sram_shadow, g_es->cart->ram, n);
  return true;
}

// ---- save states ----

typedef struct EsStream {
  uint8 *p;        // NULL when only measuring
  const uint8 *r;  // set when loading
  size_t pos, size;
  bool overflow;
} EsStream;

static void Es_Save(void *ctx, void *data, size_t n) {
  EsStream *st = (EsStream *)ctx;
  if (st->p)
    memcpy(st->p + st->pos, data, n);
  st->pos += n;
}

static void Es_Load(void *ctx, void *data, size_t n) {
  EsStream *st = (EsStream *)ctx;
  if (st->pos + n > st->size) {
    st->overflow = true;
    return;
  }
  memcpy(data, st->r + st->pos, n);
  st->pos += n;
}

static const uint32 kStateMagic = 0x31534553;  // "SES1"

static void Es_SaveLoad(SaveLoadFunc *func, void *ctx) {
  Snes *s = g_es;
  uint32 magic = kStateMagic, size_check = (uint32)sizeof(Ppu);
  func(ctx, &magic, 4);
  func(ctx, &size_check, 4);

  Cpu *c = s->cpu;
  func(ctx, &c->a, sizeof(Cpu) - offsetof(Cpu, a));

  apu_saveload(s->apu, func, ctx);

  Dma *d = s->dma;
  func(ctx, d->channel, sizeof(Dma) - offsetof(Dma, channel));

  // The PPU struct holds a few pointers into frontend memory; keep ours.
  Ppu *p = s->ppu;
  uint8 *rb = p->renderBuffer;
  const int16_t *wl = p->windowExtLeft, *wr = p->windowExtRight;
  func(ctx, p, sizeof(Ppu));
  p->renderBuffer = rb;
  p->windowExtLeft = wl;
  p->windowExtRight = wr;

  func(ctx, &s->hPos, offsetof(Snes, openBus) + 1 - offsetof(Snes, hPos));
  func(ctx, &s->ramAdr, sizeof(s->ramAdr));
  func(ctx, s->ram, 0x20000);
  uint32 sram_size = s->cart->ramSize;
  func(ctx, &sram_size, 4);
  if (sram_size == s->cart->ramSize)
    func(ctx, s->cart->ram, s->cart->ramSize);
  func(ctx, &s->input1->latchLine, sizeof(bool));
  func(ctx, &s->input1->latchedState, sizeof(uint16_t));
  func(ctx, &g_es_cyc, sizeof(g_es_cyc));
  func(ctx, &g_es_vpos, sizeof(g_es_vpos));
}

// The MSU-1 state follows the machine state as an optional block, so states
// saved before it existed still load.
static const uint32 kMsuStateMagic = 0x3155534d;  // "MSU1"
enum { kMsuStateSize = 4 + 2 * 3 + 4 + 4 * 2 };

static void Es_SaveLoadMsu(SaveLoadFunc *func, void *ctx) {
  uint32 magic = kMsuStateMagic;
  uint8 flags = (g_msu.playing ? 1 : 0) | (g_msu.repeat ? 2 : 0) | (g_msu.missing ? 4 : 0);
  uint8 vol = g_msu.volume, pad[2] = { 0, 0 };
  func(ctx, &magic, 4);
  func(ctx, &g_msu.track, 2);
  func(ctx, &g_msu.track_latch, 2);
  func(ctx, &g_msu.resume_track, 2);
  func(ctx, &flags, 1);
  func(ctx, &vol, 1);
  func(ctx, pad, 2);
  func(ctx, &g_msu.pos, 4);
  func(ctx, &g_msu.resume_pos, 4);
  g_msu.playing = flags & 1;
  g_msu.repeat = (flags & 2) != 0;
  g_msu.missing = (flags & 4) != 0;
  g_msu.volume = vol;
}

static size_t Es_MachineStateSize(void) {
  EsStream st = { 0 };
  Es_SaveLoad(&Es_Save, &st);
  return st.pos;
}

size_t EmuStandalone_StateSize(void) {
  return Es_MachineStateSize() + kMsuStateSize;
}

void EmuStandalone_SaveState(uint8 *dst) {
  EsStream st = { 0 };
  st.p = dst;
  Es_SaveLoad(&Es_Save, &st);
  Es_SaveLoadMsu(&Es_Save, &st);
}

bool EmuStandalone_LoadState(const uint8 *src, size_t size) {
  size_t base = Es_MachineStateSize();
  bool has_msu = size == base + kMsuStateSize;
  if ((size != base && !has_msu) || size < 8 || memcmp(src, &kStateMagic, 4) != 0)
    return false;
  uint32 ppu_size;
  memcpy(&ppu_size, src + 4, 4);
  if (ppu_size != sizeof(Ppu))
    return false;
  if (has_msu && memcmp(src + base, &kMsuStateMagic, 4) != 0)
    return false;
  EsStream st = { 0 };
  st.r = src;
  st.size = size;
  Es_SaveLoad(&Es_Load, &st);
  g_es->ppu->extraLeftRight = g_es_extra;
  // force the brightness table to be rebuilt for the restored PPU
  g_es->ppu->lastBrightnessMult = 0xff;
  g_es->ppu->lastMosaicModulo = 0xff;
  g_es->apu->dsp->sampleOffset = 0;
  // the restored VRAM may or may not hold the HUD: blank it again, or (with
  // the HUD shown) have the game upload it again
  g_es_hud_blanked = true;
  Es_ResetCalls();   // a call in flight belonged to the old state
  Msu_Close();
  if (has_msu) {
    Es_SaveLoadMsu(&Es_Load, &st);
    bool playing = g_msu.playing, repeat = g_msu.repeat;
    uint8 vol = g_msu.volume;
    if (g_snes_io2000_read && g_msu.track && !g_msu.missing) {
      Msu_LoadTrack(g_msu.track, g_msu.pos);  // reopen the file at the saved spot
      g_msu.playing = playing && !g_msu.missing;
      g_msu.repeat = repeat;
    } else {
      g_msu.playing = false;
    }
    g_msu.volume = vol;
    g_msu.mix_volume = vol * g_msu.volume_percent;
  }
  return !st.overflow;
}
