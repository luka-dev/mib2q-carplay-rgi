/*
 * JoinedTurn (#232): when the following turn is close, the pair, its latch, the gap
 * sources and the CMD_JOINED wire packet.  Host only; no stock HMI classes.
 */
package com.luka.carplay.rgd;

public final class JoinedTurnTest {
    private static int checks;

    private static void check(boolean ok, String what) {
        if (!ok) throw new AssertionError(what);
        checks++;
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

    private static RouteGuidance.State rightThenLeft(int gap) {
        return route(ManeuverMapper.MT_RIGHT_TURN, 90, ManeuverMapper.MT_LEFT_TURN, -90, 300, gap);
    }

    private static JoinedTurn run(JoinedTurn.Tracker t, RouteGuidance.State s, boolean on, int speedCms) {
        ManeuverPresentation current = ManeuverPresentation.resolve(s, true, ManeuverMapper.DRIVING_SIDE_RIGHT);
        return t.update(s, current, on, speedCms, ManeuverMapper.DRIVING_SIDE_RIGHT);
    }

    private static JoinedTurn run(RouteGuidance.State s, int speedCms) {
        return run(new JoinedTurn.Tracker(), s, true, speedCms);
    }

    private static JoinedTurn run(RouteGuidance.State s) { return run(s, -1); }

    private static void speed() {
        eq("route average", 2000, JoinedTurn.speedCms(50000, 2500, -1));
        eq("live speed wins", 2500, JoinedTurn.speedCms(50000, 2500, 2500));
        eq("stopped: crawl clamp, not the route average", JoinedTurn.MIN_SPEED_CMS,
            JoinedTurn.speedCms(50000, 2500, 0));
        eq("stopped, nothing else known: crawl clamp", JoinedTurn.MIN_SPEED_CMS, JoinedTurn.speedCms(-1, -1, 0));
        eq("slow clamp", JoinedTurn.MIN_SPEED_CMS, JoinedTurn.speedCms(1000, 2500, -1));
        eq("fast clamp", JoinedTurn.MAX_SPEED_CMS, JoinedTurn.speedCms(500000, 2500, 5000));
        eq("nothing known", JoinedTurn.DEFAULT_SPEED_CMS, JoinedTurn.speedCms(-1, -1, -1));
        eq("zero time", JoinedTurn.DEFAULT_SPEED_CMS, JoinedTurn.speedCms(5000, 0, -1));

        eq("gap limit", 200, JoinedTurn.JOIN_GAP_M);
        eq("time limit", 15, JoinedTurn.JOIN_SECONDS);
        check(JoinedTurn.soon(200, JoinedTurn.MIN_SPEED_CMS), "200 m joins at any speed");
        check(JoinedTurn.soon(1, JoinedTurn.MIN_SPEED_CMS), "1 m joins");
        check(!JoinedTurn.soon(201, JoinedTurn.MIN_SPEED_CMS), "201 m at 4 m/s (50 s) does not");
        check(JoinedTurn.soon(375, 2500), "375 m at 25 m/s is 15 s exactly");
        check(!JoinedTurn.soon(376, 2500), "376 m at 25 m/s is past 15 s");
        check(JoinedTurn.soon(465, JoinedTurn.MAX_SPEED_CMS), "465 m at 31 m/s (a highway exit)");
        check(!JoinedTurn.soon(0, 2500), "no gap never joins");
        check(!JoinedTurn.soon(-1, 2500), "unknown gap never joins");
    }

    private static void selection() {
        JoinedTurn j = run(rightThenLeft(200));
        check(j.joined(), "right, then left 200 m later: joined");
        eq("current icon", RendererMapper.ICON_TURN, j.first.icon);
        eq("current angle (half-degrees)", 180, j.first.exitAngle);
        eq("following icon", RendererMapper.ICON_TURN, j.next.icon);
        eq("following angle (half-degrees)", -180, j.next.exitAngle);
        check(!run(new JoinedTurn.Tracker(), rightThenLeft(200), false, -1).joined(), "Off: never joined");

        check(!run(rightThenLeft(201), JoinedTurn.MIN_SPEED_CMS).joined(), "201 m at 4 m/s: normal arrow");
        check(run(rightThenLeft(300), 2500).joined(), "300 m at 25 m/s (12 s): joined");
        check(!run(rightThenLeft(376), 2500).joined(), "376 m at 25 m/s: normal arrow");
        check(!run(rightThenLeft(5000), JoinedTurn.MAX_SPEED_CMS).joined(), "5 km: normal arrow");
        check(!run(rightThenLeft(-1)).joined(), "unknown gap (-1) is never guessed");
        check(!run(rightThenLeft(0)).joined(), "zero gap is never guessed");

        RouteGuidance.State single = rightThenLeft(150);
        single.maneuverOrder = new int[] { 0 };
        check(!run(single).joined(), "no following entry");
        check(!run(route(ManeuverMapper.MT_ARRIVE_AT_DESTINATION, -1, ManeuverMapper.MT_LEFT_TURN, -90, 300, 150))
            .joined(), "nothing joins after the arrival");
        check(!run(route(ManeuverMapper.MT_RIGHT_TURN, 90, ManeuverMapper.MT_FOLLOW_ROAD, -1, 300, 150))
            .joined(), "'then continue' adds nothing");
        check(!run(route(ManeuverMapper.MT_RIGHT_TURN, 90, ManeuverMapper.MT_NOT_SET, -1, 300, 150))
            .joined(), "unfilled following slot");

        j = run(route(ManeuverMapper.MT_RIGHT_TURN, 90, ManeuverMapper.MT_ARRIVE_AT_DESTINATION, -1, 300, 150));
        check(j.joined() && j.next.icon == RendererMapper.ICON_ARRIVED, "a turn into the destination joins");

        RouteGuidance.State ring = route(ManeuverMapper.MT_RIGHT_TURN, 90, ManeuverMapper.MT_ROUNDABOUT_EXIT_2, 0,
            300, 150);
        ring.mJunctionType[1] = 1;
        j = run(ring);
        check(j.joined() && j.next.icon == RendererMapper.ICON_ROUNDABOUT, "a turn into a roundabout joins");

        // The renderer (joined_rule.h) decides what reads as one arrow; Java only says "close".
        j = run(route(ManeuverMapper.MT_U_TURN, -1, ManeuverMapper.MT_U_TURN, -1, 300, 150));
        check(j.joined(), "Java sends a U-turn pair; the renderer refuses it");
    }

    private static void latch() {
        JoinedTurn.Tracker t = new JoinedTurn.Tracker();
        RouteGuidance.State s = rightThenLeft(300);
        check(run(t, s, true, 2500).joined(), "joined at 25 m/s");
        check(run(t, s, true, JoinedTurn.MIN_SPEED_CMS).joined(), "slowing down keeps the pair joined");
        check(run(t, s, true, -1).joined(), "losing the speed keeps it");
        check(run(t, s, true, 2500).same(run(t, s, true, 2500)), "same pair, no resend");

        s.mDistance[1] = 350;      // +17 %: still the same pair
        check(run(t, s, true, JoinedTurn.MIN_SPEED_CMS).joined(), "small gap change keeps the latch");
        s.mDistance[1] = 380;      // +27 %: a reroute re-arms, and 380 m at 4 m/s is far
        check(!run(t, s, true, JoinedTurn.MIN_SPEED_CMS).joined(), "large gap change re-arms");

        s.mDistance[1] = 150;
        check(run(t, s, true, -1).joined(), "joined again");
        s.mDistance[1] = 300; s.mVer[1] = 12;
        check(!run(t, s, true, JoinedTurn.MIN_SPEED_CMS).joined(), "new following maneuver re-arms");
        check(run(t, s, true, 2500).joined(), "and joins at speed");
        s.routeGeneration = 2;
        check(!run(t, s, true, JoinedTurn.MIN_SPEED_CMS).joined(), "new route generation re-arms");
        check(run(t, s, true, 2500).joined(), "joined");
        s.sourceRevision = 7;
        check(!run(t, s, true, JoinedTurn.MIN_SPEED_CMS).joined(), "new nav source re-arms");

        check(run(t, s, true, 2500).joined(), "joined");
        check(!run(t, s, false, 2500).joined(), "Off drops it");
        check(!run(t, s, true, JoinedTurn.MIN_SPEED_CMS).joined(), "and re-enabling starts unlatched");
    }

    private static void fallbacks() {
        // 2. Google-style: no number, display string present.
        RouteGuidance.State str = rightThenLeft(-1);
        str.mDistanceStr[1] = "0.1";
        str.mDistanceUnits[1] = JoinedTurn.UNIT_MILES;
        check(run(str).joined(), "display string (161 m) stands in for a missing number");
        str.mDistance[1] = 0;
        check(run(str).joined(), "0 is missing too");
        str.mDistance[1] = 2000;
        check(!run(str).joined(), "a real number beats the string");
        str.mDistance[1] = -1; str.mDistanceStr[1] = "soon";
        check(!run(str).joined(), "unreadable string: normal arrow");
        str.mDistanceStr[1] = null;
        check(!run(str).joined(), "no string: normal arrow");

        // Rounded strings never re-arm the latch: 0.2 -> 0.3 mi is a 50 % "change".
        RouteGuidance.State rounded = rightThenLeft(-1);
        rounded.mDistanceStr[1] = "0.2 mi";           // 322 m at 25 m/s = 13 s
        JoinedTurn.Tracker t = new JoinedTurn.Tracker();
        check(run(t, rounded, true, 2500).joined(), "string pair joins");
        rounded.mDistanceStr[1] = "0.3 mi";           // 483 m = 19 s if re-armed
        check(run(t, rounded, true, 2500).joined(), "rounding does not re-arm");
        check(!run(rounded, 2500).joined(), "a fresh tracker would refuse it");
        rounded.mVer[1] = 12;
        check(!run(t, rounded, true, 2500).joined(), "a new pair re-arms");

        // 3. Final arrival with no step length: DistanceRemaining - distance to the current turn.
        RouteGuidance.State end = route(ManeuverMapper.MT_RIGHT_TURN, 90,
            ManeuverMapper.MT_ARRIVE_AT_DESTINATION, -1, 300, -1);
        end.distDestM = 450;
        eq("gapM", 150, JoinedTurn.gapM(end, 1, true));
        check(run(end).joined(), "150 m to the destination joins");
        end.distDestM = 300;
        check(!run(end).joined(), "destination not past the turn");
        end.distDestM = -1;
        check(!run(end).joined(), "unknown destination distance");
        end.distDestM = 450;
        end.maneuverOrder = new int[] { 0, 1, 2 };
        check(!run(end).joined(), "waypoint arrival with more after it");
        end.maneuverOrder = new int[] { 0, 1 };
        end.mDistanceStr[1] = "300 m";
        eq("arrival string beats the destination", 300, JoinedTurn.gapM(end, 1, true));
        check(!run(end, JoinedTurn.MIN_SPEED_CMS).joined(), "so 300 m at 4 m/s does not join");

        RouteGuidance.State turn = rightThenLeft(-1);
        turn.distDestM = 450;
        eq("destination gap is only for the arrival", -1, JoinedTurn.gapM(turn, 1, false));
        check(!run(turn).joined(), "turn without a gap");

        RouteGuidance.State huge = rightThenLeft(Integer.MAX_VALUE);
        eq("a step over 1000 km is not a step", -1, JoinedTurn.gapM(huge, 1, false));
        check(!run(huge).joined(), "a step over 1000 km: normal arrow");
    }

    private static void parsing() {
        int KM = JoinedTurn.UNIT_KM, MI = JoinedTurn.UNIT_MILES, M = JoinedTurn.UNIT_METERS, NONE = -1;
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
                JoinedTurn.parseDistanceM((String) cases[i][0], ((Integer) cases[i][1]).intValue()));
        eq("null", -1, JoinedTurn.parseDistanceM(null, KM));
        // Every whole metre value printed as "<n> m" reads back exactly.
        for (int m = 1; m < 20000; m += 7)
            eq("round trip " + m, m, JoinedTurn.parseDistanceM(m + " m", NONE));
    }

