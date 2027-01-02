/*
 * UsbUpmixLevel -- hands the MMI's UpMix choice (0 off, 1 normal, 2 intense) to
 * libcarplay_usb_upmix.so inside the unit's own media player.
 *
 * A file, not CarplayBus: the player starts before the HMI and plays without any
 * phone, so it needs the last choice from the previous drive.  Written only when
 * it changes, off the HMI thread, and by rename so a reader never sees half.
 *
 * Java 1.4 / Foundation 1.1: no generics, autoboxing, or enhanced-for.
 */
package com.luka.carplay.connectivity;

import com.luka.carplay.framework.Log;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;

public final class UsbUpmixLevel {

    private static final String TAG = "UsbUpmix";
    public static final String PATH = "/mnt/persist/carplay/usb_upmix_level";

    private static final Object lock = new Object();
    private static int wanted = -1;

    private UsbUpmixLevel() { }

    public static void publish(int level) {
        synchronized (lock) { wanted = level; }
        try {
            Thread t = new Thread(new Runnable() {
                public void run() {
                    synchronized (lock) { store(PATH, wanted); }
                }
            }, "carplay-usb-upmix");
            t.setDaemon(true);
            t.start();
        } catch (Throwable e) {
            Log.w(TAG, "not stored: " + e);
        }
    }

    /** true when the file holds the level afterwards. */
    public static boolean store(String path, int level) {
        if (level < 0 || level > 2) return false;
        if (load(path) == level) return true;
        File target = new File(path);
        File next = new File(path + ".new");
        FileOutputStream out = null;
        try {
            File dir = target.getParentFile();
            if (dir != null && !dir.isDirectory()) return false;   /* not installed */
            out = new FileOutputStream(next);
            out.write('0' + level);
            out.write('\n');
            out.getFD().sync();
            out.close();
            out = null;
            if (next.renameTo(target)) return true;
            Log.w(TAG, "rename failed: " + path);
        } catch (Throwable e) {
            Log.w(TAG, "not stored: " + e);
        } finally {
            if (out != null) try { out.close(); } catch (Throwable ignored) { }
        }
        next.delete();
        return false;
    }

    public static int load(String path) {
        FileInputStream in = null;
        try {
            if (!new File(path).isFile()) return -1;
            in = new FileInputStream(path);
            int c = in.read();
            return c >= '0' && c <= '2' ? c - '0' : -1;
        } catch (Throwable e) {
            return -1;
        } finally {
            if (in != null) try { in.close(); } catch (Throwable ignored) { }
        }
    }
}
