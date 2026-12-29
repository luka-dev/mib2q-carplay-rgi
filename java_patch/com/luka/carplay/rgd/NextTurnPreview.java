/*
 * NextTurnPreview - the "then" chip for the maneuver after the current one (#232).
 *
 * Pure: the caller supplies route state, user mode, vehicle speed and unit system.
 * The primary arrow, its progress and the HUD never read this; it only feeds the
 * renderer's CMD_THEN corner chip.
 *
 *   gap  = the road between the current maneuver and the one after it, from the first of:
 *          1. DistanceBetweenManeuver of the following list entry (iAP2 0x5202 TLV 0x05);
 *          2. that entry's display string (TLV 0x06, units TLV 0x07), e.g. "0.3" miles,
 *             for apps that leave the number empty (Google Maps sends -1/0);
 *          3. when the following entry is the final arrival: DistanceRemaining minus the
 *             distance to the current maneuver, so the last turn always has a chip.
 *          With none of them the chip stays hidden: the gap is never guessed.
 *   v    = max(traffic speed, live wheel speed), clamped to 4..31 m/s.  Traffic speed is
 *          the car's own mean speed over the last 90 s, stops included (core.TrafficSpeed),
 *          so a red light lowers it gradually; the live speed wins when accelerating
 *          away from a slow stretch.  Until 15 s of wheel data exist, the nav app's
 *          DistanceRemaining / TimeRemaining stands in for the traffic speed.
 *   t    = (distance to the current maneuver + gap) / v
 *   CLOSE (cyan) when t <= 180 s, or when the gap is at most 200 m: a back-to-back pair
 *   is shown however far off or slow it is.  Otherwise FAR (grey).
 *
 * CLOSE latches for one (current, following) pair so ETA or speed wobble cannot make the
 * chip blink; a new pair, route generation, source or a gap change above 20 % re-arms it.
 * Gaps from 2 or 3 are rounded by the app, so only a new pair re-arms those.
 *
 * Joined arrow: when the gap is at most 200 m, or the following turn comes at most 15 s
 * after the current one at v, the following maneuver's icon and geometry ride along
 * (CMD_THEN payload[22..45]) and the renderer may draw both turns as one arrow
 * (maneuver_render/joined_rule.h). A joined pair is CLOSE, and latches like CLOSE.
 *
 * Stopped (live speed <= 0.5 m/s for 2 s, until it exceeds 3 m/s) the chip shows in
 * Close turns and Always alike, grey or cyan by the same rule: a red light is the moment to look ahead.
 * Moving again, "Close turns" goes back to showing CLOSE only.
 *
 * Java 1.4 / Foundation 1.1 (no generics, no autoboxing, no enhanced for).
 */
package com.luka.carplay.rgd;

final class NextTurnPreview {
    /* User setting (CarPlay settings -> Next Turn Preview). */
    static final int MODE_OFF = 0, MODE_CLOSE = 1, MODE_ALWAYS = 2;
    /* Wire state, CMD_THEN payload[0]. */
    static final int STATE_HIDDEN = 0, STATE_FAR = 1, STATE_CLOSE = 2;
    /* Wire glyph family, payload[2]. */
    static final int KIND_ARROW = 0, KIND_ROUNDABOUT = 1, KIND_ARRIVAL = 2;
    /* Wire corner, payload[3]: the chip sits in the top corner away from the current turn. */
    static final int CORNER_LEFT = 0, CORNER_RIGHT = 1;

