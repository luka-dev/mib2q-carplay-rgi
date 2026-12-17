/* Vehicle data card composited over decoded CarPlay map frames. */
#ifndef ALTSCREEN_VEHICLE_CARD_H
#define ALTSCREEN_VEHICLE_CARD_H

#include <stdio.h>
#include <string.h>
#include "loader/loader_layout.h"
#include "vehicle_card_font.h"

#define VEHICLE_CARD_PATH "/tmp/carplay_vehicle_card"
#define VEHICLE_CARD_ROW_H 24
#define VEHICLE_CARD_PADDING 4
#define VEHICLE_CARD_INSET 10
#define VEHICLE_CARD_LABEL_GAP 8
#define VEHICLE_CARD_RADIUS 12
#define VEHICLE_CARD_ALPHA 206
#define VEHICLE_CARD_MAX_CONSUMPTION_TENTHS 9999 /* mirrored in VehicleDataModule.java */
#define VEHICLE_CARD_UNAVAILABLE (-9999999) /* mirrored in VehicleDataModule.java */
#define VEHICLE_CARD_BOTTOM 378 /* 6 px above the calibrated stock NavStatus bar at y=384 */

/* Preserve the saved field IDs from the first two-row card. IDs 2..4 and 12 are reserved. */
enum { CARD_OFF = 0, CARD_GEAR = 1, CARD_TRIP = 5, CARD_ODOMETER,
       CARD_RANGE, CARD_SPEED, CARD_FUEL, CARD_LONG_CONSUMPTION, CARD_SHORT_CONSUMPTION };

typedef struct {
    long long timestamp_ms;
    int position, small_screen, decimal_comma;
    int fields[2], units[2], values[2];
} vehicle_card_t;

typedef struct {
    const char *label, *unit;
    char value[24];
    int value_width, unit_width, unit_gap, readout_width;
    int fuel_icon;
} vehicle_card_row_t;

typedef struct {
    int width, height, count;
    vehicle_card_row_t rows[2];
} vehicle_card_layout_t;

static int vehicle_card_fresh(const vehicle_card_t *card, long long now_ms) {
    return card->timestamp_ms >= 0 && card->timestamp_ms <= now_ms && now_ms - card->timestamp_ms <= 3000;
}

static int vehicle_card_valid_field(int field, int unit, int value) {
    int missing = value == VEHICLE_CARD_UNAVAILABLE;
    switch (field) {
    case CARD_GEAR: return unit == 0 && (missing || (value >= 1 && value <= 4));
    case CARD_TRIP: case CARD_ODOMETER: case CARD_RANGE:
        return (unit == 0 || unit == 1) && (missing || (value >= 0 && value <= 9999999));
    case CARD_SPEED:
        return (unit == 0 || unit == 1) && (missing || (value >= 0 && value <= 999));
    case CARD_LONG_CONSUMPTION: case CARD_SHORT_CONSUMPTION:
        return unit >= 0 && unit <= 2 && (missing || (value >= 0 && value <= VEHICLE_CARD_MAX_CONSUMPTION_TENTHS));
    case CARD_FUEL:
        return (unit == 0 || unit == 1) && (missing || (value >= -1001 && value <= 999 && value != -1));
    default: return 0;
    }
}

/* The newline commits a complete v4 snapshot. flags bit 0 = show in smallscreen,
 * bit 1 = comma decimal separator. Each row carries field ID, unit code, and value.
 * VEHICLE_CARD_UNAVAILABLE keeps a selected row visible with a placeholder.
 * Other negative fuel values encode an estimate as -(magnitude + 2). */
static int vehicle_card_read(FILE *file, long long now_ms, vehicle_card_t *out) {
    char line[128], trailing;
    vehicle_card_t card;
    int flags = 0;
    if (!fgets(line, sizeof(line), file) || !strchr(line, '\n') ||
        sscanf(line, "4 %16lld %2d %2d %2d %2d %8d %2d %2d %8d %c", &card.timestamp_ms, &card.position,
               &flags, &card.fields[0], &card.units[0], &card.values[0],
               &card.fields[1], &card.units[1], &card.values[1], &trailing) != 9 ||
        !vehicle_card_fresh(&card, now_ms) || card.position < 1 || card.position > 3 ||
        flags < 0 || flags > 3) {
        return 0;
    }
    card.small_screen = flags & 1;
    card.decimal_comma = (flags >> 1) & 1;
    for (int i = 0; i < 2; i++) {
        if (!vehicle_card_valid_field(card.fields[i], card.units[i], card.values[i])) {
            card.fields[i] = CARD_OFF;
            card.units[i] = 0;
            card.values[i] = 0;
        }
    }
    if (card.fields[0] == CARD_OFF && card.fields[1] == CARD_OFF) card.position = 0;
    *out = card;
    return 1;
}

