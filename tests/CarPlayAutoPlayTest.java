package com.luka.carplay.core;

/** Scenarios for the Auto-Play Music state machine on a simulated clock. */
public final class CarPlayAutoPlayTest {
    private static final long T0 = 1000000L;
    private static CarPlayAutoPlay p;
    private static int gen;

    private static void check(boolean ok, String msg) {
        if (!ok) throw new AssertionError("FAIL: " + msg);
    }

    private static void start() {
        CarPlayAutoPlay.setLastInputForTest(0L);
        p = new CarPlayAutoPlay();
        gen = p.arm(T0);
    }

    private static boolean stopMessage(boolean message, boolean call, long ms) {
        p.messageSpeaks(message);
        return p.stopMessage(call, T0 + ms);
    }

    /** Polls over [from, to] ms after T0; returns the presses as "ms " and "D" when finished. */
    private static String run(long from, long to, boolean active, boolean blocked) {
        StringBuffer out = new StringBuffer();
        for (long t = from; t <= to; t += CarPlayAutoPlay.POLL_MS) {
            int r = p.poll(gen, T0 + t, active, blocked);
            if (r == CarPlayAutoPlay.PLAY) out.append(t).append(' ');
            if (r == CarPlayAutoPlay.DONE) { out.append('D'); break; }
        }
        return out.toString();
    }

