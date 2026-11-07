// Panel detection, MIPI-DSI, LVGL and touch.
//
// LVGL mode: partial rendering into a screen-sized PSRAM buffer, rotated by the PPA, copied into a single
// PSRAM framebuffer by DMA2D. esp_lvgl_port's other DSI path, avoid_tearing, flips framebuffers directly and
// passes full-screen coordinates to draw_bitmap, so it cannot work with rotation; a landscape UI on this
// portrait panel rules it out. The cost is that an update can tear, because the copy is not synchronised with
// the scan: a line of the old picture beside the new along the panel's scan direction. The screen-sized buffer
// keeps that as small as this mode allows, since one update lands as one copy rather than as many strips.
//
// Touch: my own LVGL read callback, not lvgl_port_add_touch(), whose reads are wrapped in ESP_ERROR_CHECK, so
// one failed read on the shared bus would abort. LVGL's read timer runs every 10 ms and GPIO23's falling edge
// wakes the LVGL task for an immediate read, through the port's own event path, which reads any pointer indev.
// See touch_read_cb() for why that does not mean an I2C transfer every 10 ms.
#include <stdlib.h>
#include <string.h>

#include "board_priv.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_err.h"
#include "esp_lcd_ili9881c.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_lcd_panel_commands.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_st7121.h"
#include "esp_lcd_st7123.h"
#include "esp_lcd_touch_gt911.h"
#include "esp_lcd_touch_st7123.h"
#include "esp_ldo_regulator.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "panel_init_tables.h"
#include "tab5_board.h"

static const char *TAG = "display";

#define PANEL_W 720
#define PANEL_H 1280
#define DSI_LANES 2
#define DSI_PHY_LDO_CHANNEL 3
#define DSI_PHY_LDO_MV 2500

#define BACKLIGHT_GPIO GPIO_NUM_22
#define BACKLIGHT_TIMER LEDC_TIMER_0
#define BACKLIGHT_CHANNEL LEDC_CHANNEL_1
#define BACKLIGHT_HZ 5000
#define BACKLIGHT_MAX_DUTY 4095  // 12 bits.

#define TOUCH_INT_GPIO GPIO_NUM_23
#define TOUCH_ST_ADDR 0x55
#define TOUCH_GT911_ADDR 0x14
#define TOUCH_POLL_ST_MS 10
#define TOUCH_POLL_GT911_MS 33  // GT911's own driver reads "no fingers" between its reports.
// With no report for this long, read anyway: covers a lift with no final report, and a dead INT line.
#define TOUCH_SAFETY_READ_US 100000
// M5's firmware and this driver's default are 100 kHz, where one report takes 7.6 ms with LVGL stalled. M5GFX runs
// these panels at 400 kHz, which takes 1.9 ms. Back to 100000 here if touch reads start failing.
#define TOUCH_ST_SPEED_HZ 400000
// M5GFX: an ST71xx controller reset mid-scan takes tens of ms to answer, and may answer other values first.
#define DETECT_TRIES 60
#define DETECT_TRY_MS 10

// Every revision runs at what M5's published firmware runs it at. For ST7121 that is confirmed against this
// unit's factory flash image (app 639d9cc, booting this panel): bus config 2 lanes, 965 Mb/s, and DPI 70 MHz,
// HS 2/40/40, VS 20/24/200. M5GFX's alternatives are 900 Mb/s for ST7121, and 1040 Mb/s with an 80 MHz DPI
// clock for ST7123. Neither is needed for bandwidth: RGB565 at 70 MHz is 560 Mb/s per lane, and 965 leaves room.
// ST7123 and ILI9881C are M5's values too, but no such panel has been run with this code.
typedef struct {
    const char *name;
    uint32_t lane_mbps;
    uint32_t dpi_mhz;
    uint32_t hsync_pulse;
    uint32_t hsync_back;
    uint32_t hsync_front;
    uint32_t vsync_pulse;
    uint32_t vsync_back;
    uint32_t vsync_front;
} panel_mode_t;

