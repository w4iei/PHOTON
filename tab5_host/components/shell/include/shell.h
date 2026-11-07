// What every app shares on screen. Deliberately small: a palette, one button style, the power-off question and one
// status widget, which an app places in its own top bar. Holding its Home button for a second closes the app. In an
// image with no launcher the same button reads Power off, and holding it asks to power off.
#pragma once

#include "lvgl.h"

#define SHELL_W 1280
#define SHELL_H 720

// Palette shared with the RP2350 UIs: dark, high contrast, one warm accent.
#define SHELL_C_BG 0x101316
#define SHELL_C_PANEL 0x1A1F25
#define SHELL_C_BTN 0x262C34
#define SHELL_C_BTN_PR 0x3A434E
#define SHELL_C_TEXT 0xECEAE6
#define SHELL_C_DIM 0x8B929A
#define SHELL_C_ACCENT 0xE3A63C
#define SHELL_C_RED 0xD9463B

// Clear `screen` to the shared background with no theme padding or scrolling.
void shell_screen_prepare(lv_obj_t *screen);

// The button every page uses: `colour` at rest, SHELL_C_BTN_PR while pressed, no shadow or padding, and what it holds
// centred in a column. `cb` gets the events of type `code`; LV_EVENT_ALL for a button that times its own presses.
lv_obj_t *shell_button(lv_obj_t *parent, int32_t w, int32_t h, uint32_t colour, lv_event_cb_t cb, lv_event_code_t code);
// One line of text in a shell_button(), below any added before it.
lv_obj_t *shell_button_text(lv_obj_t *button, const char *text, const lv_font_t *font, uint32_t colour);
// The only text in a shell_button(), centred by alignment rather than by the column. LVGL rounds the two differently,
// so text of odd width sits one pixel further right than shell_button_text() puts it. The launcher and the power-off
// panel use this one.
lv_obj_t *shell_button_text_centred(lv_obj_t *button, const char *text, const lv_font_t *font, uint32_t colour);

// "Power off?" over the whole screen, with Cancel and Power off. Confirming closes the app the way Home does, so it
// can release what it holds, then powers off (app_power_off()). A second call while it is up does nothing.
void shell_power_off_ask(void);

// A row holding the clock, a battery icon with a guess at its charge and, unless `with_home` is false, a Home button.
// Refreshes itself once a second. Place and align it like any other object.
lv_obj_t *shell_status_create(lv_obj_t *parent, bool with_home);

// Called with each battery reading, about once a second on the LVGL task. Current and power are positive when discharging.
typedef void (*shell_power_watch_t)(float volts, float amps, float watts);
void shell_power_watch(shell_power_watch_t watch);

// A full-screen "this app is not built yet" page, used by placeholders.
void shell_placeholder(lv_obj_t *screen, const char *title, const char *line);
