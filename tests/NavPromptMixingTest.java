package com.luka.carplay.core;

import java.util.ArrayList;
import java.util.List;

/** Navigation Prompt Mixing (#233): who takes duckAudio / unduckAudio, the level, the wire payload. */
public final class NavPromptMixingTest {
    static final int FWD = NavPromptMixing.ACTION_FORWARD;
    static final int HOOK = NavPromptMixing.ACTION_HOOK;

    static void check(boolean b, String what) { if (!b) throw new AssertionError(what); }

    static int u16(byte[] p, int off) { return (p[off] & 0xFF) | ((p[off + 1] & 0xFF) << 8); }

    static class FakeBus implements NavPromptMixing.Sender {
        Thread racer;
        boolean connected = true;
        boolean accept = true;
        final List<byte[]> sent = new ArrayList<byte[]>();
        public boolean ready() { return connected; }
        public boolean send(byte[] payload) {
            if (!accept) return false;
            sent.add(payload);
            return true;
        }
        byte[] last() { return sent.get(sent.size() - 1); }
    }

    static void levels() {
        check(NavPromptMixing.settingQ15(NavPromptMixing.MODE_STOCK) == 32768, "Stock is unity");
        check(Math.abs(20 * Math.log10(NavPromptMixing.GENTLE_Q15 / 32768.0) + 8.0) < 0.01, "Gentle is -8 dB");
        check(Math.abs(20 * Math.log10(NavPromptMixing.MINIMAL_Q15 / 32768.0) + 4.0) < 0.01, "Minimal is -4 dB");
        check(NavPromptMixing.settingQ15(7) == 32768, "unknown mode is unity");

        check(NavPromptMixing.clampRampMs(0) == 300 && NavPromptMixing.clampRampMs(-5) == 300, "missing duration");
        check(NavPromptMixing.clampRampMs(10) == 50 && NavPromptMixing.clampRampMs(250) == 250
            && NavPromptMixing.clampRampMs(2000) == 500, "duration clamp");

        /* iOS volume: linear (0, 1), negative dB, everything else unreadable. */
        check(NavPromptMixing.iosQ15(0.2) == 6554, "linear 0.2");
        check(Math.abs(NavPromptMixing.iosQ15(-6.0) - 16423) <= 1, "dB -6");
        check(NavPromptMixing.iosQ15(0.0) == -1 && NavPromptMixing.iosQ15(1.0) == -1, "0 and 1 are ambiguous");
        check(NavPromptMixing.iosQ15(-60.0) == -1 && NavPromptMixing.iosQ15(0.001) == -1, "too deep");
        check(NavPromptMixing.iosQ15(Double.NaN) == -1 && NavPromptMixing.iosQ15(3.0) == -1, "garbage");

        /* iOS's level caps the depth: never deeper than it asked for. */
        check(NavPromptMixing.targetQ15(NavPromptMixing.MODE_GENTLE, 0.2) == NavPromptMixing.GENTLE_Q15,
            "iOS -14 dB is deeper than Gentle: Gentle wins");
        check(NavPromptMixing.targetQ15(NavPromptMixing.MODE_GENTLE, 0.8) == 26214,
            "iOS -1.9 dB is lighter than Gentle: iOS wins");
        check(NavPromptMixing.targetQ15(NavPromptMixing.MODE_MINIMAL, Double.NaN) == NavPromptMixing.MINIMAL_Q15,
            "unreadable iOS level: the setting");

        byte[] p = NavPromptMixing.encode(13045, 300);
        check(p.length == 5 && p[0] == 1 && u16(p, 1) == 13045 && u16(p, 3) == 300, "payload layout");
        p = NavPromptMixing.encode(99999, 9999);
        check(u16(p, 1) == 32768 && u16(p, 3) == 500, "payload clamps");
    }

