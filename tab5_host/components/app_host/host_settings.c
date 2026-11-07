// The Settings panel: which port PHOTON is on and whether Bluetooth is on, both saved. Changing the port or turning
// Bluetooth off reopens the app; turning Bluetooth on starts it at once. Calibrate leaves it for the calibration page.
#include "host_api.h"
#include "shell.h"

#define PANEL_W 720
#define PANEL_H 500
#define ROW_LABEL_X 48
#define CHOICE_X 330
#define CHOICE_W 170
#define CHOICE_H 70
#define CHOICE_GAP 16
#define PORT_ROW_Y 130
#define PORT_NOTE_Y (PORT_ROW_Y + CHOICE_H + 10)
#define BLE_ROW_Y 270
#define SWITCH_W 110  // As the page's Trace switch.
#define SWITCH_H 60

static lv_obj_t *s_backdrop;  // Holds the panel. NULL while closed.

static void done_clicked(lv_event_t *e)
{
    (void)e;
    lv_obj_delete_async(s_backdrop);
    s_backdrop = NULL;
}

static void calibrate_clicked(lv_event_t *e)
{
    done_clicked(e);
    host_cal_page_open();
}

static void usb_c_clicked(lv_event_t *e)
{
    (void)e;
    host_photon_port_switch(BRIDGE_PHOTON_PORT_USB_C);
}

static void usb_a_clicked(lv_event_t *e)
{
    (void)e;
    host_photon_port_switch(BRIDGE_PHOTON_PORT_USB_A);
}

static void ble_changed(lv_event_t *e)
{
    lv_obj_t *const sw = lv_event_get_target_obj(e);
    const bool on = lv_obj_has_state(sw, LV_STATE_CHECKED);
    if (!host_ble_set(on)) {
        lv_obj_set_state(sw, LV_STATE_CHECKED, !on);  // Not saved, so show what is still in force.
    }
}

static void row_label(lv_obj_t *panel, const char *text, int32_t row_y)
{
    const lv_font_t *const font = &lv_font_montserrat_28;
    lv_obj_t *label = lv_label_create(panel);
    lv_label_set_text_static(label, text);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(SHELL_C_TEXT), 0);
    lv_obj_set_pos(label, ROW_LABEL_X, row_y + (CHOICE_H - lv_font_get_line_height(font)) / 2);
}

// The port in force is filled, and tapping it does nothing.
static void port_choice(lv_obj_t *panel, const char *text, bridge_photon_port_t port, lv_event_cb_t clicked, int32_t x)
{
    const bool chosen = host_photon_port() == port;
    lv_obj_t *button = shell_button(panel, CHOICE_W, CHOICE_H, chosen ? SHELL_C_ACCENT : SHELL_C_BTN, clicked, LV_EVENT_CLICKED);
    lv_obj_set_pos(button, x, PORT_ROW_Y);
    shell_button_text_centred(button, text, &lv_font_montserrat_28, chosen ? SHELL_C_BG : SHELL_C_TEXT);
}

void host_settings_open(void)
{
    if (s_backdrop != NULL) {
        return;
    }
    s_backdrop = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_backdrop);
    lv_obj_set_size(s_backdrop, SHELL_W, SHELL_H);
    lv_obj_set_style_bg_color(s_backdrop, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_backdrop, LV_OPA_60, 0);
    lv_obj_add_flag(s_backdrop, LV_OBJ_FLAG_CLICKABLE);  // Taps outside the panel must not reach the page behind it.

    lv_obj_t *panel = lv_obj_create(s_backdrop);
    lv_obj_remove_style_all(panel);
    lv_obj_set_size(panel, PANEL_W, PANEL_H);
    lv_obj_center(panel);
    lv_obj_set_style_bg_color(panel, lv_color_hex(SHELL_C_PANEL), 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(panel, 12, 0);
    lv_obj_remove_flag(panel, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(panel);
    lv_label_set_text_static(title, "Settings");
    lv_obj_set_style_text_font(title, &lv_font_montserrat_48, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(SHELL_C_TEXT), 0);
    lv_obj_set_pos(title, ROW_LABEL_X, 36);

    row_label(panel, "PHOTON on", PORT_ROW_Y);
    port_choice(panel, "USB-C", BRIDGE_PHOTON_PORT_USB_C, usb_c_clicked, CHOICE_X);
    port_choice(panel, "USB-A", BRIDGE_PHOTON_PORT_USB_A, usb_a_clicked, CHOICE_X + CHOICE_W + CHOICE_GAP);
    // Its 5 V only comes in, through diodes, so PHOTON on USB-C needs power from somewhere else. See bridge_photon_port_t.
    lv_obj_t *note = lv_label_create(panel);
    lv_label_set_text_static(note, "USB-C has no 5 V output for PHOTON.");
    lv_obj_set_style_text_font(note, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(note, lv_color_hex(SHELL_C_DIM), 0);
    lv_obj_set_pos(note, ROW_LABEL_X, PORT_NOTE_Y);

    row_label(panel, "Bluetooth", BLE_ROW_Y);
    lv_obj_t *ble = lv_switch_create(panel);
    lv_obj_set_pos(ble, CHOICE_X, BLE_ROW_Y + (CHOICE_H - SWITCH_H) / 2);
    lv_obj_set_size(ble, SWITCH_W, SWITCH_H);
    lv_obj_set_style_bg_color(ble, lv_color_hex(SHELL_C_BTN_PR), LV_PART_MAIN);
    lv_obj_set_style_bg_color(ble, lv_color_hex(SHELL_C_ACCENT), LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_set_style_bg_color(ble, lv_color_hex(SHELL_C_TEXT), LV_PART_KNOB);
    lv_obj_set_state(ble, LV_STATE_CHECKED, host_ble_on());
    lv_obj_add_event_cb(ble, ble_changed, LV_EVENT_VALUE_CHANGED, NULL);

    lv_obj_t *calibrate = shell_button(panel, 200, 80, SHELL_C_BTN, calibrate_clicked, LV_EVENT_CLICKED);
    lv_obj_set_style_radius(calibrate, 8, 0);
    shell_button_text_centred(calibrate, "Calibrate", &lv_font_montserrat_28, SHELL_C_TEXT);
    lv_obj_align(calibrate, LV_ALIGN_BOTTOM_LEFT, 40, -32);

    lv_obj_t *done = shell_button(panel, 200, 80, SHELL_C_BTN, done_clicked, LV_EVENT_CLICKED);
    lv_obj_set_style_radius(done, 8, 0);
    shell_button_text_centred(done, "Done", &lv_font_montserrat_28, SHELL_C_TEXT);
    lv_obj_align(done, LV_ALIGN_BOTTOM_RIGHT, -40, -32);
}