    static final int CLOSE_SECONDS = 180;
    static final int MIN_SPEED_CMS = 400;      /* 4 m/s, about 9 mph */
    static final int MAX_SPEED_CMS = 3100;     /* 31 m/s, about 70 mph */
    static final int DEFAULT_SPEED_CMS = 1389; /* 50 km/h when neither source is known */
    static final int RELATCH_PERCENT = 20;
    static final int TIGHT_GAP_M = 200;         /* back-to-back pair: always CLOSE */
    static final int JOIN_GAP_M = 200;          /* joined arrow: a back-to-back pair... */
    static final int JOIN_SECONDS = 15;         /* ...or the second turn this soon after the first */
    static final int JOIN_MAX_JUNCTIONS = 8;    /* CMD_THEN payload[26..41] */
    static final int STOP_ENTER_CMS = 50;      /* 0.5 m/s: creeping counts as stopped */
    static final long STOP_ENTER_MS = 2000L;   /* ...once held this long */
    static final int STOP_EXIT_CMS = 300;      /* 3 m/s, about 11 km/h: moving again */
    static final int MAX_TEXT = 16;
    /* iAP2 DisplayUnits (rgd_tlv.h DIST_UNIT_*). */
    static final int UNIT_KM = 0, UNIT_MILES = 1, UNIT_METERS = 2, UNIT_YARDS = 3, UNIT_FEET = 4;
    /* Unit lengths in 0.1 mm, so a yard and a foot stay exact. */
    private static final long[] UNIT_TENTH_MM = { 10000000L, 16093440L, 10000L, 9144L, 3048L };
    static final int MAX_PARSED_M = 1000000;   /* 1000 km: anything longer is not a step */

    static final NextTurnPreview HIDDEN =
        new NextTurnPreview(STATE_HIDDEN, KIND_ARROW, 0, CORNER_RIGHT, "");

    final int state;
    final int kind;
    /** 45-degree bucket -4..4, positive = right, as the lane glyphs. */
    final int direction;
    final int corner;
    final String text;
    /** Wire payload[21]: roundabout circulation, 1 = left-hand traffic (clockwise). 0 otherwise. */
    final int leftHand;
    /** The following maneuver, to be drawn joined to the current arrow; null when not. */
    final RendererMapper.Mapping join;

    NextTurnPreview(int state, int kind, int direction, int corner, String text) {
        this(state, kind, direction, corner, text, 0);
    }

    NextTurnPreview(int state, int kind, int direction, int corner, String text, int leftHand) {
        this(state, kind, direction, corner, text, leftHand, null);
    }

    NextTurnPreview(int state, int kind, int direction, int corner, String text, int leftHand,
                    RendererMapper.Mapping join) {
        this.state = state;
        this.kind = kind;
        this.direction = direction;
        this.corner = corner;
        this.text = text == null ? "" : text;
        this.leftHand = leftHand == 1 ? 1 : 0;
        this.join = join;
    }

    boolean visible() { return state != STATE_HIDDEN; }

    boolean same(NextTurnPreview o) {
        return o != null && o.state == state && o.kind == kind && o.direction == direction
            && o.corner == corner && o.text.equals(text) && o.leftHand == leftHand
            && sameJoin(o.join, join);
    }

    private static boolean sameJoin(RendererMapper.Mapping a, RendererMapper.Mapping b) {
        if (a == null || b == null) return a == b;
        if (a.icon != b.icon || a.direction != b.direction || a.exitAngle != b.exitAngle
                || a.drivingSide != b.drivingSide || a.snapToRoad != b.snapToRoad) return false;
        int na = a.junctionAngles == null ? 0 : a.junctionAngles.length;
        int nb = b.junctionAngles == null ? 0 : b.junctionAngles.length;
        if (na != nb) return false;
        for (int i = 0; i < na; i++) if (a.junctionAngles[i] != b.junctionAngles[i]) return false;
        return true;
    }

    public String toString() {
        if (state == STATE_HIDDEN) return "then=hidden";
        return "then=" + (state == STATE_CLOSE ? "close" : "far") + " kind=" + kind
            + " dir=" + direction + " corner=" + (corner == CORNER_LEFT ? "left" : "right")
            + " text=" + text + (leftHand == 1 ? " lht" : "")
            + (join != null ? " joined=" + join.icon + "/" + join.exitAngle / 2 : "");
    }

    /* ============================================================
     * Pure helpers
     * ============================================================ */

    /** Signed degrees -> 45-degree bucket, identical to lane_panel.cpp bucket(). */
    static int bucket(int degrees) {
        if (degrees < -180 || degrees > 180) return 0;
        return degrees >= 0 ? (degrees + 22) / 45 : -((-degrees + 22) / 45);
    }

