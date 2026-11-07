#include "shell.h"

#include <stdio.h>
#include <time.h>

#include "app.h"
#include "tab5_board.h"

#define HOME_HOLD_MS 1000

// Set by this component's CMakeLists.txt when the image has no launcher to go home to.
#ifdef SHELL_HOME_POWERS_OFF
#define HOME_TEXT "Power off"
#else
#define HOME_TEXT "Home"
#endif

// Pack voltage at rest against charge: a typical Li-ion cell's curve, doubled for the 2S pack, with 6.6 V, where board_power_low() starts,
// as empty. Not measured on this pack. Guessed resistance turns the voltage under load back into one at rest.
typedef struct {
    float volts;
    int percent;
} charge_point_t;
static const charge_point_t CHARGE_CURVE[] = {
    {6.60f, 0},  {7.38f, 10}, {7.46f, 20}, {7.54f, 30}, {7.60f, 40},  {7.68f, 50},
    {7.74f, 60}, {7.90f, 70}, {8.04f, 80}, {8.20f, 90}, {8.40f, 100},
};
#define CHARGE_POINTS (sizeof CHARGE_CURVE / sizeof CHARGE_CURVE[0])
#define PACK_OHMS 0.15f
#define REST_SMOOTHING 0.1f  // Per reading, so a burst of load does not move the number.

typedef struct {
    lv_obj_t *clock;
    lv_obj_t *battery;
    bool have_rest;
    float rest_v;
} status_t;

static shell_power_watch_t s_power_watch;

void shell_power_watch(shell_power_watch_t watch)
{
    s_power_watch = watch;
}

static int charge_guess(float rest_v)
{
    if (rest_v <= CHARGE_CURVE[0].volts) {
        return 0;
    }
    for (size_t i = 1; i < CHARGE_POINTS; i++) {
        const charge_point_t *low = &CHARGE_CURVE[i - 1], *high = &CHARGE_CURVE[i];
        if (rest_v < high->volts) {
            return low->percent + (int)((rest_v - low->volts) * (float)(high->percent - low->percent) / (high->volts - low->volts));
        }
    }
    return 100;
}

static const char *battery_icon(int percent)
{
    return percent >= 85   ? LV_SYMBOL_BATTERY_FULL
           : percent >= 60 ? LV_SYMBOL_BATTERY_3
           : percent >= 35 ? LV_SYMBOL_BATTERY_2
           : percent >= 15 ? LV_SYMBOL_BATTERY_1
                           : LV_SYMBOL_BATTERY_EMPTY;
}

