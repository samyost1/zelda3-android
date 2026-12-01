package com.dishii.zelda3;

import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.Arrays;
import java.util.List;
import java.util.Map;

/**
 * Turns a seed from {@link AlttprClient} into a playable ROM, the same way
 * alttpr.com's page does it in the browser (resources/js/rom.js in
 * sporchia/alttp_vt_randomizer): Japanese 1.0 ROM → base BPS patch → resize →
 * the seed's byte patches → cosmetics (sprite, heart beep/colour, menu speed,
 * quickswap) → SNES header checksum. No android.* here, so it can be tested
 * on a desktop JVM.
 */
final class SeedBuilder {

    /** MD5 of the unheadered "Zelda no Densetsu - Kamigami no Triforce (Japan)" v1.0. */
    static final String JP10_MD5 = "03a63945398191337e896e5771f77173";

    private SeedBuilder() {}

    static final class Cosmetics {
        String heartSpeed = "half";      // off, double, normal, half, quarter
        String heartColor = "red";       // red, blue, green, yellow
        String menuSpeed = "normal";     // instant, fast, normal, slow
        boolean quickswap = false;
        boolean reduceFlashing = false;
        byte[] zspr;                     // null keeps the seed's own Link
    }

    static boolean isJp10(byte[] rom) {
        return JP10_MD5.equals(md5(rom));
    }

    static String md5(byte[] data) {
        try {
            byte[] d = MessageDigest.getInstance("MD5").digest(data);
            StringBuilder sb = new StringBuilder(32);
            for (byte b : d) sb.append(String.format("%02x", b & 0xff));
            return sb.toString();
        } catch (NoSuchAlgorithmException e) {
            throw new IllegalStateException(e);
        }
    }

    static byte[] build(byte[] jpRom, byte[] basePatch, Map<String, Object> seed, Cosmetics cos)
            throws BpsPatcher.BpsException {
        if (!BpsPatcher.matchesSource(jpRom, basePatch)) {
            throw new BpsPatcher.BpsException("The saved Japanese ROM doesn't match the randomizer's base patch.");
        }
        byte[] rom;
        try {
            rom = BpsPatcher.apply(jpRom, basePatch);
        } catch (RuntimeException e) {
            throw new BpsPatcher.BpsException("The base patch is damaged: " + e);
        }

        int size = Json.num(seed.get("size"), 2);
        if (size != 1 && size != 2 && size != 4) size = 2;
        if (rom.length != size * 1048576) rom = Arrays.copyOf(rom, size * 1048576);

        List<Object> patches = Json.arr(seed.get("patch"));
        if (patches == null) throw new BpsPatcher.BpsException("The seed has no patch data.");
        for (Object p : patches) {
            Map<String, Object> m = Json.obj(p);
            if (m == null) continue;
            for (Map.Entry<String, Object> e : m.entrySet()) {
                int off = Integer.parseInt(e.getKey());
                List<Object> bytes = Json.arr(e.getValue());
                if (bytes == null) continue;
                if (off < 0 || off + bytes.size() > rom.length) {
                    throw new BpsPatcher.BpsException("The seed writes past the end of the ROM.");
                }
                for (int i = 0; i < bytes.size(); i++) rom[off + i] = (byte) Json.num(bytes.get(i), 0);
            }
        }

        Map<String, Object> meta = Json.obj(Json.obj(seed.get("spoiler")) == null ? null
                : Json.obj(seed.get("spoiler")).get("meta"));
        String build = meta == null || meta.get("build") == null ? "" : Json.str(meta.get("build"));
        boolean tournament = meta != null && Boolean.TRUE.equals(meta.get("tournament"));
        boolean allowQuickswap = meta == null || !Boolean.FALSE.equals(meta.get("allow_quickswap"));

        if (cos.zspr != null) applySprite(rom, cos.zspr);
        setHeartSpeed(rom, cos.heartSpeed);
        setHeartColor(rom, cos.heartColor);
        setMenuSpeed(rom, cos.menuSpeed);
        // race seeds can forbid quickswap
        rom[0x18004b] = (byte) (cos.quickswap && (!tournament || allowQuickswap) ? 1 : 0);
        // music on (the site's default; "off" is for MSU-1 packs, which the
        // emulation mode doesn't play)
        if (build.compareTo("2019-08-01") > 0) rom[0x18021a] = 0;
        if (build.compareTo("2021-05-04") >= 0) rom[0x18017f] = (byte) (cos.reduceFlashing ? 1 : 0);
        updateChecksum(rom);
        return rom;
    }