    /** Speed estimate in cm/s: max(traffic speed, live speed); the route average replaces
     *  an unknown (-1) traffic speed. */
    static int speedCms(int distDestM, long timeRemainingSeconds, int vehicleSpeedCms,
                        int trafficSpeedCms) {
        long average = trafficSpeedCms;
        if (average < 0 && distDestM > 0 && timeRemainingSeconds > 0)
            average = (distDestM * 100L) / timeRemainingSeconds;
        long v = average > vehicleSpeedCms ? average : vehicleSpeedCms;
        if (v < 0) return DEFAULT_SPEED_CMS;   /* nothing known; a known 0 is a crawl, below */
        if (v < MIN_SPEED_CMS) return MIN_SPEED_CMS;
        if (v > MAX_SPEED_CMS) return MAX_SPEED_CMS;
        return (int) v;
    }

    /** True when `meters` at `speedCms` takes at most CLOSE_SECONDS. */
    static boolean within(int meters, int speedCms) {
        return meters > 0 && meters * 100L <= (long) CLOSE_SECONDS * speedCms;
    }

    /**
     * Cluster-sized distance text in the glyph set "0-9 . k m i" plus space.
     * Metric: 10 m steps below 100 m, 50 m steps below 1 km, one decimal below 10 km.
     * Imperial: one decimal below 10 mi (never below 0.1 mi), whole miles above.
     */
    static String formatDistance(int meters, boolean metric) {
        if (meters <= 0) return "";
        if (metric) {
            if (meters < 95) return (meters < 10 ? 10 : (meters + 5) / 10 * 10) + " m";
            if (meters < 975) return ((meters + 25) / 50 * 50) + " m";
            int tenths = (meters + 50) / 100;
            if (tenths < 100) return (tenths / 10) + "." + (tenths % 10) + " km";
            return ((meters + 500) / 1000) + " km";
        }
        long tenths = (meters * 10000L + 804672L) / 1609344L;   /* 1 mi = 1609.344 m */
        if (tenths < 1) tenths = 1;
        if (tenths < 100) return (tenths / 10) + "." + (tenths % 10) + " mi";
        return ((meters * 10000L + 8046720L) / 16093440L) + " mi";
    }

    /** Glyph family and direction bucket for a renderer mapping; null when not worth a chip. */
    static int[] glyph(RendererMapper.Mapping m) {
        if (m == null) return null;
        int degrees = m.exitAngle / 2;
        switch (m.icon) {
            case RendererMapper.ICON_ARRIVED:
                return new int[] { KIND_ARRIVAL, 0 };
            case RendererMapper.ICON_ROUNDABOUT:
            case RendererMapper.ICON_ROUNDABOUT_EXIT:
                return new int[] { KIND_ROUNDABOUT, bucket(degrees) };
            case RendererMapper.ICON_EXIT:
            case RendererMapper.ICON_LANE_CHANGE:
            case RendererMapper.ICON_MERGE:
                if (m.direction != 0) return new int[] { KIND_ARROW, m.direction > 0 ? 1 : -1 };
                return new int[] { KIND_ARROW, bucket(degrees) };
            case RendererMapper.ICON_TURN:
            case RendererMapper.ICON_UTURN:
                return new int[] { KIND_ARROW, bucket(degrees) };
            default:
                return null; /* NONE / APPROACH: "then continue" adds nothing */
        }
    }

    /** Side of the current turn: +1 right, -1 left, 0 straight/unknown. */
    static int side(RendererMapper.Mapping m) {
        if (m == null) return 0;
        switch (m.icon) {
            case RendererMapper.ICON_EXIT:
            case RendererMapper.ICON_LANE_CHANGE:
            case RendererMapper.ICON_MERGE:
                if (m.direction != 0) return m.direction > 0 ? 1 : -1;
                break;
            case RendererMapper.ICON_TURN:
            case RendererMapper.ICON_UTURN:
            case RendererMapper.ICON_ROUNDABOUT:
            case RendererMapper.ICON_ROUNDABOUT_EXIT:
                break;
            default:
                return 0;
        }
        int b = bucket(m.exitAngle / 2);
        return b > 0 ? 1 : b < 0 ? -1 : 0;
    }

    /** Away from the current turn; for a straight current maneuver, toward the next one. */
    static int corner(int currentSide, int nextDirection) {
        if (currentSide > 0) return CORNER_LEFT;
        if (currentSide < 0) return CORNER_RIGHT;
        return nextDirection < 0 ? CORNER_LEFT : CORNER_RIGHT;
    }

