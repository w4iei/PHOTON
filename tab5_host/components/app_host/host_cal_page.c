// The calibration page: PHOTON's `cal view` as keyboards, over everything, opened from Settings. PHOTON redraws its view every
// 250 ms and the model keeps the last whole frame (host_model_calview()). This page draws that frame and sends the four lines
// the whitelist gives it: `cal view on` as it opens, `cal reset`, `cal save`, and `cal view off` as it closes.
//
// It turns the Trace switch behind it off first. PHOTON prints no [EVT] lines while its view is up, so a trace would have nothing
// to follow, and the polling would share the console with the frames. The page behind keeps running.
//
// PHOTON has no command that stops its boards learning without saving: they learn until it restarts. So after a Reset the Close
// button reads Cancel, and Cancel restarts PHOTON by cutting its 5 V on USB-A. On USB-C the Tab5 cannot, and the page says so.
//
// Cost: each keyboard is one object that draws only inside the clip area, as on the page behind, and a new frame invalidates
// only the span of keys that changed on each keyboard.
#include <stdio.h>
#include <string.h>

#include "host_api.h"
#include "shell.h"

#define TICK_MS 50  // Frames come every 250 ms.
#define SEND_RETRY_MS 500

// ---- Layout, in panel pixels ---------------------------------------------------------------------------------

#define PAD 16
#define TITLE_Y 12
#define LINE_Y 78
#define GUTTER 24  // Left of the keyboards: PHOTON's number for each manual, as on the page behind.
#define KB_LEFT (PAD + GUTTER)
#define KB_AREA_W (SHELL_W - PAD - KB_LEFT)
#define BLOCK_Y 120  // The keyboards, each with its line above it.
#define BLOCK_H 346
#define SLOT_GAP 12
#define HEADING_H 30  // montserrat_28's line.
#define HEADING_GAP 4
#define KB_MAX_H 160
#define WHITE_MAX_W 34  // As on the page behind.
#define KEY_GAP 2
#define PROBLEM_Y 476
#define PROBLEM_PITCH 32
#define MESSAGE_Y 580
#define BUTTON_W 200  // As Settings' Done.
#define BUTTON_H 80
#define BUTTON_Y (SHELL_H - PAD - BUTTON_H)
#define CONFIRM_W 880  // shell_power.c's panel, larger.
#define CONFIRM_H 360
#define CONFIRM_TEXT_X 48

// ---- Colours beyond the shell's palette: only the keys ------------------------------------------------------------

// PHOTON's terminal colours: green done, yellow to redo, red for the coupler. Then keys with nothing to say yet, and keys with
// no data or disabled, the black keys darker so that they read as raised.
#define C_OK 0x3FA65A
#define C_YELLOW 0xE6C440
#define C_UNSEEN_WHITE 0x4A525B
#define C_UNSEEN_BLACK 0x2A3038
#define C_NONE_WHITE 0x1C2127
#define C_NONE_BLACK 0x0B0D0F

#define NOT_OPEN "PHOTON's console is not open"
#define WAITING "No board is calibrating. Tap Reset to start."
#define SAVED "Saved"
#define NOT_SENT "Not sent. Try again."
#define POWER_YOURSELF "Power PHOTON off and on to go back to its saved calibration."

// ---- State -------------------------------------------------------------------------------------------------------

typedef struct {
    lv_obj_t *label;
    char text[160];
} text_t;

typedef struct {
    lv_obj_t *keys, *number;
    text_t heading;
    char number_text[4];
    const host_calview_manual_t *manual;  // In s_view. NULL while hidden.
    int32_t y, h;
} keyboard_t;

// The frame shown, and the model's latest. Static: too large for the LVGL task's stack, and read by the draw callback.
static host_calview_t s_view, s_next;

static struct {
    lv_obj_t *page;  // NULL while closed.
    lv_obj_t *confirm;
    lv_timer_t *timer;
    lv_obj_t *reset, *save, *close_label;
    lv_obj_t *message;
    text_t problems[3];
    keyboard_t keyboards[HOST_PHOTON_MANUALS];  // From the top.
    bool viewing;    // `cal view on` was taken while this connection lasts.
    bool learning;   // A `cal reset` was taken, and no `cal save` since.
    bool saved;      // Until a Reset: the last frame stays as it was.
    const char *note;  // What the last thing tried came to, until the next line is taken.
    uint32_t tried_at;
} cal;

