package com.luka.carplay.input;

/** Lifecycle-test stand-in: CarPlayApp.publishDeactivate() clears cursor state. */
public final class CursorPad {
    private CursorPad() {}
    public static void disconnect() {}
    public static void hideOnDeactivate() {}
}