    static void decider() {
        NavPromptMixing.Decider d;
        int G = NavPromptMixing.MODE_GENTLE, S = NavPromptMixing.MODE_STOCK, M = NavPromptMixing.MODE_MINIMAL;
        int BOTH = NavPromptMixing.ACTION_BOTH;

        d = new NavPromptMixing.Decider();
        check(d.duck(S, true, false, true, true, 300, 0.2) == FWD, "Stock forwards");
        check(d.unduck(300) == FWD, "Stock unduck forwards");

        d = new NavPromptMixing.Decider();
        check(d.duck(G, true, false, true, true, 300, 0.2) == HOOK, "Gentle on CarPlay media: hook");
        check(d.targetQ15() == NavPromptMixing.GENTLE_Q15 && d.rampMs() == 300, "Gentle level and ramp");
        check(d.unduck(800) == HOOK && d.targetQ15() == 32768 && d.rampMs() == 500, "hook releases its duck");
        check(d.unduck(300) == FWD, "an unduck with no duck goes to stock");

        check(new NavPromptMixing.Decider().duck(G, false, false, true, true, 300, 0.2) == FWD, "radio/USB: stock");
        check(new NavPromptMixing.Decider().duck(G, true, true, true, true, 300, 0.2) == FWD, "call/Siri: stock");
        check(new NavPromptMixing.Decider().duck(G, true, false, false, true, 300, 0.2) == FWD, "no hook: stock");
        /* The prompt is routed by stock's ANNOUNCEMENT connection (154); without it audible,
         * skipping LOWERING could leave the prompt unheard, so stock keeps the duck. */
        d = new NavPromptMixing.Decider();
        check(d.duck(G, true, false, true, false, 300, 0.2) == FWD, "ANNOUNCEMENT not audible: stock");
        check(d.unduck(300) == FWD, "and stock releases it");

        /* Whoever took the duck takes the unduck, whatever changed in between. */
        d = new NavPromptMixing.Decider();
        check(d.duck(G, true, false, true, true, 300, 0.2) == HOOK, "hook duck");
        check(d.duck(S, true, false, true, true, 300, 0.2) == HOOK, "nested duck stays with the hook");
        check(d.targetQ15() == NavPromptMixing.GENTLE_Q15, "Stock meanwhile keeps the old level");
        check(d.duck(M, true, false, true, true, 300, 0.2) == HOOK && d.targetQ15() == NavPromptMixing.MINIMAL_Q15,
            "nested duck retargets to the new setting");
        check(d.unduck(300) == HOOK, "hook unduck after a setting change");

        /* Bug: a nested duck stayed with the hook whatever changed since the first one, so a
         * source or call that took over between two ducks got no dip (the hook lowers only
         * CarPlay media).  Stock takes the nested duck; the unduck releases both. */
        d = new NavPromptMixing.Decider();
        check(d.duck(G, true, false, true, true, 300, 0.2) == HOOK, "hook duck before radio takes over");
        check(d.duck(G, false, false, true, true, 300, 0.2) == FWD, "radio took over: nested duck to stock");
        check(d.hookHeld() && d.stockHeld(), "radio: the hook stays marked, stock holds the nested duck");
        check(d.targetQ15() == NavPromptMixing.GENTLE_Q15, "radio: the hook keeps its level");
        check(d.unduck(300) == BOTH, "radio: the unduck releases the hook and stock");
        check(!d.hookHeld() && !d.stockHeld() && d.unduck(300) == FWD, "radio: nothing left");

        d = new NavPromptMixing.Decider();
        check(d.duck(G, true, false, true, true, 300, 0.2) == HOOK, "hook duck before a call / Siri");
        check(d.duck(G, true, true, true, true, 300, 0.2) == FWD, "call / Siri started: nested duck to stock");
        check(d.hookHeld() && d.stockHeld(), "call / Siri: both marked");
        check(d.unduck(300) == BOTH, "call / Siri: the unduck releases the hook and stock");
        check(d.unduck(300) == FWD, "call / Siri: nothing left");

        d = new NavPromptMixing.Decider();
        check(d.duck(M, true, false, true, true, 300, 0.2) == HOOK, "hook duck before ANNOUNCEMENT drops");
        check(d.duck(M, true, false, true, false, 300, 0.2) == FWD, "ANNOUNCEMENT not audible: nested duck to stock");
        check(d.hookHeld() && d.stockHeld(), "ANNOUNCEMENT: both marked");
        check(d.unduck(300) == BOTH, "ANNOUNCEMENT: the unduck releases the hook and stock");
        check(d.unduck(300) == FWD, "ANNOUNCEMENT: nothing left");

        /* Once stock holds a nested duck, a third duck with the hook allowed again goes to the
         * hook, and the unduck still reaches stock. */
        d = new NavPromptMixing.Decider();
        check(d.duck(G, true, false, true, true, 300, 0.2) == HOOK, "duck 1 to the hook");
        check(d.duck(G, false, false, true, true, 300, 0.2) == FWD, "duck 2 to stock (radio)");
        check(d.duck(M, true, false, true, true, 300, 0.2) == HOOK && d.targetQ15() == NavPromptMixing.MINIMAL_Q15,
            "duck 3 back with the hook");
        check(d.unduck(300) == BOTH, "the unduck still releases both");

        d = new NavPromptMixing.Decider();
        check(d.duck(S, true, false, true, true, 300, 0.2) == FWD, "stock duck");
        check(d.duck(G, true, false, true, true, 300, 0.2) == FWD, "nested duck stays with stock");
        check(d.unduck(300) == FWD, "stock unduck after switching to Gentle");

        d = new NavPromptMixing.Decider();
        check(d.duck(G, true, false, true, true, 300, 0.2) == HOOK, "hook duck before a failed send");
        d.hookSendFailed();
        check(!d.hookHeld() && d.stockHeld(), "a failed first send hands the duck to stock");
        check(d.unduck(300) == FWD, "a failed send hands the pair to stock");

        /* Bug: a failed nested send used to hand everything to stock and strand the hook's
         * earlier duck (no unity ever sent while the bus stayed up). */
        d = new NavPromptMixing.Decider();
        check(d.duck(G, true, false, true, true, 300, 0.2) == HOOK, "hook duck 1");
        check(d.duck(G, true, false, true, true, 300, 0.2) == HOOK, "nested duck 2 goes to the hook");
        d.hookSendFailed();
        check(d.hookHeld() && d.stockHeld(), "failed nested send: the hook may still be lowered, stock takes duck 2");
        check(d.unduck(300) == BOTH, "the unduck releases the hook and stock");
        check(d.unduck(300) == FWD, "nothing left afterwards");

        d = new NavPromptMixing.Decider();
        check(!d.reset(), "nothing to release");
        check(d.duck(G, true, false, true, true, 300, 0.2) == HOOK, "hook duck before session end");
        check(d.reset() && d.targetQ15() == 32768, "session end releases the hook");
        check(d.unduck(300) == FWD, "unduck after the reset goes to stock");

        /* Bug: a reset mid-session (TMDevice INVALID->ACTIVE bounce, DSI rebind) forgot that
         * stock held LOWERING; the next qualifying duck went to the hook and its unduck never
         * reached stock, stranding LOWERING. */
        d = new NavPromptMixing.Decider();
        check(d.duck(G, false, false, true, true, 300, 0.2) == FWD, "duck 1 to stock (radio)");
        check(!d.reset(), "reset: no hook duck to release");
        check(d.stockHeld(), "the stock flag survives the reset");
        check(d.duck(G, true, false, true, true, 300, 0.2) == FWD, "duck 2 stays with stock while it may hold LOWERING");
        check(d.unduck(300) == FWD, "the unduck reaches stock and releases LOWERING");
        check(!d.stockHeld(), "stock flag cleared by the forwarded unduck");
        check(d.duck(G, true, false, true, true, 300, 0.2) == HOOK, "the next prompt goes to the hook again");
        check(d.unduck(300) == HOOK, "and its unduck to the hook only");
    }

