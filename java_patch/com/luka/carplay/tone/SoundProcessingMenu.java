/*
 * Native Audi EVO High 2-level submenu inside Sound -> Sound effects (screen 1000006):
 *
 *   Sound effects (PAGE_EFFECTS)
 *     -> Sound processing (PAGE_ROOT)
 *          -> General       (PAGE_GENERAL)
 *          -> CarPlay 2.0   (PAGE_CP_2_0)
 *          -> CarPlay 5.1   (PAGE_CP_5_1)
 *          -> CarPlay 5.1.2 (PAGE_CP_5_1_2, only when AUDIO_AMP_MODE=external_512)
 *               -> Surround level rotary dial (PAGE_SURROUND_ROTARY)
 *
 * Uses authentic Audi EVO High MenuItemController types (TYPE_SUBMENU, TYPE_CHECKBOX,
 * TYPE_COMBO_BOX, TYPE_ROTARY), native RotaryController + RotaryBigRendererHigh dial
 * matching stock ToneScreenBag1.tONESOUNDEFFECTLEVEL, TitleBarWidget title/breadcrumb
 * updates, and hardware BACK pop.
 *
 * Java 1.4 / Foundation 1.1 compatible.
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
package com.luka.carplay.tone;

import com.luka.carplay.connectivity.CarPlaySettingsUi;
import com.luka.carplay.framework.Log;
import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.hmi.event.EventDispatcher;
import de.audi.atip.hmi.event.KeyEvent;
import de.audi.atip.hmi.event.RunnableEvent;
import de.audi.atip.hmi.event.WheelButtonEvent;
import de.audi.atip.hmi.model.RangeModel;
import de.audi.tghu.tone.hmi.evohigh.FontFactory;
import de.esolutions.hmi.widgets.audi.base.AbstractScreenWidget;
import de.esolutions.hmi.widgets.audi.base.AbstractWidget;
import de.esolutions.hmi.widgets.audi.base.RedrawContext;
import de.esolutions.hmi.widgets.audi.base.eal.IWrappedFont;
import de.esolutions.hmi.widgets.audi.evo.high.widgets.AbstractRendererHigh;
import de.esolutions.hmi.widgets.audi.evo.high.widgets.CompositeRendererHigh;
import de.esolutions.hmi.widgets.audi.evo.high.widgets.GlassplateContainerRendererHigh;
import de.esolutions.hmi.widgets.audi.evo.high.widgets.GlassplateRendererHigh;
import de.esolutions.hmi.widgets.audi.evo.high.widgets.LabelRendererHigh;
import de.esolutions.hmi.widgets.audi.evo.high.widgets.MirrorRendererHigh;
import de.esolutions.hmi.widgets.audi.evo.high.widgets.MirroredContainerController;
import de.esolutions.hmi.widgets.audi.evo.high.widgets.RotaryBigRendererHigh;
import de.esolutions.hmi.widgets.audi.evo.widgets.ContainerController;
import de.esolutions.hmi.widgets.audi.evo.widgets.GlassplateController;
import de.esolutions.hmi.widgets.audi.evo.widgets.LabelController;
import de.esolutions.hmi.widgets.audi.evo.widgets.RotaryController;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.MenuController;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.MenuItemController;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.MenuItemIndex;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.MultiLineMenuItemController;
import java.util.List;

final class SoundProcessingMenu implements SoundProcessingProfiles.UiListener {
    private static final String TAG = "SoundProcMenu";

    static final int PAGE_EFFECTS        = 0;
    static final int PAGE_ROOT           = 1;
    static final int PAGE_GENERAL        = 2;
    static final int PAGE_CP_2_0         = 3;
    static final int PAGE_CP_5_1         = 4;
    static final int PAGE_CP_5_1_2       = 5;
    static final int PAGE_SURROUND_ROTARY = 6;

    /* Stock Audi HMIToneEvoHigh rotary end-label text IDs (verified in ToneScreenBag1.tONESOUNDEFFECTLEVEL). */
    private static final int TEXT_STOCK_MINUS = 1000478;
    private static final int TEXT_STOCK_PLUS  = 1000488;

    /* Text IDs in HMIToneEvoHigh (1000000 + slot). */
    static final int TEXT_BASE                       = 1001010;
    static final int TEXT_SEC_GENERAL                = 1001010;
    static final int TEXT_SEC_GENERAL_HINT           = 1001011;
    static final int TEXT_SEC_CP20                   = 1001012;
    static final int TEXT_SEC_CP20_HINT              = 1001013;
    static final int TEXT_SEC_CP51                   = 1001014;
    static final int TEXT_SEC_CP51_HINT              = 1001015;
    static final int TEXT_SEC_CP512                  = 1001016;
    static final int TEXT_SEC_CP512_HINT             = 1001017;
    static final int TEXT_AMP_DSP                    = 1001018;
    static final int TEXT_AMP_DSP_HINT               = 1001019;
    static final int TEXT_SURROUND_LEVEL             = 1001020;
    static final int TEXT_SURROUND_LEVEL_HINT        = 1001021;
    static final int TEXT_SURROUND_LEVEL_OFF_HINT    = 1001022;
    static final int TEXT_THREE_D_EFFECT             = 1001023;
    static final int TEXT_THREE_D_HINT               = 1001024;
    static final int TEXT_HEIGHT_EFFECT              = 1001025;
    static final int TEXT_HEIGHT_EFFECT_20_HINT      = 1001026;
    static final int TEXT_HEIGHT_EFFECT_51_HINT      = 1001027;
    static final int TEXT_HEIGHT_LEVEL               = 1001028;
    static final int TEXT_HEIGHT_LEVEL_HINT          = 1001029;
    static final int TEXT_UPMIX                      = 1001030;
    static final int TEXT_UPMIX_HINT                 = 1001031;
    static final int TEXT_OFF                        = 1001032;
    static final int TEXT_LOW                        = 1001033;
    static final int TEXT_MEDIUM                     = 1001034;
    static final int TEXT_HIGH                       = 1001035;
    static final int TEXT_NORMAL                     = 1001036;
    static final int TEXT_INTENSE                    = 1001037;
    static final int TEXT_SOUND_EFFECTS              = 1001038;
    static final int TEXT_SPATIAL_REQUIRED_HINT      = 1001039;
    static final int TEXT_HEIGHT_EFFECT_OFF_HINT     = 1001040;
    static final int TEXT_HEIGHT_BASS_MGMT           = 1001041;
    static final int TEXT_HEIGHT_BASS_MGMT_HINT      = 1001042;
    static final int TEXT_CENTRE_BALANCE             = 1001043;
    static final int TEXT_CENTRE_BALANCE_HINT        = 1001044;
    static final int TEXT_REAR_BALANCE               = 1001045;
    static final int TEXT_REAR_BALANCE_HINT          = 1001046;
    static final int TEXT_TRIM_UPMIX_OFF_HINT        = 1001047;
    static final int TEXT_DB_M3                      = 1001048;
    static final int TEXT_DB_0                       = 1001049;
    static final int TEXT_DB_P3                      = 1001050;
    static final int TEXT_DB_P6                      = 1001051;
    static final int TEXT_SEC_CP512_HINT_V2          = 1001052;
    static final int TEXT_CENTRE_MGMT                = 1001053;
    static final int TEXT_CENTRE_MGMT_HINT           = 1001054;
    static final int TEXT_LAST                       = 1001054;

    private static final String[] FALLBACK_TEXTS = new String[]{
        "General",
        "Non-CarPlay audio (Radio, Media, Bluetooth)",
        "CarPlay 2.0",
        "Stereo audio (Spotify, YouTube, stereo tracks)",
        "CarPlay 5.1",
        "Discrete 5.1 multichannel CarPlay audio",
        "CarPlay 5.1.2",
        "Height balance for native Dolby Atmos 5.1.2",
        "Sound processing",
        "Turn off for linear bypass outside CarPlay",
        "Surround level",
        "Amplifier surround effect strength",
        "Disabled with UpMix to avoid double upmix",
        "3D effect",
        "Amplifier 3D height effect intensity",
        "Height effect",
        "Create height channels when UpMix is active",
        "Create height channels from discrete 5.1",
        "Height level",
        "Overhead speaker level (Off / 0 / +3 / +6 dB)",
        "UpMix",
        "Convert CarPlay stereo into surround sound",
        "Off",
        "Low",
        "Medium",
        "High",
        "Normal",
        "Intense",
        "Sound effects",
        "Enable Spatial Audio in CarPlay settings",
        "Enable UpMix to use Height effect",
        "Height bass management",
        "Send height bass under 450 Hz to door woofers",
        "Centre balance",
        "Vocal & dialogue centre level (-3 / 0 / +3 dB)",
        "Rear balance",
        "Rear surround level (-3 / 0 / +3 dB)",
        "Enable UpMix to adjust channel balance",
        "-3 dB",
        "0 dB",
        "+3 dB",
        "+6 dB",
        "Dolby Atmos 5.1.2 balance and height bass",
        "Centre management",
        "Mix front left and right into the centre"
    };

    /* Deterministic internal IDs for focus restoration across Back and refreshes. */
    private static final int INTERNAL_ID_ENTRY         = 1009910;
    private static final int INTERNAL_ID_ROW_GENERAL   = 1009920;
    private static final int INTERNAL_ID_ROW_CP20      = 1009921;
    private static final int INTERNAL_ID_ROW_CP51      = 1009922;
    private static final int INTERNAL_ID_ROW_CP512     = 1009923;
    private static final int INTERNAL_ID_GEN_DSP       = 1009930;
    private static final int INTERNAL_ID_GEN_SURR      = 1009931;
    private static final int INTERNAL_ID_GEN_3D        = 1009932;
    private static final int INTERNAL_ID_CP20_UPMIX    = 1009933;
    private static final int INTERNAL_ID_CP20_SURR     = 1009934;
    private static final int INTERNAL_ID_CP20_HEIGHT   = 1009935;
    private static final int INTERNAL_ID_CP51_SURR     = 1009936;
    private static final int INTERNAL_ID_CP51_HEIGHT   = 1009937;
    private static final int INTERNAL_ID_CP512_HBM     = 1009938;
    private static final int INTERNAL_ID_CP20_CENTRE   = 1009939;
    private static final int INTERNAL_ID_CP20_REAR     = 1009940;
    private static final int INTERNAL_ID_CP51_CENTRE   = 1009941;
    private static final int INTERNAL_ID_CP51_REAR     = 1009942;
    private static final int INTERNAL_ID_CP512_CENTRE  = 1009943;
    private static final int INTERNAL_ID_CP512_REAR    = 1009944;
    private static final int INTERNAL_ID_CP51_CM       = 1009945;
    private static final int INTERNAL_ID_CP512_CM      = 1009946;

    private static final int[] SUBMENU_BITMAPS = new int[]{ 39, 39, 39, 39 };
    private static final int[] COMBO_BITMAPS = createComboBitmaps();

    private static int[] createComboBitmaps() {
        int[] b = new int[44];
        for (int i = 0; i < 42; i++) b[i] = 127;
        b[42] = 129;
        b[43] = 332;
        return b;
    }

    private final IFrameworkAccess fw;
    private final AbstractScreenWidget screen;
    private final MenuController menu;
    private final int terminal;
    private final int[] refSubmenuBitmaps;
    private final int[] refComboBitmaps;
    private final IWrappedFont[] refNormalFonts;
    private final IWrappedFont[] refComboFonts;
    private final int refSurroundLabelId;
    private final int refThreeDLabelId;

    private AbstractWidget[] effectsItems = null;
    private MenuItemController entryItem = null;
    private int effectsTitleTextId = TEXT_SOUND_EFFECTS;
    private int[][] effectsBreadcrumbTextIds = null;

    /* Cached subpage item arrays so revisiting subpages reuses the exact same widgets
     * and never leaks HMIModel.references or detached views in screen.views. */
    private boolean cachedPagesAmp512;
    private MenuItemController[] cachedRootItems;
    private MenuItemController[] cachedGeneralItems;
    private MenuItemController[] cachedCp20Items;
    private MenuItemController[] cachedCp51Items;
    private MenuItemController[] cachedCp512Items;

    private int page = PAGE_EFFECTS;
    private int lastRootFocusId = INTERNAL_ID_ROW_GENERAL;
    private int rotaryReturnPage = PAGE_GENERAL;
    private int rotaryReturnFocusId = INTERNAL_ID_GEN_SURR;
    private boolean rebuilding;
    private boolean disconnectResetPending;

    /* Native Audi big rotary overlay (exact stock ToneScreenBag1.tONESOUNDEFFECTLEVEL layout). */
    private ContainerController rotaryOverlay;
    private ProfileRotaryController rotaryCtrl;
    private AbstractWidget[] hiddenSiblings;
    private boolean[] hiddenSiblingsVis;

    /* Live item refs on current subpage for enabled-state updates without rebuild. */
    private MenuItemController genSurroundItem;
    private MenuItemController genThreeDItem;
    private MenuItemController cp20SurroundItem;
    private MenuItemController cp20HeightItem;
    private MenuItemController cp20CentreItem;
    private MenuItemController cp20RearItem;
    private MenuItemController cp51SurroundItem;
    private MenuItemController rootCp20Item;
    private MenuItemController rootCp51Item;
    private MenuItemController rootCp512Item;

    SoundProcessingMenu(IFrameworkAccess fw, AbstractScreenWidget screen, MenuController menu,
                        int terminal, MenuItemController refSubmenu, MenuItemController refCombo) {
        this.fw = fw;
        this.screen = screen;
        this.menu = menu;
        this.terminal = terminal;
        this.refSubmenuBitmaps = (refSubmenu != null && refSubmenu.getBitmapIndices() != null)
            ? refSubmenu.getBitmapIndices() : SUBMENU_BITMAPS;
        this.refComboBitmaps = (refCombo != null && refCombo.getBitmapIndices() != null)
            ? refCombo.getBitmapIndices() : COMBO_BITMAPS;
        this.refNormalFonts = extractFonts(refSubmenu, 0, terminal, fw);
        this.refComboFonts = extractFonts(refCombo, 3, terminal, fw);
        this.refSurroundLabelId = (refSubmenu != null && refSubmenu.getLabelId() > 0)
            ? refSubmenu.getLabelId() : TEXT_SURROUND_LEVEL;
        this.refThreeDLabelId = (refCombo != null && refCombo.getLabelId() > 0)
            ? refCombo.getLabelId() : TEXT_THREE_D_EFFECT;
        initRotaryOverlay();
        SoundProcessingProfiles.setUiListener(this);
    }

    private void initRotaryOverlay() {
        try {
            AbstractWidget parent = (menu != null) ? menu.getParent() : null;
            if (!(parent instanceof ContainerController)) return;

            GlassplateController gp = new GlassplateController();
            gp.setRenderer(new GlassplateRendererHigh(gp));
            gp.setBounds(59, 77, 946, 324);
            gp.setCoordinateSets(new int[]{ 1, 59, 77, 946, 324, 59, 77, 946, 324 });

            IWrappedFont[] labelFonts = null;
            try { labelFonts = FontFactory.getFonts(2, terminal, fw); } catch (Throwable ignored) {}
            if (labelFonts == null) labelFonts = refNormalFonts;

            LabelController minusLbl = new LabelController();
            LabelRendererHigh minusR = new LabelRendererHigh(minusLbl);
            minusLbl.setRenderer(minusR);
            if (labelFonts != null) minusR.setFonts(labelFonts);
            minusLbl.setTextIds(new int[]{ TEXT_STOCK_MINUS });
            minusLbl.setBounds(226, 323, 202, 30);
            minusLbl.setColorIndices(new int[]{ 1, 0, 4, 0 });
            minusR.setAlignment(3, 4);

            LabelController plusLbl = new LabelController();
            LabelRendererHigh plusR = new LabelRendererHigh(plusLbl);
            plusLbl.setRenderer(plusR);
            if (labelFonts != null) plusR.setFonts(labelFonts);
            plusLbl.setTextIds(new int[]{ TEXT_STOCK_PLUS });
            plusLbl.setBounds(621, 323, 202, 30);
            plusLbl.setColorIndices(new int[]{ 1, 0, 4, 0 });

            ProfileRotaryController rc = new ProfileRotaryController(this);
            RotaryBigRendererHigh rr = new RotaryBigRendererHigh(rc);
            rc.setRenderer(rr);
            rc.setModelID(SoundControlUi.MODEL_GEN_SURROUND);
            rc.setBounds(397, 122, 100, 100);
            rc.setEnabled(false);
            rc.setActive(false);

            MirroredContainerController mirror = new MirroredContainerController();
            mirror.setRenderer(new MirrorRendererHigh(mirror));
            mirror.setBounds(0, 0, 1024, 480);
            mirror.add(minusLbl);
            mirror.add(plusLbl);
            mirror.add(rc);

            ContainerController overlay = new ContainerController();
            overlay.setRenderer(new OverlayGlassplateRenderer(overlay));
            overlay.setBounds(0, 0, 0, 0);
            overlay.add(gp);
            overlay.add(mirror);
            overlay.setVisible(false);

            ((ContainerController) parent).add(overlay);
            rotaryOverlay = overlay;
            rotaryCtrl = rc;
        } catch (Throwable t) {
            Log.w(TAG, "initRotaryOverlay failed: " + t);
            rotaryOverlay = null;
            rotaryCtrl = null;
        }
    }

    private static IWrappedFont[] extractFonts(MenuItemController ref, int fallbackStyle,
                                               int terminal, IFrameworkAccess fw) {
        try {
            if (ref != null && ref.getRenderer() instanceof AbstractRendererHigh) {
                IWrappedFont[] f = ((AbstractRendererHigh) ref.getRenderer()).getFonts();
                if (f != null && f.length > 0) return f;
            }
        } catch (Throwable ignored) {}
        try {
            return FontFactory.getFonts(fallbackStyle, terminal, fw);
        } catch (Throwable ignored) {
            return null;
        }
    }

    static String getText(int id) {
        if (id >= TEXT_BASE && id <= TEXT_LAST) {
            return FALLBACK_TEXTS[id - TEXT_BASE];
        }
        return null;
    }

    static boolean handlesText(int id) {
        return id >= TEXT_BASE && id <= TEXT_LAST;
    }

    int getPage() {
        return page;
    }

    boolean isRotaryPageActive() {
        return page == PAGE_SURROUND_ROTARY;
    }

    MenuItemController createEntryItem() {
        ProfileItem item = new ProfileItem(this, new Runnable() {
            public void run() {
                openRootPage(INTERNAL_ID_ROW_GENERAL);
            }
        });
        CompositeRendererHigh r = new CompositeRendererHigh(item);
        item.setRenderer(r);
        item.setBitmaps(refSubmenuBitmaps);
        if (refNormalFonts != null) r.setFonts(refNormalFonts);
        item.setLabelId(SoundControlUi.TEXT_SURROUND_LABEL);
        item.setInfolineTextIdEnabled(SoundControlUi.TEXT_SURROUND_HINT);
        item.setHasInfolineDisclaimer(false);
        item.setGlassplateInsetsTop(7);
        item.setGlassplateInsetsBottom(6);
        item.setInternalID(INTERNAL_ID_ENTRY);
        item.setType(MenuItemController.TYPE_SUBMENU);
        item.setWidgetID(1);
        entryItem = item;
        return item;
    }

    void openRootPage(int focusId) {
        captureEffectsItemsOnce();
        page = PAGE_ROOT;
        lastRootFocusId = focusId > 0 ? focusId : INTERNAL_ID_ROW_GENERAL;
        renderCurrentPage(lastRootFocusId);
    }

    void openProfilePage(int targetPage, int fromRootRowId) {
        captureEffectsItemsOnce();
        lastRootFocusId = fromRootRowId;
        page = targetPage;
        renderCurrentPage(-1);
    }

    void openSurroundRotaryPage(int modelId, int ownerPage, int returnFocusId, int breadcrumbTextId) {
        if (rotaryOverlay == null || rotaryCtrl == null) return;
        RangeModel rm = SoundControlUi.getProfileSurroundModel(modelId);
        if (rm == null) return;
        SoundControlUi.syncProfileModelsFromState();

        rotaryReturnPage = ownerPage;
        rotaryReturnFocusId = returnFocusId;
        page = PAGE_SURROUND_ROTARY;

        AbstractWidget parent = (menu != null) ? menu.getParent() : null;
        if (parent != null) {
            List siblings = parent.getChildren();
            if (siblings != null) {
                hiddenSiblings = new AbstractWidget[siblings.size()];
                hiddenSiblingsVis = new boolean[siblings.size()];
                for (int i = 0; i < siblings.size(); i++) {
                    AbstractWidget w = (AbstractWidget) siblings.get(i);
                    hiddenSiblings[i] = w;
                    hiddenSiblingsVis[i] = (w != null) && w.isVisible();
                    if (w != null && w != rotaryOverlay) {
                        w.setVisible(false);
                    }
                }
            }
        } else if (menu != null) {
            menu.setVisible(false);
        }

        rotaryCtrl.bindModel(modelId, rm);
        rotaryOverlay.setVisible(true);
        rotaryCtrl.setVisible(true);
        rotaryCtrl.setEnabled(true);
        rotaryCtrl.setActive(true);
        rotaryCtrl.setFocused(true);

        CarPlaySettingsUi.updateScreenTitleAndBreadcrumb(
            screen, refSurroundLabelId, breadcrumbTextId);
        try { rotaryOverlay.makeSubtreeDirty(); } catch (Throwable ignored) {}
        try { if (screen != null) screen.makeSubtreeDirty(); } catch (Throwable ignored) {}
    }

    private void closeSurroundRotaryOverlay() {
        if (rotaryCtrl != null) {
            rotaryCtrl.setFocused(false);
            rotaryCtrl.setActive(false);
            rotaryCtrl.setEnabled(false);
        }
        if (rotaryOverlay != null) {
            rotaryOverlay.setVisible(false);
        }
        if (hiddenSiblings != null) {
            for (int i = 0; i < hiddenSiblings.length; i++) {
                AbstractWidget w = hiddenSiblings[i];
                if (w != null && w != rotaryOverlay) {
                    w.setVisible(hiddenSiblingsVis[i]);
                }
            }
            hiddenSiblings = null;
            hiddenSiblingsVis = null;
        } else if (menu != null) {
            menu.setVisible(true);
        }
    }

    boolean handleBack() {
        if (page == PAGE_EFFECTS) return false;
        if (page == PAGE_SURROUND_ROTARY) {
            closeSurroundRotaryOverlay();
            page = rotaryReturnPage;
            renderCurrentPage(rotaryReturnFocusId);
            return true;
        }
        if (page == PAGE_ROOT) {
            page = PAGE_EFFECTS;
            renderCurrentPage(INTERNAL_ID_ENTRY);
            return true;
        }
        page = PAGE_ROOT;
        renderCurrentPage(lastRootFocusId);
        return true;
    }

    public void onProfilesStateChanged() {
        SoundControlUi.syncProfileModelsFromState();
        if (page == PAGE_SURROUND_ROTARY && rotaryCtrl != null) {
            rotaryCtrl.refreshFromModel();
            return;
        }
        syncCurrentPageEnabledStates();
    }

    private void captureEffectsItemsOnce() {
        if (effectsItems != null) return;
        int origTitle = CarPlaySettingsUi.getScreenTitleTextId(screen);
        if (origTitle > 0) effectsTitleTextId = origTitle;
        effectsBreadcrumbTextIds = CarPlaySettingsUi.getScreenBreadcrumbTextIds(screen);
        List children = menu.getChildren();
        if (children == null) {
            effectsItems = new AbstractWidget[0];
            return;
        }
        int count = 0;
        for (int i = 0; i < children.size(); i++) {
            Object c = children.get(i);
            if (c instanceof MenuItemController || c instanceof MultiLineMenuItemController) {
                count++;
            }
        }
        effectsItems = new AbstractWidget[count];
        int o = 0;
        for (int i = 0; i < children.size(); i++) {
            Object c = children.get(i);
            if (c instanceof MenuItemController || c instanceof MultiLineMenuItemController) {
                effectsItems[o++] = (AbstractWidget) c;
            }
        }
    }

    private void invalidateAmpDependentCachesIfNeeded() {
        boolean amp512 = SoundProcessingProfiles.isAmp512();
        if (cachedRootItems != null || cachedCp20Items != null
                || cachedCp51Items != null || cachedCp512Items != null) {
            if (cachedPagesAmp512 != amp512) {
                cachedRootItems = null;
                cachedCp20Items = null;
                cachedCp51Items = null;
                cachedCp512Items = null;
                rootCp20Item = null;
                rootCp51Item = null;
                rootCp512Item = null;
                cp20SurroundItem = null;
                cp20HeightItem = null;
                cp20CentreItem = null;
                cp20RearItem = null;
                cp51SurroundItem = null;
            }
        }
        cachedPagesAmp512 = amp512;
    }

    private void addCachedItems(MenuItemController[] items) {
        if (items == null) return;
        for (int i = 0; i < items.length; i++) {
            if (items[i] != null) {
                menu.addWithPosition(items[i], i);
            }
        }
    }

    private void clearMenuItems() {
        try { menu.prepareForRemove(); } catch (Throwable ignored) {}
        List children = menu.getChildren();
        if (children == null) return;
        for (int i = children.size() - 1; i >= 0; i--) {
            Object c = children.get(i);
            if (c instanceof MenuItemController || c instanceof MultiLineMenuItemController) {
                menu.remove((AbstractWidget) c);
            }
        }
    }

    private void renderCurrentPage(int restoreFocusId) {
        rebuilding = true;
        try {
            SoundControlUi.syncProfileModelsFromState();
            invalidateAmpDependentCachesIfNeeded();
            clearMenuItems();

            if (page == PAGE_EFFECTS) {
                if (effectsItems != null) {
                    int pos = 0;
                    for (int i = 0; i < effectsItems.length; i++) {
                        if (effectsItems[i] != null) {
                            menu.addWithPosition(effectsItems[i], pos++);
                        }
                    }
                }
                CarPlaySettingsUi.restoreScreenTitleAndBreadcrumbs(
                    screen, effectsTitleTextId, effectsBreadcrumbTextIds);
                SoundControlUi.syncSoundEffectsRootVisibility();
                finalizeMenuRebuild(INTERNAL_ID_ENTRY, entryItem);
                return;
            }

            if (page == PAGE_ROOT) {
                buildRootPage();
                CarPlaySettingsUi.updateScreenTitleAndBreadcrumb(
                    screen, SoundControlUi.TEXT_SURROUND_LABEL, effectsTitleTextId);
                syncCurrentPageEnabledStates();
                finalizeMenuRebuild(restoreFocusId, null);
                return;
            }

            if (page == PAGE_GENERAL) {
                buildGeneralPage();
                CarPlaySettingsUi.updateScreenTitleAndBreadcrumb(
                    screen, TEXT_SEC_GENERAL, SoundControlUi.TEXT_SURROUND_LABEL);
            } else if (page == PAGE_CP_2_0) {
                buildCp20Page();
                CarPlaySettingsUi.updateScreenTitleAndBreadcrumb(
                    screen, TEXT_SEC_CP20, SoundControlUi.TEXT_SURROUND_LABEL);
            } else if (page == PAGE_CP_5_1) {
                buildCp51Page();
                CarPlaySettingsUi.updateScreenTitleAndBreadcrumb(
                    screen, TEXT_SEC_CP51, SoundControlUi.TEXT_SURROUND_LABEL);
            } else if (page == PAGE_CP_5_1_2) {
                buildCp512Page();
                CarPlaySettingsUi.updateScreenTitleAndBreadcrumb(
                    screen, TEXT_SEC_CP512, SoundControlUi.TEXT_SURROUND_LABEL);
            }
            syncCurrentPageEnabledStates();
            finalizeMenuRebuild(restoreFocusId, null);
        } finally {
            rebuilding = false;
        }
    }

    private void buildRootPage() {
        if (cachedRootItems == null) {
            MenuItemController gen = createSubmenuRow(TEXT_SEC_GENERAL, TEXT_SEC_GENERAL_HINT,
                INTERNAL_ID_ROW_GENERAL, SoundProcessingProfiles.FMT_NONE, new Runnable() {
                    public void run() { openProfilePage(PAGE_GENERAL, INTERNAL_ID_ROW_GENERAL); }
                });

            MenuItemController cp20 = createSubmenuRow(TEXT_SEC_CP20, TEXT_SEC_CP20_HINT,
                INTERNAL_ID_ROW_CP20, SoundProcessingProfiles.FMT_2_0, new Runnable() {
                    public void run() { openProfilePage(PAGE_CP_2_0, INTERNAL_ID_ROW_CP20); }
                });
            rootCp20Item = cp20;

            MenuItemController cp51 = createSubmenuRow(TEXT_SEC_CP51, TEXT_SEC_CP51_HINT,
                INTERNAL_ID_ROW_CP51, SoundProcessingProfiles.FMT_5_1, new Runnable() {
                    public void run() { openProfilePage(PAGE_CP_5_1, INTERNAL_ID_ROW_CP51); }
                });
            cp51.setInfolineTextIdsDisabled(new int[]{ TEXT_SPATIAL_REQUIRED_HINT });
            rootCp51Item = cp51;

            if (SoundProcessingProfiles.isAmp512()) {
                MenuItemController cp512 = createSubmenuRow(TEXT_SEC_CP512, TEXT_SEC_CP512_HINT_V2,
                    INTERNAL_ID_ROW_CP512, SoundProcessingProfiles.FMT_5_1_2, new Runnable() {
                        public void run() { openProfilePage(PAGE_CP_5_1_2, INTERNAL_ID_ROW_CP512); }
                    });
                cp512.setInfolineTextIdsDisabled(new int[]{ TEXT_SPATIAL_REQUIRED_HINT });
                rootCp512Item = cp512;
                cachedRootItems = new MenuItemController[]{ gen, cp20, cp51, cp512 };
            } else {
                rootCp512Item = null;
                cachedRootItems = new MenuItemController[]{ gen, cp20, cp51 };
            }
        }
        addCachedItems(cachedRootItems);
    }

    private void buildGeneralPage() {
        if (cachedGeneralItems == null) {
            MenuItemController dsp = createCheckboxRow(SoundControlUi.MODEL_GEN_SOUND_PROC,
                TEXT_AMP_DSP, TEXT_AMP_DSP_HINT, INTERNAL_ID_GEN_DSP);
            SoundControlUi.registerScreenView(screen, SoundControlUi.MODEL_GEN_SOUND_PROC, dsp);

            MenuItemController surr = createRotaryRow(SoundControlUi.MODEL_GEN_SURROUND,
                refSurroundLabelId, TEXT_SURROUND_LEVEL_HINT, INTERNAL_ID_GEN_SURR,
                PAGE_GENERAL, TEXT_SEC_GENERAL);
            SoundControlUi.registerScreenView(screen, SoundControlUi.MODEL_GEN_SURROUND, surr);
            genSurroundItem = surr;

            MenuItemController td = createComboRow(SoundControlUi.MODEL_GEN_THREE_D,
                refThreeDLabelId, stockThreeDChoiceTextIds(), TEXT_THREE_D_HINT, INTERNAL_ID_GEN_3D);
            SoundControlUi.registerScreenView(screen, SoundControlUi.MODEL_GEN_THREE_D, td);
            genThreeDItem = td;

            cachedGeneralItems = new MenuItemController[]{ dsp, surr, td };
        }
        addCachedItems(cachedGeneralItems);
    }

    private void buildCp20Page() {
        if (cachedCp20Items == null) {
            MenuItemController upmix = createComboRow(SoundControlUi.MODEL_CP20_UPMIX,
                TEXT_UPMIX, new int[]{ TEXT_OFF, TEXT_NORMAL, TEXT_INTENSE },
                TEXT_UPMIX_HINT, INTERNAL_ID_CP20_UPMIX);
            SoundControlUi.registerScreenView(screen, SoundControlUi.MODEL_CP20_UPMIX, upmix);

            MenuItemController surr = createRotaryRow(SoundControlUi.MODEL_CP20_SURROUND,
                refSurroundLabelId, TEXT_SURROUND_LEVEL_HINT, INTERNAL_ID_CP20_SURR,
                PAGE_CP_2_0, TEXT_SEC_CP20);
            surr.setInfolineTextIdsDisabled(new int[]{ TEXT_SURROUND_LEVEL_OFF_HINT });
            SoundControlUi.registerScreenView(screen, SoundControlUi.MODEL_CP20_SURROUND, surr);
            cp20SurroundItem = surr;

            boolean amp512 = SoundProcessingProfiles.isAmp512();
            int hLabel = amp512 ? TEXT_HEIGHT_EFFECT : refThreeDLabelId;
            int hHint = amp512 ? TEXT_HEIGHT_EFFECT_20_HINT : TEXT_THREE_D_HINT;
            MenuItemController height = createComboRow(SoundControlUi.MODEL_CP20_HEIGHT,
                hLabel, heightChoiceTextIds(amp512), hHint, INTERNAL_ID_CP20_HEIGHT);
            if (amp512) height.setInfolineTextIdsDisabled(new int[]{ TEXT_HEIGHT_EFFECT_OFF_HINT });
            SoundControlUi.registerScreenView(screen, SoundControlUi.MODEL_CP20_HEIGHT, height);
            cp20HeightItem = height;

            MenuItemController centre = createComboRow(SoundControlUi.MODEL_CP20_CENTRE,
                TEXT_CENTRE_BALANCE, trimChoiceTextIds(), TEXT_CENTRE_BALANCE_HINT, INTERNAL_ID_CP20_CENTRE);
            centre.setInfolineTextIdsDisabled(new int[]{ TEXT_TRIM_UPMIX_OFF_HINT });
            SoundControlUi.registerScreenView(screen, SoundControlUi.MODEL_CP20_CENTRE, centre);
            cp20CentreItem = centre;

            MenuItemController rear = createComboRow(SoundControlUi.MODEL_CP20_REAR,
                TEXT_REAR_BALANCE, trimChoiceTextIds(), TEXT_REAR_BALANCE_HINT, INTERNAL_ID_CP20_REAR);
            rear.setInfolineTextIdsDisabled(new int[]{ TEXT_TRIM_UPMIX_OFF_HINT });
            SoundControlUi.registerScreenView(screen, SoundControlUi.MODEL_CP20_REAR, rear);
            cp20RearItem = rear;

            cachedCp20Items = new MenuItemController[]{ upmix, surr, height, centre, rear };
        }
        addCachedItems(cachedCp20Items);
    }

    private MenuItemController centreManagementRow(int model, int internalId) {
        MenuItemController row = createCheckboxRow(model, TEXT_CENTRE_MGMT, TEXT_CENTRE_MGMT_HINT, internalId);
        SoundControlUi.registerScreenView(screen, model, row);
        return row;
    }

    private void buildCp51Page() {
        if (cachedCp51Items == null) {
            MenuItemController surr = createRotaryRow(SoundControlUi.MODEL_CP51_SURROUND,
                refSurroundLabelId, TEXT_SURROUND_LEVEL_HINT, INTERNAL_ID_CP51_SURR,
                PAGE_CP_5_1, TEXT_SEC_CP51);
            SoundControlUi.registerScreenView(screen, SoundControlUi.MODEL_CP51_SURROUND, surr);
            cp51SurroundItem = surr;

            boolean amp512 = SoundProcessingProfiles.isAmp512();
            int hLabel = amp512 ? TEXT_HEIGHT_EFFECT : refThreeDLabelId;
            int hHint = amp512 ? TEXT_HEIGHT_EFFECT_51_HINT : TEXT_THREE_D_HINT;
            MenuItemController height = createComboRow(SoundControlUi.MODEL_CP51_HEIGHT,
                hLabel, heightChoiceTextIds(amp512), hHint, INTERNAL_ID_CP51_HEIGHT);
            SoundControlUi.registerScreenView(screen, SoundControlUi.MODEL_CP51_HEIGHT, height);

            MenuItemController centre = createComboRow(SoundControlUi.MODEL_CP51_CENTRE,
                TEXT_CENTRE_BALANCE, trimChoiceTextIds(), TEXT_CENTRE_BALANCE_HINT, INTERNAL_ID_CP51_CENTRE);
            SoundControlUi.registerScreenView(screen, SoundControlUi.MODEL_CP51_CENTRE, centre);

            MenuItemController rear = createComboRow(SoundControlUi.MODEL_CP51_REAR,
                TEXT_REAR_BALANCE, trimChoiceTextIds(), TEXT_REAR_BALANCE_HINT, INTERNAL_ID_CP51_REAR);
            SoundControlUi.registerScreenView(screen, SoundControlUi.MODEL_CP51_REAR, rear);

            if (amp512) {
                MenuItemController cm = centreManagementRow(SoundControlUi.MODEL_CP51_CM, INTERNAL_ID_CP51_CM);
                cachedCp51Items = new MenuItemController[]{ surr, height, cm, centre, rear };
            } else {
                cachedCp51Items = new MenuItemController[]{ surr, height, centre, rear };
            }
        }
        addCachedItems(cachedCp51Items);
    }

    private void buildCp512Page() {
        if (cachedCp512Items == null) {
            MenuItemController hbm = createCheckboxRow(SoundControlUi.MODEL_CP512_HBM,
                TEXT_HEIGHT_BASS_MGMT, TEXT_HEIGHT_BASS_MGMT_HINT, INTERNAL_ID_CP512_HBM);
            SoundControlUi.registerScreenView(screen, SoundControlUi.MODEL_CP512_HBM, hbm);

            MenuItemController centre = createComboRow(SoundControlUi.MODEL_CP512_CENTRE,
                TEXT_CENTRE_BALANCE, trimChoiceTextIds(), TEXT_CENTRE_BALANCE_HINT, INTERNAL_ID_CP512_CENTRE);
            SoundControlUi.registerScreenView(screen, SoundControlUi.MODEL_CP512_CENTRE, centre);

            MenuItemController rear = createComboRow(SoundControlUi.MODEL_CP512_REAR,
                TEXT_REAR_BALANCE, trimChoiceTextIds(), TEXT_REAR_BALANCE_HINT, INTERNAL_ID_CP512_REAR);
            SoundControlUi.registerScreenView(screen, SoundControlUi.MODEL_CP512_REAR, rear);

            MenuItemController cm = centreManagementRow(SoundControlUi.MODEL_CP512_CM, INTERNAL_ID_CP512_CM);
            cachedCp512Items = new MenuItemController[]{ hbm, cm, centre, rear };
        }
        addCachedItems(cachedCp512Items);
    }

    void syncCurrentPageEnabledStates() {
        try {
            boolean cpAvail = CarPlaySettingsUi.available();
            boolean spatialOn = CarPlaySettingsUi.isSpatialEnabled();
            if (rootCp20Item != null) rootCp20Item.setEnabled(cpAvail);
            if (rootCp51Item != null) rootCp51Item.setEnabled(cpAvail && spatialOn);
            if (rootCp512Item != null) rootCp512Item.setEnabled(cpAvail && spatialOn);

            boolean genOn = SoundProcessingProfiles.getGeneralSoundProcessing() != 0;
            if (genSurroundItem != null) genSurroundItem.setEnabled(genOn);
            if (genThreeDItem != null) genThreeDItem.setEnabled(genOn);

            boolean upmixOn = SoundProcessingProfiles.getCp20Upmix() != CarPlaySettingsUi.LEVEL_OFF;
            if (cp20SurroundItem != null) cp20SurroundItem.setEnabled(!upmixOn);
            if (cp20HeightItem != null) {
                cp20HeightItem.setEnabled(!SoundProcessingProfiles.isAmp512() || upmixOn);
            }
            if (cp20CentreItem != null) cp20CentreItem.setEnabled(upmixOn);
            if (cp20RearItem != null) cp20RearItem.setEnabled(upmixOn);
        } catch (Throwable ignored) {}
    }

    private static int[] stockThreeDChoiceTextIds() {
        return new int[]{ TEXT_OFF, TEXT_LOW, TEXT_MEDIUM, TEXT_HIGH };
    }

    private static int[] heightChoiceTextIds(boolean amp512) {
        if (amp512) {
            return new int[]{ TEXT_OFF, TEXT_DB_0, TEXT_DB_P3, TEXT_DB_P6 };
        }
        return stockThreeDChoiceTextIds();
    }

    private static int[] trimChoiceTextIds() {
        return new int[]{ TEXT_DB_M3, TEXT_DB_0, TEXT_DB_P3 };
    }

    private MenuItemController createRotaryRow(final int modelId, int labelId, int hintId,
                                               final int internalId, final int ownerPage,
                                               final int breadcrumbTextId) {
        ProfileItem item = new ProfileItem(this, new Runnable() {
            public void run() {
                openSurroundRotaryPage(modelId, ownerPage, internalId, breadcrumbTextId);
            }
        });
        CompositeRendererHigh r = new CompositeRendererHigh(item);
        item.setRenderer(r);
        if (refNormalFonts != null) r.setFonts(refNormalFonts);
        item.setModelID(modelId);
        RangeModel rm = SoundControlUi.getProfileSurroundModel(modelId);
        if (rm != null) item.setModel(rm);
        item.setLabelId(labelId);
        item.setInfolineTextIdEnabled(hintId);
        item.setHasInfolineDisclaimer(false);
        item.setGlassplateInsetsTop(7);
        item.setGlassplateInsetsBottom(6);
        item.setInternalID(internalId);
        item.setType(MenuItemController.TYPE_ROTARY);
        item.setWidgetID(1);
        return item;
    }

    private MenuItemController createSubmenuRow(int labelId, int hintId, int internalId,
                                                int badgeFormat, Runnable action) {
        ProfileItem item = new ProfileItem(this, action, badgeFormat);
        CompositeRendererHigh r = new CompositeRendererHigh(item);
        item.setRenderer(r);
        item.setBitmaps(refSubmenuBitmaps);
        if (refNormalFonts != null) r.setFonts(refNormalFonts);
        item.setLabelId(labelId);
        item.setInfolineTextIdEnabled(hintId);
        item.setHasInfolineDisclaimer(false);
        item.setGlassplateInsetsTop(7);
        item.setGlassplateInsetsBottom(6);
        item.setInternalID(internalId);
        item.setType(MenuItemController.TYPE_SUBMENU);
        item.setWidgetID(1);
        return item;
    }

    private MenuItemController createCheckboxRow(int modelId, int labelId, int hintId, int internalId) {
        ProfileItem item = new ProfileItem(this, null);
        CompositeRendererHigh r = new CompositeRendererHigh(item);
        item.setRenderer(r);
        if (refNormalFonts != null) r.setFonts(refNormalFonts);
        item.setModelID(modelId);
        item.setMapping(new int[][]{{0}, {1}});
        item.setLabelId(labelId);
        item.setInfolineTextIdEnabled(hintId);
        item.setHasInfolineDisclaimer(false);
        item.setGlassplateInsetsTop(7);
        item.setGlassplateInsetsBottom(6);
        item.setInternalID(internalId);
        item.setType(MenuItemController.TYPE_CHECKBOX);
        item.setWidgetID(1);
        return item;
    }

    private MenuItemController createComboRow(int modelId, int labelId, int[] choiceTextIds,
                                              int hintId, int internalId) {
        ProfileItem item = new ProfileItem(this, null);
        CompositeRendererHigh r = new CompositeRendererHigh(item);
        item.setRenderer(r);
        item.setBitmaps(refComboBitmaps);
        if (refComboFonts != null) r.setFonts(refComboFonts);
        item.setModelID(modelId);
        item.setLabelId(labelId);
        item.setTextIds(choiceTextIds);
        item.setInfolineTextIdEnabled(hintId);
        item.setHasInfolineDisclaimer(false);
        item.setGlassplateInsetsTop(7);
        item.setGlassplateInsetsBottom(6);
        item.setInternalID(internalId);
        item.setType(MenuItemController.TYPE_COMBO_BOX);
        item.setWidgetID(1);
        return item;
    }

    private boolean isScreenConnected() {
        return screen != null && screen.isConnected();
    }

    private MenuItemIndex findFirstFocusableIndex() {
        List children = menu.getChildren();
        if (children == null) return null;
        for (int i = 0; i < children.size(); i++) {
            Object c = children.get(i);
            if (c instanceof MenuItemController
                    && ((MenuItemController) c).isVisible()
                    && ((MenuItemController) c).isFocusable()) {
                return menu.getMenuItemIndex((AbstractWidget) c);
            }
        }
        return null;
    }

    private void finalizeMenuRebuild(int restoreInternalId, AbstractWidget restoreWidget) {
        if (!isScreenConnected()) return;
        try { menu.refreshAllItems(); }
        catch (Throwable t) { Log.w(TAG, "refreshAllItems failed: " + t); }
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
                                && ((MenuItemController) c).isVisible()
                                && ((MenuItemController) c).isFocusable()
                                && ((MenuItemController) c).getInternalID() == restoreInternalId) {
                            target = menu.getMenuItemIndex((AbstractWidget) c);
                            break;
                        }
                    }
                }
            }
            if (target == null) target = findFirstFocusableIndex();
            if (target != null) {
                try { menu.focusItemImmediately(target); }
                catch (Throwable ignored) { menu.setFocusedIndex(target); }
            }
            menu.updateFocusedPropertyObject();
            menu.relayout();
        } catch (Throwable t) {
            Log.w(TAG, "menu focus/relayout failed: " + t);
        }
    }

    private void onItemDisconnecting() {
        if (rebuilding || page == PAGE_EFFECTS || disconnectResetPending) return;
        EventDispatcher d = (fw != null && fw.getHMIService() != null)
            ? fw.getHMIService().getEventDispatcher() : null;
        if (d == null) return;
        disconnectResetPending = true;
        try {
            d.postEvent(new RunnableEvent(new Runnable() {
                public void run() {
                    disconnectResetPending = false;
                    if (isScreenConnected()) return;
                    if (page != PAGE_EFFECTS) {
                        if (page == PAGE_SURROUND_ROTARY) {
                            closeSurroundRotaryOverlay();
                        }
                        page = PAGE_EFFECTS;
                        renderCurrentPage(INTERNAL_ID_ENTRY);
                    }
                }
            }));
        } catch (Throwable ignored) {
            disconnectResetPending = false;
        }
    }

    private static final class OverlayGlassplateRenderer extends GlassplateContainerRendererHigh {
        OverlayGlassplateRenderer(ContainerController c) {
            super(c);
        }

        public void render(RedrawContext rc) {
            super.render(rc);
            if (!controller.shouldRender() && glassplateContainerLayer != null) {
                try {
                    glassplateContainerLayer.getNode().setVisible(false);
                } catch (Throwable ignored) {}
            }
        }
    }

    private static final class ProfileRotaryController extends RotaryController {
        private final SoundProcessingMenu owner;

        ProfileRotaryController(SoundProcessingMenu owner) {
            this.owner = owner;
        }

        void bindModel(int modelId, RangeModel m) {
            setModelID(modelId);
            setModel(m);
            updateValues();
            setCompositesDirty(true);
        }

        void refreshFromModel() {
            updateValues();
            setCompositesDirty(true);
        }

        public void disconnecting() {
            if (owner != null) owner.onItemDisconnecting();
            super.disconnecting();
        }

        public void keyTurned(WheelButtonEvent e) {
            if (owner == null || !owner.isRotaryPageActive()) return;
            if (getTerminalImpl() != null) {
                super.keyTurned(e);
            } else if (e != null && !e.isConsumed() && hasState(36)) {
                Object m = getModel();
                if (m instanceof RangeModel) {
                    RangeModel rm = (RangeModel) m;
                    int clicks = e.getClickCount();
                    if (clicks <= 0) clicks = 1;
                    int dir = e.getDirection();
                    if (e.getKeyCode() == 20) dir = (dir == 0) ? 1 : 0;
                    if (dir == 0) rm.increment(clicks, e.getTerminalID());
                    else rm.decrement(clicks, e.getTerminalID());
                    e.consume(false);
                }
            }
            updateValues();
            setCompositesDirty(true);
        }

        public void keyPressed(KeyEvent e) {
            if (owner == null || !owner.isRotaryPageActive()) return;
            if (e != null && !e.isConsumed()) {
                int code = e.getKeyCode();
                if (code == KeyEvent.KEY_BACK || code == 17) {
                    e.consume(true);
                    owner.handleBack();
                    return;
                }
            }
            super.keyPressed(e);
        }

        public void keyReleased(KeyEvent e) {
            if (owner == null || !owner.isRotaryPageActive()) return;
            if (e != null && (e.getKeyCode() == 17 || e.getKeyCode() == KeyEvent.KEY_BACK)) {
                e.consume(true);
                return;
            }
            super.keyReleased(e);
        }
    }

    private static final class ProfileItem extends MenuItemController {
        private final SoundProcessingMenu owner;
        private final Runnable action;
        private final int badgeFormat;
        private boolean badgeAttached;

        ProfileItem(SoundProcessingMenu owner, Runnable action) {
            this(owner, action, SoundProcessingProfiles.FMT_NONE);
        }

        ProfileItem(SoundProcessingMenu owner, Runnable action, int badgeFormat) {
            this.owner = owner;
            this.action = action;
            this.badgeFormat = badgeFormat;
        }

        protected void autoSetup() {
            super.autoSetup();
            if (badgeFormat != SoundProcessingProfiles.FMT_NONE && !badgeAttached) {
                badgeAttached = DolbyAtmosIcon.attachSubmenuLeftBadge(this, badgeFormat);
            }
        }

        public void disconnecting() {
            if (owner != null) owner.onItemDisconnecting();
            super.disconnecting();
        }

        public void keyPressed(KeyEvent keyEvent) {
            if (keyEvent != null && !keyEvent.isConsumed()) {
                int code = keyEvent.getKeyCode();
                if (code == KeyEvent.KEY_BACK) {
                    /* Let an open ComboBox dropdown consume BACK first before leaving the subpage. */
                    super.keyPressed(keyEvent);
                    if (!keyEvent.isConsumed() && owner != null && owner.handleBack()) {
                        keyEvent.consume(true);
                    }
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
    }
}