static const panel_mode_t PANEL_MODES[] = {
    [BOARD_PANEL_ILI9881C] = {"ILI9881C", 730, 60, 40, 140, 40, 4, 20, 20},
    [BOARD_PANEL_ST7123] = {"ST7123", 965, 70, 2, 40, 40, 2, 8, 220},
    [BOARD_PANEL_ST7121] = {"ST7121", 965, 70, 2, 40, 40, 20, 24, 200},
};

static board_panel_t s_panel = BOARD_PANEL_UNKNOWN;
static int s_touch_fw = -1;
static lv_display_t *s_disp;
static esp_lcd_touch_handle_t s_touch;
static bool s_touch_failed;
static bool s_touch_int_gated;
static int64_t s_touch_read_us;
static int s_touch_panel_x;
static int s_touch_panel_y;
static bool s_touch_down;
static bool s_flipped;

static board_touch_point_t s_points[BOARD_TOUCH_MAX_POINTS];
static uint8_t s_point_count;
static portMUX_TYPE s_points_mux = portMUX_INITIALIZER_UNLOCKED;

// M5 starts at 100. The owner's choice, just above where brightness is reported to go flat (35-40 % duty on
// this exact panel). Backlight is the largest saving firmware has: about 0.75-0.9 W against 100 %, estimated
// from the schematic's sense resistor, not measured.
static uint8_t s_backlight_percent = 45;
static bool s_first_frame_shown;
static bool s_ui_built;
static volatile bool s_restarting;
static esp_lcd_panel_io_handle_t s_panel_io;

// ---- Panel detection --------------------------------------------------------------------------

// M5GFX's order: read the ST controller's firmware version register, else look for a GT911 by its ack only,
// because reading a GT911 here would move its internal pointer.
static board_panel_t detect_panel(void)
{
    i2c_master_dev_handle_t st = board_i2c_add(TOUCH_ST_ADDR, 100000);
    if (st == NULL) {
        return BOARD_PANEL_UNKNOWN;
    }
    const uint8_t fw_reg[2] = {0, 0};
    board_panel_t found = BOARD_PANEL_UNKNOWN;
    bool st_answered = false;
    for (int i = 0; i < DETECT_TRIES && found == BOARD_PANEL_UNKNOWN; i++) {
        uint8_t fw = 0;
        if (i2c_master_transmit_receive(st, fw_reg, sizeof fw_reg, &fw, 1, BOARD_I2C_TIMEOUT_MS) == ESP_OK) {
            st_answered = true;
            s_touch_fw = fw;
            if (fw == 1) {
                found = BOARD_PANEL_ST7121;
            } else if (fw == 3) {
                found = BOARD_PANEL_ST7123;
            }
        } else if (i2c_master_probe(board_i2c(), TOUCH_GT911_ADDR, BOARD_I2C_TIMEOUT_MS) == ESP_OK) {
            found = BOARD_PANEL_ILI9881C;
        }
        if (found == BOARD_PANEL_UNKNOWN) {
            vTaskDelay(pdMS_TO_TICKS(DETECT_TRY_MS));
        }
    }
    i2c_master_bus_rm_device(st);
    if (found == BOARD_PANEL_UNKNOWN && st_answered) {
        // M5's demo does the same: an ST controller with a version nobody has listed.
        ESP_LOGW(TAG, "unknown ST touch firmware %d, driving as ST7123", s_touch_fw);
        found = BOARD_PANEL_ST7123;
    }
    return found;
}

// ---- Backlight --------------------------------------------------------------------------------

static esp_err_t backlight_init(void)
{
    const ledc_timer_config_t timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_12_BIT,
        .timer_num = BACKLIGHT_TIMER,
        .freq_hz = BACKLIGHT_HZ,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    esp_err_t err = ledc_timer_config(&timer);
    if (err != ESP_OK) {
        return err;
    }
    const ledc_channel_config_t channel = {
        .gpio_num = BACKLIGHT_GPIO,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = BACKLIGHT_CHANNEL,
        .timer_sel = BACKLIGHT_TIMER,
        .duty = 0,
    };
    return ledc_channel_config(&channel);
}

static void backlight_apply(uint8_t percent)
{
    const uint32_t duty = s_restarting ? 0 : BACKLIGHT_MAX_DUTY * percent / 100;
    ledc_set_duty(LEDC_LOW_SPEED_MODE, BACKLIGHT_CHANNEL, duty);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, BACKLIGHT_CHANNEL);
}

