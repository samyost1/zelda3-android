// Second-screen art for a randomizer seed when zelda3_assets.dat is missing.
//
// The bottom screen draws its world map, item icons, digits, Link's head and
// dungeon maps from a handful of zelda3 assets, and uses the exit table to
// place Link on the map while he's in his house before stepping outside. Those normally come from
// zelda3_assets.dat (built from the US ROM), but a seed made in the app only
// needs the Japanese ROM, so here the same assets are cut out of the running
// ROM instead: randomizer seeds are built on the Japanese 1.0 ROM and keep its
// graphics, palettes and map tables where 1.0 has them.
//
// Where 1.0 keeps things (file offsets) differs from the US ROM zelda3 is
// built from in a few places: the compressed graphics packs moved (their
// pointer tables are read from the ROM itself), and bank 0A's world map and
// dungeon map tables sit a few bytes later. Each piece is checked before use,
// so an unexpected ROM just leaves the bottom screen without art, as before.
#include <stdlib.h>
#include <string.h>
#include "types.h"
#include "assets.h"

bool g_ss_assets_from_rom;

enum {
  kAsset_LinkGraphics = 57,
  kAsset_SprGfx = 64,
  kAsset_BgGfx = 65,
  kAsset_OverworldMapGfx = 66,
  kAsset_LightOverworldTilemap = 67,
  kAsset_DarkOverworldTilemap = 68,
  kAsset_PaletteArmorAndGloves = 81,
  kAsset_PalettePalaceMapBg = 90,
  kAsset_PalettePalaceMapSpr = 91,
  kAsset_HudPalData = 92,
  kAsset_OverworldMapPaletteData = 93,
  kAsset_DungMapFloorLayout = 97,
  kAsset_DungMapTiles = 98,
  kAsset_ExitDataScreenIndex = 130,
  kAsset_ExitDataRooms = 131,
  kAsset_ExitDataXCoord = 135,
  kAsset_ExitDataYCoord = 136,
};

// Japanese 1.0 layout (file offsets into the unheadered ROM).
enum {
  kJp_GfxPtrBank = 0x4FC0,         // 223 bank bytes: 115 background packs, then 108 sprite packs
  kJp_GfxPtrHi = 0x4FC0 + 223,
  kJp_GfxPtrLo = 0x4FC0 + 446,
  kJp_LinkGraphics = 0x80000,      // $10:8000, 0x7000 bytes (seeds put the chosen sprite here)
  kJp_OverworldMapGfx = 0xC4000,   // $18:C000, 0x4000 bytes
  kJp_LightOverworldTilemap = 0x54739,  // $0A:C739 (US $0A:C727)
  kJp_DarkOverworldTilemap = 0x55739,   // $0A:D739
  kJp_OverworldMapPalette = 0x55B39,    // $0A:DB39, 256 colors
  kJp_PaletteArmorAndGloves = 0xDD308,  // $1B:D308, 75 colors
  kJp_PalettePalaceMapBg = 0xDE544,     // $1B:E544, 96 colors
  kJp_PalettePalaceMapSpr = 0xDD70A,    // $1B:D70A, 21 colors
  kJp_HudPalData = 0xDD660,             // $1B:D660, 64 colors
  kJp_DungMapLayoutPtrs = 0x57615,      // $0A:F615 (US $0A:F605), 14 words into bank 0A
  kJp_DungMapTilePtrs = 0x57BF4,        // $0A:FBF4 (US $0A:FBE4)
  // The overworld exit table, one column after another, 79 rows (the
  // offsets the entrance/door randomizers write to): where each building's
  // door comes out. Entrance shuffle seeds have their shuffled exits here.
  kJp_ExitRooms = 0x15AEE,              // $02:DAEE, room id per row (US $02:DD8A)
  kJp_ExitScreenIndex = 0x15B8C,        // overworld screen per row
  kJp_ExitLinkY = 0x15DB5,              // Link's position outside, absolute
  kJp_ExitLinkX = 0x15E53,
  kExitRows = 79,
};

