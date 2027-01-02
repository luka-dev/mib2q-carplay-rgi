package com.luka.carplay.core;

import com.luka.carplay.bus.CarplayBus;

/** Which app gets the start: never a messages app. */
public final class CarPlayMusicAppTest {
    private static CarPlayMusicApp m = new CarPlayMusicApp();

    private static void app(int kind, boolean can, String name) {
        byte[] p = new byte[name.length() + 2];
        p[0] = (byte)kind;
        p[1] = (byte)(can ? 1 : 0);
        for (int i = 0; i < name.length(); i++) p[i + 2] = (byte)name.charAt(i);
        m.onFrame(CarplayBus.EVT_PLAYBACK_APP, 0, p, p.length);
    }

    private static void expect(int what, String msg) {
        if (m.choose(1) != what) throw new AssertionError("FAIL: " + msg);
    }

    private static void check(int what, int attempt, String msg) {
        if (m.choose(attempt) != what) throw new AssertionError("FAIL: " + msg);
    }

    public static void main(String[] args) {
        expect(CarPlayMusicApp.PLAY, "no report: as before");
        app(2, false, "com.apple.MobileSMS");
        expect(CarPlayMusicApp.NOTHING, "a message, Music cannot be started");
        if (!m.isMessage()) throw new AssertionError("FAIL: message");
        app(2, true, "com.apple.MobileSMS");
        expect(CarPlayMusicApp.MUSIC_APP, "a message: Music instead");
        app(3, true, "com.apple.mobilesafari");
        expect(CarPlayMusicApp.MUSIC_APP, "a video: Music instead");
        app(1, true, "com.apple.Music");
        expect(CarPlayMusicApp.PLAY, "Music");
        check(CarPlayMusicApp.PLAY, 2, "second press");
        check(CarPlayMusicApp.MUSIC_APP, 3, "Play was ignored twice");
        app(1, false, "com.apple.Music");
        check(CarPlayMusicApp.PLAY, 3, "no other way");
        app(1, true, "com.apple.podcasts");
        check(CarPlayMusicApp.PLAY, 3, "a podcast is not replaced by music");
        app(0, false, "");
        expect(CarPlayMusicApp.PLAY, "new session, no app");
        app(2, true, "net.whatsapp.WhatsApp");
        expect(CarPlayMusicApp.MUSIC_APP, "Music was last");
        app(1, true, "com.spotify.client");
        expect(CarPlayMusicApp.PLAY, "Spotify");
        app(2, true, "net.whatsapp.WhatsApp");
        expect(CarPlayMusicApp.NOTHING, "Spotify was last: do not start another app's music");
        m.onFrame(CarplayBus.EVT_PLAYBACK_APP, 0, new byte[1], 1);
        m.onFrame(CarplayBus.EVT_PLAYBACK_APP, 0, null, 0);
        expect(CarPlayMusicApp.NOTHING, "broken frames are ignored");
        System.out.println("PASS: CarPlayMusicAppTest");
    }
}
