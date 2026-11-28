/*
 * Native OEM transport icons (Wi-Fi / USB) in Connection Manager -> Audi Smartphone Interface.
 *
 * Stock ConnectivityScreenBag1$1 builds RS_SMARTPHONE_INTEGRATION_DEVICE (recordSet 4) rows with
 * an IconController in column 1 (right before the device name) bound to model column 5
 * (COLUMN_DEVICETYPE). Because CoMaDeviceSmartphone sets COLUMN_DEVICETYPE = 7 while stock
 * createCell(5) only maps indices 0..5, that 30x30 icon slot renders blank.
 *
 * This helper wraps cMMAIN's ListController item factory and data access in pure Java:
 *   - For recordSet 4 rows, replaces the leading IconController bitmap table with the global
 *     HMISystemEvoHigh 30x30 LA_88 OEM icons: 312 (Wi-Fi) and 936 (USB).
 *   - Maps column 5 for recordSet 4 rows from column 6 (COLUMN_KEY = TMDeviceID.toString()) to
 *     index 0 (Wi-Fi) or 1 (USB), leaving every other row type untouched.
 */
package com.luka.carplay.connectivity;

import com.luka.carplay.core.TransportDevicePolicy;
import com.luka.carplay.framework.Log;
import de.audi.atip.hmi.event.ModelUpdateEvent;
import de.audi.atip.hmi.model.IntegerListCell;
import de.audi.atip.hmi.model.ListCell;
import de.audi.atip.hmi.model.TextListCell;
import de.audi.atip.hmi.modelaccess.HMIModelGUI;
import de.audi.atip.hmi.view.Screen;
import de.esolutions.hmi.widgets.audi.base.AbstractScreenWidget;
import de.esolutions.hmi.widgets.audi.base.AbstractWidget;
import de.esolutions.hmi.widgets.audi.base.InitializationContext;
import de.esolutions.hmi.widgets.audi.base.widgets.AbstractWidgetController;
import de.esolutions.hmi.widgets.audi.evo.widgets.IconController;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.MenuItemIndex;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.MenuViewport;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.list.IListWidgetDataAccess;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.list.ListController;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.list.ListItemFactory;

public final class SmartphoneTransportIcons {
    private static final String TAG = "CarPlaySettings";

    public static final int SCREEN_CM_MAIN = 2500005;
    private static final int MODEL_COMA_LIST_US_EU = 2500435;
    private static final int MODEL_COMA_LIST_CN    = 2500193;

    static final int RS_SMARTPHONE_INTEGRATION_DEVICE = 4;
    static final int COL_RECORDSET = 0;
    static final int COL_DEVICETYPE = 5;
    static final int COL_KEY = 6;

    // Global HMISystemEvoHigh 30x30 LA_88 icons (verified on US MU1316 and CN MU1003)
    public static final int BITMAP_WIFI = 312;
    public static final int BITMAP_USB  = 936;

    public static final int ICON_WIFI = 0;
    public static final int ICON_USB  = 1;

    private static final IntegerListCell CELL_WIFI = IntegerListCell.create(ICON_WIFI);
    private static final IntegerListCell CELL_USB  = IntegerListCell.create(ICON_USB);

    private SmartphoneTransportIcons() {}

    /** Resolve icon bitmap index (ICON_WIFI or ICON_USB) from a CoMaRow COLUMN_KEY text, or -1 if unknown. */
    public static int resolveIconIndex(String key) {
        if (key == null || key.length() == 0) return -1;
        return TransportDevicePolicy.isWirelessDeviceKey(key) ? ICON_WIFI : ICON_USB;
    }

    /** Attach native Wi-Fi / USB icon wrappers to cMMAIN's Connection Manager ListController. */
    public static void install(Screen screen) {
        if (!(screen instanceof AbstractScreenWidget)) return;
        AbstractScreenWidget sw = (AbstractScreenWidget) screen;
        ListController listCtrl = null;
        Object mainArea = sw.getMainArea();
        if (mainArea instanceof AbstractWidget) {
            listCtrl = findListController((AbstractWidget) mainArea);
        }
        if (listCtrl == null) {
            listCtrl = findListController(sw);
        }
        if (listCtrl == null) {
            Log.w(TAG, "cMMAIN ListController (model " + MODEL_COMA_LIST_US_EU + "/" + MODEL_COMA_LIST_CN + ") not found");
            return;
        }

        ListItemFactory origFactory = listCtrl.getItemFactory();
        IListWidgetDataAccess origAccess = listCtrl.getDataAccess();
        if (origFactory == null || origAccess == null) {
            Log.w(TAG, "cMMAIN ListController missing factory or dataAccess");
            return;
        }
        if (origFactory instanceof FactoryWrapper || origAccess instanceof DataAccessWrapper) {
            return;
        }

        listCtrl.setItemFactory(new FactoryWrapper(origFactory));
        listCtrl.setDataAccess(new DataAccessWrapper(origAccess));
        Log.i(TAG, "cMMAIN smartphone transport icons installed (wifi=" + BITMAP_WIFI + ", usb=" + BITMAP_USB + ")");
    }