void board_backlight_set(uint8_t percent)
{
    s_backlight_percent = percent > 100 ? 100 : percent;
    if (s_first_frame_shown) {
        backlight_apply(s_backlight_percent);
    }
}

// Waits for the first refresh after the app has built its UI, so the panel never lights on LVGL's empty
// default screen.
static void on_refresh_ready(lv_event_t *e)
{
    (void)e;
    if (s_ui_built && !s_first_frame_shown) {
        s_first_frame_shown = true;
        backlight_apply(s_backlight_percent);
        ESP_LOGI(TAG, "first frame, backlight on at %lld ms", (long long)(esp_timer_get_time() / 1000));
    }
}

bool board_display_prepare_restart(void)
{
    if (s_panel_io == NULL) {
        return false;
    }
    s_restarting = true;  // A slider or first-frame event from here on cannot relight it.
    backlight_apply(0);
    // Command mode runs alongside the video stream, and nothing here touches LVGL, so no lock is needed. That
    // also means this cannot wait on a task that is stuck holding one.
    esp_lcd_panel_io_tx_param(s_panel_io, LCD_CMD_DISPOFF, NULL, 0);
    esp_lcd_panel_io_tx_param(s_panel_io, LCD_CMD_SLPIN, NULL, 0);
    return true;
}

// ---- Panel ------------------------------------------------------------------------------------

static esp_err_t panel_create(const panel_mode_t *mode, esp_lcd_dsi_bus_handle_t bus, esp_lcd_panel_io_handle_t io,
                              esp_lcd_panel_handle_t *panel)
{
    const esp_lcd_dpi_panel_config_t dpi = {
        .virtual_channel = 0,
        .dpi_clk_src = MIPI_DSI_DPI_CLK_SRC_DEFAULT,
        .dpi_clock_freq_mhz = mode->dpi_mhz,
        .pixel_format = LCD_COLOR_PIXEL_FORMAT_RGB565,
        .num_fbs = 1,
        .video_timing = {
            .h_size = PANEL_W,
            .v_size = PANEL_H,
            .hsync_pulse_width = mode->hsync_pulse,
            .hsync_back_porch = mode->hsync_back,
            .hsync_front_porch = mode->hsync_front,
            .vsync_pulse_width = mode->vsync_pulse,
            .vsync_back_porch = mode->vsync_back,
            .vsync_front_porch = mode->vsync_front,
        },
        .flags.use_dma2d = true,
    };
    // bits_per_pixel differs from the 16-bit DPI format on ST712x on purpose: it is what M5 passes, and the
    // factory image runs this panel with it.
    esp_lcd_panel_dev_config_t dev = {
        .reset_gpio_num = -1,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .data_endian = LCD_RGB_DATA_ENDIAN_LITTLE,
        .bits_per_pixel = 24,
    };

    switch (s_panel) {
    case BOARD_PANEL_ST7121: {
        st7121_vendor_config_t vendor = {
            .mipi_config = {.dsi_bus = bus, .dpi_config = &dpi},
        };
        dev.vendor_config = &vendor;
        return esp_lcd_new_panel_st7121(io, &dev, panel);
    }
    case BOARD_PANEL_ST7123: {
        st7123_vendor_config_t vendor = {
            .init_cmds = st7123_vendor_specific_init_default,
            .init_cmds_size = sizeof st7123_vendor_specific_init_default / sizeof st7123_vendor_specific_init_default[0],
            .mipi_config = {.dsi_bus = bus, .dpi_config = &dpi},
        };
        dev.vendor_config = &vendor;
        return esp_lcd_new_panel_st7123(io, &dev, panel);
    }
    case BOARD_PANEL_ILI9881C: {
        ili9881c_vendor_config_t vendor = {
            .init_cmds = tab5_lcd_ili9881c_specific_init_code_default,
            .init_cmds_size = sizeof tab5_lcd_ili9881c_specific_init_code_default /
                              sizeof tab5_lcd_ili9881c_specific_init_code_default[0],
            .mipi_config = {.dsi_bus = bus, .dpi_config = &dpi, .lane_num = DSI_LANES},
        };
        dev.vendor_config = &vendor;
        dev.bits_per_pixel = 16;
        return esp_lcd_new_panel_ili9881c(io, &dev, panel);
    }
    default:
        return ESP_ERR_NOT_SUPPORTED;
    }
}

