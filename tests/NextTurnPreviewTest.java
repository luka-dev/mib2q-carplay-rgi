/*
 * NextTurnPreview (#232): following-turn selection, timing, latch, glyph, corner,
 * distance text and the CMD_THEN wire packet.  Host only; no stock HMI classes.
 */
package com.luka.carplay.rgd;

import com.luka.carplay.core.TrafficSpeed;

public final class NextTurnPreviewTest {
    private static int checks;

    private static void check(boolean ok, String what) {
        if (!ok) throw new AssertionError(what);
        checks++;
    }

    private static void eq(String what, Object expected, Object actual) {
        check(expected == null ? actual == null : expected.equals(actual),
            what + ": expected " + expected + ", got " + actual);
    }

    private static void eq(String what, int expected, int actual) {
        check(expected == actual, what + ": expected " + expected + ", got " + actual);
    }

    /* Current = slot 0, following = slot 1. Route average 20 m/s unless changed. */
    private static RouteGuidance.State route(int curType, int curAngle, int nextType, int nextAngle,
                                             int ahead, int gap) {
        RouteGuidance.State s = new RouteGuidance.State();
        s.maneuverOrder = new int[] { 0, 1 };
        s.maneuverCount = 2;
        s.routeState = 1;
        s.routeGeneration = 1;
        s.mType[0] = curType; s.mTurnAngle[0] = curAngle; s.mTurnAnglePresent[0] = curAngle != -1;
        s.mType[1] = nextType; s.mTurnAngle[1] = nextAngle; s.mTurnAnglePresent[1] = nextAngle != -1;
        s.mVer[0] = 10; s.mVer[1] = 11;
        s.mDistance[1] = gap;
        s.distManeuverM = ahead;
        s.distDestM = 50000;
        s.timeRemainingSeconds = 2500;   // 20 m/s
        return s;
    }

    private static NextTurnPreview run(NextTurnPreview.Tracker t, RouteGuidance.State s, int mode,
                                       int speedCms, boolean metric) {
        return t.update(s, mode, speedCms, -1, 0L, metric, ManeuverMapper.DRIVING_SIDE_RIGHT);
    }

    private static NextTurnPreview run(RouteGuidance.State s, int mode) {
        return run(new NextTurnPreview.Tracker(), s, mode, -1, true);
    }

    private static void formatting() {
        String[][] metric = {
            {"1", "10 m"}, {"44", "40 m"}, {"45", "50 m"}, {"94", "90 m"}, {"95", "100 m"},
            {"349", "350 m"}, {"974", "950 m"}, {"975", "1.0 km"}, {"2449", "2.4 km"},
            {"2450", "2.5 km"}, {"9949", "9.9 km"}, {"9950", "10 km"}, {"123456", "123 km"},
        };
        for (int i = 0; i < metric.length; i++)
            eq("metric " + metric[i][0], metric[i][1],
                NextTurnPreview.formatDistance(Integer.parseInt(metric[i][0]), true));
        String[][] imperial = {
            {"10", "0.1 mi"}, {"241", "0.1 mi"}, {"242", "0.2 mi"}, {"1287", "0.8 mi"},
            {"1609", "1.0 mi"}, {"15931", "9.9 mi"}, {"16012", "9.9 mi"}, {"16013", "10 mi"}, {"80467", "50 mi"},
        };
        for (int i = 0; i < imperial.length; i++)
            eq("imperial " + imperial[i][0], imperial[i][1],
                NextTurnPreview.formatDistance(Integer.parseInt(imperial[i][0]), false));
        eq("zero", "", NextTurnPreview.formatDistance(0, true));
        eq("under 10 m never reads 0 m", "10 m", NextTurnPreview.formatDistance(3, true));
        eq("negative", "", NextTurnPreview.formatDistance(-5, false));
        // Every character must exist in the renderer's glyph set.
        for (int m = 1; m < 400000; m += 37) {
            String a = NextTurnPreview.formatDistance(m, true), b = NextTurnPreview.formatDistance(m, false);
            check(a.length() <= NextTurnPreview.MAX_TEXT && b.length() <= NextTurnPreview.MAX_TEXT, "length " + m);
            String both = a + b;
            for (int i = 0; i < both.length(); i++)
                check("0123456789. kmi".indexOf(both.charAt(i)) >= 0, "glyph '" + both.charAt(i) + "' at " + m);
        }
    }

