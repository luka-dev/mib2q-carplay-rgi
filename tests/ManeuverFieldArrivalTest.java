package com.luka.carplay.rgd;

import com.luka.carplay.bus.CarplayBus;
import com.luka.carplay.connectivity.CarPlaySettingsUi;
import com.luka.carplay.core.AltScreenModule;
import com.luka.carplay.framework.Log;
import de.audi.atip.interapp.combi.bap.navi.CombiBAPServiceNavi;
import de.audi.atip.interapp.combi.bap.navi.data.CombiBAPNaviManeuverDescriptor;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Modifier;
import java.lang.reflect.Proxy;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;

/** PR #32's six-field permutation concept, through the current listener and real bridge. */
public final class ManeuverFieldArrivalTest {
    private static final String[] DELTAS = {
        "maneuver_count:n:1\n", "maneuver_list:s:0\n", "m0_type:n:2\n",
        "m0_turn_angle:n:67\n", "m0_junction_type:n:0\n", "dist_maneuver_m:n:1000\n"
    };
    private static long checks;
    private static int cases;
    private static void check(boolean ok, String why) {
        checks++; if (!ok) throw new AssertionError(why);
    }
    private static Field field(Class<?> owner, String name) throws Exception {
        Field f = owner.getDeclaredField(name); f.setAccessible(true); return f;
    }
    private static void set(Object target, Class<?> owner, String name, Object value) throws Exception {
        field(owner, name).set(target, value);
    }
    private static final class HUD implements InvocationHandler {
        int main, direction, descriptors, distance, bar, distanceFailures, maneuverStateFailures;
        boolean barOn;
        int descriptorCount;
        byte[] streets;
        final List<String> positionTexts = new ArrayList<String>();
        final List<String> turnToTexts = new ArrayList<String>();
        public Object invoke(Object proxy, Method method, Object[] args) {
            if (method.getName().equals("updateCurrentPositionInfo")) positionTexts.add((String) args[0]);
            if (method.getName().equals("updateTurnToInfo")) turnToTexts.add((String) args[0]);
            if (method.getName().equals("updateManeuverState") && maneuverStateFailures > 0) {
                maneuverStateFailures--;
                throw new IllegalStateException("injected maneuver-state delivery failure");
            }
            if (method.getName().equals("updateManeuverDescriptor")) {
                CombiBAPNaviManeuverDescriptor[] data = (CombiBAPNaviManeuverDescriptor[]) args[0];
                descriptorCount = data.length;
                main = data[0].mainElement; direction = data[0].direction; descriptors++;
                streets = data[0].sideStreets;
            }
            if (method.getName().equals("updateDistanceToNextManeuver")) {
                if (distanceFailures > 0) {
                    distanceFailures--;
                    throw new IllegalStateException("injected distance delivery failure");
                }
                distance = ((Integer) args[0]).intValue();
                barOn = ((Boolean) args[2]).booleanValue();
                bar = ((Integer) args[3]).intValue();
            }
            return null;
        }
    }
    private static final class Renderer extends RendererServer {
        int icon = -1, direction, angle, writes, failures, progressLevel, progressMode, progressState;
        int progressOnFollow;
        int[] junctionAngles;
        boolean snapToRoad, refreshed;
        int following;
        public boolean isReady() { return true; }
        public boolean isFrameReady() { return true; }
        public boolean isConnected() { return true; }
        public boolean everConnected() { return true; }
        public boolean sendVisibleArea(int x, int y, int w, int h) { return true; }
        boolean sendLaneGuidance(LaneGuidanceSnapshot lanes) { return true; }
        public boolean sendProgress(int level, int mode, int state) {
            if (icon == RendererMapper.ICON_APPROACH && mode != 0) progressOnFollow++;
            progressLevel = level; progressMode = mode; progressState = state; return true;
        }
        public boolean sendBapProgressManeuver(int nextIcon, int nextDirection, int nextAngle,
                int side, int[] roads, int level, int mode, int perspective,
                boolean refresh, boolean snap, int progress, int followingTurn) {
            if (failures > 0) { failures--; return false; }
            progressLevel = level; progressMode = mode; progressState = progress;
            junctionAngles = roads; snapToRoad = snap;
            following = followingTurn; refreshed = refresh;
            icon = nextIcon; direction = nextDirection; angle = nextAngle; writes++; return true;
        }
    }
    private static final class Bridge extends BAPBridge {
        public boolean preparePresentation() { return true; }
        public boolean isPresentationReady() { return true; }
    }
    private static final class Fixture {
        final RouteGuidance rg = new RouteGuidance();
        final Bridge bridge = new Bridge();
        final HUD hud = new HUD();
        final Renderer renderer = new Renderer();
        final RouteGuidance.State state;
        Fixture() throws Exception {
            set(bridge, BAPBridge.class, "initialized", Boolean.TRUE);
            set(bridge, BAPBridge.class, "bapSessionStarted", Boolean.TRUE);
            set(bridge, BAPBridge.class, "customRendererStarted", Boolean.TRUE);
            set(bridge, BAPBridge.class, "rendererClient", renderer);
            set(bridge, BAPBridge.class, "appConnectorNavi", Proxy.newProxyInstance(
                ManeuverFieldArrivalTest.class.getClassLoader(), new Class[]{CombiBAPServiceNavi.class}, hud));
            set(rg, RouteGuidance.class, "bap", bridge);
            set(rg, RouteGuidance.class, "running", Boolean.TRUE);
            set(rg, RouteGuidance.class, "rgActive", Boolean.TRUE);
            set(rg, RouteGuidance.class, "routeWantsActive", Boolean.TRUE);
            set(rg, RouteGuidance.class, "presentationConfirmed", Boolean.TRUE);
            state = (RouteGuidance.State) field(RouteGuidance.class, "state").get(rg);
            set(null, AltScreenModule.class, "connected", Boolean.TRUE);
            set(null, AltScreenModule.class, "videoAvailable", Boolean.FALSE);
            AltScreenModule.setNavActive(true);
        }
        void feed(String text) throws Exception {
            byte[] bytes = text.getBytes("UTF-8");
            rg.onFrame(CarplayBus.EVT_RGD_UPDATE, 0, bytes, bytes.length);
        }
        void replay() throws Exception {
            Method m = RouteGuidance.class.getDeclaredMethod("driveCachedPresentation");
            m.setAccessible(true); m.invoke(rg);
        }
        void close() throws Exception {
            set(rg, RouteGuidance.class, "running", Boolean.FALSE);
            Thread blink = (Thread) field(BAPBridge.class, "actionBlinkThread").get(bridge);
            bridge.onStop();
            check(blink == null || !blink.isAlive(), "permutation leaked an action-blink worker");
            AltScreenModule.setNavActive(false);
        }
    }
    private static String snapshot(RouteGuidance.State state) throws Exception {
        StringBuilder out = new StringBuilder();
        for (Field f : RouteGuidance.State.class.getFields())
            if (!Modifier.isStatic(f.getModifiers()))
                out.append(f.getName()).append(Arrays.deepToString(new Object[]{f.get(state)}));
        return out.toString();
    }
    private static void verifyPrefix(Fixture f, boolean[] seen, int mode, String label) throws Exception {
        check(f.state.routeGeneration == 101 && f.state.routeState == 1, label + ": route authority");
        check(f.state.maneuverCount == (seen[0] ? 1 : 0), label + ": count");
        check(seen[1] ? Arrays.equals(f.state.maneuverOrder, new int[]{0}) : f.state.maneuverOrder == null, label + ": list");
        check(f.state.mType[0] == (seen[2] ? 2 : -1), label + ": type");
        check(f.state.mTurnAnglePresent[0] == seen[3]
            && f.state.mTurnAngle[0] == (seen[3] ? 67 : -1)
            && f.state.mExitAngle[0] == (seen[3] ? 67 : 1000), label + ": separate angle delta");
        check(f.state.mJunctionType[0] == (seen[4] ? 0 : -1), label + ": separate junction delta");
        check(f.state.distManeuverM == (seen[5] ? (mode == 2 ? 5000 : 1000) : -1), label + ": distance");
        if (f.hud.descriptors > 0)
            check(f.hud.direction != ManeuverMapper.DIR_LEFT, label + ": HUD substituted the prefetched secondary turn");
        if (f.renderer.writes > 0)
            check(f.renderer.icon != 2 || f.renderer.angle >= 0, label + ": renderer substituted the prefetched secondary turn");
        if (mode != 2 && seen[0] && seen[1] && seen[2]) {
            check(f.renderer.writes > 0 && f.renderer.icon == 2 && f.renderer.direction == 0
                && f.renderer.angle == (seen[3] ? 134 : 180), label + ": renderer did not apply latest geometry "
                    + "seen=" + Arrays.toString(seen) + " writes=" + f.renderer.writes + " icon=" + f.renderer.icon
                    + " direction=" + f.renderer.direction + " angle=" + f.renderer.angle);
        }
        check(AltScreenModule.isNavActive()
            && field(AltScreenModule.class, "desiredCtx").getInt(null) == 80, label + ": partial/distant delta withdrew route context");
    }
    private static void run(int[] order, int mode) throws Exception {
        Fixture f = new Fixture();
        String label = "mode=" + mode + " order=" + Arrays.toString(order);
        try {
            if (mode == 1) {
                f.feed("route_generation:n:100\nsource_supports_rg:n:1\nroute_state:n:1\nmaneuver_count:n:1\n"
                    + "maneuver_list:s:0\nm0_ver:n:7\nm0_type:n:1\nm0_turn_angle:n:-90\nm0_junction_type:n:0\n"
                    + "m0_name:s:Old route\ndist_maneuver_m:n:5000\n");
                check(f.renderer.angle == -180, label + ": old-route fixture");
            }
            f.feed("route_generation:n:101\nsource_supports_rg:n:1\nroute_state:n:1\nm0_ver:n:7\n");
            check(f.state.mName[0] == null, label + ": reused slot version inherited old text");
            // Look-ahead is cached, but must never replace the incomplete primary slot.
            f.feed("m1_type:n:1\nm1_turn_angle:n:-90\nm1_name:s:Look-ahead\n");
            f.hud.descriptors = 0; f.renderer.writes = 0;
            f.renderer.failures = mode == 2 ? 1 : 0;
            boolean[] seen = new boolean[DELTAS.length];
            for (int index : order) {
                f.feed(mode == 2 && index == 5 ? "dist_maneuver_m:n:5000\n" : DELTAS[index]); seen[index] = true;
                verifyPrefix(f, seen, mode, label);
                if (mode != 2) {
                    String before = snapshot(f.state); int writes = f.renderer.writes, descriptors = f.hud.descriptors;
                    f.feed("route_generation:n:100\nroute_state:n:0\nsource_supports_rg:n:0\ndisconnect_reason:s:old peer\n"
                        + "m0_type:n:1\nm0_turn_angle:n:-90\ndist_maneuver_m:n:1\n");
                    check(before.equals(snapshot(f.state)) && writes == f.renderer.writes && descriptors == f.hud.descriptors,
                        label + ": stale frame changed state or emitted output");
                }
            }
            f.replay();
            check(f.hud.direction == ManeuverMapper.DIR_RIGHT, label + ": HUD final direction");
            check(f.renderer.writes > 0 && f.renderer.icon == 2 && f.renderer.direction == 0 && f.renderer.angle == 134,
                label + ": final renderer geometry");
            check(f.state.dirtyMask == 0 && !field(BAPBridge.class, "rendererManeuverPending").getBoolean(f.bridge),
                label + ": final delta/retry remained pending");
            int writes = f.renderer.writes;
            f.replay();
            check(f.renderer.writes == writes, label + ": clean replay duplicated maneuver transition");
            cases++;
        } catch (Throwable e) {
            System.err.println("ManeuverFieldArrivalTest FAIL " + label); throw e;
        } finally { f.close(); }
    }
    private static void permute(int[] order, int index, List<int[]> permutations) {
        if (index == order.length) { permutations.add(order.clone()); return; }
        for (int i = index; i < order.length; i++) {
            int value = order[index]; order[index] = order[i]; order[i] = value;
            permute(order, index + 1, permutations);
            value = order[index]; order[index] = order[i]; order[i] = value;
        }
    }
    private static void neutral(Fixture f, String why) {
        check(f.hud.main == ManeuverMapper.FOLLOW_STREET
            && f.hud.direction == ManeuverMapper.DIR_STRAIGHT
            && f.renderer.icon == RendererMapper.ICON_APPROACH && f.renderer.angle == 0, why);
    }
    private static void distanceOwnership() throws Exception {
        String[] replacements = {
            "maneuver_list:s:1\nm1_ver:n:2\n", // current payload has not arrived
            "m0_type:n:54\n", // same slot becomes unsupported
            "maneuver_list:s:1\nm1_ver:n:2\nm1_type:n:1\nm1_junction_type:n:0\n",
            "m0_ver:n:2\nm0_type:n:1\nm0_junction_type:n:0\n",
            "route_generation:n:302\nroute_state:n:1\nmaneuver_count:n:2\n"
                + "maneuver_list:s:0\nm0_ver:n:1\nm0_type:n:1\nm0_junction_type:n:0\n"
        };
        for (int i = 0; i < replacements.length; i++) for (int failure = 0; failure < 3; failure++) {
            Fixture f = new Fixture();
            String label = "distance ownership case=" + i + " failure=" + failure;
            try {
                f.feed("route_generation:n:301\nroute_state:n:1\nmaneuver_count:n:2\n"
                    + "maneuver_list:s:0\nm0_ver:n:1\nm0_type:n:2\nm0_junction_type:n:0\n"
                    + "dist_maneuver_m:n:100\n");
                check(f.hud.distance > 0 && f.hud.barOn && f.hud.bar > 0
                    && f.renderer.progressMode == 1, label + ": initial progress missing");
                int distance = f.hud.distance, bar = f.hud.bar;
                f.feed("dist_maneuver_m:n:0\n");
                check(f.hud.distance == distance && f.hud.barOn && f.hud.bar == bar,
                    label + ": transient distance gap within the same maneuver lost HUD cache");
                check(f.renderer.progressMode == 1 && f.renderer.progressLevel == bar * 16 / 100
                    && f.renderer.progressState == RendererServer.PROGRESS_FILL,
                    label + ": transient distance gap lost shared renderer progress");
                // Geometry refresh and cached reconnect replay must use that same HUD phase.
                f.feed("m0_junction_angles:s:-90,0,90\n");
                check(f.renderer.progressMode == 1 && f.renderer.progressLevel == bar * 16 / 100,
                    label + ": geometry packet replaced cached progress with OFF");
                f.replay();
                check(f.renderer.progressMode == 1 && f.renderer.progressLevel == bar * 16 / 100,
                    label + ": cached replay replaced HUD progress");
                f.hud.distanceFailures = failure == 1 ? 1 : 0;
                f.renderer.failures = failure == 2 ? 1 : 0;
                f.feed(replacements[i] + "dist_maneuver_m:n:0\n");
                if (failure != 0) {
                    check(f.state.dirtyMask != 0, label + ": failed delivery lost retry");
                    f.replay();
                }
                if (i < 2) neutral(f, label + ": unavailable maneuver must be neutral");
                else check(f.hud.main == ManeuverMapper.TURN && f.renderer.icon == RendererMapper.ICON_TURN,
                    label + ": known replacement lost its turn");
                check(f.hud.distance <= 0 && !f.hud.barOn && f.hud.bar == 0,
                    label + ": HUD inherited previous maneuver distance/progress");
                check(f.renderer.progressMode == 0 && f.renderer.progressLevel == 0
                    && f.renderer.progressState == RendererServer.PROGRESS_OFF,
                    label + ": renderer retained previous maneuver progress");
                check(f.state.dirtyMask == 0, label + ": retry did not converge");
                if (i == 0) {
                    f.feed("dist_maneuver_m:n:100\n");
                    check(f.hud.distance == distance && !f.hud.barOn && f.renderer.progressMode == 0,
                        label + ": neutral guidance must retain a fresh distance without progress");
                    f.feed("m1_type:n:1\nm1_junction_type:n:0\n");
                    check(f.hud.barOn && f.renderer.progressMode == 1
                        && f.renderer.progressLevel == f.hud.bar * 16 / 100,
                        label + ": late maneuver data did not restore shared progress");
                }
            } finally { f.close(); }
        }
    }
    private static void presentationLifecycle() throws Exception {
        Fixture f = new Fixture();
        try {
            f.feed("route_generation:n:201\nroute_state:n:1\n");
            neutral(f, "active route without maneuver data must be neutral");
            f.feed("m1_type:n:1\nm1_turn_angle:n:-90\nm1_junction_type:n:0\nmaneuver_list:s:0,1\n");
            neutral(f, "missing current maneuver must not borrow the prefetched left turn");
            for (int type : new int[]{54,255}) {
                f.feed("m0_type:n:" + type + "\n");
                neutral(f, "unknown received type must remain neutral");
                check(f.state.mType[0] == type, "presentation overwrote raw unknown type");
            }
            f.feed("m0_type:n:2\n");
            check(f.hud.main == ManeuverMapper.TURN && f.hud.direction == ManeuverMapper.DIR_RIGHT
                && f.renderer.icon == RendererMapper.ICON_TURN && f.renderer.angle == 180,
                "known right turn must not wait for junction metadata");
            f.feed("m0_junction_type:n:1\n");
            neutral(f, "incompatible junction must remain neutral");
            f.feed("m0_junction_type:n:0\nm0_turn_angle:n:90\n");
            check(f.state.maneuverCount == 0 && f.hud.main == ManeuverMapper.TURN
                && f.renderer.icon == RendererMapper.ICON_TURN && f.renderer.angle == 180,
                "usable current maneuver must not wait for total count");
            f.renderer.failures = 1;
            f.feed("m0_ver:n:2\nm0_type:n:54\n");
            check(f.state.dirtyMask != 0 && f.renderer.icon == RendererMapper.ICON_TURN,
                "failed neutral send must retain pending publication");
            f.replay();
            neutral(f, "unknown replacement must withdraw old turn");
            check(f.state.dirtyMask == 0, "neutral retry did not converge");
            f.feed("route_generation:n:202\nroute_state:n:5\n");
            neutral(f, "rerouting without new data must not retain old turn");
            f.feed("maneuver_list:s:0\nm0_type:n:28\nm0_junction_type:n:0\n");
            neutral(f, "neutral roundabout mismatch must not regain roundabout geometry");
            f.feed("m0_junction_type:n:1\nm0_turn_angle:n:90\n");
            check(f.renderer.icon == RendererMapper.ICON_ROUNDABOUT,
                "late junction geometry must restore actual roundabout");
            f.feed("route_state:n:0\n");
            check(f.hud.main == ManeuverMapper.NO_SYMBOL
                && !field(BAPBridge.class,"bapSessionStarted").getBoolean(f.bridge),
                "route end must clear guidance instead of emitting neutral arrow");
            int writes = f.renderer.writes;
            f.feed("current_road:s:After route\n");
            check(f.renderer.writes == writes, "inactive metadata resurrected guidance");
        } finally { f.close(); }
    }
    private static void blinkGapPhases() throws Exception {
        Method tick = BAPBridge.class.getDeclaredMethod("sendActionBlinkTick", Integer.TYPE);
        tick.setAccessible(true);
        for (int ticks = 0; ticks <= 1; ticks++) {
            Fixture f = new Fixture();
            try {
                // Hold the same lock as the blink worker so each tested phase
                // is deterministic, without sleeping or racing its 600 ms tick.
                synchronized (f.bridge) {
                    f.feed("route_generation:n:401\nroute_state:n:1\nmaneuver_count:n:1\n"
                        + "maneuver_list:s:0\nm0_type:n:2\nm0_junction_type:n:0\ndist_maneuver_m:n:10\n");
                    int generation = field(BAPBridge.class, "actionBlinkGeneration").getInt(f.bridge);
                    for (int i = 0; i < ticks; i++) tick.invoke(f.bridge, Integer.valueOf(generation));
                    int phase = ticks == 0 ? RendererServer.PROGRESS_BLINK_HIGH : RendererServer.PROGRESS_BLINK_LOW;
                    int bar = f.hud.bar;
                    check(f.hud.barOn && bar == (ticks == 0 ? 100 : 0)
                        && f.renderer.progressState == phase, "blink fixture phase missing");
                    f.feed("dist_maneuver_m:n:0\n");
                    f.renderer.failures = 1;
                    f.feed("m0_junction_angles:s:-90,0,90\n");
                    check(f.state.dirtyMask != 0, "blink geometry enqueue failure lost retry");
                    f.replay();
                    check(f.hud.barOn && f.hud.bar == bar && f.renderer.progressMode == 1
                        && f.renderer.progressLevel == bar * 16 / 100 && f.renderer.progressState == phase,
                        "distance gap/geometry retry changed the HUD blink phase");
                    check(f.state.dirtyMask == 0, "blink geometry retry did not converge");
                }
            } finally { f.close(); }
        }
    }
    private static void progressOptions() throws Exception {
        Method tick = BAPBridge.class.getDeclaredMethod("sendActionBlinkTick", Integer.TYPE);
        tick.setAccessible(true);
        Field generation = field(BAPBridge.class, "actionBlinkGeneration");
        Field worker = field(BAPBridge.class, "actionBlinkThread");
        Field following = field(CarPlaySettingsUi.class, "currentRgiFollowingTurn");
        Fixture f = new Fixture();
        try {
            CarPlaySettingsUi.selectRgiCountdown(1);
            CarPlaySettingsUi.selectRgiBlink(0);
            f.feed("route_generation:n:402\nroute_state:n:1\nmaneuver_count:n:1\n"
                + "maneuver_list:s:0\nm0_type:n:2\nm0_junction_type:n:0\nm0_distance:n:100\ndist_maneuver_m:n:100\n");
            check(f.hud.barOn && f.hud.bar == 100 && f.renderer.progressLevel == 16
                && f.renderer.progressState == RendererServer.PROGRESS_COUNTDOWN, "countdown initial geometry");
            following.setInt(null, 1);
            f.feed("maneuver_count:n:2\nmaneuver_list:s:0,5\nm0_ver:n:1\nm0_type:n:2\n"
                + "m0_junction_type:n:0\nm0_distance:n:100\nm5_ver:n:3\nm5_type:n:1\nm5_distance:n:80\n");
            check(f.renderer.following == -1 && f.renderer.progressState == RendererServer.PROGRESS_COUNTDOWN,
                "following turn and countdown must share initial geometry");
            for (int distance : new int[]{75, 20, 19, 10, 1}) {
                f.feed("dist_maneuver_m:n:" + distance + "\n");
                check(f.hud.barOn && f.hud.bar == distance && f.renderer.progressLevel == distance * 16 / 100
                    && f.renderer.progressState == RendererServer.PROGRESS_COUNTDOWN, "steady countdown " + distance);
                check(worker.get(f.bridge) == null, "steady mode started a blink worker");
                check(f.renderer.following == -1, "countdown lost the following turn");
            }
            CarPlaySettingsUi.selectRgiCountdown(0);
            f.replay();
            check(f.hud.bar == 1 && f.renderer.progressState == RendererServer.PROGRESS_FILL,
                "steady fill must also work below the blink threshold");
            CarPlaySettingsUi.selectRgiCountdown(1);
            f.feed("dist_maneuver_m:n:10\n");
            int oldGeneration;
            synchronized (f.bridge) {
                CarPlaySettingsUi.selectRgiBlink(1);
                f.replay();
                check(worker.get(f.bridge) != null && f.hud.bar == 100
                    && f.renderer.progressState == RendererServer.PROGRESS_BLINK_HIGH, "live blink re-enable");
                oldGeneration = generation.getInt(f.bridge);
                tick.invoke(f.bridge, oldGeneration);
                check(f.hud.bar == 0 && f.renderer.progressState == RendererServer.PROGRESS_BLINK_LOW,
                    "countdown needs the same live blink phase as the HUD");
                f.feed("m5_type:n:2\n");
                check(f.renderer.following == 1 && f.renderer.refreshed && f.renderer.progressState == RendererServer.PROGRESS_BLINK_LOW,
                    "changing the following turn must preserve the blink phase");
                f.feed("dist_maneuver_m:n:0\n");
                CarPlaySettingsUi.selectRgiBlink(0);
            }
            f.replay();
            check(worker.get(f.bridge) == null && f.hud.barOn && f.hud.bar == 10
                && f.renderer.progressState == RendererServer.PROGRESS_COUNTDOWN && f.renderer.progressLevel == 1,
                "disabling blink during a distance gap must recover true remaining progress");
            check(!((Boolean) tick.invoke(f.bridge, oldGeneration)).booleanValue(), "old blink worker survived");
            f.feed("m5_distance:n:201\n");
            check(f.renderer.following == 0 && f.renderer.progressState == RendererServer.PROGRESS_COUNTDOWN,
                "removing the following turn must preserve countdown");
            f.feed("dist_maneuver_m:n:101\n");
            check(!f.hud.barOn && f.renderer.progressState == RendererServer.PROGRESS_OFF,
                "countdown escaped action zone");
        } finally {
            f.close();
            following.setInt(null, 0);
            CarPlaySettingsUi.selectRgiCountdown(0);
            CarPlaySettingsUi.selectRgiBlink(1);
        }
    }
    private static void missingJunction() throws Exception {
        Fixture f = new Fixture();
        try {
            f.feed("route_generation:n:501\nroute_state:n:1\nmaneuver_count:n:1\nmaneuver_list:s:0\n");
            for (int type : new int[]{1,2}) {
                int direction = type == 1 ? ManeuverMapper.DIR_LEFT : ManeuverMapper.DIR_RIGHT;
                int angle = type == 1 ? -180 : 180;
                f.feed("m0_full:n:1\nm0_ver:n:" + type + "\nm0_type:n:" + type
                    + "\ndist_maneuver_m:n:100\n");
                check(f.state.mJunctionType[0] == -1 && !f.state.mTurnAnglePresent[0],
                    "mapping must preserve absent junction and angle in source state");
                check(f.hud.main == ManeuverMapper.TURN && f.hud.direction == direction
                    && f.renderer.icon == RendererMapper.ICON_TURN && f.renderer.angle == angle,
                    "type-only maneuver must reach both HUD and renderer");
                check(f.hud.barOn && f.hud.bar > 0 && f.renderer.progressMode == 1
                    && f.renderer.progressLevel == f.hud.bar * 16 / 100,
                    "type-only maneuver must retain shared approach progress");
                for (int junction : new int[]{1,2,255}) {
                    f.feed("m0_junction_type:n:" + junction + "\n");
                    neutral(f, "explicit incompatible/unknown junction must not use the default");
                }
                f.feed("m0_junction_type:n:0\n");
                check(f.hud.main == ManeuverMapper.TURN && f.hud.direction == direction
                    && f.renderer.angle == angle, "late ordinary junction must restore the same turn");
            }
            for (int type : new int[]{-1,54,255}) {
                f.feed("m0_full:n:1\nm0_type:n:" + type + "\n");
                neutral(f, "missing junction must not make an unknown maneuver concrete");
            }
            for (int type : new int[]{7,28,46}) {
                check(ManeuverMapper.map(type,90,-1,0,true)[0] == ManeuverMapper.NO_INFO,
                    "ordinary default must not fabricate roundabout metadata");
                check(ManeuverMapper.map(type,90,1,0,true)[0] != ManeuverMapper.NO_INFO,
                    "explicit roundabout exit must remain supported");
            }
        } finally { f.close(); }
    }
    private static void presentationMatrix() {
        RouteGuidance.State s = new RouteGuidance.State();
        s.maneuverOrder = new int[]{0,1}; s.mType[1] = ManeuverMapper.MT_LEFT_TURN;
        for (int type = -1; type <= 255; type++) for (int junction : new int[]{-1,0,1,2,255}) {
            s.mType[0] = type; s.mJunctionType[0] = junction;
            s.mTurnAngle[0] = 90; s.mTurnAnglePresent[0] = true;
            int[] raw = ManeuverMapper.map(type,90,junction,0,true);
            ManeuverPresentation p = ManeuverPresentation.resolve(s,true);
            check(p != ManeuverPresentation.NONE, "active instruction must not be blank");
            check(ManeuverPresentation.resolve(s,false) == ManeuverPresentation.NONE,
                "inactive stale maneuver must not resurrect guidance");
            if (ManeuverMapper.isValidType(type) && raw[0] != ManeuverMapper.NO_INFO
                    && raw[0] != ManeuverMapper.NO_SYMBOL) {
                check(p.slot == 0 && p.main == raw[0] && p.direction == raw[1],
                    "supported mapping changed");
            } else {
                check(p == ManeuverPresentation.FOLLOW, "unavailable instruction must be neutral");
            }
            check(s.mType[0] == type && s.mJunctionType[0] == junction,
                "selection overwrote source metadata");
        }
    }
    private static void farStraightTransition() throws Exception {
        Class<?> settings = com.luka.carplay.connectivity.CarPlaySettingsUi.class;
        Field far = field(settings, "currentRgiFar");
        int saved = far.getInt(null);
        far.setInt(null, com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_FAR_STRAIGHT);
        try {
            for (int failure = 0; failure < 2; failure++) {
                Fixture f = new Fixture();
                try {
                    f.feed("route_generation:n:401\nroute_state:n:1\nmaneuver_count:n:1\n"
                        + "maneuver_list:s:0\nm0_ver:n:1\nm0_type:n:2\nm0_junction_type:n:0\n"
                        + "dist_maneuver_m:n:5000\n");
                    check(f.renderer.icon == RendererMapper.ICON_APPROACH && f.renderer.progressMode == 0,
                        "far-straight fixture must start with an unfilled follow icon");
                    f.hud.maneuverStateFailures = failure;
                    f.feed("dist_maneuver_m:n:100\n");
                    check(f.renderer.progressOnFollow == 0,
                        "approach progress reached the old follow icon before maneuver geometry");
                    if (failure != 0) {
                        check(f.renderer.icon == RendererMapper.ICON_APPROACH && f.renderer.progressMode == 0,
                            "failed HUD update changed the old renderer's progress");
                        check((f.state.dirtyMask & RouteGuidance.State.DIRTY_MANEUVER_ICON) != 0,
                            "synthetic approach icon refresh was lost on failure");
                        f.feed("dist_maneuver_m:n:90\n");
                    }
                    check(f.renderer.icon == 2 && f.renderer.progressMode == 1,
                        "approach update/retry did not converge to the turn with progress");
                    check(f.state.dirtyMask == 0 && !field(BAPBridge.class, "rendererManeuverPending").getBoolean(f.bridge),
                        "successful approach geometry remained pending");
                    int writes = f.renderer.writes;
                    f.replay();
                    check(f.renderer.writes == writes, "accepted approach geometry restarted on replay");
                } finally { f.close(); }
            }
        } finally { far.setInt(null, saved); }
    }
    private static void sourceStacks() throws Exception {
        Fixture f = new Fixture();
        try {
            f.feed("route_generation:n:501\nroute_state:n:1\nmaneuver_count:n:1\n"
                + "maneuver_list:s:0\nm0_ver:n:1\nm0_type:n:31\ndist_maneuver_m:n:100\n");
            neutral(f, "unknown source uses default");
            f.renderer.failures = 1;
            f.feed("source_name:s:百度地图\n");
            check(f.hud.main == ManeuverMapper.ROUNDABOUT_TRS_RIGHT && f.hud.direction == ManeuverMapper.DIR_LEFT,
                "late Baidu source did not reach HUD");
            check((f.state.dirtyMask & RouteGuidance.State.DIRTY_MANEUVER_ICON) != 0,
                "late source lost failed renderer refresh");
            f.feed("dist_maneuver_m:n:90\n");
            check(f.renderer.icon == RendererMapper.ICON_ROUNDABOUT && f.renderer.angle == -180,
                "renderer retry did not use Baidu semantic direction");
            int writes = f.renderer.writes;
            f.feed("source_name:s:百度地图\n"); f.replay();
            check(f.renderer.writes == writes, "same source restarted animation");
            f.feed("source_name:s:Amap\nroute_state:n:1\nmaneuver_count:n:1\nmaneuver_list:s:0\n"
                + "m0_ver:n:1\nm0_type:n:28\nm0_junction_type:n:0\ndist_maneuver_m:n:100\n");
            check(f.hud.direction == ManeuverMapper.DIR_LEFT && f.renderer.angle == -180
                && f.state.mJunctionType[0] == 0, "AMap CP28 did not use separate left-circle compensation");
            f.renderer.failures = 1;
            f.feed("m0_type:n:29\n");
            check(f.hud.main == ManeuverMapper.EXIT_ROUNDABOUT_TRS_RIGHT
                && (f.state.dirtyMask & RouteGuidance.State.DIRTY_MANEUVER_ICON) != 0,
                "AMap departure HUD/send failure not retained");
            f.feed("dist_maneuver_m:n:90\n");
            check(f.renderer.icon == RendererMapper.ICON_ROUNDABOUT_EXIT,
                "AMap departure retry collapsed to straight-circle fallback");
            writes = f.renderer.writes; f.replay();
            check(f.renderer.writes == writes, "AMap departure replay restarted transition");
            f.feed("m0_type:n:30\n");
            check(f.hud.direction == ManeuverMapper.DIR_RIGHT && f.renderer.angle == 180,
                "AMap CP30 inherited Baidu's forward-left direction");
            // Same slot/version/generation, different provider; clear stale phase and geometry.
            // Real Yandex packets omit TLV 0x08 (m0_driving_side), so schematic activates immediately.
            f.feed("source_name:s:Yandex Navi\nroute_state:n:1\nmaneuver_count:n:1\nmaneuver_list:s:0\n"
                + "m0_ver:n:1\nm0_type:n:31\nm0_junction_type:n:1\n");
            check(f.state.distManeuverM == -1 && f.state.mDrivingSide[0] == -1
                && f.hud.main == ManeuverMapper.ROUNDABOUT_TRS_RIGHT && f.renderer.angle == -135
                && f.renderer.progressMode == 0 && !f.hud.barOn,
                "Yandex absent drivingSide must clear Baidu progress and render fourth-exit schematic");
            check(ManeuverPresentation.resolve(f.state, true).semantics.exitNumber == 4,
                "bridge path lost Yandex ordinal");
            f.feed("m0_driving_side:n:1\n");
            check(f.hud.main == ManeuverMapper.ROUNDABOUT_TRS_LEFT && f.renderer.angle == 135,
                "late explicit LHT circulation side must mirror schematic");
            f.feed("m0_driving_side:n:0\n");
            check(f.hud.main == ManeuverMapper.ROUNDABOUT_TRS_RIGHT && f.renderer.angle == -135,
                "late explicit RHT circulation side must restore schematic");
            f.renderer.failures = 1;
            f.feed("m0_type:n:33\n");
            check(f.hud.direction == ManeuverMapper.DIR_LEFT
                && (f.state.dirtyMask & RouteGuidance.State.DIRTY_MANEUVER_ICON) != 0,
                "sixth-exit schematic HUD / failed renderer retry");
            f.feed("dist_maneuver_m:n:90\n");
            check(f.renderer.angle == -180, "schematic retry lost selected sixth exit");
            check(Arrays.equals(f.hud.streets, new byte[]{(byte)160, (byte)192, (byte)224, 0, 32, 96})
                && Arrays.equals(f.renderer.junctionAngles, new int[]{270, 180, 90, 0, -90, -180, -270})
                && !f.renderer.snapToRoad, "actual outputs must retain five before and one after");
            writes = f.renderer.writes; f.replay();
            check(f.renderer.writes == writes, "schematic replay restarted animation");
            f.feed("m0_turn_angle:n:0\n");
            check(f.hud.direction == ManeuverMapper.DIR_STRAIGHT && f.renderer.angle == 0
                && ManeuverPresentation.resolve(f.state, true).schematic == null
                && f.hud.streets.length == 0 && f.renderer.junctionAngles.length == 0,
                "late actual angle must replace both schematic outputs");
            // Live #92 Yandex Maps mN_full=1 frames (type=29 exit 2, type=30 exit 3, no TLV 0x08).
            f.feed("source_name:s:Яндекс\u00a0Карты\nroute_state:n:1\nmaneuver_count:n:1\nmaneuver_list:s:0\n"
                + "m0_full:n:1\nm0_ver:n:2\nm0_type:n:29\nm0_turn_angle:n:1000\nm0_exit_angle:n:1000\n"
                + "m0_junction_type:n:1\nm0_name:s:ул. Кирова\ndist_maneuver_m:n:300\n");
            check(f.state.mDrivingSide[0] == -1
                && f.hud.main == ManeuverMapper.ROUNDABOUT_TRS_RIGHT
                && f.hud.direction == ManeuverMapper.DIR_STRAIGHT
                && Arrays.equals(f.hud.streets, new byte[]{(byte)192, 64})
                && f.renderer.icon == RendererMapper.ICON_ROUNDABOUT && f.renderer.angle == 0
                && Arrays.equals(f.renderer.junctionAngles, new int[]{180, 0, -180})
                && !f.renderer.snapToRoad,
                "live Yandex Maps exit 2 without TLV 0x08 must emit side streets +90/-90");
            f.feed("m0_full:n:1\nm0_ver:n:3\nm0_type:n:30\nm0_turn_angle:n:1000\nm0_exit_angle:n:1000\n"
                + "m0_junction_type:n:1\nm0_name:s:ул. Кирова\ndist_maneuver_m:n:200\n");
            check(f.state.mDrivingSide[0] == -1
                && f.hud.main == ManeuverMapper.ROUNDABOUT_TRS_RIGHT
                && f.hud.direction == ManeuverMapper.DIR_SLIGHT_LEFT
                && f.hud.streets.length == 3
                && f.renderer.icon == RendererMapper.ICON_ROUNDABOUT && f.renderer.angle == -90
                && Arrays.equals(f.renderer.junctionAngles, new int[]{225, 90, -90, -225})
                && !f.renderer.snapToRoad,
                "live Yandex Maps exit 3 without TLV 0x08 must point -45 deg with 3 side roads");
            f.feed("source_name:s:Google Maps\nroute_state:n:1\nmaneuver_count:n:1\nmaneuver_list:s:0\n"
                + "m0_ver:n:1\nm0_type:n:2\ndist_maneuver_m:n:100\n");
            check(f.hud.main == ManeuverMapper.TURN && f.hud.direction == ManeuverMapper.DIR_RIGHT
                && f.renderer.icon == RendererMapper.ICON_TURN && f.renderer.angle == 180,
                "default stack did not resume normal mapping");
        } finally { f.close(); }
    }
    /** Counts the stock start/stop path that the "Hidden" far-route gate must reuse, nothing else. */
    private static final class GateBridge extends BAPBridge {
        int starts, stops, ends, startFailures;
        public boolean preparePresentation() { return true; }
        public boolean isPresentationReady() { return true; }
        public boolean onStart() {
            if (startFailures > 0) { startFailures--; return false; }
            starts++;
            try { set(this, BAPBridge.class, "infoOnly", Boolean.FALSE); } catch (Exception e) { throw new RuntimeException(e); }
            return true;
        }
        public void onStop() { stops++; super.onStop(); }
        public void onRouteEnd() { ends++; super.onRouteEnd(); }
    }
    private static GateBridge gateBridge(Fixture f) throws Exception {
        GateBridge g = new GateBridge();
        set(g, BAPBridge.class, "initialized", Boolean.TRUE);
        set(g, BAPBridge.class, "bapSessionStarted", Boolean.TRUE);
        set(g, BAPBridge.class, "customRendererStarted", Boolean.TRUE);
        set(g, BAPBridge.class, "takeoverEngaged", Boolean.TRUE);   // as in production: RgdModule starts only after engageTakeover
        set(g, BAPBridge.class, "takeoverComplete", Boolean.TRUE);
        set(g, BAPBridge.class, "rendererClient", f.renderer);
        set(g, BAPBridge.class, "appConnectorNavi", Proxy.newProxyInstance(
            ManeuverFieldArrivalTest.class.getClassLoader(), new Class[]{CombiBAPServiceNavi.class}, f.hud));
        set(f.rg, RouteGuidance.class, "bap", g);
        return g;
    }
    private static final String GATE_ROUTE = "route_generation:n:501\nsource_supports_rg:n:1\nroute_state:n:1\n"
        + "maneuver_count:n:1\nmaneuver_list:s:0\nm0_ver:n:1\nm0_type:n:2\nm0_junction_type:n:0\n";
    private static boolean rgActive(Fixture f) throws Exception {
        return field(RouteGuidance.class, "rgActive").getBoolean(f.rg);
    }
    private static boolean farHold() throws Exception {
        return field(AltScreenModule.class, "farHold").getBoolean(null);
    }
    /** "Hidden" far-route option + unified Preview Timing (Early/Medium/Late). */
    private static void farHiddenGate() throws Exception {
        Class<?> settings = com.luka.carplay.connectivity.CarPlaySettingsUi.class;
        Field far = field(settings, "currentRgiFar");
        Field timing = field(settings, "currentRgiFarTiming");
        int saved = far.getInt(null);
        int savedTiming = timing.getInt(null);
        try {
            // 1. Unified thresholds apply to both Follow road when far and Hidden.
            int[] timings = {
                com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_FAR_TIMING_EARLY,
                com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_FAR_TIMING_MEDIUM,
                com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_FAR_TIMING_LATE
            };
            int[] cityLimits = { 1500, 750, 350 };
            int[] hwyLimits = { 3000, 2000, 1600 };
            for (int t = 0; t < timings.length; t++) {
                timing.setInt(null, timings[t]);
                far.setInt(null, com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_FAR_STRAIGHT);
                Fixture fs = new Fixture();
                try {
                    fs.feed(GATE_ROUTE + "dist_maneuver_m:n:" + (cityLimits[t] + 1) + "\n");
                    check(fs.renderer.icon == RendererMapper.ICON_APPROACH,
                        "Follow road must stay straight past city limit for timing " + t);
                    fs.feed("dist_maneuver_m:n:" + cityLimits[t] + "\n");
                    check(fs.renderer.icon == 2 && !BAPBridge.isBeyondRevealDistance(fs.state, false),
                        "Follow road and Hidden must reveal at same city limit for timing " + t);
                    fs.feed("m0_distance:n:9000\ndist_maneuver_m:n:" + (hwyLimits[t] + 1) + "\n");
                    check(BAPBridge.isBeyondRevealDistance(fs.state, false),
                        "highway must stay beyond limit+1 for timing " + t);
                    fs.feed("dist_maneuver_m:n:" + hwyLimits[t] + "\n");
                    check(fs.renderer.icon == 2 && !BAPBridge.isBeyondRevealDistance(fs.state, false),
                        "highway must reveal at exact limit for timing " + t);
                } finally { fs.close(); }
            }

            // 2. City and highway reveal, margin, unknown distance and arrivals (using Late = 350/1600).
            timing.setInt(null, com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_FAR_TIMING_LATE);
            Fixture f = new Fixture();
            try {
                f.feed(GATE_ROUTE + "dist_maneuver_m:n:350\n");
                check(!BAPBridge.isBeyondRevealDistance(f.state, false), "reopen at 350 m in the city");
                f.feed("dist_maneuver_m:n:351\n");
                check(BAPBridge.isBeyondRevealDistance(f.state, false), "closed overlay stays closed past 350 m");
                check(!BAPBridge.isBeyondRevealDistance(f.state, true), "open overlay survives threshold jitter");
                f.feed("dist_maneuver_m:n:500\n");
                check(!BAPBridge.isBeyondRevealDistance(f.state, true), "margin edge stays open for a quick next turn");
                f.feed("dist_maneuver_m:n:501\n");
                check(BAPBridge.isBeyondRevealDistance(f.state, true), "open overlay closes past the margin");
                f.feed("dist_maneuver_m:n:0\n");
                check(!BAPBridge.isBeyondRevealDistance(f.state, false), "at-the-turn distance must fail visible");
                f.feed("m0_distance:n:9000\ndist_maneuver_m:n:1600\n");
                check(!BAPBridge.isBeyondRevealDistance(f.state, false), "highway reopens at 1600 m");
                f.feed("dist_maneuver_m:n:1601\n");
                check(BAPBridge.isBeyondRevealDistance(f.state, false), "highway stays closed past 1600 m");
                f.feed("dist_maneuver_m:n:1750\n");
                check(!BAPBridge.isBeyondRevealDistance(f.state, true), "highway margin edge stays open");
                f.feed("dist_maneuver_m:n:1751\n");
                check(BAPBridge.isBeyondRevealDistance(f.state, true), "highway closes past the margin");
                f.feed("m0_type:n:" + ManeuverMapper.MT_ARRIVE_AT_DESTINATION + "\ndist_maneuver_m:n:9000\n");
                check(!BAPBridge.isBeyondRevealDistance(f.state, false), "arrival is always near, like stock");
            } finally { f.close(); }

            // 3. The gate drives the stock stop/start path once per crossing and holds the RGI state.
            far.setInt(null, com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_FAR_HIDDEN);
            f = new Fixture();
            try {
                GateBridge g = gateBridge(f);
                f.feed(GATE_ROUTE + "dist_maneuver_m:n:5000\n");
                check(!rgActive(f) && g.stops == 1 && g.ends == 1 && g.starts == 0
                    && !AltScreenModule.isNavActive(), "far route must take the stock close path once");
                check(farHold(), "closing must hold the hook's RGI state so Maps' own card stays off");
                f.feed("dist_maneuver_m:n:4000\n");
                f.feed("dist_maneuver_m:n:351\n");
                check(!rgActive(f) && g.stops == 1 && g.starts == 0 && farHold(),
                    "far updates must not close or open again");
                f.feed("dist_maneuver_m:n:350\n");
                check(rgActive(f) && g.starts == 1 && AltScreenModule.isNavActive() && !farHold(),
                    "reaching the reveal distance must take the stock start path, then release the hold");
                f.feed("dist_maneuver_m:n:400\n");
                f.feed("dist_maneuver_m:n:500\n");
                f.feed("dist_maneuver_m:n:420\n");
                check(rgActive(f) && g.stops == 1 && g.starts == 1, "threshold jitter must not flap the overlay");
                f.feed("dist_maneuver_m:n:100\n");
                f.feed("dist_maneuver_m:n:450\n");   // the next turn follows quickly
                check(rgActive(f) && g.stops == 1 && g.starts == 1, "a quick next turn keeps the overlay open");
                f.feed("dist_maneuver_m:n:501\n");
                check(!rgActive(f) && g.stops == 2 && g.starts == 1 && farHold(), "past the margin it closes again");
                f.feed("dist_maneuver_m:n:300\n");
                check(rgActive(f) && g.starts == 2 && !farHold(), "and reopens at the reveal distance");
            } finally { f.close(); }

            // 4. Without the Hidden choice the stock behaviour is untouched.
            far.setInt(null, com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_FAR_NEXT);
            f = new Fixture();
            try {
                GateBridge g = gateBridge(f);
                f.feed(GATE_ROUTE + "dist_maneuver_m:n:5000\n");
                f.feed("dist_maneuver_m:n:3000\n");
                f.feed("dist_maneuver_m:n:1400\n");
                check(rgActive(f) && g.stops == 0 && g.ends == 0 && g.starts == 0 && !farHold(),
                    "far-route gate acted while Hidden was not selected");
            } finally { f.close(); }

            // 5. Leaving Hidden or changing Preview Timing while stationary reopens immediately.
            far.setInt(null, com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_FAR_HIDDEN);
            timing.setInt(null, com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_FAR_TIMING_LATE);
            f = new Fixture();
            try {
                GateBridge g = gateBridge(f);
                f.feed(GATE_ROUTE + "dist_maneuver_m:n:900\n");
                check(!rgActive(f) && g.stops == 1, "setup: closed at 900 m under Late");
                timing.setInt(null, com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_FAR_TIMING_EARLY);
                call(f, "driveCachedPresentation", new Class<?>[0]);
                check(rgActive(f) && g.starts == 1 && !farHold(),
                    "switching Preview Timing to Early at 900 m must reopen immediately");
                timing.setInt(null, com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_FAR_TIMING_LATE);
                call(f, "driveCachedPresentation", new Class<?>[0]);
                check(!rgActive(f) && g.stops == 2 && farHold(),
                    "switching Preview Timing back to Late at 900 m must close immediately");
                far.setInt(null, com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_FAR_NEXT);
                call(f, "driveCachedPresentation", new Class<?>[0]);
                check(rgActive(f) && g.starts == 2 && !farHold(),
                    "leaving Hidden while stationary must reopen immediately");
            } finally { f.close(); }
        } finally { far.setInt(null, saved); timing.setInt(null, savedTiming); AltScreenModule.setFarHold(false); }
    }

