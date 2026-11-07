// The PHOTON Host page: the connection row, one drawn keyboard per manual and, with the switch on, a rolling plot of the position of the key PHOTON last reported a note-on for, or of each key of a chord in its own colour. The keyboards are stacked by MIDI
// channel, the lowest at the bottom.
//
// With the switch on the page polls `data` for every board (host_poll.c), about 10 ms a point, because PHOTON says nothing about a key until note-on.
// A key goes on the plot halfway from rest to where it fires note-on, so its line shows it coming up to that, and the keys at rest stay off. After note-on, one
// key alone gets PHOTON's `trace`, every sweep from one sensor. PHOTON has only the one trace, so a second key beside it stops that and the rows draw all
// of them. Each key has its own vertical scale from its own calibration, so the lines of a chord read as how far through its travel each key is.
//
// One LVGL timer reads host_api.h and everything else follows from what it saw, so MIDI never waits on this page and
// there is one place to look for console traffic.
//
// Cost. A full-screen redraw on this panel costs tens of ms through PSRAM, PPA rotation and DMA2D, so:
//   - Each keyboard is one object, and draws only the keys inside LVGL's clip area.
//   - A changed key invalidates that key. A burst past MAX_KEY_RECTS invalidates each keyboard's changed span instead,
//     because LVGL turns its 33rd invalid area of a frame into a full-screen redraw.
//   - The plot is a ring of pixel columns in PSRAM. A new sample paints its own column once; a frame only blits the
//     ring, in up to two pieces. Drawing it as lines would mean over a thousand LVGL draw tasks every frame.
//   - Labels use caller-owned text and change only when their text does, so the timer does not allocate.
#include <stdio.h>
#include <string.h>

#include "host_api.h"
#include "host_cw.h"
#include "shell.h"

#define TICK_MS 33

// ---- Layout, in panel pixels ---------------------------------------------------------------------------------

#define PAD 16

#define TITLE_Y 12
#define STATUS_Y 4  // The status row is the shell's; its Home button is 76 px tall.

// Between the title and the status row, whose longest text starts at about 830.
#define SETTINGS_X 372
#define SETTINGS_Y 6
#define SETTINGS_W 170
#define SETTINGS_H 70
#define SWITCH_LABEL_X (SETTINGS_X + SETTINGS_W + 14)
#define SWITCH_LABEL_W 80
#define SWITCH_X (SWITCH_LABEL_X + SWITCH_LABEL_W + 8)
#define SWITCH_Y 11
#define SWITCH_W 110
#define SWITCH_H 60

// 28 px is the smallest text on this page: anything smaller is about a millimetre tall on this 5-inch panel.
#define VALUE_Y 84
#define ID_Y 118

// 36 white keys at a whole number of pixels, right-aligned with the plot; the gutter holds the manual's number.
#define WHITE_W 34
#define BLACK_W 20
#define WHITES 36
#define KB_W (WHITES * WHITE_W)
#define KB_X (SHELL_W - PAD - KB_W)
#define KB_Y 154
#define KB_BLOCK_H 212  // The same with the plot or without it, so nothing moves when the switch does.
#define KB_GAP 6
#define KEY_GAP 2

// Below the keyboards with the switch on. HEAD_Y is the top of the area that goes with it; what is inside is placed from there.
#define HEAD_Y 372
#define HEAD_H 68
#define LEGEND_W 112  // Six note names at the largest size, for a chord. For one key there is one, and the manual and sensor beside it.
#define INFO_X (PAD + LEGEND_W + 16)
#define INFO_W 280
#define RAW_W 56
#define RAW_X (SHELL_W - PAD - RAW_W)
#define VALUE_W 170  // PHOTON's samples can run to 16 bits, so five digits.
#define VALUE_X (RAW_X - 6 - VALUE_W)
#define STATE_X (PAD + SERIES_MAX * LEGEND_W + 8)
#define STATE_W (VALUE_X - 8 - STATE_X)

#define PLOT_Y 444
#define PLOT_W (SHELL_W - 2 * PAD)
#define PLOT_H (SHELL_H - 8 - PLOT_Y)
#define SCOPE_L 104  // Left of the data: the scale's raw values, so the line never runs under them.
#define SCOPE_INSET 8
#define AXIS_H 44    // Below the data: the time axis.
#define AXIS_TICK_H 8
#define AXIS_LABEL_W 90
#define AXIS_TICKS 5
#define SCOPE_W (PLOT_W - SCOPE_L - SCOPE_INSET)
#define SCOPE_H (PLOT_H - SCOPE_INSET - AXIS_H)

// ---- Colours beyond the shell's palette: only the keys, which have no equivalent there ---------------------------

#define C_WHITE_KEY SHELL_C_DIM  // Mid-grey rather than white, so a lit key is the brightest thing on the page.
#define C_WHITE_KEY_DIM 0x2C333B
#define C_BLACK_KEY 0x0B0D0F
#define C_BLACK_KEY_DIM 0x14181C
#define C_BLACK_LIP SHELL_C_BTN_PR  // The front edge that makes a black key read as raised.
#define C_BLACK_LIP_DIM SHELL_C_BTN

// One for each key of a chord, in the order played. The first is the page's accent, and the rest are told apart by hue on the dark plot.
static const uint32_t SERIES_COLOURS[] = {SHELL_C_ACCENT, 0x3CC8B4, 0x7AA2FF, 0xEF7FA6, 0x9BD651, 0xB98CFF};

// ---- Behaviour -------------------------------------------------------------------------------------------------

#define NOTE_LOW HOST_PHOTON_MIDI_LOW    // F1
#define NOTE_HIGH HOST_PHOTON_MIDI_HIGH  // F6
#define KEYS (NOTE_HIGH - NOTE_LOW + 1)
_Static_assert(KEYS == 61, "WHITES and the plot's layout are worked out for 61 keys, F to F");

#define MAX_KEY_RECTS 12          // Key rectangles per frame, all keyboards together. See the top of the file.
#define KEY_MIN_MS 300            // `trace` costs PHOTON a bus transaction; fast playing must not flood its console.
#define CAL_ASK_MS 200            // Between `cal compare`s: PHOTON's console forgets one that a second reaches before it has started.
#define SERIES_MAX 6              // Keys on the plot at once.
#define PLOT_TAIL_MS 2000         // A chord's lines go on this long after its last key comes up, so its release crosses the plot. Then it holds still.
#define PLOT_BACK_COLS 64         // How far behind the newest column a sample may land, as a trace's first samples do, before it means a clock restarted.
#define SEND_RETRY_MS 500         // After a console line was refused.
#define UNNAMED_NOTES 3           // Note-ons with no [EVT] line for them before the page says so. MIDI and the console race.
#define NO_SAMPLES_MS 1000        // Samples this late and the page says so.
#define VALUE_PERIOD_MS 100       // A number changing 30 times a second cannot be read.

#define DEFAULT_FIRST_CHANNEL 1   // Wire channel of a manual until `chmap` says: PHOTON's defaults start here and rise per manual.
#define MANUALS_SETTLE_MS 5000    // How long after connecting PHOTON's boards may still be reporting in. Until then the page assumes a double.

#define PLOT_WINDOW_S 2.0f        // The axis's labels say this too.
#define PLOT_COLS_PER_S ((float)SCOPE_W / PLOT_WINDOW_S)
#define PLOT_BRIDGE_COLS 24       // About 40 ms. Anything wider is drawn as the gap it is, not joined up.
#define PLOT_MIN_SPAN 100         // Raw counts. An uncalibrated key at rest does not have its noise fill the plot.
#define TAKE_BATCH 128
#define TAKE_ROUNDS 8             // Bounds the samples handled per tick; any more wait for the next one.

// ---- State -----------------------------------------------------------------------------------------------------

typedef struct {
    lv_obj_t *label;
    char text[64];
} text_t;

typedef struct {
    lv_obj_t *obj;
    lv_obj_t *number_label;
    char number_text[4];
    int number;
    uint8_t channel;  // Wire channel. A manual's index in the snapshot can shift, its channel cannot.
    int32_t x, y, h;
    bool dim;
    uint8_t held[HOST_NOTES];  // As of the last tick. What the draw callback paints.
} keyboard_t;

// One key on the plot. Column c of the plot's time lives in ring slot c % SCOPE_W.
typedef struct {
    host_key_t key;
    uint16_t line;                // RGB565, fixed for the slot.
    uint16_t *col_min, *col_max;  // SCOPE_W each, in PSRAM on the board. min > max: nothing in that column.
    bool have_last;
    int32_t last_column;
    uint16_t last_value;
    int32_t seen_min, seen_max;  // Since this key went on, so the scale cannot depend on what has scrolled off.
    bool scale_set, scale_has_cal;
    int32_t scale_min, scale_max;
} series_t;

static host_snapshot_t s_snap;  // Too large for the LVGL task's stack, and read by the keyboards' draw callback.

static struct {
    text_t photon, usbc, ble, notes;
    lv_obj_t *id;
    char id_seen[sizeof s_snap.photon_id];  // As the model has it.
    char id_text[sizeof s_snap.photon_id];  // As shown.
    text_t legend[SERIES_MAX];  // The first is also the one key's name.
    text_t head_manual, head_key, head_state, head_value;
    lv_obj_t *head_raw;
    text_t scale_max, scale_min;
    text_t message;
    lv_obj_t *scope;
    lv_obj_t *trace_area;  // All that goes with the switch.

