import com.luka.carplay.core.AltScreenModule;
import com.luka.carplay.rgd.BAPBridge;
import com.luka.carplay.rgd.RouteGuidance;
import de.audi.atip.interapp.combi.bap.navi.CombiBAPServiceNavi;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.TimeZone;

/** Exercises the shipping BAPBridge, not a copy of the presentation algorithm. */
public final class RouteInfoPresentationTest {
    private static int checks;

    private static final class Output implements InvocationHandler {
        String position, turnTo, signPost;
        int positionCalls, turnCalls, timeCalls, timeType;
        int seq, positionOrder, turnOrder;
        public Object invoke(Object proxy, Method method, Object[] args) {
            String name = method.getName();
            if (name.equals("updateCurrentPositionInfo")) {
                position = (String) args[0];
                positionCalls++;
                positionOrder = ++seq;
            } else if (name.equals("updateTurnToInfo")) {
                turnTo = (String) args[0];
                signPost = (String) args[1];
                turnCalls++;
                turnOrder = ++seq;
            } else if (name.equals("updateTimeToDestination")) {
                timeType = ((Integer) args[0]).intValue();
                timeCalls++;
            } else {
                throw new AssertionError("Unexpected BAP write: " + name);
            }
            return null;
        }
    }

    private static void set(Class owner, Object target, String name, Object value)
            throws Exception {
        Field field = owner.getDeclaredField(name);
        field.setAccessible(true);
        field.set(target, value);
    }

    private static Object get(Class owner, Object target, String name)
            throws Exception {
        Field field = owner.getDeclaredField(name);
        field.setAccessible(true);
        return field.get(target);
    }

    private static Object call(Class owner, Object target, String name, Class[] types, Object[] args)
            throws Exception {
        Method m = owner.getDeclaredMethod(name, types);
        m.setAccessible(true);
        return m.invoke(target, args);
    }

    private static void equal(String label, Object expected, Object actual) {
        checks++;
        if (!expected.equals(actual))
            throw new AssertionError(label + ": expected <" + expected + ">, got <" + actual + ">");
    }

    private static void check(String label, boolean ok) {
        checks++;
        if (!ok) throw new AssertionError(label);
    }

    private static String repeat(String value, int count) {
        StringBuilder result = new StringBuilder();
        for (int i = 0; i < count; i++) result.append(value);
        return result.toString();
    }

    private static RouteGuidance.State route() {
        RouteGuidance.State state = new RouteGuidance.State();
        state.maneuverOrder = new int[] {0};
        state.mType[0] = 1;
        state.mAfterRoad[0] = "Road: Main Street";
        state.mName[0] = "Maneuver name";
        state.mExitInfo[0] = "Exit 12: Main Street";
        state.currentRoad = "Current Road";
        return state;
    }

    private static Output render(BAPBridge bridge, Output output,
            RouteGuidance.State state, boolean small, int phase) throws Exception {
        set(AltScreenModule.class, null, "desiredViewAreaMode",
            Integer.valueOf(small ? AltScreenModule.VIEWAREA_SMALLSCREEN
                                  : AltScreenModule.VIEWAREA_FULLSCREEN));
        output.position = output.turnTo = output.signPost = "STALE";
        output.positionCalls = output.turnCalls = output.timeCalls = 0;
        output.seq = output.positionOrder = output.turnOrder = 0;
        bridge.refreshInfoPresentation(state, phase);
        boolean turnClearPending = ((Boolean) get(BAPBridge.class, bridge, "turnToClearPending")).booleanValue();
        boolean posUpdatePending = ((Boolean) get(BAPBridge.class, bridge, "positionUpdatePending")).booleanValue();
        check("at most one staged handoff pending", !(turnClearPending && posUpdatePending));
        if (turnClearPending || posUpdatePending) {
            if (turnClearPending) {
                equal("staged TurnTo clear sends FctID 19 immediately", Integer.valueOf(1), Integer.valueOf(output.positionCalls));
                equal("staged TurnTo clear holds FctID 20 while FctID 19 settles", Integer.valueOf(0), Integer.valueOf(output.turnCalls));
            } else {
                equal("staged cover sends FctID 20 immediately", Integer.valueOf(1), Integer.valueOf(output.turnCalls));
                equal("staged cover holds FctID 19 while FctID 20 settles", Integer.valueOf(0), Integer.valueOf(output.positionCalls));
            }
            long now = System.currentTimeMillis();
            long wait = ((Long) call(BAPBridge.class, bridge, "positionScrollWait",
                new Class[] {long.class}, new Object[] {Long.valueOf(now)})).longValue();
            check("staged handoff arms settle wait", wait > 0L);
            call(BAPBridge.class, bridge, "tickPositionScroll",
                new Class[] {long.class}, new Object[] {Long.valueOf(now + wait - 1L)});
            if (turnClearPending) {
                equal("FctID 20 still held before settle deadline", Integer.valueOf(0), Integer.valueOf(output.turnCalls));
            } else {
                equal("FctID 19 still held before cover settle deadline", Integer.valueOf(0), Integer.valueOf(output.positionCalls));
            }
            call(BAPBridge.class, bridge, "tickPositionScroll",
                new Class[] {long.class}, new Object[] {Long.valueOf(now + wait)});
            check("staged handoff clears pending flags on settle",
                !((Boolean) get(BAPBridge.class, bridge, "turnToClearPending")).booleanValue()
                && !((Boolean) get(BAPBridge.class, bridge, "positionUpdatePending")).booleanValue());
        }
        equal("one position publish", Integer.valueOf(1), Integer.valueOf(output.positionCalls));
        equal("one turn publish", Integer.valueOf(1), Integer.valueOf(output.turnCalls));
        if (output.turnTo.length() == 0 && output.signPost.length() == 0) {
            check("FctID 19 updated before clearing FctID 20 (no stale-road flash)",
                output.positionOrder < output.turnOrder);
        } else {
            check("non-empty FctID 20 covers FctID 19 before FctID 19 update",
                output.turnOrder < output.positionOrder);
        }
        check("TurnTo UTF-8 wire budget", output.turnTo.getBytes("UTF-8").length <= 76);
        check("SignPost UTF-8 wire budget", output.signPost.getBytes("UTF-8").length <= 31);
        equal("native ETA is republished", Integer.valueOf(1), Integer.valueOf(output.timeCalls));
        check("native ETA is 1 when known or 0 when unknown", output.timeType == 0 || output.timeType == 1);
        check("position never empty during RGI", output.position.length() > 0);
        check("UTF-8 wire budget", output.position.getBytes("UTF-8").length <= 96);
        check("no synthetic arrow", output.position.indexOf('\u2191') < 0);
        for (int i = 0; i < output.position.length(); i++) {
            char c = output.position.charAt(i);
            if (Character.isHighSurrogate(c)) {
                check("complete supplementary character", i + 1 < output.position.length()
                    && Character.isLowSurrogate(output.position.charAt(++i)));
            } else check("no orphan low surrogate", !Character.isLowSurrogate(c));
        }
        return output;
    }