    private static void helpers() {
        // Same buckets as lane_panel.cpp bucket().
        int[][] b = {{0, 0}, {22, 0}, {23, 1}, {45, 1}, {67, 1}, {68, 2}, {90, 2}, {135, 3},
                     {158, 4}, {180, 4}, {-23, -1}, {-90, -2}, {-180, -4}, {1000, 0}, {-1000, 0}};
        for (int i = 0; i < b.length; i++) eq("bucket " + b[i][0], b[i][1], NextTurnPreview.bucket(b[i][0]));

        eq("route average", 2000, NextTurnPreview.speedCms(50000, 2500, -1, -1));
        eq("wheel speed wins when faster", 2500, NextTurnPreview.speedCms(50000, 2500, 2500, -1));
        eq("route covers standstill before traffic data", 2000, NextTurnPreview.speedCms(50000, 2500, 0, -1));
        eq("traffic speed replaces the route average", 900, NextTurnPreview.speedCms(50000, 2500, 0, 900));
        eq("live speed wins when faster than traffic", 1500, NextTurnPreview.speedCms(50000, 2500, 1500, 900));
        eq("traffic stopped for 90 s: crawl clamp, not the default", NextTurnPreview.MIN_SPEED_CMS,
            NextTurnPreview.speedCms(50000, 2500, 0, 0));
        eq("stopped, nothing else known: crawl clamp", NextTurnPreview.MIN_SPEED_CMS,
            NextTurnPreview.speedCms(-1, -1, 0, -1));
        eq("slow clamp", NextTurnPreview.MIN_SPEED_CMS, NextTurnPreview.speedCms(1000, 2500, -1, -1));
        eq("fast clamp", NextTurnPreview.MAX_SPEED_CMS, NextTurnPreview.speedCms(500000, 2500, -1, 5000));
        eq("nothing known", NextTurnPreview.DEFAULT_SPEED_CMS, NextTurnPreview.speedCms(-1, -1, -1, -1));
        eq("zero time", NextTurnPreview.DEFAULT_SPEED_CMS, NextTurnPreview.speedCms(5000, 0, -1, -1));

        eq("threshold", 180, NextTurnPreview.CLOSE_SECONDS);
        check(NextTurnPreview.within(3600, 2000), "180 s exactly is close");
        check(!NextTurnPreview.within(3601, 2000), "past 180 s is far");
        check(!NextTurnPreview.within(0, 2000), "no distance is never close");

        eq("corner away from right turn", NextTurnPreview.CORNER_LEFT, NextTurnPreview.corner(1, 2));
        eq("corner away from left turn", NextTurnPreview.CORNER_RIGHT, NextTurnPreview.corner(-1, -2));
        eq("straight: toward a left follow-up", NextTurnPreview.CORNER_LEFT, NextTurnPreview.corner(0, -2));
        eq("straight: right by default", NextTurnPreview.CORNER_RIGHT, NextTurnPreview.corner(0, 0));
    }

    private static void selection() {
        // Right now, left 400 m later.
        RouteGuidance.State s = route(ManeuverMapper.MT_RIGHT_TURN, 90, ManeuverMapper.MT_LEFT_TURN, -90, 300, 400);
        check(!run(s, NextTurnPreview.MODE_OFF).visible(), "Off hides");

        NextTurnPreview p = run(s, NextTurnPreview.MODE_ALWAYS);
        eq("close state (700 m at 20 m/s = 35 s)", NextTurnPreview.STATE_CLOSE, p.state);
        eq("arrow kind", NextTurnPreview.KIND_ARROW, p.kind);
        eq("left follow-up bucket", -2, p.direction);
        eq("away from the current right turn", NextTurnPreview.CORNER_LEFT, p.corner);
        eq("distance to the following turn", "700 m", p.text);
        check(run(s, NextTurnPreview.MODE_CLOSE).visible(), "Close turns shows a close pair");

        RouteGuidance.State google = route(ManeuverMapper.MT_RIGHT_TURN, 90, ManeuverMapper.MT_LEFT_TURN, -90, 300, -1);
        check(!run(google, NextTurnPreview.MODE_ALWAYS).visible(), "unknown gap (-1) never guessed");
        google.mDistance[1] = 0;
        check(!run(google, NextTurnPreview.MODE_ALWAYS).visible(), "zero gap never guessed");

        RouteGuidance.State far = route(ManeuverMapper.MT_LEFT_TURN, -90, ManeuverMapper.MT_RIGHT_TURN, 90, 5000, 3000);
        p = run(far, NextTurnPreview.MODE_ALWAYS);
        eq("far state (8 km at 20 m/s = 400 s)", NextTurnPreview.STATE_FAR, p.state);
        eq("away from the current left turn", NextTurnPreview.CORNER_RIGHT, p.corner);
        eq("far text", "8.0 km", p.text);
        check(!run(far, NextTurnPreview.MODE_CLOSE).visible(), "Close turns hides a far pair");
        eq("imperial text", "5.0 mi",
            run(new NextTurnPreview.Tracker(), far, NextTurnPreview.MODE_ALWAYS, -1, false).text);

        RouteGuidance.State single = route(ManeuverMapper.MT_RIGHT_TURN, 90, ManeuverMapper.MT_LEFT_TURN, -90, 300, 400);
        single.maneuverOrder = new int[] { 0 };
        check(!run(single, NextTurnPreview.MODE_ALWAYS).visible(), "no following entry");

        RouteGuidance.State arriving = route(ManeuverMapper.MT_ARRIVE_AT_DESTINATION, -1,
            ManeuverMapper.MT_LEFT_TURN, -90, 300, 400);
        check(!run(arriving, NextTurnPreview.MODE_ALWAYS).visible(), "nothing after arrival");

        RouteGuidance.State toArrival = route(ManeuverMapper.MT_RIGHT_TURN, 90,
            ManeuverMapper.MT_ARRIVE_AT_DESTINATION, -1, 300, 400);
        eq("arrival glyph", NextTurnPreview.KIND_ARRIVAL, run(toArrival, NextTurnPreview.MODE_ALWAYS).kind);

        RouteGuidance.State follow = route(ManeuverMapper.MT_RIGHT_TURN, 90, ManeuverMapper.MT_FOLLOW_ROAD, -1, 300, 400);
        check(!run(follow, NextTurnPreview.MODE_ALWAYS).visible(), "'then continue' adds nothing");

        RouteGuidance.State unknown = route(ManeuverMapper.MT_RIGHT_TURN, 90, ManeuverMapper.MT_NOT_SET, -1, 300, 400);
        check(!run(unknown, NextTurnPreview.MODE_ALWAYS).visible(), "unfilled following slot");

        RouteGuidance.State ring = route(ManeuverMapper.MT_RIGHT_TURN, 90, ManeuverMapper.MT_ROUNDABOUT_EXIT_2, 0, 300, 400);
        ring.mJunctionType[1] = 1;
        eq("roundabout glyph", NextTurnPreview.KIND_ROUNDABOUT, run(ring, NextTurnPreview.MODE_ALWAYS).kind);
        eq("right-hand traffic circulates anticlockwise", 0, run(ring, NextTurnPreview.MODE_ALWAYS).leftHand);
        eq("left-hand traffic circulates clockwise", 1, new NextTurnPreview.Tracker().update(ring,
            NextTurnPreview.MODE_ALWAYS, -1, -1, 0L, true, ManeuverMapper.DRIVING_SIDE_LEFT).leftHand);
        eq("left-hand traffic only matters for roundabouts", 0, new NextTurnPreview.Tracker().update(
            route(ManeuverMapper.MT_RIGHT_TURN, 90, ManeuverMapper.MT_LEFT_TURN, -90, 300, 400),
            NextTurnPreview.MODE_ALWAYS, -1, -1, 0L, true, ManeuverMapper.DRIVING_SIDE_LEFT).leftHand);

        RouteGuidance.State straight = route(ManeuverMapper.MT_STRAIGHT_AHEAD, 0, ManeuverMapper.MT_LEFT_TURN, -90, 300, 400);
        eq("straight current: toward the left follow-up", NextTurnPreview.CORNER_LEFT,
            run(straight, NextTurnPreview.MODE_ALWAYS).corner);

        RouteGuidance.State exit = route(ManeuverMapper.MT_KEEP_LEFT, -1, ManeuverMapper.MT_HIGHWAY_OFF_RAMP_RIGHT, -1, 300, 400);
        p = run(exit, NextTurnPreview.MODE_ALWAYS);
        eq("keep left, then exit right: slight right", 1, p.direction);
        eq("keep left: chip on the right", NextTurnPreview.CORNER_RIGHT, p.corner);
    }