    keyboard_t keyboards[HOST_MANUALS];
    int keyboard_count;

    // Last values shown, so a label changes only with its text.
    bridge_link_t link;
    bool usbc_on;
    bridge_ble_state_t ble_state;
    uint16_t ble_us;
    uint32_t notes_on;
    bool status_shown;

    uint32_t notes_at_ready;
    uint32_t ready_at;

    bool on;  // The switch.
    lv_obj_t *trace_switch;
    uint32_t last_down_at;
    bool was_down;
    uint32_t polling;
    uint32_t armed[HOST_PHOTON_MAX_NODE + 1];   // Keys seen at rest since connecting, a bit each. One that has never been is not a key moving.
    uint32_t active[HOST_PHOTON_MAX_NODE + 1];  // Keys past halfway to their note-on, a bit each.
    uint8_t cal_next_node;
    struct {
        int channel, note;
    } marker[SERIES_MAX];
    bool head_dirty;
    uint32_t cal_asked_at;

    // The trace this page has asked PHOTON for.
    bool trace_sent;
    uint8_t trace_sensor, trace_node;
    bool trace_refused;
    uint32_t trace_tried_at;

    uint32_t value_at;
    uint16_t value_shown;
} ui;

// The plot: a ring of pixel columns shared by every series.
static struct {
    uint16_t *px;  // SCOPE_W x SCOPE_H RGB565, allocated once, in PSRAM on the board.
    lv_image_dsc_t image;
    uint16_t bg;
    series_t series[SERIES_MAX];
    int count;  // series[0] to series[count - 1] are in use.
    bool have_data;
    int32_t first, newest, painted;  // Oldest column since the plot was cleared, newest column, first one to repaint.
    bool row_base_set;               // Polled rows have no clock of PHOTON's, so they count columns on from their first.
    uint32_t row_base_us;
    int32_t row_base_column;
    bool trace_based;                // PHOTON's clock counts from a trace's first sample, placed against the columns when it arrives.
    int32_t trace_base_column;
    uint32_t sample_at;
    bool redraw;
} plot;

_Static_assert(sizeof SERIES_COLOURS / sizeof SERIES_COLOURS[0] == SERIES_MAX, "a colour per series");

// ---- Keys and notes --------------------------------------------------------------------------------------------

static int16_t s_key_left[KEYS];      // Left edge of each key, from the keyboard's left edge.
static uint8_t s_white_note[WHITES];  // The note of each white key, left to right.

static bool note_is_black(int note)
{
    return (0x54A >> (note % 12)) & 1;  // C#, D#, F#, G#, A#.
}

static bool note_in_range(int note)
{
    return note >= NOTE_LOW && note <= NOTE_HIGH;
}

// Middle C, MIDI 60, is C4.
static void note_name(int note, char *out, size_t size)
{
    static const char *const names[12] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
    snprintf(out, size, "%s%d", names[note % 12], note / 12 - 1);
}

static void geometry_init(void)
{
    int white = 0;
    for (int note = NOTE_LOW; note <= NOTE_HIGH; note++) {
        if (note_is_black(note)) {
            s_key_left[note - NOTE_LOW] = (int16_t)(white * WHITE_W - BLACK_W / 2);  // Over the boundary of two whites.
        } else {
            s_key_left[note - NOTE_LOW] = (int16_t)(white * WHITE_W);
            s_white_note[white++] = (uint8_t)note;
        }
    }
}

static int32_t black_height(int32_t keyboard_h)
{
    return keyboard_h * 3 / 5;
}

static keyboard_t *keyboard_of_channel(int channel)
{
    for (int i = 0; i < ui.keyboard_count; i++) {
        if (ui.keyboards[i].channel == channel) {
            return &ui.keyboards[i];
        }
    }
    return NULL;
}

// The pixels a note can change. A note outside the range lights a strip inside the keyboard's end, so nothing it does
// can land outside the keyboard.
#define RANGE_STRIP_W 8
static void key_area(const keyboard_t *k, int note, lv_area_t *a)
{
    a->y1 = k->y;
    a->y2 = k->y + k->h - 1;
    if (note < NOTE_LOW) {
        a->x1 = k->x;
        a->x2 = k->x + RANGE_STRIP_W - 1;
    } else if (note > NOTE_HIGH) {
        a->x1 = k->x + KB_W - RANGE_STRIP_W;
        a->x2 = k->x + KB_W - 1;
    } else if (note_is_black(note)) {
        a->x1 = k->x + s_key_left[note - NOTE_LOW];
        a->x2 = a->x1 + BLACK_W - 1;
        a->y2 = k->y + black_height(k->h) - 1;
    } else {
        a->x1 = k->x + s_key_left[note - NOTE_LOW];
        a->x2 = a->x1 + WHITE_W - 1;
    }
}

// ---- Keyboard drawing ------------------------------------------------------------------------------------------

static lv_color_t lit_colour(uint8_t velocity)
{
    // Never so dark that a soft note looks unlit, always the accent's hue.
    return lv_color_mix(lv_color_hex(SHELL_C_ACCENT), lv_color_black(), (uint8_t)(120 + velocity * 135 / 127));
}

static void fill(lv_layer_t *layer, lv_color_t colour, int32_t x1, int32_t y1, int32_t x2, int32_t y2)
{
    lv_draw_rect_dsc_t dsc;
    lv_draw_rect_dsc_init(&dsc);
    dsc.bg_color = colour;
    const lv_area_t area = {x1, y1, x2, y2};
    lv_draw_rect(layer, &dsc, &area);
}

// White for one key, so it shows on a lit key. For a chord, its line's colour inside that.
static void draw_marker(lv_layer_t *layer, const keyboard_t *k, int note, int series)
{
    lv_area_t a;
    key_area(k, note, &a);
    const int32_t bar_h = k->h >= 100 ? 20 : 12;
    const int32_t x1 = a.x1 + 3, x2 = a.x2 - (note_is_black(note) ? 3 : 5), y1 = a.y2 - bar_h - 3, y2 = a.y2 - 3;
    fill(layer, lv_color_hex(SHELL_C_TEXT), x1, y1, x2, y2);
    if (plot.count >= 2) {
        fill(layer, lv_color_hex(SERIES_COLOURS[series]), x1 + 3, y1 + 3, x2 - 3, y2 - 3);
    }
}

static uint8_t strongest(const uint8_t *velocity, int first, int last)
{
    uint8_t most = 0;
    for (int note = first; note <= last; note++) {
        if (velocity[note] > most) {
            most = velocity[note];
        }
    }
    return most;
}

static void keyboard_draw(lv_event_t *e)
{
    const keyboard_t *k = lv_event_get_user_data(e);
    lv_layer_t *layer = lv_event_get_layer(e);
    const int32_t clip_l = LV_MAX(layer->_clip_area.x1 - k->x, 0);
    const int32_t clip_r = LV_MIN(layer->_clip_area.x2 - k->x, KB_W - 1);
    if (clip_l > clip_r) {
        return;
    }
    const uint8_t *held = k->held;
    const int32_t y2 = k->y + k->h - 1;

    // White keys under the clip area, then the black keys over them. A black key is drawn if it overlaps at all.
    for (int w = (int)(clip_l / WHITE_W); w <= clip_r / WHITE_W; w++) {
        const uint8_t v = held[s_white_note[w]];
        const lv_color_t c = v ? lit_colour(v) : lv_color_hex(k->dim ? C_WHITE_KEY_DIM : C_WHITE_KEY);
        const int32_t x1 = k->x + w * WHITE_W;
        fill(layer, c, x1, k->y, x1 + WHITE_W - 1 - KEY_GAP, y2);
    }
    const int32_t black_h = black_height(k->h);
    if (layer->_clip_area.y1 < k->y + black_h) {
        for (int b = LV_MAX((int)((clip_l + BLACK_W / 2) / WHITE_W), 1);
             b < WHITES && b * WHITE_W - BLACK_W / 2 <= clip_r; b++) {
            const int low = s_white_note[b - 1];
            if (s_white_note[b] - low != 2) {
                continue;
            }
            const uint8_t v = held[low + 1];
            const int32_t x1 = k->x + b * WHITE_W - BLACK_W / 2, x2 = x1 + BLACK_W - 1;
            const int32_t by2 = k->y + black_h - 1;
            fill(layer, lv_color_hex(SHELL_C_BG), x1, k->y, x2, by2);  // The gap that lifts it off the white keys.
            fill(layer, v ? lit_colour(v) : lv_color_hex(k->dim ? C_BLACK_KEY_DIM : C_BLACK_KEY), x1 + 1, k->y, x2 - 1,
                 by2 - 1);
            if (!v) {
                fill(layer, lv_color_hex(k->dim ? C_BLACK_LIP_DIM : C_BLACK_LIP), x1 + 1, by2 - 4, x2 - 1, by2 - 1);
            }
        }
    }

    // Held notes the keyboard has no key for.
    if (clip_l < RANGE_STRIP_W) {
        const uint8_t v = strongest(held, 0, NOTE_LOW - 1);
        if (v) {
            fill(layer, lit_colour(v), k->x, k->y, k->x + RANGE_STRIP_W - 1, y2);
        }
    }
    if (clip_r >= KB_W - RANGE_STRIP_W) {
        const uint8_t v = strongest(held, NOTE_HIGH + 1, HOST_NOTES - 1);
        if (v) {
            fill(layer, lit_colour(v), k->x + KB_W - RANGE_STRIP_W, k->y, k->x + KB_W - 1, y2);
        }
    }

    for (int i = 0; i < SERIES_MAX; i++) {
        if (ui.marker[i].channel == k->channel && note_in_range(ui.marker[i].note)) {
            draw_marker(layer, k, ui.marker[i].note, i);
        }
    }
}

