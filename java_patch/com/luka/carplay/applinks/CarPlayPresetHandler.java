/*
 * Integration between CarPlay AppLinks and MHI2Q's 1-8 physical favorite buttons.
 *
 * Registers OSGi IAppPresetExecutionHandler (executionType = 8) and
 * IAppPresetDefinitionHandler (type = 1, modelId = MODEL_APPLINKS_PICKER) so:
 *   - Short-pressing a 1-8 button assigned to a CarPlay app switches to CarPlay
 *     and launches "app:<bundleID>" via DSICarplay.requestUI2.
 *   - Touching (hovering) 1-8 shows PartialPopup 85 with the cached app PNG icon
 *     and app name, even offline before a phone connects.
 *   - Long-pressing 1-8 while highlighting an app in CarPlay Settings assigns it
 *     through Audi's native save popup flow.
 *   - Tapping a slot / app in CarPlay Settings directly assigns, overwrites, or
 *     clears slots 0..7 via PresetStorageProvider.
 *
 * Java 1.4 / Foundation 1.1 compatible.
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
package com.luka.carplay.applinks;

import com.luka.carplay.framework.Log;
import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.hmi.HMIService;
import de.audi.atip.hmi.model.HMIResourceLocator;
import de.audi.atip.hmi.model.PresetListRow;
import de.audi.atip.preset.DefinitionRequest;
import de.audi.atip.preset.ExecuteRequest;
import de.audi.atip.preset.IAppPresetDefinitionHandler;
import de.audi.atip.preset.IAppPresetExecutionHandler;
import de.audi.atip.preset.Preset;
import de.audi.tghu.hmi.evo.IHMIServiceEvo;
import de.audi.tghu.hmi.evo.IPresetPopupData;
import de.eso.widgets.preset.PresetManager;
import de.eso.widgets.preset.PresetPopupData;
import de.eso.widgets.preset.PresetStorageProvider;
import de.esolutions.hmi.widgets.audi.evo.widgets.IconController;
import de.esolutions.hmi.widgets.audi.evo.widgets.IconRenderer;
import de.esolutions.hmi.widgets.audi.evo.widgets.PresetPopupController;
import java.io.Serializable;
import java.util.Hashtable;
import org.osgi.framework.BundleContext;
import org.osgi.framework.ServiceRegistration;

public final class CarPlayPresetHandler implements IAppPresetDefinitionHandler, IAppPresetExecutionHandler {
    private static final String TAG = "AppLinksPreset";

    public static final int SLOT_COUNT = 8;
    public static final int EXECUTION_TYPE_CARPLAY = 8;
    public static final int MODEL_APPLINKS_PICKER = 2500599;
    public static final String DATA_PREFIX = "carplay:app:";
    private static final int CURSOR_COLOR_CARPLAY = -1;

    public static final class SlotInfo {
        public final int slot;
        public final boolean empty;
        public final boolean carPlay;
        public final String label;
        public final String subLabel;
        public final String bundleId;
        public final int category;
        public final String iconPath;

        SlotInfo(int slot, boolean empty, boolean carPlay, String label, String subLabel,
                 String bundleId, int category, String iconPath) {
            this.slot = slot;
            this.empty = empty;
            this.carPlay = carPlay;
            this.label = label;
            this.subLabel = subLabel;
            this.bundleId = bundleId;
            this.category = category;
            this.iconPath = iconPath;
        }
    }

    private static final CarPlayPresetHandler INSTANCE = new CarPlayPresetHandler();
    private static volatile PresetManager presetManagerRef;
    private static volatile IFrameworkAccess frameworkRef;
    private static volatile ServiceRegistration execReg;
    private static volatile ServiceRegistration defReg;
    private static volatile AppLinksManager.AppEntry[] pickerEntries = new AppLinksManager.AppEntry[0];

    private CarPlayPresetHandler() {}

    public static CarPlayPresetHandler getInstance() { return INSTANCE; }

    public static IFrameworkAccess getFramework() { return frameworkRef; }

    /** Called by PresetPatch in PresetManager.<init>. */
    public static void registerPresetManager(Object pm) {
        if (pm instanceof PresetManager) {
            presetManagerRef = (PresetManager) pm;
        }
    }

    /** Called by PresetPatch in PresetManager.handleExecution(int) right after OSGi registry lookup.
     *  If OSGi ServiceTracker missed/unregistered execType=8 (boot order, bundle restart, or boot failure),
     *  fall back directly to INSTANCE so pressing 1-8 still launches the saved CarPlay app. */
    public static IAppPresetExecutionHandler resolveExecutionHandler(
            IAppPresetExecutionHandler stock, int execType) {
        if (stock != null) return stock;
        if (execType == EXECUTION_TYPE_CARPLAY) {
            Log.w(TAG, "OSGi execution handler missing for execType=" + execType + "; using direct fallback");
            return INSTANCE;
        }
        return null;
    }

    /** Called by PresetPatch in PresetManager.sendDefinitionRequest(int) for TYPE_LIST lookups. */
    public static IAppPresetDefinitionHandler resolveDefinitionHandler(
            IAppPresetDefinitionHandler stock, int modelId) {
        if (stock != null) return stock;
        if (modelId == MODEL_APPLINKS_PICKER) {
            Log.w(TAG, "OSGi definition handler missing for modelId=" + modelId + "; using direct fallback");
            return INSTANCE;
        }
        return null;
    }

    /** Called by PresetPatch at PresetManagerNAR$1.run() entry (on the HMI EventDispatcher thread,
     *  serialized with saveToPersistence/clearSlot/hover).
     *  Blocks Radio's NAR MemoryListHandler / SdarsDsiUpListener from overwriting or clearing a CarPlay slot. */
    public static boolean shouldBlockExternalPresetOverwrite(
            Object pmObj, DefinitionRequest req, int incomingExecType) {
        if (incomingExecType == EXECUTION_TYPE_CARPLAY) return false;
        if (!(pmObj instanceof PresetManager) || req == null) return false;
        int slot = req.getPresetIndex();
        if (slot < 0 || slot >= SLOT_COUNT) return false;
        try {
            PresetStorageProvider storage = ((PresetManager) pmObj).getPresetStorageProvider();
            if (storage == null) return false;
            IPresetPopupData ppd = storage.getPersistedPresetPopupData(slot);
            if (ppd != null && isCarPlayPreset(ppd.getPreset())) {
                Log.i(TAG, "Blocked NAR external overwrite of CarPlay preset slot=" + (slot + 1)
                    + " (incoming execType=" + incomingExecType + ")");
                return true;
            }
        } catch (Throwable t) {
            Log.w(TAG, "shouldBlockExternalPresetOverwrite(" + slot + ") failed: " + t);
        }
        return false;
    }

    /** Register OSGi preset definition and execution handlers at HMI startup. */
    public static synchronized void boot(IFrameworkAccess fw) {
        if (fw == null) return;
        frameworkRef = fw;
        try {
            BundleContext ctx = fw.getBundleCxt();
            if (ctx == null) {
                Log.w(TAG, "OSGi preset handler registration deferred: BundleContext is null");
                return;
            }
            Hashtable props = new Hashtable();
            props.put("ApplicationName", "AppCarPlayAppLinks");
            boolean registered = false;
            if (execReg == null) {
                execReg = ctx.registerService(IAppPresetExecutionHandler.class.getName(), INSTANCE, props);
                registered = true;
            }
            if (defReg == null) {
                defReg = ctx.registerService(IAppPresetDefinitionHandler.class.getName(), INSTANCE, props);
                registered = true;
            }
            if (registered) {
                Log.i(TAG, "Registered OSGi 1-8 preset handlers (execType=" + EXECUTION_TYPE_CARPLAY + ")");
            }
        } catch (Throwable t) {
            Log.w(TAG, "OSGi preset handler registration failed: " + t);
        }
    }

    /** Unregister OSGi preset handlers on TerminalMode component deinit so a subsequent init()
     *  does not skip re-registration due to stale ServiceRegistration references. */
    public static synchronized void shutdown() {
        ServiceRegistration er = execReg;
        ServiceRegistration dr = defReg;
        execReg = null;
        defReg = null;
        if (er != null) {
            try { er.unregister(); } catch (Throwable ignored) {}
        }
        if (dr != null) {
            try { dr.unregister(); } catch (Throwable ignored) {}
        }
    }

    public static void setPickerEntries(AppLinksManager.AppEntry[] entries) {
        pickerEntries = entries != null ? entries : new AppLinksManager.AppEntry[0];
    }

    /** Encode bundleId + category in a standard java.lang.String for stock ObjectInputStream. */
    public static String encodePresetData(String bundleId, int category) {
        return DATA_PREFIX + bundleId + "|" + category;
    }

    public static boolean isCarPlayPreset(Preset p) {
        return p != null && p.getExecutionType() == EXECUTION_TYPE_CARPLAY
            && extractBundleId(p.getData()) != null;
    }

    public static String extractBundleId(Serializable data) {
        if (!(data instanceof String)) return null;
        String s = (String) data;
        if (!s.startsWith(DATA_PREFIX)) return null;
        int sep = s.indexOf('|', DATA_PREFIX.length());
        String b = (sep >= 0) ? s.substring(DATA_PREFIX.length(), sep) : s.substring(DATA_PREFIX.length());
        return AppLinksManager.isSafeBundleId(b) ? b : null;
    }

    public static int extractCategory(Serializable data) {
        if (!(data instanceof String)) return 0;
        String s = (String) data;
        if (!s.startsWith(DATA_PREFIX)) return 0;
        int sep = s.indexOf('|', DATA_PREFIX.length());
        if (sep < 0 || sep + 1 >= s.length()) return 0;
        try { return Integer.parseInt(s.substring(sep + 1)); }
        catch (Exception ignored) { return 0; }
    }

    /** Map a CarPlay app to a valid stock headline pill icon (1..7) for Kanzi PresetPopupHeadlineRendererHigh. */
    public static int headlineIconType(Serializable data) {
        String bundle = extractBundleId(data);
        int cat = extractCategory(data);
        if (bundle == null) return Preset.EXECUTION_TYPE_ONLINE;
        String low = bundle.toLowerCase();
        if (low.indexOf("map") >= 0 || low.indexOf("waze") >= 0 || low.indexOf("navi") >= 0 ||
            low.indexOf("2gis") >= 0 || low.indexOf("yandex") >= 0 || low.indexOf("sygic") >= 0 ||
            low.indexOf("tomtom") >= 0) {
            return Preset.EXECUTION_TYPE_NAVI;
        }
        if (low.indexOf("spotify") >= 0 || low.indexOf("music") >= 0 || low.indexOf("podcast") >= 0 ||
            low.indexOf("audible") >= 0 || low.indexOf("tidal") >= 0 || low.indexOf("deezer") >= 0 ||
            low.indexOf("tunein") >= 0 || low.indexOf("audio") >= 0 || low.indexOf("radio") >= 0 ||
            low.indexOf("zvuk") >= 0 || low.indexOf("soundcloud") >= 0) {
            return Preset.EXECUTION_TYPE_MEDIA;
        }
        if (low.indexOf("phone") >= 0 || low.indexOf("whatsapp") >= 0 || low.indexOf("telegram") >= 0 ||
            low.indexOf("teams") >= 0 || low.indexOf("zoom") >= 0 || low.indexOf("webex") >= 0 ||
            low.indexOf("skype") >= 0 || low.indexOf("message") >= 0) {
            return Preset.EXECUTION_TYPE_TELEPHONE;
        }
        if (cat == 3) return Preset.EXECUTION_TYPE_MEDIA;
        if (cat == 2) return Preset.EXECUTION_TYPE_NAVI;
        if (cat == 1 || cat == 4) return Preset.EXECUTION_TYPE_TELEPHONE;
        return Preset.EXECUTION_TYPE_ONLINE;
    }

    /* PartialPopup 85 Row 0 fits 38x38 cleanly in both 73px 2-row (layoutStored)
     * and 107px 3-row (layoutNew) grids regardless of prior hover history. */
    private static final int POPUP_PREVIEW_ICON_PX = 38;

    private final Object pinSyncLock = new Object();
    private java.util.Timer pinSyncTimer = null;
    private java.util.TimerTask pendingPinSyncTask = null;

    /** Called by PresetPatch inside PresetController.configureLayoutStored/New right before updateContent(). */
    public static void bindPreviewIcon(Object hmiServiceObj, Object iconCtrlObj, Object popupDataObj, int choiceModelId) {
        if (!(iconCtrlObj instanceof IconController)) return;
        IconController icon = (IconController) iconCtrlObj;
        Preset preset = (popupDataObj instanceof IPresetPopupData)
            ? ((IPresetPopupData) popupDataObj).getPreset() : null;
        if (preset != null && isCarPlayPreset(preset)) {
            String bundle = extractBundleId(preset.getData());
            String path = bundle != null ? AppLinksManager.getInstance().resolveIconPath(bundle) : null;
            if (path != null) {
                icon.setPreferredWidth(POPUP_PREVIEW_ICON_PX);
                icon.setPreferredHeight(POPUP_PREVIEW_ICON_PX);
                if (icon.getRenderer() instanceof IconRenderer) {
                    IconRenderer r = (IconRenderer) icon.getRenderer();
                    r.setScaleMode(IconRenderer.SCALE_MODE_AUTOSCALE_FIT);
                    r.setAutoscaleModification(IconRenderer.AUTOSCALE_ONLY_DOWN);
                }
                icon.setModel(new HMIResourceLocator(-1, path));
                return;
            }
        }
        /* Restore stock integer ChoiceModel and 1:1 scaling when not a CarPlay PNG preset. */
        icon.setPreferredWidth(-1);
        icon.setPreferredHeight(-1);
        if (icon.getRenderer() instanceof IconRenderer) {
            ((IconRenderer) icon.getRenderer()).setScaleMode(IconRenderer.SCALE_MODE_FIXED_FACTOR);
        }
        try {
            if (hmiServiceObj instanceof IHMIServiceEvo) {
                icon.setModel(((IHMIServiceEvo) hmiServiceObj).getChoiceModel(choiceModelId));
            } else if (hmiServiceObj instanceof HMIService) {
                icon.setModel(((HMIService) hmiServiceObj).getChoiceModel(choiceModelId));
            }
        } catch (Throwable ignored) {}
    }

    /* ---------- IAppPresetDefinitionHandler & IAppPresetExecutionHandler ---------- */

    public int getType() { return Preset.TYPE_LIST; }

    public int[] getModelIds() { return new int[]{ MODEL_APPLINKS_PICKER }; }

    public int getExecutionType() { return EXECUTION_TYPE_CARPLAY; }

    public void requestDefinition(DefinitionRequest req) {
        if (req == null) return;
        AppLinksManager.AppEntry[] entries = pickerEntries;
        int rowId = req.getRowId();
        if (rowId < 0 || rowId >= entries.length || entries[rowId] == null) {
            req.responseDefine(DefinitionRequest.RESULT_NOT_POSSIBLE, null, null, Preset.EXECUTION_TYPE_UNDEFINED);
            return;
        }
        AppLinksManager.AppEntry e = entries[rowId];
        AppLinksManager.getInstance().pinIconForPreset(e.bundleId);
        scheduleDelayedPinSync();
        PresetListRow preview = buildPreviewRow(e.displayName, "CarPlay");
        String data = encodePresetData(e.bundleId, e.category);
        req.responseDefine(DefinitionRequest.RESULT_OK, data, preview, EXECUTION_TYPE_CARPLAY);
        Log.i(TAG, "Defined preset via long-press slot=" + req.getPresetIndex() + " app=" + e.bundleId);
    }

    /** Called by PresetPatch right after PresetManager.saveToPersistence(slot) finishes. */
    public static void onPresetPersisted(int slot) {
        try {
            INSTANCE.cancelDelayedPinSync();
            INSTANCE.syncPinnedIconsForAllSlots();
        } catch (Throwable t) {
            Log.w(TAG, "onPresetPersisted(" + slot + ") failed: " + t);
        }
    }

    private void cancelDelayedPinSync() {
        synchronized (pinSyncLock) {
            if (pendingPinSyncTask != null) {
                try { pendingPinSyncTask.cancel(); } catch (Throwable ignored) {}
                pendingPinSyncTask = null;
            }
        }
    }

    private java.util.TimerTask newPinSyncTask() {
        return new java.util.TimerTask() {
            public void run() {
                try {
                    synchronized (pinSyncLock) {
                        if (pendingPinSyncTask != this) return;
                        pendingPinSyncTask = null;
                    }
                    syncPinnedIconsForAllSlots();
                } catch (Throwable t) {
                    Log.w(TAG, "pin sync timer failed: " + t);
                }
            }
        };
    }

    /** Fallback cleanup ONLY for cancelled hardware long-press popups where the user
     *  touched the button (pinning the preview icon in requestDefinition) and walked away
     *  without pressing. Normal saves are handled immediately by onPresetPersisted(slot). */
    private void scheduleDelayedPinSync() {
        synchronized (pinSyncLock) {
            if (pendingPinSyncTask != null) {
                try { pendingPinSyncTask.cancel(); } catch (Throwable ignored) {}
                pendingPinSyncTask = null;
            }
            try {
                if (pinSyncTimer == null) pinSyncTimer = new java.util.Timer(true);
                java.util.TimerTask task = newPinSyncTask();
                pendingPinSyncTask = task;
                pinSyncTimer.schedule(task, 15000L);
            } catch (Throwable ex) {
                try { if (pinSyncTimer != null) pinSyncTimer.cancel(); } catch (Throwable ignored) {}
                pinSyncTimer = null;
                pendingPinSyncTask = null;
                try {
                    pinSyncTimer = new java.util.Timer(true);
                    java.util.TimerTask retryTask = newPinSyncTask();
                    pendingPinSyncTask = retryTask;
                    pinSyncTimer.schedule(retryTask, 15000L);
                } catch (Throwable ex2) {
                    try { if (pinSyncTimer != null) pinSyncTimer.cancel(); } catch (Throwable ignored) {}
                    pinSyncTimer = null;
                    pendingPinSyncTask = null;
                    Log.w(TAG, "scheduleDelayedPinSync failed: " + ex2);
                }
            }
        }
    }

    public void requestExecute(ExecuteRequest req) {
        if (req == null || req.getPreset() == null) {
            Log.w(TAG, "requestExecute skipped: null request or preset");
            return;
        }
        String bundle = extractBundleId(req.getPreset().getData());
        if (bundle == null) {
            Log.w(TAG, "requestExecute failed: invalid preset data=" + req.getPreset().getData());
            req.responseExecute(ExecuteRequest.RESULT_ERROR);
            return;
        }
        boolean ok = AppLinksManager.getInstance().launchApp(bundle);
        if (!ok) {
            Log.w(TAG, "requestExecute(" + bundle + ") failed");
        } else {
            Log.i(TAG, "requestExecute(" + bundle + ") -> OK");
        }
        req.responseExecute(ok ? ExecuteRequest.RESULT_OK : ExecuteRequest.RESULT_ERROR);
    }

    /* ---------- Slot Inspection & Direct Assignment from Settings UI ---------- */

    public SlotInfo getSlotInfo(int slot) {
        if (slot < 0 || slot >= SLOT_COUNT) return null;
        PresetManager pm = presetManagerRef;
        if (pm == null) return new SlotInfo(slot, true, false, "", "", null, 0, null);
        try {
            PresetStorageProvider storage = pm.getPresetStorageProvider();
            if (storage == null) return new SlotInfo(slot, true, false, "", "", null, 0, null);
            IPresetPopupData ppd = storage.getPersistedPresetPopupData(slot);
            if (ppd == null || ppd.getPreset() == null) {
                return new SlotInfo(slot, true, false, "", "", null, 0, null);
            }
            Preset p = ppd.getPreset();
            if (p.getType() == Preset.TYPE_UNDEFINED || p.getExecutionType() == Preset.EXECUTION_TYPE_UNDEFINED) {
                return new SlotInfo(slot, true, false, "", "", null, 0, null);
            }
            PresetListRow row = p.getPreview();
            String main = row != null && row.getMainLabel() != null ? row.getMainLabel() : "";
            String sub = row != null && row.getSubLabel() != null ? row.getSubLabel() : "";
            if (isCarPlayPreset(p)) {
                String bundle = extractBundleId(p.getData());
                int cat = extractCategory(p.getData());
                String path = AppLinksManager.getInstance().resolveIconPath(bundle);
                if (main.length() == 0) main = bundle;
                return new SlotInfo(slot, false, true, main, sub, bundle, cat, path);
            }
            if (main.length() == 0) main = "Preset #" + (slot + 1);
            return new SlotInfo(slot, false, false, main, sub, null, 0, null);
        } catch (Throwable t) {
            Log.w(TAG, "getSlotInfo(" + slot + ") failed: " + t);
            return new SlotInfo(slot, true, false, "", "", null, 0, null);
        }
    }

    public boolean assignAppToSlot(int slot, AppLinksManager.AppEntry app) {
        if (slot < 0 || slot >= SLOT_COUNT || app == null || !AppLinksManager.isSafeBundleId(app.bundleId)) {
            return false;
        }
        PresetManager pm = presetManagerRef;
        if (pm == null) {
            Log.w(TAG, "assignAppToSlot skipped: PresetManager not captured yet");
            return false;
        }
        try {
            PresetStorageProvider storage = pm.getPresetStorageProvider();
            PresetListRow preview = buildPreviewRow(app.displayName, "CarPlay");
            String data = encodePresetData(app.bundleId, app.category);
            Preset preset = new Preset(Preset.TYPE_LIST, MODEL_APPLINKS_PICKER, 0, preview, data, EXECUTION_TYPE_CARPLAY);
            PresetPopupData ppd = new PresetPopupData(0, CURSOR_COLOR_CARPLAY, preset, null, null, slot, null);
            ppd.setLayoutType(0);
            storage.setPresetPopupDataToStore(slot, ppd);
            storage.saveToPersistence(slot);
            AppLinksManager.getInstance().pinIconForPreset(app.bundleId);
            syncPinnedIconsForAllSlots();
            refreshHeadline(pm);
            Log.i(TAG, "Assigned slot " + (slot + 1) + " -> " + app.bundleId + " (" + app.displayName + ")");
            return true;
        } catch (Throwable t) {
            Log.w(TAG, "assignAppToSlot failed: " + t);
            return false;
        }
    }

    public boolean clearSlot(int slot) {
        if (slot < 0 || slot >= SLOT_COUNT) return false;
        PresetManager pm = presetManagerRef;
        if (pm == null) return false;
        try {
            PresetStorageProvider storage = pm.getPresetStorageProvider();
            storage.setPresetPopupDataToStore(slot, storage.getNoEntryStoredPresetPopupData());
            storage.saveToPersistence(slot);
            syncPinnedIconsForAllSlots();
            refreshHeadline(pm);
            Log.i(TAG, "Cleared preset slot " + (slot + 1));
            return true;
        } catch (Throwable t) {
            Log.w(TAG, "clearSlot failed: " + t);
            return false;
        }
    }

    /** Returns true if bundleId is currently saved on any of the 8 preset buttons. */
    public boolean isBundleAssignedToAnySlot(String bundleId) {
        if (bundleId == null || bundleId.length() == 0) return false;
        if (presetManagerRef == null) return false;
        for (int s = 0; s < SLOT_COUNT; s++) {
            SlotInfo info = getSlotInfo(s);
            if (info != null && info.carPlay && bundleId.equals(info.bundleId)) {
                return true;
            }
        }
        return false;
    }

    /** Prune persistent icon files so only icons currently saved on slots 1-8 remain on flash. */
    public void syncPinnedIconsForAllSlots() {
        PresetManager pm = presetManagerRef;
        if (pm == null) return;
        try {
            if (pm.getPresetStorageProvider() == null) return;
        } catch (Throwable t) {
            return;
        }
        String[] pinned = new String[SLOT_COUNT];
        int n = 0;
        for (int s = 0; s < SLOT_COUNT; s++) {
            SlotInfo info = getSlotInfo(s);
            if (info != null && info.carPlay && info.bundleId != null && info.bundleId.length() > 0) {
                pinned[n++] = info.bundleId;
            }
        }
        String[] exact = new String[n];
        System.arraycopy(pinned, 0, exact, 0, n);
        AppLinksManager.getInstance().syncPinnedIcons(exact);
    }

    private static void refreshHeadline(PresetManager pm) {
        try {
            PresetPopupController ppc = pm.getPresetPopupController();
            if (ppc != null) {
                ppc.setIconTypes();
                ppc.triggerRepaint();
            }
        } catch (Throwable ignored) {}
    }

    private static PresetListRow buildPreviewRow(String mainLabel, String subLabel) {
        PresetListRow row = new PresetListRow();
        row.setRecordSet(0);
        row.setMainLabel(mainLabel != null && mainLabel.length() > 0 ? mainLabel : "CarPlay");
        row.setSubLabel(subLabel != null ? subLabel : "CarPlay");
        return row;
    }
}
