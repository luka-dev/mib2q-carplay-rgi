/*
 * JoinedTurn - the joined arrow (#232): when the turn after the current one comes
 * straight after it, the cockpit arrow runs through both junctions.
 *
 * Pure: the caller supplies route state, the setting and the vehicle speed. The HUD and
 * BAP output never read this; it only feeds the renderer's CMD_JOINED.
 *
 *   gap  = the road between the current maneuver and the one after it, from the first of:
 *          1. DistanceBetweenManeuver of the following list entry (iAP2 0x5202 TLV 0x05);
 *          2. that entry's display string (TLV 0x06, units TLV 0x07), e.g. "0.3" miles,
 *             for apps that leave the number empty (Google Maps sends -1/0);
 *          3. when the following entry is the final arrival: DistanceRemaining minus the
 *             distance to the current maneuver.
 *          With none of them nothing joins: the gap is never guessed.
 *   v    = the live wheel speed; until it is known the nav app's DistanceRemaining /
 *          TimeRemaining, else 50 km/h; clamped to 4..31 m/s.
 *   join when gap <= 200 m, or gap / v <= 15 s (a highway exit followed by a turn).
 *
 * The decision latches for one (current, following) pair, so speed changes cannot make
 * the arrow switch back and forth; a new pair, route generation, source or a gap change
 * above 20 % (a reroute) re-arms it. Gaps from 2 or 3 are rounded by the app, so only a
 * new pair re-arms those. The renderer still decides whether the pair reads as one
 * arrow (maneuver_render/joined_rule.h); a refused pair keeps the normal arrow.
 *
 * Java 1.4 / Foundation 1.1 (no generics, no autoboxing, no enhanced for).
 */
package com.luka.carplay.rgd;

final class JoinedTurn {
    static final int JOIN_GAP_M = 200;          /* back-to-back pair */
    static final int JOIN_SECONDS = 15;         /* or the second turn this soon after the first */
    static final int MIN_SPEED_CMS = 400;       /* 4 m/s, about 9 mph */
    static final int MAX_SPEED_CMS = 3100;      /* 31 m/s, about 70 mph */
    static final int DEFAULT_SPEED_CMS = 1389;  /* 50 km/h when nothing is known */
    static final int RELATCH_PERCENT = 20;
    /* iAP2 DisplayUnits (rgd_tlv.h DIST_UNIT_*). */
    static final int UNIT_KM = 0, UNIT_MILES = 1, UNIT_METERS = 2, UNIT_YARDS = 3, UNIT_FEET = 4;
    /* Unit lengths in 0.1 mm, so a yard and a foot stay exact. */
    private static final long[] UNIT_TENTH_MM = { 10000000L, 16093440L, 10000L, 9144L, 3048L };
    static final int MAX_PARSED_M = 1000000;   /* 1000 km: anything longer is not a step */

    static final JoinedTurn NONE = new JoinedTurn(null, null);

    /** The current maneuver as sent in CMD_MANEUVER, and the one after it; null when not joined. */
    final RendererMapper.Mapping first, next;

    JoinedTurn(RendererMapper.Mapping first, RendererMapper.Mapping next) {
        this.first = next == null ? null : first;
        this.next = first == null ? null : next;
    }

    boolean joined() { return next != null; }

    boolean same(JoinedTurn o) {
        return o != null && sameMapping(o.first, first) && sameMapping(o.next, next);
    }

    static boolean sameMapping(RendererMapper.Mapping a, RendererMapper.Mapping b) {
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
        if (!joined()) return "joined=none";
        return "joined=" + first.icon + "/" + first.exitAngle / 2 + " > " + next.icon + "/" + next.exitAngle / 2;
    }

    /* ============================================================
     * Pure helpers
     * ============================================================ */

    /** Speed in cm/s: the live speed, else the route average, else 50 km/h; clamped. */
    static int speedCms(int distDestM, long timeRemainingSeconds, int vehicleSpeedCms) {
        long v = vehicleSpeedCms;
        if (v < 0 && distDestM > 0 && timeRemainingSeconds > 0)
            v = (distDestM * 100L) / timeRemainingSeconds;
        if (v < 0) return DEFAULT_SPEED_CMS;   /* nothing known; a known 0 is a crawl, below */
        if (v < MIN_SPEED_CMS) return MIN_SPEED_CMS;
        if (v > MAX_SPEED_CMS) return MAX_SPEED_CMS;
        return (int) v;
    }

    /** True when the following turn is close enough to join. */
    static boolean soon(int gapM, int speedCms) {
        return gapM > 0 && (gapM <= JOIN_GAP_M || gapM * 100L <= (long) JOIN_SECONDS * speedCms);
    }

    /** Road from the current maneuver to the following one, in metres; -1 when unknown. */
    static int gapM(RouteGuidance.State s, int next, boolean arrival) {
        int gap = s.mDistance[next];
        /* Like a parsed string, anything over MAX_PARSED_M is not a step. */
        if (gap > 0) return gap <= MAX_PARSED_M ? gap : -1;
        gap = parseDistanceM(s.mDistanceStr[next], s.mDistanceUnits[next]);
        if (gap > 0) return gap;
        /* Only for the route's end: a waypoint arrival is followed by more entries, and its
         * DistanceRemaining may reach past it. */
        if (arrival && s.maneuverOrder != null && s.maneuverOrder.length == 2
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
        private boolean latched;

        void reset() {
            curSlot = curVer = nextSlot = nextVer = latchedGap = -1;
            generation = source = Long.MIN_VALUE;
            latched = false;
        }

        /** current: the maneuver the renderer shows (BAPBridge's presentation). */
        JoinedTurn update(RouteGuidance.State s, ManeuverPresentation current, boolean on,
                          int vehicleSpeedCms, int fallbackDrivingSide) {
            if (s == null || !on || current == null || !current.hasManeuver() || current.slot < 0) {
                reset(); return NONE;
            }
            int next = ManeuverPresentation.followingSlot(s);
            if (next < 0) { reset(); return NONE; }
            ManeuverPresentation following =
                ManeuverPresentation.resolveSlot(s, next, fallbackDrivingSide);
            if (!following.hasManeuver()) { reset(); return NONE; }

            RendererMapper.Mapping cur = RendererMapper.map(current, s.mJunctionAngles[current.slot]);
            RendererMapper.Mapping nextMap = RendererMapper.map(following, s.mJunctionAngles[next]);
            if (cur.icon == RendererMapper.ICON_NONE || cur.icon == RendererMapper.ICON_ARRIVED
                    || nextMap.icon == RendererMapper.ICON_NONE
                    || nextMap.icon == RendererMapper.ICON_APPROACH) {   /* "then continue" */
                reset(); return NONE;
            }
            boolean exact = s.mDistance[next] > 0;
            int gap = gapM(s, next, nextMap.icon == RendererMapper.ICON_ARRIVED);
            if (gap <= 0) { reset(); return NONE; }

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
                latched = false;
            }
            if (!latched && soon(gap, speedCms(s.distDestM, s.timeRemainingSeconds, vehicleSpeedCms)))
                latched = true;
            return latched ? new JoinedTurn(cur, nextMap) : NONE;
        }
    }
}