// Every key's left edge from KB_LEFT, for the notes of all the manuals shown, so the same note lines up on each.
static struct {
    int32_t white_w, black_w;
    int16_t left[HOST_NOTES];
} geo;

// ---- Keys --------------------------------------------------------------------------------------------------------

static bool note_is_black(int note)
{
    return (0x54A >> (note % 12)) & 1;  // C#, D#, F#, G#, A#.
}

// Middle C, MIDI 60, is C4.
static void note_name(int note, char *out, size_t size)
{
    static const char *const names[12] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
    snprintf(out, size, "%s%d", names[note % 12], note / 12 - 1);
}

// The widest whole-pixel keys that fit, the black ones 20 to the white ones' 34 as on the page behind. A range that starts or
// ends on a black key gets half of one more, so that key is not cut in two.
static void geometry_set(int low, int high)
{
    int whites = 0;
    for (int note = low; note <= high; note++) {
        whites += !note_is_black(note);
    }
    const int halves = note_is_black(low) + note_is_black(high);
    int32_t w = WHITE_MAX_W;
    while (w > 4 && whites * w + halves * (w * 10 / 17) / 2 > KB_AREA_W) {
        w--;
    }
    geo.white_w = w;
    geo.black_w = w * 10 / 17;
    int32_t x = note_is_black(low) ? geo.black_w / 2 : 0;
    for (int note = low; note <= high; note++) {
        if (note_is_black(note)) {
            geo.left[note] = (int16_t)(x - geo.black_w / 2);  // Over the boundary of two whites.
        } else {
            geo.left[note] = (int16_t)x;
            x += w;
        }
    }
}

static int32_t black_height(int32_t keyboard_h)
{
    return keyboard_h * 3 / 5;
}

static void key_area(const keyboard_t *k, int note, lv_area_t *a)
{
    a->x1 = KB_LEFT + geo.left[note];
    a->x2 = a->x1 + (note_is_black(note) ? geo.black_w : geo.white_w) - 1;
    a->y1 = k->y;
    a->y2 = k->y + (note_is_black(note) ? black_height(k->h) : k->h) - 1;
}

static uint32_t key_colour(uint8_t status, bool black)
{
    switch (status) {
    case HOST_CAL_OK: return C_OK;
    case HOST_CAL_NO_KNEE:
    case HOST_CAL_ADJACENT: return C_YELLOW;
    case HOST_CAL_COUPLED: return SHELL_C_RED;
    case HOST_CAL_UNSEEN: return black ? C_UNSEEN_BLACK : C_UNSEEN_WHITE;
    default: return black ? C_NONE_BLACK : C_NONE_WHITE;
    }
}

static void fill(lv_layer_t *layer, uint32_t colour, int32_t x1, int32_t y1, int32_t x2, int32_t y2)
{
    lv_draw_rect_dsc_t dsc;
    lv_draw_rect_dsc_init(&dsc);
    dsc.bg_color = lv_color_hex(colour);
    const lv_area_t area = {x1, y1, x2, y2};
    lv_draw_rect(layer, &dsc, &area);
}

// PHOTON's letter for a key to redo, dark on yellow and light on red as its terminal has them, if it fits in the part of the key
// that shows.
static void letter_draw(lv_layer_t *layer, uint8_t status, const lv_area_t *face)
{
    static const char *const LETTERS[] = {[HOST_CAL_NO_KNEE] = "?", [HOST_CAL_ADJACENT] = "A", [HOST_CAL_COUPLED] = "C"};
    if (status >= sizeof LETTERS / sizeof LETTERS[0] || LETTERS[status] == NULL) {
        return;
    }
    const lv_font_t *const font = &lv_font_montserrat_28;
    const int32_t line_h = lv_font_get_line_height(font);
    if (lv_font_get_glyph_width(font, (uint8_t)LETTERS[status][0], 0) + 4 > lv_area_get_width(face) ||
        line_h > lv_area_get_height(face)) {
        return;
    }
    lv_draw_label_dsc_t dsc;
    lv_draw_label_dsc_init(&dsc);
    dsc.font = font;
    dsc.color = lv_color_hex(status == HOST_CAL_COUPLED ? SHELL_C_TEXT : SHELL_C_BG);
    dsc.align = LV_TEXT_ALIGN_CENTER;
    dsc.text = LETTERS[status];  // Static, because LVGL draws after this returns.
    const int32_t y1 = face->y1 + (lv_area_get_height(face) - line_h) / 2;
    const lv_area_t area = {face->x1, y1, face->x2, y1 + line_h - 1};
    lv_draw_label(layer, &dsc, &area);
}