    /** Road from the current maneuver to the following one, in metres; -1 when unknown. */
    static int gapM(RouteGuidance.State s, int next, int kind) {
        int gap = s.mDistance[next];
        /* Like a parsed string, anything over MAX_PARSED_M is not a step; it also keeps
         * ahead + gap far from int overflow. */
        if (gap > 0) return gap <= MAX_PARSED_M ? gap : -1;
        gap = parseDistanceM(s.mDistanceStr[next], s.mDistanceUnits[next]);
        if (gap > 0) return gap;
        /* Only for the route's end: a waypoint arrival is followed by more entries, and its
         * DistanceRemaining may reach past it. */
        if (kind == KIND_ARRIVAL && s.maneuverOrder != null && s.maneuverOrder.length == 2
                && s.distManeuverM >= 0 && s.distDestM > s.distManeuverM
                && s.distDestM - s.distManeuverM <= MAX_PARSED_M)
            return s.distDestM - s.distManeuverM;
        return -1;
    }

    /**
     * Metres in an app's distance string, -1 when it holds none.  units is the iAP2
     * DisplayUnits value; when it is missing the string's own suffix decides (km, mi, m,
     * yd, ft and the Russian forms).  Accepts "0.3", "0,3 km", "1,200 ft", "1 200 m",
     * "1.500 m" and the fractions 1/4, 1/2, 3/4 ("1\u00bd mi", "2 \u00bd mi", "2 1/2 mi").
     * Digits of other scripts (Arabic-Indic and so on) read as their ASCII values.  A lone separator followed
     * by exactly three digits groups thousands for m, yd and ft and is a decimal point
     * for km and mi.
     */
    static int parseDistanceM(String str, int units) {
        if (str == null) return -1;
        str = asciiDigits(str);
        int n = str.length(), i = 0;
        while (i < n && !numberStart(str.charAt(i))) i++;
        if (i == n) return -1;
        StringBuffer run = new StringBuffer();
        if (i > 0) {
            char before = str.charAt(i - 1);
            if (before == '-' || before == '\u2212') return -1;     /* a negative is no distance */
            if (before == '.' || before == ',') run.append('0').append(before);   /* ".5 mi" */
        }
        int quarters = 0;
        for (; i < n; i++) {
            char c = str.charAt(i);
            if (c >= '0' && c <= '9' || c == '.' || c == ',') {
                /* "1/2", "1/4", "3/4": a fraction, alone or after a space ("2 1/2 mi") */
                int q = asciiQuarters(str, i);
                if (q > 0 && (run.length() == 0 || i > 0 && isSpace(str.charAt(i - 1)))) {
                    quarters = q; i += 3; break;
                }
                run.append(c); continue;
            }
            if (isSpace(c) && i + 1 < n && run.length() > 0 && fractionQuarters(str.charAt(i + 1)) > 0)
                continue;                                    /* "2 \u00bd mi" */
            if (isSpace(c) && i + 1 < n && Character.isDigit(str.charAt(i + 1))
                    && run.length() > 0) continue;            /* "1 200": grouping */
            int q = fractionQuarters(c);
            if (q > 0) { quarters = q; i++; }
            break;
        }
        if (units < UNIT_KM || units > UNIT_FEET) units = suffixUnits(str.substring(i));
        if (units < 0) return -1;

        String digits = run.toString();
        int dot = digits.lastIndexOf('.'), comma = digits.lastIndexOf(',');
        int decimal = -1;
        if (dot >= 0 && comma >= 0) {
            decimal = dot > comma ? dot : comma;
        } else if (dot >= 0 || comma >= 0) {
            char sep = dot >= 0 ? '.' : ',';
            int at = dot >= 0 ? dot : comma;
            boolean single = digits.indexOf(sep) == at;
            boolean small = units == UNIT_METERS || units == UNIT_YARDS || units == UNIT_FEET;
            if (single && !(small && digits.length() - at - 1 == 3)) decimal = at;
        }
        long whole = 0L, milli = 0L;
        int fractionDigits = 0;
        boolean any = false;
        for (int k = 0; k < digits.length(); k++) {
            char c = digits.charAt(k);
            if (c < '0' || c > '9') continue;
            any = true;
            if (decimal >= 0 && k > decimal) {
                if (fractionDigits < 3) {
                    milli = milli * 10L + (c - '0'); fractionDigits++;
                }
            } else {
                whole = whole * 10L + (c - '0');
                if (whole > MAX_PARSED_M) return -1;
            }
        }
        if (!any && quarters == 0) return -1;
        while (fractionDigits < 3) { milli *= 10L; fractionDigits++; }
        long thousandths = whole * 1000L + milli + quarters * 250L;
        long m = (thousandths * UNIT_TENTH_MM[units] + 5000000L) / 10000000L;
        return m > 0 && m <= MAX_PARSED_M ? (int) m : -1;
    }

