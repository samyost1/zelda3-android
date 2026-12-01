package com.dishii.zelda3;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.ComponentName;
import android.content.Intent;
import android.content.SharedPreferences;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.Color;
import android.graphics.Typeface;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.text.Editable;
import android.text.InputType;
import android.text.TextWatcher;
import android.util.Log;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.AdapterView;
import android.widget.ArrayAdapter;
import android.widget.Button;
import android.widget.CheckBox;
import android.widget.EditText;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ListView;
import android.widget.ProgressBar;
import android.widget.ScrollView;
import android.widget.Spinner;
import android.widget.TextView;

import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Random;

/**
 * Makes an ALttP Randomizer seed inside the app (issue #25): pick the options
 * (or one of alttpr.com's presets, or randomize them), a sprite and the
 * cosmetics, and the seed is generated through alttpr.com's API and patched
 * onto the Japanese 1.0 ROM here on the device. "Play" saves it as
 * randomizer.sfc, saves its spoiler log for the bottom screen, and restarts
 * into the game.
 */
public class SeedActivity extends Activity {

    private static final String TAG = "Zelda3Seed";

    /** The clean Japanese 1.0 ROM every seed is built from, kept after the first pick. */
    static final String JP_ROM = "alttp_jp10.sfc";
    /** The running seed's spoiler log, shown by the bottom screen's SPOILER LOG row. */
    static final String SPOILER_FILE = "randomizer_spoiler.txt";
    private static final String EMULATOR_ROM = "randomizer.sfc";
    private static final String CACHE_DIR = "alttpr_cache";
    private static final String PREFS = "seedgen";
    private static final int REQUEST_PICK_JP = 2001;

    // The site's option groups (keys of /randomizer/settings), in the order shown.
    private static final String[][] OPTIONS = {
        {"world_state", "World state"},
        {"goal", "Goal"},
        {"tower_open", "Crystals to open Ganon's Tower"},
        {"ganon_open", "Crystals to beat Ganon"},
        {"weapons", "Swords"},
        {"item_placement", "Item placement"},
        {"dungeon_items", "Dungeon items"},
        {"accessibility", "Accessibility"},
        {"glitches_required", "Glitches required"},
        {"item_pool", "Item pool"},
        {"item_functionality", "Item functionality"},
        {"entrance_shuffle", "Entrance shuffle"},
        {"boss_shuffle", "Boss shuffle"},
        {"enemy_shuffle", "Enemy shuffle"},
        {"enemy_damage", "Enemy damage"},
        {"enemy_health", "Enemy health"},
        {"pot_shuffle", "Pot shuffle"},
        {"hints", "Hints"},
    };

    private static final String[] HEART_COLORS = {"red", "blue", "green", "yellow"};
    private static final String[] HEART_COLOR_LABELS = {"Red", "Blue", "Green", "Yellow"};
    private static final String[] HEART_SPEEDS = {"half", "quarter", "normal", "double", "off"};
    private static final String[] HEART_SPEED_LABELS = {"Half", "Quarter", "Normal", "Double", "Off"};
    private static final String[] MENU_SPEEDS = {"normal", "fast", "instant", "slow"};
    private static final String[] MENU_SPEED_LABELS = {"Normal", "Fast", "Instant", "Slow"};

    private static final String SPRITE_LINK = "Link";
    private static final String SPRITE_RANDOM = "Random";

    private final Handler main = new Handler(Looper.getMainLooper());
    private SharedPreferences prefs;

    private Map<String, Object> settings;
    private final Map<String, Spinner> optionSpinners = new LinkedHashMap<>();
    private final Map<String, List<String>> optionValues = new HashMap<>();
    private Spinner presetSpinner;
    private final List<String> presetKeys = new ArrayList<>();

    private CheckBox raceBox, quickswapBox, flashingBox;
    private Spinner heartColorSpinner, heartSpeedSpinner, menuSpeedSpinner;
    private Button spriteButton;
    private ImageView spritePreview;
    private String spriteName, spriteFile, spritePreviewUrl;
    private List<Object> sprites;

    private TextView romStatus, statusView, resultView;
    private Button generateButton, loadButton, playButton, jpButton;
    private EditText hashInput;
    private ProgressBar spinner;
    private boolean working;