    private static void latch() {
        NextTurnPreview.Tracker t = new NextTurnPreview.Tracker();
        RouteGuidance.State s = route(ManeuverMapper.MT_RIGHT_TURN, 90, ManeuverMapper.MT_LEFT_TURN, -90, 9000, 400);
        eq("starts far", NextTurnPreview.STATE_FAR, run(t, s, NextTurnPreview.MODE_ALWAYS, -1, true).state);
        s.distManeuverM = 700;
        eq("approach turns it close", NextTurnPreview.STATE_CLOSE, run(t, s, NextTurnPreview.MODE_ALWAYS, -1, true).state);
        s.distManeuverM = 9000;
        s.timeRemainingSeconds = 25000; // ETA jumps: 2 m/s route average
        eq("latched despite distance/ETA wobble", NextTurnPreview.STATE_CLOSE,
            run(t, s, NextTurnPreview.MODE_ALWAYS, -1, true).state);
        s.mDistance[1] = 470; // +17 %: still the same pair
        eq("small gap change keeps the latch", NextTurnPreview.STATE_CLOSE,
            run(t, s, NextTurnPreview.MODE_ALWAYS, -1, true).state);
        s.mDistance[1] = 2000; // reroute-sized change re-arms
        s.timeRemainingSeconds = 2500;
        eq("large gap change re-arms", NextTurnPreview.STATE_FAR, run(t, s, NextTurnPreview.MODE_ALWAYS, -1, true).state);

        s.mDistance[1] = 400; s.distManeuverM = 700;
        eq("close again", NextTurnPreview.STATE_CLOSE, run(t, s, NextTurnPreview.MODE_ALWAYS, -1, true).state);
        s.mVer[1] = 12; s.distManeuverM = 9000;
        eq("new following maneuver re-arms", NextTurnPreview.STATE_FAR, run(t, s, NextTurnPreview.MODE_ALWAYS, -1, true).state);
        s.distManeuverM = 700;
        run(t, s, NextTurnPreview.MODE_ALWAYS, -1, true);
        s.routeGeneration = 2; s.distManeuverM = 9000;
        eq("new route generation re-arms", NextTurnPreview.STATE_FAR, run(t, s, NextTurnPreview.MODE_ALWAYS, -1, true).state);

        // Wheel speed: 4500 m is 225 s at the 20 m/s route average, but 150 s at 30 m/s.
        RouteGuidance.State fast = route(ManeuverMapper.MT_RIGHT_TURN, 90, ManeuverMapper.MT_LEFT_TURN, -90, 4100, 400);
        eq("route average alone: far", NextTurnPreview.STATE_FAR,
            run(new NextTurnPreview.Tracker(), fast, NextTurnPreview.MODE_ALWAYS, -1, true).state);
        eq("faster wheel speed: close", NextTurnPreview.STATE_CLOSE,
            run(new NextTurnPreview.Tracker(), fast, NextTurnPreview.MODE_ALWAYS, 3000, true).state);

        // Traffic speed: 4500 m is 150 s at 30 m/s traffic; 3400 m is 170 s at the 20 m/s
        // route average but 340 s at 10 m/s traffic.
        eq("brisk traffic: close", NextTurnPreview.STATE_CLOSE, new NextTurnPreview.Tracker().update(fast,
            NextTurnPreview.MODE_ALWAYS, 3000, 3000, 0L, true, ManeuverMapper.DRIVING_SIDE_RIGHT).state);
        RouteGuidance.State slow = route(ManeuverMapper.MT_RIGHT_TURN, 90, ManeuverMapper.MT_LEFT_TURN, -90, 3000, 400);
        eq("route average alone: close", NextTurnPreview.STATE_CLOSE,
            run(new NextTurnPreview.Tracker(), slow, NextTurnPreview.MODE_ALWAYS, -1, true).state);
        eq("slow traffic overrides a fast route average: far", NextTurnPreview.STATE_FAR,
            new NextTurnPreview.Tracker().update(slow, NextTurnPreview.MODE_ALWAYS, 800, 1000, 0L, true,
                ManeuverMapper.DRIVING_SIDE_RIGHT).state);

        // Off resets: re-enabling starts from far.
        run(t, s, NextTurnPreview.MODE_OFF, -1, true);
        check(!run(t, s, NextTurnPreview.MODE_OFF, -1, true).visible(), "off stays hidden");
    }