static void vehicle_card_origin(int position, int view, int style, int width, int height, float *x, float *y) {
    const loader_layout_t *layout = carplay_loader_layout(view, style);
    float inset = view == LOADER_VIEW_SMALLSCREEN ? 24.0f : 72.0f;
    float span = layout->view_w - width;
    *x = layout->view_x + (position == 1 ? inset : (position == 3 ? span - inset : span / 2));
    *y = VEHICLE_CARD_BOTTOM - height;
}

static int vehicle_card_text_width(const char *text, int font) {
    int width = 0;
    for (; *text; text++) {
        const char *glyph = strchr(vehicle_font_chars, (unsigned char)*text);
        if (glyph) width += vehicle_font_glyphs[font][glyph - vehicle_font_chars].advance;
    }
    return width;
}

static void vehicle_card_mask(unsigned char *pixels, const vehicle_card_layout_t *layout,
                              int x, int y, int width, int rows,
                              const unsigned char *mask, int shade) {
    for (int row = 0; row < rows; row++) {
        if (y + row < 0 || y + row >= layout->height) continue;
        for (int col = 0; col < width; col++) {
            if (x + col < 0 || x + col >= layout->width) continue;
            int n = row * width + col;
            int alpha = n % 2 == 0 ? mask[n / 2] >> 4 : mask[n / 2] & 15;
            unsigned char *pixel = pixels + 4 * ((y + row) * layout->width + x + col);
            for (int k = 0; k < 3; k++)
                pixel[k] = (unsigned char)((shade * alpha + pixel[k] * (15 - alpha) + 7) / 15);
            pixel[3] = (unsigned char)(17 * alpha + (pixel[3] * (15 - alpha) + 7) / 15);
        }
    }
}

static void vehicle_card_text(unsigned char *pixels, const vehicle_card_layout_t *layout, int x, int baseline,
                              const char *text, int font, int shade) {
    for (; *text; text++) {
        const char *glyph = strchr(vehicle_font_chars, (unsigned char)*text);
        if (!glyph) continue;
        int index = (int)(glyph - vehicle_font_chars);
        vehicle_card_mask(pixels, layout, x + vehicle_font_glyphs[font][index].left,
            baseline + vehicle_font_glyphs[font][index].top, vehicle_font_glyphs[font][index].width,
            vehicle_font_glyphs[font][index].height, vehicle_font_mask + vehicle_font_glyphs[font][index].offset, shade);
        x += vehicle_font_glyphs[font][index].advance;
    }
}

static int vehicle_card_coverage(int x, int y, int width, int height) {
    int dx = x < width / 2 ? x : width - 1 - x;
    int dy = y < height / 2 ? y : height - 1 - y;
    if (dx >= VEHICLE_CARD_RADIUS || dy >= VEHICLE_CARD_RADIUS) return 4;
    int radius = 4 * VEHICLE_CARD_RADIUS;
    int covered = 0;
    for (int i = 1; i <= 3; i += 2) {
        for (int j = 1; j <= 3; j += 2) {
            int a = radius - (4 * dx + i), b = radius - (4 * dy + j);
            covered += a * a + b * b <= radius * radius;
        }
    }
    return covered;
}

static const char *vehicle_card_format(int field, int unit, int value, int decimal_comma, char *out, size_t size) {
    char dec = decimal_comma ? ',' : '.';
    int missing = value == VEHICLE_CARD_UNAVAILABLE;
    if (missing) snprintf(out, size, "--");
    switch (field) {
    case CARD_GEAR:
        if (!missing) snprintf(out, size, "%c", " DRNP"[value]);
        return "";
    case CARD_TRIP:
        if (!missing) {
            if (value < 100000) snprintf(out, size, "%d%c%d", value / 10, dec, value % 10);
            else snprintf(out, size, "%d", value / 10);
        }
        return unit == 1 ? "mi" : "km";
    case CARD_ODOMETER: case CARD_RANGE:
        if (!missing) snprintf(out, size, "%d", value);
        return unit == 1 ? "mi" : "km";
    case CARD_SPEED:
        if (!missing) snprintf(out, size, "%d", value);
        return unit == 1 ? "mph" : "km/h";
    case CARD_FUEL: {
        const char *prefix = value < 0 ? "~" : "";
        int mag = value < 0 ? -value - 2 : value;
        if (unit == 1) {
            if (!missing) snprintf(out, size, "%s%d%c%d", prefix, mag / 10, dec, mag % 10);
            return "gal";
        }
        if (!missing) snprintf(out, size, "%s%d", prefix, mag);
        return "L";
    }
    case CARD_LONG_CONSUMPTION: case CARD_SHORT_CONSUMPTION:
        if (!missing) snprintf(out, size, "%d%c%d", value / 10, dec, value % 10);
        switch (unit) {
        case 1: return "km/L";
        case 2: return "mpg";
        default: return "L/100 km";
        }
    default: out[0] = '\0'; return "";
    }
}

