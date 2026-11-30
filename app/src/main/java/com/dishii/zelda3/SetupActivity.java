package com.dishii.zelda3;

import android.app.Activity;
import android.content.Intent;
import android.graphics.Color;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.ScrollView;
import android.widget.TextView;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;

/**
 * Launcher activity. On first run the game assets ({@code zelda3_assets.dat})
 * aren't present, so we ask the user to point us at their Zelda 3 ROM, extract
 * the assets from it once (by applying the bundled {@code zelda3_assets.bps}
 * patch), and only then hand off to the SDL {@link MainActivity}. On every
 * later launch the assets already exist and we go straight into the game.
 */
public class SetupActivity extends Activity {

    private static final String TAG = "Zelda3Setup";
    private static final String ASSETS_DAT = "zelda3_assets.dat";
    private static final String BUNDLED_BPS = "zelda3_assets.bps";
    private static final int REQUEST_PICK_ROM = 1001;

    // Randomizer seeds (and other ROMs the C port can't run) are kept here and
    // run on the bundled SNES core; zelda3.ini's EmulatorRom points at it.
    private static final String EMULATOR_ROM = "randomizer.sfc";

    // Set when the settings screen's CHANGE ROM row opens this activity: show
    // the picker even though the game is already set up, and restart the app
    // afterwards so the native side boots the new ROM.
    static final String EXTRA_CHANGE_ROM = "changeRom";

    // A standard headered (.smc) dump is the unheadered ROM plus a 512-byte
    // copier header; strip it so the patch's CRC check lines up.
    private static final int ROM_SIZE = 1048576;
    private static final int COPIER_HEADER = 512;

    private final Handler main = new Handler(Looper.getMainLooper());

    private TextView statusView;
    private Button selectButton, playButton;
    private ProgressBar spinner;
    private boolean working;
    private boolean changeRom;

    // Text/font data pulled from a translated ROM the user picked, waiting for
    // the US ROM so the assets can be built with the translation on top.
    private TranslationExtractor.Language pendingTranslation;

    // A randomizer ROM was just set up without zelda3_assets.dat; a US ROM
    // picked now only adds the second screen's map art and keeps the randomizer.
    private boolean addingMapArt;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        CrashLog.install(this);

