#include "board_audio.h"
#include "board_config.h"

#include <limits.h>
#include <math.h>
#include <string.h>

#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "driver/i2s_std.h"
#include "esp_log.h"

#define TAG "board_audio"
#define BOARD_AUDIO_CHUNK_SAMPLES 240
#define BOARD_AUDIO_FADE_MS       12

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#ifdef CONFIG_AGENT_TTS_VOLUME
#define BOARD_AUDIO_DEFAULT_VOLUME ((float)CONFIG_AGENT_TTS_VOLUME)
#else
#define BOARD_AUDIO_DEFAULT_VOLUME 5.0f
#endif

static i2s_chan_handle_t s_tx_handle = NULL;
static i2s_chan_handle_t s_rx_handle = NULL;
static SemaphoreHandle_t s_tx_mutex = NULL;
static SemaphoreHandle_t s_rx_mutex = NULL;

static bool s_ready = false;
static bool s_tx_enabled = false;
static bool s_rx_enabled = false;
static float s_output_volume = BOARD_AUDIO_DEFAULT_VOLUME;

static i2s_std_config_t make_std_cfg(uint32_t sample_rate_hz,
                                     gpio_num_t bclk,
                                     gpio_num_t ws,
                                     gpio_num_t dout,
                                     gpio_num_t din)
{
    i2s_std_clk_config_t clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(sample_rate_hz);
    clk_cfg.clk_src = I2S_CLK_SRC_DEFAULT;
    clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;

    i2s_std_slot_config_t slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(
        I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO);
    slot_cfg.slot_mask = I2S_STD_SLOT_LEFT;

    i2s_std_config_t std_cfg = {
        .clk_cfg = clk_cfg,
        .slot_cfg = slot_cfg,
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = bclk,
            .ws = ws,
            .dout = dout,
            .din = din,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };
    return std_cfg;
}

