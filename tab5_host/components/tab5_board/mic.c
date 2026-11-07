// The two on-board capsules through the ES7210 at 48 kHz, 16-bit.
//
// All four inputs run in TDM, as M5's firmware does. M5's hal_audio.cpp reads the four slots as
// [MIC-L, AEC, MIC-R, MIC-HP], and the schematic agrees: MIC1 and MIC2 are the capsules, MIC3 is AEC_P, MIC4 is
// HPMIC. So left is slot 0 and right is slot 2.
// Which capsule is physically left has to be checked by tapping them.
//
// esp_codec_dev configures the chip and the channel, but reads go straight to i2s_channel_read: its own read
// has a fixed one-second timeout, and the caller's timeout has to hold.
//
// board_mic_stop() never tears the driver down under a reader: a task stuck or deleted inside i2s_channel_read
// can hold the driver's lock, as seen on another ESP32 board. The reader holds s_lock only across one bounded
// slice and checks s_stopping between slices. If stop cannot get the lock in time, it skips teardown, and the
// reboot that closes an app clears the rest.
#include "board_priv.h"

#include <stdlib.h>

#include "driver/gpio.h"
#include "driver/i2s_tdm.h"
#include "esp_attr.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "tab5_board.h"

static const char *TAG = "mic";

#define I2S_PORT I2S_NUM_1
#define I2S_MCLK_GPIO GPIO_NUM_30
#define I2S_SCLK_GPIO GPIO_NUM_27
#define I2S_LRCK_GPIO GPIO_NUM_29
#define I2S_ASDOUT_GPIO GPIO_NUM_28

#define ES7210_ADDR_7BIT 0x40
#define SAMPLE_RATE_HZ 48000
#define TDM_SLOTS 4
#define SLOT_LEFT 0
#define SLOT_RIGHT 2

// 256 frames is 2048 bytes, a multiple of the 128-byte L2 cache line, so the driver need not adjust it.
#define DMA_DESC_NUM 6
#define DMA_FRAME_NUM 256
#define READ_FRAMES 256
// How long a reader can hold s_lock, and so how long stop waits for it in the worst case.
#define READ_SLICE_MS 50
#define STOP_WAIT_MS 1000

static SemaphoreHandle_t s_lock;
static StaticSemaphore_t s_lock_storage;
static volatile bool s_stopping;

static i2s_chan_handle_t s_rx;
static const audio_codec_data_if_t *s_data_if;
static const audio_codec_ctrl_if_t *s_ctrl_if;
static const audio_codec_if_t *s_codec_if;
static esp_codec_dev_handle_t s_dev;
static int16_t *s_tdm;
static volatile uint32_t s_overflows;

static IRAM_ATTR bool on_overflow(i2s_chan_handle_t handle, i2s_event_data_t *event, void *ctx)
{
    (void)handle;
    (void)event;
    (void)ctx;
    s_overflows = s_overflows + 1;
    return false;
}

uint32_t board_mic_overflows(void)
{
    return s_overflows;
}

static void teardown(void)
{
    if (s_dev != NULL) {
        esp_codec_dev_close(s_dev);
        esp_codec_dev_delete(s_dev);
        s_dev = NULL;
    }
    if (s_codec_if != NULL) {
        audio_codec_delete_codec_if(s_codec_if);
        s_codec_if = NULL;
    }
    if (s_ctrl_if != NULL) {
        audio_codec_delete_ctrl_if(s_ctrl_if);
        s_ctrl_if = NULL;
    }
    if (s_data_if != NULL) {
        audio_codec_delete_data_if(s_data_if);
        s_data_if = NULL;
    }
    if (s_rx != NULL) {
        i2s_del_channel(s_rx);
        s_rx = NULL;
    }
    free(s_tdm);
    s_tdm = NULL;
}

