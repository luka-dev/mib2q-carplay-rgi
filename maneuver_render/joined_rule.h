/*
 * Joined arrow (#232): which (current, following) pairs the renderer draws as
 * one arrow, and which roads of the second junction it keeps. Java decides
 * that the two turns are close; this decides that the pair still reads as one
 * route. Any pair refused here keeps the normal arrow and the Following Turn
 * card.
 *
 * Set from a render of every first x second maneuver (both crops, 2D and 3D,
 * plus edge cases) in the PR:
 *   - the first maneuver must lead somewhere: not none or an arrival;
 *   - the second must be a separate junction: not none, and not the
 *     "leave roundabout" stage of the roundabout being driven;
 *   - no turn past 150 degrees on either side of the pair (it folds back
 *     onto its own junction);
 *   - after a U-turn the route runs back beside the car's own approach road,
 *     so the second may not turn toward that road (its arrow would lie on
 *     the car's blue lane), and may not be a roundabout or another U-turn
 *     (both would sit on top of the approach road).
 * The second junction drops its side roads on the far side from its turn
 * when the first maneuver doubles back (a U-turn or a turn of 120 degrees or
 * more): those roads point back across the first junction and read as one
 * more crossing.
 * Angles are signed degrees, negative = left; the rule is mirror-symmetric,
 * so left-hand traffic and mirrored pairs get the same answer.
 */
#ifndef CR_JOINED_RULE_H
#define CR_JOINED_RULE_H

#include "maneuver.h"

#define CR_JOIN_MAX_TURN     150.0f
#define CR_JOIN_DOUBLES_BACK 120.0f
#define CR_JOIN_STRAIGHT_ARM  20.0f
#define CR_JOIN_ENTRY_ARM    170.0f

static inline float cr_join_abs(float v) { return v < 0.0f ? -v : v; }

/* -1 left, +1 right, 0 straight or unknown: where the maneuver leaves the road. */
static inline int cr_join_side(const maneuver_state_t *m) {
    switch (m->icon) {
    case ICON_TURN:
        if (cr_join_abs(m->exit_angle) < CR_JOIN_STRAIGHT_ARM) return 0;
        return m->exit_angle < 0.0f ? -1 : 1;
    case ICON_UTURN:   /* as draw_uturn: the direction, else across the oncoming lanes */
        if (m->direction != 0) return m->direction < 0 ? -1 : 1;
        return m->driving_side == 0 ? -1 : 1;
    case ICON_EXIT: case ICON_LANE_CHANGE: case ICON_MERGE: case ICON_ARRIVED:
        return m->direction < 0 ? -1 : m->direction > 0 ? 1 : 0;
    default:
        return 0;
    }
}

static inline int cr_join_doubles_back(const maneuver_state_t *a) {
    return a->icon == ICON_UTURN
        || (a->icon == ICON_TURN && cr_join_abs(a->exit_angle) >= CR_JOIN_DOUBLES_BACK);
}

static inline int cr_joined_pair_ok(const maneuver_state_t *a, const maneuver_state_t *b) {
    if (!a || !b) return 0;
    if (a->icon <= ICON_NONE || a->icon >= ICON_COUNT || a->icon == ICON_ARRIVED) return 0;
    if (b->icon <= ICON_NONE || b->icon >= ICON_COUNT || b->icon == ICON_ROUNDABOUT_EXIT) return 0;
    if (!(a->exit_angle == a->exit_angle) || !(b->exit_angle == b->exit_angle)) return 0;  /* NaN */
    if (a->icon == ICON_TURN && cr_join_abs(a->exit_angle) > CR_JOIN_MAX_TURN) return 0;
    if (b->icon == ICON_TURN && cr_join_abs(b->exit_angle) > CR_JOIN_MAX_TURN) return 0;
    if (a->icon == ICON_UTURN) {
        int side = cr_join_side(b);
        if (b->icon == ICON_ROUNDABOUT || b->icon == ICON_UTURN) return 0;
        if (side != 0 && side == cr_join_side(a)) return 0;
    }
    return 1;
}

/* Filters the second junction's side roads in place; returns the new count. */
static inline int cr_joined_prune_second(const maneuver_state_t *a, const maneuver_state_t *b,
                                         float *angles, int count) {
    int i, n = 0, side;
    if (!angles || count <= 0) return 0;
    if (!a || !b || !cr_join_doubles_back(a) || b->icon != ICON_TURN) return count;
    side = cr_join_side(b);
    if (side == 0) return count;
    for (i = 0; i < count; ++i) {
        float r = angles[i], m = cr_join_abs(r);
        if (m >= CR_JOIN_STRAIGHT_ARM && m <= CR_JOIN_ENTRY_ARM && (r < 0.0f ? -1 : 1) != side)
            continue;
        angles[n++] = r;
    }
    return n;
}

#endif
