package com.luka.carplay.input;

import de.audi.atip.base.IFrameworkAccess;

/** Lifecycle-test stand-in: CarPlayApp syncs console keys on activate/deactivate. */
public final class ConsoleKeyCarPlay {
    private ConsoleKeyCarPlay() {}
    public static volatile int installs, uninstalls;
    public static void install(IFrameworkAccess fw) { installs++; }
    public static void uninstall(IFrameworkAccess fw) { uninstalls++; }
    public static void resetScreenOwnership() {}
}