static void key_invalidate(int channel, int note)
{
    const keyboard_t *k = keyboard_of_channel(channel);
    if (k != NULL && note >= 0) {
        lv_area_t a;
        key_area(k, note, &a);
        lv_obj_invalidate_area(k->obj, &a);
    }
}

// ---- Plot ------------------------------------------------------------------------------------------------------

static int32_t plot_y(const series_t *s, int32_t value)
{
    // Two pixels of air so the line's thickness stays on the plot.
    const int32_t rows = SCOPE_H - 1 - 4;
    const int32_t y = 2 + (s->scale_max - value) * rows / (s->scale_max - s->scale_min);
    return LV_CLAMP(0, y, SCOPE_H - 1);
}

static bool column_used(const series_t *s, int32_t column)
{
    if (column < plot.first || column > plot.newest || column <= plot.newest - SCOPE_W) {
        return false;
    }
    const int32_t slot = column % SCOPE_W;
    return s->col_min[slot] <= s->col_max[slot];
}

static void paint_column(int32_t column)
{
    const int32_t slot = column % SCOPE_W;
    uint16_t *const base = plot.px + slot;
    uint16_t *p = base;
    for (int32_t y = 0; y < SCOPE_H; y++, p += SCOPE_W) {
        *p = plot.bg;
    }
    // In the order played, so the newest key is on top.
    for (int i = 0; i < plot.count; i++) {
        const series_t *s = &plot.series[i];
        if (!s->scale_set || !column_used(s, column)) {
            continue;
        }
        int32_t top = plot_y(s, s->col_max[slot]);
        int32_t bottom = plot_y(s, s->col_min[slot]);
        if (column_used(s, column - 1)) {  // Join to the column before, so a fast swing is a line rather than dots.
            const int32_t before = (column - 1) % SCOPE_W;
            top = LV_MIN(top, plot_y(s, s->col_min[before]));
            bottom = LV_MAX(bottom, plot_y(s, s->col_max[before]));
        }
        top = LV_MAX(top - 1, 0);  // A line three pixels thick is 0.26 mm on this panel.
        bottom = LV_MIN(bottom + 1, SCOPE_H - 1);
        p = base + top * SCOPE_W;
        for (int32_t y = top; y <= bottom; y++, p += SCOPE_W) {
            *p = s->line;
        }
    }
}

static void series_columns_clear(series_t *s)
{
    memset(s->col_min, 0xFF, SCOPE_W * sizeof(uint16_t));
    memset(s->col_max, 0, SCOPE_W * sizeof(uint16_t));
    s->have_last = false;
}

// The time and the lines, not the keys or their scales: this also runs when PHOTON's clock restarts under one key.
static void plot_clear(void)
{
    if (plot.px != NULL) {
        for (int i = 0; i < plot.count; i++) {
            series_columns_clear(&plot.series[i]);
        }
    }
    plot.have_data = false;
    plot.row_base_set = false;
    plot.trace_based = false;
    plot.redraw = true;
    // The ring's pixels stay as they were: only columns since plot.first are ever shown, and those are repainted.
}

static void series_clear_all(void)
{
    plot.count = 0;
    plot_clear();
    ui.head_dirty = true;
}

static bool key_is_down(const host_key_t *key)
{
    return ((host_model_held(key->node) >> key->sensor) & 1u) != 0;
}

// Down, or on its way: PHOTON has said so, or its row has.
static bool key_is_active(const host_key_t *key)
{
    return key_is_down(key) || ((ui.active[key->node] >> key->sensor) & 1u) != 0;
}

static void series_add(const host_key_t *key)
{
    int index = plot.count;
    if (index == SERIES_MAX) {
        // Full: the oldest key that is up makes way. With all six active this key waits, because one it pushed out would only come straight back.
        for (index = 0; index < SERIES_MAX && key_is_active(&plot.series[index].key); index++) {
        }
        if (index == SERIES_MAX) {
            return;
        }
    } else {
        plot.count++;
    }
    series_t *s = &plot.series[index];
    s->key = *key;
    s->seen_min = INT32_MAX;
    s->seen_max = INT32_MIN;
    s->scale_set = false;
    s->scale_has_cal = false;
    if (plot.px != NULL) {
        series_columns_clear(s);
    }
    plot.painted = plot.first;  // The slot may have had other lines in it, and the others are all still there.
    plot.redraw = true;
    ui.head_dirty = true;
}

static bool key_on_plot(uint8_t node, uint8_t sensor)
{
    for (int i = 0; i < plot.count; i++) {
        if (plot.series[i].key.node == node && plot.series[i].key.sensor == sensor) {
            return true;
        }
    }
    return false;
}

static void column_clear_all(int32_t column)
{
    const int32_t slot = column % SCOPE_W;
    for (int i = 0; i < plot.count; i++) {
        plot.series[i].col_min[slot] = UINT16_MAX;
        plot.series[i].col_max[slot] = 0;
    }
}

static void column_add(series_t *s, int32_t column, uint16_t value)
{
    const int32_t slot = column % SCOPE_W;
    s->col_min[slot] = LV_MIN(s->col_min[slot], value);
    s->col_max[slot] = LV_MAX(s->col_max[slot], value);
}

static void plot_add(series_t *s, int32_t column, uint16_t value, uint32_t now)
{
    if (plot.have_data && (column < plot.newest - PLOT_BACK_COLS || column >= plot.newest + SCOPE_W)) {
        plot_clear();  // PHOTON's clock restarted or wrapped (every 71 minutes): carry on from here, on the same scale.
    }
    if (!plot.have_data) {
        plot.have_data = true;
        plot.first = plot.newest = plot.painted = column;
        column_clear_all(column);
    } else if (column > plot.newest) {
        for (int32_t c = plot.newest + 1; c <= column; c++) {
            column_clear_all(c);
        }
        plot.newest = column;
    }
    if (s->have_last && column > s->last_column + 1 && column - s->last_column <= PLOT_BRIDGE_COLS) {
        const int32_t gap = column - s->last_column;  // Slower samples than columns: join them up.
        for (int32_t c = s->last_column + 1; c < column; c++) {
            column_add(s, c, (uint16_t)(s->last_value + ((int32_t)value - s->last_value) * (c - s->last_column) / gap));
        }
        plot.painted = LV_MIN(plot.painted, s->last_column + 1);
    }
    column_add(s, column, value);
    plot.painted = LV_MIN(plot.painted, column);
    s->have_last = true;
    s->last_column = column;
    s->last_value = value;
    s->seen_min = LV_MIN(s->seen_min, (int32_t)value);
    s->seen_max = LV_MAX(s->seen_max, (int32_t)value);
    plot.sample_at = now;
    plot.redraw = true;
}

// Fixed for a key: its calibrated range with a little air, taking in anything the sensor has done outside it. It only ever widens, so one
// key's swings can be compared. With no calibration to go on, it is what the key has shown so far. Returns true if changed.
static bool series_rescale(series_t *s)
{
    host_cal_t cal;
    const bool has_cal = host_cal_key(s->key.node, s->key.sensor, &cal);
    const bool seen = s->seen_min <= s->seen_max;
    if (!has_cal && !seen) {
        return false;
    }
    const bool cal_changed = has_cal != s->scale_has_cal;
    if (s->scale_set && !cal_changed && (!seen || (s->seen_min >= s->scale_min && s->seen_max <= s->scale_max))) {
        return false;
    }
    int32_t low = seen ? s->seen_min : INT32_MAX;
    int32_t high = seen ? s->seen_max : INT32_MIN;
    if (has_cal) {
        low = LV_MIN(low, (int32_t)cal.min);
        high = LV_MAX(high, (int32_t)cal.max);
    }
    if (high - low < PLOT_MIN_SPAN) {
        const int32_t middle = (low + high) / 2;
        low = middle - PLOT_MIN_SPAN / 2;
        high = middle + PLOT_MIN_SPAN / 2;
    }
    const int32_t margin = (high - low) / 16;
    int32_t scale_min = LV_MAX(low - margin, 0);
    int32_t scale_max = LV_MIN(high + margin, UINT16_MAX);
    if (s->scale_set && !cal_changed) {
        scale_min = LV_MIN(scale_min, s->scale_min);
        scale_max = LV_MAX(scale_max, s->scale_max);
    }
    s->scale_min = scale_min;
    s->scale_max = scale_max;
    s->scale_set = true;
    s->scale_has_cal = has_cal;
    return true;
}

// Paints what changed. Runs at most once per tick, however many samples came in.
static void plot_paint(void)
{
    bool rescaled = false;
    for (int i = 0; i < plot.count; i++) {
        rescaled = series_rescale(&plot.series[i]) || rescaled;
    }
    if (rescaled) {
        plot.redraw = true;
    }
    if (!plot.have_data || plot.px == NULL) {
        return;
    }
    const int32_t oldest = LV_MAX(plot.first, plot.newest - SCOPE_W + 1);
    for (int32_t c = rescaled ? oldest : LV_MAX(plot.painted, oldest); c <= plot.newest; c++) {
        paint_column(c);
    }
    plot.painted = plot.newest;  // The newest column can still gain samples, so it is painted again next time.
}

