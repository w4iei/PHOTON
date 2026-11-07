// RX8130CE at 0x32. The chip holds UTC.
//
// Ported from M5's rx8130.cpp with three differences, each against the Epson manual (ETM50E):
// - Month is written 1-12. M5 writes tm_mon raw, so January is a month that does not exist and the chip's
//   own day-of-month rollover runs a month off. Time M5's firmware stored therefore reads a month behind.
// - The week register is one-hot (table 15). M5 writes BCD, which sets two bits for some days.
// - The alarm uses its arguments. M5's setAlarmIrq ignores them and sets every AE bit, which fires once a
//   minute; its sleepAndRtcWakeup works around that by rewriting the clock to 11 s before a minute.
// And it does not clear VLF at boot: M5's clearRtcIrq writes 0 to the whole flag register, destroying the one
// bit that says the time is invalid.
#include "board_priv.h"

#include <sys/time.h>

#include "esp_log.h"
#include "tab5_board.h"

static const char *TAG = "rtc";

#define RTC_ADDR 0x32
#define RTC_SPEED_HZ 400000

#define REG_SEC 0x10
#define REG_ALARM_MIN 0x17
#define REG_EXTENSION 0x1C
#define REG_FLAG 0x1D
#define REG_CONTROL0 0x1E
#define REG_CONTROL1 0x1F

#define EXT_WADA (1u << 3)
#define EXT_TE (1u << 4)
#define FLAG_VLF (1u << 1)
#define FLAG_AF (1u << 3)
#define FLAG_TF (1u << 4)
#define FLAG_UF (1u << 5)
#define CTRL0_AIE (1u << 3)
#define CTRL0_UIE (1u << 5)
#define CTRL0_STOP (1u << 6)
#define CTRL1_INIEN (1u << 4)  // Power switch-over to the supercap.
#define CTRL1_CHGEN (1u << 5)  // Charge the supercap.
#define ALARM_AE (1u << 7)     // Set: this field is ignored.

// Any earlier date on the chip is left over, not a time someone set. This unit shipped reading 2012.
#define MIN_VALID_YEAR 2025

static i2c_master_dev_handle_t s_dev;
static bool s_failed;

static uint8_t bcd2dec(uint8_t value)
{
    return (uint8_t)((value >> 4) * 10 + (value & 0x0F));
}

static uint8_t dec2bcd(int value)
{
    return (uint8_t)(((value / 10) << 4) | (value % 10));
}

// Days since 1970-01-01 in the proleptic Gregorian calendar. Not mktime(): that applies whatever TZ an app
// has set, and these values are UTC.
static int64_t days_from_civil(int year, int month, int day)
{
    year -= month <= 2;
    const int era = (year >= 0 ? year : year - 399) / 400;
    const int year_of_era = year - era * 400;
    const int day_of_year = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    const int day_of_era = year_of_era * 365 + year_of_era / 4 - year_of_era / 100 + day_of_year;
    return era * 146097LL + day_of_era - 719468;
}

