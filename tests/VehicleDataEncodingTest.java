/* CMD_VEHICLE bytes match hook/vehicle/vehicle_hook.c veh_parse_cmd (LE, 14 bytes), unit
 * conversions to cm/s, km and 0.1 degC, and the BAP battery buckets of GatedPhoneService. */
package com.luka.carplay.core;

import com.luka.carplay.bus.CarplayBus;
import com.luka.carplay.connectivity.CarPlaySettingsUi;
import com.luka.carplay.rgd.RouteGuidance;
import com.luka.carplay.telephony.GatedPhoneService;
import de.audi.atip.interapp.combi.bap.phone.data.CombiBAPhoneMobileBatteryLevel;
import org.dsi.ifc.carkombi.BCShortTermGeneralData;
import org.dsi.ifc.carkombi.DSICarKombiListener;
import org.dsi.ifc.global.CarBCConsumption;
import org.dsi.ifc.global.CarBCDistance;
import org.dsi.ifc.global.CarConstants;

public final class VehicleDataEncodingTest {
    private static void check(boolean ok, String what) {
        if (!ok) throw new AssertionError(what);
    }

    private static int level(int pct) {
        return GatedPhoneService.batteryLevel(pct).getMobileChargeLevel1().getChargeLevelPercent();
    }

    private static void set(Class<?> type, Object instance, String name, Object value) throws Exception {
        java.lang.reflect.Field field = type.getDeclaredField(name);
        field.setAccessible(true);
        field.set(instance, value);
    }

    private static void routeUpdate(RouteGuidance rg, String data) throws Exception {
        byte[] payload = data.getBytes("UTF-8");
        rg.onFrame(CarplayBus.EVT_RGD_UPDATE, 0, payload, payload.length);
    }

    private static void checkNavigationAvoidance() throws Exception {
        RouteGuidance rg = new RouteGuidance();
        Class<?> settings = CarPlaySettingsUi.class;
        Class<?> alt = AltScreenModule.class;
        set(RouteGuidance.class, null, "activeInstance", rg);
        set(RouteGuidance.class, rg, "running", true);
        set(settings, null, "currentRgiEnabled", 0);
        set(settings, null, "currentAltUrl", CarPlaySettingsUi.ALT_URL_CARDS_ALWAYS);
        set(settings, null, "currentAltLayout", CarPlaySettingsUi.ALT_LAYOUT_LEFT);
        check(VehicleDataModule.vehicleCardPosition(1) == 1, "idle uses preferred left");
        routeUpdate(rg, "source_supports_rg:n:1\nroute_state:n:1\nvisible_in_app:n:0\n");
        check(VehicleDataModule.vehicleCardPosition(1) == 3, "left map cards displace vehicle card to right even with RGI off");
        check(VehicleDataModule.vehicleCardPosition(3) == 3, "unoccupied position stays selected");
        check(VehicleDataModule.vehicleCardPosition(0) == 0, "avoidance cannot turn the card on");
        set(settings, null, "currentAltLayout", CarPlaySettingsUi.ALT_LAYOUT_RIGHT);
        check(VehicleDataModule.vehicleCardPosition(3) == 1, "right map cards displace vehicle card to left");
        set(settings, null, "currentAltLayout", CarPlaySettingsUi.ALT_LAYOUT_CENTER);
        check(VehicleDataModule.vehicleCardPosition(2) == 3, "center map cards free the center");
        set(alt, null, "desiredViewAreaMode", AltScreenModule.VIEWAREA_SMALLSCREEN);
        check(VehicleDataModule.vehicleCardPosition(1) == 0, "compact layout yields to navigation");
        set(settings, null, "currentAltUrl", CarPlaySettingsUi.ALT_URL_MAP_WHEN_RGI);
        check(VehicleDataModule.vehicleCardPosition(1) == 0, "hide when guiding still shows map cards with RGI off");
        set(settings, null, "currentRgiEnabled", 1);
        set(alt, null, "navActive", true);
        check(VehicleDataModule.vehicleCardPosition(1) == 1, "compact vehicle card returns when navigation cards are hidden");
        set(alt, null, "navActive", false);
        routeUpdate(rg, "route_state:n:0\n");
        check(VehicleDataModule.vehicleCardPosition(1) == 1, "route end restores preferred position");
        set(alt, null, "desiredViewAreaMode", AltScreenModule.VIEWAREA_FULLSCREEN);
        set(RouteGuidance.class, null, "activeInstance", null);
    }