static esp_err_t setup(float gain_db)
{
    s_tdm = malloc(READ_FRAMES * TDM_SLOTS * sizeof(int16_t));
    if (s_tdm == NULL) {
        return ESP_ERR_NO_MEM;
    }

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_PORT, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num = DMA_DESC_NUM;
    chan_cfg.dma_frame_num = DMA_FRAME_NUM;
    esp_err_t err = i2s_new_channel(&chan_cfg, NULL, &s_rx);
    if (err != ESP_OK) {
        return err;
    }
    // The clock and slot values here are replaced by esp_codec_dev_open() below; the pins are not.
    const i2s_tdm_config_t tdm_cfg = {
        .clk_cfg = I2S_TDM_CLK_DEFAULT_CONFIG(SAMPLE_RATE_HZ),
        .slot_cfg = I2S_TDM_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO,
                                                        I2S_TDM_SLOT0 | I2S_TDM_SLOT1 | I2S_TDM_SLOT2 | I2S_TDM_SLOT3),
        .gpio_cfg = {
            .mclk = I2S_MCLK_GPIO,
            .bclk = I2S_SCLK_GPIO,
            .ws = I2S_LRCK_GPIO,
            .dout = I2S_GPIO_UNUSED,
            .din = I2S_ASDOUT_GPIO,
        },
    };
    err = i2s_channel_init_tdm_mode(s_rx, &tdm_cfg);
    if (err != ESP_OK) {
        return err;
    }
    const i2s_event_callbacks_t callbacks = {.on_recv_q_ovf = on_overflow};
    err = i2s_channel_register_event_callback(s_rx, &callbacks, NULL);
    if (err != ESP_OK) {
        return err;
    }

    audio_codec_i2s_cfg_t i2s_if_cfg = {.port = I2S_PORT, .rx_handle = s_rx};
    s_data_if = audio_codec_new_i2s_data(&i2s_if_cfg);
    audio_codec_i2c_cfg_t i2c_if_cfg = {.port = I2C_NUM_0, .addr = ES7210_CODEC_DEFAULT_ADDR, .bus_handle = board_i2c()};
    s_ctrl_if = audio_codec_new_i2c_ctrl(&i2c_if_cfg);
    if (s_data_if == NULL || s_ctrl_if == NULL) {
        return ESP_FAIL;
    }
    es7210_codec_cfg_t es7210_cfg = {
        .ctrl_if = s_ctrl_if,
        .mic_selected = ES7210_SEL_MIC1 | ES7210_SEL_MIC2 | ES7210_SEL_MIC3 | ES7210_SEL_MIC4,
    };
    s_codec_if = es7210_codec_new(&es7210_cfg);
    if (s_codec_if == NULL) {
        return ESP_FAIL;
    }
    esp_codec_dev_cfg_t dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_IN,
        .codec_if = s_codec_if,
        .data_if = s_data_if,
    };
    s_dev = esp_codec_dev_new(&dev_cfg);
    if (s_dev == NULL) {
        return ESP_FAIL;
    }
    esp_codec_dev_sample_info_t fs = {
        .sample_rate = SAMPLE_RATE_HZ,
        .channel = TDM_SLOTS,
        .bits_per_sample = 16,
    };
    if (esp_codec_dev_open(s_dev, &fs) != ESP_CODEC_DEV_OK) {
        return ESP_FAIL;
    }
    // After open: the chip's start sequence rewrites the gain.
    if (esp_codec_dev_set_in_gain(s_dev, gain_db) != ESP_CODEC_DEV_OK) {
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t board_mic_start(float gain_db)
{
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutexStatic(&s_lock_storage);
    }
    if (board_i2c() == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_rx != NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    // Ask first, so a missing chip costs one line and no driver setup.
    if (i2c_master_probe(board_i2c(), ES7210_ADDR_7BIT, BOARD_I2C_TIMEOUT_MS) != ESP_OK) {
        ESP_LOGE(TAG, "ES7210 does not answer");
        return ESP_ERR_NOT_FOUND;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_stopping = false;
    const esp_err_t err = setup(gain_db);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "start failed: %s", esp_err_to_name(err));
        teardown();
    }
    xSemaphoreGive(s_lock);
    return err;
}

size_t board_mic_read(int16_t *interleaved, size_t frames, uint32_t timeout_ms)
{
    if (s_lock == NULL || interleaved == NULL) {
        return 0;
    }
    const TickType_t start = xTaskGetTickCount();
    const TickType_t limit = pdMS_TO_TICKS(timeout_ms);
    size_t done = 0;
    while (done < frames && !s_stopping) {
        const TickType_t elapsed = xTaskGetTickCount() - start;
        if (elapsed > limit) {
            break;
        }
        const uint32_t remaining_ms = pdTICKS_TO_MS(limit - elapsed);
        const uint32_t slice_ms = remaining_ms < READ_SLICE_MS ? remaining_ms : READ_SLICE_MS;

        if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(slice_ms)) != pdTRUE) {
            continue;
        }
        size_t got = 0;
        if (s_rx != NULL && !s_stopping) {
            size_t want = frames - done;
            if (want > READ_FRAMES) {
                want = READ_FRAMES;
            }
            size_t bytes = 0;
            // ESP_ERR_TIMEOUT with no bytes is a normal way out; a short count is still good data.
            i2s_channel_read(s_rx, s_tdm, want * TDM_SLOTS * sizeof(int16_t), &bytes, slice_ms);
            got = bytes / (TDM_SLOTS * sizeof(int16_t));
            for (size_t i = 0; i < got; i++) {
                interleaved[(done + i) * 2] = s_tdm[i * TDM_SLOTS + SLOT_LEFT];
                interleaved[(done + i) * 2 + 1] = s_tdm[i * TDM_SLOTS + SLOT_RIGHT];
            }
        }
        const bool running = s_rx != NULL;
        xSemaphoreGive(s_lock);
        done += got;
        if (!running) {
            break;
        }
        if (slice_ms == 0) {
            break;
        }
    }
    return done;
}

void board_mic_stop(void)
{
    if (s_lock == NULL) {
        return;
    }
    s_stopping = true;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(STOP_WAIT_MS)) != pdTRUE) {
        ESP_LOGE(TAG, "reader did not leave, driver left running");
        return;
    }
    teardown();
    xSemaphoreGive(s_lock);
}