    /** Quarters of an ASCII fraction 1/4, 1/2 or 3/4 starting at i (not followed by a digit). */
    private static int asciiQuarters(String str, int i) {
        if (i + 2 >= str.length() || str.charAt(i + 1) != '/') return 0;
        if (i + 3 < str.length() && Character.isDigit(str.charAt(i + 3))) return 0;
        char a = str.charAt(i), b = str.charAt(i + 2);
        return a == '1' && b == '4' ? 1 : a == '1' && b == '2' ? 2 : a == '3' && b == '4' ? 3 : 0;
    }

    /** Other scripts' digits (Arabic-Indic and so on) as ASCII; the Arabic decimal and
     *  thousands separators as '.' and ','. */
    private static String asciiDigits(String str) {
        StringBuffer out = null;
        for (int k = 0; k < str.length(); k++) {
            char c = str.charAt(k), r = c;
            if (c > 0x7f) {
                int d = Character.isDigit(c) ? Character.digit(c, 10) : -1;
                if (d >= 0) r = (char) ('0' + d);
                else if (c == '\u066b') r = '.';
                else if (c == '\u066c') r = ',';
            }
            if (r != c && out == null) out = new StringBuffer(str.substring(0, k));
            if (out != null) out.append(r);
        }
        return out == null ? str : out.toString();
    }

    private static boolean numberStart(char c) {
        return c >= '0' && c <= '9' || fractionQuarters(c) > 0;
    }

    private static boolean isSpace(char c) {
        return c == ' ' || c == '\u00a0' || c == '\u202f' || c == '\u2009';
    }

    private static int fractionQuarters(char c) {
        return c == '\u00bc' ? 1 : c == '\u00bd' ? 2 : c == '\u00be' ? 3 : 0;
    }

    /** DisplayUnits from the unit written after the number, -1 when there is none. */
    static int suffixUnits(String tail) {
        int k = 0;
        while (k < tail.length() && (tail.charAt(k) <= ' ' || isSpace(tail.charAt(k)))) k++;
        String t = tail.substring(k).toLowerCase();   /* trim() keeps no-break spaces */
        if (t.startsWith("km") || t.startsWith("\u043a\u043c")) return UNIT_KM;        /* км */
        if (t.startsWith("min") || t.startsWith("\u043c\u0438\u043d")) return -1;      /* minutes (мин) */
        if (t.startsWith("mi") || t.startsWith("\u043c\u0438")) return UNIT_MILES;     /* ми(ля) */
        if (t.startsWith("yd") || t.startsWith("yard")) return UNIT_YARDS;
        if (t.startsWith("ft") || t.startsWith("feet") || t.startsWith("foot")
                || t.startsWith("\u0444\u0443\u0442")) return UNIT_FEET;                   /* фут */
        if (t.startsWith("m") || t.startsWith("\u043c")) return UNIT_METERS;            /* м */
        return -1;
    }

    /* ============================================================
     * Stateful latch, owned by BAPBridge (one per bridge).
     * ============================================================ */

    static final class Tracker {
        private int curSlot = -1, curVer = -1, nextSlot = -1, nextVer = -1;
        private long generation = Long.MIN_VALUE, source = Long.MIN_VALUE;
        private int latchedGap = -1;
        private boolean latchedClose, latchedJoin;
        /* Vehicle state, independent of the route pair: never cleared by reset(). */
        private boolean stopped;
        private long slowSince = -1L;