// The ring unrolled: oldest column on the left, newest at the right-hand edge. The image is the whole ring, placed so
// the columns wanted land in place, and each piece is cut out by the clip area. Offsetting the image's data pointer
// instead would break LVGL's alignment rule for every odd column.
static void scope_image_draw(lv_layer_t *layer, const lv_area_t *box)
{
    const int32_t oldest = LV_MAX(plot.first, plot.newest - SCOPE_W + 1);
    const int32_t count = plot.newest - oldest + 1;
    const int32_t slot = oldest % SCOPE_W;
    const int32_t first_w = LV_MIN(count, SCOPE_W - slot);
    const int32_t left = box->x2 - count + 1;

    lv_draw_image_dsc_t dsc;
    lv_draw_image_dsc_init(&dsc);
    dsc.src = &plot.image;  // Static, because LVGL runs the draw tasks after this returns.

    const lv_area_t clip = layer->_clip_area;
    for (int piece = 0; piece < 2; piece++) {
        const int32_t x1 = piece == 0 ? left : left + first_w;
        const int32_t x2 = piece == 0 ? left + first_w - 1 : box->x2;
        const int32_t image_x = piece == 0 ? left - slot : left + first_w;  // The second piece starts at slot 0.
        lv_area_t cut = {LV_MAX(x1, clip.x1), clip.y1, LV_MIN(x2, clip.x2), clip.y2};
        if (cut.x1 > cut.x2) {
            continue;
        }
        layer->_clip_area = cut;
        const lv_area_t where = {image_x, box->y1, image_x + SCOPE_W - 1, box->y2};
        lv_draw_image(layer, &dsc, &where);
    }
    layer->_clip_area = clip;
}

// Where each key on the plot fires note-on. A rectangle per key per frame, so they do not scroll with the ring and reach across parts of the plot
// with no data yet.
static void scope_marks_draw(lv_layer_t *layer, const lv_area_t *box)
{
    for (int i = 0; i < plot.count; i++) {
        const series_t *s = &plot.series[i];
        host_cal_t cal;
        if (!s->scale_set || !host_cal_key(s->key.node, s->key.sensor, &cal)) {
            continue;
        }
        lv_draw_rect_dsc_t dsc;
        lv_draw_rect_dsc_init(&dsc);
        dsc.bg_color = lv_color_hex(plot.count == 1 ? SHELL_C_TEXT : SERIES_COLOURS[i]);
        dsc.bg_opa = LV_OPA_70;
        const int32_t y = box->y1 + plot_y(s, cal.note_on);
        const lv_area_t area = {box->x1, y, box->x2, y + 1};
        lv_draw_rect(layer, &dsc, &area);
    }
}

static void scope_draw(lv_event_t *e)
{
    lv_layer_t *layer = lv_event_get_layer(e);
    lv_area_t box;
    lv_obj_get_coords(lv_event_get_target_obj(e), &box);
    if (plot.px != NULL && plot.have_data) {
        scope_image_draw(layer, &box);
    }
    scope_marks_draw(layer, &box);
}

// ---- Labels ----------------------------------------------------------------------------------------------------

static lv_obj_t *label_make(int32_t x, int32_t y, int32_t w, lv_obj_t *parent, const lv_font_t *font, uint32_t colour,
                            lv_text_align_t align)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_pos(l, x, y);
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_CLIP);
    lv_obj_set_size(l, w, lv_font_get_line_height(font));
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(colour), 0);
    lv_obj_set_style_text_align(l, align, 0);
    return l;
}

static void text_make(text_t *t, int32_t x, int32_t y, int32_t w, lv_obj_t *parent, const lv_font_t *font,
                      uint32_t colour, lv_text_align_t align)
{
    t->label = label_make(x, y, w, parent, font, colour, align);
    t->text[0] = '\0';
    lv_label_set_text_static(t->label, t->text);
}

static void text_set(text_t *t, const char *text)
{
    if (strcmp(t->text, text) != 0) {
        snprintf(t->text, sizeof t->text, "%s", text);
        lv_label_set_text_static(t->label, t->text);
    }
}

static void scale_label_set(text_t *t, int32_t value)
{
    char text[12];
    snprintf(text, sizeof text, "%ld", (long)value);
    text_set(t, text);
}

// PHOTON's id line runs to about 185 characters and this row holds about 85. Its fields are separated by " | ", so as
// many whole ones as fit are shown, rather than one cut in half. Only runs when the line changes.
static void id_show(void)
{
    memcpy(ui.id_text, ui.id_seen, sizeof ui.id_text);
    while (lv_text_get_width(ui.id_text, (uint32_t)strlen(ui.id_text), &lv_font_montserrat_28, 0) > PLOT_W) {
        char *last = NULL;
        for (char *p = strstr(ui.id_text, " | "); p != NULL; p = strstr(p + 1, " | ")) {
            last = p;
        }
        if (last == NULL) {
            ui.id_text[0] = '\0';
            break;
        }
        *last = '\0';
    }
    lv_label_set_text_static(ui.id, ui.id_text);
}

static void status_update(void)
{
    const bool on_usb_c = host_photon_port() == BRIDGE_PHOTON_PORT_USB_C;
    const bridge_link_t link = bridge_photon_link_state();
    if (!ui.status_shown || link != ui.link) {
        uint32_t colour = SHELL_C_TEXT;
        const char *text = "";
        switch (link) {
        case BRIDGE_LINK_NOTHING:
            text = on_usb_c ? "Plug PHOTON into USB-C" : "Plug PHOTON into USB-A";
            break;
        case BRIDGE_LINK_STARTING:
            text = "PHOTON starting";
            break;
        case BRIDGE_LINK_READY:
            text = "PHOTON connected";
            break;
        case BRIDGE_LINK_MIDI_ONLY:
            text = "PHOTON, MIDI only";
            colour = SHELL_C_ACCENT;
            break;
        case BRIDGE_LINK_OTHER_DEVICE:
            text = "Not a PHOTON";
            colour = SHELL_C_ACCENT;
            break;
        case BRIDGE_LINK_FAILED:
            text = on_usb_c ? "No MIDI from USB-C" : "No MIDI from USB-A";
            colour = SHELL_C_RED;
            break;
        }
        text_set(&ui.photon, text);
        lv_obj_set_style_text_color(ui.photon.label, lv_color_hex(colour), 0);
        ui.link = link;
        ui.notes_at_ready = s_snap.notes_on;
        ui.ready_at = lv_tick_get();
        if (link != BRIDGE_LINK_READY) {
            series_clear_all();  // The keys belonged to the instrument on that connection.
            memset(ui.armed, 0, sizeof ui.armed);
            memset(ui.active, 0, sizeof ui.active);
        }
    }

    const bool usbc_on = bridge_usbc_connected();
    if (!ui.status_shown || usbc_on != ui.usbc_on) {
        text_set(&ui.usbc, on_usb_c ? "No 5 V on USB-C" : usbc_on ? "Computer connected" : "No computer");
        ui.usbc_on = usbc_on;
    }

    const bridge_ble_state_t ble = bridge_ble_state();
    const uint16_t us = ble == BRIDGE_BLE_CONNECTED ? bridge_ble_interval_us() : 0;
    if (!ui.status_shown || ble != ui.ble_state || us != ui.ble_us) {
        char text[32];
        if (ble == BRIDGE_BLE_OFF) {
            snprintf(text, sizeof text, "Bluetooth off");
        } else if (ble == BRIDGE_BLE_ADVERTISING) {
            snprintf(text, sizeof text, "Bluetooth ready");
        } else if (us == 0) {
            snprintf(text, sizeof text, "Bluetooth connected");
        } else if (us % 1000 == 0) {
            snprintf(text, sizeof text, "Bluetooth %u ms", us / 1000);
        } else if (us % 100 == 0) {
            snprintf(text, sizeof text, "Bluetooth %u.%u ms", us / 1000, us / 100 % 10);
        } else {
            snprintf(text, sizeof text, "Bluetooth %u.%02u ms", us / 1000, us / 10 % 100);  // 11.25 ms is common.
        }
        text_set(&ui.ble, text);
        ui.ble_state = ble;
        ui.ble_us = us;
    }

    if (!ui.status_shown || s_snap.notes_on != ui.notes_on) {
        char text[24];
        snprintf(text, sizeof text, "%lu %s", (unsigned long)s_snap.notes_on, s_snap.notes_on == 1 ? "note" : "notes");
        text_set(&ui.notes, text);
        ui.notes_on = s_snap.notes_on;
    }

    s_snap.photon_id[sizeof s_snap.photon_id - 1] = '\0';
    if (strcmp(ui.id_seen, s_snap.photon_id) != 0) {
        memcpy(ui.id_seen, s_snap.photon_id, sizeof ui.id_seen);
        id_show();
    }
    ui.status_shown = true;
}

static uint8_t channel_of_manual(uint8_t manual)
{
    uint8_t channel;
    if (host_model_manual_channel(manual, &channel)) {
        return channel;
    }
    for (channel = 0; channel < 16; channel++) {  // If `chmap`'s answer was lost, a key playing has still shown it.
        if (host_model_manual_of_channel(channel) == manual) {
            return channel;
        }
    }
    return (uint8_t)(DEFAULT_FIRST_CHANNEL + manual - 1);
}