// White keys, then the black keys over them, each only if it is in the clip area.
static void keys_draw(lv_event_t *e)
{
    const keyboard_t *k = lv_event_get_user_data(e);
    const host_calview_manual_t *m = k->manual;
    if (m == NULL) {
        return;
    }
    lv_layer_t *layer = lv_event_get_layer(e);
    const lv_area_t clip = layer->_clip_area;
    const int32_t black_y2 = k->y + black_height(k->h) - 1;
    for (int pass = 0; pass < 2; pass++) {
        for (int note = m->low; note <= m->high; note++) {
            const bool black = note_is_black(note);
            lv_area_t a;
            key_area(k, note, &a);
            if (black != (pass == 1) || a.x2 < clip.x1 || a.x1 > clip.x2) {
                continue;
            }
            const uint8_t status = m->status[note];
            if (black) {
                fill(layer, SHELL_C_BG, a.x1, a.y1, a.x2, a.y2);  // The gap that lifts it off the white keys.
                const lv_area_t face = {a.x1 + 1, a.y1, a.x2 - 1, a.y2 - 1};
                fill(layer, key_colour(status, true), face.x1, face.y1, face.x2, face.y2);
                letter_draw(layer, status, &face);
            } else {
                fill(layer, key_colour(status, false), a.x1, a.y1, a.x2 - KEY_GAP, a.y2);
                const lv_area_t face = {a.x1, black_y2 + 1, a.x2 - KEY_GAP, a.y2};  // Below the black keys.
                letter_draw(layer, status, &face);
            }
        }
    }
}

// ---- Text --------------------------------------------------------------------------------------------------------

static lv_obj_t *label_make(int32_t x, int32_t y, int32_t w, const lv_font_t *font, uint32_t colour)
{
    lv_obj_t *l = lv_label_create(cal.page);
    lv_obj_set_pos(l, x, y);
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_CLIP);
    lv_obj_set_size(l, w, lv_font_get_line_height(font));
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(colour), 0);
    return l;
}

