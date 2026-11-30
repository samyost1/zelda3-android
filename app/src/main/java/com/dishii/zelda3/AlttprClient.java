package com.dishii.zelda3;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.util.List;
import java.util.Map;

/**
 * Talks to alttpr.com's public API, the same one the website, SahasrahBot and
 * pyz3r use: POST the settings to /api/randomizer and the seed comes back as
 * a list of byte patches; /api/h/{hash} names the base patch (a BPS file that
 * turns the Japanese 1.0 ROM into the randomizer's base ROM). Plain java.net
 * so it also runs on a desktop JVM for testing.
 */
final class AlttprClient {

    static final String BASE = "https://alttpr.com";
    private static final String USER_AGENT = "zelda3-android-randomizer";
    private static final int CONNECT_TIMEOUT_MS = 15000;
    // generating can take a while for entrance shuffle / enemizer seeds
    private static final int READ_TIMEOUT_MS = 120000;

    /** Thrown for an HTTP error; carries the server's message (e.g. a 409's reason). */
    static final class HttpException extends IOException {
        final int code;

        HttpException(int code, String message) {
            super(message);
            this.code = code;
        }
    }

    interface Progress {
        void update(String message);
    }

    private AlttprClient() {}

    /** Option lists and presets, as shown on the website's randomizer page. */
    static Map<String, Object> fetchSettings() throws IOException {
        return Json.parseObject(text(request("GET", BASE + "/randomizer/settings", null)));
    }

    /** Every sprite on the site: name, author, file (.zspr URL), preview (.png URL). */
    static List<Object> fetchSprites() throws IOException {
        List<Object> list = Json.arr(Json.parse(text(request("GET", BASE + "/sprites", null))));
        if (list == null) throw new IOException("unexpected sprite list");
        return list;
    }

    /**
     * Generate a seed. A 409 means the generator gave up on this attempt (an
     * unwinnable shuffle, say), so like the website and pyz3r we try again a
     * few times before reporting it.
     */
    static Map<String, Object> generate(Map<String, Object> settings, Progress progress) throws IOException {
        byte[] body = Json.write(settings).getBytes("UTF-8");
        IOException last = null;
        for (int attempt = 1; attempt <= 5; attempt++) {
            if (progress != null) {
                progress.update(attempt == 1 ? "Generating seed…" : "Generating seed (attempt " + attempt + ")…");
            }
            try {
                return Json.parseObject(text(request("POST", BASE + "/api/randomizer", body)));
            } catch (HttpException e) {
                last = e;
                // a bad request won't get better by repeating it
                if (e.code != 409 && e.code < 500) throw e;
            } catch (IOException e) {
                last = e;
            }
        }
        throw last;
    }

    /**
     * An existing seed by its hash (the part after /h/ in a permalink), for
     * playing a seed someone shared. Same shape as {@link #generate}'s result.
     */
    static Map<String, Object> retrieve(String hash) throws IOException {
        if (!hash.matches("[A-Za-z0-9]{6,20}")) throw new IOException("that doesn't look like a seed hash");
        try {
            return Json.parseObject(text(request("GET", BASE + "/hash/" + hash, null)));
        } catch (HttpException e) {
            if (e.code == 404) throw new IOException("no seed with hash " + hash + " (old seeds expire)");
            throw e;
        }
    }

    /** "https://alttpr.com/en/h/AbC123" or a bare "AbC123" -> "AbC123"; null if neither. */
    static String hashFromInput(String s) {
        if (s == null) return null;
        s = s.trim();
        int h = s.lastIndexOf("/h/");
        if (h >= 0) s = s.substring(h + 3);
        int q = s.indexOf('?');
        if (q >= 0) s = s.substring(0, q);
        while (s.endsWith("/")) s = s.substring(0, s.length() - 1);
        return s.matches("[A-Za-z0-9]{6,20}") ? s : null;
    }

    /** The base patch for a seed, downloaded once per base ROM build and cached. */
    static byte[] basePatch(String hash, File cacheDir, Progress progress) throws IOException {
        Map<String, Object> info = Json.parseObject(text(request("GET", BASE + "/api/h/" + hash, null)));
        String md5 = Json.str(info.get("md5"));
        String location = Json.str(info.get("bpsLocation"));
        if (md5 == null || location == null || !md5.matches("[0-9a-fA-F]{32}")) {
            throw new IOException("the site didn't say which base patch to use");
        }
        File cached = new File(cacheDir, md5.toLowerCase() + ".bps");
        if (cached.isFile() && cached.length() > 0) {
            return readFile(cached);
        }
        if (progress != null) progress.update("Downloading the base patch…");
        byte[] bps = request("GET", BASE + location, null);
        cacheDir.mkdirs();
        writeFileAtomic(cached, bps);
        return bps;
    }

    static byte[] download(String url) throws IOException {
        return request("GET", url, null);
    }

    private static byte[] request(String method, String url, byte[] body) throws IOException {
        HttpURLConnection c = (HttpURLConnection) new URL(url).openConnection();
        try {
            c.setRequestMethod(method);
            c.setConnectTimeout(CONNECT_TIMEOUT_MS);
            c.setReadTimeout(READ_TIMEOUT_MS);
            c.setRequestProperty("User-Agent", USER_AGENT);
            c.setRequestProperty("Accept", "application/json, */*");
            if (body != null) {
                c.setDoOutput(true);
                c.setRequestProperty("Content-Type", "application/json");
                c.setFixedLengthStreamingMode(body.length);
                OutputStream out = c.getOutputStream();
                try {
                    out.write(body);
                } finally {
                    out.close();
                }
            }
            int code = c.getResponseCode();
            if (code / 100 != 2) {
                String msg = "";
                InputStream err = c.getErrorStream();
                if (err != null) {
                    try {
                        msg = new String(readAll(err), "UTF-8").trim();
                    } finally {
                        err.close();
                    }
                }
                // an HTML error page is no use to show; keep plain messages
                if (msg.startsWith("<") || msg.length() > 300) msg = "";
                throw new HttpException(code, msg.isEmpty() ? "server error " + code : msg);
            }
            InputStream in = c.getInputStream();
            try {
                return readAll(in);
            } finally {
                in.close();
            }
        } finally {
            c.disconnect();
        }
    }

    private static String text(byte[] b) throws IOException {
        return new String(b, "UTF-8");
    }

    static byte[] readAll(InputStream in) throws IOException {
        ByteArrayOutputStream bos = new ByteArrayOutputStream(64 * 1024);
        byte[] buf = new byte[16 * 1024];
        int n;
        while ((n = in.read(buf)) != -1) bos.write(buf, 0, n);
        return bos.toByteArray();
    }

    static byte[] readFile(File f) throws IOException {
        FileInputStream in = new FileInputStream(f);
        try {
            return readAll(in);
        } finally {
            in.close();
        }
    }

    /** Write via a temp file so a crash mid-write never leaves a truncated file. */
    static void writeFileAtomic(File out, byte[] data) throws IOException {
        File tmp = new File(out.getPath() + ".tmp");
        FileOutputStream fos = new FileOutputStream(tmp);
        try {
            fos.write(data);
            fos.getFD().sync();
        } finally {
            fos.close();
        }
        if (!tmp.renameTo(out)) {
            out.delete();
            if (!tmp.renameTo(out)) {
                tmp.delete();
                throw new IOException("couldn't save " + out.getName());
            }
        }
    }
}