    private static NextTurnPreview at(NextTurnPreview.Tracker t, RouteGuidance.State s, int mode,
                                      int speedCms, long nowMs) {
        return t.update(s, mode, speedCms, -1, nowMs, true, ManeuverMapper.DRIVING_SIDE_RIGHT);
    }

    private static void tight() {
        // A back-to-back pair shows, cyan, however far away and slow.
        RouteGuidance.State pair = route(ManeuverMapper.MT_RIGHT_TURN, 90, ManeuverMapper.MT_LEFT_TURN, -90, 8000, 200);
        NextTurnPreview p = new NextTurnPreview.Tracker().update(pair, NextTurnPreview.MODE_CLOSE, 500, 400, 0L, true,
            ManeuverMapper.DRIVING_SIDE_RIGHT);
        eq("200 m gap: close even 8 km out in slow traffic", NextTurnPreview.STATE_CLOSE, p.state);
        eq("tight pair distance from the car", "8.2 km", p.text);
        pair.mDistance[1] = 201;
        check(!new NextTurnPreview.Tracker().update(pair, NextTurnPreview.MODE_CLOSE, 500, 400, 0L, true,
            ManeuverMapper.DRIVING_SIDE_RIGHT).visible(), "201 m gap, 8 km out: timing rule, hidden");
        pair.mDistance[1] = 1;
        eq("1 m gap", NextTurnPreview.STATE_CLOSE, new NextTurnPreview.Tracker().update(pair,
            NextTurnPreview.MODE_CLOSE, -1, -1, 0L, true, ManeuverMapper.DRIVING_SIDE_RIGHT).state);
        pair.mDistance[1] = 0;
        check(!new NextTurnPreview.Tracker().update(pair, NextTurnPreview.MODE_ALWAYS, -1, -1, 0L, true,
            ManeuverMapper.DRIVING_SIDE_RIGHT).visible(), "no gap (Google Maps) is still hidden");
        pair.mDistance[1] = 150;
        check(!new NextTurnPreview.Tracker().update(pair, NextTurnPreview.MODE_OFF, -1, -1, 0L, true,
            ManeuverMapper.DRIVING_SIDE_RIGHT).visible(), "Off stays off");
    }

    private static void stopped() {
        NextTurnPreview.Tracker h = new NextTurnPreview.Tracker();
        check(!h.stopped(0, 0L), "a stop needs 2 s");
        check(!h.stopped(30, 1999L), "creeping, 1.999 s");
        check(h.stopped(0, 2000L), "stopped after 2 s at <= 0.5 m/s");
        check(h.stopped(200, 3000L), "rolling forward at 2 m/s keeps it");
        check(h.stopped(0, 3100L), "still stopped");
        check(!h.stopped(301, 3200L), "above 3 m/s: moving");
        check(!h.stopped(200, 3300L), "2 m/s does not re-enter");
        check(!h.stopped(0, 3400L), "re-entry needs 2 s again");
        check(!h.stopped(200, 4500L), "a creep between resets the timer");
        check(!h.stopped(0, 5000L), "timer restarted at 5.0 s");
        check(h.stopped(0, 7000L), "stopped at 7.0 s");
        check(!h.stopped(-1, 7100L), "unknown speed counts as moving");
        check(!h.stopped(0, 7200L), "and needs 2 s again");
        check(!h.stopped(0, 6000L), "a backwards clock restarts the timer");
        check(h.stopped(0, 8000L), "2 s after the restart");

        // Close turns: a far pair shows while stopped, grey, and hides on moving off.
        RouteGuidance.State far = route(ManeuverMapper.MT_RIGHT_TURN, 90, ManeuverMapper.MT_LEFT_TURN, -90, 9000, 400);
        NextTurnPreview.Tracker t = new NextTurnPreview.Tracker();
        check(!at(t, far, NextTurnPreview.MODE_CLOSE, 1500, 0L).visible(), "moving, far: hidden");
        check(!at(t, far, NextTurnPreview.MODE_CLOSE, 0, 1000L).visible(), "just stopped: hidden");
        NextTurnPreview p = at(t, far, NextTurnPreview.MODE_CLOSE, 0, 3000L);
        eq("stopped at a light: far chip shows", NextTurnPreview.STATE_FAR, p.state);
        eq("stopped chip keeps its distance", "9.4 km", p.text);
        eq("creeping keeps it", NextTurnPreview.STATE_FAR, at(t, far, NextTurnPreview.MODE_CLOSE, 250, 4000L).state);
        check(!at(t, far, NextTurnPreview.MODE_CLOSE, 400, 5000L).visible(), "moving off: back to the rule");
        check(!at(t, far, NextTurnPreview.MODE_OFF, 0, 9000L).visible(), "off stays off when stopped");
        eq("always: unchanged when stopped", NextTurnPreview.STATE_FAR,
            at(t, far, NextTurnPreview.MODE_ALWAYS, 0, 12000L).state);
        RouteGuidance.State follow = route(ManeuverMapper.MT_RIGHT_TURN, 90, ManeuverMapper.MT_FOLLOW_ROAD, -1, 300, 400);
        check(!at(t, follow, NextTurnPreview.MODE_CLOSE, 0, 13000L).visible(), "stopped never invents a turn");
    }