    private static RendererMapper.Mapping mapping(int icon, int direction, int exitAngle, int side,
                                                  boolean snap, int[] junctions) {
        RendererMapper.Mapping m = new RendererMapper.Mapping();
        m.icon = icon; m.direction = direction; m.exitAngle = exitAngle;
        m.drivingSide = side; m.snapToRoad = snap; m.junctionAngles = junctions;
        return m;
    }

    private static int i16(byte[] b, int at) { return (short) (((b[at] & 0xff) << 8) | (b[at + 1] & 0xff)); }

    private static void packet() {
        // payload[n] = pkt[n + 2]; payload[0..41] is CMD_MANEUVER's layout.
        int[] roads = new int[20];
        for (int i = 0; i < roads.length; i++) roads[i] = i * 10 - 90;
        JoinedTurn j = new JoinedTurn(
            mapping(RendererMapper.ICON_TURN, 1, 180, 0, false, null),
            mapping(RendererMapper.ICON_ROUNDABOUT, -1, -270, ManeuverMapper.DRIVING_SIDE_LEFT, true, roads));
        byte[] b = RendererServer.joinedPacket(j);
        eq("size", 48, b.length);
        eq("cmd", 0x0f, b[0] & 0xff);
        eq("flags: BAP geometry + snap", 0x14, b[1] & 0xff);
        eq("following icon", RendererMapper.ICON_ROUNDABOUT, b[2]);
        eq("following direction (signed)", -1, b[3]);
        eq("following exit angle (half-degrees)", -270, i16(b, 4));
        eq("driving side", ManeuverMapper.DRIVING_SIDE_LEFT, b[6]);
        eq("junction count capped at 18", 18, b[7]);
        for (int i = 0; i < 18; i++) eq("junction " + i, roads[i], i16(b, 8 + i * 2));
        eq("current icon", RendererMapper.ICON_TURN, b[44]);
        eq("current direction", 1, b[45]);
        eq("current exit angle", 180, i16(b, 46));

        j.next.snapToRoad = false; j.next.junctionAngles = null;
        b = RendererServer.joinedPacket(j);
        eq("no snap", 0x04, b[1] & 0xff);
        eq("no junctions", 0, b[7]);
        for (int i = 8; i < 44; i++) eq("zero junction bytes " + i, 0, b[i]);

        byte[] none = RendererServer.joinedPacket(JoinedTurn.NONE);
        eq("drop cmd", 0x0f, none[0] & 0xff);
        for (int i = 1; i < 48; i++) eq("drop is all zero " + i, 0, none[i]);
        byte[] nul = RendererServer.joinedPacket(null);
        for (int i = 1; i < 48; i++) eq("null is a drop " + i, 0, nul[i]);
        check(!new JoinedTurn(null, mapping(2, 0, 0, 0, false, null)).joined(), "no current: not joined");
        check(!new JoinedTurn(mapping(2, 0, 0, 0, false, null), null).joined(), "no following: not joined");
    }