    // the last seed built, written out only when Play is pressed
    private byte[] pendingRom;
    private String pendingSpoiler;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        CrashLog.install(this);
        prefs = getSharedPreferences(PREFS, MODE_PRIVATE);
        settings = loadSettings();
        spriteName = prefs.getString("sprite_name", SPRITE_LINK);
        spriteFile = prefs.getString("sprite_file", null);
        spritePreviewUrl = prefs.getString("sprite_preview", null);
        buildUi();
        refreshRomStatus();
        refreshSettingsInBackground();
        if (spritePreviewUrl != null) loadPreview(spritePreviewUrl);
    }

    private File filesDir() throws IOException {
        File dir = getExternalFilesDir(null);
        if (dir == null) throw new IOException("external storage unavailable");
        dir.mkdirs();
        return dir;
    }

    private File cacheDir() throws IOException {
        return new File(filesDir(), CACHE_DIR);
    }

    // ---- option lists ----

    /** The site's option lists: cached copy from the last visit, else the one bundled with the app. */
    private Map<String, Object> loadSettings() {
        try {
            File f = new File(cacheDir(), "settings.json");
            if (f.isFile()) return Json.parseObject(new String(AlttprClient.readFile(f), "UTF-8"));
        } catch (Exception e) {
            Log.w(TAG, "cached settings unreadable", e);
        }
        try {
            InputStream in = getAssets().open("alttpr_settings.json");
            try {
                return Json.parseObject(new String(AlttprClient.readAll(in), "UTF-8"));
            } finally {
                in.close();
            }
        } catch (Exception e) {
            Log.e(TAG, "bundled settings unreadable", e);
            return new LinkedHashMap<>();
        }
    }

    /** Fetch the current option lists for next time (the site adds options now and then). */
    private void refreshSettingsInBackground() {
        new Thread(new Runnable() {
            @Override
            public void run() {
                try {
                    Map<String, Object> fresh = AlttprClient.fetchSettings();
                    File dir = cacheDir();
                    dir.mkdirs();
                    AlttprClient.writeFileAtomic(new File(dir, "settings.json"),
                            Json.write(fresh).getBytes("UTF-8"));
                } catch (Exception e) {
                    Log.i(TAG, "couldn't refresh settings: " + e);
                }
            }
        }, "seed-settings").start();
    }

    // ---- UI (built in code like SetupActivity: no layout/androidx deps) ----

    private void buildUi() {
        int pad = dp(20);
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(pad, pad, pad, pad);
        root.setBackgroundColor(Color.parseColor("#101018"));

        TextView title = text("New randomizer seed", 24, Color.WHITE);
        title.setGravity(Gravity.CENTER);
        root.addView(title);
        TextView blurb = text("Seeds are generated by alttpr.com (so this needs an internet connection) "
                + "and patched onto your Japanese ROM here on the device.", 14, Color.parseColor("#C8C8D0"));
        blurb.setGravity(Gravity.CENTER);
        root.addView(blurb, margins(0, dp(8), 0, 0));

        // base ROM
        root.addView(header("Japanese ROM"));
        romStatus = text("", 15, Color.parseColor("#C8C8D0"));
        root.addView(romStatus);
        jpButton = button("Select the Japanese 1.0 ROM", new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                pickJpRom();
            }
        });
        root.addView(jpButton, margins(0, dp(6), 0, 0));

        // game options
        root.addView(header("Seed options"));
        presetKeys.clear();
        List<String> presetLabels = new ArrayList<>();
        presetKeys.add("custom");
        presetLabels.add("Custom");
        Map<String, Object> presets = Json.obj(settings.get("presets"));
        if (presets != null) {
            for (String k : presets.keySet()) {
                if (k.equals("custom") || Json.obj(presets.get(k)) == null) continue;
                presetKeys.add(k);
                presetLabels.add(Character.toUpperCase(k.charAt(0)) + k.substring(1));
            }
        }
        presetSpinner = spinner(presetLabels);
        root.addView(row("Preset", presetSpinner));

        for (String[] opt : OPTIONS) {
            Map<String, Object> values = Json.obj(settings.get(opt[0]));
            if (values == null) continue;
            List<String> keys = new ArrayList<>(), labels = new ArrayList<>();
            for (Map.Entry<String, Object> e : values.entrySet()) {
                keys.add(e.getKey());
                String label = Json.str(e.getValue());
                labels.add(label.isEmpty() ? e.getKey() : Character.toUpperCase(label.charAt(0)) + label.substring(1));
            }
            Spinner sp = spinner(labels);
            optionSpinners.put(opt[0], sp);
            optionValues.put(opt[0], keys);
            root.addView(row(opt[1], sp));
        }
        restoreOptions();

        presetSpinner.setOnItemSelectedListener(new AdapterView.OnItemSelectedListener() {
            @Override
            public void onItemSelected(AdapterView<?> parent, View view, int position, long id) {
                String key = presetKeys.get(position);
                if (!key.equals("custom") && !matchesPreset(key)) applyPreset(key);
            }

            @Override
            public void onNothingSelected(AdapterView<?> parent) {}
        });
        AdapterView.OnItemSelectedListener optionChanged = new AdapterView.OnItemSelectedListener() {
            @Override
            public void onItemSelected(AdapterView<?> parent, View view, int position, long id) {
                syncPreset();
            }

            @Override
            public void onNothingSelected(AdapterView<?> parent) {}
        };
        for (Spinner sp : optionSpinners.values()) sp.setOnItemSelectedListener(optionChanged);

        root.addView(button("Randomize settings", new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                randomizeOptions();
            }
        }), margins(0, dp(8), 0, 0));

        raceBox = checkBox("Race seed (no spoiler log)", prefs.getBoolean("race", false));
        root.addView(raceBox, margins(0, dp(6), 0, 0));

        // look
        root.addView(header("Look"));
        LinearLayout spriteRow = new LinearLayout(this);
        spriteRow.setOrientation(LinearLayout.HORIZONTAL);
        spriteRow.setGravity(Gravity.CENTER_VERTICAL);
        TextView spriteLabel = text("Sprite", 15, Color.WHITE);
        spriteRow.addView(spriteLabel, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1));
        spritePreview = new ImageView(this);
        spritePreview.setScaleType(ImageView.ScaleType.FIT_CENTER);
        spriteRow.addView(spritePreview, new LinearLayout.LayoutParams(dp(48), dp(64)));
        spriteButton = button(spriteLabelText(), new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                showSpritePicker();
            }
        });
        spriteRow.addView(spriteButton, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1));
        root.addView(spriteRow, margins(0, dp(4), 0, 0));

        heartColorSpinner = spinner(java.util.Arrays.asList(HEART_COLOR_LABELS));
        heartColorSpinner.setSelection(indexOf(HEART_COLORS, prefs.getString("heart_color", "red")));
        root.addView(row("Heart color", heartColorSpinner));
        heartSpeedSpinner = spinner(java.util.Arrays.asList(HEART_SPEED_LABELS));
        heartSpeedSpinner.setSelection(indexOf(HEART_SPEEDS, prefs.getString("heart_speed", "half")));
        root.addView(row("Low health beep", heartSpeedSpinner));
        menuSpeedSpinner = spinner(java.util.Arrays.asList(MENU_SPEED_LABELS));
        menuSpeedSpinner.setSelection(indexOf(MENU_SPEEDS, prefs.getString("menu_speed", "normal")));
        root.addView(row("Menu speed", menuSpeedSpinner));
        quickswapBox = checkBox("Item quickswap (L/R)", prefs.getBoolean("quickswap", false));
        root.addView(quickswapBox);
        flashingBox = checkBox("Reduce flashing", prefs.getBoolean("flashing", false));
        root.addView(flashingBox);

        // go
        generateButton = button("Generate seed", new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                startGenerate(null);
            }
        });
        generateButton.setTextSize(TypedValue.COMPLEX_UNIT_SP, 18);
        root.addView(generateButton, margins(0, dp(20), 0, 0));

        root.addView(header("Or play a shared seed"));
        LinearLayout hashRow = new LinearLayout(this);
        hashRow.setOrientation(LinearLayout.HORIZONTAL);
        hashInput = new EditText(this);
        hashInput.setHint("alttpr.com/h/… link or hash");
        hashInput.setSingleLine(true);
        hashInput.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_URI);
        hashInput.setTextColor(Color.WHITE);
        hashInput.setHintTextColor(Color.parseColor("#80808C"));
        hashRow.addView(hashInput, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1));
        loadButton = button("Load", new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                String hash = AlttprClient.hashFromInput(hashInput.getText().toString());
                if (hash == null) {
                    setStatus("Paste a seed's permalink (alttpr.com/h/…) or its hash.", true);
                    return;
                }
                startGenerate(hash);
            }
        });
        hashRow.addView(loadButton);
        root.addView(hashRow);

        spinner = new ProgressBar(this);
        spinner.setVisibility(View.GONE);
        root.addView(spinner, margins(0, dp(16), 0, 0));
        statusView = text("", 15, Color.parseColor("#C8C8D0"));
        statusView.setGravity(Gravity.CENTER);
        root.addView(statusView, margins(0, dp(8), 0, 0));
        resultView = text("", 15, Color.parseColor("#B9F6CA"));
        resultView.setGravity(Gravity.CENTER);
        resultView.setTextIsSelectable(true);
        root.addView(resultView, margins(0, dp(8), 0, 0));
        playButton = button("Play this seed", new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                play();
            }
        });
        playButton.setTextSize(TypedValue.COMPLEX_UNIT_SP, 18);
        playButton.setVisibility(View.GONE);
        root.addView(playButton, margins(0, dp(8), 0, dp(24)));

        ScrollView scroll = new ScrollView(this);
        scroll.setBackgroundColor(Color.parseColor("#101018"));
        // keep the form readable on wide screens
        LinearLayout outer = new LinearLayout(this);
        outer.setGravity(Gravity.CENTER_HORIZONTAL);
        outer.addView(root, new LinearLayout.LayoutParams(Math.min(dp(640),
                getResources().getDisplayMetrics().widthPixels), ViewGroup.LayoutParams.WRAP_CONTENT));
        scroll.addView(outer);
        setContentView(scroll);
    }

    private void refreshRomStatus() {
        boolean ok = false;
        try {
            File f = new File(filesDir(), JP_ROM);
            ok = f.isFile() && f.length() == 1048576;
        } catch (IOException ignored) {
        }
        romStatus.setText(ok ? "Ready: Zelda no Densetsu - Kamigami no Triforce (Japan) v1.0"
                : "Needed once: select your unheadered or headered “Zelda no Densetsu - Kamigami no "
                + "Triforce (Japan)” v1.0 ROM. The app keeps a copy to build seeds from.");
        romStatus.setTextColor(ok ? Color.parseColor("#B9F6CA") : Color.parseColor("#FFD180"));
        jpButton.setText(ok ? "Use a different Japanese ROM" : "Select the Japanese 1.0 ROM");
    }

    // ---- presets and options ----

    private String selected(String opt) {
        Spinner sp = optionSpinners.get(opt);
        List<String> keys = optionValues.get(opt);
        if (sp == null || keys == null) return null;
        int i = sp.getSelectedItemPosition();
        return i >= 0 && i < keys.size() ? keys.get(i) : null;
    }

    private void select(String opt, String value) {
        Spinner sp = optionSpinners.get(opt);
        List<String> keys = optionValues.get(opt);
        if (sp == null || keys == null || value == null) return;
        int i = keys.indexOf(value);
        if (i >= 0 && sp.getSelectedItemPosition() != i) sp.setSelection(i);
    }

    /** Values a preset doesn't list (presets leave out pot shuffle). */
    private static String presetDefault(String opt) {
        return opt.equals("pot_shuffle") ? "off" : null;
    }

    private boolean matchesPreset(String preset) {
        Map<String, Object> p = Json.obj(Json.obj(settings.get("presets")) == null ? null
                : Json.obj(settings.get("presets")).get(preset));
        if (p == null) return false;
        for (String opt : optionSpinners.keySet()) {
            String want = p.containsKey(opt) ? Json.str(p.get(opt)) : presetDefault(opt);
            if (want != null && !want.equals(selected(opt))) return false;
        }
        return true;
    }

    private void applyPreset(String preset) {
        Map<String, Object> p = Json.obj(Json.obj(settings.get("presets")).get(preset));
        if (p == null) return;
        for (String opt : optionSpinners.keySet()) {
            select(opt, p.containsKey(opt) ? Json.str(p.get(opt)) : presetDefault(opt));
        }
    }

    /** Show the preset the options match, or Custom once they're changed. */
    private void syncPreset() {
        int want = 0;
        for (int i = 1; i < presetKeys.size(); i++) {
            if (matchesPreset(presetKeys.get(i))) {
                want = i;
                break;
            }
        }
        if (presetSpinner.getSelectedItemPosition() != want) presetSpinner.setSelection(want);
    }

    private void restoreOptions() {
        String preset = prefs.getString("preset", "default");
        boolean any = false;
        for (String opt : optionSpinners.keySet()) {
            String v = prefs.getString("opt_" + opt, null);
            if (v != null) {
                select(opt, v);
                any = true;
            }
        }
        if (!any && presetKeys.contains(preset)) applyPreset(preset);
        int i = presetKeys.indexOf(preset);
        presetSpinner.setSelection(i >= 0 && (!any || matchesPreset(preset)) ? i : 0);
    }

    private void randomizeOptions() {
        Random rnd = new Random();
        for (Map.Entry<String, List<String>> e : optionValues.entrySet()) {
            String opt = e.getKey();
            // keep the player's glitch logic: a random glitched seed would be unplayable for most
            if (opt.equals("glitches_required")) continue;
            List<String> pool = new ArrayList<>(e.getValue());
            pool.remove("crowd_control");   // needs a Twitch Crowd Control setup
            if (!pool.isEmpty()) select(opt, pool.get(rnd.nextInt(pool.size())));
        }
        setStatus("Settings randomized. Tap Generate seed when you're ready.", false);
    }

    private Map<String, Object> buildRequest(boolean race) {
        Map<String, Object> m = new LinkedHashMap<>();
        m.put("glitches", or(selected("glitches_required"), "none"));
        m.put("item_placement", or(selected("item_placement"), "advanced"));
        m.put("dungeon_items", or(selected("dungeon_items"), "standard"));
        m.put("accessibility", or(selected("accessibility"), "items"));
        m.put("goal", or(selected("goal"), "ganon"));
        Map<String, Object> crystals = new LinkedHashMap<>();
        crystals.put("ganon", or(selected("ganon_open"), "7"));
        crystals.put("tower", or(selected("tower_open"), "7"));
        m.put("crystals", crystals);
        m.put("mode", or(selected("world_state"), "open"));
        m.put("entrances", or(selected("entrance_shuffle"), "none"));
        m.put("hints", or(selected("hints"), "on"));
        m.put("weapons", or(selected("weapons"), "randomized"));
        Map<String, Object> item = new LinkedHashMap<>();
        item.put("pool", or(selected("item_pool"), "normal"));
        item.put("functionality", or(selected("item_functionality"), "normal"));
        m.put("item", item);
        // a race seed hides its spoiler log; otherwise the site returns the full log
        m.put("tournament", race);
        m.put("spoilers", race ? "off" : "on");
        m.put("allow_quickswap", true);
        m.put("lang", "en");
        Map<String, Object> en = new LinkedHashMap<>();
        en.put("boss_shuffle", or(selected("boss_shuffle"), "none"));
        en.put("enemy_shuffle", or(selected("enemy_shuffle"), "none"));
        en.put("enemy_damage", or(selected("enemy_damage"), "default"));
        en.put("enemy_health", or(selected("enemy_health"), "default"));
        en.put("pot_shuffle", or(selected("pot_shuffle"), "off"));
        m.put("enemizer", en);
        return m;
    }

    private static String or(String v, String def) {
        return v == null ? def : v;
    }

    private void saveChoices() {
        SharedPreferences.Editor e = prefs.edit();
        for (String opt : optionSpinners.keySet()) e.putString("opt_" + opt, selected(opt));
        e.putString("preset", presetKeys.get(Math.max(0, presetSpinner.getSelectedItemPosition())));
        e.putBoolean("race", raceBox.isChecked());
        e.putString("heart_color", HEART_COLORS[heartColorSpinner.getSelectedItemPosition()]);
        e.putString("heart_speed", HEART_SPEEDS[heartSpeedSpinner.getSelectedItemPosition()]);
        e.putString("menu_speed", MENU_SPEEDS[menuSpeedSpinner.getSelectedItemPosition()]);
        e.putBoolean("quickswap", quickswapBox.isChecked());
        e.putBoolean("flashing", flashingBox.isChecked());
        e.putString("sprite_name", spriteName);
        e.putString("sprite_file", spriteFile);
        e.putString("sprite_preview", spritePreviewUrl);
        e.apply();
    }

    // ---- generating ----

    /** Generate a new seed, or with a hash load that existing seed instead. */
    private void startGenerate(final String hash) {
        if (working) return;
        final byte[] jp;
        try {
            File f = new File(filesDir(), JP_ROM);
            jp = f.isFile() ? AlttprClient.readFile(f) : null;
        } catch (IOException e) {
            setStatus("Couldn't read the saved Japanese ROM: " + e.getMessage(), true);
            return;
        }
        if (jp == null) {
            setStatus("Select your Japanese 1.0 ROM first (see the top of this screen).", true);
            return;
        }
        saveChoices();
        final Map<String, Object> request = hash == null ? buildRequest(raceBox.isChecked()) : null;
        final SeedBuilder.Cosmetics cos = new SeedBuilder.Cosmetics();
        cos.heartColor = HEART_COLORS[heartColorSpinner.getSelectedItemPosition()];
        cos.heartSpeed = HEART_SPEEDS[heartSpeedSpinner.getSelectedItemPosition()];
        cos.menuSpeed = MENU_SPEEDS[menuSpeedSpinner.getSelectedItemPosition()];
        cos.quickswap = quickswapBox.isChecked();
        cos.reduceFlashing = flashingBox.isChecked();
        final String wantSprite = spriteName, wantSpriteFile = spriteFile;

        setWorking(true);
        pendingRom = null;
        pendingSpoiler = null;
        playButton.setVisibility(View.GONE);
        resultView.setText("");
        final AlttprClient.Progress progress = new AlttprClient.Progress() {
            @Override
            public void update(final String message) {
                main.post(new Runnable() {
                    @Override
                    public void run() {
                        setStatus(message, false);
                    }
                });
            }
        };
        new Thread(new Runnable() {
            @Override
            public void run() {
                String error = null, result = null;
                try {
                    Map<String, Object> seed;
                    if (hash != null) {
                        progress.update("Loading seed " + hash + "…");
                        seed = AlttprClient.retrieve(hash);
                    } else {
                        seed = AlttprClient.generate(request, progress);
                    }
                    String seedHash = Json.str(seed.get("hash"));
                    byte[] bps = AlttprClient.basePatch(seedHash, cacheDir(), progress);
                    String usedSprite = wantSprite;
                    if (!SPRITE_LINK.equals(wantSprite)) {
                        progress.update("Getting the sprite…");
                        String[] pick = resolveSprite(wantSprite, wantSpriteFile);
                        usedSprite = pick[0];
                        cos.zspr = pick[1] == null ? null : spriteData(pick[1]);
                    }
                    progress.update("Building the ROM…");
                    byte[] rom = SeedBuilder.build(jp, bps, seed, cos);
                    String[] code = SeedBuilder.code(seed);
                    pendingSpoiler = SpoilerText.format(seed, code);
                    pendingRom = rom;
                    StringBuilder sb = new StringBuilder("Seed ready: ").append(seedHash);
                    if (code != null) {
                        sb.append("\nCode: ");
                        for (int i = 0; i < code.length; i++) sb.append(i > 0 ? ", " : "").append(code[i]);
                    }
                    sb.append("\nSprite: ").append(usedSprite);
                    sb.append("\n").append(AlttprClient.BASE).append("/h/").append(seedHash);
                    result = sb.toString();
                } catch (BpsPatcher.BpsException e) {
                    error = e.getMessage();
                } catch (java.net.UnknownHostException e) {
                    error = "Couldn't reach alttpr.com. Check the internet connection.";
                } catch (IOException e) {
                    Log.e(TAG, "seed failed", e);
                    error = "alttpr.com: " + e.getMessage();
                } catch (Exception e) {
                    Log.e(TAG, "seed failed", e);
                    error = "Something went wrong: " + e;
                }
                final String err = error, res = result;
                main.post(new Runnable() {
                    @Override
                    public void run() {
                        setWorking(false);
                        if (err != null) {
                            setStatus(err, true);
                        } else {
                            setStatus("", false);
                            resultView.setText(res);
                            playButton.setVisibility(View.VISIBLE);
                        }
                    }
                });
            }
        }, "seed-generate").start();
    }

    /** Save the seed as the emulated ROM and restart into it. */
    private void play() {
        if (pendingRom == null) return;
        try {
            File dir = filesDir();
            AlttprClient.writeFileAtomic(new File(dir, EMULATOR_ROM), pendingRom);
            AlttprClient.writeFileAtomic(new File(dir, SPOILER_FILE), pendingSpoiler.getBytes("UTF-8"));
            SetupActivity.setIniGeneral(this, dir, "EmulatorRom", EMULATOR_ROM);
        } catch (IOException e) {
            setStatus("Couldn't save the seed: " + e.getMessage(), true);
            return;
        }
        // The bottom screen re-applies randomizer settings changed there
        // (quickswap, heart color...); a new seed keeps the look picked here.
        SharedPreferences.Editor ss = getSharedPreferences("secondscreen", MODE_PRIVATE).edit();
        for (int id = 0; id < 5; id++) ss.remove("rando_" + id);
        ss.commit();
        // The game (if running) can't switch ROMs in place, so start over in a
        // fresh process; SetupActivity then boots straight into the new seed.
        Intent restart = Intent.makeRestartActivityTask(new ComponentName(this, SetupActivity.class));
        startActivity(restart);
        Runtime.getRuntime().exit(0);
    }

    // ---- sprites ----

    private String spriteLabelText() {
        return SPRITE_RANDOM.equals(spriteName) ? "Random sprite" : spriteName;
    }

    /** The sprite list, cached for a week. */
    private List<Object> loadSprites() throws IOException {
        File f = new File(cacheDir(), "sprites.json");
        boolean fresh = f.isFile() && System.currentTimeMillis() - f.lastModified() < 7L * 24 * 3600 * 1000;
        if (!fresh) {
            try {
                List<Object> list = AlttprClient.fetchSprites();
                f.getParentFile().mkdirs();
                AlttprClient.writeFileAtomic(f, Json.write(list).getBytes("UTF-8"));
                return list;
            } catch (IOException e) {
                if (!f.isFile()) throw e;
            }
        }
        List<Object> list = Json.arr(Json.parse(new String(AlttprClient.readFile(f), "UTF-8")));
        if (list == null) throw new IOException("sprite list unreadable");
        return list;
    }

    /** {display name, zspr URL or null}; picks one for "Random". */
    private String[] resolveSprite(String name, String file) throws IOException {
        if (!SPRITE_RANDOM.equals(name)) return new String[] {name, file};
        List<Object> list = sprites != null ? sprites : loadSprites();
        if (list.isEmpty()) return new String[] {SPRITE_LINK, null};
        Map<String, Object> s = Json.obj(list.get(new Random().nextInt(list.size())));
        String n = Json.str(s.get("name"));
        return new String[] {n, SPRITE_LINK.equals(n) ? null : Json.str(s.get("file"))};
    }

    /** A sprite's .zspr, downloaded once and kept in the cache folder. */
    private byte[] spriteData(String url) throws IOException {
        String base = url.substring(url.lastIndexOf('/') + 1).replaceAll("[^A-Za-z0-9._-]", "_");
        File f = new File(new File(cacheDir(), "sprites"), base);
        if (f.isFile() && f.length() > 0) return AlttprClient.readFile(f);
        byte[] data = AlttprClient.download(url);
        if (!SeedBuilder.isZspr(data)) throw new IOException("the sprite download was damaged");
        f.getParentFile().mkdirs();
        AlttprClient.writeFileAtomic(f, data);
        return data;
    }

    private void showSpritePicker() {
        if (sprites != null) {
            openSpriteDialog();
            return;
        }
        setStatus("Loading sprites…", false);
        new Thread(new Runnable() {
            @Override
            public void run() {
                List<Object> list = null;
                String err = null;
                try {
                    list = loadSprites();
                } catch (IOException e) {
                    err = "Couldn't load the sprite list from alttpr.com.";
                }
                final List<Object> result = list;
                final String error = err;
                main.post(new Runnable() {
                    @Override
                    public void run() {
                        if (error != null) {
                            setStatus(error, true);
                            return;
                        }
                        setStatus("", false);
                        sprites = result;
                        openSpriteDialog();
                    }
                });
            }
        }, "seed-sprites").start();
    }

    private void openSpriteDialog() {
        final Map<String, Map<String, Object>> byLabel = new LinkedHashMap<>();
        final List<String> labels = new ArrayList<>();
        labels.add("Link (original)");
        labels.add("Random sprite");
        for (Object o : sprites) {
            Map<String, Object> s = Json.obj(o);
            if (s == null || s.get("name") == null) continue;
            String label = Json.str(s.get("name")) + (s.get("author") != null ? " — " + Json.str(s.get("author")) : "");
            byLabel.put(label, s);
            labels.add(label);
        }

        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setPadding(dp(16), dp(8), dp(16), 0);
        EditText filter = new EditText(this);
        filter.setHint("Search " + (labels.size() - 2) + " sprites");
        filter.setSingleLine(true);
        box.addView(filter);
        ListView list = new ListView(this);
        final ArrayAdapter<String> adapter = new ArrayAdapter<>(this,
                android.R.layout.simple_list_item_1, labels);
        list.setAdapter(adapter);
        box.addView(list, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(320)));
        filter.addTextChangedListener(new TextWatcher() {
            @Override
            public void beforeTextChanged(CharSequence s, int start, int count, int after) {}

            @Override
            public void onTextChanged(CharSequence s, int start, int before, int count) {
                adapter.getFilter().filter(s);
            }

            @Override
            public void afterTextChanged(Editable s) {}
        });

        final AlertDialog dialog = new AlertDialog.Builder(this)
                .setTitle("Sprite")
                .setView(box)
                .setNegativeButton("Cancel", null)
                .create();
        list.setOnItemClickListener(new AdapterView.OnItemClickListener() {
            @Override
            public void onItemClick(AdapterView<?> parent, View view, int position, long id) {
                String label = adapter.getItem(position);
                Map<String, Object> s = byLabel.get(label);
                if (s == null && label != null && label.startsWith("Random")) {
                    spriteName = SPRITE_RANDOM;
                    spriteFile = null;
                    spritePreviewUrl = null;
                    spritePreview.setImageDrawable(null);
                } else if (s == null || SPRITE_LINK.equals(Json.str(s.get("name")))) {
                    spriteName = SPRITE_LINK;
                    spriteFile = null;
                    spritePreviewUrl = s == null ? null : Json.str(s.get("preview"));
                } else {
                    spriteName = Json.str(s.get("name"));
                    spriteFile = Json.str(s.get("file"));
                    spritePreviewUrl = Json.str(s.get("preview"));
                }
                spriteButton.setText(spriteLabelText());
                if (spritePreviewUrl != null) loadPreview(spritePreviewUrl);
                else spritePreview.setImageDrawable(null);
                saveChoices();
                dialog.dismiss();
            }
        });
        dialog.show();
    }

    private void loadPreview(final String url) {
        new Thread(new Runnable() {
            @Override
            public void run() {
                try {
                    byte[] png = AlttprClient.download(url);
                    Bitmap b = BitmapFactory.decodeByteArray(png, 0, png.length);
                    if (b == null) return;
                    // pixel art: scale up without smoothing
                    final Bitmap big = Bitmap.createScaledBitmap(b, b.getWidth() * 4, b.getHeight() * 4, false);
                    main.post(new Runnable() {
                        @Override
                        public void run() {
                            if (url.equals(spritePreviewUrl)) spritePreview.setImageBitmap(big);
                        }
                    });
                } catch (Exception e) {
                    Log.i(TAG, "no sprite preview: " + e);
                }
            }
        }, "seed-preview").start();
    }

    // ---- Japanese ROM ----

    private void pickJpRom() {
        Intent intent = new Intent(Build.VERSION.SDK_INT >= 19 ? Intent.ACTION_OPEN_DOCUMENT : Intent.ACTION_GET_CONTENT);
        intent.addCategory(Intent.CATEGORY_OPENABLE);
        intent.setType("*/*");
        try {
            startActivityForResult(intent, REQUEST_PICK_JP);
        } catch (android.content.ActivityNotFoundException e) {
            setStatus("No file picker available on this device.", true);
        }
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        if (requestCode != REQUEST_PICK_JP || resultCode != RESULT_OK || data == null || data.getData() == null) {
            return;
        }
        final Uri uri = data.getData();
        setWorking(true);
        new Thread(new Runnable() {
            @Override
            public void run() {
                String msg;
                boolean bad = true;
                try {
                    msg = saveJpRom(SeedActivity.this, readUri(uri));
                    if (msg == null) {
                        msg = "Japanese ROM saved.";
                        bad = false;
                    }
                } catch (IOException e) {
                    msg = "Couldn't read that file: " + e.getMessage();
                }
                final String m = msg;
                final boolean b = bad;
                main.post(new Runnable() {
                    @Override
                    public void run() {
                        setWorking(false);
                        refreshRomStatus();
                        setStatus(m, b);
                    }
                });
            }
        }, "seed-jprom").start();
    }

    /**
     * Keep {@code rom} as the base for seeds if it's the Japanese 1.0 ROM.
     * Returns null on success, else why it was refused.
     */
    static String saveJpRom(android.content.Context ctx, byte[] rom) throws IOException {
        if (rom.length % 1024 == 512) rom = java.util.Arrays.copyOfRange(rom, 512, rom.length);
        if (!SeedBuilder.isJp10(rom)) {
            return "That isn't the Japanese 1.0 ROM. Seeds are built from “Zelda no Densetsu - "
                    + "Kamigami no Triforce (Japan)” version 1.0, not the US ROM or a finished seed.";
        }
        File dir = ctx.getExternalFilesDir(null);
        if (dir == null) throw new IOException("external storage unavailable");
        dir.mkdirs();
        AlttprClient.writeFileAtomic(new File(dir, JP_ROM), rom);
        return null;
    }

    private byte[] readUri(Uri uri) throws IOException {
        InputStream in = getContentResolver().openInputStream(uri);
        if (in == null) throw new IOException("couldn't open the selected file");
        try {
            return AlttprClient.readAll(in);
        } finally {
            in.close();
        }
    }

    // ---- small view helpers ----

    private void setWorking(boolean on) {
        working = on;
        spinner.setVisibility(on ? View.VISIBLE : View.GONE);
        generateButton.setEnabled(!on);
        loadButton.setEnabled(!on);
        jpButton.setEnabled(!on);
    }

    private void setStatus(String text, boolean error) {
        statusView.setTextColor(error ? Color.parseColor("#FF8A80") : Color.parseColor("#C8C8D0"));
        statusView.setText(text);
    }

    private TextView text(String s, int sp, int color) {
        TextView t = new TextView(this);
        t.setText(s);
        t.setTextColor(color);
        t.setTextSize(TypedValue.COMPLEX_UNIT_SP, sp);
        return t;
    }

    private TextView header(String s) {
        TextView t = text(s, 18, Color.rgb(232, 194, 96));
        t.setTypeface(Typeface.DEFAULT_BOLD);
        t.setLayoutParams(margins(0, dp(22), 0, dp(4)));
        return t;
    }

    private Button button(String label, View.OnClickListener l) {
        Button b = new Button(this);
        b.setText(label);
        b.setAllCaps(false);
        b.setOnClickListener(l);
        return b;
    }

    private CheckBox checkBox(String label, boolean checked) {
        CheckBox c = new CheckBox(this);
        c.setText(label);
        c.setTextColor(Color.WHITE);
        c.setChecked(checked);
        return c;
    }

    private Spinner spinner(List<String> labels) {
        Spinner sp = new Spinner(this);
        ArrayAdapter<String> a = new ArrayAdapter<>(this, android.R.layout.simple_spinner_item, labels);
        a.setDropDownViewResource(android.R.layout.simple_spinner_dropdown_item);
        sp.setAdapter(a);
        return sp;
    }

    private LinearLayout row(String label, View control) {
        LinearLayout r = new LinearLayout(this);
        r.setOrientation(LinearLayout.HORIZONTAL);
        r.setGravity(Gravity.CENTER_VERTICAL);
        TextView t = text(label, 15, Color.WHITE);
        r.addView(t, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1));
        r.addView(control, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1));
        r.setPadding(0, dp(2), 0, dp(2));
        return r;
    }

    private LinearLayout.LayoutParams margins(int l, int t, int r, int b) {
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.setMargins(l, t, r, b);
        return lp;
    }

    private static int indexOf(String[] a, String v) {
        for (int i = 0; i < a.length; i++) if (a[i].equals(v)) return i;
        return 0;
    }

    private int dp(int value) {
        return Math.round(value * getResources().getDisplayMetrics().density);
    }
}
