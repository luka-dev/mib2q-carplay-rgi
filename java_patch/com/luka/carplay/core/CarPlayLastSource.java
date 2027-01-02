/*
 * CarPlayLastSource - what the MMI stores as its last used source while CarPlay was the last one.
 *
 * The MMI starts the stored source long before CarPlay can connect.  Two ways left USB stored there
 * although the driver last listened to CarPlay, so USB played first at the next start:
 *   - the source popup opened over CarPlay makes Media the last used application, and with it the
 *     last audio (StartupState.setLastmode); back in CarPlay only the application changes again;
 *   - when the phone leaves, the MMI falls back to its own source by itself.
 * CarPlayAudioFocusPolicy knows better.  While it says CarPlay, that is what gets stored; what the
 * MMI does now is not changed.
 *
 * LastmodeHandler runs at boot: this class needs no other one.  Java 1.4 / Foundation 1.1.
 */
package com.luka.carplay.core;

public final class CarPlayLastSource {
    private static final int APP_RADIO = 1, APP_MEDIA = 2, APP_TV = 38;
    private static final int APP_CARPLAY = 43, AUDIO_CARPLAY = 48;

    /** False until TerminalMode has started: then the stored values are written back as they are. */
    private static volatile boolean carPlay;

    private CarPlayLastSource() { }

    static void set(boolean isCarPlay) { carPlay = isCarPlay; }

    /** In LastmodeHandler.writePersistentLastMode(): the application to store. */
    public static int app(int app) {
        /* The MMI corrects the audio to the application when that is an audio source. */
        return carPlay && (app == APP_RADIO || app == APP_MEDIA || app == APP_TV) ? APP_CARPLAY : app;
    }

    /** In LastmodeHandler.writePersistentLastMode(): the audio source to store. */
    public static int audio(int audio) { return carPlay ? AUDIO_CARPLAY : audio; }
}
