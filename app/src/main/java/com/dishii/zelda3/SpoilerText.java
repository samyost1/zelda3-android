package com.dishii.zelda3;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Map;

/**
 * Formats a seed's spoiler (the JSON alttpr.com returns) as plain text for
 * the bottom screen's SPOILER LOG panel. Lines starting with "# " are
 * section titles and "## " sub-titles; everything else is an entry. Handles
 * both spoiler styles the site produces: the item randomizer's
 * ("Sahasrahla:1": "PieceOfHeart:1") and the entrance randomizer's
 * ("Sahasrahla": "Piece of Heart", plus Entrances and Shops lists).
 */
final class SpoilerText {

    private SpoilerText() {}

    // shown first, in this order; the rest follow in the order the site sent them
    private static final List<String> FIRST = Arrays.asList("Special", "Bosses", "Equipped");
    private static final List<String> LAST = Arrays.asList("Shops", "Entrances", "playthrough");
    private static final List<String> SKIP = Arrays.asList("meta", "paths");

    static String format(Map<String, Object> seed, String[] code) {
        StringBuilder sb = new StringBuilder();
        String hash = Json.str(seed.get("hash"));
        Map<String, Object> spoiler = Json.obj(seed.get("spoiler"));
        Map<String, Object> meta = spoiler == null ? null : Json.obj(spoiler.get("meta"));

        sb.append("# Seed\n");
        if (meta != null && meta.get("name") != null) line(sb, "Name", Json.str(meta.get("name")));
        if (hash != null) {
            line(sb, "Hash", hash);
            line(sb, "Permalink", AlttprClient.BASE + "/h/" + hash);
        }
        if (code != null) line(sb, "Code", join(code));
        if (seed.get("generated") != null) line(sb, "Generated", Json.str(seed.get("generated")));

        if (meta != null) {
            sb.append("# Settings\n");
            for (Map.Entry<String, Object> e : meta.entrySet()) {
                String k = e.getKey();
                if (k.equals("name") || k.equals("notes") || k.equals("seed") || k.equals("world_id")
                        || k.equals("worlds") || k.equals("hash") || e.getValue() == null
                        || Json.obj(e.getValue()) != null || Json.arr(e.getValue()) != null) {
                    continue;
                }
                line(sb, prettyKey(k), prettyValue(Json.str(e.getValue())));
            }
        }

        boolean hasItems = false;
        if (spoiler != null) {
            for (String k : spoiler.keySet()) if (!SKIP.contains(k)) hasItems = true;
        }
        if (!hasItems) {
            sb.append("# No spoiler log\n");
            sb.append("This is a race seed, so the site doesn't share where the items are.\n");
            return sb.toString();
        }

        for (String k : FIRST) if (spoiler.containsKey(k)) section(sb, k, spoiler.get(k));
        for (Map.Entry<String, Object> e : spoiler.entrySet()) {
            String k = e.getKey();
            if (FIRST.contains(k) || LAST.contains(k) || SKIP.contains(k)) continue;
            section(sb, k, e.getValue());
        }
        for (String k : LAST) if (spoiler.containsKey(k)) section(sb, k, spoiler.get(k));
        return sb.toString();
    }

    private static void section(StringBuilder sb, String key, Object v) {
        if (key.equals("playthrough")) {
            sb.append("# Playthrough\n");
            Map<String, Object> m = Json.obj(v);
            if (m == null) return;
            for (Map.Entry<String, Object> e : m.entrySet()) {
                if (e.getKey().equals("longest_item_chain")) {
                    line(sb, "Longest item chain", Json.str(e.getValue()));
                    continue;
                }
                sb.append("## Sphere ").append(e.getKey()).append('\n');
                entries(sb, e.getValue());
            }
            return;
        }
        sb.append("# ").append(key.equals("Special") ? "Medallions and bottles" : key).append('\n');
        List<Object> list = Json.arr(v);
        if (list != null) {
            for (Object o : list) listEntry(sb, o);
            return;
        }
        entries(sb, v);
    }

