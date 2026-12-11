/*
 * Monochrome Audi EVO High Dolby Double-D PNG icon helper.
 *
 * Uses a static pure-white transparent RGBA PNG installed alongside HMI images at:
 *   /mnt/app/eso/hmi/lsd/images/carplay_dolby_atmos.png (30x22, optical 26x18 Double-D mark)
 * displayed in:
 *   - Sound Processing -> CarPlay 5.1.2 menu row
 *   - CarPlay Settings -> Spatial Audio menu row (external_512 amp)
 *   - MMI Entertainment Drawer header & collapsed bottom Now Playing bar (tERMINALAUDIO)
 *
 * Bound directly to Audi's native IconController + IconRendererHigh via
 * HMIResourceLocator(-1, path) with no runtime /tmp extraction.
 *
 * Java 1.4 / Foundation 1.1 compatible.
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
package com.luka.carplay.tone;

import com.luka.carplay.framework.Log;
import de.audi.atip.hmi.model.HMIResourceLocator;
import de.esolutions.hmi.widgets.audi.base.AbstractWidget;
import de.esolutions.hmi.widgets.audi.base.LayoutManager;
import de.esolutions.hmi.widgets.audi.evo.MenuItemBuilder;
import de.esolutions.hmi.widgets.audi.evo.gridlayout.AxisConstraints;
import de.esolutions.hmi.widgets.audi.evo.gridlayout.GridLayout;
import de.esolutions.hmi.widgets.audi.evo.gridlayout.GridLayoutHints;
import de.esolutions.hmi.widgets.audi.evo.gridlayout.IGridLayoutHints;
import de.esolutions.hmi.widgets.audi.evo.high.widgets.IconRendererHigh;
import de.esolutions.hmi.widgets.audi.evo.widgets.CheckboxController;
import de.esolutions.hmi.widgets.audi.evo.widgets.IconController;
import de.esolutions.hmi.widgets.audi.evo.widgets.IconRenderer;
import de.esolutions.hmi.widgets.audi.evo.widgets.LabelController;
import de.esolutions.hmi.widgets.audi.evo.widgets.LayoutContainerController;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.MenuItemColumnsConstraints;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.MenuItemController;
import java.io.File;

public final class DolbyAtmosIcon {
    private static final String TAG = "DolbyIcon";

    public static final String ICON_PATH = "/mnt/app/eso/hmi/lsd/images/carplay_dolby_atmos.png";

    public static final int ICON_WIDTH  = 30;
    public static final int ICON_HEIGHT = 22;

    private static final int[] PLAIN_BITMAPS = new int[]{ -1, -1, -1, -1 };

    private static volatile String iconPathOverride;
    private static volatile boolean missingLogged;

    private DolbyAtmosIcon() {}

    /** Override static PNG path for host unit tests (null resets to ICON_PATH). */
    public static void setIconPathForTest(String path) {
        iconPathOverride = path;
        missingLogged = false;
    }

    public static String getIconPath() {
        String path = iconPathOverride;
        if (path == null) {
            path = ICON_PATH;
        }
        try {
            if (new File(path).isFile()) {
                return path;
            }
            if (!missingLogged) {
                missingLogged = true;
                Log.w(TAG, "icon missing: " + path);
            }
        } catch (Throwable t) {
            if (!missingLogged) {
                missingLogged = true;
                Log.w(TAG, "icon check failed for " + path + ": " + t);
            }
        }
        return null;
    }

    /** Create an Audi IconController bound to the Dolby Double-D PNG (menu or header). */
    public static IconController createBadgeIcon(boolean menuStateTint) {
        String path = getIconPath();
        if (path == null) return null;
        return buildIcon(path, ICON_WIDTH, ICON_HEIGHT, menuStateTint, 2);
    }

    /** Create an Audi IconController bound to the Dolby Double-D PNG for the collapsed bottom bar. */
    public static IconController createBarIcon() {
        String path = getIconPath();
        if (path == null) return null;
        return buildIcon(path, ICON_WIDTH, ICON_HEIGHT, false, 1);
    }

    private static IconController buildIcon(String path, int prefW, int prefH,
                                            boolean menuStateTint, int alignH) {
        IconController ic = new IconController();
        IconRendererHigh ir = new IconRendererHigh(ic);
        ic.setRenderer(ir);
        ic.setBitmaps(PLAIN_BITMAPS);
        ic.setBounds(0, 0, 0, 0);
        ic.setDefaultImageMode(1);
        ic.setPreferredWidth(prefW);
        ic.setPreferredHeight(prefH);
        ir.setScaleMode(IconRenderer.SCALE_MODE_AUTOSCALE_FIT);
        ir.setAutoscaleModification(IconRenderer.AUTOSCALE_ONLY_DOWN);
        ir.setAlignment(alignH, 5);
        if (menuStateTint) {
            /* Match MenuItemBuilder.createIcon: keep external PNG across states while letting
             * Kanzi modulate pure-white pixels for normal / focused / disabled dimming. */
            ic.setChainedAction(3, 17);
            ic.setProcessStateChange(2);
        } else {
            ic.setProcessStateChange(0);
        }
        ic.setModel(new HMIResourceLocator(-1, path));
        return ic;
    }

    /**
     * Attach the Dolby Double-D icon into the right widget slot (col 2) of a TYPE_SUBMENU
     * MenuItemController while keeping the left label flush-left and preserving
     * MenuItemColumnsConstraints.rightOptionsIconSpace for Audi's '>' chevron.
     */
    public static boolean attachSubmenuRightBadge(MenuItemController item) {
        if (item == null) return false;
        try {
            LabelController leftLabel = findFirstLabel(item);
            if (leftLabel == null) return false;
            IconController badge = createBadgeIcon(true);
            if (badge == null) return false;
            badge.setEnabled(item.isEnabled());

            int rightSpace = extractRightOptionsIconSpace(item);
            item.add(badge);
            LayoutManager lm = MenuItemBuilder.createMenuItemLayout(null, leftLabel, badge, null);
            applyRightOptionsIconSpace(lm, rightSpace);
            item.setLayoutManager(lm);
            return true;
        } catch (Throwable t) {
            Log.w(TAG, "attachSubmenuRightBadge failed: " + t);
            return false;
        }
    }

    /**
     * Attach the Dolby Double-D icon immediately to the left of the CheckboxController in a
     * TYPE_CHECKBOX MenuItemController (4-column MenuItemColumnsConstraints layout), keeping
     * the left label flush-left with sibling rows and the checkbox flush-right.
     */
    public static boolean attachCheckboxRightBadge(MenuItemController item) {
        if (item == null) return false;
        try {
            LabelController leftLabel = findFirstLabel(item);
            CheckboxController checkbox = findFirstCheckbox(item);
            if (leftLabel == null || checkbox == null) return false;
            IconController badge = createBadgeIcon(true);
            if (badge == null) return false;
            badge.setEnabled(item.isEnabled());

            int rightSpace = extractRightOptionsIconSpace(item);
            item.add(badge);

            MenuItemColumnsConstraints cols = new MenuItemColumnsConstraints(4);
            cols.grow      = new float[]{ 0.0f, 1.0f, 0.0f, 0.0f };
            cols.shrink    = new float[]{ 0.0f, 1.0f, 0.0f, 0.0f };
            cols.alignment = new int[]{ 1, 8, 3, 8 };
            int labelGap = 22;
            try {
                if (AbstractWidget.framework != null && AbstractWidget.framework.getScreenRes() == 0) {
                    labelGap = 12;
                }
            } catch (Throwable ignored) {}
            cols.gaps     = new int[]{ 0, 5, labelGap, 18, 0 };
            cols.hidemode = new int[]{ 2, 2, 2, 2 };
            cols.rightOptionsIconSpace = rightSpace;

            AxisConstraints rows = new AxisConstraints(1);
            rows.alignment = new int[]{ 5 };

            GridLayout gl = new GridLayout();
            gl.setColumnConstraints(cols);
            gl.setRowConstraints(rows);
            gl.setCellConstraints(
                new IGridLayoutHints[]{
                    new GridLayoutHints(1, 0),
                    new GridLayoutHints(2, 0),
                    new GridLayoutHints(3, 0)
                },
                new Object[]{ leftLabel, badge, checkbox }
            );
            LayoutContainerController.autoLayoutSetup(gl);
            item.setLayoutManager(gl);
            return true;
        } catch (Throwable t) {
            Log.w(TAG, "attachCheckboxRightBadge failed: " + t);
            return false;
        }
    }

    private static LabelController findFirstLabel(MenuItemController item) {
        int n = item.getChildrenSize();
        for (int i = 0; i < n; i++) {
            AbstractWidget w = item.getChild(i);
            if (w instanceof LabelController) {
                return (LabelController) w;
            }
        }
        return null;
    }

    private static CheckboxController findFirstCheckbox(MenuItemController item) {
        int n = item.getChildrenSize();
        for (int i = 0; i < n; i++) {
            AbstractWidget w = item.getChild(i);
            if (w instanceof CheckboxController) {
                return (CheckboxController) w;
            }
        }
        return null;
    }

    private static int extractRightOptionsIconSpace(MenuItemController item) {
        LayoutManager lm = item.getLayoutManager();
        if (lm instanceof GridLayout) {
            Object cc = ((GridLayout) lm).getColumnConstraints();
            if (cc instanceof MenuItemColumnsConstraints) {
                return ((MenuItemColumnsConstraints) cc).rightOptionsIconSpace;
            }
        }
        return 0;
    }

    private static void applyRightOptionsIconSpace(LayoutManager lm, int rightSpace) {
        if (rightSpace != 0 && lm instanceof GridLayout) {
            Object cc = ((GridLayout) lm).getColumnConstraints();
            if (cc instanceof MenuItemColumnsConstraints) {
                ((MenuItemColumnsConstraints) cc).rightOptionsIconSpace = rightSpace;
            }
        }
    }
}
