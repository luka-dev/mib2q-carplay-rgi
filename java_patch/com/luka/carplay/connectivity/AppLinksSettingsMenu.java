/*
 * Native Audi EVO High submenu inside CarPlay Settings (SCREEN_ABOUT_CARPLAY)
 * for assigning CarPlay apps to physical favorite buttons 1-8.
 *
 * Flow:
 *   Assign App to Favorite (PAGE_MAIN)
 *     -> Pick an app from list (PAGE_PICK_APP, with "Refresh app list" at top)
 *     -> Pick a button 1-8 to override (PAGE_PICK_SLOT, immediate assign)
 *
 * Uses authentic Audi EVO High widget types and patterns (verified against stock
 * ConnectivityScreenBag / MediaScreenBag / SettingsScreenBag2 / MenuItemBuilder):
 *   - Main entry row: TYPE_SUBMENU (4) matching stock WLAN / CarPlay settings
 *   - TitleBarWidget: updates both title and breadcrumb ("CarPlay settings <-
 *     Assign App to Favorite", "Assign App to Favorite <- <App Name>") and
 *     restores the original localized "Options" breadcrumb on Back
 *   - Hardware BACK key pops one level (no non-OEM "< Back" row) and restores
 *     focus to the originating row
 *   - PAGE_PICK_APP: "Refresh app list" at row 0, optional iPhone switcher when
 *     multiple phones are cached, then CarPlay apps as TYPE_SUBMENU (4) with
 *     crisp left PNG icons (bitmaps[4..7]) and right submenu chevron, plus
 *     PresetPopupData for hardware long-press 1-8 saving directly from the list
 *   - PAGE_PICK_SLOT: Buttons 1..8 as TYPE_SUBMENU_PREVIEW (512) showing each
 *     slot's current assignment; clicking a button immediately overrides it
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
import de.esolutions.hmi.widgets.audi.evo.gridlayout.AxisConstraints;
import de.esolutions.hmi.widgets.audi.evo.gridlayout.GridLayout;
import de.esolutions.hmi.widgets.audi.evo.gridlayout.GridLayoutHints;
import de.esolutions.hmi.widgets.audi.evo.high.widgets.CompositeRendererHigh;
import de.esolutions.hmi.widgets.audi.evo.high.widgets.IconRendererHigh;
import de.esolutions.hmi.widgets.audi.evo.high.widgets.LabelRendererHigh;
import de.esolutions.hmi.widgets.audi.evo.widgets.IconController;
import de.esolutions.hmi.widgets.audi.evo.widgets.IconRenderer;
import de.esolutions.hmi.widgets.audi.evo.widgets.LabelController;
import de.esolutions.hmi.widgets.audi.evo.widgets.LayoutContainerController;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.MenuController;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.MenuItemController;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.MenuItemIndex;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.MultiLineMenuItemController;
import java.util.ArrayList;
import java.util.List;
import java.util.Timer;
import java.util.TimerTask;

final class AppLinksSettingsMenu implements AppLinksManager.Listener {
    private static final String TAG = "AppLinksUi";

    static final int PAGE_MAIN = 0;
    static final int PAGE_PICK_APP = 1;
    static final int PAGE_PICK_SLOT = 2;

    /* 4,000 dynamic text IDs (>7x 256 apps * 2 strings + headers). */
    static final int DYNAMIC_TEXT_BASE = 2501700;
    static final int DYNAMIC_TEXT_MAX = 2505700;
    private static final long REFRESH_DEBOUNCE_MS = 250L;

    /* Deterministic internal IDs so focus survives live refreshes and Back navigation. */
    private static final int INTERNAL_ID_SLOT_BASE      = 2509950; /* ..2509957 (Buttons 1..8) */
    private static final int INTERNAL_ID_PHONE_SWITCH   = 2509960;
    private static final int INTERNAL_ID_REFRESH        = 2509961;
    private static final int INTERNAL_ID_EMPTY_INFO     = 2509965;
    private static final int INTERNAL_ID_SEC_BASE       = 2509970;
    private static final int INTERNAL_ID_APP_BASE       = 2510000; /* + app index */

    /* Stock Audi EVO High bitmaps & color palettes (verified in MenuItemBuilder bytecode).
     * TYPE_SUBMENU draws right chevron from bitmaps[0..3]=39 and creates a left IconController
     * when bitmaps[4] != -1 (SUBMENU_LEFT_ICON_BITMAPS). */
    private static final int[] SUBMENU_BITMAPS           = new int[]{ 39, 39, 39, 39 };
    private static final int[] SUBMENU_LEFT_ICON_BITMAPS = new int[]{ 39, 39, 39, 39, 0, 0, 0, 0 };
    private static final int[] ACTION_LEFT_ICON_BITMAPS  = new int[]{ -1, -1, -1, -1, 0, 0, 0, 0 };
    private static final int[] PLAIN_BITMAPS             = new int[]{ -1, -1, -1, -1 };
    private static final int[] PREVIEW_COLOR_INDICES     = new int[]{ 3, 0, 4, 0, 2, 3 };
    private static final int[] CONTAINER_COLOR_INDICES   = new int[]{ 0, 0, 0, 0 };

    /* Stock MenuItemBuilder.setupSubmenuPreviewMenuItem custom-preview role (0x800000). */
    private static final int ROLE_SUBMENU_PREVIEW = 8388608;

    /* Icon sizing tuned to Audi EVO High 29pt row height (~52px) & FormfieldInput pill height. */
    private static final int PICKER_ICON_PX  = 36;
    private static final int PREVIEW_ICON_PX = 28;

    interface MainPageCallback {
        void onMainPageRestored();
    }

    private static String[] dynamicTexts = new String[256];
    private static int dynamicCount = 0;
    private static AppLinksSettingsMenu activeInstance;

    private final IFrameworkAccess fw;
    private final AbstractScreenWidget screen;
    private final MenuController menu;
    private final int terminal;
    private final MainPageCallback mainCallback;

    private AbstractWidget[] mainItems = null;
    private MenuItemController mainEntryItem = null;
    private int mainBreadcrumbTextId = -1;

    private int page = PAGE_MAIN;
    private int lastPickedAppIndex = -1;
    private String selectedPhoneKey = null;
    private AppLinksManager.AppEntry selectedApp = null;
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
        if (id < DYNAMIC_TEXT_BASE) return false;
        int idx = id - DYNAMIC_TEXT_BASE;
        return idx >= 0 && idx < dynamicCount && dynamicTexts[idx] != null;
    }

    static synchronized String getDynamicText(int id) {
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
        DynamicMenuItem item = new DynamicMenuItem(this, null, -1, null, new Runnable() {
            public void run() {
                openPickAppPage(-1);
            }
        }, false);
        CompositeRendererHigh r = new CompositeRendererHigh(item);
        item.setRenderer(r);
        r.setFonts(FontFactory.getFonts(0, terminal, fw));
        item.setBitmaps(SUBMENU_BITMAPS);
        item.setLabelId(labelId);
        item.setInfolineTextIdEnabled(hintId);
        item.setHasInfolineDisclaimer(false);
        item.setGlassplateInsetsTop(7);
        item.setGlassplateInsetsBottom(6);
        item.setInternalID(internalId);
        item.setType(MenuItemController.TYPE_SUBMENU);
        item.setWidgetID(1);
        mainEntryItem = item;
        return item;
    }

    public void onAppLinksUpdated() {
        if (!listenerRegistered) return;
        synchronized (refreshLock) {
            if (pendingRefreshTask != null) return;
            if (refreshTimer == null) refreshTimer = new Timer(true);
            final TimerTask task = new TimerTask() {
                public void run() {
                    synchronized (refreshLock) {
                        if (pendingRefreshTask != this) return;
                        pendingRefreshTask = null;
                    }
                    dispatchDebouncedRefresh();
                }
            };
            pendingRefreshTask = task;
            try {
                refreshTimer.schedule(task, REFRESH_DEBOUNCE_MS);
            } catch (IllegalStateException e) {
                refreshTimer = new Timer(true);
                refreshTimer.schedule(task, REFRESH_DEBOUNCE_MS);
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
                if (isScreenConnected() && (page == PAGE_PICK_APP || page == PAGE_PICK_SLOT)) {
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
        captureMainStateIfNeeded();
        page = PAGE_PICK_APP;
        selectedApp = null;
        setListenerActive(true);
        int focusId = (focusAppIndex >= 0) ? (INTERNAL_ID_APP_BASE + focusAppIndex) : -1;
        renderCurrentPage(false, focusId);
    }

    private void openPickSlotPage(int appRowIndex, AppLinksManager.AppEntry app) {
        if (app == null) return;
        captureMainStateIfNeeded();
        lastPickedAppIndex = appRowIndex;
        selectedApp = app;
        page = PAGE_PICK_SLOT;
        setListenerActive(true);
        renderCurrentPage(false, -1);
    }

    boolean handleBack() {
        if (page == PAGE_PICK_SLOT) {
            int restoreAppId = lastPickedAppIndex >= 0 ? (INTERNAL_ID_APP_BASE + lastPickedAppIndex) : -1;
            page = PAGE_PICK_APP;
            selectedApp = null;
            renderCurrentPage(false, restoreAppId);
            return true;
        }
        if (page == PAGE_PICK_APP) {
            page = PAGE_MAIN;
            selectedApp = null;
            lastPickedAppIndex = -1;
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
                restoreWidget = mainEntryItem;
            } else if (page == PAGE_PICK_APP) {
                setTitleAndBreadcrumb(CarPlaySettingsUi.TEXT_FAV_BUTTONS, CarPlaySettingsUi.TEXT_TITLE);
                defaultFocusId = buildPickAppPage();
            } else if (page == PAGE_PICK_SLOT) {
                if (selectedApp == null) {
                    page = PAGE_PICK_APP;
                    setTitleAndBreadcrumb(CarPlaySettingsUi.TEXT_FAV_BUTTONS, CarPlaySettingsUi.TEXT_TITLE);
                    defaultFocusId = buildPickAppPage();
                } else {
                    String appTitle = (selectedApp.displayName != null && selectedApp.displayName.length() > 0)
                        ? selectedApp.displayName : selectedApp.bundleId;
                    setTitleAndBreadcrumb(allocText(appTitle), CarPlaySettingsUi.TEXT_FAV_BUTTONS);
                    defaultFocusId = buildPickSlotPage();
                }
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
        MenuItemController refreshItem = createActionItem(
            "Refresh app list",
            "Reload CarPlay apps and icons from iPhone",
            "Connect an iPhone via CarPlay to refresh apps",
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
                null,
                "Switch cached iPhone app list",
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
            String header = (phone != null && phone.phoneName != null && phone.phoneName.length() > 0)
                ? phone.phoneName : "CarPlay apps";
            menu.addWithPosition(createSectionHeader(header, INTERNAL_ID_SEC_BASE, true), pos++);

            CarPlayPresetHandler.setPickerEntries(apps);

            int firstAppId = -1;
            for (int i = 0; i < apps.length; i++) {
                final AppLinksManager.AppEntry app = apps[i];
                if (app == null) continue;
                final int rowIndex = i;
                String label = (app.displayName != null && app.displayName.length() > 0)
                    ? app.displayName : app.bundleId;
                String hint = categoryName(app.category)
                    + " - select to choose button 1-8, or hold button 1-8";
                String iconPath = mgr.resolveIconPath(app.bundleId);
                int rowId = INTERNAL_ID_APP_BASE + i;
                if (firstAppId < 0) firstAppId = rowId;
                menu.addWithPosition(createAppSubmenuItem(
                    label, hint, iconPath, i, apps,
                    new Runnable() {
                        public void run() {
                            openPickSlotPage(rowIndex, app);
                        }
                    },
                    rowId
                ), pos++);
            }
            if (firstAppId >= 0) {
                defaultFocusId = firstAppId;
            }
        } else {
            String disabledHint = "Connect an iPhone via CarPlay to load its app list";
            MenuItemController emptyRow = createActionItem(
                "No CarPlay apps available",
                disabledHint,
                disabledHint,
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

    /** Builds PAGE_PICK_SLOT: Buttons 1..8 to assign/override immediately with the selected app. */
    private int buildPickSlotPage() {
        int pos = 0;
        final AppLinksManager.AppEntry app = selectedApp;
        final int returnAppIndex = lastPickedAppIndex;
        final String appName = (app.displayName != null && app.displayName.length() > 0)
            ? app.displayName : app.bundleId;

        CarPlayPresetHandler presetHandler = CarPlayPresetHandler.getInstance();
        int assignedSlotId = -1;

        for (int s = 0; s < CarPlayPresetHandler.SLOT_COUNT; s++) {
            final int slot = s;
            CarPlayPresetHandler.SlotInfo info = presetHandler.getSlotInfo(slot);
            String leftLabel = "Button " + (slot + 1);
            String rightValue;
            String hint;
            String iconPath = null;

            if (info == null || info.empty) {
                rightValue = "Empty";
                hint = "Assign " + appName + " to favorite button " + (slot + 1);
            } else if (info.carPlay) {
                rightValue = (info.label != null && info.label.length() > 0) ? info.label : "CarPlay";
                iconPath = info.iconPath;
                if (app.bundleId != null && app.bundleId.equals(info.bundleId)) {
                    hint = appName + " is already on button " + (slot + 1);
                    if (assignedSlotId < 0) assignedSlotId = INTERNAL_ID_SLOT_BASE + slot;
                } else {
                    hint = "Replace " + rightValue + " with " + appName + " on button " + (slot + 1);
                }
            } else {
                String sub = (info.subLabel != null && info.subLabel.length() > 0) ? info.subLabel : "MMI preset";
                rightValue = (info.label != null && info.label.length() > 0) ? info.label : sub;
                hint = "Replace " + rightValue + " with " + appName + " on button " + (slot + 1);
            }

            menu.addWithPosition(createPreviewSubmenuItem(
                leftLabel, rightValue, iconPath, hint,
                new Runnable() {
                    public void run() {
                        CarPlayPresetHandler.getInstance().assignAppToSlot(slot, app);
                        openPickAppPage(returnAppIndex);
                    }
                },
                INTERNAL_ID_SLOT_BASE + slot
            ), pos++);
        }

        return assignedSlotId >= 0 ? assignedSlotId : INTERNAL_ID_SLOT_BASE;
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

    private MenuItemController createSectionHeader(String text, int internalId, boolean addTopGap) {
        MenuItemController item = new MenuItemController();
        CompositeRendererHigh r = new CompositeRendererHigh(item);
        item.setRenderer(r);
        r.setFonts(FontFactory.getFonts(1, terminal, fw));
        item.setLabelId(allocText(text));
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

    /** Creates an OEM Audi EVO TYPE_SUBMENU_PREVIEW row (left label + tabulator-aligned right
     *  FormfieldInput glass pill, with optional app PNG icon inside the pill). */
    private MenuItemController createPreviewSubmenuItem(String leftLabel, String rightValue,
                                                        String previewIconPath, String hint,
                                                        Runnable action, int internalId) {
        int leftId = allocText(leftLabel);
        int rightId = allocText(rightValue);
        int hintId = (hint != null && hint.length() > 0) ? allocText(hint) : -1;

        DynamicMenuItem item = new DynamicMenuItem(this, null, -1, null, action, false);
        CompositeRendererHigh r = new CompositeRendererHigh(item);
        item.setRenderer(r);
        r.setFonts(FontFactory.getFonts(0, terminal, fw));
        item.setColorIndices(PREVIEW_COLOR_INDICES);
        item.setLabelId(leftId);
        if (previewIconPath != null) {
            item.add(createIconTextPreview(previewIconPath, rightId));
        } else {
            item.setTextIds(new int[]{ rightId });
        }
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

    /** Builds Audi's native ROLE_SUBMENU_PREVIEW (8388608) 2-column icon+label container
     *  matching stock SettingsScreenBag2 (language flag + name inside FormfieldInput). */
    private LayoutContainerController createIconTextPreview(String iconPath, int textId) {
        IconController ic = new IconController();
        IconRendererHigh ir = new IconRendererHigh(ic);
        ir.setAlignment(2, 5);
        ir.setScaleMode(IconRenderer.SCALE_MODE_AUTOSCALE_FIT);
        ir.setAutoscaleModification(IconRenderer.AUTOSCALE_ONLY_DOWN);
        ic.setRenderer(ir);
        ic.setBitmaps(PLAIN_BITMAPS);
        ic.setProcessStateChange(0);
        ic.setPreferredWidth(PREVIEW_ICON_PX);
        ic.setPreferredHeight(PREVIEW_ICON_PX);
        ic.setModel(new HMIResourceLocator(-1, iconPath));
        ic.setChainedAction(3, 17);

        LabelController lbl = new LabelController();
        LabelRendererHigh lr = new LabelRendererHigh(lbl);
        lr.setAlignment(1, 5);
        lbl.setRenderer(lr);
        lbl.setTextIds(new int[]{ textId });
        lbl.setChainedAction(3, 17);

        LayoutContainerController box = new LayoutContainerController();
        box.setRenderer(new CompositeRendererHigh(box));
        box.setBounds(0, 0, 100, 100);
        box.setColorIndices(CONTAINER_COLOR_INDICES);
        box.setRole(ROLE_SUBMENU_PREVIEW);

        GridLayout grid = new GridLayout();
        AxisConstraints cols = new AxisConstraints(2);
        cols.gaps = new int[]{ 9, 9, 10 };
        cols.shrink = new float[]{ 0.0f, 1.0f };
        grid.setColumnConstraints(cols);
        grid.setRowConstraints(new AxisConstraints(1));

        GridLayoutHints hIcon = new GridLayoutHints(0, 0);
        hIcon.alignmentVert = 5;
        hIcon.heightMin = 22;
        hIcon.heightMax = PREVIEW_ICON_PX;
        hIcon.widthMin = PREVIEW_ICON_PX;
        hIcon.widthMax = PREVIEW_ICON_PX;

        GridLayoutHints hLbl = new GridLayoutHints(1, 0);
        hLbl.alignmentVert = 5;

        grid.setCellConstraints(
            new GridLayoutHints[]{ hIcon, hLbl },
            new Object[]{ ic, lbl }
        );
        box.setLayoutManager(grid);
        box.add(ic);
        box.add(lbl);
        return box;
    }

    /** Creates an OEM Audi EVO TYPE_SUBMENU app picker row with crisp left PNG icon,
     *  native Audi right submenu chevron, and PresetPopupData for hardware long-press 1-8. */
    private MenuItemController createAppSubmenuItem(String label, String hint, String iconPath,
                                                    int pickerRowIndex,
                                                    AppLinksManager.AppEntry[] pickerSnapshot,
                                                    Runnable action, int internalId) {
        int labelId = allocText(label);
        int hintId = (hint != null && hint.length() > 0) ? allocText(hint) : -1;

        DynamicMenuItem item = new DynamicMenuItem(
            this, iconPath, pickerRowIndex, pickerSnapshot, action, iconPath != null
        );
        CompositeRendererHigh r = new CompositeRendererHigh(item);
        item.setRenderer(r);
        r.setFonts(FontFactory.getFonts(0, terminal, fw));
        item.setBitmaps(iconPath != null ? SUBMENU_LEFT_ICON_BITMAPS : SUBMENU_BITMAPS);
        item.setLabelId(labelId);
        if (hintId != -1) {
            item.setInfolineTextIdEnabled(hintId);
        }
        item.setHasInfolineDisclaimer(false);
        item.setGlassplateInsetsTop(7);
        item.setGlassplateInsetsBottom(6);
        item.setInternalID(internalId);
        item.setWidgetID(1);
        item.setType(MenuItemController.TYPE_SUBMENU);
        return item;
    }

    /** Creates a clean OEM Audi EVO TYPE_ACTION row (optional left PNG icon, optional disabled hint). */
    private MenuItemController createActionItem(String label, String enabledHint, String disabledHint,
                                                String iconPath, Runnable action, int internalId) {
        int labelId = allocText(label);
        int enabledHintId = (enabledHint != null && enabledHint.length() > 0) ? allocText(enabledHint) : -1;
        int disabledHintId = (disabledHint != null && disabledHint.length() > 0) ? allocText(disabledHint) : -1;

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
                        if (isScreenConnected()) {
                            /* Screen re-connected before teardown ran: restore live listener. */
                            if (page == PAGE_PICK_APP || page == PAGE_PICK_SLOT) {
                                setListenerActive(true);
                            }
                            return;
                        }
                        if (page != PAGE_MAIN) {
                            page = PAGE_MAIN;
                            selectedApp = null;
                            lastPickedAppIndex = -1;
                            renderCurrentPage(false, -1);
                        }
                    }
                }));
            } catch (Throwable ignored) {
                disconnectResetPending = false;
            }
        }
    }

    private static String categoryName(int cat) {
        switch (cat) {
            case 1: return "Phone";
            case 2: return "Navigation";
            case 3: return "Audio";
            case 4: return "Messaging";
            default: return "CarPlay app";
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
                if (code == 17 && action != null && isEnabled()) {
                    keyEvent.consume(true);
                    action.run();
                    return;
                }
            }
            super.keyPressed(keyEvent);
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
            return super.getPresetPopupData();
        }
    }
}
