package com.luka.carplay.core;

/** AaBridgeTest stand-in: records the calls, starts no module. */
public final class CarPlayApp {
    public static final String BUILD_ID = "test";
    public static volatile boolean carPlay, androidAuto;
    public static volatile int starts, stops;
    private CarPlayApp() { }
    public static boolean isActive() { return carPlay; }
    public static boolean isAndroidAutoActive() { return androidAuto; }
    public static boolean isVehicleRightHandDrive() { return false; }
    public static void onActivateAndroidAuto(Object context) { carPlay = false; androidAuto = true; starts++; }
    public static void onDeactivateAndroidAuto() { if (androidAuto) stops++; androidAuto = false; }
}