    private static void same() {
        int[] roads = { -180, 0, 90 };
        JoinedTurn a = new JoinedTurn(mapping(2, 1, 180, 0, false, null), mapping(2, -1, -180, 0, false, roads));
        check(a.same(new JoinedTurn(mapping(2, 1, 180, 0, false, null),
            mapping(2, -1, -180, 0, false, new int[] { -180, 0, 90 }))), "equal pairs");
        check(!a.same(new JoinedTurn(mapping(2, 1, 170, 0, false, null),
            mapping(2, -1, -180, 0, false, roads))), "current angle differs");
        check(!a.same(new JoinedTurn(mapping(2, 1, 180, 0, false, null),
            mapping(2, -1, -180, 0, false, new int[] { -180, 0, 80 }))), "junctions differ");
        check(!a.same(new JoinedTurn(mapping(2, 1, 180, 0, false, null),
            mapping(2, -1, -180, 0, true, roads))), "snap differs");
        check(!a.same(new JoinedTurn(mapping(2, 1, 180, 0, false, null),
            mapping(2, -1, -180, 1, false, roads))), "driving side differs");
        check(!a.same(JoinedTurn.NONE), "joined differs from none");
        check(!a.same(null), "null differs");
        check(JoinedTurn.NONE.same(new JoinedTurn(null, null)), "none equals none");
    }

    public static void main(String[] args) {
        speed();
        selection();
        latch();
        fallbacks();
        parsing();
        packet();
        same();
        System.out.println("JoinedTurnTest: PASS (" + checks + " checks; speed, 200 m / 15 s rule, latch,"
            + " display strings, arrival gap, CMD_JOINED packet)");
    }
}
