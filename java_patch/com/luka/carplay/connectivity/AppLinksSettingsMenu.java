/*
 * Native Audi EVO High submenu inside CarPlay Settings (SCREEN_ABOUT_CARPLAY)
 * for assigning CarPlay apps to physical favorite buttons 1-8.
 *
 * Flow:
 *   Assign App to Favorite (PAGE_MAIN)
 *     -> App list (PAGE_PICK_APP, with "Refresh app list" at top):
 *        highlight an app and press & hold physical favorite button 1-8 to save
 *        via Audi's native PresetManager flow (no click action / no slot submenu).
 *
 * Uses authentic Audi EVO High widget types and patterns (verified against stock
 * ConnectivityScreenBag / MediaScreenBag / SettingsScreenBag2 / MenuItemBuilder):
 *   - Main entry row: TYPE_SUBMENU (4) matching stock WLAN / CarPlay settings
 *   - TitleBarWidget: updates both title and breadcrumb ("CarPlay settings <-
 *     Assign App to Favorite") and restores the original localized "Options"
 *     breadcrumb on Back
 *   - Hardware BACK key pops to PAGE_MAIN (no non-OEM "< Back" row) and restores
 *     focus to the originating row
 *   - PAGE_PICK_APP: "Refresh app list" at row 0, optional iPhone switcher when
 *     multiple phones are cached, then CarPlay apps as TYPE_ACTION (1) with
 *     crisp left PNG icons (ACTION_LEFT_ICON_BITMAPS, no right chevron), no OK
 *     click action, infoline hold-1-8 hint, and PresetPopupData for hardware
 *     long-press 1-8 saving directly from the list
 *
 * Original main-page MenuItemControllers are preserved intact across submenu
 * navigation so screen.views and live ChoiceModel bindings stay valid on Back.
 *
 * Java 1.4 / Foundation 1.1 compatible.
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
package com.luka.carplay.connectivity;

import com.luka.carplay.applinks.AppLinksManager;
import com.luka.carplay.applinks.CarPlayPresetHandler;
import com.luka.carplay.core.CarPlayApp;
import com.luka.carplay.framework.Log;
import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.hmi.HMIService;
import de.audi.atip.hmi.event.EventDispatcher;
import de.audi.atip.hmi.event.KeyEvent;
import de.audi.atip.hmi.event.RunnableEvent;
import de.audi.atip.hmi.model.HMIModel;
import de.audi.atip.hmi.model.HMIResourceLocator;
import de.audi.atip.hmi.modelaccess.HMIModelGUI;
import de.audi.atip.hmi.view.HMIView;
import de.audi.atip.preset.Preset;
import de.audi.tghu.connectivity.hmi.evohigh.FontFactory;
import de.audi.tghu.hmi.evo.IPresetPopupData;
import de.eso.widgets.preset.PresetPopupData;
import de.esolutions.hmi.widgets.audi.base.AbstractScreenWidget;
import de.esolutions.hmi.widgets.audi.base.AbstractWidget;
import de.esolutions.hmi.widgets.audi.base.widgets.AbstractWidgetController;
import de.esolutions.hmi.widgets.audi.evo.high.widgets.CompositeRendererHigh;
import de.esolutions.hmi.widgets.audi.evo.widgets.IconController;
import de.esolutions.hmi.widgets.audi.evo.widgets.IconRenderer;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.MenuController;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.MenuItemController;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.MenuItemIndex;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.MultiLineMenuItemController;
import java.util.ArrayList;
import java.util.List;
import java.util.Timer;
import java.util.TimerTask;

final class AppLinksSettingsMenu implements AppLinksManager.Listener, ModUpdateMenu.View {
    private static final String TAG = "AppLinksUi";

    static final int PAGE_MAIN = 0;
    static final int PAGE_PICK_APP = 1;
    private static final int PAGE_UPDATE = 2;
    private static final int INTERNAL_ID_UPDATE = 2509966;
    private static final int INTERNAL_ID_UPDATE_ROWS = 2511000;

    /* 4,000 dynamic text IDs (>7x 256 apps * 2 strings + headers). */
    static final int DYNAMIC_TEXT_BASE = 2501700;
    static final int DYNAMIC_TEXT_MAX = 2505700;
    private static final long REFRESH_DEBOUNCE_MS = 250L;

    /* Deterministic internal IDs so focus survives live refreshes and Back navigation. */
    private static final int INTERNAL_ID_PHONE_SWITCH   = 2509960;
    private static final int INTERNAL_ID_REFRESH        = 2509961;
    private static final int INTERNAL_ID_EMPTY_INFO     = 2509965;
    private static final int INTERNAL_ID_SEC_BASE       = 2509970;
    private static final int INTERNAL_ID_APP_BASE       = 2510000; /* + app index */

    /* Stock Audi EVO High bitmaps & color palettes (verified in MenuItemBuilder bytecode).
     * TYPE_SUBMENU draws right chevron from bitmaps[0..3]=39; TYPE_ACTION with
     * ACTION_LEFT_ICON_BITMAPS omits the right chevron and creates a left IconController
     * from bitmaps[4..7]. */
    private static final int[] SUBMENU_BITMAPS           = new int[]{ 39, 39, 39, 39 };
    private static final int[] ACTION_LEFT_ICON_BITMAPS  = new int[]{ -1, -1, -1, -1, 0, 0, 0, 0 };
    private static final int[] PLAIN_BITMAPS             = new int[]{ -1, -1, -1, -1 };
    private static final int[] PREVIEW_COLOR_INDICES     = new int[]{ 3, 0, 4, 0, 2, 3 };

    /* Icon sizing tuned to Audi EVO High 29pt row height (~52px). */
    private static final int PICKER_ICON_PX  = 36;

    interface MainPageCallback {
        void onMainPageRestored();
    }

    private static String[] dynamicTexts = new String[256];
    private static int dynamicCount = 0;
    private static volatile AppLinksSettingsMenu activeInstance;
    private volatile String updateTitle;

    private final IFrameworkAccess fw;
    private final AbstractScreenWidget screen;
    private final MenuController menu;
    private final int terminal;
    private final MainPageCallback mainCallback;

    private AbstractWidget[] mainItems = null;
    private MenuItemController mainEntryItem = null;
    private MenuItemController updateEntry;
    private ModUpdateMenu update;
    private boolean returnToUpdate;
    private int mainBreadcrumbTextId = -1;

    private int page = PAGE_MAIN;
    private String selectedPhoneKey = null;
    private boolean rebuilding = false;
    private boolean listenerRegistered = false;
    private boolean disconnectResetPending = false;

    private final Object refreshLock = new Object();
    private Timer refreshTimer = null;
    private TimerTask pendingRefreshTask = null;

    AppLinksSettingsMenu(IFrameworkAccess fw, AbstractScreenWidget screen,
                         MenuController menu, int terminal, MainPageCallback mainCallback) {
        this.fw = fw;
        this.screen = screen;
        this.menu = menu;
        this.terminal = terminal;
        this.mainCallback = mainCallback;
        AppLinksSettingsMenu prev = activeInstance;
        activeInstance = this;
        if (prev != null && prev != this) {
            prev.closeUpdate();
            prev.detachListener();
        }
    }

    private boolean isScreenConnected() {
        return screen != null && screen.isConnected();
    }

    private void setListenerActive(boolean want) {
        if (want && !listenerRegistered) {
            AppLinksManager.getInstance().addListener(this);
            listenerRegistered = true;
        } else if (!want && listenerRegistered) {
            detachListener();
        }
    }

    private void detachListener() {
        cancelPendingRefresh();
        if (listenerRegistered) {
            listenerRegistered = false;
            AppLinksManager.getInstance().removeListener(this);
        }
    }

    private void cancelPendingRefresh() {
        synchronized (refreshLock) {
            if (pendingRefreshTask != null) {
                try { pendingRefreshTask.cancel(); } catch (Throwable ignored) {}
                pendingRefreshTask = null;
            }
        }
    }

    static synchronized boolean hasDynamicText(int id) {
        if (id == ModUpdateText.TITLE_ID) return getDynamicText(id) != null;
        if (id < DYNAMIC_TEXT_BASE) return false;
        int idx = id - DYNAMIC_TEXT_BASE;
        return idx >= 0 && idx < dynamicCount && dynamicTexts[idx] != null;
    }

    static synchronized String getDynamicText(int id) {
        if (id == ModUpdateText.TITLE_ID) {
            AppLinksSettingsMenu active = activeInstance;
            return active == null ? null : active.updateTitle;
        }
        if (id < DYNAMIC_TEXT_BASE) return null;
        int idx = id - DYNAMIC_TEXT_BASE;
        if (idx >= 0 && idx < dynamicCount) return dynamicTexts[idx];
        return null;
    }

    private static synchronized void resetDynamicTexts() {
        for (int i = 0; i < dynamicCount; i++) {
            dynamicTexts[i] = null;
        }
        dynamicCount = 0;
    }

    private static synchronized int allocText(String s) {
        if (s == null) s = "";
        int maxCount = DYNAMIC_TEXT_MAX - DYNAMIC_TEXT_BASE;
        if (dynamicCount >= dynamicTexts.length) {
            int nextCap = dynamicTexts.length * 2;
            if (nextCap > maxCount) nextCap = maxCount;
            if (dynamicCount >= nextCap) {
                return DYNAMIC_TEXT_BASE;
            }
            String[] grown = new String[nextCap];
            System.arraycopy(dynamicTexts, 0, grown, 0, dynamicTexts.length);
            dynamicTexts = grown;
        }
        int id = DYNAMIC_TEXT_BASE + dynamicCount;
        dynamicTexts[dynamicCount++] = s;
        return id;
    }

    /** Creates the native TYPE_SUBMENU entry row placed inside Main Settings Controls section. */
    MenuItemController createMainEntryItem(int labelId, int hintId, int internalId) {
        mainEntryItem = createEntry(labelId, hintId, internalId, new Runnable() {
            public void run() {
                openPickAppPage(-1);
            }
        });
        return mainEntryItem;
    }

    MenuItemController createUpdateEntry(final String[] words) {
        updateTitle = words[ModUpdateText.TITLE];
        updateEntry = createEntry(ModUpdateText.TITLE_ID, -1, INTERNAL_ID_UPDATE, new Runnable() {
            public void run() {
                if (page != PAGE_MAIN || !isScreenConnected() || activeInstance != AppLinksSettingsMenu.this) return;
                captureMainStateIfNeeded();
                page = PAGE_UPDATE;
                returnToUpdate = true;
                update = new ModUpdateMenu(fw, AppLinksSettingsMenu.this, words, new ModUpdateClient());
                renderCurrentPage(false, -1);
                update.start();
            }
        });
        return updateEntry;
    }

    private MenuItemController createEntry(int labelId, int hintId, int internalId, Runnable action) {
        DynamicMenuItem item = new DynamicMenuItem(this, null, -1, null, action, false);
        CompositeRendererHigh r = new CompositeRendererHigh(item);
        item.setRenderer(r);
        r.setFonts(FontFactory.getFonts(0, terminal, fw));
        item.setBitmaps(SUBMENU_BITMAPS);
        item.setLabelId(labelId);
        if (hintId >= 0) item.setInfolineTextIdEnabled(hintId);
        item.setHasInfolineDisclaimer(false);
        item.setGlassplateInsetsTop(7);
        item.setGlassplateInsetsBottom(6);
        item.setInternalID(internalId);
        item.setType(MenuItemController.TYPE_SUBMENU);
        item.setWidgetID(1);
        return item;
    }

    private void closeUpdate() {
        if (update != null) {
            update.close();
            update = null;
        }
    }

    public void redraw(ModUpdateMenu source) {
        if (source != update || page != PAGE_UPDATE) return;
        if (!isScreenConnected()) { closeUpdate(); return; }
        renderCurrentPage(false, -1);
    }

    private void buildUpdatePage(final ModUpdateMenu source) {
        ModUpdateMenu.Row[] rows = source.rows();
        for (int i = 0; i < rows.length; i++) {
            final ModUpdateMenu.Row row = rows[i];
            // Even informational rows must be reachable with the rotary controller.
            MenuItemController item = createActionItem(allocText(row.text), -1, -1, null, new Runnable() {
                public void run() {
                    if (source != update || page != PAGE_UPDATE || !isScreenConnected()) return;
                    if ("BACK".equals(row.action)) handleBack();
                    else source.choose(row);
                }
            }, INTERNAL_ID_UPDATE_ROWS + i);
            menu.addWithPosition(item, i);
        }
    }

    private TimerTask newRefreshTask() {
        return new TimerTask() {
            public void run() {
                try {
                    synchronized (refreshLock) {
                        if (pendingRefreshTask != this) return;
                        pendingRefreshTask = null;
                    }
                    dispatchDebouncedRefresh();
                } catch (Throwable t) {
                    Log.w(TAG, "refresh timer failed: " + t);
                }
            }
        };
    }

    public void onAppLinksUpdated() {
        if (!listenerRegistered) return;
        synchronized (refreshLock) {
            if (pendingRefreshTask != null) return;
            try {
                if (refreshTimer == null) refreshTimer = new Timer(true);
                TimerTask task = newRefreshTask();
                pendingRefreshTask = task;
                refreshTimer.schedule(task, REFRESH_DEBOUNCE_MS);
            } catch (Throwable e) {
                try { if (refreshTimer != null) refreshTimer.cancel(); } catch (Throwable ignored) {}
                refreshTimer = null;
                pendingRefreshTask = null;
                try {
                    refreshTimer = new Timer(true);
                    TimerTask retryTask = newRefreshTask();
                    pendingRefreshTask = retryTask;
                    refreshTimer.schedule(retryTask, REFRESH_DEBOUNCE_MS);
                } catch (Throwable e2) {
                    try { if (refreshTimer != null) refreshTimer.cancel(); } catch (Throwable ignored) {}
                    refreshTimer = null;
                    pendingRefreshTask = null;
                    Log.w(TAG, "scheduleRefresh failed: " + e2);
                }
            }
        }
    }

    private void dispatchDebouncedRefresh() {
        if (!listenerRegistered) return;
        IFrameworkAccess f = fw;
        if (f == null || f.getHMIService() == null) return;
        EventDispatcher d = f.getHMIService().getEventDispatcher();
        if (d == null) return;
        Runnable task = new Runnable() {
            public void run() {
                if (isScreenConnected() && page == PAGE_PICK_APP) {
                    renderCurrentPage(true, -1);
                }
            }
        };
        if (d.isDispatchThread()) {
            task.run();
        } else {
            try { d.postEvent(new RunnableEvent(task)); }
            catch (Throwable ignored) {}
        }
    }

    private void captureMainStateIfNeeded() {
        if (mainBreadcrumbTextId < 0 && screen != null) {
            mainBreadcrumbTextId = CarPlaySettingsUi.getScreenBreadcrumbTextId(screen);
        }
        if (mainItems != null || menu == null) return;
        List children = menu.getChildren();
        if (children == null) return;
        ArrayList captured = new ArrayList(children.size());
        for (int i = 0; i < children.size(); i++) {
            Object c = children.get(i);
            if (c instanceof MultiLineMenuItemController || c instanceof MenuItemController) {
                captured.add(c);
            }
        }
        mainItems = new AbstractWidget[captured.size()];
        for (int i = 0; i < captured.size(); i++) {
            mainItems[i] = (AbstractWidget) captured.get(i);
        }
    }

    private void openPickAppPage(int focusAppIndex) {
        if (page == PAGE_UPDATE) return;
        returnToUpdate = false;
        captureMainStateIfNeeded();
        page = PAGE_PICK_APP;
        setListenerActive(true);
        int focusId = (focusAppIndex >= 0) ? (INTERNAL_ID_APP_BASE + focusAppIndex) : -1;
        renderCurrentPage(false, focusId);
    }

    boolean handleBack() {
        if (page == PAGE_PICK_APP || page == PAGE_UPDATE) {
            closeUpdate();
            page = PAGE_MAIN;
            setListenerActive(false);
            renderCurrentPage(false, -1);
            return true;
        }
        return false;
    }

    private void renderCurrentPage(boolean preserveFocus, int explicitFocusInternalId) {
        if (menu == null || screen == null) return;

        int targetFocusId = explicitFocusInternalId;
        if (targetFocusId < 0 && preserveFocus) {
            targetFocusId = getFocusedInternalId();
        }

        rebuilding = true;
        try {
            clearMenuItems();
            resetDynamicTexts();

            AbstractWidget restoreWidget = null;
            int defaultFocusId = -1;
            if (page == PAGE_MAIN) {
                setTitleAndBreadcrumb(CarPlaySettingsUi.TEXT_TITLE, mainBreadcrumbTextId);
                restoreMainItems();
                restoreWidget = returnToUpdate ? updateEntry : mainEntryItem;
            } else if (page == PAGE_PICK_APP) {
                setTitleAndBreadcrumb(CarPlaySettingsUi.TEXT_FAV_BUTTONS, CarPlaySettingsUi.TEXT_TITLE);
                defaultFocusId = buildPickAppPage();
            } else if (page == PAGE_UPDATE && update != null) {
                setTitleAndBreadcrumb(ModUpdateText.TITLE_ID, CarPlaySettingsUi.TEXT_TITLE);
                buildUpdatePage(update);
            }

            if (targetFocusId < 0) targetFocusId = defaultFocusId;
            finalizeMenuRebuild(targetFocusId, restoreWidget);
        } finally {
            rebuilding = false;
        }
    }

    /** Re-attach the exact original main-page items so screen.views and live ChoiceModel
     *  bindings remain intact after returning from subpages. */
    private void restoreMainItems() {
        if (mainItems == null) return;
        HMIService hmi = (fw != null) ? fw.getHMIService() : null;
        boolean connected = isScreenConnected();
        for (int i = 0; i < mainItems.length; i++) {
            AbstractWidget w = mainItems[i];
            if (w == null) continue;
            if (connected && hmi != null && w instanceof AbstractWidgetController) {
                AbstractWidgetController ctrl = (AbstractWidgetController) w;
                int modelId = ctrl.getModelID();
                if (modelId > 0 && ctrl.getModel() == null && w instanceof HMIView) {
                    try {
                        HMIModel m = hmi.getModel(modelId);
                        if (m instanceof HMIModelGUI) {
                            ((HMIView) w).setModel((HMIModelGUI) m);
                        }
                    } catch (Throwable ignored) {}
                }
            }
            menu.addWithPosition(w, i);
        }
        if (mainCallback != null) {
            try { mainCallback.onMainPageRestored(); } catch (Throwable ignored) {}
        }
    }

    /** Builds PAGE_PICK_APP: "Refresh app list" right at the top, optional iPhone switcher,
     *  followed by the cached CarPlay app list with crisp left PNG icons. */
    private int buildPickAppPage() {
        int pos = 0;
        AppLinksManager mgr = AppLinksManager.getInstance();
        AppLinksManager.PhoneProfile phone = resolveSelectedPhone(mgr);
        AppLinksManager.PhoneProfile[] allPhones = mgr.getPhones();
        AppLinksManager.AppEntry[] apps = (phone != null && phone.apps != null)
            ? phone.apps : new AppLinksManager.AppEntry[0];

        boolean active = CarPlayApp.isActive();
        int catalogState = mgr.getLastCatalogState();
        boolean enhancedDisabled = active && (catalogState == 0 || catalogState == 1);
        int refreshHintId = enhancedDisabled
            ? CarPlaySettingsUi.TEXT_FAV_EMPTY_ENHANCED_HINT
            : CarPlaySettingsUi.TEXT_FAV_REFRESH_HINT;
        MenuItemController refreshItem = createActionItem(
            CarPlaySettingsUi.TEXT_FAV_REFRESH,
            refreshHintId,
            CarPlaySettingsUi.TEXT_FAV_REFRESH_DISABLED_HINT,
            null,
            new Runnable() {
                public void run() {
                    AppLinksManager.getInstance().requestRefreshFromHook();
                }
            },
            INTERNAL_ID_REFRESH
        );
        refreshItem.setEnabled(active);
        menu.addWithPosition(refreshItem, pos++);

        if (allPhones.length > 1 && phone != null) {
            String phoneName = (phone.phoneName != null && phone.phoneName.length() > 0)
                ? phone.phoneName : "iPhone";
            menu.addWithPosition(createPreviewSubmenuItem(
                "iPhone",
                phoneName,
                CarPlaySettingsUi.TEXT_FAV_SWITCH_PHONE_HINT,
                new Runnable() {
                    public void run() {
                        cycleSelectedPhone();
                        renderCurrentPage(true, INTERNAL_ID_PHONE_SWITCH);
                    }
                },
                INTERNAL_ID_PHONE_SWITCH
            ), pos++);
        }

        int defaultFocusId = active ? INTERNAL_ID_REFRESH : -1;

        if (apps.length > 0) {
            int headerId = (phone != null && phone.phoneName != null && phone.phoneName.length() > 0)
                ? allocText(phone.phoneName) : CarPlaySettingsUi.TEXT_FAV_APPS_HEADER;
            menu.addWithPosition(createSectionHeader(headerId, INTERNAL_ID_SEC_BASE, true), pos++);

            CarPlayPresetHandler.setPickerEntries(apps);

            int appHintId = enhancedDisabled
                ? CarPlaySettingsUi.TEXT_FAV_EMPTY_ENHANCED_HINT
                : CarPlaySettingsUi.TEXT_FAV_HOLD_HINT;
            int firstAppId = -1;
            for (int i = 0; i < apps.length; i++) {
                final AppLinksManager.AppEntry app = apps[i];
                if (app == null) continue;
                String label = (app.displayName != null && app.displayName.length() > 0)
                    ? app.displayName : app.bundleId;
                String iconPath = mgr.resolveIconPath(app.bundleId);
                int rowId = INTERNAL_ID_APP_BASE + i;
                if (firstAppId < 0) firstAppId = rowId;
                menu.addWithPosition(createAppPresetItem(
                    label, appHintId, iconPath, i, apps, rowId
                ), pos++);
            }
            if (firstAppId >= 0 && !enhancedDisabled) {
                defaultFocusId = firstAppId;
            }
        } else {
            int disabledHintId;
            if (!active) {
                disabledHintId = CarPlaySettingsUi.TEXT_FAV_EMPTY_DISCONNECTED_HINT;
            } else if (enhancedDisabled) {
                disabledHintId = CarPlaySettingsUi.TEXT_FAV_EMPTY_ENHANCED_HINT;
            } else {
                disabledHintId = CarPlaySettingsUi.TEXT_FAV_EMPTY_REFRESH_HINT;
            }
            MenuItemController emptyRow = createActionItem(
                CarPlaySettingsUi.TEXT_FAV_EMPTY,
                disabledHintId,
                disabledHintId,
                null,
                null,
                INTERNAL_ID_EMPTY_INFO
            );
            emptyRow.setEnabled(false);
            menu.addWithPosition(emptyRow, pos++);
            if (defaultFocusId < 0) defaultFocusId = INTERNAL_ID_EMPTY_INFO;
        }
        return defaultFocusId;
    }

    private AppLinksManager.PhoneProfile resolveSelectedPhone(AppLinksManager mgr) {
        AppLinksManager.PhoneProfile[] all = mgr.getPhones();
        if (all.length == 0) return null;
        if (selectedPhoneKey != null) {
            for (int i = 0; i < all.length; i++) {
                if (selectedPhoneKey.equals(all[i].phoneKey)) return all[i];
            }
        }
        AppLinksManager.PhoneProfile active = mgr.getActiveOrFirstPhone();
        if (active != null) {
            selectedPhoneKey = active.phoneKey;
            return active;
        }
        selectedPhoneKey = all[0].phoneKey;
        return all[0];
    }

    private void cycleSelectedPhone() {
        AppLinksManager.PhoneProfile[] all = AppLinksManager.getInstance().getPhones();
        if (all.length <= 1) return;
        int cur = 0;
        for (int i = 0; i < all.length; i++) {
            if (selectedPhoneKey != null && selectedPhoneKey.equals(all[i].phoneKey)) {
                cur = i;
                break;
            }
        }
        selectedPhoneKey = all[(cur + 1) % all.length].phoneKey;
    }

    private MenuItemController createSectionHeader(int labelId, int internalId, boolean addTopGap) {
        MenuItemController item = new MenuItemController();
        CompositeRendererHigh r = new CompositeRendererHigh(item);
        item.setRenderer(r);
        r.setFonts(FontFactory.getFonts(1, terminal, fw));
        item.setLabelId(labelId);
        item.setHasInfolineDisclaimer(false);
        item.setGlassplateInsetsTop(addTopGap ? 14 : 4);
        item.setGlassplateInsetsBottom(2);
        if (addTopGap) item.topGap = 16;
        item.setFocusable(false);
        item.setEnabled(false);
        item.setInternalID(internalId);
        item.setType(MenuItemController.TYPE_LABEL);
        item.setWidgetID(1);
        return item;
    }

    /** Creates an OEM Audi EVO TYPE_SUBMENU_PREVIEW row (left label + right FormfieldInput pill). */
    private MenuItemController createPreviewSubmenuItem(String leftLabel, String rightValue,
                                                        int hintId, Runnable action, int internalId) {
        int leftId = allocText(leftLabel);
        int rightId = allocText(rightValue);

        DynamicMenuItem item = new DynamicMenuItem(this, null, -1, null, action, false);
        CompositeRendererHigh r = new CompositeRendererHigh(item);
        item.setRenderer(r);
        r.setFonts(FontFactory.getFonts(0, terminal, fw));
        item.setColorIndices(PREVIEW_COLOR_INDICES);
        item.setLabelId(leftId);
        item.setTextIds(new int[]{ rightId });
        if (hintId != -1) {
            item.setInfolineTextIdEnabled(hintId);
        }
        item.setHasInfolineDisclaimer(false);
        item.setGlassplateInsetsTop(7);
        item.setGlassplateInsetsBottom(6);
        item.setInternalID(internalId);
        item.setType(MenuItemController.TYPE_SUBMENU_PREVIEW);
        item.setWidgetID(1);
        return item;
    }

    /** Creates an OEM Audi EVO TYPE_ACTION app row with crisp left PNG icon, no right
     *  submenu chevron, no OK click action, and PresetPopupData for hardware long-press 1-8. */
    private MenuItemController createAppPresetItem(String label, int hintId, String iconPath,
                                                   int pickerRowIndex,
                                                   AppLinksManager.AppEntry[] pickerSnapshot,
                                                   int internalId) {
        int labelId = allocText(label);

        DynamicMenuItem item = new DynamicMenuItem(
            this, iconPath, pickerRowIndex, pickerSnapshot, null, iconPath != null
        );
        CompositeRendererHigh r = new CompositeRendererHigh(item);
        item.setRenderer(r);
        r.setFonts(FontFactory.getFonts(0, terminal, fw));
        item.setBitmaps(iconPath != null ? ACTION_LEFT_ICON_BITMAPS : PLAIN_BITMAPS);
        item.setLabelId(labelId);
        if (hintId != -1) {
            item.setInfolineTextIdEnabled(hintId);
        }
        item.setHasInfolineDisclaimer(false);
        item.setGlassplateInsetsTop(7);
        item.setGlassplateInsetsBottom(6);
        item.setInternalID(internalId);
        item.setWidgetID(1);
        item.setType(MenuItemController.TYPE_ACTION);
        return item;
    }

    /** Creates a clean OEM Audi EVO TYPE_ACTION row (optional left PNG icon, optional disabled hint). */
    private MenuItemController createActionItem(int labelId, int enabledHintId, int disabledHintId,
                                                String iconPath, Runnable action, int internalId) {
        DynamicMenuItem item = new DynamicMenuItem(this, iconPath, -1, null, action, iconPath != null);
        CompositeRendererHigh r = new CompositeRendererHigh(item);
        item.setRenderer(r);
        r.setFonts(FontFactory.getFonts(0, terminal, fw));
        item.setBitmaps(iconPath != null ? ACTION_LEFT_ICON_BITMAPS : PLAIN_BITMAPS);
        item.setLabelId(labelId);
        if (enabledHintId != -1) {
            item.setInfolineTextIdEnabled(enabledHintId);
        }
        if (disabledHintId != -1) {
            item.setInfolineTextIdsDisabled(new int[]{ disabledHintId });
        }
        item.setHasInfolineDisclaimer(false);
        item.setGlassplateInsetsTop(7);
        item.setGlassplateInsetsBottom(6);
        item.setInternalID(internalId);
        item.setType(MenuItemController.TYPE_ACTION);
        item.setWidgetID(1);
        return item;
    }

    private void clearMenuItems() {
        try {
            menu.prepareForRemove();
        } catch (Throwable ignored) {}
        List children = menu.getChildren();
        if (children == null) return;
        for (int i = children.size() - 1; i >= 0; i--) {
            Object c = children.get(i);
            if (c instanceof MultiLineMenuItemController || c instanceof MenuItemController) {
                menu.remove((AbstractWidget) c);
            }
        }
    }

    private int getFocusedInternalId() {
        try {
            MenuItemIndex cur = menu.getFocusedIndex();
            if (cur == null) return -1;
            int idx = cur.widget;
            if (idx >= 0 && idx < menu.getChildrenSize()) {
                AbstractWidget w = menu.getChild(idx);
                if (w instanceof MenuItemController) {
                    return ((MenuItemController) w).getInternalID();
                }
            }
        } catch (Throwable ignored) {}
        return -1;
    }

    private MenuItemIndex findFirstFocusableIndex() {
        List children = menu.getChildren();
        if (children == null) return null;
        for (int i = 0; i < children.size(); i++) {
            Object c = children.get(i);
            if (c instanceof MenuItemController && ((MenuItemController) c).isFocusable()) {
                return menu.getMenuItemIndex((AbstractWidget) c);
            }
        }
        return null;
    }

    private void finalizeMenuRebuild(int restoreInternalId, AbstractWidget restoreWidget) {
        if (!isScreenConnected()) {
            /* Disconnected screen teardown: keep children/title restored without driving
             * animationManager/focus timers on a detached MenuController. */
            return;
        }
        try {
            menu.refreshAllItems();
        } catch (Throwable t) {
            Log.w(TAG, "refreshAllItems failed: " + t);
        }
        try {
            MenuItemIndex target = null;
            if (restoreWidget != null) {
                target = menu.getMenuItemIndex(restoreWidget);
            } else if (restoreInternalId > 0) {
                List children = menu.getChildren();
                if (children != null) {
                    for (int i = 0; i < children.size(); i++) {
                        Object c = children.get(i);
                        if (c instanceof MenuItemController
                                && ((MenuItemController) c).isFocusable()
                                && ((MenuItemController) c).getInternalID() == restoreInternalId) {
                            target = menu.getMenuItemIndex((AbstractWidget) c);
                            break;
                        }
                    }
                }
            }
            if (target == null) {
                target = findFirstFocusableIndex();
            }
            if (target != null) {
                try {
                    menu.focusItemImmediately(target);
                } catch (Throwable ignored) {
                    menu.setFocusedIndex(target);
                }
            }
            menu.updateFocusedPropertyObject();
            menu.relayout();
        } catch (Throwable t) {
            Log.w(TAG, "menu focus/relayout failed: " + t);
        }
    }

    private void setTitleAndBreadcrumb(int titleTextId, int breadcrumbTextId) {
        CarPlaySettingsUi.updateScreenTitleAndBreadcrumb(screen, titleTextId, breadcrumbTextId);
    }

    private void onItemDisconnecting() {
        if (rebuilding) return;
        closeUpdate();
        if (page == PAGE_MAIN) {
            setListenerActive(false);
            return;
        }
        setListenerActive(false);
        if (disconnectResetPending) return;
        IFrameworkAccess f = fw;
        EventDispatcher d = (f != null && f.getHMIService() != null)
            ? f.getHMIService().getEventDispatcher() : null;
        if (d != null) {
            disconnectResetPending = true;
            try {
                d.postEvent(new RunnableEvent(new Runnable() {
                    public void run() {
                        disconnectResetPending = false;
                        if (isScreenConnected() && page != PAGE_UPDATE) {
                            /* Screen re-connected before teardown ran: restore live listener. */
                            if (page == PAGE_PICK_APP) {
                                setListenerActive(true);
                            }
                            return;
                        }
                        if (page != PAGE_MAIN) {
                            page = PAGE_MAIN;
                            renderCurrentPage(false, -1);
                        }
                    }
                }));
            } catch (Throwable ignored) {
                disconnectResetPending = false;
            }
        }
    }

    private static final class DynamicMenuItem extends MenuItemController {
        private final AppLinksSettingsMenu owner;
        private final String leftIconPath;
        private final boolean hasLeftIconSlot;
        private final int pickerRowIndex;
        private final AppLinksManager.AppEntry[] pickerSnapshot;
        private final Runnable action;

        DynamicMenuItem(AppLinksSettingsMenu owner, String leftIconPath, int pickerRowIndex,
                        AppLinksManager.AppEntry[] pickerSnapshot, Runnable action,
                        boolean hasLeftIconSlot) {
            this.owner = owner;
            this.leftIconPath = leftIconPath;
            this.pickerRowIndex = pickerRowIndex;
            this.pickerSnapshot = pickerSnapshot;
            this.action = action;
            this.hasLeftIconSlot = hasLeftIconSlot;
        }

        protected void autoSetup() {
            super.autoSetup();
            if (!hasLeftIconSlot || leftIconPath == null) return;
            for (int i = getChildrenSize() - 1; i >= 0; i--) {
                AbstractWidget w = getChild(i);
                if (w instanceof IconController) {
                    IconController ic = (IconController) w;
                    ic.setBitmaps(PLAIN_BITMAPS);
                    ic.setProcessStateChange(0);
                    if (ic.getRenderer() instanceof IconRenderer) {
                        IconRenderer ir = (IconRenderer) ic.getRenderer();
                        ir.setScaleMode(IconRenderer.SCALE_MODE_AUTOSCALE_FIT);
                        ir.setAutoscaleModification(IconRenderer.AUTOSCALE_ONLY_DOWN);
                    }
                    ic.setPreferredWidth(PICKER_ICON_PX);
                    ic.setPreferredHeight(PICKER_ICON_PX);
                    ic.setModel(new HMIResourceLocator(-1, leftIconPath));
                    break;
                }
            }
        }

        public void disconnecting() {
            if (owner != null) {
                owner.onItemDisconnecting();
            }
            super.disconnecting();
        }

        public void keyPressed(KeyEvent keyEvent) {
            if (keyEvent != null && !keyEvent.isConsumed()) {
                int code = keyEvent.getKeyCode();
                if (code == KeyEvent.KEY_BACK && owner != null && owner.handleBack()) {
                    keyEvent.consume(true);
                    return;
                }
                if (code == 17) {
                    if (action != null && isEnabled()) {
                        keyEvent.consume(true);
                        action.run();
                        return;
                    }
                    if (pickerRowIndex >= 0) {
                        keyEvent.consume(true);
                        return;
                    }
                }
            }
            super.keyPressed(keyEvent);
        }

        public void keyReleased(KeyEvent keyEvent) {
            if (keyEvent != null && !keyEvent.isConsumed()
                    && keyEvent.getKeyCode() == 17
                    && action == null && pickerRowIndex >= 0) {
                keyEvent.consume(true);
                return;
            }
            super.keyReleased(keyEvent);
        }

        public IPresetPopupData getPresetPopupData() {
            if (pickerRowIndex >= 0 && pickerSnapshot != null) {
                CarPlayPresetHandler.setPickerEntries(pickerSnapshot);
                Preset preset = new Preset(
                    Preset.TYPE_LIST,
                    CarPlayPresetHandler.MODEL_APPLINKS_PICKER,
                    0,
                    null,
                    null,
                    CarPlayPresetHandler.EXECUTION_TYPE_CARPLAY
                );
                return new PresetPopupData(0, -1, preset, null, null, pickerRowIndex, null);
            }
            return null;
        }
    }
}