static void text_make(text_t *t, int32_t x, int32_t y, int32_t w, uint32_t colour)
{
    t->label = label_make(x, y, w, &lv_font_montserrat_28, colour);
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

static void append(char *text, size_t size, const char *more)
{
    const size_t n = strlen(text);
    snprintf(text + n, size - n, "%s", more);
}

// Whole note names up to the edge of the page, then "...", rather than a name cut in two. Only runs when the text changes.
static void fit(char *text, size_t size)
{
    const lv_font_t *const font = &lv_font_montserrat_28;
    const int32_t width = SHELL_W - 2 * PAD;
    if (lv_text_get_width(text, (uint32_t)strlen(text), font, 0) <= width) {
        return;
    }
    const int32_t room = width - lv_text_get_width(" ...", 4, font, 0);
    size_t cut = 0;
    for (size_t i = 0; text[i] != '\0'; i++) {
        if (text[i] == ' ' && lv_text_get_width(text, (uint32_t)i, font, 0) <= room) {
            cut = i;
        }
    }
    if (cut + sizeof " ..." <= size) {
        memcpy(text + cut, " ...", sizeof " ...");
    }
}

static void heading_update(keyboard_t *k)
{
    const host_calview_manual_t *m = k->manual;
    char text[sizeof k->heading.text];
    snprintf(text, sizeof text, "Manual %u   boards %u-%u   ch %u   %u/%u done", m->manual, m->board_low, m->board_high,
             m->channel + 1u, m->done, m->total);
    for (int b = 0; b < 2; b++) {
        if (m->board_idle[b]) {
            char idle[40];
            snprintf(idle, sizeof idle, "   board %u not calibrating", b == 0 ? m->board_low : m->board_high);
            append(text, sizeof text, idle);
        }
    }
    text_set(&k->heading, text);
}

// One line for each kind of key to redo, as PHOTON's view has them, naming the manual when more than one has that kind.
static void problems_update(void)
{
    static const struct {
        uint8_t status;
        const char *title;
    } KINDS[3] = {{HOST_CAL_NO_KNEE, "Press slower:"}, {HOST_CAL_ADJACENT, "Redo alone:"}, {HOST_CAL_COUPLED, "Coupler engaged:"}};
    for (int kind = 0; kind < 3; kind++) {
        bool has[HOST_PHOTON_MANUALS] = {false};
        int manuals = 0;
        for (int i = 0; i < HOST_PHOTON_MANUALS; i++) {
            const host_calview_manual_t *m = &s_view.manuals[i];
            for (int note = m->low; m->present && note <= m->high && !has[i]; note++) {
                has[i] = m->status[note] == KINDS[kind].status;
            }
            manuals += has[i];
        }
        char text[sizeof cal.problems[0].text] = "";
        if (manuals > 0) {
            append(text, sizeof text, KINDS[kind].title);
        }
        bool first = true;
        for (int i = 0; i < HOST_PHOTON_MANUALS; i++) {
            if (!has[i]) {
                continue;
            }
            char part[16];
            if (manuals > 1) {
                snprintf(part, sizeof part, "%s Manual %u", first ? "" : "  ", s_view.manuals[i].manual);
                append(text, sizeof text, part);
            }
            first = false;
            for (int note = s_view.manuals[i].low; note <= s_view.manuals[i].high; note++) {
                if (s_view.manuals[i].status[note] == KINDS[kind].status) {
                    part[0] = ' ';
                    note_name(note, part + 1, sizeof part - 1);
                    append(text, sizeof text, part);
                }
            }
        }
        fit(text, sizeof text);
        text_set(&cal.problems[kind], text);
    }
}

// ---- Frames ------------------------------------------------------------------------------------------------------

// The same manuals on the same channels with the same keys, so only colours and counts can have changed.
static bool layout_same(const host_calview_t *a, const host_calview_t *b)
{
    for (int i = 0; i < HOST_PHOTON_MANUALS; i++) {
        const host_calview_manual_t *x = &a->manuals[i], *y = &b->manuals[i];
        if (x->present != y->present ||
            (x->present && (x->low != y->low || x->high != y->high || x->channel != y->channel))) {
            return false;
        }
    }
    return true;
}

// A keyboard per manual in the frame, stacked by channel with the lowest at the bottom, as on the page behind.
static void layout(void)
{
    const host_calview_manual_t *order[HOST_PHOTON_MANUALS];
    int count = 0, low = HOST_NOTES, high = -1;
    for (int i = 0; i < HOST_PHOTON_MANUALS; i++) {
        const host_calview_manual_t *m = &s_view.manuals[i];
        if (!m->present) {
            continue;
        }
        int at = count++;
        for (; at > 0 && order[at - 1]->channel > m->channel; at--) {
            order[at] = order[at - 1];
        }
        order[at] = m;
        low = LV_MIN(low, m->low);
        high = LV_MAX(high, m->high);
    }
    if (count > 0) {
        geometry_set(low, high);
    }
    const int32_t slot = count > 0 ? LV_MIN((BLOCK_H - (count - 1) * SLOT_GAP) / count, HEADING_H + HEADING_GAP + KB_MAX_H) : 0;
    int32_t top = BLOCK_Y + (count > 0 ? (BLOCK_H - count * slot - (count - 1) * SLOT_GAP) / 2 : 0);
    for (int i = 0; i < HOST_PHOTON_MANUALS; i++, top += slot + SLOT_GAP) {
        keyboard_t *k = &cal.keyboards[i];
        k->manual = i < count ? order[count - 1 - i] : NULL;
        if (k->manual == NULL) {
            lv_obj_add_flag(k->keys, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(k->number, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(k->heading.label, LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        k->y = top + HEADING_H + HEADING_GAP;
        k->h = slot - HEADING_H - HEADING_GAP;
        lv_area_t first, last;
        key_area(k, k->manual->low, &first);
        key_area(k, k->manual->high, &last);
        lv_obj_set_pos(k->keys, first.x1, k->y);
        lv_obj_set_size(k->keys, last.x2 - first.x1 + 1, k->h);
        lv_obj_set_y(k->heading.label, top);
        lv_obj_set_y(k->number, k->y + (k->h - HEADING_H) / 2);
        snprintf(k->number_text, sizeof k->number_text, "%u", k->manual->manual);
        lv_label_set_text_static(k->number, k->number_text);
        lv_obj_remove_flag(k->keys, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(k->number, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(k->heading.label, LV_OBJ_FLAG_HIDDEN);
        lv_obj_invalidate(k->keys);
    }
}

// Takes the model's frame if it is a new one. Only the keys that changed are drawn again: one span per keyboard.
static void frame_take(void)
{
    host_model_calview(&s_next);
    if (cal.saved || s_next.frames == s_view.frames) {
        return;
    }
    if (!layout_same(&s_next, &s_view)) {
        s_view = s_next;
        layout();
    } else {
        for (int i = 0; i < HOST_PHOTON_MANUALS; i++) {
            keyboard_t *k = &cal.keyboards[i];
            if (k->manual == NULL) {
                continue;
            }
            const uint8_t *was = k->manual->status;
            const uint8_t *now = s_next.manuals[k->manual - s_view.manuals].status;
            lv_area_t span = {0}, a;
            bool changed = false;
            for (int note = k->manual->low; note <= k->manual->high; note++) {
                if (was[note] == now[note]) {
                    continue;
                }
                key_area(k, note, &a);
                span.x1 = changed ? LV_MIN(span.x1, a.x1) : a.x1;
                span.x2 = changed ? LV_MAX(span.x2, a.x2) : a.x2;
                changed = true;
            }
            if (changed) {
                span.y1 = k->y;
                span.y2 = k->y + k->h - 1;
                lv_obj_invalidate_area(k->keys, &span);
            }
        }
        s_view = s_next;
    }
    for (int i = 0; i < HOST_PHOTON_MANUALS; i++) {
        if (cal.keyboards[i].manual != NULL) {
            heading_update(&cal.keyboards[i]);
        }
    }
    problems_update();
}

// ---- Behaviour ---------------------------------------------------------------------------------------------------

// Every line this page sends. A refusal says so until the next line is taken.
static bool send(const char *line)
{
    const bool taken = bridge_photon_console_send(line);
    cal.note = taken ? NULL : NOT_SENT;
    return taken;
}

static void button_enable(lv_obj_t *button, bool on)
{
    if (on == lv_obj_has_state(button, LV_STATE_DISABLED)) {
        lv_obj_set_state(button, LV_STATE_DISABLED, !on);
        lv_obj_set_style_text_color(lv_obj_get_child(button, 0), lv_color_hex(on ? SHELL_C_TEXT : SHELL_C_DIM), 0);
    }
}

// PHOTON's view shows a board learning, so `cal save` has something to store. With none, or once saved, there is
// nothing to save, and its warning would be about nothing.
static bool calibrating(void)
{
    if (s_view.frames == 0 || s_view.waiting) {
        return false;
    }
    for (int m = 0; m < HOST_PHOTON_MANUALS; m++) {
        if (s_view.manuals[m].present) {
            return true;
        }
    }
    return false;
}

static void tick(lv_timer_t *timer)
{
    (void)timer;
    const uint32_t now = lv_tick_get();
    const bool open = bridge_photon_link_state() == BRIDGE_LINK_READY;
    if (!open) {
        // PHOTON has gone, its view with it, and what this page last said about either no longer holds.
        cal.viewing = false;
        cal.saved = false;
        cal.note = NULL;
    } else if (!cal.viewing && now - cal.tried_at >= SEND_RETRY_MS) {
        cal.tried_at = now;
        cal.viewing = send("cal view on");
    }
    frame_take();
    button_enable(cal.reset, open);
    button_enable(cal.save, open && !cal.saved && calibrating());

    const char *message = !open                          ? NOT_OPEN
                          : cal.note != NULL             ? cal.note
                          : cal.saved                    ? SAVED
                          : s_view.frames != 0 && s_view.waiting ? WAITING
                                                         : "";
    if (strcmp(lv_label_get_text(cal.message), message) != 0) {
        lv_label_set_text_static(cal.message, message);
    }
    const char *close = cal.learning ? "Cancel" : "Close";
    if (strcmp(lv_label_get_text(cal.close_label), close) != 0) {
        lv_label_set_text_static(cal.close_label, close);
    }
}

static void page_close(void)
{
    lv_timer_delete(cal.timer);
    lv_obj_delete_async(cal.page);
    cal.page = NULL;
}

static void reset_clicked(lv_event_t *e)
{
    (void)e;
    if (send("cal reset")) {
        cal.learning = true;
        cal.saved = false;
    }
}

static void confirm_close(void)
{
    lv_obj_delete_async(cal.confirm);
    cal.confirm = NULL;
}

static void confirm_cancelled(lv_event_t *e)
{
    (void)e;
    confirm_close();
}

static void confirm_saved(lv_event_t *e)
{
    (void)e;
    confirm_close();
    if (send("cal save")) {
        cal.saved = true;
        cal.learning = false;
    }
}

static void confirm_choice(lv_obj_t *panel, const char *text, uint32_t colour, lv_event_cb_t clicked, lv_align_t align, int32_t x)
{
    lv_obj_t *button = shell_button(panel, 270, 104, colour, clicked, LV_EVENT_CLICKED);
    lv_obj_set_style_radius(button, 8, 0);
    shell_button_text_centred(button, text, &lv_font_montserrat_28, SHELL_C_TEXT);
    lv_obj_align(button, align, x, -32);
}

// Saving writes every board's flash over the calibration it has, which nothing here can bring back. Hence the question.
static void save_clicked(lv_event_t *e)
{
    (void)e;
    cal.confirm = lv_obj_create(cal.page);
    lv_obj_remove_style_all(cal.confirm);
    lv_obj_set_size(cal.confirm, SHELL_W, SHELL_H);
    lv_obj_set_style_bg_color(cal.confirm, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(cal.confirm, LV_OPA_60, 0);
    lv_obj_add_flag(cal.confirm, LV_OBJ_FLAG_CLICKABLE);  // Taps outside the panel must not reach the page behind it.

    lv_obj_t *panel = lv_obj_create(cal.confirm);
    lv_obj_remove_style_all(panel);
    lv_obj_set_size(panel, CONFIRM_W, CONFIRM_H);
    lv_obj_center(panel);
    lv_obj_set_style_bg_color(panel, lv_color_hex(SHELL_C_PANEL), 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(panel, 12, 0);
    lv_obj_remove_flag(panel, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *question = lv_label_create(panel);
    lv_label_set_text_static(question, "Save calibration?");
    lv_obj_set_style_text_font(question, &lv_font_montserrat_48, 0);
    lv_obj_set_style_text_color(question, lv_color_hex(SHELL_C_TEXT), 0);
    lv_obj_align(question, LV_ALIGN_TOP_MID, 0, 40);

    lv_obj_t *warning = lv_label_create(panel);
    lv_label_set_text_static(warning, "This overwrites the calibration saved on every board. The one there now cannot be brought back.");
    lv_label_set_long_mode(warning, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_width(warning, CONFIRM_W - 2 * CONFIRM_TEXT_X);
    lv_obj_set_style_text_font(warning, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(warning, lv_color_hex(SHELL_C_TEXT), 0);
    lv_obj_set_style_text_align(warning, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(warning, CONFIRM_TEXT_X, 124);

    confirm_choice(panel, "Cancel", SHELL_C_BTN, confirm_cancelled, LV_ALIGN_BOTTOM_LEFT, 40);
    confirm_choice(panel, "Save", SHELL_C_RED, confirm_saved, LV_ALIGN_BOTTOM_RIGHT, -40);
}

// Close, or after a Reset, Cancel: the boards are learning, and restarting PHOTON is the only way to stop them without saving.
static void close_clicked(lv_event_t *e)
{
    (void)e;
    (void)send("cal view off");  // Refused only with the console gone, and the view with it, or its queue full.
    if (cal.learning && !host_photon_power_cycle()) {
        cal.learning = false;
        cal.note = POWER_YOURSELF;
        return;
    }
    page_close();
}

static lv_obj_t *button_make(int32_t x, const char *text, lv_event_cb_t clicked)
{
    lv_obj_t *button = shell_button(cal.page, BUTTON_W, BUTTON_H, SHELL_C_BTN, clicked, LV_EVENT_CLICKED);
    lv_obj_set_pos(button, x, BUTTON_Y);
    lv_obj_set_style_radius(button, 8, 0);
    lv_obj_set_style_recolor_opa(button, LV_OPA_TRANSP, LV_STATE_DISABLED);  // The theme's would lighten it: only the text dims.
    shell_button_text_centred(button, text, &lv_font_montserrat_28, SHELL_C_TEXT);
    return button;
}

void host_cal_page_open(void)
{
    if (cal.page != NULL) {
        return;
    }
    memset(&cal, 0, sizeof cal);
    memset(&s_view, 0, sizeof s_view);
    host_model_calview(&s_next);
    s_view.frames = s_next.frames;  // A frame from before the page opened may be stale, so only a newer one shows.
    host_ui_trace_off();

    cal.page = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(cal.page);
    lv_obj_set_size(cal.page, SHELL_W, SHELL_H);
    lv_obj_set_style_bg_color(cal.page, lv_color_hex(SHELL_C_BG), 0);
    lv_obj_set_style_bg_opa(cal.page, LV_OPA_COVER, 0);
    lv_obj_remove_flag(cal.page, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(cal.page, LV_OBJ_FLAG_CLICKABLE);  // Taps must not reach the page behind it.

    lv_obj_t *title = label_make(PAD, TITLE_Y, SHELL_W - 2 * PAD, &lv_font_montserrat_48, SHELL_C_TEXT);
    lv_label_set_text_static(title, "Calibration");
    lv_obj_t *line = label_make(PAD, LINE_Y, SHELL_W - 2 * PAD, &lv_font_montserrat_28, SHELL_C_TEXT);
    lv_label_set_text_static(line, "Press each key slowly until it plucks, then let it up. Coupler off.");

    for (int i = 0; i < HOST_PHOTON_MANUALS; i++) {
        keyboard_t *k = &cal.keyboards[i];
        text_make(&k->heading, KB_LEFT, BLOCK_Y, KB_AREA_W, SHELL_C_TEXT);
        k->number = label_make(PAD, BLOCK_Y, GUTTER - 4, &lv_font_montserrat_28, SHELL_C_DIM);
        k->keys = lv_obj_create(cal.page);
        lv_obj_remove_style_all(k->keys);
        lv_obj_remove_flag(k->keys, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(k->keys, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(k->keys, keys_draw, LV_EVENT_DRAW_MAIN, k);
        lv_obj_add_flag(k->keys, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(k->number, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(k->heading.label, LV_OBJ_FLAG_HIDDEN);
    }
    for (int i = 0; i < 3; i++) {
        text_make(&cal.problems[i], PAD, PROBLEM_Y + i * PROBLEM_PITCH, SHELL_W - 2 * PAD, SHELL_C_TEXT);
    }
    cal.message = label_make(PAD, MESSAGE_Y, SHELL_W - 2 * PAD, &lv_font_montserrat_28, SHELL_C_ACCENT);
    lv_label_set_text_static(cal.message, "");

    cal.reset = button_make(PAD, "Reset", reset_clicked);
    cal.save = button_make(PAD + BUTTON_W + PAD, "Save", save_clicked);
    cal.close_label = lv_obj_get_child(button_make(SHELL_W - PAD - BUTTON_W, "Close", close_clicked), 0);

    cal.viewing = send("cal view on");
    cal.tried_at = lv_tick_get();
    cal.timer = lv_timer_create(tick, TICK_MS, NULL);
    lv_timer_ready(cal.timer);
}