static esp_err_t reg_write(uint8_t reg, const uint8_t *data, size_t len)
{
    if (s_dev == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t buf[8];
    if (len + 1 > sizeof buf) {
        return ESP_ERR_INVALID_SIZE;
    }
    buf[0] = reg;
    for (size_t i = 0; i < len; i++) {
        buf[i + 1] = data[i];
    }
    return i2c_master_transmit(s_dev, buf, len + 1, BOARD_I2C_TIMEOUT_MS);
}

static esp_err_t reg_write8(uint8_t reg, uint8_t value)
{
    return reg_write(reg, &value, 1);
}

static esp_err_t reg_read(uint8_t reg, uint8_t *data, size_t len)
{
    if (s_dev == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    return i2c_master_transmit_receive(s_dev, &reg, 1, data, len, BOARD_I2C_TIMEOUT_MS);
}

// Writes `clear` bits to 0, which is what clears a flag; the other flags are written as read, and writing 1
// to a flag is ignored by the chip.
static esp_err_t flags_clear(uint8_t clear)
{
    uint8_t flags = 0;
    esp_err_t err = reg_read(REG_FLAG, &flags, 1);
    if (err == ESP_OK) {
        err = reg_write8(REG_FLAG, flags & ~clear);
    }
    return err;
}

static esp_err_t note(esp_err_t err)
{
    BOARD_LOG_TRANSITION(TAG, s_failed, err != ESP_OK, "RX8130");
    return err;
}

void board_rtc_init(void)
{
    s_dev = board_i2c_add(RTC_ADDR, RTC_SPEED_HZ);
    if (s_dev == NULL) {
        return;
    }
    // A latched /IRQ holds the shared trigger line low. So first: what woke us, for the log; then stale flags
    // off, every RTC interrupt and the timer off (none run on this board while the device is up), and VLF left
    // for board_rtc_status() to see. Then supercap switch-over and charge, as M5's initBat.
    uint8_t flags = 0;
    esp_err_t err = reg_read(REG_FLAG, &flags, 1);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "flags at boot 0x%02x", flags);
        err = reg_write8(REG_CONTROL0, 0);
    }
    if (err == ESP_OK) {
        err = flags_clear(FLAG_AF | FLAG_TF | FLAG_UF);
    }
    uint8_t extension = 0;
    if (err == ESP_OK) {
        err = reg_read(REG_EXTENSION, &extension, 1);
    }
    if (err == ESP_OK) {
        err = reg_write8(REG_EXTENSION, extension & ~EXT_TE);
    }
    uint8_t control1 = 0;
    if (err == ESP_OK) {
        err = reg_read(REG_CONTROL1, &control1, 1);
    }
    if (err == ESP_OK) {
        err = reg_write8(REG_CONTROL1, control1 | CTRL1_INIEN | CTRL1_CHGEN);
    }
    note(err);
}

void board_rtc_prepare_off(void)
{
    if (s_dev != NULL) {
        note(flags_clear(FLAG_AF | FLAG_TF | FLAG_UF));
    }
}

bool board_rtc_status(board_rtc_status_t *out)
{
    if (out == NULL) {
        return false;
    }
    uint8_t flags = 0;
    uint8_t raw[7];
    esp_err_t err = reg_read(REG_FLAG, &flags, 1);
    if (err == ESP_OK) {
        err = reg_read(REG_SEC, raw, sizeof raw);
    }
    if (note(err) != ESP_OK) {
        return false;
    }

    struct tm *t = &out->time;
    *t = (struct tm){
        .tm_sec = bcd2dec(raw[0] & 0x7F),
        .tm_min = bcd2dec(raw[1] & 0x7F),
        .tm_hour = bcd2dec(raw[2] & 0x3F),
        .tm_mday = bcd2dec(raw[4] & 0x3F),
        .tm_mon = bcd2dec(raw[5] & 0x1F) - 1,
        .tm_year = bcd2dec(raw[6]) + 100,
    };
    out->voltage_low = (flags & FLAG_VLF) != 0;
    const bool in_range = t->tm_sec <= 59 && t->tm_min <= 59 && t->tm_hour <= 23 && t->tm_mday >= 1 &&
                          t->tm_mday <= 31 && t->tm_mon >= 0 && t->tm_mon <= 11;
    if (in_range) {
        const int year = t->tm_year + 1900;
        const int64_t days = days_from_civil(year, t->tm_mon + 1, t->tm_mday);
        t->tm_wday = (int)((days + 4) % 7);
        t->tm_yday = (int)(days - days_from_civil(year, 1, 1));
    }
    out->valid = in_range && !out->voltage_low && t->tm_year + 1900 >= MIN_VALID_YEAR;
    return true;
}

bool board_rtc_read(struct tm *out)
{
    board_rtc_status_t status;
    if (out == NULL || !board_rtc_status(&status)) {
        return false;
    }
    *out = status.time;
    return status.valid;
}

bool board_rtc_sync_system(void)
{
    board_rtc_status_t status;
    if (!board_rtc_status(&status)) {
        return false;
    }
    const struct tm *t = &status.time;
    if (!status.valid) {
        ESP_LOGW(TAG, "time not valid (year %d, voltage-low %d), system clock left alone", t->tm_year + 1900,
                 status.voltage_low);
        return false;
    }
    const int64_t days = days_from_civil(t->tm_year + 1900, t->tm_mon + 1, t->tm_mday);
    const struct timeval now = {
        .tv_sec = (time_t)(days * 86400 + t->tm_hour * 3600 + t->tm_min * 60 + t->tm_sec),
    };
    settimeofday(&now, NULL);
    ESP_LOGI(TAG, "system clock set from RTC: %04d-%02d-%02d %02d:%02d:%02d UTC", t->tm_year + 1900, t->tm_mon + 1,
             t->tm_mday, t->tm_hour, t->tm_min, t->tm_sec);
    return true;
}

