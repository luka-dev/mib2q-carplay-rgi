/*
 * Monochrome Audi EVO High audio format badge PNG helper (2.0, 5.1, Dolby Double-D).
 *
 * Uses static pure-white transparent RGBA PNGs installed alongside HMI images at:
 *   /mnt/app/eso/hmi/lsd/images/carplay_badge_20.png    (38x22, optical 34x18 Audi-style 2.0 badge)
 *   /mnt/app/eso/hmi/lsd/images/carplay_badge_51.png    (38x22, optical 34x18 Audi-style 5.1 badge)
 *   /mnt/app/eso/hmi/lsd/images/carplay_dolby_atmos.png (30x22, optical 26x18 Dolby Double-D mark)
 * displayed in:
 *   - Sound Processing -> CarPlay 2.0 / CarPlay 5.1 / CarPlay 5.1.2 menu rows (left badge column)
 *   - CarPlay Settings -> Spatial Audio menu row (external_512 amp, right badge next to checkbox)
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

    public static final String ICON_PATH_2_0   = "/mnt/app/eso/hmi/lsd/images/carplay_badge_20.png";
    public static final String ICON_PATH_5_1   = "/mnt/app/eso/hmi/lsd/images/carplay_badge_51.png";
    public static final String ICON_PATH_5_1_2 = "/mnt/app/eso/hmi/lsd/images/carplay_dolby_atmos.png";
    public static final String ICON_PATH       = ICON_PATH_5_1_2;

    public static final int ICON_WIDTH       = 30;
    public static final int BADGE_WIDTH      = 38;
    public static final int ICON_HEIGHT      = 22;
    public static final int MENU_LEFT_SLOT_W = 38;

    private static final int[] PLAIN_BITMAPS = new int[]{ -1, -1, -1, -1 };

    private static volatile String iconPathOverride20;
    private static volatile String iconPathOverride51;
    private static volatile String iconPathOverride512;
    private static volatile int missingLoggedMask;

    private DolbyAtmosIcon() {}

    /** Override static Dolby PNG path for host unit tests (null resets all format overrides). */
    public static void setIconPathForTest(String path) {
        if (path == null) {
            iconPathOverride20 = null;
            iconPathOverride51 = null;
            iconPathOverride512 = null;
            missingLoggedMask = 0;
        } else {
            iconPathOverride512 = path;
            missingLoggedMask &= ~(1 << SoundProcessingProfiles.FMT_5_1_2);
        }
    }

    /** Override a specific format badge PNG path for host unit tests (null resets that format). */
    public static void setIconPathForTest(int fmt, String path) {
        if (fmt == SoundProcessingProfiles.FMT_2_0) {
            iconPathOverride20 = path;
        } else if (fmt == SoundProcessingProfiles.FMT_5_1) {
            iconPathOverride51 = path;
        } else if (fmt == SoundProcessingProfiles.FMT_5_1_2) {
            iconPathOverride512 = path;
        } else {
            return;
        }
        missingLoggedMask &= ~(1 << fmt);
    }

    /** Override all 3 badge PNG paths to a directory for host unit tests (null resets all). */
    public static void setIconDirForTest(String dir) {
        if (dir == null) {
            setIconPathForTest((String) null);
            return;
        }
        File d = new File(dir);
        iconPathOverride20 = new File(d, "carplay_badge_20.png").getPath();
        iconPathOverride51 = new File(d, "carplay_badge_51.png").getPath();
        iconPathOverride512 = new File(d, "carplay_dolby_atmos.png").getPath();
        missingLoggedMask = 0;
    }

    public static String getIconPath() {
        return getIconPath(SoundProcessingProfiles.FMT_5_1_2);
    }

    public static String getIconPath(int fmt) {
        String path;
        if (fmt == SoundProcessingProfiles.FMT_2_0) {
            path = (iconPathOverride20 != null) ? iconPathOverride20 : ICON_PATH_2_0;
        } else if (fmt == SoundProcessingProfiles.FMT_5_1) {
            path = (iconPathOverride51 != null) ? iconPathOverride51 : ICON_PATH_5_1;
        } else if (fmt == SoundProcessingProfiles.FMT_5_1_2) {
            path = (iconPathOverride512 != null) ? iconPathOverride512 : ICON_PATH_5_1_2;
        } else {
            return null;
        }
        int bit = 1 << fmt;
        try {
            if (new File(path).isFile()) {
                return path;
            }
            if ((missingLoggedMask & bit) == 0) {
                missingLoggedMask |= bit;
                Log.w(TAG, "icon missing: " + path);
            }
        } catch (Throwable t) {
            if ((missingLoggedMask & bit) == 0) {
                missingLoggedMask |= bit;
                Log.w(TAG, "icon check failed for " + path + ": " + t);
            }
        }
        return null;
    }

    public static boolean hasIconForFormat(int fmt) {
        return getIconPath(fmt) != null;
    }

    public static int getIconWidth(int fmt) {
        return (fmt == SoundProcessingProfiles.FMT_5_1_2) ? ICON_WIDTH : BADGE_WIDTH;
    }

    /** Pick preferredFmt if its PNG exists, else any available format badge PNG, else FMT_NONE. */
    public static int findAnyAvailableFormat(int preferredFmt) {
        if (hasIconForFormat(preferredFmt)) return preferredFmt;
        if (hasIconForFormat(SoundProcessingProfiles.FMT_5_1_2)) return SoundProcessingProfiles.FMT_5_1_2;
        if (hasIconForFormat(SoundProcessingProfiles.FMT_5_1)) return SoundProcessingProfiles.FMT_5_1;
        if (hasIconForFormat(SoundProcessingProfiles.FMT_2_0)) return SoundProcessingProfiles.FMT_2_0;
        return SoundProcessingProfiles.FMT_NONE;
    }

    /** Create an Audi IconController bound to the Dolby Double-D PNG (menu or header). */
    public static IconController createBadgeIcon(boolean menuStateTint) {
        return createBadgeIcon(SoundProcessingProfiles.FMT_5_1_2, menuStateTint);
    }

    /** Create an Audi IconController bound to the given audio format badge PNG. */
    public static IconController createBadgeIcon(int fmt, boolean menuStateTint) {
        return createFormatIcon(fmt, getIconWidth(fmt), menuStateTint, menuStateTint ? 2 : 1);
    }

    /** Create an Audi IconController bound to the Dolby Double-D PNG for the collapsed bottom bar. */
    public static IconController createBarIcon() {
        return createBarIcon(SoundProcessingProfiles.FMT_5_1_2);
    }

    /** Create an Audi IconController bound to the given format badge PNG for the collapsed bottom bar. */
    public static IconController createBarIcon(int fmt) {
        return createFormatIcon(fmt, getIconWidth(fmt), false, 1);
    }

    /** Update an existing IconController in place to display another format's badge PNG. */
    public static void applyFormatToIcon(IconController ic, int fmt, String path) {
        if (ic == null || path == null) return;
        ic.setPreferredWidth(getIconWidth(fmt));
        ic.setPreferredHeight(ICON_HEIGHT);
        ic.setModel(new HMIResourceLocator(-1, path));
        ic.updateContent();
    }

    private static IconController createFormatIcon(int fmt, int slotW,
                                                   boolean menuStateTint, int alignH) {
        String path = getIconPath(fmt);
        if (path == null) return null;
        return buildIcon(path, slotW, ICON_HEIGHT, menuStateTint, alignH);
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
     * Attach a format badge icon (2.0, 5.1, or Dolby Double-D) into the leading left icon
     * column (col 0) of a TYPE_SUBMENU MenuItemController with a uniform 38px slot width
     * so sibling profile labels align cleanly on one vertical column, while preserving
     * MenuItemColumnsConstraints.rightOptionsIconSpace for Audi's '>' chevron.
     */
    public static boolean attachSubmenuLeftBadge(MenuItemController item, int fmt) {
        if (item == null) return false;
        try {
            LabelController leftLabel = findFirstLabel(item);
            if (leftLabel == null) return false;
            IconController badge = createFormatIcon(fmt, MENU_LEFT_SLOT_W, true, 1);
            if (badge == null) return false;
            badge.setEnabled(item.isEnabled());

            int rightSpace = extractRightOptionsIconSpace(item);
            item.add(badge);
            LayoutManager lm = MenuItemBuilder.createMenuItemLayout(badge, leftLabel, null, null);
            applyRightOptionsIconSpace(lm, rightSpace);
            int leftGap = 12;
            try {
                if (AbstractWidget.framework != null && AbstractWidget.framework.getScreenRes() == 0) {
                    leftGap = 10;
                }
            } catch (Throwable ignored) {}
            if (lm instanceof GridLayout) {
                Object cc = ((GridLayout) lm).getColumnConstraints();
                if (cc instanceof MenuItemColumnsConstraints) {
                    MenuItemColumnsConstraints mc = (MenuItemColumnsConstraints) cc;
                    if (mc.gaps != null && mc.gaps.length > 1) {
                        mc.gaps[1] = leftGap;
                    }
                }
            }
            item.setLayoutManager(lm);
            return true;
        } catch (Throwable t) {
            Log.w(TAG, "attachSubmenuLeftBadge failed: " + t);
            return false;
        }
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