    /** Session end on another thread while onDuck is between its decision and its send. */
    static void sessionEndRace() throws Exception {
        final FakeBus bus = new FakeBus() {
            boolean raced;
            public boolean send(byte[] payload) {
                if (!raced && u16(payload, 1) != 32768) {
                    raced = true;
                    Thread t = new Thread(new Runnable() {
                        public void run() { NavPromptMixing.onSessionEnd("race"); }
                    });
                    t.start();
                    /* Without the lock the reset sends unity now, and the lowered duck
                     * recorded below lands after it.  With it, this join times out. */
                    try { t.join(300); } catch (InterruptedException e) { }
                    racer = t;
                }
                return super.send(payload);
            }
        };
        NavPromptMixing.setSenderForTest(bus);
        NavPromptMixing.setEntertainmentSourceForTest(1);
        NavPromptMixing.deciderForTest().clearForTest();
        try {
            NavPromptMixing.setMode(NavPromptMixing.MODE_GENTLE);
            check(NavPromptMixing.onDuck(300, 0.2, NavPromptMixing.MAIN_AUDIO_MEDIA, false, true), "hook duck");
            bus.racer.join(3000);
            check(!bus.racer.isAlive(), "session end finished");
            check(bus.sent.size() == 2, "duck and release, got " + bus.sent.size());
            check(u16(bus.sent.get(0), 1) == NavPromptMixing.GENTLE_Q15, "duck first");
            check(u16(bus.last(), 1) == 32768, "the session-end release is the last word to the hook");
        } finally {
            NavPromptMixing.setSenderForTest(null);
            NavPromptMixing.setEntertainmentSourceForTest(-1);
            NavPromptMixing.setMode(NavPromptMixing.MODE_STOCK);
            NavPromptMixing.deciderForTest().clearForTest();
        }
    }