static const uint8 *g_rom;
static size_t g_rom_size;

static uint32 SnesToFile(uint32 ea) {
  return ((ea >> 16) & 0x7f) * 0x8000 + (ea & 0x7fff);
}

static uint16 RomWord(uint32 off) {
  return g_rom[off] | g_rom[off + 1] << 8;
}

// Length of a compressed graphics stream at off (the game's LZ format, with
// little-endian copy offsets as for graphics), or 0 if it doesn't decode to a
// sane size: the second screen decompresses packs into 0x1000-byte buffers
// (they're 0x600-0x800 in practice). Only measures; nothing is written.
static size_t CompressedLength(uint32 off) {
  size_t p = off, out = 0;
  while (p < g_rom_size) {
    uint8 b = g_rom[p++];
    if (b == 0xff)
      return p - off;
    int cmd, len;
    if ((b & 0xe0) != 0xe0) {
      cmd = b & 0xe0;
      len = b & 0x1f;
    } else {
      if (p >= g_rom_size) return 0;
      cmd = (b << 3) & 0xe0;
      len = ((b & 3) << 8) | g_rom[p++];
    }
    len++;
    if (cmd == 0x00) {
      p += len;
    } else if (cmd & 0x80) {
      if (p + 2 > g_rom_size) return 0;
      size_t from = g_rom[p] | g_rom[p + 1] << 8;
      p += 2;
      if (from >= out) return 0;
    } else if ((cmd & 0x40) == 0) {
      p += 1;
    } else if ((cmd & 0x20) == 0) {
      p += 2;
    } else {
      p += 1;
    }
    out += len;
    if (out > 0x1000) return 0;
  }
  return 0;
}

// A growing buffer the extracted assets are appended to.
typedef struct { uint8 *p; size_t n, cap; } Buf;

static bool BufAppend(Buf *b, const void *data, size_t n) {
  if (b->n + n > b->cap) {
    size_t cap = b->cap ? b->cap * 2 : 1 << 18;
    while (cap < b->n + n) cap *= 2;
    uint8 *np = realloc(b->p, cap);
    if (!np) return false;
    b->p = np;
    b->cap = cap;
  }
  memcpy(b->p + b->n, data, n);
  b->n += n;
  return true;
}

typedef struct { size_t off, size; } Span;

static bool AddRaw(Buf *b, Span *s, uint32 off, size_t n) {
  if (off + n > g_rom_size) return false;
  while (b->n & 3) BufAppend(b, "", 1);  // keep uint16 data aligned
  s->off = b->n;
  s->size = n;
  return BufAppend(b, g_rom + off, n);
}

// The packed array format FindIndexInMemblk reads: end offsets of all but the
// last element (uint16, or uint32 with 8192 added to the count), the elements
// back to back, then the element count minus one.
static bool AddPacked(Buf *b, Span *s, const uint32 *offs, const size_t *lens, int count) {
  size_t total = 0;
  for (int i = 0; i < count; i++) total += lens[i];
  bool wide = total >= 65536;
  while (b->n & 3) BufAppend(b, "", 1);
  s->off = b->n;
  size_t end = 0;
  for (int i = 0; i < count - 1; i++) {
    end += lens[i];
    if (wide) {
      uint32 v = (uint32)end;
      if (!BufAppend(b, &v, 4)) return false;
    } else {
      uint16 v = (uint16)end;
      if (!BufAppend(b, &v, 2)) return false;
    }
  }
  for (int i = 0; i < count; i++) {
    if (offs[i] + lens[i] > g_rom_size || !BufAppend(b, g_rom + offs[i], lens[i]))
      return false;
  }
  uint16 n = (uint16)(count - 1 + (wide ? 8192 : 0));
  if (!BufAppend(b, &n, 2)) return false;
  s->size = b->n - s->off;
  return true;
}

