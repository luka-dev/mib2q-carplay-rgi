/*
 * NextTurnPreview (#232): following-turn selection, timing, latch, glyph, corner,
 * distance text and the CMD_THEN wire packet.  Host only; no stock HMI classes.
 */
package com.luka.carplay.rgd;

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
        return t.update(s, mode, speedCms, metric, ManeuverMapper.DRIVING_SIDE_RIGHT);
    }

    private static NextTurnPreview run(RouteGuidance.State s, int mode) {
        return run(new NextTurnPreview.Tracker(), s, mode, -1, true);
    }

    private static void formatting() {
        String[][] metric = {
            {"1", "0 m"}, {"44", "40 m"}, {"45", "50 m"}, {"94", "90 m"}, {"95", "100 m"},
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

        eq("route average", 2000, NextTurnPreview.speedCms(50000, 2500, -1));
        eq("wheel speed wins when faster", 2500, NextTurnPreview.speedCms(50000, 2500, 2500));
        eq("route covers standstill", 2000, NextTurnPreview.speedCms(50000, 2500, 0));
        eq("slow clamp", NextTurnPreview.MIN_SPEED_CMS, NextTurnPreview.speedCms(1000, 2500, -1));
        eq("fast clamp", NextTurnPreview.MAX_SPEED_CMS, NextTurnPreview.speedCms(500000, 2500, -1));
        eq("nothing known", NextTurnPreview.DEFAULT_SPEED_CMS, NextTurnPreview.speedCms(-1, -1, -1));
        eq("zero time", NextTurnPreview.DEFAULT_SPEED_CMS, NextTurnPreview.speedCms(5000, 0, -1));

        check(NextTurnPreview.within(1200, 2000), "60 s exactly is close");
        check(!NextTurnPreview.within(1201, 2000), "past 60 s is far");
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
            NextTurnPreview.MODE_ALWAYS, -1, true, ManeuverMapper.DRIVING_SIDE_LEFT).leftHand);
        eq("left-hand traffic only matters for roundabouts", 0, new NextTurnPreview.Tracker().update(
            route(ManeuverMapper.MT_RIGHT_TURN, 90, ManeuverMapper.MT_LEFT_TURN, -90, 300, 400),
            NextTurnPreview.MODE_ALWAYS, -1, true, ManeuverMapper.DRIVING_SIDE_LEFT).leftHand);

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
        RouteGuidance.State s = route(ManeuverMapper.MT_RIGHT_TURN, 90, ManeuverMapper.MT_LEFT_TURN, -90, 3000, 400);
        eq("starts far", NextTurnPreview.STATE_FAR, run(t, s, NextTurnPreview.MODE_ALWAYS, -1, true).state);
        s.distManeuverM = 700;
        eq("approach turns it close", NextTurnPreview.STATE_CLOSE, run(t, s, NextTurnPreview.MODE_ALWAYS, -1, true).state);
        s.distManeuverM = 3000;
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
        s.mVer[1] = 12; s.distManeuverM = 3000;
        eq("new following maneuver re-arms", NextTurnPreview.STATE_FAR, run(t, s, NextTurnPreview.MODE_ALWAYS, -1, true).state);
        s.distManeuverM = 700;
        run(t, s, NextTurnPreview.MODE_ALWAYS, -1, true);
        s.routeGeneration = 2; s.distManeuverM = 3000;
        eq("new route generation re-arms", NextTurnPreview.STATE_FAR, run(t, s, NextTurnPreview.MODE_ALWAYS, -1, true).state);

        // Wheel speed: 1500 m is 75 s at the 20 m/s route average, but 50 s at 30 m/s.
        RouteGuidance.State fast = route(ManeuverMapper.MT_RIGHT_TURN, 90, ManeuverMapper.MT_LEFT_TURN, -90, 1100, 400);
        eq("route average alone: far", NextTurnPreview.STATE_FAR,
            run(new NextTurnPreview.Tracker(), fast, NextTurnPreview.MODE_ALWAYS, -1, true).state);
        eq("faster wheel speed: close", NextTurnPreview.STATE_CLOSE,
            run(new NextTurnPreview.Tracker(), fast, NextTurnPreview.MODE_ALWAYS, 3000, true).state);

        // Off resets: re-enabling starts from far.
        run(t, s, NextTurnPreview.MODE_OFF, -1, true);
        check(!run(t, s, NextTurnPreview.MODE_OFF, -1, true).visible(), "off stays hidden");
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

    public static void main(String[] args) {
        formatting();
        helpers();
        selection();
        latch();
        packet();
        System.out.println("NextTurnPreviewTest: PASS (" + checks + " checks; selection, timing, latch, glyph, corner, units, CMD_THEN packet)");
    }
}