    static void glue() {
        FakeBus bus = new FakeBus();
        NavPromptMixing.setSenderForTest(bus);
        NavPromptMixing.setEntertainmentSourceForTest(1);
        NavPromptMixing.deciderForTest().clearForTest();
        int MEDIA = NavPromptMixing.MAIN_AUDIO_MEDIA;
        try {
            NavPromptMixing.setMode(NavPromptMixing.MODE_STOCK);
            check(!NavPromptMixing.onDuck(300, 0.2, MEDIA, false, true), "Stock forwards");
            check(!NavPromptMixing.onUnduck(300) && bus.sent.isEmpty(), "Stock sends nothing");

            NavPromptMixing.setMode(NavPromptMixing.MODE_GENTLE);
            check(NavPromptMixing.onDuck(300, 0.2, MEDIA, false, true), "Gentle takes the duck");
            check(u16(bus.last(), 1) == NavPromptMixing.GENTLE_Q15 && u16(bus.last(), 3) == 300, "Gentle payload");
            NavPromptMixing.setMode(NavPromptMixing.MODE_STOCK);
            check(NavPromptMixing.onUnduck(500), "the hook's unduck is never forwarded, even after Stock");
            check(u16(bus.last(), 1) == 32768 && u16(bus.last(), 3) == 500, "release payload");

            NavPromptMixing.setMode(NavPromptMixing.MODE_MINIMAL);
            int before = bus.sent.size();
            check(!NavPromptMixing.onDuck(300, 0.2, 1, false, true), "main audio not media: stock");
            check(!NavPromptMixing.onUnduck(300) && bus.sent.size() == before, "and stock releases it");
            NavPromptMixing.setEntertainmentSourceForTest(0);
            check(!NavPromptMixing.onDuck(300, 0.2, MEDIA, false, true), "radio is the source: stock");
            check(!NavPromptMixing.onUnduck(300), "and stock releases it");
            NavPromptMixing.setEntertainmentSourceForTest(1);
            check(!NavPromptMixing.onDuck(300, 0.2, MEDIA, false, false), "ANNOUNCEMENT not audible: stock");
            check(!NavPromptMixing.onUnduck(300) && bus.sent.size() == before, "and stock releases it, nothing sent");

            bus.accept = false;
            check(!NavPromptMixing.onDuck(300, 0.2, MEDIA, false, true), "failed send: stock");
            check(!NavPromptMixing.onUnduck(300), "failed send: stock releases");
            bus.accept = true;

            /* An exception before the decision (a DSI getter, the bus): the caller
             * forwards to stock and reports it, so the unduck releases stock too. */
            check(NavPromptMixing.onDuck(300, 0.2, MEDIA, false, true), "hook duck before the error");
            NavPromptMixing.onDuckError();
            check(!NavPromptMixing.onUnduck(300), "after an error the unduck also reaches stock");
            check(u16(bus.last(), 1) == 32768, "and the hook gets unity");
            check(!NavPromptMixing.onUnduck(300), "nothing left after the error");
            {
                NavPromptMixing.Sender throwing = new NavPromptMixing.Sender() {
                    public boolean ready() { return true; }
                    public boolean send(byte[] payload) { throw new IllegalStateException("bus"); }
                };
                NavPromptMixing.setSenderForTest(throwing);
                check(!NavPromptMixing.onDuck(300, 0.2, MEDIA, false, true), "a throwing send falls back to stock");
                check(NavPromptMixing.deciderForTest().stockHeld()
                    && !NavPromptMixing.deciderForTest().hookHeld(), "a throwing send is a failed send");
                NavPromptMixing.setSenderForTest(bus);
                check(!NavPromptMixing.onUnduck(300), "and stock releases it");
            }

            /* failed nested send: the unduck still sends unity AND reaches stock */
            check(NavPromptMixing.onDuck(300, 0.2, MEDIA, false, true), "hook duck 1");
            bus.accept = false;
            check(!NavPromptMixing.onDuck(300, 0.2, MEDIA, false, true), "nested duck 2 fails: stock takes it");
            bus.accept = true;
            before = bus.sent.size();
            check(!NavPromptMixing.onUnduck(250), "the unduck is forwarded to stock");
            check(bus.sent.size() == before + 1 && u16(bus.last(), 1) == 32768 && u16(bus.last(), 3) == 250,
                "and the hook gets its unity release");

            /* radio takes over between two ducks: stock lowers it, the unduck releases both */
            check(NavPromptMixing.onDuck(300, 0.2, MEDIA, false, true), "hook duck before radio");
            NavPromptMixing.setEntertainmentSourceForTest(0);
            before = bus.sent.size();
            check(!NavPromptMixing.onDuck(300, 0.2, MEDIA, false, true), "radio: nested duck forwarded to stock");
            check(bus.sent.size() == before, "radio: nothing sent to the hook");
            NavPromptMixing.setEntertainmentSourceForTest(1);
            check(!NavPromptMixing.onUnduck(300), "radio: the unduck is forwarded to stock");
            check(bus.sent.size() == before + 1 && u16(bus.last(), 1) == 32768, "radio: and the hook gets unity");

            /* a call starts between two ducks */
            check(NavPromptMixing.onDuck(300, 0.2, MEDIA, false, true), "hook duck before a call");
            before = bus.sent.size();
            check(!NavPromptMixing.onDuck(300, 0.2, MEDIA, true, true), "call: nested duck forwarded to stock");
            check(!NavPromptMixing.onUnduck(300), "call: the unduck is forwarded to stock");
            check(bus.sent.size() == before + 1 && u16(bus.last(), 1) == 32768, "call: and the hook gets unity");

            /* ANNOUNCEMENT goes silent between two ducks */
            check(NavPromptMixing.onDuck(300, 0.2, MEDIA, false, true), "hook duck before ANNOUNCEMENT drops");
            before = bus.sent.size();
            check(!NavPromptMixing.onDuck(300, 0.2, MEDIA, false, false), "ANNOUNCEMENT: nested duck forwarded");
            check(!NavPromptMixing.onUnduck(300), "ANNOUNCEMENT: the unduck is forwarded to stock");
            check(bus.sent.size() == before + 1 && u16(bus.last(), 1) == 32768, "ANNOUNCEMENT: and the hook gets unity");

            /* session reset after a stock duck: the unduck still reaches stock */
            NavPromptMixing.setEntertainmentSourceForTest(0);
            check(!NavPromptMixing.onDuck(300, 0.2, MEDIA, false, true), "radio: stock duck");
            NavPromptMixing.onSessionEnd("bounce");
            NavPromptMixing.setEntertainmentSourceForTest(1);
            before = bus.sent.size();
            check(!NavPromptMixing.onDuck(300, 0.2, MEDIA, false, true), "after the reset stock may still hold LOWERING");
            check(!NavPromptMixing.onUnduck(300) && bus.sent.size() == before, "the unduck goes to stock");

            check(NavPromptMixing.onDuck(120, 0.2, MEDIA, false, true), "Minimal takes it");
            check(u16(bus.last(), 1) == NavPromptMixing.MINIMAL_Q15 && u16(bus.last(), 3) == 120, "Minimal payload");
            before = bus.sent.size();
            NavPromptMixing.onSessionEnd("test");
            check(bus.sent.size() == before + 1 && u16(bus.last(), 1) == 32768
                && u16(bus.last(), 3) == NavPromptMixing.RESET_RAMP_MS, "session end releases");
            NavPromptMixing.onSessionEnd("test again");
            check(bus.sent.size() == before + 1, "a second session end sends nothing");
            check(!NavPromptMixing.onUnduck(300), "late unduck after session end: stock (harmless)");
        } finally {
            NavPromptMixing.setSenderForTest(null);
            NavPromptMixing.setEntertainmentSourceForTest(-1);
            NavPromptMixing.setMode(NavPromptMixing.MODE_STOCK);
            NavPromptMixing.deciderForTest().clearForTest();
        }
    }

    public static void main(String[] args) throws Exception {
        levels();
        decider();
        glue();
        sessionEndRace();
        System.out.println("NavPromptMixingTest: PASS (levels, iOS ceiling, payload, ownership symmetry, fallbacks,"
            + " ANNOUNCEMENT gate, nested duck re-checks the conditions, errors reach stock, reset keeps stock, failed nested send,"
            + " session-end race)");
    }
}
