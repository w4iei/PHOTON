// The power-off question. The power button never reaches the firmware: its double-click cuts the rails with no notice,
// so an app could not release its notes first. This is the way to power off that lets it. Kept apart from shell.c,
// which needs nothing from the board but a battery reading.
#include "shell.h"

#include "app.h"

static lv_obj_t *s_confirm;

static void cancelled(lv_event_t *e)
{
    (void)e;
    lv_obj_delete_async(s_confirm);
    s_confirm = NULL;
}

static void confirmed(lv_event_t *e)
{
    (void)e;
    app_power_off();
}

static void add_choice(lv_obj_t *panel, const char *text, uint32_t colour, lv_event_cb_t clicked, lv_align_t align, int32_t x)
{
    lv_obj_t *button = shell_button(panel, 270, 104, colour, clicked, LV_EVENT_CLICKED);
    lv_obj_set_style_radius(button, 8, 0);
    shell_button_text_centred(button, text, &lv_font_montserrat_28, SHELL_C_TEXT);
    lv_obj_align(button, align, x, -32);
}

void shell_power_off_ask(void)
{
    if (s_confirm != NULL) {
        return;
    }
    s_confirm = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_confirm);
    lv_obj_set_size(s_confirm, SHELL_W, SHELL_H);
    lv_obj_set_style_bg_color(s_confirm, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_confirm, LV_OPA_60, 0);
    lv_obj_add_flag(s_confirm, LV_OBJ_FLAG_CLICKABLE);  // Taps outside the panel must not reach the page behind it.

    lv_obj_t *panel = lv_obj_create(s_confirm);
    lv_obj_remove_style_all(panel);
    lv_obj_set_size(panel, 640, 300);
    lv_obj_center(panel);
    lv_obj_set_style_bg_color(panel, lv_color_hex(SHELL_C_PANEL), 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(panel, 12, 0);

    lv_obj_t *question = lv_label_create(panel);
    lv_label_set_text(question, "Power off?");
    lv_obj_set_style_text_font(question, &lv_font_montserrat_48, 0);
    lv_obj_set_style_text_color(question, lv_color_hex(SHELL_C_TEXT), 0);
    lv_obj_align(question, LV_ALIGN_TOP_MID, 0, 48);

    add_choice(panel, "Cancel", SHELL_C_BTN, cancelled, LV_ALIGN_BOTTOM_LEFT, 40);
    add_choice(panel, "Power off", SHELL_C_RED, confirmed, LV_ALIGN_BOTTOM_RIGHT, -40);
}