    private static void traffic() {
        TrafficSpeed ts = new TrafficSpeed();
        long t0 = 1000000L * 1000L;
        eq("empty", -1, ts.averageCms(t0));
        for (int i = 0; i < 14 * 5; i++) ts.add(t0 + i * 200L, 1000);
        eq("14 s of data is not enough", -1, ts.averageCms(t0 + 14000L));
        for (int i = 14 * 5; i < 30 * 5; i++) ts.add(t0 + i * 200L, 1000);
        eq("30 s at 10 m/s", 1000, ts.averageCms(t0 + 30000L));
        for (int i = 30 * 5; i < 60 * 5; i++) ts.add(t0 + i * 200L, 0);
        eq("then 30 s at a light: half", 500, ts.averageCms(t0 + 60000L));
        for (int i = 60 * 5; i < 150 * 5; i++) ts.add(t0 + i * 200L, 0);
        eq("90 s stopped", 0, ts.averageCms(t0 + 150000L));
        ts.add(t0 + 150200L, -1);
        eq("unknown samples are ignored", 0, ts.averageCms(t0 + 150400L));

        ts.reset();
        for (int i = 0; i < 20; i++) ts.add(t0 + i * 1000L, 2000);
        for (int i = 60; i < 80; i++) ts.add(t0 + i * 1000L, 0);
        eq("a 40 s data gap is skipped, not counted as 0", 1000, ts.averageCms(t0 + 80000L));
        eq("old seconds leave the window", 0, ts.averageCms(t0 + 110000L));
        eq("nothing left after 90 s", -1, ts.averageCms(t0 + 200000L));

        ts.reset();
        for (int i = 0; i < 20; i++) ts.add(t0 + i * 1000L, 1200);
        eq("clock jumped back: future seconds ignored", -1, ts.averageCms(t0 - 60000L));
        eq("clock jumped forward: window empty", -1, ts.averageCms(t0 + 3600000L));
        eq("and back again", 1200, ts.averageCms(t0 + 20000L));
    }

    private static void packet() {
        NextTurnPreview p = new NextTurnPreview(NextTurnPreview.STATE_CLOSE, NextTurnPreview.KIND_ROUNDABOUT,
            -3, NextTurnPreview.CORNER_LEFT, "0.8 mi", 1);
        byte[] b = RendererServer.thenPacket(p);
        eq("size", 48, b.length);
        eq("cmd", 0x0f, b[0] & 0xff);
        eq("flags", 0, b[1]);
        eq("state", 2, b[2]);
        eq("direction (signed)", -3, b[3]);
        eq("kind", 1, b[4]);
        eq("corner", 0, b[5]);
        eq("text length", 6, b[6]);
        eq("text", "0.8 mi", new String(b, 7, 6));
        for (int i = 13; i < 23; i++) eq("zero text tail " + i, 0, b[i]);
        eq("left-hand traffic", 1, b[23]);
        for (int i = 24; i < 48; i++) eq("zero tail " + i, 0, b[i]);

        byte[] hidden = RendererServer.thenPacket(NextTurnPreview.HIDDEN);
        eq("hidden cmd", 0x0f, hidden[0] & 0xff);
        for (int i = 1; i < 48; i++) eq("hidden zero " + i, 0, hidden[i]);
        byte[] none = RendererServer.thenPacket(null);
        eq("null is hidden", 0, none[2]);

        byte[] odd = RendererServer.thenPacket(new NextTurnPreview(NextTurnPreview.STATE_FAR,
            NextTurnPreview.KIND_ARROW, 2, NextTurnPreview.CORNER_RIGHT, "2,4 km\u00a0"));
        eq("non-ASCII drops the text", 0, odd[6]);
        eq("non-ASCII keeps the glyph", 1, odd[2]);
        for (int i = 7; i < 23; i++) eq("dropped text zeroed " + i, 0, odd[i]);

        check(p.same(new NextTurnPreview(2, 1, -3, 0, "0.8 mi", 1)), "same");
        check(!p.same(new NextTurnPreview(2, 1, -3, 0, "0.7 mi", 1)), "text differs");
        check(!p.same(new NextTurnPreview(2, 1, -3, 0, "0.8 mi")), "circulation differs");
        check(!p.same(null), "null differs");
    }