    // ---- cosmetics (offsets and values from alttpr.com's rom.js) ----

    static void setHeartSpeed(byte[] rom, String speed) {
        int b;
        switch (speed) {
            case "off": b = 0x00; break;
            case "double": b = 0x10; break;
            case "half": b = 0x40; break;
            case "quarter": b = 0x80; break;
            default: b = 0x20; break;   // normal
        }
        rom[0x180033] = (byte) b;
    }

    static void setHeartColor(byte[] rom, String color) {
        int version = rom[0x7FE2] & 0xff;
        if (version <= 0x03 || version == 0xFF) {
            int b = 0x24, fileByte = 0x05;   // red
            switch (color) {
                case "blue": b = 0x2c; fileByte = 0x0d; break;
                case "green": b = 0x3c; fileByte = 0x19; break;
                case "yellow": b = 0x28; fileByte = 0x09; break;
                default: break;
            }
            for (int a = 0x6fa1e; a <= 0x6fa30; a += 2) rom[a] = (byte) b;
            rom[0x65561] = (byte) fileByte;
        } else {
            int b = 0;
            switch (color) {
                case "blue": b = 1; break;
                case "green": b = 2; break;
                case "yellow": b = 3; break;
                default: break;
            }
            rom[0x187020] = (byte) b;
        }
    }

    static void setMenuSpeed(byte[] rom, String speed) {
        boolean instant = "instant".equals(speed);
        int b;
        switch (speed) {
            case "instant": b = 0xe8; break;
            case "fast": b = 0x10; break;
            case "slow": b = 0x04; break;
            default: b = 0x08; break;   // normal
        }
        rom[0x180048] = (byte) b;
        rom[0x6dd9a] = (byte) (instant ? 0x20 : 0x11);
        rom[0x6df2a] = (byte) (instant ? 0x20 : 0x12);
        rom[0x6e0e9] = (byte) (instant ? 0x20 : 0x12);
    }

    /** Check that {@code data} is a ZSPR file we can apply. */
    static boolean isZspr(byte[] data) {
        return data != null && data.length > 0x20 && data[0] == 'Z' && data[1] == 'S'
                && data[2] == 'P' && data[3] == 'R';
    }

    static void applySprite(byte[] rom, byte[] zspr) throws BpsPatcher.BpsException {
        if (!isZspr(zspr)) throw new BpsPatcher.BpsException("That sprite isn't a ZSPR file.");
        long gfx = u32(zspr, 9);
        long pal = u32(zspr, 15);
        if (pal + 124 > zspr.length || (gfx != 0xFFFFFFFFL && gfx + 0x7000 > zspr.length)) {
            throw new BpsPatcher.BpsException("That sprite file is damaged.");
        }

        // The sprite's author goes in the credits, but only on builds whose
        // credits line is where we expect it (older builds moved code there).
        if ((rom[0x118000] & 0xff) == 0x02 && (rom[0x118001] & 0xff) == 0x37
                && (rom[0x11801E] & 0xff) == 0x02 && (rom[0x11801F] & 0xff) == 0x37) {
            int idx = 0x1D, junk = 2;
            // skip the UTF-16 display name and author
            while (idx + 1 < zspr.length && idx < gfx && junk > 0) {
                if (zspr[idx] == 0 && zspr[idx + 1] == 0) junk--;
                idx += 2;
            }
            StringBuilder author = new StringBuilder();
            while (idx < zspr.length && idx < gfx && zspr[idx] != 0) author.append((char) (zspr[idx++] & 0xff));
            String a = author.length() > 28 ? author.substring(0, 28) : author.toString();
            int left = (28 - a.length()) / 2;
            StringBuilder line = new StringBuilder();
            for (int i = 0; i < left; i++) line.append(' ');
            line.append(a.toUpperCase());
            while (line.length() < 28) line.append(' ');
            for (int i = 0; i < 28; i++) {
                int[] t = creditTile(line.charAt(i));
                rom[0x118002 + i] = (byte) t[0];
                rom[0x118020 + i] = (byte) t[1];
            }
        }

        if (gfx != 0xFFFFFFFFL) System.arraycopy(zspr, (int) gfx, rom, 0x80000, 0x7000);
        System.arraycopy(zspr, (int) pal, rom, 0xdd308, 120);
        System.arraycopy(zspr, (int) pal + 120, rom, 0xdedf5, 4);   // gloves
    }