static void channel_add(uint8_t *channels, int *count, uint8_t channel)
{
    for (int i = 0; i < *count; i++) {
        if (channels[i] == channel) {
            return;
        }
    }
    if (*count < HOST_MANUALS) {
        channels[(*count)++] = channel;
    }
}

// A keyboard for every manual PHOTON says it has boards for, and for any other channel a note has played on. Until PHOTON has had time to say, or
// if it cannot, the two manuals of the usual double, so an instrument does not start with one keyboard and then gain another.
static int keyboards_choose(uint8_t *channels, uint32_t now)
{
    int count = 0;
    for (uint8_t manual = 1; manual <= HOST_PHOTON_MANUALS; manual++) {
        if (host_model_manual_present(manual)) {
            channel_add(channels, &count, channel_of_manual(manual));
        }
    }
    for (int m = 0; m < HOST_MANUALS; m++) {
        if (s_snap.manuals[m].seen) {
            channel_add(channels, &count, s_snap.manuals[m].channel);
        }
    }
    const bool settled = ui.link == BRIDGE_LINK_READY && now - ui.ready_at >= MANUALS_SETTLE_MS;
    if (!settled || count == 0) {
        for (uint8_t manual = 1; manual <= 2 && count < 2; manual++) {
            channel_add(channels, &count, channel_of_manual(manual));
        }
    }
    // By channel, not PHOTON's manual number. PHOTON numbers manuals by their boards, which need not start at the lower keyboard, and an
    // instrument where they do not gives its lower keyboard the lower channel with `chmap`.
    for (int i = 1; i < count; i++) {
        const uint8_t channel = channels[i];
        int at = i;
        for (; at > 0 && channels[at - 1] > channel; at--) {
            channels[at] = channels[at - 1];
        }
        channels[at] = channel;
    }
    return count;
}

