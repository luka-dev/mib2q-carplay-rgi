/* Joined arrow (#232): CMD_JOINED decoding, the pair rule and the second
 * junction's road pruning (maneuver_render/joined_rule.h). */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "maneuver_command.h"
#include "joined_rule.h"

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

static maneuver_state_t m(int icon, float angle, int dir, int side) {
    maneuver_state_t v;
    memset(&v, 0, sizeof(v));
    v.icon = icon; v.exit_angle = angle; v.direction = dir; v.driving_side = side;
    return v;
}

static void put16(uint8_t *p, int v) { p[0] = (uint8_t)((v >> 8) & 0xff); p[1] = (uint8_t)(v & 0xff); }

static void decoding(void) {
    cr_cmd_t cmd;
    cr_joined_t j;
    maneuver_state_t cur = m(ICON_TURN, 67.5f, 0, 0);
    memset(&cmd, 0, sizeof(cmd));
    cmd.cmd = CMD_JOINED;
    CHECK(!cr_decode_joined(&cmd, &j) && j.next.icon == ICON_NONE);       /* no pair */
    CHECK(!cr_joined_belongs(&j, &cur));
    cmd.flags = MAN_FLAG_BAP_GEOMETRY;
    cmd.payload[0] = ICON_TURN; cmd.payload[1] = (uint8_t)(int8_t)-1; put16(cmd.payload + 2, -180);
    cmd.payload[4] = 1; cmd.payload[5] = 2; put16(cmd.payload + 6, 180); put16(cmd.payload + 8, 0);
    cmd.payload[42] = ICON_TURN; cmd.payload[43] = 0; put16(cmd.payload + 44, 135);
    CHECK(cr_decode_joined(&cmd, &j));
    CHECK(j.next.icon == ICON_TURN && j.next.direction == -1 && j.next.exit_angle == -90.0f);
    CHECK(j.next.driving_side == 1 && j.next.junction_angle_count == 2 && j.next.junction_angles[0] == 90.0f);
    CHECK(j.next.bap_geometry == 1);
    CHECK(cr_joined_belongs(&j, &cur));                                  /* 135 half-degrees = 67.5 */
    cur.exit_angle = 90;   CHECK(!cr_joined_belongs(&j, &cur));            /* another current turn */
    cur.exit_angle = 67.5f; cur.direction = 1; CHECK(!cr_joined_belongs(&j, &cur));
    cur.direction = 0; cur.icon = ICON_EXIT; CHECK(!cr_joined_belongs(&j, &cur));
    cmd.payload[42] = ICON_EXIT; cmd.payload[43] = (uint8_t)(int8_t)-1;   /* exit left: signed */
    CHECK(cr_decode_joined(&cmd, &j) && j.first_direction == -1);
    cur.direction = -1; CHECK(cr_joined_belongs(&j, &cur));
    cmd.flags = 0; put16(cmd.payload + 44, 135);                         /* whole degrees */
    CHECK(cr_decode_joined(&cmd, &j) && j.first_exit_angle == 135.0f && j.next.exit_angle == -180.0f);
    cmd.flags = MAN_FLAG_BAP_GEOMETRY;
    cmd.flags |= MAN_FLAG_SNAP_TO_ROAD;
    CHECK(cr_decode_joined(&cmd, &j) && j.next.bap_geometry == 0);
    cmd.payload[0] = ICON_COUNT;                                         /* unknown icon: no pair */
    CHECK(!cr_decode_joined(&cmd, &j) && j.first_icon == 0);
}

/* The matrix rows and columns, right-hand traffic: icon, angle, direction. */
typedef struct { const char *name; int icon; float angle; int dir; } kind_t;
static const kind_t first[] = {
    {"straight", ICON_APPROACH, 0, 0}, {"slight right", ICON_TURN, 45, 0}, {"right", ICON_TURN, 90, 0},
    {"sharp right", ICON_TURN, 135, 0}, {"u-turn", ICON_UTURN, -180, 0}, {"keep right", ICON_LANE_CHANGE, 0, 1},
    {"exit right", ICON_EXIT, 0, 1}, {"rab 1st", ICON_ROUNDABOUT, 90, 0}, {"rab straight", ICON_ROUNDABOUT, 0, 0},
    {"rab 3rd", ICON_ROUNDABOUT, -90, 0}, {"leave rab", ICON_ROUNDABOUT_EXIT, 0, 0}};
static const kind_t second[] = {
    {"slight left", ICON_TURN, -45, 0}, {"slight right", ICON_TURN, 45, 0}, {"left", ICON_TURN, -90, 0},
    {"right", ICON_TURN, 90, 0}, {"sharp left", ICON_TURN, -135, 0}, {"sharp right", ICON_TURN, 135, 0},
    {"u-turn", ICON_UTURN, -180, 0}, {"keep left", ICON_LANE_CHANGE, 0, -1}, {"keep right", ICON_LANE_CHANGE, 0, 1},
    {"exit left", ICON_EXIT, 0, -1}, {"exit right", ICON_EXIT, 0, 1}, {"rab 1st", ICON_ROUNDABOUT, 90, 0},
    {"rab straight", ICON_ROUNDABOUT, 0, 0}, {"rab 3rd", ICON_ROUNDABOUT, -90, 0},
    {"leave rab", ICON_ROUNDABOUT_EXIT, 0, 0}, {"arrive left", ICON_ARRIVED, 0, -1},
    {"arrive ahead", ICON_ARRIVED, 0, 0}, {"arrive right", ICON_ARRIVED, 0, 1}};

