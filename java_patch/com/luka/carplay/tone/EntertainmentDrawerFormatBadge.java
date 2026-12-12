/*
 * Live audio format icon badges (2.0, 5.1, Dolby Double-D) inside Audi's MMI
 * Entertainment Drawer and collapsed bottom Now Playing bar (TerminalModeScreenBag1.tERMINALAUDIO).
 *
 * Hooked via de.audi.tghu.terminalmode.hmi.Activator -> TerminalModeScreenFactory
 * subclass overriding getEntertainmentDrawerContents(int terminal).
 *
 * Instrumentation (verified against stock US MU1316, EU MU1329, CN MU1003, CN MU1404):
 *   1. Expanded pull-down drawer header (LayoutContainerController containing model 4239
 *      "Apple CarPlay" label and model 4451 CarPlay icon, 668x50):
 *        5-col -> 6-col GridLayout, inserting the monochrome format badge at col 4
 *        with hidemode=0 right after "Apple CarPlay".
 *   2. Collapsed bottom Now Playing bar (LayoutContainerController containing model 3200025
 *      Track Title label and model 4451 CarPlay icon, 668x36):
 *        5-col -> 6-col GridLayout, inserting the monochrome format badge at col 3
 *        with hidemode=0 between the CarPlay icon (col 2) and Track Title (col 4).
 *
 * Whenever EVT_AUDIO_FORMAT switches between FMT_2_0, FMT_5_1, and FMT_5_1_2, both badges
 * swap PNGs and update live on the HMI dispatch thread; on FMT_NONE, mute, or disconnect,
 * both badges hide and the column gaps revert to stock values bit-for-bit (0px residual spacing).
 *
 * Java 1.4 / Foundation 1.1 compatible.
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
package com.luka.carplay.tone;

import com.luka.carplay.framework.Log;
import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.hmi.event.EventDispatcher;
import de.audi.atip.hmi.event.RunnableEvent;
import de.audi.atip.hmi.view.HMIView;
import de.audi.atip.hmi.view.IDrawerController;
import de.audi.tghu.terminalmode.hmi.evohigh.TerminalModeScreenFactory;
import de.esolutions.hmi.widgets.audi.base.AbstractWidget;
import de.esolutions.hmi.widgets.audi.base.LayoutManager;
import de.esolutions.hmi.widgets.audi.base.widgets.AbstractWidgetController;
import de.esolutions.hmi.widgets.audi.evo.gridlayout.AxisConstraints;
import de.esolutions.hmi.widgets.audi.evo.gridlayout.GridLayout;
import de.esolutions.hmi.widgets.audi.evo.gridlayout.GridLayoutHints;
import de.esolutions.hmi.widgets.audi.evo.gridlayout.IGridLayoutHints;
import de.esolutions.hmi.widgets.audi.evo.widgets.IconController;
import de.esolutions.hmi.widgets.audi.evo.widgets.LabelController;
import de.esolutions.hmi.widgets.audi.evo.widgets.LayoutContainerController;
import java.util.ArrayList;
import java.util.List;

public final class EntertainmentDrawerFormatBadge implements SoundProcessingProfiles.AudioFormatListener {
    private static final String TAG = "DrawerDolby";

    private static final int MODEL_MUTE_COND    = 379;     /* Mute state condition hiding source icon */
    private static final int MODEL_HEADER_TITLE = 4239;    /* "Apple CarPlay" label */
    private static final int MODEL_SOURCE_ICON  = 4451;    /* CarPlay / AA / Baidu icon */
    private static final int MODEL_TRACK_TITLE  = 3200025; /* Now Playing track title */

    private static final int HEADER_GAP_SHOWN = 14;
    private static final int BAR_GAP_LEFT_SHOWN = 12;
    private static final int BAR_GAP_RIGHT_SHOWN = 14;
    private static final int BAR_GAP_STOCK = 15;

    private static final Object LOCK = new Object();
    private static final EntertainmentDrawerFormatBadge INSTANCE = new EntertainmentDrawerFormatBadge();
    private static final List SLOTS = new ArrayList();
    private static volatile IFrameworkAccess fw;
    private static boolean listenerRegistered;

    private static final class DrawerSlot {
        final Object drawerRoot;
        final LayoutContainerController headerContainer;
        final AxisConstraints headerCols;
        final IconController headerIcon;
        final IconController headerCpIcon;
        int headerBoundFmt;
        final LayoutContainerController barContainer;
        final AxisConstraints barCols;
        final IconController barIcon;
        final IconController barCpIcon;
        int barBoundFmt;

        DrawerSlot(Object drawerRoot,
                   LayoutContainerController headerContainer, AxisConstraints headerCols,
                   IconController headerIcon, IconController headerCpIcon, int headerBoundFmt,
                   LayoutContainerController barContainer, AxisConstraints barCols,
                   IconController barIcon, IconController barCpIcon, int barBoundFmt) {
            this.drawerRoot = drawerRoot;
            this.headerContainer = headerContainer;
            this.headerCols = headerCols;
            this.headerIcon = headerIcon;
            this.headerCpIcon = headerCpIcon;
            this.headerBoundFmt = headerBoundFmt;
            this.barContainer = barContainer;
            this.barCols = barCols;
            this.barIcon = barIcon;
            this.barCpIcon = barCpIcon;
            this.barBoundFmt = barBoundFmt;
        }
    }

    private EntertainmentDrawerFormatBadge() {}

    /** Reset static slots/listener for headless unit tests. */
    public static void resetForTest() {
        synchronized (LOCK) {
            SLOTS.clear();
            fw = null;
            listenerRegistered = false;
        }
        SoundProcessingProfiles.removeAudioFormatListener(INSTANCE);
        SoundProcessingProfiles.setDrawerDolbyLogoActive(false);
    }

    /** Create the patched TerminalModeScreenFactory for de.audi.tghu.terminalmode.hmi.Activator. */
    public static TerminalModeScreenFactory newFactory(IFrameworkAccess framework) {
        return new PatchedTerminalModeScreenFactory(framework);
    }

    private static final class PatchedTerminalModeScreenFactory extends TerminalModeScreenFactory {
        PatchedTerminalModeScreenFactory(IFrameworkAccess framework) {
            super(framework);
        }

        public IDrawerController[] getEntertainmentDrawerContents(int terminal) {
            IDrawerController[] drawers = super.getEntertainmentDrawerContents(terminal);
            try {
                instrumentDrawers(drawers, this.getFramework());
            } catch (Throwable t) {
                Log.w(TAG, "instrumentDrawers failed: " + t);
            }
            return drawers;
        }

        public void executeCondition(int modelId, int screenId, HMIView[] views, int terminal) {
            super.executeCondition(modelId, screenId, views, terminal);
            if (modelId == MODEL_MUTE_COND) {
                try {
                    syncVisibilityFromCurrentState();
                } catch (Throwable t) {
                    Log.w(TAG, "mute badge sync failed: " + t);
                }
            }
        }
    }

    /** Re-apply format badge visibility & icon using current audio format and stock mute state. */
    public static void syncVisibilityFromCurrentState() {
        applyFormatOnHmiThread(SoundProcessingProfiles.getActiveHookFormat());
    }

    /** Instrument tERMINALAUDIO drawer(s) returned by TerminalModeScreenFactory. */
    public static void instrumentDrawers(IDrawerController[] drawers, IFrameworkAccess framework) {
        if (framework != null) {
            fw = framework;
        }
        if (drawers == null) return;
        boolean attachedAny = false;
        for (int i = 0; i < drawers.length; i++) {
            if (drawers[i] instanceof AbstractWidget) {
                if (instrumentDrawer((AbstractWidget) drawers[i])) {
                    attachedAny = true;
                }
            }
        }
        if (attachedAny) {
            ensureListenerRegistered();
            SoundProcessingProfiles.setDrawerDolbyLogoActive(true);
        }
    }

    /** Package-private/public single-drawer entry point for direct testing. */
    public static boolean instrumentDrawer(AbstractWidget root) {
        if (root == null) return false;
        synchronized (LOCK) {
            for (int i = 0; i < SLOTS.size(); i++) {
                if (((DrawerSlot) SLOTS.get(i)).drawerRoot == root) {
                    return true;
                }
            }
        }

        LayoutContainerController[] found = new LayoutContainerController[2]; /* [0]=header, [1]=bar */
        findTargetContainers(root, found);
        LayoutContainerController header = found[0];
        LayoutContainerController bar = found[1];
        if (header == null && bar == null) {
            return false;
        }

        int curFmt = SoundProcessingProfiles.getActiveHookFormat();
        int seedFmt = DolbyAtmosIcon.findAnyAvailableFormat(curFmt);
        if (seedFmt == SoundProcessingProfiles.FMT_NONE) {
            return false;
        }
        boolean initialShow = (curFmt != SoundProcessingProfiles.FMT_NONE
            && DolbyAtmosIcon.hasIconForFormat(curFmt));

        AxisConstraints headerCols = null;
        IconController headerIcon = null;
        IconController headerCpIcon = null;
        if (header != null) {
            headerIcon = DolbyAtmosIcon.createBadgeIcon(seedFmt, false);
            if (headerIcon != null) {
                IconController[] cpOut = new IconController[1];
                headerCols = attachToExpandedHeader(header, headerIcon, initialShow, cpOut);
                if (headerCols == null) {
                    headerIcon = null;
                } else {
                    headerCpIcon = cpOut[0];
                }
            }
        }

        AxisConstraints barCols = null;
        IconController barIcon = null;
        IconController barCpIcon = null;
        if (bar != null) {
            barIcon = DolbyAtmosIcon.createBarIcon(seedFmt);
            if (barIcon != null) {
                IconController[] cpOut = new IconController[1];
                barCols = attachToCollapsedBar(bar, barIcon, initialShow, cpOut);
                if (barCols == null) {
                    barIcon = null;
                } else {
                    barCpIcon = cpOut[0];
                }
            }
        }

        if (headerIcon == null && barIcon == null) {
            return false;
        }

        DrawerSlot slot = new DrawerSlot(
            root,
            headerIcon != null ? header : null, headerCols, headerIcon, headerCpIcon, seedFmt,
            barIcon != null ? bar : null, barCols, barIcon, barCpIcon, seedFmt
        );
        synchronized (LOCK) {
            SLOTS.add(slot);
        }
        Log.i(TAG, "installed audio format drawer badges (header=" + (headerIcon != null)
            + " bar=" + (barIcon != null) + " initialFmt=" + curFmt + " seedFmt=" + seedFmt + ")");
        return true;
    }

    private static void ensureListenerRegistered() {
        synchronized (LOCK) {
            if (listenerRegistered) return;
            listenerRegistered = true;
        }
        try {
            SoundProcessingProfiles.ensureBusRegistered();
            SoundProcessingProfiles.addAudioFormatListener(INSTANCE);
        } catch (Throwable t) {
            Log.w(TAG, "register AudioFormatListener failed: " + t);
        }
    }

    public void onAudioFormatChanged(final int fmt) {
        IFrameworkAccess f = fw;
        if (f == null) f = SoundControlUi.getFramework();
        EventDispatcher d = (f != null && f.getHMIService() != null)
            ? f.getHMIService().getEventDispatcher() : null;
        Runnable job = new Runnable() {
            public void run() {
                applyFormatOnHmiThread(fmt);
            }
        };
        if (d == null || d.isDispatchThread()) {
            job.run();
        } else {
            try { d.postEvent(new RunnableEvent(job)); }
            catch (Throwable ignored) {}
        }
    }

    private static void applyFormatOnHmiThread(int fmt) {
        DrawerSlot[] snapshot;
        synchronized (LOCK) {
            if (SLOTS.isEmpty()) return;
            snapshot = new DrawerSlot[SLOTS.size()];
            for (int i = 0; i < SLOTS.size(); i++) {
                snapshot[i] = (DrawerSlot) SLOTS.get(i);
            }
        }
        String path = DolbyAtmosIcon.getIconPath(fmt);
        boolean hasBadge = (path != null);
        for (int i = 0; i < snapshot.length; i++) {
            DrawerSlot s = snapshot[i];
            if (s.headerContainer != null && s.headerIcon != null && s.headerCols != null) {
                try {
                    boolean showHeader = hasBadge && (s.headerCpIcon == null || s.headerCpIcon.isVisible());
                    if (showHeader && s.headerBoundFmt != fmt) {
                        DolbyAtmosIcon.applyFormatToIcon(s.headerIcon, fmt, path);
                        s.headerBoundFmt = fmt;
                    }
                    s.headerIcon.setVisible(showHeader);
                    s.headerCols.gaps[4] = showHeader ? HEADER_GAP_SHOWN : 0;
                    relayoutContainer(s.headerContainer, s.headerIcon);
                } catch (Throwable t) {
                    Log.w(TAG, "header badge update failed: " + t);
                }
            }
            if (s.barContainer != null && s.barIcon != null && s.barCols != null) {
                try {
                    boolean showBar = hasBadge && (s.barCpIcon == null || s.barCpIcon.isVisible());
                    if (showBar && s.barBoundFmt != fmt) {
                        DolbyAtmosIcon.applyFormatToIcon(s.barIcon, fmt, path);
                        s.barBoundFmt = fmt;
                    }
                    s.barIcon.setVisible(showBar);
                    s.barCols.gaps[3] = showBar ? BAR_GAP_LEFT_SHOWN : 0;
                    s.barCols.gaps[4] = showBar ? BAR_GAP_RIGHT_SHOWN : BAR_GAP_STOCK;
                    relayoutContainer(s.barContainer, s.barIcon);
                } catch (Throwable t) {
                    Log.w(TAG, "bar badge update failed: " + t);
                }
            }
        }
    }

    private static void relayoutContainer(LayoutContainerController container, AbstractWidget child) {
        LayoutManager lm = container.getLayoutManager();
        if (lm != null) {
            lm.flushCache();
        }
        container.invalidateLayout(child);
        if (container.isConnected() && container.getWidth() > 0 && container.getHeight() > 0) {
            container.manageLayout();
        }
        container.makeSubtreeDirty();
    }

    private static void findTargetContainers(AbstractWidget node, LayoutContainerController[] found) {
        if (node == null) return;
        if (node instanceof LayoutContainerController) {
            LayoutContainerController lc = (LayoutContainerController) node;
            if (lc.getLayoutManager() instanceof GridLayout) {
                boolean hasHeaderTitle = false;
                boolean hasTrackTitle = false;
                boolean hasSourceIcon = false;
                int n = lc.getChildrenSize();
                for (int i = 0; i < n; i++) {
                    AbstractWidget c = lc.getChild(i);
                    if (c instanceof LabelController) {
                        int mid = ((LabelController) c).getModelID();
                        if (mid == MODEL_HEADER_TITLE) hasHeaderTitle = true;
                        else if (mid == MODEL_TRACK_TITLE) hasTrackTitle = true;
                    } else if (c instanceof IconController) {
                        if (((IconController) c).getModelID() == MODEL_SOURCE_ICON) {
                            hasSourceIcon = true;
                        }
                    }
                }
                if (hasHeaderTitle && hasSourceIcon && found[0] == null) {
                    found[0] = lc;
                } else if (hasTrackTitle && hasSourceIcon && found[1] == null) {
                    found[1] = lc;
                }
            }
        }
        if (node instanceof AbstractWidgetController) {
            AbstractWidgetController ctrl = (AbstractWidgetController) node;
            int count = ctrl.getChildrenSize();
            for (int i = 0; i < count; i++) {
                findTargetContainers(ctrl.getChild(i), found);
                if (found[0] != null && found[1] != null) return;
            }
        }
    }

    /**
     * Expand tERMINALAUDIO header (local 8) from 5 cols to 6 cols:
     *   col 0: left spacer (grow=1)
     *   col 1: mute icon
     *   col 2: CarPlay icon (model 4451, hidemode=0)
     *   col 3: "Apple CarPlay" label (model 4239, hidemode=2)
     *   col 4: Dolby Atmos full badge (hidemode=0, visible only on 5.1.2)
     *   col 5: right spacer (grow=1, min=0)
     */
    private static AxisConstraints attachToExpandedHeader(LayoutContainerController container,
                                                          IconController dolbyIcon,
                                                          boolean initial512,
                                                          IconController[] cpOut) {
        if (!(container.getLayoutManager() instanceof GridLayout)) return null;
        GridLayout oldGl = (GridLayout) container.getLayoutManager();

        IconController muteIcon = null;
        IconController cpIcon = null;
        LabelController titleLbl = null;
        int n = container.getChildrenSize();
        for (int i = 0; i < n; i++) {
            AbstractWidget c = container.getChild(i);
            if (c instanceof LabelController && ((LabelController) c).getModelID() == MODEL_HEADER_TITLE) {
                titleLbl = (LabelController) c;
            } else if (c instanceof IconController) {
                IconController ic = (IconController) c;
                if (ic.getModelID() == MODEL_SOURCE_ICON) cpIcon = ic;
                else muteIcon = ic;
            }
        }
        if (cpIcon == null || titleLbl == null) return null;
        if (cpOut != null && cpOut.length > 0) cpOut[0] = cpIcon;
        boolean showInit = initial512 && cpIcon.isVisible();

        AxisConstraints cols = new AxisConstraints(6);
        cols.gaps     = new int[]{ 28, 0, 0, 15, showInit ? HEADER_GAP_SHOWN : 0, 0, 28 };
        cols.grow     = new float[]{ 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f };
        cols.min      = new int[]{ -1, -1, -1, -1, -1, 0 };
        cols.shrink   = new float[]{ 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 1.0f };
        cols.hidemode = new int[]{ 0, 0, 0, 2, 0, 0 };

        GridLayout newGl = new GridLayout();
        newGl.setColumnConstraints(cols);
        newGl.setRowConstraints(oldGl.getRowConstraints());

        GridLayoutHints hCp = new GridLayoutHints(2, 0);
        hCp.hidemode = 0;
        GridLayoutHints hTitle = new GridLayoutHints(3, 0);
        hTitle.hidemode = 2;
        GridLayoutHints hDolby = new GridLayoutHints(4, 0);
        hDolby.hidemode = 0;

        if (muteIcon != null) {
            GridLayoutHints hMute = new GridLayoutHints(1, 0);
            newGl.setCellConstraints(
                new IGridLayoutHints[]{ hMute, hCp, hTitle, hDolby },
                new Object[]{ muteIcon, cpIcon, titleLbl, dolbyIcon }
            );
        } else {
            newGl.setCellConstraints(
                new IGridLayoutHints[]{ hCp, hTitle, hDolby },
                new Object[]{ cpIcon, titleLbl, dolbyIcon }
            );
        }

        dolbyIcon.setVisible(showInit);
        container.add(dolbyIcon);
        container.setLayoutManager(newGl);
        return cols;
    }

    /**
     * Expand tERMINALAUDIO collapsed bottom bar (local 91) from 5 cols to 6 cols:
     *   col 0: left spacer (grow=1, min=42)
     *   col 1: mute icon
     *   col 2: CarPlay icon (model 4451, hidemode=0)
     *   col 3: Dolby Atmos compact bar badge (hidemode=0, visible only on 5.1.2)
     *   col 4: Track Title label (model 3200025, hidemode=0)
     *   col 5: right spacer (grow=1, min=42)
     */
    private static AxisConstraints attachToCollapsedBar(LayoutContainerController container,
                                                        IconController dolbyIcon,
                                                        boolean initial512,
                                                        IconController[] cpOut) {
        if (!(container.getLayoutManager() instanceof GridLayout)) return null;
        GridLayout oldGl = (GridLayout) container.getLayoutManager();

        IconController muteIcon = null;
        IconController cpIcon = null;
        LabelController trackLbl = null;
        int n = container.getChildrenSize();
        for (int i = 0; i < n; i++) {
            AbstractWidget c = container.getChild(i);
            if (c instanceof LabelController && ((LabelController) c).getModelID() == MODEL_TRACK_TITLE) {
                trackLbl = (LabelController) c;
            } else if (c instanceof IconController) {
                IconController ic = (IconController) c;
                if (ic.getModelID() == MODEL_SOURCE_ICON) cpIcon = ic;
                else muteIcon = ic;
            }
        }
        if (cpIcon == null || trackLbl == null) return null;
        if (cpOut != null && cpOut.length > 0) cpOut[0] = cpIcon;
        boolean showInit = initial512 && cpIcon.isVisible();

        AxisConstraints cols = new AxisConstraints(6);
        cols.gaps     = new int[]{ 0, 0, 0, showInit ? BAR_GAP_LEFT_SHOWN : 0, showInit ? BAR_GAP_RIGHT_SHOWN : BAR_GAP_STOCK, 0, 0 };
        cols.grow     = new float[]{ 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f };
        cols.min      = new int[]{ 42, -1, -1, -1, -1, 42 };
        cols.shrink   = new float[]{ 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f };
        cols.hidemode = new int[]{ 0, 0, 0, 0, 0, 0 };

        GridLayout newGl = new GridLayout();
        newGl.setColumnConstraints(cols);
        newGl.setRowConstraints(oldGl.getRowConstraints());

        GridLayoutHints hCp = new GridLayoutHints(2, 0);
        hCp.hidemode = 0;
        GridLayoutHints hDolby = new GridLayoutHints(3, 0);
        hDolby.hidemode = 0;
        GridLayoutHints hTrack = new GridLayoutHints(4, 0);
        hTrack.hidemode = 0;

        if (muteIcon != null) {
            GridLayoutHints hMute = new GridLayoutHints(1, 0);
            newGl.setCellConstraints(
                new IGridLayoutHints[]{ hMute, hCp, hDolby, hTrack },
                new Object[]{ muteIcon, cpIcon, dolbyIcon, trackLbl }
            );
        } else {
            newGl.setCellConstraints(
                new IGridLayoutHints[]{ hCp, hDolby, hTrack },
                new Object[]{ cpIcon, dolbyIcon, trackLbl }
            );
        }

        dolbyIcon.setVisible(showInit);
        container.add(dolbyIcon);
        container.setLayoutManager(newGl);
        return cols;
    }
}
