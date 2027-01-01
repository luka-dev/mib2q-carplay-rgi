package com.luka.carplay.core;

/** Scenarios for an MMI off and on inside a CarPlay session, on a simulated clock. */
public final class CarPlayWakeResumeTest {
    private static final long T0 = 1000000L;

    private static void check(boolean ok, String msg) {
        if (!ok) throw new AssertionError("FAIL: " + msg);
    }

    /** Polls from..to ms after T0; the time of OPEN, or -1 for DONE, or 0 for still waiting. */
    private static long run(CarPlayWakeResume w, int gen, long from, long to, boolean ready, boolean call) {
        for (long t = from; t <= to; t += CarPlayWakeResume.POLL_MS) {
            int r = w.poll(gen, T0 + t, ready, call, false);
            if (r == CarPlayWakeResume.OPEN) return t;
            if (r == CarPlayWakeResume.DONE) return -1L;
        }
        return 0L;
    }

    private static int wake(CarPlayWakeResume w) {
        w.onStandby(true);
        int gen = w.onWake(T0);
        check(gen != 0, "session went through standby");
        return gen;
    }

    public static void main(String[] args) {
        CarPlayWakeResume w = new CarPlayWakeResume();
        check(w.onWake(T0) == 0, "MMI start: no standby before");
        w.onStandby(false);
        check(w.onWake(T0) == 0, "no session: nothing to resume");

        /* Car log: standby off at 1:31.9, a partial report at once, the car as owner at 1:36.2. */
        int gen = wake(w);
        w.onAudioOwner(0, T0 + 50);
        check(run(w, gen, 200, 4200, true, false) == 0L, "a partial report is no answer");
        w.onAudioOwner(1, T0 + 4300);
        check(run(w, gen, 4400, 9000, true, false) == 4600L, "opens after the answer");
        check(w.poll(gen, T0 + 9200, true, false, false) == CarPlayWakeResume.WAIT, "stock may still give it back");
        check(w.poll(gen, T0 + 9400, true, false, false) == CarPlayWakeResume.RETURN, "it did not");
        check(run(w, gen, 9600, 12000, true, false) == -1L, "once");

        gen = wake(w);
        w.onAudioOwner(2, T0 + 2600);
        check(run(w, gen, 2800, 4000, false, false) == 0L, "waits for the session");
        check(run(w, gen, 4200, 9000, true, false) == 4200L, "opens when it is ready");

        check(w.poll(gen, T0 + 4400, true, false, false) == CarPlayWakeResume.PLAY, "the iPhone has the audio");
        check(w.poll(gen, T0 + 4600, true, false, false) == CarPlayWakeResume.DONE, "once");

        /* Car log 4:08.6: stock's loan ends, the car and then the iPhone as owner. */
        gen = wake(w);
        w.onAudioOwner(1, T0 + 2660);
        w.onAudioOwner(2, T0 + 2684);
        check(run(w, gen, 2800, 9000, true, false) == 3000L, "opens");
        CarPlayWakeResume.noteDriverInput();
        check(w.poll(gen, T0 + 3200, true, false, false) == CarPlayWakeResume.PLAY, "no second request");

        gen = wake(w);
        w.onAudioOwner(1, T0 + 1000);
        check(run(w, gen, 1200, 9000, true, false) == 1400L, "opens over USB");
        check(w.poll(gen, T0 + 1600, true, false, true) == CarPlayWakeResume.RETURN, "USB gives it back at once");
        gen = wake(w);
        w.onAudioOwner(1, T0 + 1000);
        check(run(w, gen, 1200, 9000, true, false) == 1400L, "opens");
        CarPlayWakeResume.noteCarSourceKey();
        check(w.poll(gen, T0 + 1600, true, false, true) == CarPlayWakeResume.DONE, "MEDIA for the car ends it");

        /* Car log: standby off at 5:19.7, no report, session replaced at 5:27.6. */
        gen = wake(w);
        check(run(w, gen, 200, 7800, true, false) == 0L, "no answer: nothing is sent");
        w.reset();
        w.onAudioOwner(1, T0 + 8000);
        check(run(w, gen, 8000, 9000, true, false) == -1L, "the new session does it");
        gen = wake(w);
        check(run(w, gen, 200, 20000, true, false) == -1L, "bounded");

        gen = wake(w);
        w.onAudioOwner(1, T0 + 1000);
        CarPlayWakeResume.noteDriverInput();
        check(run(w, gen, 1200, 9000, true, false) == -1L, "a key wins");
        gen = wake(w);
        CarPlayAutoPlay.noteUserInput();
        check(run(w, gen, 200, 9000, true, false) == -1L, "so does a CarPlay control");
        gen = wake(w);
        CarPlayAutoPlay.noteCarSourceKey();
        check(run(w, gen, 200, 9000, true, false) == -1L, "and a car source");

        gen = wake(w);
        w.onAudioOwner(1, T0 + 1000);
        check(run(w, gen, 1400, 9000, true, true) == -1L, "a call or Siri wins");

        gen = wake(w);
        w.onAudioOwner(1, T0 + 1000);
        w.onStandby(true);
        check(run(w, gen, 1400, 9000, true, false) == -1L, "off again");
        int next = w.onWake(T0 + 5000);
        check(next != gen && w.poll(gen, T0 + 5200, true, false, false) == CarPlayWakeResume.DONE, "old poll ends");
        w.onAudioOwner(1, T0 + 6000);
        check(run(w, next, 6200, 9000, true, false) == 6400L, "the second wake opens");

        System.out.println("CarPlayWakeResumeTest PASS");
    }
}