// Builds the second screen's assets from rom (an unheadered Japanese
// 1.0-based ROM). Does nothing when zelda3_assets.dat already provided them.
bool SS_LoadAssetsFromRom(const uint8 *rom, size_t size) {
  if (g_asset_ptrs[kAsset_OverworldMapGfx] || size < 0x100000)
    return false;
  g_rom = rom;
  g_rom_size = size;

  // The graphics pointer tables: the first sprite packs are stored
  // uncompressed at fixed spots, which makes a good fingerprint.
  static const uint32 kFirstSpritePacks[12] = {
    0x10f000, 0x10f600, 0x10fc00, 0x118200, 0x118800, 0x118e00,
    0x119400, 0x119a00, 0x11a000, 0x11a600, 0x11ac00, 0x11b200,
  };
  uint32 ptrs[223];
  for (int i = 0; i < 223; i++)
    ptrs[i] = g_rom[kJp_GfxPtrBank + i] << 16 | g_rom[kJp_GfxPtrHi + i] << 8 | g_rom[kJp_GfxPtrLo + i];
  for (int i = 0; i < 12; i++)   // randomizers set the FastROM bit (bank 0x90 for 0x10)
    if ((ptrs[115 + i] & 0x7fffff) != kFirstSpritePacks[i]) return false;

  // The dungeon map tables: the gaps between the 14 floor-layout pointers
  // are the layout sizes, which pins the table down.
  static const uint8 kLayoutSizes[14] = {75, 125, 50, 75, 175, 75, 50, 75, 50, 200, 150, 75, 100, 200};
  for (int i = 0; i < 13; i++)
    if (RomWord(kJp_DungMapLayoutPtrs + i * 2 + 2) - RomWord(kJp_DungMapLayoutPtrs + i * 2) != kLayoutSizes[i])
      return false;

  Buf b = { 0 };
  Span sp[kNumberOfAssets] = { { 0 } };
  bool ok = true;

  uint32 offs[115];
  size_t lens[115];
  for (int i = 0; i < 108 && ok; i++) {
    offs[i] = SnesToFile(ptrs[115 + i]);
    lens[i] = i < 12 ? 0x600 : CompressedLength(offs[i]);
    ok = lens[i] != 0;
  }
  ok = ok && AddPacked(&b, &sp[kAsset_SprGfx], offs, lens, 108);
  for (int i = 0; i < 115 && ok; i++) {
    offs[i] = SnesToFile(ptrs[i]);
    lens[i] = CompressedLength(offs[i]);
    ok = lens[i] != 0;
  }
  ok = ok && AddPacked(&b, &sp[kAsset_BgGfx], offs, lens, 115);

  ok = ok && AddRaw(&b, &sp[kAsset_LinkGraphics], kJp_LinkGraphics, 0x7000);
  ok = ok && AddRaw(&b, &sp[kAsset_OverworldMapGfx], kJp_OverworldMapGfx, 0x4000);
  ok = ok && AddRaw(&b, &sp[kAsset_LightOverworldTilemap], kJp_LightOverworldTilemap, 4096);
  ok = ok && AddRaw(&b, &sp[kAsset_DarkOverworldTilemap], kJp_DarkOverworldTilemap, 1024);
  ok = ok && AddRaw(&b, &sp[kAsset_OverworldMapPaletteData], kJp_OverworldMapPalette, 256 * 2);
  ok = ok && AddRaw(&b, &sp[kAsset_PaletteArmorAndGloves], kJp_PaletteArmorAndGloves, 75 * 2);
  ok = ok && AddRaw(&b, &sp[kAsset_PalettePalaceMapBg], kJp_PalettePalaceMapBg, 96 * 2);
  ok = ok && AddRaw(&b, &sp[kAsset_PalettePalaceMapSpr], kJp_PalettePalaceMapSpr, 21 * 2);
  ok = ok && AddRaw(&b, &sp[kAsset_HudPalData], kJp_HudPalData, 64 * 2);

  // dungeon maps: per palace its floor layouts (5x5 room ids per floor, 0x0F
  // = no room) and one room-shape byte per room
  uint32 lay_offs[14], tile_offs[14];
  size_t lay_lens[14], tile_lens[14];
  for (int i = 0; i < 14 && ok; i++) {
    lay_offs[i] = SnesToFile(0x0a0000 | RomWord(kJp_DungMapLayoutPtrs + i * 2));
    lay_lens[i] = kLayoutSizes[i];
    tile_offs[i] = SnesToFile(0x0a0000 | RomWord(kJp_DungMapTilePtrs + i * 2));
    size_t rooms = 0;
    for (size_t k = 0; k < lay_lens[i] && lay_offs[i] + k < g_rom_size; k++)
      rooms += g_rom[lay_offs[i] + k] != 0x0f;
    tile_lens[i] = rooms;
  }
  ok = ok && AddPacked(&b, &sp[kAsset_DungMapFloorLayout], lay_offs, lay_lens, 14);
  ok = ok && AddPacked(&b, &sp[kAsset_DungMapTiles], tile_offs, tile_lens, 14);

  // The exit table only places the map marker when Link starts out inside
  // his house (or a state loads into a room), so it's optional: taken when
  // the room column lists Link's house (room $104) and every row holding a
  // room number has a real overworld screen. (Rows $1000 up are the game's
  // special entries and $FFFF is unused; lookups only ever match rooms.)
  bool exits = false;
  if (ok && kJp_ExitLinkX + kExitRows * 2 <= size) {
    for (int i = 0; i < kExitRows; i++)
      exits |= RomWord(kJp_ExitRooms + i * 2) == 0x104;
    for (int i = 0; i < kExitRows && exits; i++) {
      uint16 room = RomWord(kJp_ExitRooms + i * 2);
      if (room < 0x200 && g_rom[kJp_ExitScreenIndex + i] >= 0xa0)
        exits = false;
    }
    if (exits) {
      ok = AddRaw(&b, &sp[kAsset_ExitDataRooms], kJp_ExitRooms, kExitRows * 2) &&
           AddRaw(&b, &sp[kAsset_ExitDataScreenIndex], kJp_ExitScreenIndex, kExitRows) &&
           AddRaw(&b, &sp[kAsset_ExitDataXCoord], kJp_ExitLinkX, kExitRows * 2) &&
           AddRaw(&b, &sp[kAsset_ExitDataYCoord], kJp_ExitLinkY, kExitRows * 2);
    }
  }

  if (!ok) {
    free(b.p);
    return false;
  }
  // Publish the pointers last, the dungeon layout (what the Android view
  // polls to see whether the art is ready) at the very end.
  static const int kOrder[] = {
    kAsset_SprGfx, kAsset_BgGfx, kAsset_LinkGraphics, kAsset_OverworldMapGfx,
    kAsset_LightOverworldTilemap, kAsset_DarkOverworldTilemap, kAsset_OverworldMapPaletteData,
    kAsset_PaletteArmorAndGloves, kAsset_PalettePalaceMapBg, kAsset_PalettePalaceMapSpr,
    kAsset_HudPalData, kAsset_DungMapTiles, kAsset_DungMapFloorLayout,
  };
  g_ss_assets_from_rom = true;
  if (exits) {
    static const int kExitAssets[] = {
      kAsset_ExitDataRooms, kAsset_ExitDataScreenIndex, kAsset_ExitDataXCoord, kAsset_ExitDataYCoord,
    };
    for (size_t i = 0; i < sizeof(kExitAssets) / sizeof(kExitAssets[0]); i++) {
      int a = kExitAssets[i];
      g_asset_sizes[a] = (uint32)sp[a].size;
      g_asset_ptrs[a] = b.p + sp[a].off;
    }
  }
  for (size_t i = 0; i < sizeof(kOrder) / sizeof(kOrder[0]); i++) {
    int a = kOrder[i];
    g_asset_sizes[a] = (uint32)sp[a].size;
    g_asset_ptrs[a] = b.p + sp[a].off;
  }
  return true;  // b.p stays allocated for the life of the process
}
