// BMI270 at 0x68 through Bosch's SensorAPI. M5's settings: 200 Hz, +/-4 g, +/-1000 deg/s.
//
// Polled only. INT1 shares a wire with the power-off pulse into the PMS150G, so nothing here ever maps it, and
// board_imu_boot_clear() unmaps whatever is left: the chip keeps power and settings while the device is off.
//
// M5 warns the IMU may fail to initialise if power returns within about 5 s of an abrupt cut. Every call
// below is bounded, because each I2C transfer has a timeout, so that reports an error and never hangs.
#include "board_priv.h"

#include <string.h>

#include "bmi270.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "tab5_board.h"

static const char *TAG = "imu";

#define IMU_ADDR 0x68
#define IMU_SPEED_HZ 400000
#define IMU_I2C_TIMEOUT_MS 100
// Bytes per burst while uploading the feature config. M5's value.
#define IMU_READ_WRITE_LEN 30

#define ACCEL_RANGE_G 4.0f
#define GYRO_RANGE_DPS 1000.0f
#define FULL_SCALE 32768.0f

// Datasheet "low power mode" at the rate it gives a current for (10 uA at 25 Hz): ODR 25 Hz, average of 2,
// power-optimised filter.
#define PWR_CTRL_ACCEL_ONLY 0x04
#define ACC_CONF_LOW_POWER_25HZ 0x16
#define PWR_CONF_ADV_SAVE_ON 0x03
// The chip needs 450 us between writes while in a power-save mode.
#define REG_WRITE_GAP_US 1000
#define SOFT_RESET_MS 3

static i2c_master_dev_handle_t s_dev;
static struct bmi2_dev s_bmi;
static bool s_running;
static bool s_read_failed;

static int8_t imu_i2c_read(uint8_t reg, uint8_t *data, uint32_t len, void *intf)
{
    (void)intf;
    return i2c_master_transmit_receive(s_dev, &reg, 1, data, len, IMU_I2C_TIMEOUT_MS) == ESP_OK ? BMI2_INTF_RET_SUCCESS : -1;
}

static int8_t imu_i2c_write(uint8_t reg, const uint8_t *data, uint32_t len, void *intf)
{
    (void)intf;
    i2c_master_transmit_multi_buffer_info_t parts[2] = {
        {.write_buffer = &reg, .buffer_size = 1},
        {.write_buffer = (uint8_t *)data, .buffer_size = len},
    };
    return i2c_master_multi_buffer_transmit(s_dev, parts, 2, IMU_I2C_TIMEOUT_MS) == ESP_OK ? BMI2_INTF_RET_SUCCESS : -1;
}

static void imu_delay_us(uint32_t period, void *intf)
{
    (void)intf;
    if (period >= 2000) {
        vTaskDelay(pdMS_TO_TICKS(period / 1000 + 1));
    } else {
        esp_rom_delay_us(period);
    }
}

static bool device_ready(void)
{
    if (s_dev == NULL) {
        s_dev = board_i2c_add(IMU_ADDR, IMU_SPEED_HZ);
    }
    return s_dev != NULL;
}

static esp_err_t reg_write8(uint8_t reg, uint8_t value)
{
    const uint8_t buf[2] = {reg, value};
    const esp_err_t err = i2c_master_transmit(s_dev, buf, sizeof buf, IMU_I2C_TIMEOUT_MS);
    esp_rom_delay_us(REG_WRITE_GAP_US);
    return err;
}

// Reading both status registers clears a latched interrupt. A soft reset then unmaps INT1 and stops the
// sensors, so a chip nobody starts sits in suspend. The status is logged first, because the reset loses it.
void board_imu_boot_clear(void)
{
    if (!device_ready()) {
        return;
    }
    const uint8_t reg = BMI2_INT_STATUS_0_ADDR;
    uint8_t status[2] = {0, 0};
    esp_err_t err = i2c_master_transmit_receive(s_dev, &reg, 1, status, sizeof status, IMU_I2C_TIMEOUT_MS);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "interrupt status at boot 0x%02x 0x%02x", status[0], status[1]);
        err = reg_write8(BMI2_CMD_REG_ADDR, BMI2_SOFT_RESET_CMD);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "BMI270 does not answer");
        return;
    }
    vTaskDelay(pdMS_TO_TICKS(SOFT_RESET_MS));
}