esp_err_t board_rtc_write(const struct tm *in)
{
    if (in == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    const int year = in->tm_year + 1900;
    if (year < 2000 || year > 2099 || in->tm_mon < 0 || in->tm_mon > 11 || in->tm_mday < 1 || in->tm_mday > 31 ||
        in->tm_hour < 0 || in->tm_hour > 23 || in->tm_min < 0 || in->tm_min > 59 || in->tm_sec < 0 || in->tm_sec > 59) {
        return ESP_ERR_INVALID_ARG;
    }
    const int weekday = (int)((days_from_civil(year, in->tm_mon + 1, in->tm_mday) + 4) % 7);
    const uint8_t raw[7] = {
        dec2bcd(in->tm_sec), dec2bcd(in->tm_min),       dec2bcd(in->tm_hour), (uint8_t)(1u << weekday),
        dec2bcd(in->tm_mday), dec2bcd(in->tm_mon + 1), dec2bcd(year - 2000),
    };

    // Manual 18.5: STOP while writing, then the clock restarts from these values.
    uint8_t control0 = 0;
    esp_err_t err = reg_read(REG_CONTROL0, &control0, 1);
    if (err == ESP_OK) {
        err = reg_write8(REG_CONTROL0, control0 | CTRL0_STOP);
    }
    if (err == ESP_OK) {
        err = reg_write(REG_SEC, raw, sizeof raw);
    }
    if (err == ESP_OK) {
        err = reg_write8(REG_CONTROL0, control0 & ~CTRL0_STOP);
    }
    if (err == ESP_OK) {
        err = flags_clear(FLAG_VLF);  // The time is good now.
    }
    return note(err);
}

// Manual 18.8. An alarm event sets AF and pulls /IRQ low until AF is cleared; /IRQ is what reaches the
// PMS150G wake circuit, so nothing more is needed for board_power_off() to wake on it.
esp_err_t board_rtc_alarm_set(const struct tm *when)
{
    if (when == NULL || when->tm_min < 0 || when->tm_min > 59 || when->tm_hour < 0 || when->tm_hour > 23 ||
        when->tm_mday < 1 || when->tm_mday > 31) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t control0 = 0;
    esp_err_t err = reg_read(REG_CONTROL0, &control0, 1);
    if (err == ESP_OK) {
        err = reg_write8(REG_CONTROL0, control0 & ~(CTRL0_AIE | CTRL0_UIE));
    }
    if (err == ESP_OK) {
        const uint8_t alarm[3] = {dec2bcd(when->tm_min), dec2bcd(when->tm_hour), dec2bcd(when->tm_mday)};
        err = reg_write(REG_ALARM_MIN, alarm, sizeof alarm);
    }
    uint8_t extension = 0;
    if (err == ESP_OK) {
        err = reg_read(REG_EXTENSION, &extension, 1);
    }
    if (err == ESP_OK) {
        err = reg_write8(REG_EXTENSION, extension | EXT_WADA);  // Match the date, not the weekday.
    }
    if (err == ESP_OK) {
        err = flags_clear(FLAG_AF);
    }
    if (err == ESP_OK) {
        err = reg_write8(REG_CONTROL0, (control0 & ~CTRL0_UIE) | CTRL0_AIE);
    }
    return note(err);
}

esp_err_t board_rtc_alarm_clear(void)
{
    uint8_t control0 = 0;
    esp_err_t err = reg_read(REG_CONTROL0, &control0, 1);
    if (err == ESP_OK) {
        err = reg_write8(REG_CONTROL0, control0 & ~CTRL0_AIE);
    }
    if (err == ESP_OK) {
        const uint8_t ignored[3] = {ALARM_AE, ALARM_AE, ALARM_AE};
        err = reg_write(REG_ALARM_MIN, ignored, sizeof ignored);
    }
    if (err == ESP_OK) {
        err = flags_clear(FLAG_AF);
    }
    return note(err);
}