    /** "location: item" lines; nested maps (a playthrough sphere's regions) are flattened. */
    private static void entries(StringBuilder sb, Object v) {
        Map<String, Object> m = Json.obj(v);
        if (m == null) {
            if (v != null) sb.append(clean(Json.str(v))).append('\n');
            return;
        }
        for (Map.Entry<String, Object> e : m.entrySet()) {
            if (Json.obj(e.getValue()) != null) {
                entries(sb, e.getValue());
            } else if (Json.arr(e.getValue()) == null) {
                line(sb, clean(e.getKey()), clean(Json.str(e.getValue())));
            }
        }
    }

    private static void listEntry(StringBuilder sb, Object o) {
        Map<String, Object> m = Json.obj(o);
        if (m == null) {
            if (o != null) sb.append(clean(Json.str(o))).append('\n');
            return;
        }
        if (m.containsKey("entrance") && m.containsKey("exit")) {
            String dir = Json.str(m.get("direction"));
            String arrow = "exit".equals(dir) ? " ← " : "both".equals(dir) ? " ⇄ " : " → ";
            sb.append(Json.str(m.get("entrance"))).append(arrow).append(Json.str(m.get("exit"))).append('\n');
            return;
        }
        if (m.containsKey("location")) {
            sb.append("## ").append(Json.str(m.get("location"))).append('\n');
            for (Map.Entry<String, Object> e : m.entrySet()) {
                if (!e.getKey().startsWith("item")) continue;
                Map<String, Object> item = Json.obj(e.getValue());
                if (item != null) {
                    sb.append(clean(Json.str(item.get("item"))));
                    if (item.get("price") != null) sb.append(" — ").append(Json.str(item.get("price")));
                    sb.append('\n');
                } else if (e.getValue() != null) {
                    sb.append(clean(Json.str(e.getValue()))).append('\n');
                }
            }
            return;
        }
        for (Map.Entry<String, Object> e : m.entrySet()) {
            line(sb, prettyKey(e.getKey()), clean(Json.str(e.getValue())));
        }
    }

    private static void line(StringBuilder sb, String k, String v) {
        sb.append(k).append(": ").append(v == null ? "" : v).append('\n');
    }

    private static String join(String[] parts) {
        StringBuilder sb = new StringBuilder();
        for (int i = 0; i < parts.length; i++) {
            if (i > 0) sb.append(", ");
            sb.append(parts[i]);
        }
        return sb.toString();
    }

    /** "ProgressiveGlove:1" -> "Progressive Glove"; names that already have spaces keep them. */
    static String clean(String s) {
        if (s == null) return "";
        s = s.replaceAll(":\\d+$", "");
        if (s.indexOf(' ') >= 0) return s;
        StringBuilder sb = new StringBuilder();
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            if (i > 0) {
                char p = s.charAt(i - 1);
                boolean split = (Character.isUpperCase(c) && Character.isLowerCase(p))
                        || (Character.isDigit(c) && Character.isLetter(p))
                        || (Character.isUpperCase(c) && i + 1 < s.length()
                            && Character.isUpperCase(p) && Character.isLowerCase(s.charAt(i + 1)));
                if (split) sb.append(' ');
            }
            sb.append(c);
        }
        return sb.toString();
    }

    private static String prettyKey(String k) {
        // enemizer.enemy_shuffle -> "Enemy shuffle", enemizer.boss_shuffle -> "Boss shuffle"
        String s = k.replace("enemizer.enemy_", "enemy ").replace("enemizer.", "")
                .replace('_', ' ').replace('.', ' ');
        return s.isEmpty() ? s : Character.toUpperCase(s.charAt(0)) + s.substring(1);
    }

    private static String prettyValue(String v) {
        if (v == null) return "";
        if (v.equals("true")) return "yes";
        if (v.equals("false")) return "no";
        return v.replace('_', ' ');
    }

    /** Split the formatted text back into lines (for drawing). */
    static List<String> lines(String text) {
        List<String> out = new ArrayList<>();
        for (String l : text.split("\n")) out.add(l);
        return out;
    }
}