void board_imu_prepare_off(void)
{
    if (!s_running) {
        return;  // Suspended since the boot-time soft reset, which is lower still.
    }
    s_running = false;
    esp_err_t err = reg_write8(BMI2_PWR_CTRL_ADDR, PWR_CTRL_ACCEL_ONLY);
    err |= reg_write8(BMI2_ACC_CONF_ADDR, ACC_CONF_LOW_POWER_25HZ);
    err |= reg_write8(BMI2_PWR_CONF_ADDR, PWR_CONF_ADV_SAVE_ON);
    const uint8_t reg = BMI2_INT_STATUS_0_ADDR;
    uint8_t status[2];
    err |= i2c_master_transmit_receive(s_dev, &reg, 1, status, sizeof status, IMU_I2C_TIMEOUT_MS);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "BMI270 low-power setup failed");
    }
}

esp_err_t board_imu_start(void)
{
    if (s_running) {
        return ESP_OK;
    }
    if (!device_ready()) {
        return ESP_ERR_INVALID_STATE;
    }

    memset(&s_bmi, 0, sizeof s_bmi);
    s_bmi.intf = BMI2_I2C_INTF;
    s_bmi.read = imu_i2c_read;
    s_bmi.write = imu_i2c_write;
    s_bmi.delay_us = imu_delay_us;
    s_bmi.read_write_len = IMU_READ_WRITE_LEN;

    int8_t rslt = bmi270_init(&s_bmi);
    if (rslt == BMI2_OK) {
        struct bmi2_sens_config config[2] = {{.type = BMI2_ACCEL}, {.type = BMI2_GYRO}};
        rslt = bmi2_get_sensor_config(config, 2, &s_bmi);
        if (rslt == BMI2_OK) {
            config[0].cfg.acc.odr = BMI2_ACC_ODR_200HZ;
            config[0].cfg.acc.range = BMI2_ACC_RANGE_4G;
            config[1].cfg.gyr.odr = BMI2_GYR_ODR_200HZ;
            config[1].cfg.gyr.range = BMI2_GYR_RANGE_1000;
            rslt = bmi270_set_sensor_config(config, 2, &s_bmi);
        }
    }
    if (rslt == BMI2_OK) {
        const uint8_t sensors[2] = {BMI2_ACCEL, BMI2_GYRO};
        rslt = bmi270_sensor_enable(sensors, 2, &s_bmi);
    }
    if (rslt != BMI2_OK) {
        ESP_LOGE(TAG, "BMI270 start failed (Bosch code %d)", rslt);
        return ESP_FAIL;
    }
    s_running = true;
    s_read_failed = false;
    return ESP_OK;
}

esp_err_t board_imu_read(board_imu_sample_t *out)
{
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_running) {
        return ESP_ERR_INVALID_STATE;
    }
    struct bmi2_sens_data data = {0};
    const bool failed = bmi2_get_sensor_data(&data, &s_bmi) != BMI2_OK;
    BOARD_LOG_TRANSITION(TAG, s_read_failed, failed, "BMI270");
    if (failed) {
        return ESP_FAIL;
    }
    // The chip's own axes, unmapped.
    out->accel_g[0] = data.acc.x * ACCEL_RANGE_G / FULL_SCALE;
    out->accel_g[1] = data.acc.y * ACCEL_RANGE_G / FULL_SCALE;
    out->accel_g[2] = data.acc.z * ACCEL_RANGE_G / FULL_SCALE;
    out->gyro_dps[0] = data.gyr.x * GYRO_RANGE_DPS / FULL_SCALE;
    out->gyro_dps[1] = data.gyr.y * GYRO_RANGE_DPS / FULL_SCALE;
    out->gyro_dps[2] = data.gyr.z * GYRO_RANGE_DPS / FULL_SCALE;
    return ESP_OK;
}

void board_imu_stop(void)
{
    if (!s_running) {
        return;
    }
    const uint8_t sensors[2] = {BMI2_ACCEL, BMI2_GYRO};
    if (bmi270_sensor_disable(sensors, 2, &s_bmi) != BMI2_OK) {
        ESP_LOGE(TAG, "BMI270 stop failed");
    }
    s_running = false;
}
