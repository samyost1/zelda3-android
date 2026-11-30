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
static uint32 g_es_frame[kEmuScreenWidth * 240];    // being drawn
static uint32 g_es_display[kEmuScreenWidth * 240];  // last finished frame
static uint8 *g_es_sram_shadow;
static int g_es_sram_counter;

// DSP output at its native rate, read back at the device rate. The reader
// nudges its step by the fill level, so small differences between the game
// loop's pace and the audio device's never under- or overflow.
static int16 g_es_fifo[kAudioFifoSize * 2];
static uint32 g_es_fifo_wr;      // samples written (wraps)
static uint64 g_es_fifo_rd;      // read position, 32.32 fixed point samples
static int16 g_es_last_l, g_es_last_r;

bool EmuStandalone_Init(uint8 *ram, const uint8 *rom, size_t rom_size) {
  g_snes_standalone = true;
  g_es = snes_init(ram);
  // Plain 256 wide output: the widescreen margins only exist for the C port.
  g_es->ppu->extraLeftRight = 0;
  uint8 *copy = (uint8 *)malloc(rom_size);
  memcpy(copy, rom, rom_size);
  bool ok = snes_loadRom(g_es, copy, (int)rom_size);  // also resets
  free(copy);
  if (!ok)
    return false;
  g_es->ppu->extraLeftRight = 0;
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
  g_es->ppu->extraLeftRight = 0;
  g_es_cyc = 0;
  g_es_vpos = 0;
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
  int cycles = cpu_runOpcode(s->cpu);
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
    PpuBeginDrawing(s->ppu, (uint8 *)g_es_frame, kEmuScreenWidth * 4, kPpuRenderFlags_NewRenderer);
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
    memcpy(g_es_display, g_es_frame, sizeof(g_es_display));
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

void EmuStandalone_CopyFrame(uint8 *dst, size_t pitch) {
  for (int y = 0; y < kEmuScreenHeight; y++)
    memcpy(dst + y * pitch, &g_es_display[y * kEmuScreenWidth], kEmuScreenWidth * 4);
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

size_t EmuStandalone_StateSize(void) {
  EsStream st = { 0 };
  Es_SaveLoad(&Es_Save, &st);
  return st.pos;
}

void EmuStandalone_SaveState(uint8 *dst) {
  EsStream st = { 0 };
  st.p = dst;
  Es_SaveLoad(&Es_Save, &st);
}

bool EmuStandalone_LoadState(const uint8 *src, size_t size) {
  if (size != EmuStandalone_StateSize() || size < 8 ||
      memcmp(src, &kStateMagic, 4) != 0)
    return false;
  uint32 ppu_size;
  memcpy(&ppu_size, src + 4, 4);
  if (ppu_size != sizeof(Ppu))
    return false;
  EsStream st = { 0 };
  st.r = src;
  st.size = size;
  Es_SaveLoad(&Es_Load, &st);
  // force the brightness table to be rebuilt for the restored PPU
  g_es->ppu->lastBrightnessMult = 0xff;
  g_es->ppu->lastMosaicModulo = 0xff;
  g_es->apu->dsp->sampleOffset = 0;
  return !st.overflow;
}