    private static void parsing() {
        int KM = NextTurnPreview.UNIT_KM, MI = NextTurnPreview.UNIT_MILES, M = NextTurnPreview.UNIT_METERS,
            YD = NextTurnPreview.UNIT_YARDS, FT = NextTurnPreview.UNIT_FEET, NONE = -1;
        Object[][] cases = {
            {"0.3", Integer.valueOf(MI), Integer.valueOf(483)},
            {"0,3", Integer.valueOf(MI), Integer.valueOf(483)},
            {"1.2", Integer.valueOf(KM), Integer.valueOf(1200)},
            {"1,2 km", Integer.valueOf(NONE), Integer.valueOf(1200)},
            {"350 m", Integer.valueOf(NONE), Integer.valueOf(350)},
            {"500", Integer.valueOf(M), Integer.valueOf(500)},
            {"1,200 ft", Integer.valueOf(NONE), Integer.valueOf(366)},
            {"1.500 m", Integer.valueOf(NONE), Integer.valueOf(1500)},
            {"1 200 m", Integer.valueOf(NONE), Integer.valueOf(1200)},
            {"1\u00a0200\u00a0m", Integer.valueOf(NONE), Integer.valueOf(1200)},
            {"1,500 km", Integer.valueOf(NONE), Integer.valueOf(1500)},      // decimal for km
            {"1,234.5 mi", Integer.valueOf(NONE), Integer.valueOf(-1)},      // longer than 1000 km
            {"12,345.6 m", Integer.valueOf(NONE), Integer.valueOf(12346)},
            {"12.345,6 m", Integer.valueOf(NONE), Integer.valueOf(12346)},
            {"300 yd", Integer.valueOf(NONE), Integer.valueOf(274)},
            {"800 feet", Integer.valueOf(NONE), Integer.valueOf(244)},
            {"\u00bd mi", Integer.valueOf(NONE), Integer.valueOf(805)},
            {"1\u00bc mi", Integer.valueOf(NONE), Integer.valueOf(2012)},
            {"2 \u00bd mi", Integer.valueOf(NONE), Integer.valueOf(4023)},   // space before the fraction
            {".5 mi", Integer.valueOf(NONE), Integer.valueOf(805)},           // no leading zero
            {",5 km", Integer.valueOf(NONE), Integer.valueOf(500)},
            {"-1", Integer.valueOf(M), Integer.valueOf(-1)},                  // a negative is no distance
            {"5 min", Integer.valueOf(NONE), Integer.valueOf(-1)},            // minutes, not miles
            {"5 \u043c\u0438\u043d", Integer.valueOf(NONE), Integer.valueOf(-1)},     // мин
            {"2 1/2 mi", Integer.valueOf(NONE), Integer.valueOf(4023)},        // ASCII fraction
            {"1/4 mi", Integer.valueOf(NONE), Integer.valueOf(402)},
            {"3/4", Integer.valueOf(MI), Integer.valueOf(1207)},
            {"1/20 mi", Integer.valueOf(NONE), Integer.valueOf(-1)},           // not a quarter
            {"\u0663\u0660\u0660 m", Integer.valueOf(NONE), Integer.valueOf(300)},   // Arabic-Indic 300
            {"\u0661\u066b\u0665 km", Integer.valueOf(NONE), Integer.valueOf(1500)}, // 1.5 with the Arabic decimal sign
            {"In 0.2 mi", Integer.valueOf(NONE), Integer.valueOf(322)},
            {"300 \u043c", Integer.valueOf(NONE), Integer.valueOf(300)},              // м
            {"1,5 \u043a\u043c", Integer.valueOf(NONE), Integer.valueOf(1500)},       // км
            {"2 \u043c\u0438\u043b\u0438", Integer.valueOf(NONE), Integer.valueOf(3219)},  // мили
            {"0.3 km", Integer.valueOf(MI), Integer.valueOf(483)},          // the units field wins
            {"0.3", Integer.valueOf(NONE), Integer.valueOf(-1)},             // no unit at all
            {"0", Integer.valueOf(M), Integer.valueOf(-1)},
            {"", Integer.valueOf(KM), Integer.valueOf(-1)},
            {"km", Integer.valueOf(KM), Integer.valueOf(-1)},
            {"0.3 mi", Integer.valueOf(9), Integer.valueOf(483)},            // unknown units: suffix
        };
        for (int i = 0; i < cases.length; i++)
            eq("parse '" + cases[i][0] + "'", ((Integer) cases[i][2]).intValue(),
                NextTurnPreview.parseDistanceM((String) cases[i][0], ((Integer) cases[i][1]).intValue()));
        eq("null", -1, NextTurnPreview.parseDistanceM(null, KM));
        // Every whole metre value printed as "<n> m" reads back exactly.
        for (int m = 1; m < 20000; m += 7)
            eq("round trip " + m, m, NextTurnPreview.parseDistanceM(m + " m", NONE));
    }