static maneuver_state_t kind(const kind_t *k, int mirror) {
    return mirror ? m(k->icon, -k->angle, -k->dir, 1) : m(k->icon, k->angle, k->dir, 0);
}

static void pairs(void) {
    size_t a, b;
    int joined = 0, refused = 0;
    for (a = 0; a < sizeof(first) / sizeof(first[0]); a++)
        for (b = 0; b < sizeof(second) / sizeof(second[0]); b++) {
            const kind_t *ka = &first[a], *kb = &second[b];
            int want = 1, got;
            maneuver_state_t ma = kind(ka, 0), mb = kind(kb, 0), xa = kind(ka, 1), xb = kind(kb, 1);
            if (kb->icon == ICON_ROUNDABOUT_EXIT) want = 0;
            if (ka->icon == ICON_UTURN) {   /* right-hand traffic: the U-turn goes left */
                int toward = (kb->icon == ICON_TURN && kb->angle < 0) || kb->dir < 0;
                if (toward || kb->icon == ICON_ROUNDABOUT || kb->icon == ICON_UTURN) want = 0;
            }
            got = cr_joined_pair_ok(&ma, &mb) != 0;
            if (got != want) fprintf(stderr, "pair %s > %s: got %d\n", ka->name, kb->name, got);
            CHECK(got == want);
            CHECK(got == (cr_joined_pair_ok(&xa, &xb) != 0));   /* mirrored, left-hand traffic */
            if (got) joined++; else refused++;
        }
    CHECK(joined == 177 && refused == 21);   /* 198 pairs: 11 leave roundabout + 10 after the U-turn */
}

static void limits(void) {
    maneuver_state_t r90 = m(ICON_TURN, 90, 0, 0), l90 = m(ICON_TURN, -90, 0, 0), hr = m(ICON_TURN, 135, 0, 0);
    maneuver_state_t l160 = m(ICON_TURN, -160, 0, 0), r160 = m(ICON_TURN, 160, 0, 0), r45 = m(ICON_TURN, 45, 0, 0);
    maneuver_state_t r150 = m(ICON_TURN, 150, 0, 0), arr = m(ICON_ARRIVED, 0, 0, 0), none = m(ICON_NONE, 0, 0, 0);
    maneuver_state_t bad = m(ICON_COUNT, 0, 0, 0), nan_turn = m(ICON_TURN, NAN, 0, 0);
    maneuver_state_t u_right = m(ICON_UTURN, 180, 1, 0), u_lht = m(ICON_UTURN, 180, 0, 1);
    CHECK(!cr_joined_pair_ok(&r90, &l160) && !cr_joined_pair_ok(&r160, &r45));   /* past 150 degrees */
    CHECK(cr_joined_pair_ok(&r150, &r45) && cr_joined_pair_ok(&hr, &l90) && cr_joined_pair_ok(&hr, &hr));
    CHECK(!cr_joined_pair_ok(&arr, &r90) && !cr_joined_pair_ok(&none, &r90));
    CHECK(!cr_joined_pair_ok(&r90, &none) && !cr_joined_pair_ok(&r90, &bad) && !cr_joined_pair_ok(&nan_turn, &r90));
    CHECK(!cr_joined_pair_ok(NULL, &r90) && !cr_joined_pair_ok(&r90, NULL));
    CHECK(!cr_joined_pair_ok(&u_right, &r90) && cr_joined_pair_ok(&u_right, &l90));   /* explicit direction */
    CHECK(!cr_joined_pair_ok(&u_lht, &r90) && cr_joined_pair_ok(&u_lht, &l90));       /* left-hand traffic */
}

static void pruning(void) {
    maneuver_state_t hr = m(ICON_TURN, 135, 0, 0), l90 = m(ICON_TURN, -90, 0, 0), r90 = m(ICON_TURN, 90, 0, 0);
    maneuver_state_t u = m(ICON_UTURN, -180, 0, 0), rab = m(ICON_ROUNDABOUT, 90, 0, 0), straight = m(ICON_TURN, 10, 0, 0);
    float roads[4] = {90, 0, -90, 180}, roads2[3] = {-90, 0, 45}, roads3[2] = {90, 0}, keep[2] = {90, 0};
    CHECK(cr_joined_prune_second(&hr, &l90, roads, 4) == 3 && roads[0] == 0 && roads[1] == -90 && roads[2] == 180);
    CHECK(cr_joined_prune_second(&hr, &r90, roads2, 3) == 2 && roads2[0] == 0 && roads2[1] == 45);
    CHECK(cr_joined_prune_second(&u, &l90, roads3, 2) == 1 && roads3[0] == 0);
    CHECK(cr_joined_prune_second(&r90, &l90, keep, 2) == 2);        /* a 90 degree first: all roads stay */
    CHECK(cr_joined_prune_second(&hr, &rab, keep, 2) == 2);         /* roundabout arms always stay */
    CHECK(cr_joined_prune_second(&hr, &straight, keep, 2) == 2);    /* no side to keep */
    CHECK(cr_joined_prune_second(&hr, &l90, NULL, 2) == 0);
}

int main(void) {
    decoding();
    pairs();
    limits();
    pruning();
    if (failures) { fprintf(stderr, "joined_rule_test: %d failure(s)\n", failures); return 1; }
    printf("joined_rule_test: OK (CMD_JOINED, 198 pairs mirrored, limits, road pruning)\n");
    return 0;
}
