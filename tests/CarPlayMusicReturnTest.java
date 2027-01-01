package com.luka.carplay.core;

/** Scenarios for giving main audio back to the iPhone, on a simulated clock. */
public final class CarPlayMusicReturnTest {
    private static final long T0 = 1000000L;

    private static void check(boolean ok, String msg) {
        if (!ok) throw new AssertionError("FAIL: " + msg);
    }

    /** Polls from..to ms after T0: "O200 P400 D" and so on. */
    private static String run(CarPlayMusicReturn m, int gen, long from, long to, boolean blocked) {
        StringBuffer out = new StringBuffer();
        for (long t = from; t <= to; t += CarPlayMusicReturn.POLL_MS) {
            int r = m.poll(gen, T0 + t, blocked);
            if (r == CarPlayMusicReturn.OFFER) out.append('O').append(t).append(' ');
            if (r == CarPlayMusicReturn.RELEASE) out.append('R').append(t).append(' ');
            if (r == CarPlayMusicReturn.UNTAKE) out.append('U').append(t).append(' ');
            if (r == CarPlayMusicReturn.PLAY) out.append('P').append(t).append(' ');
            if (r == CarPlayMusicReturn.DONE) { out.append('D'); break; }
        }
        return out.toString();
    }

    public static void main(String[] args) {
        CarPlayMusicReturn m = new CarPlayMusicReturn();
        check(m.start(T0, false, true) == 0, "owner unknown: nothing to do");
        m.onAudioOwner(true);
        check(m.start(T0, false, true) == 0, "iPhone has the audio: a paused player stays paused");
        int gen = m.start(T0, true, true);
        check("P200 ".equals(run(m, gen, 200, 1000, false)), "but not when coming from a car source");
        check(m.start(T0, true, false) == 0, "nor with Auto-Play off");

        m.onAudioOwner(false);
        gen = m.start(T0, true, true);
        check("O200 P400 ".equals(run(m, gen, 200, 1000, false)), "new terms, then Play");
        m.onAudioOwner(true); m.onPlayback(true);
        check("D".equals(run(m, gen, 1200, 9000, false)), "music is back");
        check(m.poll(gen, T0 + 1400, false) == CarPlayMusicReturn.DONE, "stays done");

        m.reset(); m.onAudioOwner(false);
        gen = m.start(T0, true, true);
        String all = run(m, gen, 200, 20000, false);
        check("O200 P400 P1400 U2400 O2600 P2800 P3800 P4800 D".equals(all), "bounded: " + all);
        gen = m.start(T0, true, false);
        check("O200 D".equals(run(m, gen, 200, 20000, false)), "Auto-Play off: no Play");

        gen = m.start(T0, true, true);
        check("O200 ".equals(run(m, gen, 200, 200, false)), "offered");
        m.onAudioOwner(true); m.onPlayback(true);
        check("D".equals(run(m, gen, 400, 9000, false)), "iPhone resumes by itself: no Play");

        m.reset(); m.onAudioOwner(false);
        gen = m.start(T0, true, true);
        check("O200 P400 P1400 ".equals(run(m, gen, 200, 2200, false)), "two presses");
        m.onAudioOwner(true);
        check("P2400 ".equals(run(m, gen, 2400, 3200, false)), "iPhone took it: no UNTAKE");

        m.reset(); m.onAudioOwner(false);
        gen = m.start(T0, true, true);
        check("".equals(run(m, gen, 200, 2000, true)), "call, Siri or mute: wait");
        check("O2200 P2400 ".equals(run(m, gen, 2200, 2800, false)), "goes on afterwards");
        CarPlayAutoPlay.noteCarSourceKey();
        check("D".equals(run(m, gen, 3000, 9000, false)), "car source chosen again");

        gen = m.start(T0, true, true);
        int second = m.start(T0 + 100, true, true);
        check(m.poll(gen, T0 + 200, false) == CarPlayMusicReturn.DONE
            && m.poll(second, T0 + 200, false) == CarPlayMusicReturn.OFFER, "a new press replaces the old one");
        m.reset();
        check(m.poll(second, T0 + 400, false) == CarPlayMusicReturn.DONE, "session end");

        m.onAudioOwner(0);
        gen = m.start(T0, false, true);
        check(gen != 0 && "O200 P400 ".equals(run(m, gen, 200, 400, false)), "nobody has it: same as the car");
        m.onAudioOwner(2); m.onPlayback(true);
        check("D".equals(run(m, gen, 600, 9000, false)), "owner 2 is the iPhone");

        /* The car's source borrowed the audio. */
        m.reset();
        check(!m.borrowInstead(true), "owner unknown: stock TAKE");
        m.onAudioOwner(2);
        check(!m.borrowInstead(false) && !m.keepBorrow(), "Auto-Play off: stock TAKE");
        check(m.borrowInstead(true), "borrowed");
        m.onAudioOwner(1); m.onPlayback(false);
        check(m.keepBorrow() && m.borrowInstead(true), "still, also for the next source of the car");
        check(m.start(T0, true, false) == 0, "option switched off since");
        gen = m.start(T0, true, true);
        check("R200 ".equals(run(m, gen, 200, 1400, false)), "released, then the iPhone's turn");
        m.onAudioOwner(true);
        m.onPlayback(true);
        check("D".equals(run(m, gen, 2000, 9000, false)), "plays on by itself: no Play");

        m.reset(); m.onAudioOwner(2); m.borrowInstead(true); m.onAudioOwner(1);
        gen = m.start(T0, true, true);
        check("R200 ".equals(run(m, gen, 200, 200, false)), "released");
        m.onAudioOwner(true);
        check("P1400 P2400 ".equals(run(m, gen, 400, 2400, false)), "was paused before: Play");

        m.reset(); m.onAudioOwner(2); m.borrowInstead(true); m.onAudioOwner(1);
        gen = m.start(T0, true, true);
        all = run(m, gen, 200, 20000, false);
        check("R200 O4200 P4400 P5400 U6400 O6600 P6800 P7800 P8800 D".equals(all), "no answer: the older way, " + all);

        m.reset(); m.onAudioOwner(2); m.borrowInstead(true);
        m.onAudioOwner(1); m.onOtherBorrow();
        check(m.keepBorrow(), "a call during USB: the loan goes on");
        m.onAudioOwner(2);
        m.onAudioOwner(0); m.onOtherBorrow(); m.onAudioOwner(1);
        check(!m.keepBorrow() && !m.endBorrow(), "standby after the iPhone had it: that pause ends as usual");
        m.onAudioOwner(2); m.onAudioOwner(0);
        check(m.borrowInstead(true), "a report of nobody in between");
        m.onAudioOwner(2);
        check(!m.keepBorrow(), "the driver touched Play: the iPhone has it");
        m.onAudioOwner(1);
        check(!m.borrowInstead(false) && !m.keepBorrow(), "a TAKE ends the loan");
        System.out.println("CarPlayMusicReturnTest PASS");
    }
}