    public static void main(String[] args) throws Exception {
        TimeZone.setDefault(TimeZone.getTimeZone("UTC"));
        Output output = new Output();
        BAPBridge bridge = new BAPBridge();
        CombiBAPServiceNavi service = (CombiBAPServiceNavi) Proxy.newProxyInstance(
            RouteInfoPresentationTest.class.getClassLoader(),
            new Class[] {CombiBAPServiceNavi.class}, output);
        set(BAPBridge.class, bridge, "appConnectorNavi", service);
        set(BAPBridge.class, bridge, "initialized", Boolean.TRUE);
        set(BAPBridge.class, bridge, "bapSessionStarted", Boolean.TRUE);

        for (int view = 0; view < 2; view++) {
            boolean small = view == 1;
            RouteGuidance.State state = route();
            render(bridge, output, state, small, 0);
            equal("FctID 20 turnTo strips road prefix", "Main Street", output.turnTo);
            equal("FctID 20 signPost keeps exit info", "Exit 12: Main Street", output.signPost);
            equal("FctID 19 keeps current road", "Current Road", output.position);
            render(bridge, output, state, small, 1);
            equal("unknown ETA retains current road", "Current Road", output.position);
            equal("unknown ETA retains turnTo", "Main Street", output.turnTo);
            equal("unknown ETA retains signPost", "Exit 12: Main Street", output.signPost);
            state.mExitInfo[0] = " \t\n";
            render(bridge, output, state, small, 0);
            equal("empty signpost clears SignPostLabel", "", output.signPost);
            equal("next road stays in TurnTo", "Main Street", output.turnTo);
            state.mAfterRoad[0] = repeat("\u0416", 70);
            render(bridge, output, state, small, 0);
            check("wide Cyrillic turnTo fits 76-byte wire limit",
                output.turnTo.length() > 3 && output.turnTo.length() < 70);
            state.mAfterRoad[0] = " \t";
            render(bridge, output, state, small, 0);
            equal("maneuver name fallback in TurnTo", "Maneuver name", output.turnTo);
            equal("SignPost empty on maneuver name fallback", "", output.signPost);
            state.mName[0] = null;
            render(bridge, output, state, small, 0);
            equal("TurnTo empty when no turn info", "", output.turnTo);
            equal("SignPost empty when no signpost info", "", output.signPost);
            equal("current road fallback", "Current Road", output.position);
            state.currentRoad = null;
            equal("pending, not empty or fake arrow", "\u2026", render(bridge, output, state, small, 0).position);
            equal("unknown ETA and road", "\u2026", render(bridge, output, state, small, 1).position);
            state = route();
            state.maneuverOrder = new int[0];
            render(bridge, output, state, small, 0);
            equal("empty list clears TurnTo", "", output.turnTo);
            equal("empty list clears SignPost", "", output.signPost);
            equal("empty list ignores stale maneuver slots", "Current Road", output.position);
            state = route();
            state.mExitInfo[0] = "  Exit\n12\t Main  Street  ";
            render(bridge, output, state, small, 0);
            equal("transport whitespace in SignPost", "Exit 12 Main Street", output.signPost);
            String[] longSigns = {repeat("x", 120), repeat("\u0416", 70),
                repeat("\u9053", 31), repeat("x", 89) + "\uD83D\uDE97z",
                repeat("x", 86) + "\uD83D\uDE97z"};
            for (int i = 0; i < longSigns.length; i++) {
                state.mExitInfo[0] = longSigns[i];
                render(bridge, output, state, small, 0);
                check("long signpost fits wire limit cleanly",
                    output.signPost.length() > 0 && output.signPost.length() < longSigns[i].length());
            }
            state.mExitInfo[0] = "Cafe\u0301";
            render(bridge, output, state, small, 0);
            equal("composed accent reaches the firmware font in SignPost", "Caf\u00E9", output.signPost);
        }

        RouteGuidance.State state = route();
        set(BAPBridge.class, bridge, "lastEtaSeconds", Long.valueOf(System.currentTimeMillis() / 1000L + 2220));
        equal("small dotted-circle time", "\u25CC 37 min", render(bridge, output, state, true, 1).position);
        equal("native ETA never switches to duration", Integer.valueOf(1), Integer.valueOf(output.timeType));
        byte[] wire = output.position.getBytes("UTF-8");
        check("exact U+25CC wire prefix", (wire[0] & 255) == 0xE2
            && (wire[1] & 255) == 0x97 && (wire[2] & 255) == 0x8C && wire[3] == 0x20);
        String full = render(bridge, output, state, false, 1).position;
        check("full marked arrival and duration in one field", full.startsWith("\u25CC ") && full.endsWith(" | 37 min"));
        check("full marker appears only once", full.indexOf('\u25CC', 1) < 0);
        equal("phase 1 clears TurnTo so FPK1 displays FctID 19", "", output.turnTo);
        equal("phase 1 clears SignPost so FPK1 displays FctID 19", "", output.signPost);
        render(bridge, output, state, false, 0);
        equal("next click restores current road", "Current Road", output.position);
        equal("next click retains turnTo", "Main Street", output.turnTo);
        equal("next click retains signPost", "Exit 12: Main Street", output.signPost);
        set(BAPBridge.class, bridge, "lastEtaSeconds", Long.valueOf(-1));
        set(BAPBridge.class, bridge, "lastTimeRemainingSeconds", Long.valueOf(3900));
        set(BAPBridge.class, bridge, "lastTimeRemainingSampleSeconds", Long.valueOf(System.currentTimeMillis() / 1000L));
        equal("duration-only input and long-trip format", "\u25CC 1 h 05 min",
            render(bridge, output, state, true, 1).position);
        full = render(bridge, output, state, false, 1).position;
        check("duration-only input produces arrival too", full.startsWith("\u25CC ") && full.endsWith(" | 1 h 05 min"));
        set(BAPBridge.class, bridge, "lastEtaSeconds", Long.valueOf(1));
        equal("past ETA clamps at zero", "\u25CC 0 min", render(bridge, output, state, true, 1).position);

        /* Verify staged handoff resilience against intermediate deltas and fast double-clicks. */
        RouteGuidance.State staged = route();
        staged.mAfterRoad[0] = "NJ-31";
        staged.mExitInfo[0] = "";
        staged.currentRoad = "Bear Tavern Rd";
        set(BAPBridge.class, bridge, "lastEtaSeconds", Long.valueOf(System.currentTimeMillis() / 1000L + 1560));
        render(bridge, output, staged, true, 0);
        equal("staged baseline TurnTo", "NJ-31", output.turnTo);
        equal("staged baseline CurrentPosition", "Bear Tavern Rd", output.position);

        /* OK press (phase 0 -> 1): FctID 19 updates immediately; FctID 20 stays covering. */
        output.positionCalls = output.turnCalls = 0;
        bridge.refreshInfoPresentation(staged, 1);
        equal("OK phase 1 sends FctID 19 first", Integer.valueOf(1), Integer.valueOf(output.positionCalls));
        equal("OK phase 1 text is ETA", "\u25CC 26 min", output.position);
        equal("OK phase 1 holds FctID 20 clear", Integer.valueOf(0), Integer.valueOf(output.turnCalls));
        /* A live iOS delta during the settle window must NOT prematurely clear FctID 20. */
        bridge.refreshInfoPresentation(staged, 1);
        equal("live delta during settle does not clear FctID 20 early", Integer.valueOf(0), Integer.valueOf(output.turnCalls));
        /* Fast second OK press (phase 1 -> 0) cancels the pending clear cleanly. */
        bridge.refreshInfoPresentation(staged, 0);
        check("fast double-click cancels turnToClearPending",
            !((Boolean) get(BAPBridge.class, bridge, "turnToClearPending")).booleanValue());
        long afterDoubleClick = System.currentTimeMillis() + 500L;
        call(BAPBridge.class, bridge, "tickPositionScroll",
            new Class[] {long.class}, new Object[] {Long.valueOf(afterDoubleClick)});
        equal("cancelled clear never wipes NJ-31", "NJ-31", output.turnTo);

        System.out.println("RouteInfoPresentationTest: PASS (" + checks + " checks)");
    }
}
