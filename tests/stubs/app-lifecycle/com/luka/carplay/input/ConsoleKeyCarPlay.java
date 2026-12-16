package com.luka.carplay.input;

import de.audi.atip.base.IFrameworkAccess;

/** Lifecycle-test stand-in: CarPlayApp syncs console keys on activate/deactivate. */
public final class ConsoleKeyCarPlay {
    private ConsoleKeyCarPlay() {}
    public static void install(IFrameworkAccess fw) {}
    public static void uninstall(IFrameworkAccess fw) {}
    public static void resetScreenOwnership() {}
}