        try {
            changeRom = getIntent().getBooleanExtra(EXTRA_CHANGE_ROM, false);
            if (!changeRom && (assetsReady() || emulatorRomReady())) {
                launchGame();
                return;
            }
            buildUi();
        } catch (Throwable e) {
            // issue #19: an exception here used to be an instant silent close.
            // Show the trace instead so it can end up in a bug report.
            Log.e(TAG, "Startup failed", e);
            CrashLog.report(this, "setup", e);
            showStartupError(e);
        }
    }

    /** Bare-bones error screen for a startup failure; kept free of anything
     *  that could itself fail (no custom assets, no second display). */
    private void showStartupError(Throwable e) {
        java.io.StringWriter trace = new java.io.StringWriter();
        e.printStackTrace(new java.io.PrintWriter(trace));

        TextView text = new TextView(this);
        text.setText("The app failed to start. Please report this at "
                + "github.com/samyost1/zelda3-android — a copy of the error was "
                + "saved to Android/data/com.dishii.zelda3/files/crash.txt\n\n" + trace);
        text.setTextColor(Color.WHITE);
        text.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        text.setTypeface(android.graphics.Typeface.MONOSPACE);
        int pad = dp(24);
        text.setPadding(pad, pad, pad, pad);

        ScrollView scroll = new ScrollView(this);
        scroll.setBackgroundColor(Color.parseColor("#101018"));
        scroll.addView(text);
        setContentView(scroll);
    }

    /** The game can boot once a non-empty assets file exists in the files dir. */
    private boolean assetsReady() {
        File dir = getExternalFilesDir(null);
        if (dir == null) {
            return false;
        }
        File dat = new File(dir, ASSETS_DAT);
        return dat.isFile() && dat.length() > 0;
    }

    /** A randomizer/emulated ROM is configured in zelda3.ini and present. */
    private boolean emulatorRomReady() {
        File dir = getExternalFilesDir(null);
        if (dir == null) {
            return false;
        }
        String rom = readIniString(new File(dir, "zelda3.ini"), "[General]", "EmulatorRom");
        if (rom == null || rom.isEmpty()) {
            return false;
        }
        File f = new File(dir, rom);
        return f.isFile() && f.length() > 0;
    }

    /**
     * Whether {@code rom} should run on the SNES core rather than go through
     * the US-ROM asset patch: randomizer seeds (built from the Japanese 1.0
     * ROM, "VT"/"ER"/... titles), the Japanese ROM itself and other expanded
     * hacks. Translation hacks of the US ROM keep their own path.
     */
    static boolean isEmulatorRom(byte[] rom) {
        if (rom.length < 0x10000) {
            return false;
        }
        StringBuilder sb = new StringBuilder();
        for (int i = 0; i < 21; i++) {
            int ch = rom[0x7FC0 + i] & 0xff;
            sb.append(ch >= 0x20 && ch < 0x7f ? (char) ch : '.');
        }
        String title = sb.toString();
        if (title.startsWith("VT ") || title.startsWith("ER") || title.startsWith("DR")
                || title.startsWith("AP") || title.startsWith("BM")
                || title.startsWith("ZELDANODENSETSU")) {
            return true;
        }
        // Expanded ROMs aren't translation hacks the C port could use.
        return rom.length > ROM_SIZE;
    }

    private void launchGame() {
        Intent intent = new Intent(this, MainActivity.class);
        int display = swapDisplayId();
        if (display != -1 && Build.VERSION.SDK_INT >= 26) {
            android.app.ActivityOptions options = android.app.ActivityOptions.makeBasic();
            options.setLaunchDisplayId(display);
            try {
                startActivity(intent, options.toBundle());
                finish();
                return;
            } catch (RuntimeException e) {
                // some firmwares refuse app launches on the secondary display;
                // fall through to a normal launch rather than dying at startup
                Log.w(TAG, "Launch on display " + display + " refused", e);
            }
        }
        startActivity(intent);
        finish();
    }

    /**
     * With SecondScreenSwap = 1 in zelda3.ini the game runs on the secondary
     * display (e.g. the Thor's bottom screen) and the companion map takes the
     * main one. Returns the display to launch the game on, or -1 for the
     * default launch (flag off, no ini yet, or no second display attached).
     */
    private int swapDisplayId() {
        File dir = getExternalFilesDir(null);
        if (dir == null || !readIniBool(new File(dir, "zelda3.ini"), "[General]", "SecondScreenSwap")) {
            return -1;
        }
        android.hardware.display.DisplayManager dm =
                (android.hardware.display.DisplayManager) getSystemService(DISPLAY_SERVICE);
        for (android.view.Display d : dm.getDisplays()) {
            if (d.getDisplayId() != android.view.Display.DEFAULT_DISPLAY) {
                return d.getDisplayId();
            }
        }
        return -1;
    }

    /** Minimal `key = value` string lookup inside one [section]; null if absent. */
    private static String readIniString(File ini, String section, String key) {
        try (java.io.BufferedReader in = new java.io.BufferedReader(new java.io.FileReader(ini))) {
            String line, cur = "";
            while ((line = in.readLine()) != null) {
                String t = line.trim();
                if (t.startsWith("[")) {
                    cur = t;
                } else if (cur.equalsIgnoreCase(section)
                        && t.toLowerCase().startsWith(key.toLowerCase())
                        && t.substring(key.length()).trim().startsWith("=")) {
                    return t.substring(t.indexOf('=') + 1).trim();
                }
            }
        } catch (IOException ignored) {
        }
        return null;
    }

    /** Minimal `key = value` lookup inside one [section] of an ini file. */
    private static boolean readIniBool(File ini, String section, String key) {
        try (java.io.BufferedReader in = new java.io.BufferedReader(new java.io.FileReader(ini))) {
            String line, cur = "";
            while ((line = in.readLine()) != null) {
                String t = line.trim();
                if (t.startsWith("[")) {
                    cur = t;
                } else if (cur.equalsIgnoreCase(section)
                        && t.toLowerCase().startsWith(key.toLowerCase())
                        && t.substring(key.length()).trim().startsWith("=")) {
                    String v = t.substring(t.indexOf('=') + 1).trim();
                    return v.equals("1") || v.equalsIgnoreCase("true");
                }
            }
        } catch (IOException ignored) {
        }
        return false;
    }

    // ---- UI (built in code to avoid pulling in layout/androidx deps) ----

    private void buildUi() {
        int pad = dp(24);

        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setGravity(Gravity.CENTER);
        root.setBackgroundColor(Color.parseColor("#101018"));
        root.setPadding(pad, pad, pad, pad);

        TextView title = new TextView(this);
        title.setText("Welcome to Zelda 3");
        title.setTextColor(Color.WHITE);
        title.setTextSize(TypedValue.COMPLEX_UNIT_SP, 26);
        title.setGravity(Gravity.CENTER);
        root.addView(title);

        TextView blurb = new TextView(this);
        blurb.setText("This game needs assets from your own copy of "
                + "“The Legend of Zelda: A Link to the Past”.\n\n"
                + "Select your US ROM file below. It's read once to build the game "
                + "assets — the ROM itself is never copied or kept.\n\n"
                + "Playing a fan translation? Select the translated ROM first; "
                + "you'll be asked for the original US ROM afterwards.\n\n"
                + "Playing a Randomizer seed (or the Japanese ROM)? Select that "
                + "ROM instead. It runs on the built-in SNES emulator, so the app "
                + "keeps a copy of it to play from.\n\n"
                + "Or make a new seed right here from alttpr.com with your Japanese "
                + "1.0 ROM.");
        blurb.setTextColor(Color.parseColor("#C8C8D0"));
        blurb.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15);
        blurb.setGravity(Gravity.CENTER);
        LinearLayout.LayoutParams blurbLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        blurbLp.topMargin = dp(16);
        blurb.setLayoutParams(blurbLp);
        root.addView(blurb);

        selectButton = new Button(this);
        selectButton.setText("Select ROM");
        selectButton.setAllCaps(false);
        selectButton.setTextSize(TypedValue.COMPLEX_UNIT_SP, 18);
        LinearLayout.LayoutParams btnLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        btnLp.topMargin = dp(28);
        selectButton.setLayoutParams(btnLp);
        selectButton.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                pickRom();
            }
        });
        root.addView(selectButton);

        Button seedButton = new Button(this);
        seedButton.setText("Generate a randomizer seed");
        seedButton.setAllCaps(false);
        seedButton.setTextSize(TypedValue.COMPLEX_UNIT_SP, 18);
        LinearLayout.LayoutParams seedLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        seedLp.topMargin = dp(12);
        seedButton.setLayoutParams(seedLp);
        seedButton.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                startActivity(new Intent(SetupActivity.this, SeedActivity.class));
            }
        });
        root.addView(seedButton);

        // Shown once a randomizer ROM is set up without the US-ROM assets, to
        // start playing without adding the (optional) map art.
        playButton = new Button(this);
        playButton.setText("Play");
        playButton.setAllCaps(false);
        playButton.setTextSize(TypedValue.COMPLEX_UNIT_SP, 18);
        LinearLayout.LayoutParams playLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        playLp.topMargin = dp(12);
        playButton.setLayoutParams(playLp);
        playButton.setVisibility(View.GONE);
        playButton.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                finishSetup();
            }
        });
        root.addView(playButton);

        spinner = new ProgressBar(this);
        spinner.setVisibility(View.GONE);
        LinearLayout.LayoutParams spinLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        spinLp.topMargin = dp(20);
        spinner.setLayoutParams(spinLp);
        root.addView(spinner);

        statusView = new TextView(this);
        statusView.setTextColor(Color.parseColor("#FF8A80"));
        statusView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15);
        statusView.setGravity(Gravity.CENTER);
        LinearLayout.LayoutParams statusLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        statusLp.topMargin = dp(20);
        statusView.setLayoutParams(statusLp);
        root.addView(statusView);

        ScrollView scroll = new ScrollView(this);
        scroll.addView(root);
        setContentView(scroll);
    }

    private void pickRom() {
        String action = Build.VERSION.SDK_INT >= 19
                ? Intent.ACTION_OPEN_DOCUMENT
                : Intent.ACTION_GET_CONTENT;
        Intent intent = new Intent(action);
        intent.addCategory(Intent.CATEGORY_OPENABLE);
        intent.setType("*/*");
        try {
            startActivityForResult(intent, REQUEST_PICK_ROM);
        } catch (android.content.ActivityNotFoundException e) {
            setStatus("No file picker available on this device.");
        }
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        if (requestCode != REQUEST_PICK_ROM || resultCode != RESULT_OK || data == null
                || data.getData() == null) {
            return;
        }
        extractInBackground(data.getData());
    }

    private void extractInBackground(final Uri romUri) {
        if (working) {
            return;
        }
        working = true;
        setStatus("");
        spinner.setVisibility(View.VISIBLE);
        selectButton.setEnabled(false);

        new Thread(new Runnable() {
            @Override
            public void run() {
                String error = null, prompt = null;
                try {
                    prompt = extract(romUri);
                } catch (BpsPatcher.BpsException e) {
                    error = e.getMessage();
                } catch (TranslationExtractor.RomException e) {
                    error = e.getMessage();
                } catch (IOException e) {
                    Log.e(TAG, "ROM extraction failed", e);
                    error = "Couldn't read that file: " + e.getMessage();
                } catch (Exception e) {
                    Log.e(TAG, "ROM extraction failed", e);
                    error = "Something went wrong: " + e.getMessage();
                }
                final String resultError = error, resultPrompt = prompt;
                main.post(new Runnable() {
                    @Override
                    public void run() {
                        working = false;
                        spinner.setVisibility(View.GONE);
                        selectButton.setEnabled(true);
                        playButton.setVisibility(View.GONE);
                        if (resultError != null) {
                            setStatus(resultError);
                        } else if (resultPrompt != null) {
                            setPrompt(resultPrompt);
                            if (addingMapArt) {
                                playButton.setVisibility(View.VISIBLE);
                            }
                        } else {
                            finishSetup();
                        }
                    }
                });
            }
        }, "rom-extract").start();
    }

    /**
     * Read the ROM, apply the bundled patch, and write out the assets file.
     * A ROM that isn't the US one is treated as a translation romhack: its
     * text is stashed and a prompt (the return value, null when the assets
     * were written) asks for the US ROM, which everything else is built from.
     */
    private String extract(Uri romUri)
            throws IOException, BpsPatcher.BpsException, TranslationExtractor.RomException {
        File dir = getExternalFilesDir(null);
        if (dir == null) {
            throw new IOException("external storage unavailable");
        }
        dir.mkdirs();

        byte[] rom = readUri(romUri);
        rom = stripCopierHeader(rom);

        byte[] bps = readAsset(BUNDLED_BPS);
        if (!BpsPatcher.matchesSource(rom, bps)) {
            if (SeedBuilder.isJp10(rom)) {
                // the clean Japanese ROM is also what seeds get built from;
                // keep it so the seed generator doesn't ask for it again
                SeedActivity.saveJpRom(this, rom);
            }
            if (pendingTranslation == null && isEmulatorRom(rom)) {
                // A randomizer seed: keep the whole ROM, the SNES core runs it.
                writeFileAtomic(dir, EMULATOR_ROM, rom);
                // a spoiler log from a generated seed doesn't belong to this one
                new File(dir, SeedActivity.SPOILER_FILE).delete();
                setIniGeneral(this, dir, "EmulatorRom", EMULATOR_ROM);
                Log.i(TAG, "Set up " + EMULATOR_ROM + " for emulation (" + rom.length + " bytes)");
                if (assetsReady()) {
                    addingMapArt = false;
                    return null;
                }
                addingMapArt = true;
                return "Randomizer ROM is ready.\n\n"
                        + "Optional: also select your original US ROM so the bottom "
                        + "screen can draw its maps and item icons. Or tap Play.";
            }
            pendingTranslation = TranslationExtractor.extract(rom);
            return "Found " + pendingTranslation.displayName + ".\n\n"
                    + "Now select your original (unpatched) US ROM so the rest "
                    + "of the game data can be built.";
        }
        byte[] dat = BpsPatcher.apply(rom, bps);
        if (pendingTranslation != null) {
            dat = TranslationExtractor.addLanguage(dat, pendingTranslation);
        }

        writeFileAtomic(dir, ASSETS_DAT, dat);
        Log.i(TAG, "Wrote " + ASSETS_DAT + " (" + dat.length + " bytes)");

        if (addingMapArt) {
            // The US ROM was only wanted for the second screen's art; the
            // randomizer stays the game that runs.
            addingMapArt = false;
        } else if (readIniString(new File(dir, "zelda3.ini"), "[General]", "EmulatorRom") != null) {
            // Picking the US ROM (or a translation) switches back from a
            // randomizer to the regular C port.
            try {
                setIniGeneral(this, dir, "EmulatorRom", "");
            } catch (IOException e) {
                Log.e(TAG, "couldn't clear EmulatorRom in zelda3.ini", e);
            }
        }

        if (pendingTranslation != null) {
            // The assets are already on disk at this point, so a failure to
            // write the ini must not fail the whole setup - the game still
            // runs, just in English until Language is set by hand.
            try {
                setIniGeneral(this, dir, "Language", pendingTranslation.code);
            } catch (IOException e) {
                Log.e(TAG, "extracted the translation but couldn't set Language in zelda3.ini", e);
            }
            pendingTranslation = null;
        }
        return null;
    }

    /** Write {@code data} to dir/name via a temp file, so a crash mid-write
     *  can't leave a truncated file that would look "ready" next launch. */
    private static void writeFileAtomic(File dir, String name, byte[] data) throws IOException {
        File out = new File(dir, name);
        File tmp = new File(dir, name + ".tmp");
        FileOutputStream fos = new FileOutputStream(tmp);
        try {
            fos.write(data);
            fos.getFD().sync();
        } finally {
            fos.close();
        }
        if (!tmp.renameTo(out)) {
            // renameTo can fail if the target exists on some filesystems.
            out.delete();
            if (!tmp.renameTo(out)) {
                tmp.delete();
                throw new IOException("couldn't save " + name);
            }
        }
    }

    /** Start the game, or after CHANGE ROM restart the app so it boots the new ROM. */
    private void finishSetup() {
        if (!changeRom) {
            launchGame();
            return;
        }
        // The native game (SDL) is still running in this process with the old
        // ROM and can't be re-initialized, so start over in a fresh process.
        Intent restart = Intent.makeRestartActivityTask(
                new android.content.ComponentName(this, SetupActivity.class));
        startActivity(restart);
        Runtime.getRuntime().exit(0);
    }

    /**
     * Set `key = value` in the [General] section of zelda3.ini (e.g. the
     * `Language =` of a just-added translation, or `EmulatorRom =`). The ini
     * normally gets created on first game launch (see MainActivity), so seed
     * it from the bundled default here.
     */
    static void setIniGeneral(android.content.Context ctx, File dir, String key, String value)
            throws IOException {
        File ini = new File(dir, "zelda3.ini");
        String text;
        if (ini.isFile()) {
            byte[] raw = new byte[(int) ini.length()];
            java.io.FileInputStream fis = new java.io.FileInputStream(ini);
            try {
                new java.io.DataInputStream(fis).readFully(raw);
            } finally {
                fis.close();
            }
            text = new String(raw, "UTF-8");
        } else {
            InputStream in = ctx.getAssets().open("zelda3.ini");
            try {
                text = new String(readFully(in), "UTF-8");
            } finally {
                in.close();
            }
        }

        String line = key + " = " + value;
        String lkey = key.toLowerCase();
        String[] lines = text.split("\n", -1);
        boolean hasKey = false;
        for (String l : lines) {
            String t = l.trim();
            if (t.toLowerCase().startsWith(lkey)
                    && t.substring(lkey.length()).trim().startsWith("=")) {
                hasKey = true;
            }
        }
        StringBuilder sb = new StringBuilder(text.length() + 32);
        boolean done = false;
        for (String l : lines) {
            String t = l.trim();
            if (!done && hasKey && t.toLowerCase().startsWith(lkey)
                    && t.substring(lkey.length()).trim().startsWith("=")) {
                l = line;
                done = true;
            } else if (!done && !hasKey && t.equalsIgnoreCase("[General]")) {
                // No such key yet: put one right below the section header.
                l = l + "\n" + line;
                done = true;
            }
            sb.append(l).append("\n");
        }
        sb.setLength(sb.length() - 1);  // undo the extra newline from the last split part
        if (!done) {
            sb.append("\n[General]\n").append(line).append("\n");
        }
        FileOutputStream fos = new FileOutputStream(ini);
        try {
            fos.write(sb.toString().getBytes("UTF-8"));
        } finally {
            fos.close();
        }
        Log.i(TAG, "Set " + line + " in " + ini);
    }

    // Drop a 512-byte SNES copier header if the file carries one (any size:
    // randomizer seeds are 2MB or more).
    private byte[] stripCopierHeader(byte[] rom) {
        if (rom.length > COPIER_HEADER && (rom.length % 1024) == COPIER_HEADER) {
            int n = rom.length - COPIER_HEADER;
            byte[] trimmed = new byte[n];
            System.arraycopy(rom, COPIER_HEADER, trimmed, 0, n);
            return trimmed;
        }
        return rom;
    }

    private byte[] readUri(Uri uri) throws IOException {
        InputStream in = getContentResolver().openInputStream(uri);
        if (in == null) {
            throw new IOException("couldn't open the selected file");
        }
        try {
            return readFully(in);
        } finally {
            in.close();
        }
    }

    private byte[] readAsset(String name) throws IOException {
        InputStream in = getAssets().open(name);
        try {
            return readFully(in);
        } finally {
            in.close();
        }
    }

    private static byte[] readFully(InputStream in) throws IOException {
        ByteArrayOutputStream bos = new ByteArrayOutputStream(1 << 20);
        byte[] buf = new byte[16 * 1024];
        int n;
        while ((n = in.read(buf)) != -1) {
            bos.write(buf, 0, n);
        }
        return bos.toByteArray();
    }

    private void setStatus(String text) {
        statusView.setTextColor(Color.parseColor("#FF8A80"));
        statusView.setText(text);
    }

    /** Like setStatus but for the next-step prompt, so it doesn't read as an error. */
    private void setPrompt(String text) {
        statusView.setTextColor(Color.parseColor("#B9F6CA"));
        statusView.setText(text);
    }

    private int dp(int value) {
        return Math.round(value * getResources().getDisplayMetrics().density);
    }
}