// ---- Touch ------------------------------------------------------------------------------------

// Espressif's esp_lcd_touch_st7123 driver reports fingers only while the controller's "with coord" bit is set, and
// "no fingers" otherwise. So the controller is read only while INT, pulled up by R92 and falling with each report,
// is low, or after TOUCH_SAFETY_READ_US without a read. The 10 ms poll then costs a GPIO read and no bus traffic.
static void touch_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    const int64_t now = esp_timer_get_time();
    if (!s_touch_int_gated || gpio_get_level(TOUCH_INT_GPIO) == 0 || now - s_touch_read_us >= TOUCH_SAFETY_READ_US) {
        s_touch_read_us = now;
        esp_lcd_touch_point_data_t touch[BOARD_TOUCH_MAX_POINTS];
        uint8_t count = 0;

        const esp_err_t err = esp_lcd_touch_read_data(s_touch);
        BOARD_LOG_TRANSITION(TAG, s_touch_failed, err != ESP_OK, "touch controller");
        if (err != ESP_OK || esp_lcd_touch_get_data(s_touch, touch, &count, BOARD_TOUCH_MAX_POINTS) != ESP_OK) {
            count = 0;
        }

        // LVGL rotates the reported point itself, and needs it in panel coordinates to do so. The bring-up page
        // gets the same transform here so its numbers match what LVGL sees. Rotation 90: (x, y) = (1279 - py, px);
        // rotation 270: (x, y) = (py, 719 - px).
        taskENTER_CRITICAL(&s_points_mux);
        s_point_count = count;
        for (uint8_t i = 0; i < count; i++) {
            const int px = touch[i].x < PANEL_W ? touch[i].x : PANEL_W - 1;
            const int py = touch[i].y < PANEL_H ? touch[i].y : PANEL_H - 1;
            s_points[i].x = (int16_t)(s_flipped ? py : PANEL_H - 1 - py);
            s_points[i].y = (int16_t)(s_flipped ? PANEL_W - 1 - px : px);
        }
        taskEXIT_CRITICAL(&s_points_mux);

        s_touch_down = count > 0;
        if (s_touch_down) {
            s_touch_panel_x = touch[0].x;
            s_touch_panel_y = touch[0].y;
        }
    }
    data->point.x = s_touch_panel_x;
    data->point.y = s_touch_panel_y;
    data->state = s_touch_down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

static void IRAM_ATTR touch_int_isr(esp_lcd_touch_handle_t tp)
{
    (void)tp;
    lvgl_port_task_wake(LVGL_PORT_EVENT_TOUCH, NULL);
}

size_t board_touch_points(board_touch_point_t *out, size_t max)
{
    if (out == NULL) {
        return 0;
    }
    taskENTER_CRITICAL(&s_points_mux);
    const size_t count = s_point_count < max ? s_point_count : max;
    for (size_t i = 0; i < count; i++) {
        out[i] = s_points[i];
    }
    taskEXIT_CRITICAL(&s_points_mux);
    return count;
}