static vehicle_card_layout_t vehicle_card_layout(const vehicle_card_t *card) {
    static const char *const labels[CARD_SHORT_CONSUMPTION + 1] = {
        [CARD_TRIP] = "TRIP", [CARD_ODOMETER] = "ODO", [CARD_RANGE] = "RNG"
    };
    vehicle_card_layout_t layout = {0};
    int content_width = 0;
    for (int i = 0; i < 2; i++) {
        int field = card->fields[i];
        if (field == CARD_OFF) continue;
        vehicle_card_row_t *row = &layout.rows[layout.count++];
        row->label = labels[field];
        row->unit = vehicle_card_format(field, card->units[i], card->values[i], card->decimal_comma,
                                        row->value, sizeof(row->value));
        row->value_width = vehicle_card_text_width(row->value, VEHICLE_FONT_VALUE);
        row->unit_width = vehicle_card_text_width(row->unit, VEHICLE_FONT_SMALL);
        row->unit_gap = *row->unit ? 4 : 0;
        row->fuel_icon = field == CARD_FUEL;
        row->readout_width = row->value_width + row->unit_gap + row->unit_width
            + (row->fuel_icon ? VEHICLE_FUEL_ICON_SIZE + 4 : 0);
        int width = row->readout_width;
        if (row->label) width += vehicle_card_text_width(row->label, VEHICLE_FONT_SMALL) + VEHICLE_CARD_LABEL_GAP;
        if (width > content_width) content_width = width;
    }
    /* Round to four pixels to reduce small width changes as values update. */
    layout.width = (content_width + 2 * VEHICLE_CARD_INSET + 3) & ~3;
    layout.height = 2 * VEHICLE_CARD_PADDING + layout.count * VEHICLE_CARD_ROW_H;
    return layout;
}

static void vehicle_card_raster(unsigned char *pixels, const vehicle_card_layout_t *layout) {
    int width = layout->width, height = layout->height;
    for (int y = 0; y < height; y++) {
        for (int x = 0; x < width; x++) {
            int alpha = (VEHICLE_CARD_ALPHA * vehicle_card_coverage(x, y, width, height) + 2) / 4;
            int divider = layout->count == 2 && y == height / 2
                && x >= VEHICLE_CARD_INSET && x < width - VEHICLE_CARD_INSET;
            unsigned char *pixel = pixels + 4 * (y * width + x);
            pixel[0] = (unsigned char)((divider ? 63 : 19) * alpha / 255);
            pixel[1] = (unsigned char)((divider ? 67 : 24) * alpha / 255);
            pixel[2] = (unsigned char)((divider ? 73 : 30) * alpha / 255);
            pixel[3] = (unsigned char)alpha;
        }
    }
    for (int i = 0; i < layout->count; i++) {
        const vehicle_card_row_t *row = &layout->rows[i];
        int slot_top = i == 0 ? 0 : height / 2 + 1;
        int slot_bottom = (layout->count == 1 || i == 1) ? height : height / 2;
        /* Center 16 px value cap-height (top=-15..0) inside each row slot. */
        int baseline = slot_top + (slot_bottom - slot_top + 14) / 2;
        int x = (width - row->readout_width) / 2;
        if (row->label) {
            vehicle_card_text(pixels, layout, VEHICLE_CARD_INSET, baseline, row->label, VEHICLE_FONT_SMALL, 219);
            x = width - VEHICLE_CARD_INSET - row->readout_width;
        }
        vehicle_card_text(pixels, layout, x, baseline, row->value, VEHICLE_FONT_VALUE, 249);
        x += row->value_width + row->unit_gap;
        vehicle_card_text(pixels, layout, x, baseline, row->unit, VEHICLE_FONT_SMALL, 239);
        if (row->fuel_icon) {
            vehicle_card_mask(pixels, layout, x + row->unit_width + 4, baseline - 16,
                              VEHICLE_FUEL_ICON_SIZE, VEHICLE_FUEL_ICON_SIZE, vehicle_fuel_icon, 249);
        }
    }
}

#endif