    private static int[] creditTile(char c) {
        if (c >= '0' && c <= '9') return new int[] {0x53 + (c - '0'), 0x79 + (c - '0')};
        if (c >= 'A' && c <= 'Z') return new int[] {0x5D + (c - 'A'), 0x83 + (c - 'A')};
        switch (c) {
            case '\'': return new int[] {0xD9, 0xEC};
            case '.': return new int[] {0xDC, 0xEF};
            case '/': return new int[] {0xDB, 0xEE};
            case ':': return new int[] {0xDD, 0xF0};
            case '_': return new int[] {0xDE, 0xF1};
            default: return new int[] {0x9F, 0x9F};
        }
    }

    /** SNES header checksum over the whole ROM, as the site computes it. */
    static void updateChecksum(byte[] rom) {
        long sum = 0;
        for (int i = 0; i < rom.length; i++) {
            if (i >= 0x7fdc && i < 0x7fe0) continue;
            sum += rom[i] & 0xff;
        }
        int checksum = (int) ((sum + 0x1fe) & 0xffff);
        int inverse = checksum ^ 0xffff;
        rom[0x7fdc] = (byte) inverse;
        rom[0x7fdd] = (byte) (inverse >> 8);
        rom[0x7fde] = (byte) checksum;
        rom[0x7fdf] = (byte) (checksum >> 8);
    }

    private static long u32(byte[] b, int off) {
        return (b[off] & 0xffL) | ((b[off + 1] & 0xffL) << 8) | ((b[off + 2] & 0xffL) << 16)
                | ((b[off + 3] & 0xffL) << 24);
    }

    // ---- the five-icon code shown on the file select screen ----

    private static final String[] CODE_ITEMS = {
        "Bow", "Boomerang", "Hookshot", "Bombs", "Mushroom", "Magic Powder", "Ice Rod",
        "Pendant", "Bombos", "Ether", "Quake", "Lamp", "Hammer", "Shovel", "Flute",
        "Bug Net", "Book", "Bottle", "Green Potion", "Somaria", "Cape", "Mirror", "Boots",
        "Gloves", "Flippers", "Moon Pearl", "Shield", "Tunic", "Heart", "Map", "Compass",
        "Big Key",
    };

    /** The seed's hash code as item names, or null if the patch doesn't contain it. */
    static String[] code(Map<String, Object> seed) {
        int[] b = seekPatch(Json.arr(seed.get("patch")), 0x180215, 5);
        if (b == null) return null;
        String[] out = new String[5];
        for (int i = 0; i < 5; i++) {
            out[i] = b[i] >= 0 && b[i] < CODE_ITEMS.length ? CODE_ITEMS[b[i]] : "?";
        }
        return out;
    }

    private static int[] seekPatch(List<Object> patches, int addr, int len) {
        if (patches == null) return null;
        int[] out = new int[len];
        Arrays.fill(out, -1);
        for (Object p : patches) {
            Map<String, Object> m = Json.obj(p);
            if (m == null) continue;
            for (Map.Entry<String, Object> e : m.entrySet()) {
                int off = Integer.parseInt(e.getKey());
                List<Object> bytes = Json.arr(e.getValue());
                if (bytes == null) continue;
                for (int i = 0; i < len; i++) {
                    int k = addr + i - off;
                    if (k >= 0 && k < bytes.size()) out[i] = Json.num(bytes.get(k), 0);
                }
            }
        }
        for (int v : out) if (v < 0) return null;
        return out;
    }
}
