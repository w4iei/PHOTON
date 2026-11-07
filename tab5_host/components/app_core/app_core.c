#include "app.h"

#include "esp_attr.h"
#include "esp_log.h"
#include "esp_system.h"
#include "tab5_board.h"

#define BOOT_MAGIC 0x54414235u  // "TAB5"

static const char *TAG = "app";

// Retained across esp_restart(), lost on power-off; which is what cold boot should do.
static RTC_NOINIT_ATTR uint32_t s_magic;
static RTC_NOINIT_ATTR uint32_t s_next;
// Set just before esp_restart(). On the P4 the restart itself can panic (ESP-IDF #19171), and that
// must open the requested app rather than report the app being closed as crashed.
static RTC_NOINIT_ATTR uint32_t s_switching;

static void (*s_on_close)(void);
static bool s_resolved;
static app_id_t s_target = APP_LAUNCHER;
static app_id_t s_crashed = APP_COUNT;

// Also rejects an id left in retained memory by another image, which may have had apps this one does not.
static bool in_image(uint32_t id)
{
    return id < APP_COUNT && g_apps[id].start != NULL;
}

app_id_t app_home(void)
{
    if (in_image(APP_LAUNCHER)) {
        return APP_LAUNCHER;
    }
    for (uint32_t id = 0; id < APP_COUNT; id++) {
        if (in_image(id)) {
            return (app_id_t)id;
        }
    }
    return APP_LAUNCHER;  // A table with no apps at all; there is nothing better to say.
}

static bool reset_was_crash(esp_reset_reason_t why)
{
    return why == ESP_RST_PANIC || why == ESP_RST_INT_WDT || why == ESP_RST_TASK_WDT ||
           why == ESP_RST_WDT || why == ESP_RST_BROWNOUT;
}

static void resolve(void)
{
    if (s_resolved) {
        return;
    }
    s_resolved = true;
    s_target = app_home();
    const esp_reset_reason_t why = esp_reset_reason();
    const bool valid = s_magic == BOOT_MAGIC && in_image(s_next);
    if (valid && (s_switching == BOOT_MAGIC || why == ESP_RST_SW)) {
        // A plain esp_restart() without a switch, such as a console reboot, stays in the same app.
        s_target = (app_id_t)s_next;
    } else if (valid && reset_was_crash(why)) {
        // A crash in an app must not become a boot loop; hand control back to the launcher. An image without one
        // starts its only app again, so there a crash at start does repeat.
        s_crashed = (app_id_t)s_next;
    }
    s_magic = BOOT_MAGIC;
    s_next = s_target;
    s_switching = 0;
    ESP_LOGI(TAG, "boot: reset=%d target=%d crashed=%d", (int)why, (int)s_target, (int)s_crashed);
}

app_id_t app_boot_target(void)
{
    resolve();
    return s_target;
}

app_id_t app_boot_crashed(void)
{
    resolve();
    return s_crashed;
}

void app_on_close(void (*close)(void))
{
    s_on_close = close;
    board_power_on_cutoff(close);  // A low-battery shutdown closes the app the same way.
}

// Once only: app_power_off() can end in app_switch().
static void run_close(void)
{
    void (*const close)(void) = s_on_close;
    s_on_close = NULL;
    if (close != NULL) {
        close();
    }
}

void app_switch(app_id_t next)
{
    run_close();
    s_magic = BOOT_MAGIC;
    s_next = in_image(next) ? next : app_home();
    s_switching = BOOT_MAGIC;
    ESP_LOGI(TAG, "switch to %d", (int)s_next);
    board_prepare_restart();
    esp_restart();
}

void app_power_off(void)
{
    run_close();
    board_prepare_restart();
    board_power_off();
    // Still running, which an external supply might allow. The panel is off by now, so start again rather than leave
    // a device that looks off but is not.
    app_switch(app_home());
}