    private static void fallbacks() {
        // 2. Google-style: no number, display string present.
        RouteGuidance.State str = route(ManeuverMapper.MT_RIGHT_TURN, 90, ManeuverMapper.MT_LEFT_TURN, -90, 300, -1);
        str.mDistanceStr[1] = "0.3";
        str.mDistanceUnits[1] = NextTurnPreview.UNIT_MILES;
        NextTurnPreview p = run(new NextTurnPreview.Tracker(), str, NextTurnPreview.MODE_ALWAYS, -1, false);
        check(p.visible(), "display string stands in for a missing number");
        eq("string gap counts from the car", "0.5 mi", p.text);      // 300 m + 483 m
        str.mDistance[1] = 0;
        check(run(str, NextTurnPreview.MODE_ALWAYS).visible(), "0 is missing too");
        str.mDistance[1] = 2000;
        eq("a real number beats the string", "2.3 km", run(str, NextTurnPreview.MODE_ALWAYS).text);
        str.mDistance[1] = -1; str.mDistanceStr[1] = "soon";
        check(!run(str, NextTurnPreview.MODE_ALWAYS).visible(), "unreadable string: hidden");
        str.mDistanceStr[1] = null;
        check(!run(str, NextTurnPreview.MODE_ALWAYS).visible(), "no string: hidden");

        // Rounded strings never re-arm the latch: 3 -> 2 mi is a 33 % "change".
        RouteGuidance.State rounded = route(ManeuverMapper.MT_RIGHT_TURN, 90, ManeuverMapper.MT_LEFT_TURN, -90, 300, -1);
        rounded.mDistanceStr[1] = "3 mi";                 // 300 + 4828 m at 31 m/s = 165 s
        NextTurnPreview.Tracker t = new NextTurnPreview.Tracker();
        eq("string pair close", NextTurnPreview.STATE_CLOSE, run(t, rounded, NextTurnPreview.MODE_ALWAYS, 3100, true).state);
        rounded.mDistanceStr[1] = "2 mi";
        rounded.distManeuverM = 9000;                     // 12.2 km = 394 s: far if re-armed
        eq("rounding does not re-arm", NextTurnPreview.STATE_CLOSE,
            run(t, rounded, NextTurnPreview.MODE_ALWAYS, 3100, true).state);
        eq("a fresh tracker would say far", NextTurnPreview.STATE_FAR,
            run(new NextTurnPreview.Tracker(), rounded, NextTurnPreview.MODE_ALWAYS, 3100, true).state);
        rounded.mVer[1] = 12;
        eq("a new pair re-arms", NextTurnPreview.STATE_FAR,
            run(t, rounded, NextTurnPreview.MODE_ALWAYS, 3100, true).state);

        // 1. Final arrival with no step length: DistanceRemaining - distance to the current turn.
        RouteGuidance.State end = route(ManeuverMapper.MT_RIGHT_TURN, 90,
            ManeuverMapper.MT_ARRIVE_AT_DESTINATION, -1, 300, -1);
        end.distDestM = 450;
        p = run(end, NextTurnPreview.MODE_ALWAYS);
        eq("arrival from the destination distance", NextTurnPreview.KIND_ARRIVAL, p.kind);
        eq("arrival text is the destination distance", "450 m", p.text);
        eq("150 m to the end is a tight pair", NextTurnPreview.STATE_CLOSE, p.state);
        eq("gapM", 150, NextTurnPreview.gapM(end, 1, NextTurnPreview.KIND_ARRIVAL));
        end.distDestM = 300;
        check(!run(end, NextTurnPreview.MODE_ALWAYS).visible(), "destination not past the turn: hidden");
        end.distDestM = -1;
        check(!run(end, NextTurnPreview.MODE_ALWAYS).visible(), "unknown destination distance: hidden");
        end.distDestM = 450;
        end.maneuverOrder = new int[] { 0, 1, 2 };
        check(!run(end, NextTurnPreview.MODE_ALWAYS).visible(), "waypoint arrival with more after it: hidden");
        end.maneuverOrder = new int[] { 0, 1 };
        end.mDistanceStr[1] = "100 m";
        eq("arrival string beats the destination", "400 m", run(end, NextTurnPreview.MODE_ALWAYS).text);

        // Out-of-range lengths from iOS never overflow ahead + gap into a negative distance.
        RouteGuidance.State huge = route(ManeuverMapper.MT_RIGHT_TURN, 90, ManeuverMapper.MT_LEFT_TURN, -90,
            300, Integer.MAX_VALUE);
        eq("a step over 1000 km is not a step", -1, NextTurnPreview.gapM(huge, 1, NextTurnPreview.KIND_ARROW));
        check(!run(huge, NextTurnPreview.MODE_ALWAYS).visible(), "a step over 1000 km: hidden");
        huge.mDistance[1] = 500;
        huge.distManeuverM = Integer.MAX_VALUE;
        p = run(huge, NextTurnPreview.MODE_ALWAYS);
        check(p.visible() && p.text.length() > 0 && p.text.charAt(0) != '-',
            "a huge distance ahead must show a positive distance: " + p.text);

        RouteGuidance.State turn = route(ManeuverMapper.MT_RIGHT_TURN, 90, ManeuverMapper.MT_LEFT_TURN, -90, 300, -1);
        turn.distDestM = 450;
        check(!run(turn, NextTurnPreview.MODE_ALWAYS).visible(), "destination gap is only for the arrival");
    }