        /** Stop hysteresis; an unknown speed (-1) counts as moving. */
        boolean stopped(int vehicleSpeedCms, long nowMs) {
            if (vehicleSpeedCms < 0 || vehicleSpeedCms > STOP_EXIT_CMS) {
                stopped = false; slowSince = -1L;
            } else if (vehicleSpeedCms <= STOP_ENTER_CMS) {
                if (slowSince < 0L || nowMs < slowSince) slowSince = nowMs;
                if (nowMs - slowSince >= STOP_ENTER_MS) stopped = true;
            } else {
                slowSince = -1L;    /* 0.5..3 m/s: keep the current state */
            }
            return stopped;
        }

        void reset() {
            curSlot = curVer = nextSlot = nextVer = latchedGap = -1;
            generation = source = Long.MIN_VALUE;
            latchedClose = latchedJoin = false;
        }

        NextTurnPreview update(RouteGuidance.State s, int mode, int vehicleSpeedCms,
                               int trafficSpeedCms, long nowMs,
                               boolean metric, int fallbackDrivingSide) {
            boolean standing = stopped(vehicleSpeedCms, nowMs);
            if (s == null || mode == MODE_OFF) { reset(); return HIDDEN; }
            ManeuverPresentation current = ManeuverPresentation.resolveSlot(
                s, ManeuverPresentation.currentSlot(s), fallbackDrivingSide);
            int next = ManeuverPresentation.followingSlot(s);
            if (!current.hasManeuver() || next < 0) { reset(); return HIDDEN; }
            ManeuverPresentation following =
                ManeuverPresentation.resolveSlot(s, next, fallbackDrivingSide);
            if (!following.hasManeuver()) { reset(); return HIDDEN; }

            RendererMapper.Mapping cur = RendererMapper.map(current, s.mJunctionAngles[current.slot]);
            if (cur.icon == RendererMapper.ICON_ARRIVED) { reset(); return HIDDEN; }
            RendererMapper.Mapping nextMap = RendererMapper.map(following, s.mJunctionAngles[next]);
            int[] g = glyph(nextMap);
            int ahead = s.distManeuverM;
            if (g == null || ahead < 0) { reset(); return HIDDEN; }
            boolean exact = s.mDistance[next] > 0;
            int gap = gapM(s, next, g[0]);
            if (gap <= 0) { reset(); return HIDDEN; }

            int curV = s.mVer[current.slot], nextV = s.mVer[next];
            boolean samePair = curSlot == current.slot && curVer == curV
                && nextSlot == next && nextVer == nextV
                && generation == s.routeGeneration && source == s.sourceRevision;
            boolean gapMoved = exact && latchedGap > 0
                && Math.abs(gap - latchedGap) * 100L > (long) latchedGap * RELATCH_PERCENT;
            if (!samePair || gapMoved) {
                curSlot = current.slot; curVer = curV; nextSlot = next; nextVer = nextV;
                generation = s.routeGeneration; source = s.sourceRevision;
                latchedGap = gap;
                latchedClose = latchedJoin = false;
            }
            int total = (int) Math.min((long) ahead + gap, 2L * MAX_PARSED_M);
            if (!latchedJoin || !latchedClose) {
                int v = speedCms(s.distDestM, s.timeRemainingSeconds,
                    vehicleSpeedCms, trafficSpeedCms);
                if (!latchedJoin && (gap <= JOIN_GAP_M || gap * 100L <= (long) JOIN_SECONDS * v))
                    latchedJoin = latchedClose = true;
                if (!latchedClose && (gap <= TIGHT_GAP_M || within(total, v)))
                    latchedClose = true;
            }

            int state = latchedClose ? STATE_CLOSE : STATE_FAR;
            if (mode == MODE_CLOSE && state != STATE_CLOSE && !standing) return HIDDEN;
            String text = formatDistance(total, metric);
            if (text.length() > MAX_TEXT) text = "";
            int leftHand = g[0] == KIND_ROUNDABOUT
                && nextMap.drivingSide == ManeuverMapper.DRIVING_SIDE_LEFT ? 1 : 0;
            return new NextTurnPreview(state, g[0], g[1], corner(side(cur), g[1]), text, leftHand,
                latchedJoin ? nextMap : null);
        }
    }
}