    public static void main(String[] args) throws Exception {
        checkNavigationAvoidance();
        byte[] p = VehicleDataModule.encode(0x1F, 1389, VehicleDataModule.GEAR_REVERSE, 412, -6, 1, 0x01020304L);
        byte[] want = { 1, 0x1F, 0x6D, 0x05, 2, (byte)0x9C, 0x01, (byte)0xFA, (byte)0xFF, 1, 4, 3, 2, 1 };
        check(p.length == want.length, "length");
        for (int i = 0; i < want.length; i++) check(p[i] == want[i], "byte " + i);

        check(VehicleDataModule.speedToCms(50f, 0) == 1389, "50 km/h");
        check(VehicleDataModule.speedToCms(31.0686f, 1) == 1389, "31.07 mph");
        check(VehicleDataModule.speedToCms(3000f, 0) == 65535, "clamp");
        check(VehicleDataModule.distanceToKm(100.0, 1) == 161, "100 mi");
        check(VehicleDataModule.tempToDc(-0.6f, 0) == -6, "-0.6 C");
        check(VehicleDataModule.tempToDc(68f, 1) == 200, "68 F");

        check(VehicleDataModule.resolveGear(0, 1, true, 0) == VehicleDataModule.GEAR_PARK, "park brake at standstill");
        check(VehicleDataModule.resolveGear(-1, 1, false, 0) == 0, "park brake with invalid speed must not report park");
        check(VehicleDataModule.resolveGear(0, 1, false, 0) == VehicleDataModule.GEAR_DRIVE, "park brake with invalid speed falls back to drive");
        check(VehicleDataModule.resolveGear(0, 1, true, 500) == VehicleDataModule.GEAR_DRIVE, "moving ignores park brake");
        check(VehicleDataModule.resolveGear(1, 1, true, 0) == VehicleDataModule.GEAR_REVERSE, "reverse overrides park brake");
        check(VehicleDataModule.resolveGear(0, 0, true, 0) == VehicleDataModule.GEAR_DRIVE, "park brake released -> drive");
        check(VehicleDataModule.resolveGear(-1, 0, true, 0) == 0, "unknown reverse + brake off -> unknown");
        byte[] park = VehicleDataModule.encode(VehicleDataModule.VALID_SPEED | VehicleDataModule.VALID_GEAR,
            0, VehicleDataModule.GEAR_PARK, 0, 0, 0, 100L);
        check(park[4] == VehicleDataModule.GEAR_PARK, "encode GEAR_PARK");

        check(level(-1) == CombiBAPhoneMobileBatteryLevel.BATTERY_LEVEL_UNKNOWN_LEVEL_NOT_RECEIVED, "unknown");
        check(level(0) == 0 && level(19) == 19 && level(20) == 39 && level(59) == 59, "buckets low");
        check(level(60) == 79 && level(80) == 100 && level(100) == 100, "buckets high");
        check(GatedPhoneService.batteryLevel(15).getMobileChargeLevel1().isCritical(), "critical");
        check(!GatedPhoneService.batteryLevel(20).getMobileChargeLevel1().isCritical(), "not critical");

        // Clock jump backwards (now < speedAt) must not report stale speed, and invalid DSI clears speedCms.
        VehicleDataModule mod = new VehicleDataModule();
        java.lang.reflect.Constructor dCtor = Class.forName("com.luka.carplay.core.VehicleDataModule$DynamicListener")
            .getDeclaredConstructor(new Class[]{VehicleDataModule.class});
        dCtor.setAccessible(true);
        org.dsi.ifc.carvehiclestates.DSICarVehicleStatesListener dyn =
            (org.dsi.ifc.carvehiclestates.DSICarVehicleStatesListener) dCtor.newInstance(new Object[]{mod});
        org.dsi.ifc.carvehiclestates.DynamicVehicleInfoHighFrequent dInfo =
            new org.dsi.ifc.carvehiclestates.DynamicVehicleInfoHighFrequent();
        dInfo.realVehicleSpeed = new org.dsi.ifc.global.CarBCSpeed(1, 50f, 0);
        long t0 = System.currentTimeMillis();
        dyn.updateDynamicVehicleInfoHighFrequent(dInfo, 1);
        check((mod.snapshot(t0 + 100L)[1] & VehicleDataModule.VALID_SPEED) != 0, "fresh speed valid");
        java.lang.reflect.Field fuel = VehicleDataModule.class.getDeclaredField("tankLitres");
        fuel.setAccessible(true);
        fuel.setInt(mod, 31);
        long cardTime = t0 + 100L;
        check(mod.vehicleCardRecord(cardTime, 2, false, VehicleDataModule.CARD_FUEL, VehicleDataModule.CARD_SPEED)
            .equals("4 " + cardTime + " 2 0 9 0 31 8 0 50\n"), "fuel and speed follow the requested row order (metric, smallScreen off)");
        check(mod.vehicleCardRecord(cardTime, 2, true, VehicleDataModule.CARD_FUEL, VehicleDataModule.CARD_SPEED)
            .equals("4 " + cardTime + " 2 1 9 0 31 8 0 50\n"), "smallScreen flag is encoded in v4 record");

        // Live MMI unit and language updates via DSICarTimeUnitsLanguageListener.
        java.lang.reflect.Constructor kCtor = Class.forName("com.luka.carplay.core.VehicleDataModule$KombiListener")
            .getDeclaredConstructor(new Class[]{VehicleDataModule.class});
        kCtor.setAccessible(true);
        DSICarKombiListener kombi = (DSICarKombiListener) kCtor.newInstance(new Object[]{mod});
        kombi.updateBCLongTermAverageConsumption1(new CarBCConsumption(1, 10f, CarConstants.CONSUMPTIONUNIT_LP100KM), 1);
        kombi.updateBCTotalDistance(new CarBCDistance(1, 161, CarConstants.DISTANCEUNIT_KM), 1);
        java.lang.reflect.Constructor uCtor = Class.forName("com.luka.carplay.core.VehicleDataModule$UnitsListener")
            .getDeclaredConstructor(new Class[]{VehicleDataModule.class});
        uCtor.setAccessible(true);
        org.dsi.ifc.cartimeunitslanguage.DSICarTimeUnitsLanguageListener units =
            (org.dsi.ifc.cartimeunitslanguage.DSICarTimeUnitsLanguageListener) uCtor.newInstance(new Object[]{mod});
        units.updateVolumeUnit(org.dsi.ifc.global.CarConstants.VOLUMEUNIT_GALLON_US, 1);
        units.updateConsumptionPetrolUnit(org.dsi.ifc.global.CarConstants.CONSUMPTIONUNIT_KMPL, 1);
        units.updateDistanceUnit(org.dsi.ifc.global.CarConstants.DISTANCEUNIT_MI, 1);
        units.updateSpeedUnit(org.dsi.ifc.global.CarConstants.SPEEDUNIT_MPH, 1);
        units.updateMenuLanguage(org.dsi.ifc.cartimeunitslanguage.DSICarTimeUnitsLanguage.MENULANGUAGE_GERMAN, 1);
        check(mod.vehicleCardRecord(cardTime, 2, false, VehicleDataModule.CARD_FUEL, VehicleDataModule.CARD_LONG_CONSUMPTION)
            .equals("4 " + cardTime + " 2 2 9 1 82 10 1 100\n"), "US gal + km/L + German comma decimal");
        check(mod.vehicleCardRecord(cardTime, 2, true, VehicleDataModule.CARD_ODOMETER, VehicleDataModule.CARD_SPEED)
            .equals("4 " + cardTime + " 2 3 6 1 100 8 1 31\n"), "miles + mph + smallScreen + comma decimal");
        units.updateVolumeUnit(org.dsi.ifc.global.CarConstants.VOLUMEUNIT_GALLON_UK, 1);
        units.updateConsumptionPetrolUnit(org.dsi.ifc.global.CarConstants.CONSUMPTIONUNIT_MPG_US, 1);
        units.updateMenuLanguage(org.dsi.ifc.cartimeunitslanguage.DSICarTimeUnitsLanguage.MENULANGUAGE_ENGLISH_US, 1);
        check(mod.vehicleCardRecord(cardTime, 2, false, VehicleDataModule.CARD_FUEL, VehicleDataModule.CARD_LONG_CONSUMPTION)
            .equals("4 " + cardTime + " 2 0 9 1 68 10 2 235\n"), "UK gal + mpg US + dot decimal");

        kombi.updateBCLongTermAverageConsumption1(new CarBCConsumption(1, 33f, CarConstants.CONSUMPTIONUNIT_MPG_US), 1);
        kombi.updateBCShortTermAverageConsumption1(new CarBCConsumption(1, 125.4f, CarConstants.CONSUMPTIONUNIT_MPG_US), 1);
        check(mod.vehicleCardRecord(cardTime, 2, false, VehicleDataModule.CARD_LONG_CONSUMPTION,
            VehicleDataModule.CARD_SHORT_CONSUMPTION).equals("4 " + cardTime + " 2 0 10 2 330 11 2 1254\n"),
            "preserve imperial precision and display values above 99.9");
        units.updateConsumptionPetrolUnit(CarConstants.CONSUMPTIONUNIT_LP100KM, 1);
        check(mod.vehicleCardRecord(cardTime, 2, false, VehicleDataModule.CARD_LONG_CONSUMPTION,
            VehicleDataModule.CARD_SHORT_CONSUMPTION).equals("4 " + cardTime + " 2 0 10 0 71 11 0 19\n"),
            "convert cached values to the new display unit");
        kombi.updateBCShortTermAverageConsumption1(new CarBCConsumption(1, 5.8438406f, CarConstants.CONSUMPTIONUNIT_MPG_US), 1);
        check(mod.vehicleCardRecord(cardTime, 2, false, VehicleDataModule.CARD_SHORT_CONSUMPTION,
            VehicleDataModule.CARD_OFF).equals("4 " + cardTime + " 2 0 11 0 403 0 0 -9999999\n"),
            "short average near 40.25 rounds to 40.3 using the stock float precision");
        kombi.updateBCLongTermAverageConsumption1(new CarBCConsumption(1, 40.2f, CarConstants.CONSUMPTIONUNIT_LP100KM), 1);
        kombi.updateBCShortTermAverageConsumption1(new CarBCConsumption(1, 8.65f, CarConstants.CONSUMPTIONUNIT_LP100KM), 1);
        check(mod.vehicleCardRecord(cardTime, 2, false, VehicleDataModule.CARD_LONG_CONSUMPTION,
            VehicleDataModule.CARD_SHORT_CONSUMPTION).equals("4 " + cardTime + " 2 0 10 0 402 11 0 87\n"),
            "stock rounding keeps 40.2 and rounds 8.65 to 8.7 without a fixed offset");
        kombi.updateBCLongTermAverageConsumption1(new CarBCConsumption(1, 0f, CarConstants.CONSUMPTIONUNIT_KMPL), 1);
        kombi.updateBCShortTermAverageConsumption1(new CarBCConsumption(1, 8f, 18), 1);
        check(mod.vehicleCardRecord(cardTime, 2, false, VehicleDataModule.CARD_LONG_CONSUMPTION,
            VehicleDataModule.CARD_SHORT_CONSUMPTION).equals("4 " + cardTime + " 2 0 10 0 -9999999 11 0 -9999999\n"),
            "hide invalid reciprocal and electric consumption");

        BCShortTermGeneralData trip = new BCShortTermGeneralData();
        trip.distance = new CarBCDistance(1, 1.21, CarConstants.DISTANCEUNIT_KM);
        kombi.updateBCShortTermGeneral(trip, 1);
        kombi.updateBCTotalDistance(new CarBCDistance(1, 123456, CarConstants.DISTANCEUNIT_MI), 1);
        check(mod.vehicleCardRecord(cardTime, 2, false, VehicleDataModule.CARD_TRIP, VehicleDataModule.CARD_ODOMETER)
            .equals("4 " + cardTime + " 2 0 5 1 8 6 1 123456\n"), "round distance once in the display unit");

        check((mod.snapshot(t0 - 1000L)[1] & VehicleDataModule.VALID_SPEED) == 0, "clock-back speed must be invalid");
        dyn.updateDynamicVehicleInfoHighFrequent(dInfo, 0);
        check((mod.snapshot(System.currentTimeMillis())[1] & VehicleDataModule.VALID_SPEED) == 0, "invalid DSI clears speed");

        // GeneralListener automatic gear shift trans mode emits NEUTRAL (3) / PARK (4) / DRIVE (1).
        java.lang.reflect.Constructor gCtor = Class.forName("com.luka.carplay.core.VehicleDataModule$GeneralListener")
            .getDeclaredConstructor(new Class[]{VehicleDataModule.class});
        gCtor.setAccessible(true);
        org.dsi.ifc.generalvehiclestates.DSIGeneralVehicleStatesListener gen =
            (org.dsi.ifc.generalvehiclestates.DSIGeneralVehicleStatesListener) gCtor.newInstance(new Object[]{mod});
        gen.updateAutomaticGearShiftTransMode(org.dsi.ifc.carvehiclestates.DSICarVehicleStates.GEARTRANSMISSIONMODE_POSITION_N, 1);
        byte[] gn = mod.snapshot(System.currentTimeMillis());
        check((gn[1] & VehicleDataModule.VALID_GEAR) != 0 && gn[4] == VehicleDataModule.GEAR_NEUTRAL, "neutral gear");
        gen.updateAutomaticGearShiftTransMode(org.dsi.ifc.carvehiclestates.DSICarVehicleStates.GEARTRANSMISSIONMODE_POSITION_P, 1);
        byte[] gp = mod.snapshot(System.currentTimeMillis());
        check((gp[1] & VehicleDataModule.VALID_GEAR) != 0 && gp[4] == VehicleDataModule.GEAR_PARK, "park gear");

        // Automatic transmission in D with Auto-Hold/EPB must NOT be overridden to PARK.
        gen.updateAutomaticGearShiftTransMode(org.dsi.ifc.carvehiclestates.DSICarVehicleStates.GEARTRANSMISSIONMODE_POSITION_D, 1);
        gen.updateParkingBrake(true, 1);
        gen.updateVehicleStandstill(true, 1);
        byte[] gdHold = mod.snapshot(System.currentTimeMillis());
        check((gdHold[1] & VehicleDataModule.VALID_GEAR) != 0 && gdHold[4] == VehicleDataModule.GEAR_DRIVE, "auto trans D overrides parking brake");

        // Manual transmission fallback (no automatic trans mode): requires valid speed==0 (or standstill).
        gen.updateAutomaticGearShiftTransMode(0, 0);
        gen.updateReverseGear(false, 1);
        gen.updateVehicleStandstill(false, 1);
        byte[] gmNoSpeed = mod.snapshot(System.currentTimeMillis());
        check((gmNoSpeed[1] & VehicleDataModule.VALID_SPEED) == 0 && gmNoSpeed[4] == VehicleDataModule.GEAR_DRIVE, "stale speed + parking brake must not report PARK");
        gen.updateVehicleStandstill(true, 1);
        byte[] gmStandstill = mod.snapshot(System.currentTimeMillis());
        check((gmStandstill[1] & VehicleDataModule.VALID_SPEED) != 0 && gmStandstill[4] == VehicleDataModule.GEAR_PARK, "standstill + parking brake reports PARK");

        System.out.println("VehicleDataEncodingTest: CMD_VEHICLE layout, unit conversions, battery buckets PASS");
    }
}
