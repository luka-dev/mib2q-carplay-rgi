package com.luka.carplay.rgd;

import com.luka.carplay.core.CarPlayApp;

/** One resolved instruction shared by HUD and renderer. Raw route data stays
 * untouched; RouteGuidance/BAP session ownership decides whether guidance is active. */
final class ManeuverPresentation {
    static final ManeuverPresentation NONE = new ManeuverPresentation(-1,
        ManeuverMapper.NO_SYMBOL, ManeuverMapper.DIR_STRAIGHT);
    static final ManeuverPresentation FOLLOW = new ManeuverPresentation(-1,
        ManeuverMapper.FOLLOW_STREET, ManeuverMapper.DIR_STRAIGHT);

    final int slot;
    final int main;
    final int direction;
    final ManeuverSemantics semantics;
    final RoundaboutSchematic schematic;

    private ManeuverPresentation(int slot, int main, int direction) {
        this(slot, main, direction, null, null);
    }

    private ManeuverPresentation(int slot, int main, int direction, ManeuverSemantics semantics,
                                 RoundaboutSchematic schematic) {
        this.slot = slot;
        this.main = main;
        this.direction = direction;
        this.semantics = semantics;
        this.schematic = schematic;
    }

    boolean hasManeuver() { return slot >= 0; }

    private static final int FOLLOWING_TURN_MAX_M = 200;

    // A compact arrow can only express an unambiguous left or right turn.
    // Use the second listed slot's step length (from the first turn), never
    // the distance from the vehicle to the first turn or the next cache slot.
    int followingTurn(RouteGuidance.State s) {
        if (!hasManeuver() || main != ManeuverMapper.TURN || direction == ManeuverMapper.DIR_STRAIGHT
                || s.routeState != RouteGuidance.ROUTE_STATE_ROUTE_SET || s.maneuverCount < 2
                || currentSlot(s) != slot || s.maneuverOrder.length < 2 || s.mVer[slot] < 0) return 0;
        int primary = s.mType[slot];
        if (turnSide(primary) == 0 && primary != ManeuverMapper.MT_OFF_RAMP
                && primary != ManeuverMapper.MT_ON_RAMP && primary != ManeuverMapper.MT_KEEP_LEFT
                && primary != ManeuverMapper.MT_KEEP_RIGHT) return 0;
        int next = s.maneuverOrder[1];
        if (next < 0 || next >= s.mType.length || next == slot || s.mVer[next] < 0
                || s.mDistance[next] <= 0 || s.mDistance[next] > FOLLOWING_TURN_MAX_M) return 0;
        if (s.mJunctionType[next] != ManeuverMapper.JUNCTION_SINGLE_INTERSECTION
                && s.mJunctionType[next] != ManeuverMapper.JUNCTION_NOT_SET) return 0;
        return turnSide(s.mType[next]);
    }

    private static int turnSide(int type) {
        switch (type) {
            case ManeuverMapper.MT_LEFT_TURN:
            case ManeuverMapper.MT_SLIGHT_LEFT_TURN:
            case ManeuverMapper.MT_SHARP_LEFT_TURN:
            case ManeuverMapper.MT_LEFT_TURN_AT_END:
            case ManeuverMapper.MT_HIGHWAY_OFF_RAMP_LEFT:
                return -1;
            case ManeuverMapper.MT_RIGHT_TURN:
            case ManeuverMapper.MT_SLIGHT_RIGHT_TURN:
            case ManeuverMapper.MT_SHARP_RIGHT_TURN:
            case ManeuverMapper.MT_RIGHT_TURN_AT_END:
            case ManeuverMapper.MT_HIGHWAY_OFF_RAMP_RIGHT:
                return 1;
            default:
                return 0;
        }
    }

    static int currentSlot(RouteGuidance.State s) {
        if (s.maneuverOrder == null || s.maneuverOrder.length == 0) return -1;
        int slot = s.maneuverOrder[0];
        return slot >= 0 && slot < s.mType.length ? slot : -1;
    }

    static int vehicleDrivingSide() {
        try {
            return CarPlayApp.isVehicleRightHandDrive()
                ? ManeuverMapper.DRIVING_SIDE_LEFT
                : ManeuverMapper.DRIVING_SIDE_RIGHT;
        } catch (NoClassDefFoundError e) {
            return ManeuverMapper.DRIVING_SIDE_RIGHT;
        }
    }

    static ManeuverPresentation resolve(RouteGuidance.State s, boolean active) {
        return resolve(s, active, vehicleDrivingSide());
    }

    static ManeuverPresentation resolve(RouteGuidance.State s, boolean active, int fallbackDrivingSide) {
        if (!active) return NONE;
        // Only the current list entry is authoritative. Count is a total, not
        // availability; a missing/unknown current entry must never borrow look-ahead.
        int slot = currentSlot(s);
        if (slot < 0 || !ManeuverMapper.isValidType(s.mType[slot]))
            return FOLLOW;
        NavigationStack stack = NavigationStack.forSource(s.sourceName);
        ManeuverSemantics semantics = stack.resolve(
            s.mType[slot], s.mJunctionType[slot], s.mDrivingSide[slot], fallbackDrivingSide,
            s.mTurnAngle[slot], anglePresent(s, slot));
        int[] mapped = ManeuverMapper.map(semantics.mappingType(), semantics.angle,
            semantics.junctionType, semantics.drivingSide, semantics.anglePresent);
        if (mapped[0] == ManeuverMapper.NO_INFO || mapped[0] == ManeuverMapper.NO_SYMBOL)
            return FOLLOW;
        RoundaboutSchematic schematic = stack == NavigationStack.YANDEX
            ? RoundaboutSchematic.create(semantics, s.mJunctionAngles[slot]) : null;
        return new ManeuverPresentation(slot, mapped[0],
            schematic == null ? mapped[1] : schematic.direction, semantics, schematic);
    }

    static boolean anglePresent(RouteGuidance.State s, int slot) {
        return (s.mTurnAnglePresent != null && slot < s.mTurnAnglePresent.length
                && s.mTurnAnglePresent[slot])
            || s.mTurnAngle[slot] != -1;
    }
}
