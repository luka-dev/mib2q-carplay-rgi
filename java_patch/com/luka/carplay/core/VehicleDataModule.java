/*
 * VehicleDataModule -- reads vehicle data the HMI already receives over DSI and hands a
 * snapshot to hook/vehicle (bus CMD_VEHICLE) five times a second while CarPlay is up.
 *
 *   speed           DSICarVehicleStates DynamicVehicleInfoHighFrequent (CAN wheel speed;
 *                   realVehicleSpeed preferred over the displayed vehicleSpeed)
 *   reverse gear    DSIGeneralVehicleStates updateReverseGear
 *   parking brake   DSIGeneralVehicleStates updateParkingBrake (GEAR_PARK fallback at standstill)
 *   standstill      DSIGeneralVehicleStates updateVehicleStandstill (speed 0 while the car
 *                   stands, in case the speed stream only reports changes)
 *   fuel warning    DSIGeneralVehicleStates updateTankInfo
 *   range           DSICarKombi updateBCTotalCurrentRange, else updateBCCurrentRange1
 *   outside temp    DSICarKombi updateBCOutsideTemperature
 *
 * The hook turns speed and gear into $PASCD sentences when the phone asks for them, and
 * range / temperature / warning into VehicleStatusUpdate.  Whether either is sent is the
 * hook's decision (carplay_startup.sh IAP2_VEHICLE_*); this module only reports.  A value
 * is sent as valid only while DSI says so and, for speed, while it is fresher than 1 s.
 * Each DSI is optional: what is missing on a car is logged once and left out.
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
package com.luka.carplay.core;

import com.luka.carplay.bus.CarplayBus;
import com.luka.carplay.connectivity.CarPlaySettingsUi;
import com.luka.carplay.framework.Log;
import com.luka.carplay.rgd.RouteGuidance;

import java.io.File;
import java.io.FileOutputStream;
import org.dsi.ifc.base.DSIListener;
import org.dsi.ifc.carkombi.BCShortTermGeneralData;
import org.dsi.ifc.carkombi.BCTankLevel;
import org.dsi.ifc.carkombi.DSICarKombi;
import org.dsi.ifc.carkombi.DSICarKombiListener;
import org.dsi.ifc.cartimeunitslanguage.ClockDate;
import org.dsi.ifc.cartimeunitslanguage.ClockDayLightSavingData;
import org.dsi.ifc.cartimeunitslanguage.ClockGPSSyncData;
import org.dsi.ifc.cartimeunitslanguage.ClockSources;
import org.dsi.ifc.cartimeunitslanguage.ClockTime;
import org.dsi.ifc.cartimeunitslanguage.ClockViewOptions;
import org.dsi.ifc.cartimeunitslanguage.DSICarTimeUnitsLanguage;
import org.dsi.ifc.cartimeunitslanguage.DSICarTimeUnitsLanguageListener;
import org.dsi.ifc.cartimeunitslanguage.UTCOffset;
import org.dsi.ifc.cartimeunitslanguage.UnitmasterViewOptions;
import org.dsi.ifc.carvehiclestates.DSICarVehicleStates;
import org.dsi.ifc.carvehiclestates.DSICarVehicleStatesListener;
import org.dsi.ifc.carvehiclestates.DynamicVehicleInfoHighFrequent;
import org.dsi.ifc.carvehiclestates.DynamicVehicleInfoHighFrequentViewOptions;
import org.dsi.ifc.carvehiclestates.DynamicVehicleInfoMidFrequent;
import org.dsi.ifc.carvehiclestates.DynamicVehicleInfoMidFrequentViewOptions;
import org.dsi.ifc.carvehiclestates.DynamicVehicleInfoSCR;
import org.dsi.ifc.carvehiclestates.KeyData;
import org.dsi.ifc.carvehiclestates.OilLevelData;
import org.dsi.ifc.carvehiclestates.SemiStaticDataViewOptions;
import org.dsi.ifc.carvehiclestates.SemiStaticVehicleData;
import org.dsi.ifc.carvehiclestates.VehicleInfoViewOptions;
import org.dsi.ifc.generalvehiclestates.DSIGeneralVehicleStates;
import org.dsi.ifc.generalvehiclestates.DSIGeneralVehicleStatesListener;
import org.dsi.ifc.generalvehiclestates.TankInfo;
import org.dsi.ifc.global.CarBCCurrentRange;
import org.dsi.ifc.global.CarBCConsumption;
import org.dsi.ifc.global.CarBCDistance;
import org.dsi.ifc.global.CarBCSpeed;
import org.dsi.ifc.global.CarBCTemperature;
import org.dsi.ifc.global.CarConstants;
import org.dsi.ifc.global.CarViewOption;
import org.osgi.framework.ServiceRegistration;

public final class VehicleDataModule implements Module {
    private static final String TAG = "Vehicle";

    private static final int DSI_INSTANCE = 0;
    private static final int ATTR_VALID = 1;
    private static final int BC_VALID = 1;                  /* CarConstants.BCVALUESTATE_VALID */
    private static final int UNIT_IMPERIAL = 1;             /* MPH, MI, F */
    private static final long PERIOD_MS = 200L;
    private static final long SPEED_FRESH_MS = 1000L;
    private static final long CARD_SPEED_FRESH_MS = 3000L;
    private static final String CARD_PATH = "/tmp/carplay_vehicle_card";
    private static final int CARD_UNAVAILABLE = -9999999;
    /* Stored and wire field IDs, mirrored in vehicle_card.h. IDs 2..4 and 12 are reserved. */
    public static final int CARD_OFF = 0, CARD_GEAR = 1,
        CARD_TRIP = 5, CARD_ODOMETER = 6, CARD_RANGE = 7, CARD_SPEED = 8,
        CARD_FUEL = 9, CARD_LONG_CONSUMPTION = 10, CARD_SHORT_CONSUMPTION = 11;
    /* Internal MMI unit selections (converted to display units for the card). */
    private static final int VOL_LITRE = 0, VOL_GAL_UK = 1, VOL_GAL_US = 2;
    private static final int MAX_CONSUMPTION_TENTHS = 9999; /* mirrored in vehicle_card.h */
    private static final double KM_PER_MILE = 1.609344;
    private static final double LITRES_PER_GAL_UK = 4.54609;
    private static final double LITRES_PER_GAL_US = 3.785411784;

    /* CarConstants / stock attribute ids. */
    private static final int ATTR_BCCURRENTRANGE1 = 8, ATTR_BCOUTSIDETEMPERATURE = 65,
                             ATTR_BCTOTALCURRENTRANGE = 69;
    private static final int ATTR_TANKINFO = 4, ATTR_REVERSEGEAR = 20, ATTR_VEHICLESTANDSTILL = 22,
                             ATTR_PARKINGBRAKE = 28, ATTR_AUTOMATICGEARSHIFTTRANSMODE = 32;
    private static final int ATTR_DYNAMICVEHICLEINFOHIGHFREQUENT = 14;

    /* hook/vehicle/vehicle_hook.h */
    static final int VALID_SPEED = 0x01, VALID_GEAR = 0x02, VALID_RANGE = 0x04,
                     VALID_TEMP = 0x08, VALID_WARNING = 0x10;
    static final int GEAR_DRIVE = 1, GEAR_REVERSE = 2, GEAR_NEUTRAL = 3, GEAR_PARK = 4;

    /* Latest DSI values, written by DSI threads, read by the sender. */
    private final Object state = new Object();
    private int speedCms = -1;
    private long speedAt;
    private int reverse = -1;                               /* -1 unknown, 0 no, 1 yes */
    private int transGear = -1;                             /* -1 unknown, else GEAR_* */
    private int parkingBrake = -1;                          /* -1 unknown, 0 off, 1 on */
    private boolean standstill;
    private int rangeKmTotal = -1, rangeKm1 = -1;
    private int tempDc = Integer.MIN_VALUE;
    private int fuelWarning = -1;
    private int tankLitres = -1;
    /* Keep source precision until encoding the selected display unit. */
    private double longTermConsumption = -1, shortTermConsumption = -1;
    private double tripKm = -1, odometerKm = -1;
    private int cardDistanceUnit, cardSpeedUnit, cardVolumeUnit;
    private int cardConsumptionUnit = CarConstants.CONSUMPTIONUNIT_LP100KM;
    private boolean cardDecimalComma;
    private boolean mmiDistanceKnown, mmiSpeedKnown, mmiConsumptionKnown;
    private boolean cardPublished, cardWriteFailed;

    /* Built in start(), never in the constructor: CarPlayApp creates every module in its static
     * initializer, and a class that fails to link there (2026-10-10: a stock adapter missing at
     * runtime) took the whole TerminalMode and Navi bundles down.  Here it only disables this
     * module. */
    private Binding kombi, general, dynamic, units;
    private FrameworkRef activeFw;
    private boolean linkFailureLogged;
    private volatile boolean tempLogged;

    private Thread sender;
    private volatile boolean running;

    public String name() { return "vehicle-data"; }

    public synchronized boolean start(FrameworkRef fw) {
        if (running) return true;
        if (fw == null || !fw.isReady() || fw.serviceManager() == null) return false;
        try {
            if (kombi == null) {
                kombi = new Binding("DSICarKombi", DSICarKombi.class, DSICarKombiListener.class,
                    new KombiListener(),
                    new int[] { ATTR_BCCURRENTRANGE1, ATTR_BCOUTSIDETEMPERATURE, ATTR_BCTOTALCURRENTRANGE,
                        DSICarKombi.ATTR_BCLONGTERMAVERAGECONSUMPTION1,
                        DSICarKombi.ATTR_BCSHORTTERMAVERAGECONSUMPTION1, DSICarKombi.ATTR_BCTANKLEVEL1,
                        DSICarKombi.ATTR_BCSHORTTERMGENERAL, DSICarKombi.ATTR_BCTOTALDISTANCE });
                general = new Binding("DSIGeneralVehicleStates", DSIGeneralVehicleStates.class,
                    DSIGeneralVehicleStatesListener.class, new GeneralListener(),
                    new int[] { ATTR_TANKINFO, ATTR_REVERSEGEAR, ATTR_VEHICLESTANDSTILL,
                                ATTR_PARKINGBRAKE, ATTR_AUTOMATICGEARSHIFTTRANSMODE });
                dynamic = new Binding("DSICarVehicleStates", DSICarVehicleStates.class,
                    DSICarVehicleStatesListener.class, new DynamicListener(),
                    new int[] { ATTR_DYNAMICVEHICLEINFOHIGHFREQUENT });
                try {
                    units = new Binding("DSICarTimeUnitsLanguage", DSICarTimeUnitsLanguage.class,
                        DSICarTimeUnitsLanguageListener.class, new UnitsListener(),
                        new int[] { DSICarTimeUnitsLanguage.ATTR_MENULANGUAGE,
                                    DSICarTimeUnitsLanguage.ATTR_DISTANCEUNIT,
                                    DSICarTimeUnitsLanguage.ATTR_SPEEDUNIT,
                                    DSICarTimeUnitsLanguage.ATTR_VOLUMEUNIT,
                                    DSICarTimeUnitsLanguage.ATTR_CONSUMPTIONPETROLUNIT });
                } catch (LinkageError e) {
                    Log.w(TAG, "MMI units unavailable: " + e);
                }
            }
        } catch (Throwable t) {
            kombi = general = dynamic = units = null;
            if (!linkFailureLogged) { linkFailureLogged = true; Log.w(TAG, "vehicle data disabled: " + t); }
            return true;                                    /* never block the modules before it */
        }
        int bound = 0;
        if (kombi.bind(fw)) bound++;
        if (general.bind(fw)) bound++;
        if (dynamic.bind(fw)) bound++;
        if (bound == 0) return false;                       /* retried by CarPlayApp */
        if (units != null) units.bind(fw);
        activeFw = fw;
        running = true;
        sender = new Thread(new Runnable() {
            public void run() { sendLoop(); }
        }, "carplay-vehicle");
        sender.setDaemon(true);
        sender.start();
        Log.i(TAG, "vehicle data: kombi=" + kombi.isBound() + " general=" + general.isBound()
            + " dynamic=" + dynamic.isBound() + " units=" + (units != null && units.isBound()));
        return true;
    }

    private synchronized void retryUnboundBindings() {
        if (!running || activeFw == null || !activeFw.isReady()) return;
        boolean newlyBound = false;
        if (kombi != null && !kombi.isBound() && kombi.bind(activeFw)) newlyBound = true;
        if (general != null && !general.isBound() && general.bind(activeFw)) newlyBound = true;
        if (dynamic != null && !dynamic.isBound() && dynamic.bind(activeFw)) newlyBound = true;
        if (units != null && !units.isBound() && units.bind(activeFw)) newlyBound = true;
        if (newlyBound) {
            Log.i(TAG, "vehicle data late bind: kombi=" + (kombi != null && kombi.isBound())
                + " general=" + (general != null && general.isBound())
                + " dynamic=" + (dynamic != null && dynamic.isBound())
                + " units=" + (units != null && units.isBound()));
        }
    }

    private synchronized boolean allBound() {
        return kombi != null && kombi.isBound()
            && general != null && general.isBound()
            && dynamic != null && dynamic.isBound()
            && (units == null || units.isBound());
    }

    public synchronized void stop() {
        running = false;
        activeFw = null;
        Thread t = sender;
        sender = null;
        if (t != null) t.interrupt();
        clearVehicleCard();
        CarPlaySettingsUi.showVehicleCardAvoidance(-1);
        if (kombi != null) kombi.release();
        if (general != null) general.release();
        if (dynamic != null) dynamic.release();
        if (units != null) units.release();
        synchronized (state) {
            speedCms = -1; reverse = -1; transGear = -1; parkingBrake = -1; standstill = false;
            rangeKmTotal = -1; rangeKm1 = -1;
            tempDc = Integer.MIN_VALUE; fuelWarning = -1;
            longTermConsumption = shortTermConsumption = -1;
            tankLitres = -1;
            tripKm = odometerKm = -1;
            cardDistanceUnit = 0; cardSpeedUnit = 0; cardVolumeUnit = VOL_LITRE;
            cardConsumptionUnit = CarConstants.CONSUMPTIONUNIT_LP100KM;
            cardDecimalComma = false;
            mmiDistanceKnown = false; mmiSpeedKnown = false; mmiConsumptionKnown = false;
        }
    }

    boolean moving() {
        synchronized (state) {
            long age = System.currentTimeMillis() - speedAt;
            return running && speedCms >= 84 && age >= 0 && age <= SPEED_FRESH_MS;
        }
    }

    private void sendLoop() {
        int loggedValid = -1;
        long nextLog = 0;
        int ticks = 0;
        while (running) {
            try { Thread.sleep(PERIOD_MS); }
            catch (InterruptedException e) { return; }
            if (!running) return;
            ticks++;
            /* Retry unbound Car DSI services every 2 s for the first 60 s, then every 30 s
             * (PERIOD_MS = 200 ms), using a monotonic tick counter immune to wall-clock jumps. */
            if (!allBound() && ((ticks <= 300 && (ticks % 10) == 0) || (ticks > 300 && (ticks % 150) == 0))) {
                try { retryUnboundBindings(); } catch (Throwable ignored) { }
            }
            long now = System.currentTimeMillis();
            byte[] p = snapshot(now);
            /* Log what is valid when that changes, else once a minute (speed cm/s, range km, 0.1 C). */
            if (p[1] != loggedValid || now >= nextLog) {
                loggedValid = p[1];
                nextLog = now + 60000L;
                Log.i(TAG, "snapshot valid=0x" + Integer.toHexString(p[1] & 0xFF)
                    + " speed=" + ((p[2] & 0xFF) | (p[3] & 0xFF) << 8) + " gear=" + p[4]
                    + " range=" + ((p[5] & 0xFF) | (p[6] & 0xFF) << 8)
                    + " temp=" + (short)((p[7] & 0xFF) | (p[8] & 0xFF) << 8) + " warn=" + p[9]);
            }
            CarplayBus bus = CarplayBus.getInstance();
            if (bus.isConnected()) bus.sendBinary(CarplayBus.CMD_VEHICLE, p);
            publishVehicleCard(now);
        }
    }

    /* The renderer polls this RAM snapshot. Serialize with stop() so a
     * sender from an ended session cannot publish into its replacement. */
    private synchronized void publishVehicleCard(long now) {
        if (Thread.currentThread() != sender) return;
        int preferred = CarPlaySettingsUi.getVehicleCardPosition();
        int position = vehicleCardPosition(preferred);
        int top = CarPlaySettingsUi.getVehicleCardTop();
        int bottom = CarPlaySettingsUi.getVehicleCardBottom();
        boolean smallScreen = CarPlaySettingsUi.isVehicleCardSmallScreenEnabled();
        boolean hasRows = top != CARD_OFF || bottom != CARD_OFF;
        boolean avoiding = hasRows && preferred != position && (position != 0 || smallScreen);
        CarPlaySettingsUi.showVehicleCardAvoidance(avoiding ? position : -1);
        if (position == 0 || !hasRows) {
            clearVehicleCard();
            return;
        }
        String record = vehicleCardRecord(now, position, smallScreen, top, bottom);
        try {
            // The unit's /tmp is /dev/shmem and does not implement rename().
            // The reader ignores partial records until the trailing newline is present.
            FileOutputStream out = new FileOutputStream(CARD_PATH);
            try {
                out.write(record.getBytes("US-ASCII"));
            } finally { out.close(); }
            if (!cardPublished) Log.i(TAG, "cockpit vehicle data snapshot published");
            cardPublished = true;
            cardWriteFailed = false;
        } catch (Exception e) {
            if (!cardWriteFailed) Log.w(TAG, "cockpit vehicle data: " + e);
            cardWriteFailed = true;
        }
    }

    static int vehicleCardPosition(int preferred) {
        if (preferred == 0 || !RouteGuidance.hasActiveMapRoute()) return preferred;
        // Match the Maps scene selection in alt_cluster_url_for_mode.
        if (CarPlaySettingsUi.getAltUrlMode() == CarPlaySettingsUi.ALT_URL_MAP_WHEN_RGI
                && CarPlaySettingsUi.isRgiEnabled() && AltScreenModule.isRouteInfoActive()) {
            return preferred;
        }
        // Compact zones force centered navigation cards and have no separate bottom slot.
        if (AltScreenModule.isSmallScreenViewArea()) return 0;

        return CarPlaySettingsUi.vehicleCardPositionAvoidingMapCards(preferred);
    }

    String vehicleCardRecord(long now, int position, boolean smallScreen, int top, int bottom) {
        synchronized (state) {
            int flags = (smallScreen ? 1 : 0) | (cardDecimalComma ? 2 : 0);
            return "4 " + now + " " + position + " " + flags
                + " " + top + " " + cardUnit(top) + " " + cardValue(top, now)
                + " " + bottom + " " + cardUnit(bottom) + " " + cardValue(bottom, now) + "\n";
        }
    }

    // Caller holds state. Wire unit code per field, mirrored in vehicle_card.h.
    private int cardUnit(int field) {
        switch (field) {
            case CARD_TRIP:
            case CARD_ODOMETER:
            case CARD_RANGE: return cardDistanceUnit;
            case CARD_SPEED: return cardSpeedUnit;
            case CARD_FUEL: return cardVolumeUnit == VOL_LITRE ? 0 : 1;
            case CARD_LONG_CONSUMPTION:
            case CARD_SHORT_CONSUMPTION:
                if (cardConsumptionUnit == CarConstants.CONSUMPTIONUNIT_KMPL) return 1;
                if (cardConsumptionUnit == CarConstants.CONSUMPTIONUNIT_MPG_UK
                    || cardConsumptionUnit == CarConstants.CONSUMPTIONUNIT_MPG_US) return 2;
                return 0;
            default: return 0;
        }
    }

    private static int formatDistance(double valueKm, int unit, int scale) {
        double distance = unit == UNIT_IMPERIAL ? valueKm / KM_PER_MILE : valueKm;
        return roundCardValue(distance * scale, 9999999);
    }

    private static double litresPerVolumeUnit(int volumeUnit) {
        if (volumeUnit == VOL_GAL_UK) return LITRES_PER_GAL_UK;
        if (volumeUnit == VOL_GAL_US) return LITRES_PER_GAL_US;
        return 1.0;
    }

    private static int roundCardValue(double value, int max) {
        if (!(value >= 0)) return CARD_UNAVAILABLE;
        long rounded = Math.round(value);
        return rounded <= max ? (int)rounded : CARD_UNAVAILABLE;
    }

    private static int formatFuel(double litres, boolean estimate, int volumeUnit) {
        int scale = volumeUnit == VOL_LITRE ? 1 : 10;
        int value = roundCardValue(litres * scale / litresPerVolumeUnit(volumeUnit), 999);
        return estimate && value != CARD_UNAVAILABLE ? -2 - value : value;
    }

    /* Reciprocal conversions are their own inverse, so use the same factors in both directions. */
    private static double convertConsumption(double value, int unit) {
        if (!(value >= 0) || Double.isInfinite(value)) return -1;
        if (unit == CarConstants.CONSUMPTIONUNIT_LP100KM) return value;
        if (value == 0) return -1;
        switch (unit) {
            case CarConstants.CONSUMPTIONUNIT_KMPL: return 100.0 / value;
            case CarConstants.CONSUMPTIONUNIT_MPG_UK: return 100.0 * LITRES_PER_GAL_UK / KM_PER_MILE / value;
            case CarConstants.CONSUMPTIONUNIT_MPG_US: return 100.0 * LITRES_PER_GAL_US / KM_PER_MILE / value;
            default: return -1;
        }
    }

    private int formatConsumption(double litresPer100Km) {
        // Match the stock MMI formatter's float scaling at the rounding boundary.
        float value = (float)convertConsumption(litresPer100Km, cardConsumptionUnit);
        return roundCardValue(value * 10.0f, MAX_CONSUMPTION_TENTHS);
    }

    // Caller holds state. Each row uses the source and current MMI display unit of its selected field.
    private int cardValue(int field, long now) {
        switch (field) {
            case CARD_GEAR: return reverse == 1 ? GEAR_REVERSE : (transGear > 0 ? transGear : CARD_UNAVAILABLE);
            case CARD_TRIP: return formatDistance(tripKm, cardDistanceUnit, 10);
            case CARD_ODOMETER: return formatDistance(odometerKm, cardDistanceUnit, 1);
            case CARD_RANGE:
                return formatDistance(rangeKmTotal >= 0 ? rangeKmTotal : rangeKm1, cardDistanceUnit, 1);
            case CARD_SPEED:
                if (speedCms >= 0 && now >= speedAt && now - speedAt <= CARD_SPEED_FRESH_MS) {
                    int speed = cardSpeedUnit == UNIT_IMPERIAL
                        ? (int)Math.round(speedCms * 0.036 / KM_PER_MILE)
                        : (speedCms * 36 + 500) / 1000;
                    if (speed <= 999) return speed;
                }
                return standstill ? 0 : CARD_UNAVAILABLE;
            case CARD_FUEL:
                if (tankLitres >= 0) return formatFuel(tankLitres, false, cardVolumeUnit);
                // Total range can include the electric range. Estimate from primary fuel range only.
                if (rangeKm1 >= 0 && longTermConsumption > 0) {
                    return formatFuel(rangeKm1 * longTermConsumption / 100.0, true, cardVolumeUnit);
                }
                return CARD_UNAVAILABLE;
            case CARD_LONG_CONSUMPTION: return formatConsumption(longTermConsumption);
            case CARD_SHORT_CONSUMPTION: return formatConsumption(shortTermConsumption);
            default: return CARD_UNAVAILABLE;
        }
    }

    private void clearVehicleCard() {
        if (!cardPublished) return;
        new File(CARD_PATH).delete();
        cardPublished = false;
    }

    private static double cardDistanceKm(CarBCDistance distance) {
        if (distance == null || distance.distanceValueState != BC_VALID ||
            (distance.distanceUnit != CarConstants.DISTANCEUNIT_KM && distance.distanceUnit != UNIT_IMPERIAL)) return -1;
        return distance.distanceValue * (distance.distanceUnit == UNIT_IMPERIAL ? KM_PER_MILE : 1);
    }

    /** CMD_VEHICLE payload (hook/framework/bus_protocol.h), little-endian, 14 bytes. */
    byte[] snapshot(long now) {
        int valid = 0, speed = 0, gear = 0, range = 0, temp = 0, warn = 0;
        synchronized (state) {
            if (speedCms >= 0 && now >= speedAt && now - speedAt <= SPEED_FRESH_MS) {
                valid |= VALID_SPEED; speed = speedCms;
            } else if (standstill) {
                valid |= VALID_SPEED;                           /* stands: 0 m/s is live data */
            }
            if (reverse == 1) { valid |= VALID_GEAR; gear = GEAR_REVERSE; }
            else if (transGear > 0) { valid |= VALID_GEAR; gear = transGear; }
            else {
                gear = resolveGear(reverse, parkingBrake, (valid & VALID_SPEED) != 0, speed);
                if (gear != 0) valid |= VALID_GEAR;
            }
            int r = rangeKmTotal >= 0 ? rangeKmTotal : rangeKm1;
            if (r >= 0) { valid |= VALID_RANGE; range = r; }
            if (tempDc != Integer.MIN_VALUE) { valid |= VALID_TEMP; temp = tempDc; }
            if (fuelWarning >= 0) { valid |= VALID_WARNING; warn = fuelWarning; }
        }
        return encode(valid, speed, gear, range, temp, warn, now);
    }

    /* Manual-transmission fallback used only when ATTR_AUTOMATICGEARSHIFTTRANSMODE
     * is unavailable (transGear <= 0): report GEAR_PARK strictly when the parking
     * brake is engaged AND a live/standstill speed reading confirms 0 cm/s. */
    static int resolveGear(int reverse, int parkingBrake, boolean speedValid, int speedCms) {
        if (reverse == 1) return GEAR_REVERSE;
        if (parkingBrake == 1 && speedValid && speedCms == 0) return GEAR_PARK;
        if (reverse == 0) return GEAR_DRIVE;
        return 0;
    }

    static byte[] encode(int valid, int speedCms, int gear, int rangeKm, int tempDc, int warn, long now) {
        byte[] p = new byte[14];
        p[0] = 1;
        p[1] = (byte)valid;
        p[2] = (byte)speedCms; p[3] = (byte)(speedCms >> 8);
        p[4] = (byte)gear;
        p[5] = (byte)rangeKm; p[6] = (byte)(rangeKm >> 8);
        p[7] = (byte)tempDc; p[8] = (byte)(tempDc >> 8);
        p[9] = (byte)warn;
        int ms = (int)now;
        p[10] = (byte)ms; p[11] = (byte)(ms >> 8); p[12] = (byte)(ms >> 16); p[13] = (byte)(ms >> 24);
        return p;
    }

    /* km/h or mph -> cm/s, clamped to the u16 field. */
    static int speedToCms(float value, int unit) {
        double kmh = unit == UNIT_IMPERIAL ? value * KM_PER_MILE : value;
        long cms = Math.round(kmh * 100000.0 / 3600.0);
        return cms < 0 ? 0 : (int)Math.min(cms, 65535L);
    }

    static int distanceToKm(double value, int unit) {
        double km = unit == UNIT_IMPERIAL ? value * KM_PER_MILE : value;
        long r = Math.round(km);
        return r < 0 ? 0 : (int)Math.min(r, 65535L);
    }

    static int tempToDc(float value, int unit) {
        double c = unit == UNIT_IMPERIAL ? (value - 32.0) * 5.0 / 9.0 : value;
        return (int)Math.round(c * 10.0);
    }

    /* ---------------- DSI bindings ---------------- */

    private static final class Binding {
        private final String label;
        private final Class service;
        private final Class listenerType;
        private final DSIListener listener;
        private final int[] attrs;
        private FrameworkRef.ServiceHandle handle;
        private ServiceRegistration registration;
        private boolean missLogged;

        Binding(String label, Class service, Class listenerType, DSIListener listener, int[] attrs) {
            this.label = label; this.service = service; this.listenerType = listenerType;
            this.listener = listener; this.attrs = attrs;
        }

        boolean isBound() { return handle != null; }

        boolean bind(FrameworkRef fw) {
            if (handle != null) return true;
            FrameworkRef.ServiceHandle h = fw.getServiceHandle(service);
            if (h == null || !service.isInstance(h.service())) {
                if (h != null) h.release();
                if (!missLogged) { missLogged = true; Log.i(TAG, label + " not available"); }
                return false;
            }
            ServiceRegistration reg = null;
            try {
                reg = fw.serviceManager().registerDSIListener(DSI_INSTANCE, listenerType.getName(), listener);
                invokeNotification(h.service(), true);
                handle = h;
                registration = reg;
                return true;
            } catch (Throwable t) {
                if (reg != null) { try { reg.unregister(); } catch (Throwable ignored) { } }
                h.release();
                Log.w(TAG, label + " bind failed: " + t);
                return false;
            }
        }

        void release() {
            FrameworkRef.ServiceHandle h = handle;
            ServiceRegistration reg = registration;
            handle = null;
            registration = null;
            if (h != null) {
                try { invokeNotification(h.service(), false); }
                catch (Throwable t) { Log.w(TAG, label + " clear notification failed: " + t); }
            }
            if (reg != null) { try { reg.unregister(); } catch (Throwable ignored) { } }
            if (h != null) h.release();
        }

        private void invokeNotification(Object s, boolean on) {
            org.dsi.ifc.base.DSIBase dsi = (org.dsi.ifc.base.DSIBase)s;
            if (on) dsi.setNotification(attrs, listener);
            else dsi.clearNotification(attrs, listener);
        }
    }

    /* ---------------- listeners ---------------- */

    private final class KombiListener extends KombiListenerBase {
        public void updateBCShortTermGeneral(BCShortTermGeneralData trip, int valid) {
            synchronized (state) {
                tripKm = valid == ATTR_VALID && trip != null ? cardDistanceKm(trip.distance) : -1;
                if (!mmiDistanceKnown && tripKm >= 0) cardDistanceUnit = trip.distance.distanceUnit;
            }
        }

        public void updateBCTotalDistance(CarBCDistance distance, int valid) {
            synchronized (state) {
                odometerKm = valid == ATTR_VALID ? cardDistanceKm(distance) : -1;
                if (!mmiDistanceKnown && odometerKm >= 0) cardDistanceUnit = distance.distanceUnit;
            }
        }

        private double readConsumption(CarBCConsumption c, int valid) {
            if (valid != ATTR_VALID || c == null || c.state != BC_VALID) return -1;
            double litresPer100Km = convertConsumption(c.consumptionValue, c.consumptionUnit);
            if (!mmiConsumptionKnown && litresPer100Km >= 0) cardConsumptionUnit = c.consumptionUnit;
            return litresPer100Km;
        }

        public void updateBCLongTermAverageConsumption1(CarBCConsumption c, int valid) {
            synchronized (state) { longTermConsumption = readConsumption(c, valid); }
        }

        public void updateBCShortTermAverageConsumption1(CarBCConsumption c, int valid) {
            synchronized (state) { shortTermConsumption = readConsumption(c, valid); }
        }

        public void updateBCTankLevel1(BCTankLevel t, int valid) {
            synchronized (state) {
                tankLitres = valid == ATTR_VALID && t != null && t.state == BC_VALID
                    && t.tankLevelValue >= 0 && t.tankLevelValue <= 999 ? t.tankLevelValue : -1;
            }
        }

        public void updateBCTotalCurrentRange(CarBCDistance d, int valid) {
            synchronized (state) {
                rangeKmTotal = valid == ATTR_VALID && d != null && d.distanceValueState == BC_VALID
                    ? distanceToKm(d.distanceValue, d.distanceUnit) : -1;
            }
        }

        public void updateBCCurrentRange1(CarBCCurrentRange r, int valid) {
            synchronized (state) {
                rangeKm1 = valid == ATTR_VALID && r != null && r.state == BC_VALID
                    ? distanceToKm(r.currentRangeValue, r.currentRangeUnit) : -1;
            }
        }

        /* Stock AbstractBCComponent trusts the DSI valid flag alone here: the kombi leaves
         * CarBCTemperature.state unset on this car (2026-10-10 log: no temperature with the
         * state check). */
        public void updateBCOutsideTemperature(CarBCTemperature t, int valid) {
            synchronized (state) {
                tempDc = valid == ATTR_VALID && t != null
                    ? tempToDc(t.temperatureValue, t.temperatureUnit) : Integer.MIN_VALUE;
            }
            if (!tempLogged) {
                tempLogged = true;
                Log.i(TAG, "outside temperature from DSI: valid=" + valid + " " + t);
            }
        }
    }

    private final class GeneralListener extends GeneralVehicleStatesListenerBase {
        public void updateReverseGear(boolean on, int valid) {
            synchronized (state) { reverse = valid == ATTR_VALID ? (on ? 1 : 0) : -1; }
        }

        public void updateParkingBrake(boolean on, int valid) {
            synchronized (state) { parkingBrake = valid == ATTR_VALID ? (on ? 1 : 0) : -1; }
        }

        public void updateVehicleStandstill(boolean on, int valid) {
            synchronized (state) { standstill = valid == ATTR_VALID && on; }
        }

        public void updateTankInfo(TankInfo t, int valid) {
            synchronized (state) { fuelWarning = valid == ATTR_VALID && t != null ? (t.fuelWarning ? 1 : 0) : -1; }
        }

        public void updateAutomaticGearShiftTransMode(int mode, int valid) {
            int g = -1;
            if (valid == ATTR_VALID) {
                if (mode == DSICarVehicleStates.GEARTRANSMISSIONMODE_POSITION_P) g = GEAR_PARK;
                else if (mode == DSICarVehicleStates.GEARTRANSMISSIONMODE_POSITION_R) g = GEAR_REVERSE;
                else if (mode == DSICarVehicleStates.GEARTRANSMISSIONMODE_POSITION_N) g = GEAR_NEUTRAL;
                else if (mode >= DSICarVehicleStates.GEARTRANSMISSIONMODE_POSITION_D
                        && mode <= DSICarVehicleStates.GEARTRANSMISSIONMODE_POSITION_OFFROAD) g = GEAR_DRIVE;
            }
            synchronized (state) { transGear = g; }
        }
    }

    private final class DynamicListener implements DSICarVehicleStatesListener {
        public void updateDynamicVehicleInfoHighFrequent(DynamicVehicleInfoHighFrequent d, int valid) {
            if (valid != ATTR_VALID || d == null) {
                synchronized (state) { speedCms = -1; }
                return;
            }
            CarBCSpeed s = d.realVehicleSpeed != null && d.realVehicleSpeed.speedValueState == BC_VALID
                ? d.realVehicleSpeed : d.vehicleSpeed;
            if (s == null || s.speedValueState != BC_VALID) {
                synchronized (state) { speedCms = -1; }
                return;
            }
            synchronized (state) {
                speedCms = speedToCms(s.speedValue, s.speedUnit);
                if (!mmiSpeedKnown) cardSpeedUnit = s.speedUnit == UNIT_IMPERIAL ? 1 : 0;
                speedAt = System.currentTimeMillis();
            }
        }

        public void asyncException(int errorCode, String errorString, int requestType) { }
        public void updateDynamicVehicleInfoHighFrequentViewOptions(DynamicVehicleInfoHighFrequentViewOptions o, int v) { }
        public void updateDynamicVehicleInfoMidFrequentViewOptions(DynamicVehicleInfoMidFrequentViewOptions o, int v) { }
        public void updateDynamicVehicleInfoMidFrequent(DynamicVehicleInfoMidFrequent d, int v) { }
        public void updateDynamicVehicleInfoSCR(DynamicVehicleInfoSCR d, int v) { }
        public void updateDrvSchoolSystem(boolean on, int v) { }
        public void updateKeyData(KeyData d, int v) { }
        public void updateKeyViewOption(CarViewOption o, int v) { }
        public void updateOilLevelData(OilLevelData d, int v) { }
        public void updateOilLevelViewOption(CarViewOption o, int v) { }
        public void updateVINData(String vin, int v) { }
        public void updateSemiStaticVehicleData(SemiStaticVehicleData d, int v) { }
        public void updateSemiStaticVehicleDataViewOptions(SemiStaticDataViewOptions o, int v) { }
        public void updateVINViewOption(CarViewOption o, int v) { }
        public void updateVehicleInfoViewOptions(VehicleInfoViewOptions o, int v) { }
    }

    static boolean usesCommaDecimal(int menuLanguage) {
        switch (menuLanguage) {
            case DSICarTimeUnitsLanguage.MENULANGUAGE_GERMAN:
            case DSICarTimeUnitsLanguage.MENULANGUAGE_FRENCH:
            case DSICarTimeUnitsLanguage.MENULANGUAGE_ITALIAN:
            case DSICarTimeUnitsLanguage.MENULANGUAGE_SPANISH:
            case DSICarTimeUnitsLanguage.MENULANGUAGE_PORTUGUESE:
            case DSICarTimeUnitsLanguage.MENULANGUAGE_POLISH:
            case DSICarTimeUnitsLanguage.MENULANGUAGE_CZECH:
            case DSICarTimeUnitsLanguage.MENULANGUAGE_HUNGARIAN:
            case DSICarTimeUnitsLanguage.MENULANGUAGE_DANISH:
            case DSICarTimeUnitsLanguage.MENULANGUAGE_SWEDISH:
            case DSICarTimeUnitsLanguage.MENULANGUAGE_FINNISH:
            case DSICarTimeUnitsLanguage.MENULANGUAGE_DUTCH:
            case DSICarTimeUnitsLanguage.MENULANGUAGE_RUSSIAN:
            case DSICarTimeUnitsLanguage.MENULANGUAGE_GREEK:
            case DSICarTimeUnitsLanguage.MENULANGUAGE_FRENCH_CANADIAN:
            case DSICarTimeUnitsLanguage.MENULANGUAGE_PORTUGUESE_US:
            case DSICarTimeUnitsLanguage.MENULANGUAGE_TURKISH:
            case DSICarTimeUnitsLanguage.MENULANGUAGE_PORTUGUESE_BRAZIL:
            case DSICarTimeUnitsLanguage.MENULANGUAGE_NORWEGIAN:
            case DSICarTimeUnitsLanguage.MENULANGUAGE_CROATIAN:
            case DSICarTimeUnitsLanguage.MENULANGUAGE_SERBIAN:
            case DSICarTimeUnitsLanguage.MENULANGUAGE_SLOVAK:
            case DSICarTimeUnitsLanguage.MENULANGUAGE_ROMANIAN:
            case DSICarTimeUnitsLanguage.MENULANGUAGE_INDONESIAN:
            case DSICarTimeUnitsLanguage.MENULANGUAGE_AZERBAIJANIAN:
            case DSICarTimeUnitsLanguage.MENULANGUAGE_BOSNIAN:
            case DSICarTimeUnitsLanguage.MENULANGUAGE_SLOWENIAN:
            case DSICarTimeUnitsLanguage.MENULANGUAGE_BULGARIAN:
            case DSICarTimeUnitsLanguage.MENULANGUAGE_LATVIAN:
            case DSICarTimeUnitsLanguage.MENULANGUAGE_ESTONIAN:
            case DSICarTimeUnitsLanguage.MENULANGUAGE_LITHUANIAN:
            case DSICarTimeUnitsLanguage.MENULANGUAGE_UKRAINIAN:
                return true;
            default:
                return false;
        }
    }

    private final class UnitsListener implements DSICarTimeUnitsLanguageListener {
        public void updateMenuLanguage(int language, int valid) {
            if (valid != ATTR_VALID) return;
            synchronized (state) { cardDecimalComma = usesCommaDecimal(language); }
        }

        public void updateDistanceUnit(int unit, int valid) {
            if (valid != ATTR_VALID || (unit != CarConstants.DISTANCEUNIT_KM && unit != CarConstants.DISTANCEUNIT_MI)) return;
            synchronized (state) {
                cardDistanceUnit = unit == CarConstants.DISTANCEUNIT_MI ? 1 : 0;
                mmiDistanceKnown = true;
            }
        }

        public void updateSpeedUnit(int unit, int valid) {
            if (valid != ATTR_VALID || (unit != CarConstants.SPEEDUNIT_KMPH && unit != CarConstants.SPEEDUNIT_MPH)) return;
            synchronized (state) {
                cardSpeedUnit = unit == CarConstants.SPEEDUNIT_MPH ? 1 : 0;
                mmiSpeedKnown = true;
            }
        }

        public void updateVolumeUnit(int unit, int valid) {
            if (valid != ATTR_VALID || (unit != CarConstants.VOLUMEUNIT_LITER
                && unit != CarConstants.VOLUMEUNIT_GALLON_UK && unit != CarConstants.VOLUMEUNIT_GALLON_US)) return;
            synchronized (state) {
                if (unit == CarConstants.VOLUMEUNIT_GALLON_UK) cardVolumeUnit = VOL_GAL_UK;
                else if (unit == CarConstants.VOLUMEUNIT_GALLON_US) cardVolumeUnit = VOL_GAL_US;
                else cardVolumeUnit = VOL_LITRE;
            }
        }

        public void updateConsumptionPetrolUnit(int unit, int valid) {
            if (valid != ATTR_VALID || convertConsumption(1, unit) < 0) return;
            synchronized (state) {
                cardConsumptionUnit = unit;
                mmiConsumptionKnown = true;
            }
        }

        public void asyncException(int errorCode, String errorString, int requestType) { }
        public void updateUnitmasterViewOptions(UnitmasterViewOptions o, int v) { }
        public void updateTemperatureUnit(int u, int v) { }
        public void updatePressureUnit(int u, int v) { }
        public void updateConsumptionGasUnit(int u, int v) { }
        public void updateConsumptionElectricUnit(int u, int v) { }
        public void updateClockFormat(int u, int v) { }
        public void updateDateFormat(int u, int v) { }
        public void updateClockViewOptions(ClockViewOptions o, int v) { }
        public void updateClockDate(ClockDate d, int v) { }
        public void updateClockTime(ClockTime t, int v) { }
        public void updateClockSource(int u, int v) { }
        public void updateClockDayLightSaving(boolean b, int v) { }
        public void updateClockDayLightSavingData(ClockDayLightSavingData d, int v) { }
        public void updateClockTimeZoneOffset(float f, int v) { }
        public void updateClockTimeSourcesAvailable(ClockSources s, int v) { }
        public void updateClockGPSSyncData(ClockGPSSyncData d, int v) { }
        public void acknowledgeUmSetFactoryDefault(boolean b) { }
        public void updateUTCOffset(UTCOffset o, int v) { }
        public void updateSkin(int u, int v) { }
        public void updateWeightUnit(int u, int v) { }
    }
}