    private static boolean infoOnly(GateBridge g) throws Exception {
        return field(BAPBridge.class, "infoOnly").getBoolean(g);
    }
    private static boolean positionBlocked() throws Exception {
        return field(com.luka.carplay.core.AltScreenNavStatusGate.class, "desiredCurrentPositionBlocked").getBoolean(null);
    }
    private static boolean closedByGate(Fixture f) throws Exception {
        return field(RouteGuidance.class, "closedByFarGate").getBoolean(f.rg);
    }
    private static String lastPosition(Fixture f) {
        return f.hud.positionTexts.isEmpty() ? null : f.hud.positionTexts.get(f.hud.positionTexts.size() - 1);
    }
    private static String lastTurnTo(Fixture f) {
        return f.hud.turnToTexts.isEmpty() ? null : f.hud.turnToTexts.get(f.hud.turnToTexts.size() - 1);
    }
    private static Object call(Fixture f, String name, Class<?>[] types, Object... args) throws Exception {
        Method m = RouteGuidance.class.getDeclaredMethod(name, types);
        m.setAccessible(true);
        return m.invoke(f.rg, args);
    }
    private static final String TEXT_ROUTE = GATE_ROUTE + "m0_name:s:Oak Avenue\ncurrent_road:s:Main Street\n";
    /** After a release the status bar is handed back: text cleared, stock ungated, hold and flags dropped. */
    private static void checkReleased(Fixture f, GateBridge g, String why) throws Exception {
        check("".equals(lastPosition(f)), why + ": status text must be cleared, was " + lastPosition(f));
        check(!positionBlocked(), why + ": stock status text must be ungated");
        check(!farHold() && !closedByGate(f) && !infoOnly(g), why + ": hold and flags must be dropped");
        check(!AltScreenModule.isRouteInfoActive(), why + ": route info must not stay active");
    }
    /** "Hidden" option: the status text and the roller click keep working while the overlay is closed. */
    private static void farHiddenStatusText() throws Exception {
        Class<?> settings = com.luka.carplay.connectivity.CarPlaySettingsUi.class;
        Field far = field(settings, "currentRgiFar");
        Field rgiOn = field(settings, "currentRgiEnabled");
        int savedFar = far.getInt(null), savedRgi = rgiOn.getInt(null);
        final int[] clicks = {0};
        AltScreenModule.InfoModeListener counter = new AltScreenModule.InfoModeListener() {
            public void onInfoModeToggle() { clicks[0]++; }
        };
        try {
            far.setInt(null, com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_FAR_HIDDEN);

            // 1. The close keeps the text; the click and a road change work; a long name still scrolls.
            Fixture f = new Fixture();
            try {
                GateBridge g = gateBridge(f);
                f.feed(TEXT_ROUTE + "dist_maneuver_m:n:5000\n");
                check(!rgActive(f) && g.stops == 1 && g.ends == 1, "setup: closed by the gate");
                check(!f.hud.positionTexts.contains(""), "the close must never blank FctID 19 status text");
                check(!f.hud.turnToTexts.contains(""), "the close must never blank FctID 20 turnTo text");
                check(lastTurnTo(f) != null && lastTurnTo(f).indexOf("Oak Avenue") >= 0,
                    "turnTo text must be published while closed, was " + lastTurnTo(f));
                check(positionBlocked() && infoOnly(g), "stock must stay gated off the status text while closed: blocked="
                    + positionBlocked() + " infoOnly=" + infoOnly(g));
                check(AltScreenModule.isRouteInfoActive(), "route info must stay active while closed");

                AltScreenModule.setInfoModeListener(counter);
                AltScreenModule.onSteeringWheelOkPressed();
                check(clicks[0] == 1, "the roller click must reach the route-info listener while closed");
                call(f, "requestInfoModeToggle", new Class<?>[0]);
                check(field(RouteGuidance.class, "desiredInfoPhase").getInt(f.rg) == 1,
                    "the click must toggle the info phase while closed");
                check(((Boolean) call(f, "driveInfoPresentation", new Class<?>[]{int.class}, 1)).booleanValue()
                    && field(BAPBridge.class, "infoPhase").getInt(g) == 1, "phase 1 must be applied while closed");
                call(f, "driveInfoPresentation", new Class<?>[]{int.class}, 0);
                check(field(BAPBridge.class, "infoPhase").getInt(g) == 0
                    && lastTurnTo(f).indexOf("Oak Avenue") >= 0, "toggling back must restore the road text");

                f.feed("m0_name:s:Elm Street\n");
                check(lastTurnTo(f).indexOf("Elm Street") >= 0, "a road change must refresh the status text while closed");

                StringBuilder longName = new StringBuilder();
                for (int i = 0; i < 12; i++) longName.append("Boulevard").append(i).append(' ');
                f.feed("m0_name:s:" + longName + "\n");
                int before = f.hud.turnToTexts.size();
                long t0 = System.currentTimeMillis();
                for (int i = 1; i <= 6; i++) g.tickPositionScroll(t0 + i * 3000L);
                check(f.hud.turnToTexts.size() > before, "a long turnTo text must keep scrolling while closed");
            } finally { f.close(); AltScreenModule.clearInfoModeListener(counter); }
            resetStatusState();

            // 2. A reopen takes the text back and drops the hold.
            f = new Fixture();
            try {
                GateBridge g = gateBridge(f);
                f.feed(TEXT_ROUTE + "dist_maneuver_m:n:5000\n");
                f.feed("dist_maneuver_m:n:300\n");
                check(rgActive(f) && g.starts == 1 && !infoOnly(g) && !farHold() && AltScreenModule.isNavActive(),
                    "reopen must own the text again and drop the hold");
            } finally { f.close(); }
            resetStatusState();

            // 2b. The trip times survive the close: a click right after it must show them, not the road.
            f = new Fixture();
            try {
                GateBridge g = gateBridge(f);
                f.feed(TEXT_ROUTE + "time_remaining_seconds:n:1800\neta_seconds:n:4102444800\ndist_maneuver_m:n:300\n");
                check(rgActive(f), "setup: open near the turn");
                f.feed("dist_maneuver_m:n:5000\n");
                check(!rgActive(f) && infoOnly(g), "setup: closed with no new ETA frame since");
                call(f, "requestInfoModeToggle", new Class<?>[0]);
                call(f, "driveInfoPresentation", new Class<?>[]{int.class}, 1);
                check(lastPosition(f) != null && lastPosition(f).indexOf("Oak Avenue") < 0 && lastPosition(f).length() > 0,
                    "first click after the close must show the trip summary, was " + lastPosition(f));
            } finally { f.close(); }
            resetStatusState();

            // 3. The route really ends while closed.
            f = new Fixture();
            try {
                GateBridge g = gateBridge(f);
                f.feed(TEXT_ROUTE + "dist_maneuver_m:n:5000\n");
                AltScreenModule.setInfoModeListener(counter);
                f.feed("route_state:n:0\n");
                checkReleased(f, g, "route end while closed");
                int clicksBefore = clicks[0];
                AltScreenModule.onSteeringWheelOkPressed();
                check(clicks[0] == clicksBefore, "no click may reach route info after the route ended");
            } finally { f.close(); AltScreenModule.clearInfoModeListener(counter); }
            resetStatusState();

            // 4. A session reset frame (re-identify or disconnect) while closed.
            f = new Fixture();
            try {
                GateBridge g = gateBridge(f);
                f.feed(TEXT_ROUTE + "dist_maneuver_m:n:5000\n");
                f.feed("disconnect_reason:s:usb_unplugged\n");
                checkReleased(f, g, "session reset while closed");
            } finally { f.close(); }
            resetStatusState();

            // 5. RouteGuidance.stop() (module stop, replug) while closed.
            f = new Fixture();
            try {
                GateBridge g = gateBridge(f);
                f.feed(TEXT_ROUTE + "dist_maneuver_m:n:5000\n");
                f.rg.stop();
                checkReleased(f, g, "stop while closed");
            } finally { f.close(); }
            resetStatusState();

            // 5b. Transient bap.onStart() failure on reopen must keep farHold + infoOnly until retry succeeds.
            f = new Fixture();
            try {
                GateBridge g = gateBridge(f);
                f.feed(TEXT_ROUTE + "dist_maneuver_m:n:5000\n");
                check(!rgActive(f) && farHold() && infoOnly(g), "setup: closed before transient onStart failure");
                g.startFailures = 1;
                f.feed("dist_maneuver_m:n:350\n");
                check(!rgActive(f) && farHold() && infoOnly(g) && positionBlocked()
                    && !"".equals(lastPosition(f)),
                    "transient onStart failure on reopen must preserve farHold and status text");
                call(f, "driveCachedPresentation", new Class<?>[0]);
                check(rgActive(f) && g.starts == 1 && !farHold() && !infoOnly(g),
                    "retry after onStart failure must reopen and release farHold");
            } finally { f.close(); }
            resetStatusState();

            // 6. Route Guidance switched off while closed, via a frame and via the settings worker.
            for (int path = 0; path < 2; path++) {
                far.setInt(null, com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_FAR_HIDDEN);
                rgiOn.setInt(null, com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_ENABLED_ON);
                f = new Fixture();
                try {
                    GateBridge g = gateBridge(f);
                    f.feed(TEXT_ROUTE + "dist_maneuver_m:n:5000\n");
                    check(!rgActive(f) && infoOnly(g), "setup: closed with the text held");
                    rgiOn.setInt(null, com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_ENABLED_OFF);
                    if (path == 0) f.feed("dist_maneuver_m:n:4900\n");
                    else call(f, "driveCachedPresentation", new Class<?>[0]);
                    checkReleased(f, g, "Route Guidance off while closed, path " + path);
                    check(!rgActive(f) && g.starts == 0, "Route Guidance off must not reopen the overlay");
                } finally { f.close(); rgiOn.setInt(null, savedRgi); }
                resetStatusState();
            }

            // 7. Without the Hidden choice none of this exists.
            far.setInt(null, com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_FAR_NEXT);
            f = new Fixture();
            try {
                GateBridge g = gateBridge(f);
                f.feed(TEXT_ROUTE + "dist_maneuver_m:n:5000\n");
                AltScreenModule.setInfoModeListener(counter);
                int clicksBefore = clicks[0];
                AltScreenModule.onSteeringWheelOkPressed();
                check(rgActive(f) && !infoOnly(g) && !closedByGate(f) && !farHold(),
                    "info-only state appeared while Hidden was not selected");
                check(clicks[0] == clicksBefore + 1, "the stock click path must be unchanged");
            } finally { f.close(); AltScreenModule.clearInfoModeListener(counter); }
        } finally {
            far.setInt(null, savedFar);
            rgiOn.setInt(null, savedRgi);
            resetStatusState();
        }
    }
    private static void followingTurns() throws Exception {
        Class<?> settings = com.luka.carplay.connectivity.CarPlaySettingsUi.class;
        Field enabled = field(settings, "currentRgiFollowingTurn");
        Field preview = field(settings, "currentRgiFar");
        int saved = preview.getInt(null);
        Fixture f = new Fixture();
        try {
            f.feed("route_generation:n:801\nroute_state:n:1\nmaneuver_count:n:3\nmaneuver_list:s:0,7,1\n"
                + "m0_ver:n:1\nm0_type:n:23\nm0_distance:n:5000\ndist_maneuver_m:n:500\n"
                + "m7_ver:n:3\nm7_type:n:47\nm7_distance:n:100\nm1_ver:n:1\nm1_type:n:2\nm1_distance:n:80\n");
            Renderer r = f.renderer;
            check(enabled.getInt(null) == 0 && r.icon == RendererMapper.ICON_TURN && r.following == 0,
                "following turn default must leave the exit ramp alone");
            int primary = r.angle, hud = f.hud.direction;
            enabled.setInt(null, 1);
            f.replay();
            check(r.following == -1 && r.refreshed && r.angle == primary && f.hud.direction == hud
                && f.hud.descriptorCount == 1, "the HUD keeps just the primary maneuver");
            f.feed("m7_distance:n:201\n");
            check(r.following == 0 && r.refreshed, "201 m between turns must suppress the second");
            int writes = r.writes;
            f.feed("dist_maneuver_m:n:150\n");
            check(r.writes == writes, "vehicle distance is not the distance between turns");
            f.feed("m7_distance:n:200\n");
            check(r.following == -1 && r.writes == writes+1 && r.refreshed, "late distance at 200 m");
            f.feed("m7_distance:n:1\n");
            check(r.writes == writes+1, "unchanged arrow must not resend geometry");
            f.feed("m7_distance:n:0\n");
            check(r.following == 0, "zero spacing must not invent a second turn");
            f.feed("m7_distance:n:100\nm7_type:n:4\n");
            check(r.following == 0, "unsupported type must not skip to a later slot");
            f.feed("m7_type:n:1\nm7_junction_type:n:1\n");
            check(r.following == 0, "roundabout junction must not use a simple turn");
            f.feed("m7_junction_type:n:0\n");
            check(r.following == -1, "known left restored");
            f.feed("m7_ver:n:4\nm7_type:n:2\n");
            check(r.following == 0, "new slot version cannot inherit spacing");
            r.failures = 1;
            f.feed("m7_distance:n:80\n");
            check(r.following == 0, "failed enqueue was published");
            f.replay();
            check(r.following == 1 && r.refreshed, "right turn replay after failure");
            f.feed("maneuver_list:s:0\n");
            check(r.following == 0, "count cannot supply a missing list entry");
            f.feed("maneuver_list:s:0,1\n");
            check(r.following == 1 && r.angle == primary && f.hud.direction == hud, "restored ordered list");
            f.feed("m0_type:n:6\n");
            check(r.following == 0, "roundabout entry is not a primary turn");
            f.feed("m0_type:n:1\n");
            check(r.following == 1 && !r.refreshed, "ordinary left then right");
            f.feed("maneuver_list:s:0,0\n");
            check(r.following == 0, "duplicate slot cannot be its own second turn");
            f.feed("maneuver_list:s:0,1\n");
            check(r.following == 1, "list correction restores second turn");
            preview.setInt(null, com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_FAR_STRAIGHT);
            f.feed("dist_maneuver_m:n:8000\n");
            check(r.icon == RendererMapper.ICON_APPROACH && r.following == 0,
                "far preview cannot expose the following turn ahead of the primary");
            f.feed("dist_maneuver_m:n:100\n");
            check(r.icon == RendererMapper.ICON_TURN && r.following == 1, "both turns return near the junction");
            enabled.setInt(null, 0);
            f.replay();
            check(r.following == 0 && r.refreshed, "disabling clears cached arrow");
            enabled.setInt(null, 1);
            f.replay();
            f.feed("route_generation:n:802\nroute_state:n:1\nmaneuver_count:n:2\nmaneuver_list:s:0,1\n"
                + "m0_ver:n:1\nm0_type:n:2\n");
            check(r.following == 0, "new route must not inherit second turn");
        } finally {
            preview.setInt(null, saved);
            enabled.setInt(null, 0);
            f.close();
        }
    }

    private static void resetStatusState() {
        AltScreenModule.setFarHold(false);
        com.luka.carplay.core.AltScreenNavStatusGate.setCurrentPositionInfoBlocked(false);
    }
    public static void main(String[] args) throws Exception {
        Log.setLevel(-1);
        followingTurns();
        sourceStacks();
        missingJunction();
        farStraightTransition();
        farHiddenGate();
        farHiddenStatusText();
        distanceOwnership();
        blinkGapPhases();
        progressOptions();
        presentationMatrix();
        presentationLifecycle();
        List<int[]> permutations = new ArrayList<int[]>();
        permute(new int[]{0, 1, 2, 3, 4, 5}, 0, permutations);
        check(permutations.size() == 720, "six distinct fields must have 720 arrival orders");
        for (int mode = 0; mode < 3; mode++) for (int[] order : permutations) run(order, mode);
        System.out.println("ManeuverFieldArrivalTest: PASS (720 orders x 3 modes = " + cases + " cases, " + checks
            + " checks; initial route, reused-slot reroute, failed enqueue/replay, stale deltas and look-ahead)");
    }
}