// Keyboards share a fixed block, so the plot never moves. The first channel goes at the bottom.
static void layout_update(uint32_t now)
{
    uint8_t channels[HOST_MANUALS];
    const int count = keyboards_choose(channels, now);
    const int32_t h = (KB_BLOCK_H - (count - 1) * KB_GAP) / count;
    bool same = count == ui.keyboard_count;
    for (int i = 0; same && i < count; i++) {
        same = ui.keyboards[i].channel == channels[i];
    }
    if (!same) {
        for (int i = 0; i < HOST_MANUALS; i++) {
            keyboard_t *k = &ui.keyboards[i];
            if (i >= count) {
                lv_obj_add_flag(k->obj, LV_OBJ_FLAG_HIDDEN);
                lv_obj_add_flag(k->number_label, LV_OBJ_FLAG_HIDDEN);
                continue;
            }
            k->channel = channels[i];
            k->number = 0;  // Set by numbers_refresh().
            k->x = KB_X;
            k->y = KB_Y + (count - 1 - i) * (h + KB_GAP);
            k->h = h;
            memset(k->held, 0, sizeof k->held);  // keys_update() fills it in this same tick.
            lv_obj_set_pos(k->obj, k->x, k->y);
            lv_obj_set_size(k->obj, KB_W, k->h);
            lv_obj_remove_flag(k->obj, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_y(k->number_label, k->y + (k->h - lv_font_get_line_height(&lv_font_montserrat_28)) / 2);
            lv_obj_remove_flag(k->number_label, LV_OBJ_FLAG_HIDDEN);
            lv_obj_invalidate(k->obj);
        }
        ui.keyboard_count = count;
    }

    const bool dim = ui.link != BRIDGE_LINK_READY && ui.link != BRIDGE_LINK_MIDI_ONLY;
    for (int i = 0; i < ui.keyboard_count; i++) {
        keyboard_t *k = &ui.keyboards[i];
        if (dim != k->dim) {
            k->dim = dim;
            lv_obj_invalidate(k->obj);
        }
    }
}

// Compares held notes with the last tick and invalidates only what moved.
static void keys_update(void)
{
    struct {
        const lv_obj_t *obj;
        lv_area_t area;
    } rects[MAX_KEY_RECTS];
    int rect_count = 0;
    bool too_many = false;
    lv_area_t span[HOST_MANUALS];
    bool has_span[HOST_MANUALS] = {false};
    static const uint8_t nothing_held[HOST_NOTES];

    for (int i = 0; i < ui.keyboard_count; i++) {
        keyboard_t *k = &ui.keyboards[i];
        const uint8_t *velocity = nothing_held;
        for (int m = 0; m < HOST_MANUALS; m++) {
            if (s_snap.manuals[m].seen && s_snap.manuals[m].channel == k->channel) {
                velocity = s_snap.manuals[m].velocity;
            }
        }
        if (memcmp(velocity, k->held, HOST_NOTES) == 0) {
            continue;
        }
        for (int note = 0; note < HOST_NOTES; note++) {
            if (velocity[note] == k->held[note]) {
                continue;
            }
            k->held[note] = velocity[note];
            lv_area_t a;
            key_area(k, note, &a);
            if (rect_count < MAX_KEY_RECTS) {
                rects[rect_count].obj = k->obj;
                rects[rect_count].area = a;
                rect_count++;
            } else {
                too_many = true;
            }
            if (has_span[i]) {
                span[i].x1 = LV_MIN(span[i].x1, a.x1);
                span[i].x2 = LV_MAX(span[i].x2, a.x2);
                span[i].y2 = k->y + k->h - 1;  // A span of keys is drawn the keyboard's full height.
            } else {
                span[i] = a;
                has_span[i] = true;
            }
        }
    }

    if (too_many) {
        for (int i = 0; i < ui.keyboard_count; i++) {
            if (has_span[i]) {
                lv_obj_invalidate_area(ui.keyboards[i].obj, &span[i]);
            }
        }
    } else {
        for (int i = 0; i < rect_count; i++) {
            lv_obj_invalidate_area(rects[i].obj, &rects[i].area);
        }
    }
}

// ---- Selection and the trace ---------------------------------------------------------------------------------------

// PHOTON's own number once it has said. Until then, the keyboard's place counted from the bottom.
static void numbers_refresh(void)
{
    for (int i = 0; i < ui.keyboard_count; i++) {
        keyboard_t *k = &ui.keyboards[i];
        const uint8_t manual = host_model_manual_of_channel(k->channel);
        const int number = manual != 0 ? manual : i + 1;
        if (number != k->number) {
            k->number = number;
            snprintf(k->number_text, sizeof k->number_text, "%d", number % 100);
            lv_label_set_text_static(k->number_label, k->number_text);
        }
    }
}

// With the switch on, the plot follows the keys. A key moving with nothing on the plot still moving starts the plot again, and one moving beside a key
// that is joins it. Plucking the one key again leaves its line running.
static void keys_follow(uint32_t now)
{
    if (!ui.on || ui.link != BRIDGE_LINK_READY) {
        return;
    }
    bool active = false;
    for (int i = 0; i < plot.count; i++) {
        active = active || key_is_active(&plot.series[i].key);
    }
    uint32_t moving[HOST_PHOTON_MAX_NODE + 1] = {0};
    bool any_joining = false;
    for (uint8_t node = 1; node <= HOST_PHOTON_MAX_NODE; node++) {
        moving[node] = host_model_held(node) | ui.active[node];
        for (uint8_t sensor = 0; sensor < HOST_PHOTON_SENSORS_PER_NODE; sensor++) {
            any_joining = any_joining || (((moving[node] >> sensor) & 1u) != 0 && !key_on_plot(node, sensor));
        }
    }
    const bool chord_over = plot.count >= 2 && active && !ui.was_down;  // A key of a finished chord has come back on its own.
    if ((!active && any_joining) || chord_over) {
        series_clear_all();
    }
    for (uint8_t node = 1; node <= HOST_PHOTON_MAX_NODE; node++) {
        for (uint8_t sensor = 0; sensor < HOST_PHOTON_SENSORS_PER_NODE; sensor++) {
            host_key_t key;
            if (((moving[node] >> sensor) & 1u) != 0 && !key_on_plot(node, sensor) && host_model_key_of(node, sensor, &key)) {
                series_add(&key);
            }
        }
    }

    active = false;
    for (int i = 0; i < plot.count; i++) {
        active = active || key_is_active(&plot.series[i].key);
    }
    ui.was_down = active;
    if (active) {
        ui.last_down_at = now;
    }
}

// Every board, the whole time the switch is on: no other way to see a key before its note-on.
static void poll_sync(void)
{
    const uint32_t nodes = ui.on && ui.link == BRIDGE_LINK_READY ? host_model_nodes() : 0;
    if (nodes != ui.polling) {
        ui.polling = nodes;
        host_poll_set(nodes);
    }
}

// A key's window, its note-on mark and the point it goes on the plot come from its board's calibration, which PHOTON gives a board at a time and the model keeps until PHOTON
// goes. Every board with the switch on, in turn, so one that does not answer cannot hold up the others.
// A sensor board with `master on` becomes the bus master a second after a USB host opens it, and until then refuses `chmap`
// as bridge-only. PHOTON's connect questions come inside that second, so ask the two that need a master again. A board that
// never becomes master, because another is on the bus, is asked a few times only.
#define REASK_MS 2000
#define REASK_MAX 5

static struct {
    bool due;
    uint32_t at;
    uint8_t count;
} reask;

static void reask_sync(uint32_t now)
{
    if (ui.link != BRIDGE_LINK_READY) {
        reask.due = false;
        reask.count = 0;
        return;
    }
    if (host_model_bridge_refused() && !reask.due && reask.count < REASK_MAX) {
        reask.due = true;
        reask.at = now + REASK_MS;
    }
    if (reask.due && (int32_t)(now - reask.at) >= 0) {
        reask.due = false;
        reask.count++;
        bridge_photon_console_send("nodes");
        bridge_photon_console_send("chmap");
    }
}

static void cal_sync(uint32_t now)
{
    if (!ui.on || ui.link != BRIDGE_LINK_READY || now - ui.cal_asked_at < CAL_ASK_MS) {
        return;
    }
    const uint32_t nodes = host_model_nodes();
    for (int tries = 0; tries < HOST_PHOTON_MAX_NODE; tries++) {
        ui.cal_next_node = (uint8_t)(ui.cal_next_node % HOST_PHOTON_MAX_NODE + 1);
        const uint8_t node = ui.cal_next_node;
        if (((nodes >> node) & 1u) != 0 && !host_cal_known(node)) {
            char line[20];
            snprintf(line, sizeof line, "cal compare %u", (unsigned)node);
            ui.cal_asked_at = now;
            bridge_photon_console_send(line);
            return;
        }
    }
}

// Brings PHOTON's trace in line with the selection. Everything the page says to the console goes through here.
static void trace_sync(uint32_t now)
{
    if (ui.link != BRIDGE_LINK_READY) {
        ui.trace_sent = false;  // The console has gone, and any trace with it as far as this page can tell.
        ui.trace_refused = false;
        return;
    }
    if (ui.trace_refused && now - ui.trace_tried_at < SEND_RETRY_MS) {
        return;
    }
    const host_key_t *const key = &plot.series[0].key;
    const bool same_key = ui.trace_sent && ui.trace_sensor == key->sensor && ui.trace_node == key->node;
    // Only for a key that has played: one brushed on the way past should not take the trace. Then it stays, as the only trace there is.
    const bool want = ui.on && plot.count == 1 && (same_key || key_is_down(key));
    if (ui.trace_sent && (!want || !same_key)) {
        ui.trace_tried_at = now;
        ui.trace_refused = !bridge_photon_console_send("trace stop");
        if (ui.trace_refused) {
            return;
        }
        ui.trace_sent = false;
    }
    if (want && !ui.trace_sent && now - ui.trace_tried_at >= KEY_MIN_MS) {
        char line[24];
        snprintf(line, sizeof line, "trace %u %u", (unsigned)key->sensor, (unsigned)key->node);
        ui.trace_tried_at = now;
        host_trace_declare(key->sensor, key->node);
        ui.trace_refused = !bridge_photon_console_send(line);
        if (!ui.trace_refused) {
            ui.trace_sent = true;
            plot.trace_based = false;
            ui.trace_sensor = key->sensor;
            ui.trace_node = key->node;
        }
    } else if (!want) {
        ui.trace_refused = false;
    }
}

// Which keys a row shows past halfway from rest to their note-on, and back at rest only below three-eighths of that way, so noise at the line does not
// flicker. A key the table has no range for never is.
static void row_note_active(const host_row_t *row)
{
    uint32_t armed = ui.armed[row->node];
    uint32_t active = ui.active[row->node];
    for (uint8_t sensor = 0; sensor < HOST_PHOTON_SENSORS_PER_NODE; sensor++) {
        const uint32_t bit = 1u << sensor;
        host_cal_t cal;
        if (!host_cal_key(row->node, sensor, &cal)) {
            active &= ~bit;
            continue;
        }
        const int32_t to_note_on = (int32_t)cal.note_on - cal.min;
        const int32_t value = row->value[sensor];
        if (value < cal.min + to_note_on * 3 / 8) {
            armed |= bit;
            active &= ~bit;
        } else if ((armed & bit) != 0 && value >= cal.min + to_note_on / 2) {
            active |= bit;
        }
    }
    ui.armed[row->node] = armed;
    ui.active[row->node] = active;
}

// Reads the samples, keeping them only from the trace this page asked for. Until PHOTON has answered with END_TRACE,
// what arrives can still be the previous key's. Running first, then taking: a new trace resets the store before it
// reports as running, so what is taken after seeing it cannot be the old one's.
static void plot_ingest(uint32_t now)
{
    uint8_t sensor = 0, node = 0;
    series_t *const first = &plot.series[0];
    const bool ours = plot.count == 1 && host_trace_running(&sensor, &node) && ui.trace_sent && sensor == first->key.sensor &&
                      node == first->key.node && sensor == ui.trace_sensor && node == ui.trace_node;
    static host_trace_sample_t batch[TAKE_BATCH];
    bool trace_live = ours && plot.trace_based;
    for (int round = 0; round < TAKE_ROUNDS; round++) {
        const size_t count = host_trace_take(batch, TAKE_BATCH);
        if (ours && plot.px != NULL && count > 0) {
            if (!plot.trace_based) {
                // The first arrive a little late, and are what the rows have already drawn: PHOTON's clock starts at the first, so they go back over it.
                plot.trace_based = true;
                plot.trace_base_column = plot.have_data ? plot.newest - (int32_t)(batch[count - 1].t_s * PLOT_COLS_PER_S) : 0;
            }
            trace_live = true;
            plot.row_base_set = false;  // If rows take over again they carry on from here.
            for (size_t i = 0; i < count; i++) {
                if (batch[i].t_s >= 0.0f && batch[i].t_s < 1.0e6f) {  // Otherwise it is not a time, and the cast would be undefined.
                    plot_add(first, LV_MAX(plot.trace_base_column + (int32_t)(batch[i].t_s * PLOT_COLS_PER_S), 0), batch[i].value, now);
                }
            }
        }
        if (count < TAKE_BATCH) {
            break;
        }
    }

    static host_row_t row;
    while (host_model_row_take(&row)) {
        if (row.node > HOST_PHOTON_MAX_NODE) {
            continue;
        }
        row_note_active(&row);
        // A key with the trace has no use for them, and neither has a plot left to hold still.
        if (plot.count == 0 || plot.px == NULL || trace_live || now - ui.last_down_at >= PLOT_TAIL_MS) {
            continue;
        }
        if (!plot.row_base_set) {
            plot.row_base_set = true;
            plot.row_base_us = row.t_us;
            plot.row_base_column = plot.have_data ? plot.newest + 1 : 0;  // Carries on from what a trace left.
        }
        const float since_s = (float)(int32_t)(row.t_us - plot.row_base_us) * 1.0e-6f;
        const int32_t column = plot.row_base_column + (int32_t)(since_s * PLOT_COLS_PER_S);
        for (int i = 0; i < plot.count; i++) {
            series_t *const s = &plot.series[i];
            if (s->key.node == row.node) {
                plot_add(s, column, row.value[s->key.sensor], now);
            }
        }
    }
}

// ---- Header and messages -------------------------------------------------------------------------------------------

static void head_update(void)
{
    if (ui.head_dirty) {
        char text[32];
        for (int i = 0; i < SERIES_MAX; i++) {
            text[0] = '\0';
            if (i < plot.count) {
                note_name(plot.series[i].key.note, text, sizeof text);
            }
            text_set(&ui.legend[i], text);
        }
        text[0] = '\0';
        if (plot.count == 1) {
            snprintf(text, sizeof text, "Manual %u", (unsigned)plot.series[0].key.manual);
        }
        text_set(&ui.head_manual, text);
        text[0] = '\0';
        if (plot.count == 1) {
            snprintf(text, sizeof text, "Node %u, sensor %u", (unsigned)plot.series[0].key.node, (unsigned)plot.series[0].key.sensor);
        }
        text_set(&ui.head_key, text);
        ui.head_dirty = false;
    }

    static bool chord_marked;
    const bool chord = plot.count >= 2;
    for (int i = 0; i < SERIES_MAX; i++) {
        const int channel = i < plot.count ? plot.series[i].key.channel : -1;
        const int note = i < plot.count ? plot.series[i].key.note : -1;
        if (channel != ui.marker[i].channel || note != ui.marker[i].note || chord != chord_marked) {
            key_invalidate(ui.marker[i].channel, ui.marker[i].note);
            ui.marker[i].channel = channel;
            ui.marker[i].note = note;
            key_invalidate(channel, note);
        }
    }
    chord_marked = chord;
}

static void plot_labels_update(uint32_t now)
{
    if (!ui.on) {
        return;  // All of it is hidden.
    }
    const bool chord = plot.count >= 2;
    // The first for an empty plot, centred on it. The second beside the values, for what is wrong with a plot that stays up.
    const char *empty = "", *beside = "";
    if (plot.px == NULL) {
        empty = "Not enough memory to plot";
    } else if (ui.link != BRIDGE_LINK_READY) {
        empty = "Nothing to plot until PHOTON's console is open";
    } else if (plot.count == 0) {
        // PHOTON's `log off`, or a build whose [EVT] lines read differently.
        empty = s_snap.notes_on - ui.notes_at_ready >= UNNAMED_NOTES ? "PHOTON is not saying which key played" : "Pluck a string";
    } else if (!chord && ui.trace_refused) {
        empty = "PHOTON's console did not take the trace";
        beside = "Console refused";
    } else if (!plot.have_data) {
        empty = "Waiting for samples";
    } else if ((ui.trace_sent || now - ui.last_down_at < PLOT_TAIL_MS) && now - plot.sample_at >= NO_SAMPLES_MS) {
        beside = "No new samples";  // A plot with no trace holds still on purpose once its keys have been at rest a while.
    }

    if (chord) {
        text_set(&ui.scale_max, "100%");
        text_set(&ui.scale_min, "0%");
    } else if (plot.count == 1 && plot.series[0].scale_set) {
        scale_label_set(&ui.scale_max, plot.series[0].scale_max);
        scale_label_set(&ui.scale_min, plot.series[0].scale_min);
    } else {
        text_set(&ui.scale_max, "");
        text_set(&ui.scale_min, "");
    }

    char note_on[24] = "";
    host_cal_t cal;
    if (plot.count == 1 && beside[0] == '\0' && host_cal_key(plot.series[0].key.node, plot.series[0].key.sensor, &cal)) {
        snprintf(note_on, sizeof note_on, "Note-on %u", (unsigned)cal.note_on);
        beside = note_on;
    }
    text_set(&ui.message, plot.have_data ? "" : empty);
    text_set(&ui.head_state, plot.have_data ? beside : "");

    const bool show_value = plot.have_data && plot.count == 1;
    if (show_value) {
        const uint16_t value = plot.series[0].last_value;
        if (now - ui.value_at >= VALUE_PERIOD_MS && (value != ui.value_shown || !ui.head_value.text[0])) {
            ui.value_at = now;
            ui.value_shown = value;
            char text[8];
            snprintf(text, sizeof text, "%u", (unsigned)value);
            text_set(&ui.head_value, text);
        }
    } else {
        text_set(&ui.head_value, "");
    }
    if (show_value == lv_obj_has_flag(ui.head_raw, LV_OBJ_FLAG_HIDDEN)) {
        if (show_value) {
            lv_obj_remove_flag(ui.head_raw, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(ui.head_raw, LV_OBJ_FLAG_HIDDEN);
        }
    }

    if (plot.redraw) {
        plot.redraw = false;
        lv_obj_invalidate(ui.scope);
    }
}

// ---- Morse ------------------------------------------------------------------------------------------------------------------

// Key CQ in Morse on any one key, and the row above the plot becomes a tape of what is keyed until SK, or half a minute
// with no key. host_cw.c decodes; this only shows it.

#define CW_WPM_W 150
#define CW_GAP 12

static struct {
    lv_obj_t *bar, *text, *symbol, *wpm;
    uint32_t changes;
    char text_buf[HOST_CW_TEXT_MAX + 1];
    char symbol_buf[8];
    char wpm_buf[12];
} cw;

static void cw_bar_make(lv_obj_t *screen, const lv_font_t *medium, const lv_font_t *large)
{
    cw.bar = lv_obj_create(screen);
    lv_obj_remove_style_all(cw.bar);
    lv_obj_set_pos(cw.bar, 0, HEAD_Y);
    lv_obj_set_size(cw.bar, SHELL_W, HEAD_H);
    lv_obj_set_style_bg_color(cw.bar, lv_color_hex(SHELL_C_BG), 0);
    lv_obj_set_style_bg_opa(cw.bar, LV_OPA_COVER, 0);  // Covers the row it stands in for.
    lv_obj_remove_flag(cw.bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(cw.bar, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(cw.bar, LV_OBJ_FLAG_HIDDEN);

    // The newest letter at the right-hand edge, and older ones run off the left, where the tape clips them.
    lv_obj_t *tape = lv_obj_create(cw.bar);
    lv_obj_remove_style_all(tape);
    lv_obj_set_pos(tape, PAD, 0);
    lv_obj_set_size(tape, SHELL_W - 2 * PAD - CW_WPM_W - CW_GAP, HEAD_H);
    lv_obj_remove_flag(tape, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(tape, LV_OBJ_FLAG_CLICKABLE);

    cw.symbol = lv_label_create(tape);
    lv_obj_set_style_text_font(cw.symbol, large, 0);
    lv_obj_set_style_text_color(cw.symbol, lv_color_hex(SHELL_C_ACCENT), 0);
    lv_label_set_text_static(cw.symbol, cw.symbol_buf);
    lv_obj_align(cw.symbol, LV_ALIGN_RIGHT_MID, 0, 0);

    cw.text = lv_label_create(tape);
    lv_obj_set_style_text_font(cw.text, large, 0);
    lv_obj_set_style_text_color(cw.text, lv_color_hex(SHELL_C_TEXT), 0);
    lv_label_set_text_static(cw.text, cw.text_buf);

    cw.wpm = label_make(SHELL_W - PAD - CW_WPM_W, (HEAD_H - lv_font_get_line_height(medium)) / 2, CW_WPM_W, cw.bar, medium, SHELL_C_DIM,
                        LV_TEXT_ALIGN_RIGHT);
    lv_label_set_text_static(cw.wpm, cw.wpm_buf);
}

static void cw_update(void)
{
    host_cw_view_t view;
    host_cw_poll(host_now_us(), &view);
    if (view.changes == cw.changes) {
        return;
    }
    cw.changes = view.changes;
    if (!view.active) {
        lv_obj_add_flag(cw.bar, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    memcpy(cw.text_buf, view.text, sizeof cw.text_buf);
    memcpy(cw.symbol_buf, view.symbol, sizeof cw.symbol_buf);
    snprintf(cw.wpm_buf, sizeof cw.wpm_buf, "%u WPM", view.wpm);
    lv_label_set_text_static(cw.text, cw.text_buf);
    lv_label_set_text_static(cw.symbol, cw.symbol_buf);
    lv_label_set_text_static(cw.wpm, cw.wpm_buf);
    lv_obj_remove_flag(cw.bar, LV_OBJ_FLAG_HIDDEN);
    lv_obj_update_layout(cw.bar);  // The symbol's new width, before the text is put beside it.
    lv_obj_align_to(cw.text, cw.symbol, LV_ALIGN_OUT_LEFT_MID, cw.symbol_buf[0] != '\0' ? -CW_GAP : 0, 0);
}

// ---- The page's one reader of the API ------------------------------------------------------------------------------

static void page_tick(lv_timer_t *timer)
{
    (void)timer;
    const uint32_t now = lv_tick_get();

    host_model_snapshot(&s_snap);
    status_update();
    reask_sync(now);
    if (!ui.on && !lv_obj_has_flag(ui.trace_area, LV_OBJ_FLAG_HIDDEN)) {
        lv_obj_add_flag(ui.trace_area, LV_OBJ_FLAG_HIDDEN);
        series_clear_all();
    }
    layout_update(now);
    keys_update();

    numbers_refresh();
    keys_follow(now);

    cal_sync(now);
    trace_sync(now);
    poll_sync();
    plot_ingest(now);
    plot_paint();

    head_update();
    cw_update();
    plot_labels_update(now);
    if (ui.on && lv_obj_has_flag(ui.trace_area, LV_OBJ_FLAG_HIDDEN)) {
        lv_obj_remove_flag(ui.trace_area, LV_OBJ_FLAG_HIDDEN);
    }
}

// Only records it: the next tick moves the keyboards and fills in what is about to show, so no frame has half of that.
static void switch_changed(lv_event_t *e)
{
    ui.on = lv_obj_has_state(lv_event_get_target_obj(e), LV_STATE_CHECKED);
    ui.notes_at_ready = s_snap.notes_on;  // Notes played with the switch off say nothing about whether PHOTON names them.
}

// LVGL sends no VALUE_CHANGED for a state set from code, so this does what switch_changed() would.
void host_ui_trace_off(void)
{
    lv_obj_remove_state(ui.trace_switch, LV_STATE_CHECKED);
    ui.on = false;
}

// What it changes reopens the app, or starts Bluetooth, so the rest of the page never sees a setting change.
static void settings_clicked(lv_event_t *e)
{
    (void)e;
    host_settings_open();
}

static void axis_mark(lv_obj_t *parent, int32_t x, int32_t y, int32_t w, int32_t h)
{
    lv_obj_t *mark = lv_obj_create(parent);
    lv_obj_remove_style_all(mark);
    lv_obj_set_pos(mark, x, y);
    lv_obj_set_size(mark, w, h);
    lv_obj_set_style_bg_color(mark, lv_color_hex(SHELL_C_DIM), 0);
    lv_obj_set_style_bg_opa(mark, LV_OPA_COVER, 0);
    lv_obj_remove_flag(mark, LV_OBJ_FLAG_CLICKABLE);
}

void host_ui_start(lv_obj_t *screen)
{
    shell_screen_prepare(screen);
    geometry_init();

    ui.link = BRIDGE_LINK_NOTHING;
    for (int i = 0; i < SERIES_MAX; i++) {
        ui.marker[i].channel = ui.marker[i].note = -1;
    }

    plot.px = lv_malloc(SCOPE_W * SCOPE_H * sizeof(uint16_t));
    plot.image.header.magic = LV_IMAGE_HEADER_MAGIC;
    plot.image.header.cf = LV_COLOR_FORMAT_RGB565;
    plot.image.header.w = SCOPE_W;
    plot.image.header.h = SCOPE_H;
    plot.image.header.stride = SCOPE_W * sizeof(uint16_t);
    plot.image.data = (const uint8_t *)plot.px;
    plot.image.data_size = SCOPE_W * SCOPE_H * sizeof(uint16_t);
    plot.bg = lv_color_to_u16(lv_color_hex(SHELL_C_PANEL));
    uint16_t *const series_store = lv_malloc(SERIES_MAX * 2 * SCOPE_W * sizeof(uint16_t));
    if (series_store == NULL && plot.px != NULL) {
        lv_free(plot.px);
        plot.px = NULL;
    }
    for (int i = 0; i < SERIES_MAX; i++) {
        series_t *const s = &plot.series[i];
        s->line = lv_color_to_u16(lv_color_hex(SERIES_COLOURS[i]));
        s->col_min = series_store != NULL ? series_store + 2 * i * SCOPE_W : NULL;
        s->col_max = series_store != NULL ? s->col_min + SCOPE_W : NULL;
    }
    plot_clear();

    const lv_font_t *const medium = &lv_font_montserrat_28, *const large = &lv_font_montserrat_48;

    lv_obj_t *title = lv_label_create(screen);
    lv_label_set_text_static(title, "PHOTON Host");
    lv_obj_set_style_text_font(title, large, 0);
    lv_obj_set_pos(title, PAD, TITLE_Y);

    lv_obj_t *settings_btn = shell_button(screen, SETTINGS_W, SETTINGS_H, SHELL_C_BTN, settings_clicked, LV_EVENT_CLICKED);
    lv_obj_set_pos(settings_btn, SETTINGS_X, SETTINGS_Y);
    shell_button_text(settings_btn, "Settings", medium, SHELL_C_TEXT);

    const int32_t medium_h = lv_font_get_line_height(medium);
    lv_obj_t *switch_label = label_make(SWITCH_LABEL_X, SWITCH_Y + (SWITCH_H - medium_h) / 2, SWITCH_LABEL_W, screen, medium, SHELL_C_TEXT,
                                        LV_TEXT_ALIGN_RIGHT);
    lv_label_set_text_static(switch_label, "Trace");
    lv_obj_t *trace_switch = lv_switch_create(screen);
    lv_obj_set_pos(trace_switch, SWITCH_X, SWITCH_Y);
    lv_obj_set_size(trace_switch, SWITCH_W, SWITCH_H);
    lv_obj_set_style_bg_color(trace_switch, lv_color_hex(SHELL_C_BTN_PR), LV_PART_MAIN);
    lv_obj_set_style_bg_color(trace_switch, lv_color_hex(SHELL_C_ACCENT), LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_set_style_bg_color(trace_switch, lv_color_hex(SHELL_C_TEXT), LV_PART_KNOB);
    lv_obj_add_event_cb(trace_switch, switch_changed, LV_EVENT_VALUE_CHANGED, NULL);
    ui.trace_switch = trace_switch;

    lv_obj_t *status = shell_status_create(screen, true);
    lv_obj_align(status, LV_ALIGN_TOP_RIGHT, -8, STATUS_Y);

    static const struct {
        int32_t x, w;
    } columns[4] = {{PAD, 400}, {430, 310}, {750, 310}, {1070, 194}};
    text_t *const values[4] = {&ui.photon, &ui.usbc, &ui.ble, &ui.notes};
    for (int i = 0; i < 4; i++) {
        text_make(values[i], columns[i].x, VALUE_Y, columns[i].w, screen, medium, SHELL_C_TEXT,
                  i == 3 ? LV_TEXT_ALIGN_RIGHT : LV_TEXT_ALIGN_LEFT);
    }
    ui.id = label_make(PAD, ID_Y, PLOT_W, screen, medium, SHELL_C_DIM, LV_TEXT_ALIGN_LEFT);
    lv_label_set_text_static(ui.id, ui.id_text);

    for (int i = 0; i < HOST_MANUALS; i++) {
        keyboard_t *k = &ui.keyboards[i];
        k->number_label = label_make(PAD, KB_Y, KB_X - PAD - 4, screen, medium, SHELL_C_DIM, LV_TEXT_ALIGN_LEFT);
        lv_obj_add_flag(k->number_label, LV_OBJ_FLAG_HIDDEN);
        k->obj = lv_obj_create(screen);
        lv_obj_remove_style_all(k->obj);
        lv_obj_remove_flag(k->obj, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(k->obj, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(k->obj, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_event_cb(k->obj, keyboard_draw, LV_EVENT_DRAW_MAIN, k);
        k->dim = true;
    }

    ui.trace_area = lv_obj_create(screen);
    lv_obj_remove_style_all(ui.trace_area);
    lv_obj_set_pos(ui.trace_area, 0, HEAD_Y);
    lv_obj_set_size(ui.trace_area, SHELL_W, SHELL_H - HEAD_Y);
    lv_obj_remove_flag(ui.trace_area, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(ui.trace_area, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(ui.trace_area, LV_OBJ_FLAG_HIDDEN);

    const int32_t large_h = lv_font_get_line_height(large);
    const int32_t value_y = (HEAD_H - large_h) / 2;
    for (int i = 0; i < SERIES_MAX; i++) {
        text_make(&ui.legend[i], PAD + i * LEGEND_W, value_y, LEGEND_W, ui.trace_area, large, SERIES_COLOURS[i], LV_TEXT_ALIGN_LEFT);
    }
    text_make(&ui.head_manual, INFO_X, 0, INFO_W, ui.trace_area, medium, SHELL_C_TEXT, LV_TEXT_ALIGN_LEFT);
    text_make(&ui.head_key, INFO_X, HEAD_H - medium_h, INFO_W, ui.trace_area, medium, SHELL_C_DIM, LV_TEXT_ALIGN_LEFT);
    text_make(&ui.head_state, STATE_X, (HEAD_H - medium_h) / 2, STATE_W, ui.trace_area, medium, SHELL_C_ACCENT, LV_TEXT_ALIGN_LEFT);
    ui.head_raw = label_make(RAW_X, value_y + large_h - medium_h - 8, RAW_W, ui.trace_area, medium, SHELL_C_DIM, LV_TEXT_ALIGN_LEFT);
    lv_label_set_text_static(ui.head_raw, "raw");
    lv_obj_add_flag(ui.head_raw, LV_OBJ_FLAG_HIDDEN);
    text_make(&ui.head_value, VALUE_X, value_y, VALUE_W, ui.trace_area, large, SHELL_C_TEXT, LV_TEXT_ALIGN_RIGHT);

    lv_obj_t *panel = lv_obj_create(ui.trace_area);
    lv_obj_remove_style_all(panel);
    lv_obj_set_pos(panel, PAD, PLOT_Y - HEAD_Y);
    lv_obj_set_size(panel, PLOT_W, PLOT_H);
    lv_obj_set_style_bg_color(panel, lv_color_hex(SHELL_C_PANEL), 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
    lv_obj_remove_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(panel, LV_OBJ_FLAG_CLICKABLE);

    ui.scope = lv_obj_create(panel);
    lv_obj_remove_style_all(ui.scope);
    lv_obj_set_pos(ui.scope, SCOPE_L, SCOPE_INSET);
    lv_obj_set_size(ui.scope, SCOPE_W, SCOPE_H);
    lv_obj_set_style_bg_color(ui.scope, lv_color_hex(SHELL_C_PANEL), 0);
    lv_obj_set_style_bg_opa(ui.scope, LV_OPA_COVER, 0);
    lv_obj_remove_flag(ui.scope, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(ui.scope, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(ui.scope, scope_draw, LV_EVENT_DRAW_MAIN_END, NULL);

    text_make(&ui.scale_max, 0, SCOPE_INSET, SCOPE_L - 8, panel, medium, SHELL_C_DIM, LV_TEXT_ALIGN_RIGHT);
    text_make(&ui.scale_min, 0, SCOPE_INSET + SCOPE_H - medium_h, SCOPE_L - 8, panel, medium, SHELL_C_DIM, LV_TEXT_ALIGN_RIGHT);
    text_make(&ui.message, 0, SCOPE_INSET + (SCOPE_H - medium_h) / 2, PLOT_W, panel, medium, SHELL_C_DIM, LV_TEXT_ALIGN_CENTER);

    // The time axis. The newest sample is at the right-hand edge, so these stay still while the line moves under them.
    static const char *const AXIS_TEXT[AXIS_TICKS] = {"-2.0", "-1.5", "-1.0", "-0.5", "0 s"};
    const int32_t axis_y = SCOPE_INSET + SCOPE_H;
    axis_mark(panel, SCOPE_L, axis_y, SCOPE_W, 2);
    for (int i = 0; i < AXIS_TICKS; i++) {
        const int32_t x = SCOPE_L + (SCOPE_W - 2) * i / (AXIS_TICKS - 1);
        axis_mark(panel, x, axis_y, 2, AXIS_TICK_H);
        const bool last = i == AXIS_TICKS - 1;
        lv_obj_t *label = label_make(last ? x + 2 - AXIS_LABEL_W : x + 1 - AXIS_LABEL_W / 2, axis_y + AXIS_TICK_H, AXIS_LABEL_W, panel, medium,
                                     SHELL_C_DIM, last ? LV_TEXT_ALIGN_RIGHT : LV_TEXT_ALIGN_CENTER);
        lv_label_set_text_static(label, AXIS_TEXT[i]);
    }

    cw_bar_make(screen, medium, large);

    lv_timer_t *timer = lv_timer_create(page_tick, TICK_MS, NULL);
    lv_timer_ready(timer);
}