esp_err_t board_audio_init(void)
{
    if (s_ready) {
        return ESP_OK;
    }

    s_tx_mutex = xSemaphoreCreateMutex();
    s_rx_mutex = xSemaphoreCreateMutex();
    if (!s_tx_mutex || !s_rx_mutex) {
        board_audio_deinit();
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = ESP_OK;

#ifdef BOARD_AUDIO_I2S_METHOD_SIMPLEX
    i2s_chan_config_t tx_chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    tx_chan_cfg.dma_desc_num = BOARD_AUDIO_DMA_DESC_NUM;
    tx_chan_cfg.dma_frame_num = BOARD_AUDIO_DMA_FRAME_NUM;
    tx_chan_cfg.auto_clear = true;

    err = i2s_new_channel(&tx_chan_cfg, &s_tx_handle, NULL);
    if (err != ESP_OK) {
        board_audio_deinit();
        return err;
    }

    i2s_std_config_t tx_std_cfg = make_std_cfg(
        BOARD_AUDIO_OUTPUT_SAMPLE_RATE,
        BOARD_AUDIO_I2S_SPK_GPIO_BCLK,
        BOARD_AUDIO_I2S_SPK_GPIO_LRCK,
        BOARD_AUDIO_I2S_SPK_GPIO_DOUT,
        I2S_GPIO_UNUSED);
    err = i2s_channel_init_std_mode(s_tx_handle, &tx_std_cfg);
    if (err != ESP_OK) {
        board_audio_deinit();
        return err;
    }

    i2s_chan_config_t rx_chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
    rx_chan_cfg.dma_desc_num = BOARD_AUDIO_DMA_DESC_NUM;
    rx_chan_cfg.dma_frame_num = BOARD_AUDIO_DMA_FRAME_NUM;
    rx_chan_cfg.auto_clear = true;

    err = i2s_new_channel(&rx_chan_cfg, NULL, &s_rx_handle);
    if (err != ESP_OK) {
        board_audio_deinit();
        return err;
    }

    i2s_std_config_t rx_std_cfg = make_std_cfg(
        BOARD_AUDIO_INPUT_SAMPLE_RATE,
        BOARD_AUDIO_I2S_MIC_GPIO_SCK,
        BOARD_AUDIO_I2S_MIC_GPIO_WS,
        I2S_GPIO_UNUSED,
        BOARD_AUDIO_I2S_MIC_GPIO_DIN);
    err = i2s_channel_init_std_mode(s_rx_handle, &rx_std_cfg);
    if (err != ESP_OK) {
        board_audio_deinit();
        return err;
    }

    ESP_LOGI(TAG, "Simplex I2S initialized (TX=%dHz, RX=%dHz)",
             BOARD_AUDIO_OUTPUT_SAMPLE_RATE, BOARD_AUDIO_INPUT_SAMPLE_RATE);
#else
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num = BOARD_AUDIO_DMA_DESC_NUM;
    chan_cfg.dma_frame_num = BOARD_AUDIO_DMA_FRAME_NUM;
    chan_cfg.auto_clear = true;

    err = i2s_new_channel(&chan_cfg, &s_tx_handle, &s_rx_handle);
    if (err != ESP_OK) {
        board_audio_deinit();
        return err;
    }

    i2s_std_config_t std_cfg = make_std_cfg(
        BOARD_AUDIO_OUTPUT_SAMPLE_RATE,
        BOARD_AUDIO_I2S_GPIO_BCLK,
        BOARD_AUDIO_I2S_GPIO_WS,
        BOARD_AUDIO_I2S_GPIO_DOUT,
        BOARD_AUDIO_I2S_GPIO_DIN);
    err = i2s_channel_init_std_mode(s_tx_handle, &std_cfg);
    if (err != ESP_OK) {
        board_audio_deinit();
        return err;
    }
    err = i2s_channel_init_std_mode(s_rx_handle, &std_cfg);
    if (err != ESP_OK) {
        board_audio_deinit();
        return err;
    }

    ESP_LOGI(TAG, "Duplex I2S initialized (%dHz)", BOARD_AUDIO_OUTPUT_SAMPLE_RATE);
#endif

    s_ready = true;
    return ESP_OK;
}

void board_audio_deinit(void)
{
    if (s_tx_handle) {
        if (s_tx_enabled) {
            i2s_channel_disable(s_tx_handle);
            s_tx_enabled = false;
        }
        i2s_del_channel(s_tx_handle);
        s_tx_handle = NULL;
    }
    if (s_rx_handle) {
        if (s_rx_enabled) {
            i2s_channel_disable(s_rx_handle);
            s_rx_enabled = false;
        }
        i2s_del_channel(s_rx_handle);
        s_rx_handle = NULL;
    }
    if (s_tx_mutex) {
        vSemaphoreDelete(s_tx_mutex);
        s_tx_mutex = NULL;
    }
    if (s_rx_mutex) {
        vSemaphoreDelete(s_rx_mutex);
        s_rx_mutex = NULL;
    }
    s_ready = false;
}

bool board_audio_is_ready(void)
{
    return s_ready;
}

esp_err_t board_audio_enable_output(bool enable)
{
    if (!s_ready || !s_tx_handle) {
        return ESP_ERR_INVALID_STATE;
    }
    if (enable == s_tx_enabled) {
        return ESP_OK;
    }
    esp_err_t err = enable ? i2s_channel_enable(s_tx_handle) : i2s_channel_disable(s_tx_handle);
    if (err == ESP_OK) {
        s_tx_enabled = enable;
    }
    return err;
}

esp_err_t board_audio_enable_input(bool enable)
{
    if (!s_ready || !s_rx_handle) {
        return ESP_ERR_INVALID_STATE;
    }
    if (enable == s_rx_enabled) {
        return ESP_OK;
    }
    esp_err_t err = enable ? i2s_channel_enable(s_rx_handle) : i2s_channel_disable(s_rx_handle);
    if (err == ESP_OK) {
        s_rx_enabled = enable;
    }
    return err;
}

void board_audio_set_volume(float volume)
{
    if (!isfinite(volume)) {
        return;
    }
    if (volume < 0.0f) volume = 0.0f;
    if (volume > 100.0f) volume = 100.0f;
    s_output_volume = volume;
}

float board_audio_get_volume(void)
{
    return s_output_volume;
}

int board_audio_write(const int16_t *samples, size_t sample_count, uint32_t timeout_ms)
{
    if (!s_ready || !s_tx_handle || !samples || sample_count == 0) {
        return -1;
    }
    if (xSemaphoreTake(s_tx_mutex, portMAX_DELAY) != pdTRUE) {
        return -1;
    }

    if (!s_tx_enabled) {
        if (i2s_channel_enable(s_tx_handle) != ESP_OK) {
            xSemaphoreGive(s_tx_mutex);
            return -1;
        }
        s_tx_enabled = true;
    }

    double norm = (double)s_output_volume / 100.0;
    double scale = norm * norm * 65536.0;
    int32_t buf32[BOARD_AUDIO_CHUNK_SAMPLES];
    size_t total_written = 0;

    while (total_written < sample_count) {
        size_t batch = sample_count - total_written;
        if (batch > BOARD_AUDIO_CHUNK_SAMPLES) {
            batch = BOARD_AUDIO_CHUNK_SAMPLES;
        }

        for (size_t i = 0; i < batch; i++) {
            double scaled = (double)samples[total_written + i] * scale;
            if (scaled >= (double)INT32_MAX) {
                buf32[i] = INT32_MAX;
            } else if (scaled <= (double)INT32_MIN) {
                buf32[i] = INT32_MIN;
            } else {
                buf32[i] = (int32_t)llround(scaled);
            }
        }

        size_t bytes_written = 0;
        esp_err_t err = i2s_channel_write(s_tx_handle, buf32, batch * sizeof(int32_t),
                                          &bytes_written, timeout_ms);
        if (err != ESP_OK) {
            xSemaphoreGive(s_tx_mutex);
            return total_written > 0 ? (int)total_written : -1;
        }
        size_t samples_written = bytes_written / sizeof(int32_t);
        total_written += samples_written;
        if (samples_written < batch) {
            break;
        }
    }

    xSemaphoreGive(s_tx_mutex);
    return (int)total_written;
}

int board_audio_read(int16_t *dest, size_t sample_count, uint32_t timeout_ms)
{
    if (!s_ready || !s_rx_handle || !dest || sample_count == 0) {
        return -1;
    }
    if (xSemaphoreTake(s_rx_mutex, portMAX_DELAY) != pdTRUE) {
        return -1;
    }

    if (!s_rx_enabled) {
        if (i2s_channel_enable(s_rx_handle) != ESP_OK) {
            xSemaphoreGive(s_rx_mutex);
            return -1;
        }
        s_rx_enabled = true;
    }

    int32_t buf32[BOARD_AUDIO_CHUNK_SAMPLES];
    size_t total_read = 0;

    while (total_read < sample_count) {
        size_t batch = sample_count - total_read;
        if (batch > BOARD_AUDIO_CHUNK_SAMPLES) {
            batch = BOARD_AUDIO_CHUNK_SAMPLES;
        }

        size_t bytes_read = 0;
        esp_err_t err = i2s_channel_read(s_rx_handle, buf32, batch * sizeof(int32_t),
                                         &bytes_read, timeout_ms);
        if (err != ESP_OK) {
            xSemaphoreGive(s_rx_mutex);
            return total_read > 0 ? (int)total_read : -1;
        }

        size_t samples_read = bytes_read / sizeof(int32_t);
        for (size_t i = 0; i < samples_read; i++) {
            int32_t val = buf32[i] >> 12;
            if (val > INT16_MAX) {
                val = INT16_MAX;
            } else if (val < -INT16_MAX) {
                val = -INT16_MAX;
            }
            dest[total_read + i] = (int16_t)val;
        }
        total_read += samples_read;
        if (samples_read < batch) {
            break;
        }
    }

    xSemaphoreGive(s_rx_mutex);
    return (int)total_read;
}

esp_err_t board_audio_write_silence_ms(uint32_t duration_ms, uint32_t timeout_ms)
{
    if (!s_ready || !s_tx_handle) {
        return ESP_ERR_INVALID_STATE;
    }
    int16_t zeros[BOARD_AUDIO_CHUNK_SAMPLES] = {0};
    uint32_t total_samples = (BOARD_AUDIO_OUTPUT_SAMPLE_RATE * duration_ms) / 1000U;
    uint32_t sent = 0;

    while (sent < total_samples) {
        uint32_t batch = total_samples - sent;
        if (batch > BOARD_AUDIO_CHUNK_SAMPLES) {
            batch = BOARD_AUDIO_CHUNK_SAMPLES;
        }
        int written = board_audio_write(zeros, batch, timeout_ms);
        if (written < 0) {
            return ESP_FAIL;
        }
        sent += (uint32_t)written;
        if ((uint32_t)written < batch) {
            return ESP_ERR_TIMEOUT;
        }
    }
    return ESP_OK;
}

static esp_err_t write_sine_tone(uint32_t freq_hz, uint32_t duration_ms)
{
    int16_t pcm[BOARD_AUDIO_CHUNK_SAMPLES];
    uint32_t total_samples = (BOARD_AUDIO_OUTPUT_SAMPLE_RATE * duration_ms) / 1000U;
    uint32_t fade_samples = (BOARD_AUDIO_OUTPUT_SAMPLE_RATE * BOARD_AUDIO_FADE_MS) / 1000U;
    if (fade_samples * 2 > total_samples) {
        fade_samples = total_samples / 2;
    }

    const float phase_step = (2.0f * (float)M_PI * (float)freq_hz) / (float)BOARD_AUDIO_OUTPUT_SAMPLE_RATE;
    float phase = 0.0f;
    uint32_t idx = 0;

    while (idx < total_samples) {
        uint32_t batch = total_samples - idx;
        if (batch > BOARD_AUDIO_CHUNK_SAMPLES) {
            batch = BOARD_AUDIO_CHUNK_SAMPLES;
        }
        for (uint32_t i = 0; i < batch; i++) {
            uint32_t pos = idx + i;
            float env = 1.0f;
            if (fade_samples > 0) {
                if (pos < fade_samples) {
                    env = (float)pos / (float)fade_samples;
                } else if (pos >= total_samples - fade_samples) {
                    env = (float)(total_samples - 1U - pos) / (float)fade_samples;
                }
            }
            float val = sinf(phase) * 32000.0f * env;
            pcm[i] = (int16_t)llroundf(val);

            phase += phase_step;
            if (phase >= 2.0f * (float)M_PI) {
                phase -= 2.0f * (float)M_PI;
            }
        }
        int written = board_audio_write(pcm, batch, 1000);
        if (written < 0 || (uint32_t)written < batch) {
            return ESP_FAIL;
        }
        idx += batch;
    }
    return ESP_OK;
}

esp_err_t board_audio_beep(uint32_t freq_hz, uint32_t duration_ms, float vol_pct)
{
    if (!s_ready || !s_tx_handle) {
        return ESP_ERR_INVALID_STATE;
    }
    if (vol_pct > 0.0f && !isfinite(vol_pct)) {
        return ESP_ERR_INVALID_ARG;
    }

    float prev_vol = s_output_volume;
    if (vol_pct > 0.0f) {
        board_audio_set_volume(vol_pct);
    }

    esp_err_t err = board_audio_enable_output(true);
    if (err == ESP_OK) {
        err = board_audio_write_silence_ms(60, 1000);
    }
    if (err == ESP_OK) {
        if (freq_hz == 0) {
            static const uint32_t notes[] = { 523, 659, 784 };
            for (size_t i = 0; i < sizeof(notes) / sizeof(notes[0]) && err == ESP_OK; i++) {
                err = write_sine_tone(notes[i], 150);
                if (err == ESP_OK && i + 1 < sizeof(notes) / sizeof(notes[0])) {
                    err = board_audio_write_silence_ms(40, 1000);
                }
            }
        } else {
            if (freq_hz < 100) freq_hz = 100;
            if (freq_hz > 8000) freq_hz = 8000;
            if (duration_ms < 50) duration_ms = 50;
            if (duration_ms > 3000) duration_ms = 3000;
            err = write_sine_tone(freq_hz, duration_ms);
        }
    }
    if (err == ESP_OK) {
        err = board_audio_write_silence_ms(60, 1000);
    }

    board_audio_enable_output(false);
    s_output_volume = prev_vol;
    return err;
}
