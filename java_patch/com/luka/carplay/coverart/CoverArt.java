/*
 * CarPlay Cover Art Module
 *
 * Subscribes to EVT_COVERART on CarplayBus, pushes to BAP service via a callback.
 * Bus: EVT_COVERART carries text payload "crc:n:<uint>\npath:s:<path>\n", the owning
 * "title"/"artist", and "provisional:n:1" for the placeholder iOS sends ahead of real artwork.
 * PNG file: /var/app/icab/tmp/37/coverart.png (path echoed in payload for sanity).
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
package com.luka.carplay.coverart;

import com.luka.carplay.bus.CarplayBus;
import com.luka.carplay.framework.Log;

public class CoverArt implements CarplayBus.Listener {

    private static final String TAG = "CoverArt";
    public static final String COVERART_PATH = "/var/app/icab/tmp/37/coverart.png";

    private static CoverArt instance;

    private volatile boolean running;
    private volatile long lastCrc = 0;
    private volatile int artId = 0;
    private volatile String currentPath = COVERART_PATH;
    private volatile boolean provisional;

    private String title, artist;

    private static final int MAX_LABEL_UTF8_BYTES = 255;

    /** Match native read_label() / np_text_lenient(): replace ASCII control
     * bytes (<32 or 127) with space, drop unpaired surrogates, and cap at 255
     * UTF-8 bytes on a codepoint boundary so wired stock dio_manager strings
     * always agree with coverart_hook.c. */
    private static String normalizeLabel(String s) {
        if (s == null || s.length() == 0) return "";
        int len = s.length();
        StringBuffer out = new StringBuffer(len < MAX_LABEL_UTF8_BYTES ? len : MAX_LABEL_UTF8_BYTES);
        int utf8 = 0;
        for (int i = 0; i < len; i++) {
            char c = s.charAt(i);
            if (c < 0x80) {
                if (utf8 + 1 > MAX_LABEL_UTF8_BYTES) break;
                out.append((c < 32 || c == 127) ? ' ' : c);
                utf8 += 1;
            } else if (c < 0x800) {
                if (utf8 + 2 > MAX_LABEL_UTF8_BYTES) break;
                out.append(c);
                utf8 += 2;
            } else if (c >= 0xD800 && c <= 0xDBFF) {
                if (i + 1 < len) {
                    char low = s.charAt(i + 1);
                    if (low >= 0xDC00 && low <= 0xDFFF) {
                        if (utf8 + 4 > MAX_LABEL_UTF8_BYTES) break;
                        out.append(c);
                        out.append(low);
                        utf8 += 4;
                        i++;
                    }
                }
            } else if (c >= 0xDC00 && c <= 0xDFFF) {
                /* Skip unpaired low surrogate. */
            } else {
                if (utf8 + 3 > MAX_LABEL_UTF8_BYTES) break;
                out.append(c);
                utf8 += 3;
            }
        }
        return out.toString();
    }

    private static boolean labelMatches(String expected, String raw) {
        if (expected == null || raw == null) return expected == raw;
        if (expected.equals(raw)) return true;
        return expected.equals(normalizeLabel(raw));
    }

    /** Both fields come from the same iAP2 MediaItem as the artwork transfer ID.
     * A missing title key identifies older hooks that only published a CRC. */
    public synchronized boolean matches(String trackTitle, String trackArtist) {
        return lastCrc != 0 && (title == null ||
                (title.length() > 0 && labelMatches(title, trackTitle) && labelMatches(artist, trackArtist)));
    }

    private Callback callback;

    public interface Callback {
        void onNewCoverArt(String path, int artId);
    }

    public static synchronized CoverArt getInstance() {
        if (instance == null) instance = new CoverArt();
        return instance;
    }

    private CoverArt() {}

    public synchronized void start(Callback cb) {
        callback = cb;
        if (running) return;
        running = true;

        CarplayBus bus = CarplayBus.getInstance();
        bus.on(CarplayBus.EVT_COVERART, this);
        bus.start();   /* idempotent */

        Log.i(TAG, "Started (subscribed to EVT_COVERART)");
    }

    public synchronized void stop(Callback owner) {
        if (owner != null && callback != owner) return;
        callback = null;
        if (!running) return;
        running = false;
        CarplayBus.getInstance().off(CarplayBus.EVT_COVERART);
        title = artist = null;
        lastCrc = 0;
        artId = 0;
        provisional = false;
        currentPath = COVERART_PATH;
        Log.i(TAG, "Stopped");
    }

    public boolean isRunning() { return running; }

    /** Projection-session boundary: do not let an identical CRC or stale path from the previous
     * phone/source suppress the first artwork event of the new CarPlay session. */
    public synchronized void resetSession() {
        title = artist = null;
        lastCrc = 0;
        artId = 0;
        provisional = false;
        currentPath = COVERART_PATH;
    }

    public boolean hasCoverArt() { return lastCrc != 0; }
    public String getPath() { return currentPath; }
    public int getArtId() { return artId; }
    /** The current image is a placeholder that real artwork normally replaces within a second. */
    public boolean isProvisional() { return provisional; }

    public void onFrame(int type, int flags, byte[] payload, int len) {
        if (type != CarplayBus.EVT_COVERART) return;

        CarplayBus.Data d = CarplayBus.parseText(payload, len);
        long crc = d.num64("crc", 0);
        String path = d.str("path", COVERART_PATH);
        boolean clear = d.num64("clear", 0) == 1 && crc == 0;
        String ownerTitle = d.str("title");
        String ownerArtist = d.str("artist", "");
        Callback cb;
        int newArtId;
        String newPath;
        synchronized (this) {
            boolean sameOwner = (title == null ? ownerTitle == null : title.equals(ownerTitle))
                    && ownerArtist.equals(artist);
            if (!running || (!clear && (crc == 0 || (crc == lastCrc && sameOwner)))
                    || (clear && lastCrc == 0 && currentPath.length() == 0)) return;
            title = ownerTitle;
            artist = ownerArtist;
            if (clear) currentPath = "";
            else if (path != null && path.length() > 0) currentPath = path;
            provisional = !clear && d.num64("provisional", 0) == 1;
            artId = (int) crc;  /* CRC doubles as picture ID (matches reference impl) */
            /* Publish last: hasCoverArt() seeing the new volatile CRC also sees matching path/id. */
            lastCrc = crc;
            cb = callback;
            newArtId = artId;
            newPath = currentPath;
        }

        Log.i(TAG, "New cover art: crc=" + Long.toHexString(crc) + " artId=" + newArtId
                + " path=" + newPath);

        if (cb != null) {
            try {
                cb.onNewCoverArt(newPath, newArtId);
            } catch (Exception e) {
                Log.e(TAG, "Callback error", e);
            }
        }
    }
}
