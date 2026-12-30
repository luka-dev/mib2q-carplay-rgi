/*
 * Per-phone CarPlay AppLinks catalog and persistent icon path manager.
 *
 * Listens on CarplayBus for EVT_APPLINKS_CATALOG / EVT_APPLINKS_ICON, keys
 * catalogs per connected phone (TMDevice uniqueID + device name), and persists
 * them to /mnt/persist/carplay/applinks/phones.dat so cached app names and
 * icon PNGs stay available for preset hover previews and Settings offline.
 *
 * Java 1.4 / Foundation 1.1 compatible (no generics, no autoboxing).
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
package com.luka.carplay.applinks;

import com.luka.carplay.bus.CarplayBus;
import com.luka.carplay.core.CarPlayApp;
import com.luka.carplay.framework.Log;
import com.luka.carplay.input.ConsoleKeyCarPlay;
import de.audi.app.terminalmode.device.TMDevice;
import de.audi.app.terminalmode.device.TMDeviceID;
import de.audi.atip.base.IFrameworkAccess;
import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStreamReader;
import java.io.OutputStreamWriter;
import java.util.ArrayList;
import java.util.Timer;
import java.util.TimerTask;

public final class AppLinksManager implements CarplayBus.Listener {
    private static final String TAG = "AppLinks";
    public static final String DEFAULT_ROOT_DIR = "/mnt/persist/carplay/applinks";
    /* QNX /tmp (/dev/shmem) does not support subdirectories: transient icons live flat in /tmp. */
    public static final String DEFAULT_TEMP_DIR = "/tmp";
    public static final String TEMP_ICON_PREFIX = "carplay_icon_";
    private static final String PHONES_FILE = "phones.dat";
    private static final String FILE_HEADER = "APPLINKS_V1";
    private static final int MAX_PHONES = 16;
    private static final int MAX_CATALOG_PARTS = 64;
    private static final long ICON_SAVE_DEBOUNCE_MS = 1500L;
    private static final String KEY_DEFAULT = "default";

    public static final class AppEntry {
        public final String bundleId;
        public String displayName;
        public int category;
        public String iconHash;
        public String iconPath;

        public AppEntry(String bundleId, String displayName, int category, String iconHash, String iconPath) {
            this.bundleId = bundleId;
            this.displayName = displayName != null && displayName.length() > 0 ? displayName : bundleId;
            this.category = category;
            this.iconHash = iconHash != null ? iconHash : "";
            this.iconPath = iconPath != null ? iconPath : "";
        }
    }

    public static final class PhoneProfile {
        public final String phoneKey;
        public String phoneName;
        public long lastUpdatedMs;
        public AppEntry[] apps;

        PhoneProfile(String phoneKey, String phoneName, long lastUpdatedMs, AppEntry[] apps) {
            this.phoneKey = phoneKey;
            this.phoneName = phoneName != null && phoneName.length() > 0 ? phoneName : phoneKey;
            this.lastUpdatedMs = lastUpdatedMs;
            this.apps = apps != null ? apps : new AppEntry[0];
        }
    }

    public interface Listener {
        void onAppLinksUpdated();
    }

    private static AppLinksManager instance;

    private final Object lock = new Object();
    private final Object iconIoLock = new Object();
    private final ArrayList phones = new ArrayList(); /* PhoneProfile */
    private final ArrayList listeners = new ArrayList(); /* Listener */
    private String rootDir = DEFAULT_ROOT_DIR;
    private String tempDir = DEFAULT_TEMP_DIR;
    private boolean started = false;
    private volatile boolean loaded = false;

    private String activePhoneKey = null;
    private String activePhoneName = null;
    private int deviceGeneration;
    private int currentCatalogGen = -1;
    private int lastCatalogState = -1;
    private boolean sessionHasCatalog = false;
    private AppEntry[] pendingApps = null;

    /* Chunked EVT_APPLINKS_CATALOG assembly state (guarded by lock). */
    private int chunkBusGen = -1;
    private int chunkGen = -1;
    private int chunkTotalParts = 0;
    private AppEntry[][] chunkParts = null;
    private int lastReplayBusGen = -1;
    private int lastReplayRequestedGen = -1;
    private int lastHandoverReplayBusGen = -1;
    private int lastHandoverReplayDeviceGen = -1;

    /* One timer serializes phones.dat writes. Only the next save is queued,
     * never a backlog of snapshots. State below is guarded by lock. */
    private Timer saveTimer = null;
    private SaveTask pendingSaveTask = null;
    private boolean saveRunning = false;
    private boolean saveDirty = false;

    private AppLinksManager() {}

    public static synchronized AppLinksManager getInstance() {
        if (instance == null) instance = new AppLinksManager();
        return instance;
    }

    private static String normalizeDir(String dir, String fallback) {
        if (dir == null || dir.length() == 0) return fallback;
        int end = dir.length();
        while (end > 1 && dir.charAt(end - 1) == '/') end--;
        return dir.substring(0, end);
    }

    public synchronized void setStorageRootForTest(String dir) {
        synchronized (lock) {
            /* A test reload must observe the completed save, including any
             * disconnect flush. Never carry work across storage roots. */
            if (!awaitSavesLocked(0)) throw new IllegalStateException("Interrupted waiting for AppLinks save");
            saveDirty = false;
            rootDir = normalizeDir(dir, DEFAULT_ROOT_DIR);
            phones.clear();
            loaded = false;
            resetDeviceCatalogLocked();
        }
        loadFromDisk();
    }

    public void setTempDirForTest(String dir) {
        synchronized (lock) {
            tempDir = normalizeDir(dir, DEFAULT_TEMP_DIR);
        }
    }

    public synchronized void start() {
        loadFromDisk();
        if (started) return;
        started = true;
        CarplayBus bus = CarplayBus.getInstance();
        bus.on(CarplayBus.EVT_APPLINKS_CATALOG, this);
        bus.on(CarplayBus.EVT_APPLINKS_ICON, this);
        bus.start();
        Log.i(TAG, "AppLinksManager started (phones cached=" + getPhoneCount() + ")");
    }

    public void addListener(Listener l) {
        if (l == null) return;
        synchronized (lock) {
            if (!listeners.contains(l)) listeners.add(l);
        }
    }

    public void removeListener(Listener l) {
        if (l == null) return;
        synchronized (lock) { listeners.remove(l); }
    }

    private void notifyListeners() {
        Object[] snap;
        synchronized (lock) {
            snap = listeners.toArray();
        }
        for (int i = 0; i < snap.length; i++) {
            try { ((Listener) snap[i]).onAppLinksUpdated(); }
            catch (Throwable t) { Log.w(TAG, "listener error: " + t); }
        }
    }

    public void onDeviceChanged(TMDevice dev, boolean active) {
        boolean changed = false;
        loadFromDisk();
        synchronized (lock) {
            if (!active || dev == null || !dev.isCarplayDevice()) {
                if (saveDirty) scheduleSaveLocked(0);
                if (activePhoneKey != null || activePhoneName != null
                        || pendingApps != null || sessionHasCatalog) {
                    changed = true;
                }
                clearEphemeralIconPathsLocked();
                activePhoneKey = null;
                activePhoneName = null;
                resetDeviceCatalogLocked();
            } else {
                String key = keyForDevice(dev);
                String name = friendlyName(dev);
                if (activePhoneKey != null && !activePhoneKey.equals(key)) {
                    resetDeviceCatalogLocked();
                    changed = true;
                }
                activePhoneKey = key;
                activePhoneName = name;
                if (pendingApps != null && currentCatalogGen != CarplayBus.getInstance().getConnectionGeneration()) {
                    pendingApps = null;
                    sessionHasCatalog = false;
                    lastCatalogState = -1;
                    changed = true;
                }
                /* If catalog arrived from native hook just before TMDevice became ACTIVE, claim it. */
                if (pendingApps != null && key != null) {
                    upsertPhoneLocked(key, name, System.currentTimeMillis(), pendingApps);
                    pendingApps = null;
                    scheduleSaveLocked(0);
                    changed = true;
                } else {
                    PhoneProfile p = findPhoneLocked(key);
                    if (p != null && name != null && !name.equals(p.phoneName)) {
                        p.phoneName = name;
                        scheduleSaveLocked(0);
                        changed = true;
                    }
                }
            }
        }
        if (changed) {
            if (!active || dev == null || !dev.isCarplayDevice()) {
                purgeTmpIcons();
                try { CarPlayPresetHandler.getInstance().syncPinnedIconsForAllSlots(); }
                catch (Throwable ignored) {}
            }
            notifyListeners();
        }
    }

    private void clearEphemeralIconPathsLocked() {
        String tmpPrefix = tempDir + "/" + TEMP_ICON_PREFIX;
        for (int i = 0; i < phones.size(); i++) {
            PhoneProfile p = (PhoneProfile) phones.get(i);
            if (p == null || p.apps == null) continue;
            for (int j = 0; j < p.apps.length; j++) {
                AppEntry a = p.apps[j];
                if (a != null && a.iconPath != null && a.iconPath.startsWith(tmpPrefix)) {
                    a.iconPath = "";
                }
            }
        }
    }

    /** Defense-in-depth purge of flat transient /tmp/carplay_icon_* files on disconnect
     *  (complements C-hook applinks_shutdown() in case dio_manager was SIGKILL'd). */
    public void purgeTmpIcons() {
        String tmpBase;
        synchronized (lock) { tmpBase = tempDir; }
        File dir = new File(tmpBase);
        if (!dir.isDirectory()) return;
        File[] files = dir.listFiles();
        if (files == null) return;
        for (int i = 0; i < files.length; i++) {
            File f = files[i];
            if (f == null || !f.isFile()) continue;
            String name = f.getName();
            if (!name.startsWith(TEMP_ICON_PREFIX)) continue;
            if (name.endsWith(".png") || name.endsWith(".jpg")
                    || name.endsWith(".hash") || name.endsWith(".tmp")) {
                f.delete();
            }
        }
    }

    private static String keyForDevice(TMDevice dev) {
        if (dev == null) return null;
        TMDeviceID uid = dev.getUniqueID();
        String raw = (uid != null && uid.address != null && uid.address.length() > 0)
            ? uid.address
            : ("name:" + friendlyName(dev));
        return sanitizeId(raw);
    }

    private static String friendlyName(TMDevice dev) {
        String n = dev != null ? dev.getDevicename() : null;
        if (n != null && n.length() > 0 && !"isNativeLittleEndian".equals(n)) return n;
        TMDeviceID uid = dev != null ? dev.getUniqueID() : null;
        return (uid != null && uid.address != null) ? uid.address : "iPhone";
    }

    static String sanitizeId(String s) {
        if (s == null || s.length() == 0) return KEY_DEFAULT;
        StringBuffer sb = new StringBuffer();
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-') {
                sb.append(c);
            } else {
                sb.append('_');
            }
        }
        return sb.length() > 0 ? sb.toString() : KEY_DEFAULT;
    }

    public int getLastCatalogState() {
        synchronized (lock) { return lastCatalogState; }
    }

    public int getPhoneCount() {
        loadFromDisk();
        synchronized (lock) { return phones.size(); }
    }

    public PhoneProfile[] getPhones() {
        loadFromDisk();
        synchronized (lock) { return copyPhonesLocked(); }
    }

    private PhoneProfile[] copyPhonesLocked() {
        PhoneProfile[] out = new PhoneProfile[phones.size()];
        for (int i = 0; i < phones.size(); i++)
            out[i] = copyProfile((PhoneProfile) phones.get(i));
        return out;
    }

    public PhoneProfile getActiveOrFirstPhone() {
        loadFromDisk();
        synchronized (lock) {
            String key = activePhoneKey;
            if (key == null) {
                TMDevice d = safeActiveDevice();
                if (d != null) key = keyForDevice(d);
            }
            if (key != null) {
                PhoneProfile p = findPhoneLocked(key);
                if (p != null) return copyProfile(p);
            }
            return phones.isEmpty() ? null : copyProfile((PhoneProfile) phones.get(0));
        }
    }

    public String getActivePhoneKey() {
        synchronized (lock) {
            if (activePhoneKey != null) return activePhoneKey;
            TMDevice d = safeActiveDevice();
            return d != null ? keyForDevice(d) : null;
        }
    }

    public String getActivePhoneName() {
        synchronized (lock) {
            if (activePhoneName != null) return activePhoneName;
            TMDevice d = safeActiveDevice();
            return d != null ? friendlyName(d) : null;
        }
    }

    public AppEntry findApp(String phoneKey, String bundleId) {
        if (bundleId == null || bundleId.length() == 0) return null;
        loadFromDisk();
        synchronized (lock) {
            if (phoneKey != null) {
                PhoneProfile p = findPhoneLocked(phoneKey);
                AppEntry found = findAppInProfile(p, bundleId);
                if (found != null) return copyEntry(found);
            }
            for (int i = 0; i < phones.size(); i++) {
                AppEntry found = findAppInProfile((PhoneProfile) phones.get(i), bundleId);
                if (found != null) return copyEntry(found);
            }
            return null;
        }
    }

    /** Resolve an existing local PNG/JPG icon path:
     *  1. Persistent saved-preset icon under rootDir/icons/
     *  2. Transient session icon under tempDir/icons/ (while phone is connected)
     *  3. Cached AppEntry.iconPath on disk. */
    public String resolveIconPath(String bundleId) {
        if (!isSafeBundleId(bundleId)) return null;
        String persistBase;
        String tmpBase;
        String entryPath = null;
        loadFromDisk();
        synchronized (lock) {
            persistBase = rootDir;
            tmpBase = tempDir;
            for (int i = 0; i < phones.size(); i++) {
                AppEntry e = findAppInProfile((PhoneProfile) phones.get(i), bundleId);
                if (e != null && e.iconPath != null && e.iconPath.length() > 0) {
                    entryPath = e.iconPath;
                    break;
                }
            }
        }
        String pPng = persistBase + "/icons/" + bundleId + ".png";
        if (new File(pPng).isFile()) return pPng;
        String pJpg = persistBase + "/icons/" + bundleId + ".jpg";
        if (new File(pJpg).isFile()) return pJpg;
        String tPng = tmpBase + "/" + TEMP_ICON_PREFIX + bundleId + ".png";
        if (new File(tPng).isFile()) return tPng;
        String tJpg = tmpBase + "/" + TEMP_ICON_PREFIX + bundleId + ".jpg";
        if (new File(tJpg).isFile()) return tJpg;
        if (entryPath != null && new File(entryPath).isFile()) return entryPath;
        return null;
    }

    /** Copy a bundle's transient icon into rootDir/icons/ so it survives disconnect/reboot
     *  for saved 1-8 preset buttons. Returns the persistent path or null if unavailable. */
    public String pinIconForPreset(String bundleId) {
        if (!isSafeBundleId(bundleId)) return null;
        String srcPath = resolveTransientOrEntryIconPath(bundleId);
        if (srcPath == null) return null;
        String hash = findHashForBundle(bundleId);
        return pinIconFromPath(bundleId, hash, srcPath);
    }

    private String resolveTransientOrEntryIconPath(String bundleId) {
        String tmpBase;
        String persistBase;
        String entryPath = null;
        loadFromDisk();
        synchronized (lock) {
            tmpBase = tempDir;
            persistBase = rootDir;
            for (int i = 0; i < phones.size(); i++) {
                AppEntry e = findAppInProfile((PhoneProfile) phones.get(i), bundleId);
                if (e != null && e.iconPath != null && e.iconPath.length() > 0) {
                    entryPath = e.iconPath;
                    break;
                }
            }
        }
        /* Prefer freshest flat transient /tmp icon if present, then entry path, then already-pinned icon. */
        String tPng = tmpBase + "/" + TEMP_ICON_PREFIX + bundleId + ".png";
        if (new File(tPng).isFile()) return tPng;
        String tJpg = tmpBase + "/" + TEMP_ICON_PREFIX + bundleId + ".jpg";
        if (new File(tJpg).isFile()) return tJpg;
        if (entryPath != null && new File(entryPath).isFile()) return entryPath;
        String pPng = persistBase + "/icons/" + bundleId + ".png";
        if (new File(pPng).isFile()) return pPng;
        String pJpg = persistBase + "/icons/" + bundleId + ".jpg";
        if (new File(pJpg).isFile()) return pJpg;
        return null;
    }

    private String findHashForBundle(String bundleId) {
        synchronized (lock) {
            String key = activePhoneKey;
            if (key != null) {
                AppEntry e = findAppInProfile(findPhoneLocked(key), bundleId);
                if (e != null && e.iconHash != null && e.iconHash.length() > 0) return e.iconHash;
            }
            for (int i = 0; i < phones.size(); i++) {
                AppEntry e = findAppInProfile((PhoneProfile) phones.get(i), bundleId);
                if (e != null && e.iconHash != null && e.iconHash.length() > 0) return e.iconHash;
            }
        }
        return "";
    }

    private boolean isIconPinnedOnDisk(String bundleId) {
        if (!isSafeBundleId(bundleId)) return false;
        String base;
        synchronized (lock) { base = rootDir; }
        return new File(base + "/icons/" + bundleId + ".png").isFile()
            || new File(base + "/icons/" + bundleId + ".jpg").isFile();
    }

    private String pinIconFromPath(String bundleId, String hash, String srcPath, boolean updateEntries) {
        if (!isSafeBundleId(bundleId) || srcPath == null || srcPath.length() == 0) return null;
        File src = new File(srcPath);
        if (!src.isFile()) return null;

        String persistBase;
        synchronized (lock) { persistBase = rootDir; }
        String persistedPath;
        synchronized (iconIoLock) {
            File iconsDir = new File(persistBase, "icons");
            if (!iconsDir.exists() && !iconsDir.mkdirs()) return null;

            String low = srcPath.toLowerCase();
            String ext = low.endsWith(".jpg") ? "jpg" : "png";
            String altExt = "png".equals(ext) ? "jpg" : "png";
            File dst = new File(iconsDir, bundleId + "." + ext);

            if (!dst.getAbsolutePath().equals(src.getAbsolutePath())) {
                File tmp = new File(iconsDir, bundleId + "." + ext + ".tmp");
                if (!copyFileAtomic(src, tmp, dst)) return null;
                File alt = new File(iconsDir, bundleId + "." + altExt);
                if (alt.exists()) alt.delete();
            }

            /* Keep .hash beside persistent icon so C-hook can reuse it without re-fetching. */
            if (hash != null && hash.length() > 0) {
                writeHashFileAtomic(new File(iconsDir, bundleId + ".hash"), hash);
            } else {
                File parent = src.getParentFile();
                File srcHash = new File(parent, TEMP_ICON_PREFIX + bundleId + ".hash");
                if (!srcHash.isFile()) srcHash = new File(parent, bundleId + ".hash");
                File dstHash = new File(iconsDir, bundleId + ".hash");
                if (srcHash.isFile() && !dstHash.getAbsolutePath().equals(srcHash.getAbsolutePath())) {
                    copyFileAtomic(srcHash, new File(iconsDir, bundleId + ".hash.tmp"), dstHash);
                }
            }
            persistedPath = dst.getAbsolutePath();
        }
        if (updateEntries) {
            synchronized (lock) {
                for (int i = 0; i < phones.size(); i++) {
                    AppEntry e = findAppInProfile((PhoneProfile) phones.get(i), bundleId);
                    if (e != null) {
                        boolean sameHash = (e.iconHash == null || e.iconHash.length() == 0
                            || hash == null || hash.length() == 0 || hash.equals(e.iconHash));
                        if (sameHash) e.iconPath = persistedPath;
                    }
                }
                scheduleSaveLocked(ICON_SAVE_DEBOUNCE_MS);
            }
        }
        Log.i(TAG, "Pinned persistent preset icon: " + persistedPath);
        return persistedPath;
    }

    private String pinIconFromPath(String bundleId, String hash, String srcPath) {
        return pinIconFromPath(bundleId, hash, srcPath, true);
    }

    /** Delete any files in rootDir/icons/ whose bundleId is no longer saved on any 1-8 slot. */
    public void syncPinnedIcons(String[] pinnedBundles) {
        String persistBase;
        synchronized (lock) { persistBase = rootDir; }
        synchronized (iconIoLock) {
            File iconsDir = new File(persistBase, "icons");
            if (!iconsDir.isDirectory()) return;
            File[] files = iconsDir.listFiles();
            if (files == null) return;
            for (int i = 0; i < files.length; i++) {
                File f = files[i];
                if (f == null || !f.isFile()) continue;
                String name = f.getName();
                String stem = null;
                if (name.endsWith(".png") || name.endsWith(".jpg")) {
                    stem = name.substring(0, name.length() - 4);
                } else if (name.endsWith(".hash")) {
                    stem = name.substring(0, name.length() - 5);
                } else if (name.endsWith(".tmp")) {
                    f.delete();
                    continue;
                } else {
                    continue;
                }
                if (!containsString(pinnedBundles, stem)) {
                    if (f.delete()) {
                        Log.i(TAG, "Removed unpinned persistent icon file: " + name);
                    }
                }
            }
        }
    }

    private static boolean containsString(String[] arr, String val) {
        if (arr == null || val == null) return false;
        for (int i = 0; i < arr.length; i++) {
            if (val.equals(arr[i])) return true;
        }
        return false;
    }

    private static boolean copyFileAtomic(File src, File tmp, File dst) {
        FileInputStream fis = null;
        FileOutputStream fos = null;
        try {
            fis = new FileInputStream(src);
            fos = new FileOutputStream(tmp);
            byte[] buf = new byte[4096];
            int r;
            while ((r = fis.read(buf)) > 0) {
                fos.write(buf, 0, r);
            }
            fos.flush();
            try { fos.getFD().sync(); } catch (Throwable ignored) {}
            fos.close();
            fos = null;
            fis.close();
            fis = null;
            if (tmp.renameTo(dst)) return true;
            File bak = new File(dst.getParentFile(), dst.getName() + ".bak");
            if (bak.exists()) bak.delete();
            boolean movedOld = dst.exists() && dst.renameTo(bak);
            if (tmp.renameTo(dst)) {
                if (movedOld) bak.delete();
                return true;
            }
            if (movedOld) bak.renameTo(dst);
            tmp.delete();
            return false;
        } catch (Throwable t) {
            Log.w(TAG, "copyFileAtomic failed: " + t);
            tmp.delete();
            return false;
        } finally {
            if (fis != null) try { fis.close(); } catch (Throwable ignored) {}
            if (fos != null) try { fos.close(); } catch (Throwable ignored) {}
        }
    }

    private static void writeHashFileAtomic(File dst, String hashHex) {
        File tmp = new File(dst.getParentFile(), dst.getName() + ".tmp");
        FileOutputStream fos = null;
        OutputStreamWriter w = null;
        try {
            fos = new FileOutputStream(tmp);
            w = new OutputStreamWriter(fos, "UTF-8");
            w.write(hashHex);
            w.write('\n');
            w.flush();
            try { fos.getFD().sync(); } catch (Throwable ignored) {}
            w.close();
            w = null;
            fos = null;
            if (!tmp.renameTo(dst)) {
                dst.delete();
                if (!tmp.renameTo(dst)) tmp.delete();
            }
        } catch (Throwable ignored) {
            tmp.delete();
        } finally {
            if (w != null) try { w.close(); } catch (Throwable ignored) {}
            else if (fos != null) try { fos.close(); } catch (Throwable ignored) {}
        }
    }

    public boolean launchApp(String bundleId) {
        if (!isSafeBundleId(bundleId)) {
            Log.w(TAG, "launchApp skipped: unsafe bundleId=" + bundleId);
            return false;
        }
        if (!CarPlayApp.isActive()) {
            Log.w(TAG, "launchApp(" + bundleId + ") skipped: CarPlay inactive");
            return false;
        }
        IFrameworkAccess fw = CarPlayApp.framework();
        if (fw == null) fw = CarPlayPresetHandler.getFramework();
        boolean ok = ConsoleKeyCarPlay.openUrl("app:" + bundleId, fw);
        if (!ok) {
            Log.w(TAG, "launchApp(" + bundleId + ") -> false (fw=" + (fw != null) + ")");
        } else {
            Log.i(TAG, "launchApp(" + bundleId + ") -> true");
        }
        return ok;
    }

    public void requestRefreshFromHook() {
        CarplayBus.getInstance().sendBinary(CarplayBus.CMD_APPLINKS_REFRESH, new byte[]{ 1 });
    }

    public static boolean isSafeBundleId(String bundleId) {
        if (bundleId == null || bundleId.length() == 0 || bundleId.length() > 128) return false;
        if (bundleId.charAt(0) == '.') return false;
        if (bundleId.indexOf("..") >= 0 || bundleId.indexOf('/') >= 0 || bundleId.indexOf('\\') >= 0) return false;
        for (int i = 0; i < bundleId.length(); i++) {
            char c = bundleId.charAt(i);
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_')) {
                return false;
            }
        }
        return true;
    }

    public void onFrame(int type, int flags, byte[] payload, int len) {
        if (type == CarplayBus.EVT_APPLINKS_CATALOG) {
            handleCatalogFrame(payload, len);
        } else if (type == CarplayBus.EVT_APPLINKS_ICON) {
            handleIconFrame(payload, len);
        }
    }

    private void resetDeviceCatalogLocked() {
        deviceGeneration++;
        pendingApps = null;
        sessionHasCatalog = false;
        lastCatalogState = -1;
        clearCatalogChunksLocked();
    }

    private void clearCatalogChunksLocked() {
        chunkBusGen = -1;
        chunkGen = -1;
        chunkTotalParts = 0;
        chunkParts = null;
        lastReplayBusGen = -1;
        lastReplayRequestedGen = -1;
    }

    private void handleCatalogFrame(byte[] payload, int len) {
        int busGen = CarplayBus.getInstance().getDispatchGeneration();
        int deviceGen;
        synchronized (lock) { deviceGen = deviceGeneration; }
        CarplayBus.Data d = CarplayBus.parseText(payload, len);
        int state = d.num("state", 0);
        int n = d.num("n", 0);
        if (n < 0) n = 0;
        int gen = d.num("gen", -1);
        int part = d.num("part", 0);
        int parts = d.num("parts", 1);
        String dir = d.str("dir", "");

        if (state != 2) {
            boolean cleared;
            synchronized (lock) {
                if (deviceGen != deviceGeneration || busGen != CarplayBus.getInstance().getConnectionGeneration()) return;
                cleared = sessionHasCatalog || pendingApps != null || chunkParts != null || lastCatalogState != state;
                lastCatalogState = state;
                sessionHasCatalog = false;
                pendingApps = null;
                clearCatalogChunksLocked();
            }
            if (cleared) notifyListeners();
            return;
        }

        int safeN = n;
        if (safeN < 0) safeN = 0;
        if (safeN > 256) safeN = 256;
        ArrayList list = new ArrayList(safeN);
        for (int i = 0; i < safeN; i++) {
            String raw = d.str("a." + i);
            if (raw == null) continue;
            AppEntry e = parseBusAppLine(raw, dir);
            if (e != null) list.add(e);
        }
        AppEntry[] partArr = new AppEntry[list.size()];
        for (int i = 0; i < list.size(); i++) partArr[i] = (AppEntry) list.get(i);

        AppEntry[] completeArr = null;
        boolean needReplay = false;
        loadFromDisk();
        synchronized (lock) {
            if (busGen != CarplayBus.getInstance().getConnectionGeneration()) return;
            if (deviceGen != deviceGeneration) {
                /* A -> B handover landed while this catalog was being parsed; the bus
                 * already consumed the sticky frame, so request a cached replay for the
                 * newly active phone on this live connection (at most once per handover). */
                if (activePhoneKey != null && !sessionHasCatalog
                        && (lastHandoverReplayBusGen != busGen
                            || lastHandoverReplayDeviceGen != deviceGeneration)) {
                    lastHandoverReplayBusGen = busGen;
                    lastHandoverReplayDeviceGen = deviceGeneration;
                    needReplay = true;
                }
            } else if (parts <= 1) {
                clearCatalogChunksLocked();
                completeArr = partArr;
            } else if (parts <= MAX_CATALOG_PARTS && part >= 0 && part < parts) {
                if (chunkParts == null || chunkBusGen != busGen || chunkGen != gen || chunkTotalParts != parts) {
                    chunkBusGen = busGen;
                    chunkGen = gen;
                    chunkTotalParts = parts;
                    chunkParts = new AppEntry[parts][];
                }
                chunkParts[part] = partArr;
                boolean allPresent = true;
                int totalCount = 0;
                for (int i = 0; i < parts; i++) {
                    if (chunkParts[i] == null) { allPresent = false; break; }
                    totalCount += chunkParts[i].length;
                }
                if (allPresent) {
                    completeArr = new AppEntry[totalCount];
                    int off = 0;
                    for (int i = 0; i < parts; i++) {
                        System.arraycopy(chunkParts[i], 0, completeArr, off, chunkParts[i].length);
                        off += chunkParts[i].length;
                    }
                    clearCatalogChunksLocked();
                } else if (part > 0 && chunkParts[0] == null
                        && (lastReplayBusGen != busGen || lastReplayRequestedGen != gen)) {
                    /* Late Java connect saw sticky trailing chunk: ask C hook to replay cached chunks. */
                    lastReplayBusGen = busGen;
                    lastReplayRequestedGen = gen;
                    needReplay = true;
                }
            }
            if (completeArr != null) acceptCatalogLocked(completeArr, state, busGen);
        }
        if (needReplay) {
            CarplayBus.getInstance().sendBinaryForGeneration(busGen, CarplayBus.CMD_APPLINKS_REFRESH, new byte[]{ 2 });
        }
        if (completeArr == null) return;
        Log.i(TAG, "Catalog updated: apps=" + completeArr.length + " (gen=" + busGen + ")");
        notifyListeners();
    }

    private void acceptCatalogLocked(AppEntry[] apps, int state, int busGen) {
        if (activePhoneKey == null) {
            TMDevice dev = safeActiveDevice();
            if (dev != null && dev.isCarplayDevice()) {
                activePhoneKey = keyForDevice(dev);
                activePhoneName = friendlyName(dev);
            }
        }
        if (activePhoneKey != null) {
            upsertPhoneLocked(activePhoneKey, activePhoneName, System.currentTimeMillis(), apps);
            pendingApps = null;
            scheduleSaveLocked(0);
        } else {
            pendingApps = apps;
        }
        lastCatalogState = state;
        sessionHasCatalog = true;
        currentCatalogGen = busGen;
    }

    private void handleIconFrame(byte[] payload, int len) {
        CarplayBus.Data d = CarplayBus.parseText(payload, len);
        String bundle = d.str("bundle");
        String hash = d.str("hash", "");
        String path = d.str("path", "");
        if (!isSafeBundleId(bundle) || path.length() == 0) return;

        boolean updated = false;
        boolean needPersist = false;
        boolean pinned = isIconPinnedOnDisk(bundle);
        if (!pinned) {
            try { pinned = CarPlayPresetHandler.getInstance().isBundleAssignedToAnySlot(bundle); }
            catch (Throwable ignored) {}
        }
        String effectivePath = path;
        if (pinned) {
            String persisted = pinIconFromPath(bundle, hash, path, false);
            if (persisted != null) {
                effectivePath = persisted;
                needPersist = true;
                if (!persisted.equals(path)) updated = true;
            }
        }
        loadFromDisk();
        synchronized (lock) {
            String key = activePhoneKey;
            if (key == null) {
                TMDevice dev = safeActiveDevice();
                if (dev != null && dev.isCarplayDevice()) key = keyForDevice(dev);
            }
            if (key != null) {
                PhoneProfile active = findPhoneLocked(key);
                AppEntry e = findAppInProfile(active, bundle);
                if (e != null) {
                    if (!effectivePath.equals(e.iconPath) || (hash.length() > 0 && !hash.equals(e.iconHash))) {
                        if (hash.length() > 0 && !hash.equals(e.iconHash)) needPersist = true;
                        e.iconPath = effectivePath;
                        if (hash.length() > 0) e.iconHash = hash;
                        updated = true;
                    }
                }
            }
            /* For offline profiles, never overwrite a distinct iconHash; only populate missing
             * iconPath or matching-hash path. */
            for (int i = 0; i < phones.size(); i++) {
                PhoneProfile p = (PhoneProfile) phones.get(i);
                if (key != null && key.equals(p.phoneKey)) continue;
                AppEntry e = findAppInProfile(p, bundle);
                if (e != null && !effectivePath.equals(e.iconPath)) {
                    boolean sameHash = (e.iconHash == null || e.iconHash.length() == 0
                        || hash.length() == 0 || hash.equals(e.iconHash));
                    if (sameHash) {
                        e.iconPath = effectivePath;
                        updated = true;
                    }
                }
            }
            if (pendingApps != null) {
                for (int i = 0; i < pendingApps.length; i++) {
                    if (bundle.equals(pendingApps[i].bundleId)) {
                        pendingApps[i].iconPath = effectivePath;
                        if (hash.length() > 0) pendingApps[i].iconHash = hash;
                    }
                }
            }
            /* Transient /tmp icons do not touch phones.dat on flash unless pinned or hash changed. */
            if (updated && needPersist) scheduleSaveLocked(ICON_SAVE_DEBOUNCE_MS);
        }
        if (updated) notifyListeners();
    }

    private static AppEntry parseBusAppLine(String raw, String baseDir) {
        int p1 = raw.indexOf('|');
        if (p1 < 0) return null;
        int p2 = raw.indexOf('|', p1 + 1);
        if (p2 < 0) return null;
        int p3 = raw.indexOf('|', p2 + 1);
        if (p3 < 0) return null;
        int p4 = raw.indexOf('|', p3 + 1);
        if (p4 < 0) return null;

        int cat = 0;
        try { cat = Integer.parseInt(raw.substring(0, p1)); } catch (Exception ignored) {}
        String hash = raw.substring(p1 + 1, p2);
        String bundle = raw.substring(p2 + 1, p3);
        String path = raw.substring(p3 + 1, p4);
        String name = unescapeVal(raw.substring(p4 + 1));
        if (!isSafeBundleId(bundle)) return null;
        if (("png".equals(path) || "jpg".equals(path)) && baseDir != null && baseDir.length() > 0) {
            path = baseDir + "/" + TEMP_ICON_PREFIX + bundle + "." + path;
        }
        return new AppEntry(bundle, name, cat, hash, path);
    }

    private void upsertPhoneLocked(String key, String name, long ts, AppEntry[] apps) {
        /* Preserve cached iconPath/iconHash for apps already seen before if latest event lacked path. */
        PhoneProfile existing = findPhoneLocked(key);
        if (existing != null) {
            for (int i = 0; i < apps.length; i++) {
                if (apps[i].iconPath == null || apps[i].iconPath.length() == 0) {
                    AppEntry prev = findAppInProfile(existing, apps[i].bundleId);
                    if (prev != null && prev.iconPath != null && prev.iconPath.length() > 0) {
                        boolean sameHash = (apps[i].iconHash == null || apps[i].iconHash.length() == 0
                            || prev.iconHash == null || prev.iconHash.length() == 0
                            || apps[i].iconHash.equals(prev.iconHash));
                        /* resolveIconPath and the save worker check existence off-lock. */
                        if (sameHash) {
                            apps[i].iconPath = prev.iconPath;
                        }
                    }
                }
            }
            phones.remove(existing);
        }
        phones.add(0, new PhoneProfile(key, name, ts, apps));
        while (phones.size() > MAX_PHONES) {
            phones.remove(phones.size() - 1);
        }
    }

    private PhoneProfile findPhoneLocked(String key) {
        if (key == null) return null;
        for (int i = 0; i < phones.size(); i++) {
            PhoneProfile p = (PhoneProfile) phones.get(i);
            if (key.equals(p.phoneKey)) return p;
        }
        return null;
    }

    private static AppEntry findAppInProfile(PhoneProfile p, String bundleId) {
        if (p == null || p.apps == null || bundleId == null) return null;
        for (int i = 0; i < p.apps.length; i++) {
            if (bundleId.equals(p.apps[i].bundleId)) return p.apps[i];
        }
        return null;
    }

    private static PhoneProfile copyProfile(PhoneProfile p) {
        AppEntry[] copy = new AppEntry[p.apps.length];
        for (int i = 0; i < p.apps.length; i++) copy[i] = copyEntry(p.apps[i]);
        return new PhoneProfile(p.phoneKey, p.phoneName, p.lastUpdatedMs, copy);
    }

    private static AppEntry copyEntry(AppEntry e) {
        return new AppEntry(e.bundleId, e.displayName, e.category, e.iconHash, e.iconPath);
    }

    private static TMDevice safeActiveDevice() {
        try { return CarPlayApp.activeDevice(); }
        catch (Throwable t) { return null; }
    }

    /* ---------- Disk Persistence ---------- */

    public void loadFromDisk() {
        /* start() loads once before bus registration. Keep even the lazy
         * first read outside the lock shared with the event handlers. */
        if (loaded) return;
        synchronized (this) {
            if (loaded) return;
            ArrayList cached = new ArrayList();
            readPhones(new File(rootDir, PHONES_FILE), cached);
            synchronized (lock) {
                phones.addAll(cached);
                loaded = true;
            }
        }
    }

    private static void readPhones(File f, ArrayList cached) {
        if (!f.isFile()) return;
        BufferedReader br = null;
        try {
            br = new BufferedReader(new InputStreamReader(new FileInputStream(f), "UTF-8"));
            String hdr = br.readLine();
            if (!FILE_HEADER.equals(hdr)) return;
            PhoneProfile cur = null;
            ArrayList curApps = new ArrayList();
            String line;
            while ((line = br.readLine()) != null) {
                if (line.startsWith("P\t")) {
                    if (cur != null) {
                        addLoadedProfile(cached, cur, curApps);
                        curApps.clear();
                    }
                    String[] parts = splitTabs(line, 4);
                    if (parts != null) {
                        long ts = 0L;
                        try { ts = Long.parseLong(parts[3]); } catch (Exception ignored) {}
                        cur = new PhoneProfile(unescapeVal(parts[1]), unescapeVal(parts[2]), ts, null);
                    } else {
                        cur = null;
                    }
                } else if (line.startsWith("A\t") && cur != null) {
                    String[] parts = splitTabs(line, 6);
                    if (parts != null) {
                        int cat = 0;
                        try { cat = Integer.parseInt(parts[1]); } catch (Exception ignored) {}
                        String hash = unescapeVal(parts[2]);
                        String bundle = unescapeVal(parts[3]);
                        String path = unescapeVal(parts[4]);
                        String name = unescapeVal(parts[5]);
                        if (isSafeBundleId(bundle)) {
                            curApps.add(new AppEntry(bundle, name, cat, hash, path));
                        }
                    }
                }
            }
            if (cur != null) addLoadedProfile(cached, cur, curApps);
        } catch (Throwable t) {
            Log.w(TAG, "load phones.dat failed: " + t);
        } finally {
            if (br != null) try { br.close(); } catch (Throwable ignored) {}
        }
    }

    private static void addLoadedProfile(ArrayList cached, PhoneProfile cur, ArrayList curApps) {
        AppEntry[] arr = new AppEntry[curApps.size()];
        for (int i = 0; i < curApps.size(); i++) arr[i] = (AppEntry) curApps.get(i);
        cur.apps = arr;
        cached.add(cur);
    }

    /** Component teardown only. An ordinary disconnect never waits on disk. */
    public boolean flushUntil(long deadline) {
        synchronized (lock) {
            if (deadline <= System.currentTimeMillis()) return !saveDirty && !saveRunning;
            if (saveDirty) scheduleSaveLocked(0);
            return awaitSavesLocked(deadline) && !saveDirty;
        }
    }

    private boolean awaitSavesLocked(long deadline) {
        while (saveRunning || pendingSaveTask != null) {
            long remaining = deadline == 0 ? 0 : deadline - System.currentTimeMillis();
            if (deadline != 0 && remaining <= 0) return false;
            try { lock.wait(remaining); }
            catch (InterruptedException e) {
                Thread.currentThread().interrupt();
                return false;
            }
        }
        return true;
    }

    private final class SaveTask extends TimerTask {
        final boolean immediate;
        boolean retry = true;

        SaveTask(boolean immediate) {
            this.immediate = immediate;
        }

        public void run() {
            boolean saved = false;
            boolean claimed = false;
            try {
                PhoneProfile[] snapshot;
                String root;
                String tmpPrefix;
                synchronized (lock) {
                    if (pendingSaveTask != this) return;
                    pendingSaveTask = null;
                    claimed = true;
                    saveRunning = true;
                    saveDirty = false;
                    snapshot = copyPhonesLocked();
                    root = rootDir;
                    tmpPrefix = tempDir + "/" + TEMP_ICON_PREFIX;
                }
                saved = saveSnapshot(snapshot, root, tmpPrefix);
            } catch (Throwable t) {
                Log.w(TAG, "save phones.dat failed: " + t);
            } finally {
                if (claimed) finishSave(saved, retry);
            }
        }
    }

    private void finishSave(boolean saved, boolean retry) {
        synchronized (lock) {
            saveRunning = false;
            /* A newer request already owns its own save. Otherwise
             * retry once, then stay dirty for the next update. */
            if (!saved && !saveDirty) {
                saveDirty = true;
                if (retry) {
                    scheduleSaveLocked(ICON_SAVE_DEBOUNCE_MS);
                    if (pendingSaveTask != null) pendingSaveTask.retry = false;
                }
            }
            lock.notifyAll();
        }
    }

    private void scheduleSaveLocked(long delayMs) {
        saveDirty = true;
        if (pendingSaveTask != null) {
            if (pendingSaveTask.immediate || delayMs != 0) {
                pendingSaveTask.retry = true;
                return;
            }
            /* A full catalog or disconnect takes precedence over icon debounce. */
            pendingSaveTask.cancel();
        }
        try {
            if (saveTimer == null) saveTimer = new Timer(true);
            pendingSaveTask = new SaveTask(delayMs == 0);
            saveTimer.schedule(pendingSaveTask, delayMs);
        } catch (Throwable e) {
            pendingSaveTask = null;
            if (e instanceof IllegalStateException) saveTimer = null;
            lock.notifyAll();
            Log.w(TAG, "scheduleSave failed: " + e);
        }
    }

    private static boolean saveSnapshot(PhoneProfile[] snapshot, String root, String tmpPrefix) throws java.io.IOException {
        File dir = new File(root);
        if (!dir.exists() && !dir.mkdirs()) return false;
        File tmp = new File(dir, PHONES_FILE + ".tmp");
        File dst = new File(dir, PHONES_FILE);
        boolean committed = false;
        FileOutputStream fos = null;
        OutputStreamWriter w = null;
        try {
            fos = new FileOutputStream(tmp);
            w = new OutputStreamWriter(fos, "UTF-8");
            w.write(FILE_HEADER);
            w.write('\n');
            for (int i = 0; i < snapshot.length; i++) {
                PhoneProfile p = snapshot[i];
                w.write("P\t");
                w.write(escapeVal(p.phoneKey));
                w.write('\t');
                w.write(escapeVal(p.phoneName));
                w.write('\t');
                w.write(Long.toString(p.lastUpdatedMs));
                w.write('\n');
                for (int j = 0; j < p.apps.length; j++) {
                    AppEntry a = p.apps[j];
                    /* Do not persist ephemeral /tmp icon paths to flash phones.dat. */
                    String savedIconPath = (a.iconPath.length() > 0 && !a.iconPath.startsWith(tmpPrefix)
                        && new File(a.iconPath).isFile())
                        ? a.iconPath : "";
                    w.write("A\t");
                    w.write(Integer.toString(a.category));
                    w.write('\t');
                    w.write(escapeVal(a.iconHash));
                    w.write('\t');
                    w.write(escapeVal(a.bundleId));
                    w.write('\t');
                    w.write(escapeVal(savedIconPath));
                    w.write('\t');
                    w.write(escapeVal(a.displayName));
                    w.write('\n');
                }
            }
            w.flush();
            fos.getFD().sync();
            w.close();
            w = null;
            fos = null;
            /* Same directory on POSIX/QNX. Leave the last good file in
             * place on failure instead of moving it out of the way. */
            committed = tmp.renameTo(dst);
            if (!committed) Log.w(TAG, "save phones.dat rename failed");
            return committed;
        } finally {
            if (w != null) try { w.close(); } catch (Throwable ignored) {}
            else if (fos != null) try { fos.close(); } catch (Throwable ignored) {}
            if (!committed) tmp.delete();
        }
    }

    private static String escapeVal(String s) {
        if (s == null) return "";
        StringBuffer sb = new StringBuffer(s.length());
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            if (c == '\\') sb.append("\\\\");
            else if (c == '\t') sb.append("\\t");
            else if (c == '\n' || c == '\r') sb.append(' ');
            else if (c == '|') sb.append("\\p");
            else sb.append(c);
        }
        return sb.toString();
    }

    private static String unescapeVal(String s) {
        if (s == null) return "";
        StringBuffer sb = new StringBuffer(s.length());
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            if (c == '\\' && i + 1 < s.length()) {
                char n = s.charAt(++i);
                if (n == '\\') sb.append('\\');
                else if (n == 't') sb.append('\t');
                else if (n == 'p') sb.append('|');
                else if (n == 'n') sb.append(' ');
                else sb.append(n);
            } else {
                sb.append(c);
            }
        }
        return sb.toString();
    }

    private static String[] splitTabs(String line, int count) {
        String[] out = new String[count];
        int start = 0;
        for (int i = 0; i < count - 1; i++) {
            int tab = line.indexOf('\t', start);
            if (tab < 0) return null;
            out[i] = line.substring(start, tab);
            start = tab + 1;
        }
        out[count - 1] = line.substring(start);
        return out;
    }
}
