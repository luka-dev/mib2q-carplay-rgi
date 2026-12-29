#ifndef CR_THEN_CHIP_H
#define CR_THEN_CHIP_H
/* Following Turn chip (#232): a small card in the top corner of the cockpit
 * turn box showing the turn after next and its distance. Java decides
 * everything (visibility, colour, corner, text); the renderer only draws. */
#include <stdint.h>
#include <string.h>
#include "protocol.h"
#include "visible_area.h"
#ifdef __cplusplus
extern "C" {
#endif

enum { CR_THEN_HIDDEN = 0, CR_THEN_FAR = 1, CR_THEN_CLOSE = 2 };
enum { CR_THEN_ARROW = 0, CR_THEN_ROUNDABOUT = 1, CR_THEN_ARRIVAL = 2 };
enum { CR_THEN_LEFT = 0, CR_THEN_RIGHT = 1 };

enum { CR_THEN_JOIN_MAX = 8 };
typedef struct {
    int state, direction, kind, corner, left_hand;
    char text[CR_THEN_TEXT_MAX + 1];
    /* Joined arrow: [22] bit0 close enough to join, bit1 geometry valid;
     * [23..24] i16 exit angle (degrees), [25] count, [26..41] i16 junction angles,
     * [42] renderer icon (0 = turn), [43] i8 direction, [44] bit7 set: bit0 driving
     * side, [45] bap_geometry. */
    int joined, geometry, junction_count;
    int icon, man_direction, has_side, driving_side, bap_geometry;
    float exit_angle, junctions[CR_THEN_JOIN_MAX];
} cr_then_t;

static inline int cr_then_text_glyph(char c) {
    return (c >= '0' && c <= '9') || c == ' ' || c == '.' || c == 'k' || c == 'm' || c == 'i';
}

/* Decode a CMD_THEN payload. Anything malformed hides the chip; a bad text
 * glyph only drops the text. Returns 1 when the chip should show. */
static inline int cr_then_decode(const uint8_t *payload, cr_then_t *out) {
    int n, i;
    memset(out, 0, sizeof(*out));
    if (!payload) return 0;
    out->state = payload[0];
    out->direction = (int8_t)payload[1];
    out->kind = payload[2];
    out->corner = payload[3];
    if ((out->state != CR_THEN_FAR && out->state != CR_THEN_CLOSE)
        || out->kind > CR_THEN_ARRIVAL || out->corner > CR_THEN_RIGHT
        || out->direction < -4 || out->direction > 4) {
        memset(out, 0, sizeof(*out));
        return 0;
    }
    if (out->kind == CR_THEN_ARRIVAL) out->direction = 0;
    out->left_hand = out->kind == CR_THEN_ROUNDABOUT && payload[21] == 1;
    n = payload[4];
    if (n > CR_THEN_TEXT_MAX) n = 0;
    for (i = 0; i < n; ++i)
        if (!cr_then_text_glyph((char)payload[5 + i])) { n = 0; break; }
    memcpy(out->text, payload + 5, (size_t)n);
    out->text[n] = '\0';
    out->joined = payload[22] & 1;
    out->icon = payload[42];
    out->man_direction = (int8_t)payload[43];
    out->has_side = (payload[44] & 0x80) != 0;
    out->driving_side = payload[44] & 1;
    out->bap_geometry = payload[45] ? 1 : 0;
    if (payload[22] & 2) {
        int c = payload[25] > (int)CR_THEN_JOIN_MAX ? (int)CR_THEN_JOIN_MAX : (int)payload[25];
        out->geometry = 1;
        out->exit_angle = (float)(int16_t)((payload[23] << 8) | payload[24]);
        out->junction_count = c;
        for (i = 0; i < c; ++i)
            out->junctions[i] = (float)(int16_t)((payload[26 + 2 * i] << 8) | payload[27 + 2 * i]);
    }
    return 1;
}

typedef struct cr_then_chip cr_then_chip_t;
cr_then_chip_t *cr_then_chip_create(void);
void cr_then_chip_destroy(cr_then_chip_t *chip);
void cr_then_chip_clear(cr_then_chip_t *chip);
/* Returns 1 when the drawn chip changes. */
int cr_then_chip_update(cr_then_chip_t *chip, const cr_then_t *then, double now);
int cr_then_chip_animating(const cr_then_chip_t *chip, double now);
void cr_then_chip_draw(const cr_then_chip_t *chip, cr_rect_t visible, double now);
/* Keep the card off the main arrow (as #255 does for its badge). Tries the full
 * card in Java's corner (away from the current turn), then in the other corner,
 * then the icon-only card in each; with all four covered it is not drawn.
 * blocked(ctx, rect) reports whether the route touches a card rect {left, top,
 * right, bottom} already padded by the clearance; NULL keeps Java's corner.
 * Returns -1 when hidden, else the corner (CR_THEN_LEFT/RIGHT) plus 2 when the
 * text was dropped. */
typedef int (*cr_then_blocked_fn)(void *ctx, const float rect[4]);
int cr_then_chip_place(cr_then_chip_t *chip, cr_rect_t visible, cr_then_blocked_fn blocked, void *ctx);
/* Chip size for a decoded command, in source pixels (tests and layout). */
void cr_then_chip_size(const cr_then_t *then, float *w, float *h);

#ifdef __cplusplus
}
#endif
#endif