// A failure leaves a working display with no touch, which beats no display.
static void touch_start(lv_display_t *disp)
{
    const esp_lcd_touch_config_t cfg = {
        .x_max = PANEL_W,
        .y_max = PANEL_H,
        .rst_gpio_num = GPIO_NUM_NC,  // TP_RST is on the expander; board_expander_reset_panel() has done it.
        .int_gpio_num = TOUCH_INT_GPIO,
    };
    esp_lcd_panel_io_handle_t io = NULL;
    esp_err_t err;
    if (s_panel == BOARD_PANEL_ILI9881C) {
        esp_lcd_panel_io_i2c_config_t io_cfg = ESP_LCD_TOUCH_IO_I2C_GT911_CONFIG();
        io_cfg.dev_addr = TOUCH_GT911_ADDR;
        err = esp_lcd_new_panel_io_i2c(board_i2c(), &io_cfg, &io);
        if (err == ESP_OK) {
            err = esp_lcd_touch_new_i2c_gt911(io, &cfg, &s_touch);
        }
        if (err == ESP_OK) {
            esp_lcd_touch_exit_sleep(s_touch);  // M5 marks this one "!!!": without it GT911 stays quiet.
        }
    } else {
        esp_lcd_panel_io_i2c_config_t io_cfg = ESP_LCD_TOUCH_IO_I2C_ST7123_CONFIG();
        io_cfg.scl_speed_hz = TOUCH_ST_SPEED_HZ;
        err = esp_lcd_new_panel_io_i2c(board_i2c(), &io_cfg, &io);
        if (err == ESP_OK) {
            err = esp_lcd_touch_new_i2c_st7123(io, &cfg, &s_touch);
        }
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "touch controller: %s", esp_err_to_name(err));
        s_touch = NULL;
        if (io != NULL) {
            esp_lcd_panel_io_del(io);
        }
        return;
    }
    // From here a failed read is reported once by touch_read_cb, not on every poll by each layer below.
    esp_log_level_set("lcd_panel.io.i2c", ESP_LOG_NONE);
    esp_log_level_set("ST7123", ESP_LOG_NONE);
    esp_log_level_set("GT911", ESP_LOG_NONE);

    lvgl_port_lock(0);
    lv_indev_t *indev = lv_indev_create();
    lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_display(indev, disp);
    lv_indev_set_read_cb(indev, touch_read_cb);
    s_touch_int_gated = s_panel != BOARD_PANEL_ILI9881C;
    lv_timer_set_period(lv_indev_get_read_timer(indev), s_touch_int_gated ? TOUCH_POLL_ST_MS : TOUCH_POLL_GT911_MS);
    lvgl_port_unlock();

    if (s_touch_int_gated) {
        // Losing the wake-up only costs latency: the 10 ms poll still sees INT low.
        const esp_err_t int_err = esp_lcd_touch_register_interrupt_callback(s_touch, touch_int_isr);
        if (int_err != ESP_OK) {
            ESP_LOGE(TAG, "touch interrupt: %s", esp_err_to_name(int_err));
        }
        ESP_LOGI(TAG, "touch INT idle level %d", gpio_get_level(TOUCH_INT_GPIO));
    }
}

// ---- Start ------------------------------------------------------------------------------------