    private static ListController findListController(AbstractWidget root) {
        if (root == null) return null;
        if (root instanceof ListController) {
            ListController lc = (ListController) root;
            int id = lc.getModelID();
            if (id == MODEL_COMA_LIST_US_EU || id == MODEL_COMA_LIST_CN) return lc;
        }
        if (!(root instanceof AbstractWidgetController)) return null;
        AbstractWidgetController ctrl = (AbstractWidgetController) root;
        int count = ctrl.getChildrenSize();
        for (int i = 0; i < count; i++) {
            ListController found = findListController(ctrl.getChild(i));
            if (found != null) return found;
        }
        return null;
    }

    private static IconController findIconForColumn(AbstractWidget root, int modelColumn) {
        if (root == null) return null;
        if (root instanceof IconController) {
            IconController ic = (IconController) root;
            if (ic.getModelColumn() == modelColumn) return ic;
        }
        if (!(root instanceof AbstractWidgetController)) return null;
        AbstractWidgetController ctrl = (AbstractWidgetController) root;
        int count = ctrl.getChildrenSize();
        for (int i = 0; i < count; i++) {
            IconController found = findIconForColumn(ctrl.getChild(i), modelColumn);
            if (found != null) return found;
        }
        return null;
    }

    private static boolean isSmartphoneRow(IListWidgetDataAccess access, Object row) {
        Object cell = access.getCell(row, COL_RECORDSET);
        if (cell instanceof IntegerListCell) {
            return ((IntegerListCell) cell).getValue() == RS_SMARTPHONE_INTEGRATION_DEVICE;
        }
        if (cell instanceof Integer) {
            return ((Integer) cell).intValue() == RS_SMARTPHONE_INTEGRATION_DEVICE;
        }
        return false;
    }

    private static String extractText(Object cell) {
        if (cell instanceof TextListCell) return ((TextListCell) cell).getText();
        if (cell instanceof String) return (String) cell;
        return null;
    }

    private static final class FactoryWrapper implements ListItemFactory {
        private final ListItemFactory orig;

        FactoryWrapper(ListItemFactory orig) {
            this.orig = orig;
        }

        public AbstractWidgetController createListItem(int recordSet, ListCell[] cells) {
            AbstractWidgetController item = this.orig.createListItem(recordSet, cells);
            if (recordSet == RS_SMARTPHONE_INTEGRATION_DEVICE && item != null) {
                try {
                    IconController icon = findIconForColumn(item, COL_DEVICETYPE);
                    if (icon != null) {
                        icon.setBitmaps(new int[]{ BITMAP_WIFI, BITMAP_USB });
                    }
                } catch (Throwable t) {
                    Log.w(TAG, "smartphone icon bitmap patch failed: " + t);
                }
            }
            return item;
        }

        public AbstractWidgetController createListItemNoData() {
            return this.orig.createListItemNoData();
        }
    }

    private static final class DataAccessWrapper implements IListWidgetDataAccess {
        private final IListWidgetDataAccess orig;

        DataAccessWrapper(IListWidgetDataAccess orig) {
            this.orig = orig;
        }

        public void setModel(HMIModelGUI model) { this.orig.setModel(model); }
        public void setListWidgetIndex(int idx) { this.orig.setListWidgetIndex(idx); }
        public void setListWidgetVisible(boolean visible) { this.orig.setListWidgetVisible(visible); }
        public void connect(InitializationContext ctx) { this.orig.connect(ctx); }
        public void disconnect() { this.orig.disconnect(); }
        public int getLength() { return this.orig.getLength(); }
        public Object getRow(int idx) { return this.orig.getRow(idx); }

        public Object getCell(Object row, int col) {
            if (col == COL_DEVICETYPE && row != null) {
                try {
                    if (isSmartphoneRow(this.orig, row)) {
                        int idx = resolveIconIndex(extractText(this.orig.getCell(row, COL_KEY)));
                        if (idx == ICON_WIFI) return CELL_WIFI;
                        if (idx == ICON_USB)  return CELL_USB;
                    }
                } catch (Throwable t) {
                    // fall back to stock cell
                }
            }
            return this.orig.getCell(row, col);
        }

        public long getRowId(Object row) { return this.orig.getRowId(row); }
        public int getItemIndexForUniqueID(long id) { return this.orig.getItemIndexForUniqueID(id); }
        public Long getUniqueIDForItemIndex(int idx) { return this.orig.getUniqueIDForItemIndex(idx); }
        public int getSelectedIndex() { return this.orig.getSelectedIndex(); }
        public void itemSelected(long id, int idx) { this.orig.itemSelected(id, idx); }
        public void itemReleased(long id, int idx) { this.orig.itemReleased(id, idx); }
        public void viewportChanged(MenuViewport vp) { this.orig.viewportChanged(vp); }
        public void rendered(MenuItemIndex first, MenuItemIndex last) { this.orig.rendered(first, last); }
        public void processModelUpdateEvent(ModelUpdateEvent ev) { this.orig.processModelUpdateEvent(ev); }
    }
}