    public static void main(String[] args) {
        start();
        check("".equals(run(0, 9500, false, false)), "nothing before the session is active");
        check("14000 ".equals(run(10000, 15400, true, false)), "one press after the grace time");
        check(CarPlayAutoPlay.isPending(), "music is still to come");
        p.onPlayback(true, T0 + 16600);
        check(!CarPlayAutoPlay.isPending(), "music plays");
        check("D".equals(run(17000, 60000, true, false)), "running music ends the job");

        start();
        run(0, 0, true, false);
        p.onPlayback(true, T0 + 1000);
        check("D".equals(run(1000, 60000, true, false)), "iPhone resumed by itself: no press");

        /* Seen in a car: music starts and stops by itself after about 1 s. */
        start();
        run(0, 1000, true, false);
        p.onPlayback(true, T0 + 1100);
        p.onPlayback(false, T0 + 2000);
        check("2200 ".equals(run(2200, 3600, true, false)), "pressed again after a short stop");
        p.onPlayback(true, T0 + 4100);
        check("D".equals(run(4500, 60000, true, false)), "and then left alone");

        start();
        run(0, 1000, true, false);
        p.onPlayback(true, T0 + 1100);
        CarPlayAutoPlay.setLastInputForTest(T0 + 1500);
        p.onPlayback(false, T0 + 2000);
        check("D".equals(run(2500, 60000, true, false)), "driver's own pause stands");

        start();
        run(0, 1000, true, false);
        p.onPlayback(true, T0 + 1100);
        run(1200, 4200, true, false);
        p.onPlayback(false, T0 + 4200);
        check("4400 ".equals(run(4400, 5400, true, false)), "music that stops by itself later is restarted");
        p.onPlayback(true, T0 + 5500);
        run(5600, 10000, true, false);
        p.onPlayback(false, T0 + 10000);
        check("D".equals(run(10200, 60000, true, false)), "a second later stop stands");

        start();
        run(0, 1000, true, false);
        p.onPlayback(true, T0 + 1100);
        run(1200, 6000, true, false);
        CarPlayAutoPlay.setLastInputForTest(T0 + 6100);
        p.onPlayback(false, T0 + 6300);
        check("D".equals(run(6400, 60000, true, false)), "driver's pause of settled music stands");

        start();
        run(0, 1000, true, false);
        p.onPlayback(true, T0 + 1100);
        run(1200, 6000, true, false);
        run(6200, 7000, true, true);
        p.onPlayback(false, T0 + 7500);
        check("D".equals(run(7600, 60000, true, false)), "a pause through Siri, a call or mute stands");

        start();
        run(0, 1000, true, false);
        p.onPlayback(true, T0 + 1100);
        run(1200, 5000, true, false);
        p.onPlayback(false, T0 + 5005);
        p.onPlayback(true, T0 + 5020);
        run(5200, 9000, true, false);
        p.onPlayback(false, T0 + 9050);
        check("9400 ".equals(run(9200, 10000, true, false)), "a track change is not the one later stop");

        start();
        run(0, 14000, true, true);
        p.onPlayback(true, T0 + 14100);
        run(14200, 28000, true, false);
        p.onPlayback(false, T0 + 28100);
        check("28400 ".equals(run(28200, 29000, true, false)), "the watch time counts from the music's start");

        /* The MEDIA key opens the player and the music stops with it, even after it had settled. */
        start();
        run(0, 1000, true, false);
        p.onPlayback(true, T0 + 1100);
        run(1500, 9000, true, false);
        p.onScreenOpened(T0 + 9100);
        p.onPlayback(false, T0 + 9600);
        check("9800 ".equals(run(9600, 11000, true, false)), "stop caused by opening the player");
        p.onPlayback(true, T0 + 11100);
        check("D".equals(run(11500, 60000, true, false)), "resumed after opening the player");

        start();
        run(0, 0, true, false);
        p.onPlayback(true, T0 + 100);
        p.onScreenOpened(T0 + 5000);
        CarPlayAutoPlay.setLastInputForTest(T0 + 5800);
        p.onPlayback(false, T0 + 6000);
        check("D".equals(run(6500, 60000, true, false)), "driver paused in the opened player");

        /* Bluetooth audio of the phone still closes: Play waits for it (car log: it closed 8 s after
         * ACTIVE, the music before that was not heard and paused). */
        start();
        p.onPlayback(false, T0);
        for (long t = 0; t < 8000; t += 200) {
            check(p.waitForBluetooth(true, true, true, T0 + t), "must wait at " + t);
            check("".equals(run(t, t, true, false)), "no Play while Bluetooth closes, at " + t);
        }
        check(!p.waitForBluetooth(false, true, true, T0 + 8000), "closed");
        check(run(8000, 10000, true, false).startsWith("8400 "), "Play right after it closed");
        start();
        run(0, 0, true, false);
        check(p.waitForBluetooth(true, true, true, T0 + 9900), "still in time");
        check(!p.waitForBluetooth(true, true, true, T0 + 10000), "never longer than 10 s");
        check(run(10000, 11000, true, false).startsWith("10400 "), "Play although it never closed");
        start();
        CarPlayAutoPlay.setLastInputForTest(T0 + 100);
        check(!p.waitForBluetooth(true, true, true, T0 + 200), "the driver does something: no waiting");
        /* Build 18 car log: Bluetooth audio connects 0.2 s after ACTIVE. */
        start();
        check(p.waitForBluetooth(false, true, true, T0), "it may still connect");
        run(0, 0, true, false);
        check(p.waitForBluetooth(true, true, true, T0 + 200), "it did");
        check(p.waitForBluetooth(true, true, true, T0 + 2200), "still open");
        check(!p.waitForBluetooth(false, true, true, T0 + 2400), "closed");
        start();
        run(0, 0, true, false);
        check(p.waitForBluetooth(false, true, true, T0 + 800), "it may still connect");
        check(!p.waitForBluetooth(false, true, true, T0 + 1000), "it does not");
        start();
        check(!p.waitForBluetooth(false, false, true, T0), "a cable does not wait");
        start();
        check(p.waitForBluetooth(true, true, false, T0), "open while CarPlay starts");
        check(!p.waitForBluetooth(false, true, true, T0 + 3000), "closed before ACTIVE: no waiting");

        start();
        run(0, 1000, true, false);
        CarPlayAutoPlay.noteCarSourceKey();
        check("D".equals(run(1500, 60000, true, false)), "MEDIA or RADIO pressed before any music");

        start();
        check("4000 ".equals(run(0, 5000, true, false)), "a press for the last session does not carry over");

        start();
        check("".equals(run(0, 8000, true, true)), "call, Siri or mute postpones");
        check("8500 ".equals(run(8500, 9000, true, false)), "and it is pressed afterwards");

        start();
        check("4000 5600 8600 13200 D".equals(run(0, 60000, true, false)),
            "presses without effect are spaced apart until the window ends");

        /* From a car log: active, the state arrives in bursts, the last one 1.8 s in. */
        start();
        p.onPlayback(false, T0 - 600);
        run(0, 1200, true, false);
        p.onAudioOwner(true, T0 + 600);
        p.onPlayback(false, T0 + 1300);
        p.onPlayback(false, T0 + 1800);
        check("2800 ".equals(run(1400, 3000, true, false)), "reported pause needs no full grace time");
        p.onPlayback(false, T0 + 3010);
        p.onPlayback(true, T0 + 3020);
        check("D".equals(run(3200, 60000, true, false)), "a stop report just before playing is no stop");

        start();
        p.onPlayback(false, T0 - 5000);
        p.onAudioOwner(true, T0 - 4000);
        check("1000 ".equals(run(0, 2000, true, false)), "an old report counts from the session's start");

        start();
        p.onPlayback(false, T0 + 100);
        check("".equals(run(0, 3000, true, false)), "no early press before the iPhone has main audio");
        p.onAudioOwner(true, T0 + 3100);
        check("4000 ".equals(run(3200, 5000, true, false)), "nor later than the grace time");

        /* From a car log: USB picked on the MMI screen 7 s after the music started. */
        start();
        run(0, 1000, true, false);
        p.onAudioOwner(true, T0 + 1000);
        p.onPlayback(true, T0 + 1100);
        run(1200, 8600, true, false);
        p.onAudioOwner(false, T0 + 8700);
        p.onPlayback(false, T0 + 9300);
        check("D".equals(run(9400, 60000, true, false)), "a car source picked on the screen stands");

        start();
        run(0, 1000, true, false);
        p.onAudioOwner(true, T0 + 1000);
        p.onPlayback(true, T0 + 1100);
        p.onAudioOwner(false, T0 + 2000);
        p.onPlayback(false, T0 + 2100);
        check("".equals(run(2200, 4000, true, false)), "no press while the car has the audio");
        p.onAudioOwner(true, T0 + 4100);
        check("4200 ".equals(run(4200, 5000, true, false)), "pressed once the iPhone has it back");

        /* From a car log: fast forward held 1.7 s after the music started, the iPhone pauses
         * in the hold and stays paused. */
        start();
        run(0, 1000, true, false);
        p.onAudioOwner(true, T0 + 1000);
        p.onPlayback(true, T0 + 1100);
        run(1200, 2600, true, false);
        CarPlayAutoPlay.setLastInputForTest(T0 + 2700);
        p.onSeek(true, T0 + 2700);
        p.onPlayback(false, T0 + 6200);
        check("".equals(run(6400, 30400, true, false)), "nothing is pressed into the hold, however long");
        CarPlayAutoPlay.setLastInputForTest(T0 + 30500);
        p.onSeek(false, T0 + 30500);
        check("31600 ".equals(run(30600, 32000, true, false)), "music left paused is started after the hold");
        p.onPlayback(true, T0 + 32100);
        check("D".equals(run(32200, 90000, true, false)), "and that ends the job");

        start();
        run(0, 1000, true, false);
        p.onPlayback(true, T0 + 1100);
        p.onSeek(true, T0 + 2000);
        p.onPlayback(false, T0 + 3000);
        p.onPlayback(true, T0 + 3700);
        p.onSeek(false, T0 + 5000);
        check("D".equals(run(5200, 90000, true, false)), "music that plays on needs no press");

        start();
        run(0, 1000, true, false);
        p.onPlayback(true, T0 + 1100);
        p.onSeek(true, T0 + 2000);
        p.onSeek(false, T0 + 3000);
        CarPlayAutoPlay.setLastInputForTest(T0 + 5000);
        p.onPlayback(false, T0 + 5200);
        check("D".equals(run(5400, 90000, true, false)), "the driver's pause after a hold stands");

        /* Seen in a car: the last thing played is a voice message, and the iPhone resumes it. */
        start();
        run(0, 1000, true, false);
        p.onPlayback(true, T0 + 1000);
        check(!stopMessage(true, false, 1200), "state and app may be out of step");
        check(!stopMessage(false, false, 1600), "music is left alone");
        check(!stopMessage(true, true, 1600), "not during a call");
        check(stopMessage(true, false, 1600), "message is stopped");
        p.onPlayback(false, T0 + 1700);
        check("1800 ".equals(run(1800, 3000, true, false)), "and the music started");
        p.onPlayback(true, T0 + 3000);
        check(!stopMessage(false, false, 4000), "the music plays on");

        /* Pause without effect, or the iPhone starts the message anew: a few more times. */
        start();
        run(0, 1000, true, false);
        p.onPlayback(true, T0 + 1000);
        check(stopMessage(true, false, 1400), "first pause");
        check(!stopMessage(true, false, 2200), "it gets some time");
        check(stopMessage(true, false, 2400), "second pause");
        p.onPlayback(false, T0 + 2500);
        check(!stopMessage(true, false, 4000), "silent now");
        p.onPlayback(true, T0 + 5000);
        check(stopMessage(true, false, 5400), "started anew");
        check(!stopMessage(true, false, 9000), "not for ever");

        start();
        run(0, 1000, true, false);
        CarPlayAutoPlay.setLastInputForTest(T0 + 900);
        p.onPlayback(true, T0 + 1000);
        check(!stopMessage(true, false, 2000), "the driver may have asked for the message");
        check(!p.messageSpeaks(true), "and speech may be Siri");

        /* The music is asked for before the iPhone resumes the message by itself. */
        start();
        check(p.messageSpeaks(true), "speech is the message");
        p.onPlayback(false, T0);
        run(0, 1000, true, false);
        p.onAudioOwner(true, T0 + 2000);
        p.onPlayback(false, T0 + 2100);
        check(run(2000, 2600, true, false).startsWith("2200 "), "at once");

        /* The car's last source starts late and takes the audio before the music runs. */
        start();
        run(0, 1000, true, false);
        p.onAudioOwner(true, T0 + 1000);
        p.onAudioOwner(false, T0 + 1100);
        check(p.poll(gen, T0 + 1600, true, false) == CarPlayAutoPlay.WAIT, "may be a short report");
        check(p.poll(gen, T0 + 1800, true, false) == CarPlayAutoPlay.RECLAIM, "taken back");
        check("".equals(run(2000, 5000, true, false)), "once, and no Play while the car has it");
        p.onAudioOwner(true, T0 + 5000);
        check(run(5200, 6200, true, false).length() > 0, "Play once the iPhone has it");

        start();
        run(0, 1000, true, false);
        p.onAudioOwner(true, T0 + 1000);
        p.onPlayback(true, T0 + 1200);
        p.onAudioOwner(false, T0 + 3000);
        p.onPlayback(false, T0 + 3100);
        check("".equals(run(3200, 7000, true, false)), "a source chosen while music ran stays");

        start();
        run(0, 1000, true, false);
        p.onAudioOwner(true, T0 + 1000);
        CarPlayAutoPlay.setLastInputForTest(T0 + 1050);
        p.onAudioOwner(false, T0 + 1100);
        check(p.poll(gen, T0 + 3000, true, false) == CarPlayAutoPlay.WAIT, "the driver did something");

        /* Already playing over Bluetooth before CarPlay is up, then stopped by the switch. */
        start();
        p.onPlayback(true, T0 + 100);
        run(500, 5000, false, false);
        run(5500, 5500, true, false);
        p.onPlayback(false, T0 + 6000);
        check("6200 ".equals(run(6200, 7500, true, false)), "stop caused by the switch to CarPlay");

        start();
        p.arm(T0);
        check("D".equals(run(0, 5000, true, false)), "polls of an older session end");
        start();
        check("D".equals(run(0, 200000, false, false)), "a session that never activates ends");
        System.out.println("PASS: CarPlayAutoPlayTest");
    }
}