lv_display_t *board_display_start(void)
{
    if (s_disp != NULL) {
        return s_disp;
    }
    if (board_i2c() == NULL) {
        ESP_LOGE(TAG, "board_init has not run");
        return NULL;
    }

    board_expander_reset_panel();
    s_panel = detect_panel();
    if (s_panel == BOARD_PANEL_UNKNOWN) {
        ESP_LOGE(TAG, "no panel: nothing at 0x55 or 0x14");
        return NULL;
    }
    if (s_panel != BOARD_PANEL_ST7121) {
        vTaskDelay(pdMS_TO_TICKS(160));  // M5's full reset timing; only the ST7121 has run on less.
    }
    const panel_mode_t *mode = &PANEL_MODES[s_panel];
    ESP_LOGI(TAG, "panel %s, touch firmware %d", mode->name, s_touch_fw);

    esp_ldo_channel_handle_t ldo = NULL;
    esp_lcd_dsi_bus_handle_t bus = NULL;
    esp_lcd_panel_io_handle_t io = NULL;
    esp_lcd_panel_handle_t panel = NULL;

    esp_err_t err = backlight_init();
    if (err == ESP_OK) {
        const esp_ldo_channel_config_t ldo_cfg = {.chan_id = DSI_PHY_LDO_CHANNEL, .voltage_mv = DSI_PHY_LDO_MV};
        err = esp_ldo_acquire_channel(&ldo_cfg, &ldo);
    }
    if (err == ESP_OK) {
        const esp_lcd_dsi_bus_config_t bus_cfg = {
            .bus_id = 0,
            .num_data_lanes = DSI_LANES,
            .phy_clk_src = MIPI_DSI_PHY_CLK_SRC_DEFAULT,
            .lane_bit_rate_mbps = mode->lane_mbps,
        };
        err = esp_lcd_new_dsi_bus(&bus_cfg, &bus);
    }
    if (err == ESP_OK) {
        const esp_lcd_dbi_io_config_t dbi_cfg = {.virtual_channel = 0, .lcd_cmd_bits = 8, .lcd_param_bits = 8};
        err = esp_lcd_new_panel_io_dbi(bus, &dbi_cfg, &io);
    }
    if (err == ESP_OK) {
        err = panel_create(mode, bus, io, &panel);
    }
    if (err == ESP_OK) {
        err = esp_lcd_panel_reset(panel);
    }
    if (err == ESP_OK) {
        err = esp_lcd_panel_init(panel);
    }
    if (err == ESP_OK) {
        err = esp_lcd_panel_disp_on_off(panel, true);
    }

    lv_display_t *disp = NULL;
    if (err == ESP_OK) {
        const lvgl_port_cfg_t port_cfg = {
            .task_priority = 4,
            .task_stack = 16384,  // The RP2350 UIs need 16 KB for nested redraws, and these same UIs run here.
            .task_affinity = 0,  // Core 1 is left for another app's analysis worker.
            .task_max_sleep_ms = 500,
            .task_stack_caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_DEFAULT,
            .timer_period_ms = 5,
        };
        err = lvgl_port_init(&port_cfg);
    }
    if (err == ESP_OK) {
        const lvgl_port_display_cfg_t disp_cfg = {
            .io_handle = io,
            .panel_handle = panel,
            .buffer_size = PANEL_W * PANEL_H,
            .hres = PANEL_W,
            .vres = PANEL_H,
            .color_format = LV_COLOR_FORMAT_RGB565,
            .flags = {
                .buff_dma = true,
                .buff_spiram = true,
                .sw_rotate = true,  // With CONFIG_LVGL_PORT_ENABLE_PPA this is the PPA.
            },
        };
        const lvgl_port_display_dsi_cfg_t dsi_cfg = {.flags.avoid_tearing = false};
        disp = lvgl_port_add_disp_dsi(&disp_cfg, &dsi_cfg);
        if (disp == NULL) {
            err = ESP_FAIL;
        }
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "display start failed: %s", esp_err_to_name(err));
        if (panel != NULL) {
            esp_lcd_panel_del(panel);
        }
        if (io != NULL) {
            esp_lcd_panel_io_del(io);
        }
        if (bus != NULL) {
            esp_lcd_del_dsi_bus(bus);
        }
        if (ldo != NULL) {
            esp_ldo_release_channel(ldo);
        }
        s_panel = BOARD_PANEL_UNKNOWN;
        return NULL;
    }

    lvgl_port_lock(0);
    // Same rotation as M5's firmware, so landscape is the same way up as the factory UI.
    lv_display_set_rotation(disp, LV_DISPLAY_ROTATION_90);
    lv_display_add_event_cb(disp, on_refresh_ready, LV_EVENT_REFR_READY, NULL);
    lvgl_port_unlock();

    touch_start(disp);
    s_panel_io = io;
    s_disp = disp;
    return disp;
}

board_panel_t board_panel(void)
{
    return s_panel;
}

const char *board_panel_name(void)
{
    return s_panel == BOARD_PANEL_UNKNOWN ? "unknown" : PANEL_MODES[s_panel].name;
}

int board_touch_fw_version(void)
{
    return s_touch_fw;
}

void board_display_flip(bool flipped)
{
    if (s_disp == NULL || s_flipped == flipped) {
        return;
    }
    lvgl_port_lock(0);
    s_flipped = flipped;
    lv_display_set_rotation(s_disp, flipped ? LV_DISPLAY_ROTATION_270 : LV_DISPLAY_ROTATION_90);
    // 90 to 270 keeps the same size, so LVGL sees no reason to redraw.
    lv_obj_invalidate(lv_display_get_screen_active(s_disp));
    lvgl_port_unlock();
}

bool board_ui_lock(uint32_t timeout_ms)
{
    return s_disp != NULL && lvgl_port_lock(timeout_ms);
}

void board_ui_unlock(void)
{
    if (s_disp == NULL) {
        return;
    }
    if (!s_ui_built) {
        // The first unlock is main handing over a built screen; make sure that causes a refresh.
        s_ui_built = true;
        lv_obj_invalidate(lv_display_get_screen_active(s_disp));
    }
    lvgl_port_unlock();
}