void shell_screen_prepare(lv_obj_t *screen)
{
    lv_obj_remove_style_all(screen);
    lv_obj_set_style_bg_color(screen, lv_color_hex(SHELL_C_BG), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(screen, lv_color_hex(SHELL_C_TEXT), 0);
    lv_obj_clear_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
}

lv_obj_t *shell_button(lv_obj_t *parent, int32_t w, int32_t h, uint32_t colour, lv_event_cb_t cb, lv_event_code_t code)
{
    lv_obj_t *button = lv_button_create(parent);
    lv_obj_set_size(button, w, h);
    lv_obj_set_style_bg_color(button, lv_color_hex(colour), 0);
    lv_obj_set_style_bg_color(button, lv_color_hex(SHELL_C_BTN_PR), LV_STATE_PRESSED);
    lv_obj_set_style_shadow_width(button, 0, 0);
    lv_obj_set_style_pad_all(button, 0, 0);
    lv_obj_set_flex_flow(button, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(button, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_add_event_cb(button, cb, code, NULL);
    return button;
}

lv_obj_t *shell_button_text(lv_obj_t *button, const char *text, const lv_font_t *font, uint32_t colour)
{
    lv_obj_t *label = lv_label_create(button);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(colour), 0);
    return label;
}

lv_obj_t *shell_button_text_centred(lv_obj_t *button, const char *text, const lv_font_t *font, uint32_t colour)
{
    lv_obj_set_layout(button, LV_LAYOUT_NONE);
    lv_obj_t *label = shell_button_text(button, text, font, colour);
    lv_obj_center(label);
    return label;
}

static void status_refresh(lv_timer_t *timer)
{
    status_t *s = lv_timer_get_user_data(timer);
    char text[32];

    const time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    if (tm_now.tm_year + 1900 >= 2025) {
        snprintf(text, sizeof text, "%02d:%02d", tm_now.tm_hour, tm_now.tm_min);
    } else {
        snprintf(text, sizeof text, "--:--");  // The RTC lost its backup and nothing has set it.
    }
    lv_label_set_text(s->clock, text);

    board_power_t power;
    if (board_power_read(&power) == ESP_OK) {
        const float rest = power.bus_v + power.current_a * PACK_OHMS;  // Current is positive when discharging.
        s->rest_v = s->have_rest ? s->rest_v + REST_SMOOTHING * (rest - s->rest_v) : rest;
        s->have_rest = true;
        const int percent = charge_guess(s->rest_v);
        // To the nearest 10, with a ~, because that is all a voltage can say.
        snprintf(text, sizeof text, "%s%s ~%d%%", power.charging ? LV_SYMBOL_CHARGE " " : "", battery_icon(percent), (percent + 5) / 10 * 10);
        if (s_power_watch != NULL) {
            s_power_watch(power.bus_v, power.current_a, power.power_w);
        }
    } else {
        snprintf(text, sizeof text, "--");
    }
    lv_label_set_text(s->battery, text);
}

// Timed here rather than with LVGL's long-press, whose threshold is one setting shared by every widget
// and would change a keyboard's key repeat along with it.
static void home_event(lv_event_t *e)
{
    static uint32_t pressed_at;
    const lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED) {
        pressed_at = lv_tick_get();
    } else if (code == LV_EVENT_PRESSING && lv_tick_elaps(pressed_at) >= HOME_HOLD_MS) {
#ifdef SHELL_HOME_POWERS_OFF
        shell_power_off_ask();  // Called again on each poll while the finger stays down; it opens only once.
#else
        app_switch(APP_LAUNCHER);
#endif
    }
}

lv_obj_t *shell_status_create(lv_obj_t *parent, bool with_home)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 32, 0);
    lv_obj_set_style_text_font(row, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(row, lv_color_hex(SHELL_C_DIM), 0);

    status_t *s = lv_malloc(sizeof *s);
    s->have_rest = false;
    s->battery = lv_label_create(row);
    s->clock = lv_label_create(row);
    lv_obj_set_style_text_color(s->clock, lv_color_hex(SHELL_C_TEXT), 0);

    if (with_home) {
        lv_obj_t *home = shell_button(row, 150, 76, SHELL_C_BTN, home_event, LV_EVENT_ALL);
        shell_button_text(home, HOME_TEXT, &lv_font_montserrat_28, SHELL_C_TEXT);
        shell_button_text(home, "(hold)", &lv_font_montserrat_28, SHELL_C_DIM);
    }

    lv_timer_t *timer = lv_timer_create(status_refresh, 1000, s);
    status_refresh(timer);
    return row;
}

void shell_placeholder(lv_obj_t *screen, const char *title, const char *line)
{
    shell_screen_prepare(screen);
    lv_obj_t *head = lv_label_create(screen);
    lv_label_set_text(head, title);
    lv_obj_set_style_text_font(head, &lv_font_montserrat_48, 0);
    lv_obj_align(head, LV_ALIGN_TOP_LEFT, 40, 28);

    lv_obj_t *status = shell_status_create(screen, true);
    lv_obj_align(status, LV_ALIGN_TOP_RIGHT, -32, 24);

    lv_obj_t *body = lv_label_create(screen);
    lv_label_set_text(body, line);
    lv_obj_set_style_text_font(body, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(body, lv_color_hex(SHELL_C_DIM), 0);
    lv_obj_align(body, LV_ALIGN_CENTER, 0, 0);
}