    private static void joined() {
        // 200 m gap: joined, and the following turn's mapping rides along.
        RouteGuidance.State pair = route(ManeuverMapper.MT_RIGHT_TURN, 90, ManeuverMapper.MT_LEFT_TURN, -90, 8000, 200);
        NextTurnPreview.Tracker t = new NextTurnPreview.Tracker();
        NextTurnPreview p = t.update(pair, NextTurnPreview.MODE_CLOSE, 500, 400, 0L, true,
            ManeuverMapper.DRIVING_SIDE_RIGHT);
        check(p.join != null, "200 m gap joins");
        eq("joined pair is close", NextTurnPreview.STATE_CLOSE, p.state);
        eq("joined icon", RendererMapper.ICON_TURN, p.join.icon);
        eq("joined angle (half-degrees)", -180, p.join.exitAngle);
        check(p.same(t.update(pair, NextTurnPreview.MODE_CLOSE, 500, 400, 0L, true,
            ManeuverMapper.DRIVING_SIDE_RIGHT)), "same joined pair, no resend");

        // 201 m at 4 m/s is 50 s: not joined; 300 m at 25 m/s is 12 s: joined.
        pair.mDistance[1] = 201;
        check(new NextTurnPreview.Tracker().update(pair, NextTurnPreview.MODE_ALWAYS, 400, 400, 0L, true,
            ManeuverMapper.DRIVING_SIDE_RIGHT).join == null, "201 m slow: card only");
        pair.mDistance[1] = 300;
        check(new NextTurnPreview.Tracker().update(pair, NextTurnPreview.MODE_ALWAYS, 2500, 2500, 0L, true,
            ManeuverMapper.DRIVING_SIDE_RIGHT).join != null, "300 m at 25 m/s (12 s) joins");
        pair.mDistance[1] = 375;
        check(new NextTurnPreview.Tracker().update(pair, NextTurnPreview.MODE_ALWAYS, 2500, 2500, 0L, true,
            ManeuverMapper.DRIVING_SIDE_RIGHT).join != null, "375 m at 25 m/s (15 s) joins");
        pair.mDistance[1] = 376;
        check(new NextTurnPreview.Tracker().update(pair, NextTurnPreview.MODE_ALWAYS, 2500, 2500, 0L, true,
            ManeuverMapper.DRIVING_SIDE_RIGHT).join == null, "376 m at 25 m/s: card only");

        // Latched: slowing down after joining keeps the pair joined; a new pair re-arms.
        NextTurnPreview.Tracker l = new NextTurnPreview.Tracker();
        pair.mDistance[1] = 300;
        check(l.update(pair, NextTurnPreview.MODE_CLOSE, 2500, 2500, 0L, true,
            ManeuverMapper.DRIVING_SIDE_RIGHT).join != null, "latch: joined at speed");
        check(l.update(pair, NextTurnPreview.MODE_CLOSE, 400, 400, 1000L, true,
            ManeuverMapper.DRIVING_SIDE_RIGHT).join != null, "latch: still joined when slow");
        pair.mVer[1] = 12;
        check(l.update(pair, NextTurnPreview.MODE_CLOSE, 400, 400, 2000L, true,
            ManeuverMapper.DRIVING_SIDE_RIGHT).join == null, "new pair re-arms");
        pair.mDistance[1] = 150;
        check(!l.update(pair, NextTurnPreview.MODE_OFF, -1, -1, 3000L, true,
            ManeuverMapper.DRIVING_SIDE_RIGHT).visible(), "Off: nothing joins");

        // Wire: payload[22..45] = pkt[24..47].
        RendererMapper.Mapping m = new RendererMapper.Mapping();
        m.icon = RendererMapper.ICON_ROUNDABOUT; m.direction = -1; m.exitAngle = -270;
        m.drivingSide = ManeuverMapper.DRIVING_SIDE_LEFT; m.snapToRoad = false;
        m.junctionAngles = new int[] { -180, 0, 180, 90, 1, 2, 3, 4, 5, 6 };
        NextTurnPreview j = new NextTurnPreview(NextTurnPreview.STATE_CLOSE, NextTurnPreview.KIND_ROUNDABOUT,
            -3, NextTurnPreview.CORNER_LEFT, "200 m", 1, m);
        byte[] b = RendererServer.thenPacket(j);
        eq("joined flags", 3, b[24]);
        eq("exit angle in degrees", -135, (short) (((b[25] & 0xff) << 8) | (b[26] & 0xff)));
        eq("junction count capped", 8, b[27]);
        eq("junction 0", -90, (short) (((b[28] & 0xff) << 8) | (b[29] & 0xff)));
        eq("junction 3", 45, (short) (((b[34] & 0xff) << 8) | (b[35] & 0xff)));
        eq("icon", RendererMapper.ICON_ROUNDABOUT, b[44]);
        eq("direction (signed)", -1, b[45]);
        eq("driving side present, left", 0x81, b[46] & 0xff);
        eq("BAP geometry (no snap)", 1, b[47]);
        m.snapToRoad = true; m.drivingSide = ManeuverMapper.DRIVING_SIDE_RIGHT; m.junctionAngles = null;
        b = RendererServer.thenPacket(j);
        eq("snap to road", 0, b[47]);
        eq("driving side present, right", 0x80, b[46] & 0xff);
        eq("no junctions", 0, b[27]);
        check(!j.same(new NextTurnPreview(2, 1, -3, 0, "200 m", 1)), "joined differs from the card");
        RendererMapper.Mapping m2 = new RendererMapper.Mapping();
        m2.icon = m.icon; m2.direction = m.direction; m2.exitAngle = m.exitAngle;
        m2.drivingSide = m.drivingSide; m2.snapToRoad = m.snapToRoad;
        check(j.same(new NextTurnPreview(2, 1, -3, 0, "200 m", 1, m2)), "same joined mapping");
        m2.junctionAngles = new int[] { 0 };
        check(!j.same(new NextTurnPreview(2, 1, -3, 0, "200 m", 1, m2)), "junctions differ");
    }

    public static void main(String[] args) {
        formatting();
        helpers();
        selection();
        latch();
        packet();
        tight();
        joined();
        stopped();
        traffic();
        parsing();
        fallbacks();
        System.out.println("NextTurnPreviewTest: PASS (" + checks + " checks; selection, timing, latch, glyph, corner, units, CMD_THEN packet, 200 m pairs, joined arrow, stop hysteresis, traffic speed, display strings, arrival gap)");
    }
}
