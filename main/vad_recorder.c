#include "vad_recorder.h"

#include <string.h>
#include "board_audio.h"
#include "board_button.h"
#include "board_config.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_vad.h"
#include "esp_vadn_iface.h"
#include "esp_vadn_models.h"
#include "model_path.h"

static const char *TAG = "vad_recorder";

#define VAD_DEFAULT_MODE VAD_MODE_2
#define VAD_DEFAULT_SILENCE_MS 900U
#define VAD_MIN_SILENCE_MS 300U
#define VAD_MAX_SILENCE_MS 3000U
#define VAD_MIN_SPEECH_MS 128
#define VAD_MIN_NOISE_MS 128
#define VAD_PREROLL_MS 320U
#define VAD_TAIL_KEEP_MS 250U
#define VAD_TRANSIENT_DISCARD_MS 120U

static srmodel_list_t *s_models = NULL;
static char *s_model_name = NULL;
static const esp_vadn_iface_t *s_vad_iface = NULL;
static model_iface_data_t *s_vad_data = NULL;
static int s_chunk_samples = 0;
static int s_vad_mode = VAD_DEFAULT_MODE;
static uint32_t s_silence_ms = VAD_DEFAULT_SILENCE_MS;
static bool s_ready = false;

static void *alloc_buf_prefer_psram(size_t size)
{
    void *ptr = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!ptr) {
        ptr = heap_caps_malloc(size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    return ptr;
}

static bool read_exact_chunk(int16_t *dst, size_t chunk_samples)
{
    size_t filled = 0;
    int empty_reads = 0;

    while (filled < chunk_samples) {
        int got = board_audio_read(dst + filled, chunk_samples - filled, 100);
        if (got > 0) {
            filled += (size_t)got;
            empty_reads = 0;
        } else {
            empty_reads++;
            if (empty_reads >= 5) {
                return false;
            }
        }
    }
    return true;
}

static void update_peak(const int16_t *samples, size_t count, int32_t *peak_io)
{
    int32_t peak = *peak_io;
    for (size_t i = 0; i < count; i++) {
        int32_t s = samples[i];
        int32_t a = (s < 0) ? -s : s;
        if (a > peak) {
            peak = a;
        }
    }
    *peak_io = peak;
}

esp_err_t vad_recorder_init(void)
{
    if (s_ready) {
        return ESP_OK;
    }

    s_models = esp_srmodel_init("model");
    if (!s_models) {
        ESP_LOGE(TAG, "Failed to init SR models from 'model' partition");
        return ESP_FAIL;
    }

    s_model_name = esp_srmodel_filter(s_models, ESP_VADN_PREFIX, NULL);
    if (!s_model_name) {
        ESP_LOGE(TAG, "No VADNet model found in 'model' partition");
        esp_srmodel_deinit(s_models);
        s_models = NULL;
        return ESP_ERR_NOT_FOUND;
    }

    s_vad_iface = esp_vadn_handle_from_name(s_model_name);
    if (!s_vad_iface) {
        ESP_LOGE(TAG, "Failed to get VADNet handle for %s", s_model_name);
        esp_srmodel_deinit(s_models);
        s_models = NULL;
        s_model_name = NULL;
        return ESP_FAIL;
    }

    s_vad_data = s_vad_iface->create(s_model_name,
                                     (vad_mode_t)s_vad_mode,
                                     1,
                                     VAD_MIN_SPEECH_MS,
                                     VAD_MIN_NOISE_MS);
    if (!s_vad_data) {
        ESP_LOGE(TAG, "Failed to create VADNet instance for %s", s_model_name);
        esp_srmodel_deinit(s_models);
        s_models = NULL;
        s_model_name = NULL;
        s_vad_iface = NULL;
        return ESP_FAIL;
    }

    s_chunk_samples = s_vad_iface->get_samp_chunksize(s_vad_data);
    if (s_chunk_samples <= 0) {
        ESP_LOGE(TAG, "Invalid VADNet chunk size: %d", s_chunk_samples);
        s_vad_iface->destroy(s_vad_data);
        s_vad_data = NULL;
        esp_srmodel_deinit(s_models);
        s_models = NULL;
        s_model_name = NULL;
        s_vad_iface = NULL;
        return ESP_FAIL;
    }

    s_ready = true;
    ESP_LOGI(TAG, "VADNet ready: model=%s, mode=%d, chunk=%d samples, silence=%lu ms",
             s_model_name, s_vad_mode, s_chunk_samples, (unsigned long)s_silence_ms);
    return ESP_OK;
}

bool vad_recorder_is_ready(void)
{
    return s_ready && s_vad_iface && s_vad_data && s_chunk_samples > 0;
}

const char *vad_recorder_get_model_name(void)
{
    return s_model_name ? s_model_name : "none";
}

int vad_recorder_get_mode(void)
{
    return s_vad_mode;
}

esp_err_t vad_recorder_set_mode(int mode)
{
    if (mode < VAD_MODE_0 || mode > VAD_MODE_4) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_ready || !s_vad_iface || !s_model_name) {
        s_vad_mode = mode;
        return ESP_OK;
    }
    if (mode == s_vad_mode && s_vad_data) {
        return ESP_OK;
    }

    int prev_mode = s_vad_mode;
    if (s_vad_data) {
        s_vad_iface->destroy(s_vad_data);
        s_vad_data = NULL;
    }

    s_vad_data = s_vad_iface->create(s_model_name,
                                     (vad_mode_t)mode,
                                     1,
                                     VAD_MIN_SPEECH_MS,
                                     VAD_MIN_NOISE_MS);
    if (!s_vad_data) {
        s_vad_data = s_vad_iface->create(s_model_name,
                                         (vad_mode_t)prev_mode,
                                         1,
                                         VAD_MIN_SPEECH_MS,
                                         VAD_MIN_NOISE_MS);
        if (!s_vad_data) {
            s_ready = false;
        }
        return ESP_FAIL;
    }

    s_vad_mode = mode;
    s_chunk_samples = s_vad_iface->get_samp_chunksize(s_vad_data);
    if (s_chunk_samples <= 0) {
        s_ready = false;
        return ESP_FAIL;
    }
    return ESP_OK;
}

uint32_t vad_recorder_get_silence_ms(void)
{
    return s_silence_ms;
}

esp_err_t vad_recorder_set_silence_ms(uint32_t ms)
{
    if (ms < VAD_MIN_SILENCE_MS || ms > VAD_MAX_SILENCE_MS) {
        return ESP_ERR_INVALID_ARG;
    }
    s_silence_ms = ms;
    return ESP_OK;
}

vad_capture_status_t vad_recorder_capture(int16_t *out_pcm,
                                          size_t max_samples,
                                          uint32_t no_speech_timeout_ms,
                                          vad_state_cb_t on_state,
                                          void *user_ctx,
                                          vad_capture_result_t *out_result)
{
    vad_capture_result_t res = {
        .status = VAD_CAPTURE_ERROR,
        .sample_count = 0,
        .duration_ms = 0,
        .peak_abs = 0,
        .stop_reason = "error",
    };

    if (!vad_recorder_is_ready() || !out_pcm || max_samples == 0) {
        if (out_result) {
            *out_result = res;
        }
        return res.status;
    }

    size_t chunk_samples = (size_t)s_chunk_samples;
    size_t preroll_cap = (BOARD_AUDIO_INPUT_SAMPLE_RATE * VAD_PREROLL_MS) / 1000U;
    if (preroll_cap < chunk_samples) {
        preroll_cap = chunk_samples;
    }

    int16_t *chunk_buf = heap_caps_malloc(chunk_samples * sizeof(int16_t),
                                          MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!chunk_buf) {
        chunk_buf = malloc(chunk_samples * sizeof(int16_t));
    }
    int16_t *preroll_buf = alloc_buf_prefer_psram(preroll_cap * sizeof(int16_t));
    if (!chunk_buf || !preroll_buf) {
        free(chunk_buf);
        free(preroll_buf);
        if (out_result) {
            *out_result = res;
        }
        return res.status;
    }

    if (board_audio_enable_input(true) != ESP_OK) {
        free(chunk_buf);
        free(preroll_buf);
        if (out_result) {
            *out_result = res;
        }
        return res.status;
    }

    /* Discard microphone startup pop/transient before feeding VADNet. */
    size_t discard_target = (BOARD_AUDIO_INPUT_SAMPLE_RATE * VAD_TRANSIENT_DISCARD_MS) / 1000U;
    size_t discarded = 0;
    while (discarded < discard_target) {
        if (!read_exact_chunk(chunk_buf, chunk_samples)) {
            break;
        }
        discarded += chunk_samples;
    }

    s_vad_iface->clean(s_vad_data);
    board_button_debounce_reset();

    uint32_t chunk_ms = (uint32_t)((chunk_samples * 1000ULL) / BOARD_AUDIO_INPUT_SAMPLE_RATE);
    if (chunk_ms == 0) {
        chunk_ms = 1;
    }

    bool saw_initial_release = !board_button_is_pressed_raw();
    bool speech_started = false;
    size_t preroll_write = 0;
    size_t preroll_len = 0;
    size_t recorded = 0;
    size_t last_speech_end = 0;
    int32_t peak = 0;
    uint32_t wait_ms = 0;
    uint32_t silence_ms = 0;

    while (true) {
        bool pressed = false;
        bool changed = false;
        board_button_poll_debounced(&pressed, &changed);

        if (!saw_initial_release) {
            if (!pressed) {
                saw_initial_release = true;
            }
        } else if (changed && pressed) {
            if (speech_started) {
                res.status = VAD_CAPTURE_OK;
                res.stop_reason = "button";
            } else {
                res.status = VAD_CAPTURE_NO_SPEECH;
                res.stop_reason = "cancelled";
            }
            break;
        }

        if (!read_exact_chunk(chunk_buf, chunk_samples)) {
            if (speech_started) {
                res.status = VAD_CAPTURE_OK;
                res.stop_reason = "io_end";
            } else {
                res.status = VAD_CAPTURE_ERROR;
                res.stop_reason = "io_error";
            }
            break;
        }

        vad_state_t st = s_vad_iface->detect(s_vad_data, chunk_buf);

        if (!speech_started) {
            for (size_t i = 0; i < chunk_samples; i++) {
                preroll_buf[preroll_write] = chunk_buf[i];
                preroll_write = (preroll_write + 1U) % preroll_cap;
                if (preroll_len < preroll_cap) {
                    preroll_len++;
                }
            }
            wait_ms += chunk_ms;

            if (st == VAD_SPEECH) {
                speech_started = true;
                size_t copy_len = (preroll_len <= max_samples) ? preroll_len : max_samples;
                size_t read_idx = (preroll_write + preroll_cap - copy_len) % preroll_cap;
                for (size_t i = 0; i < copy_len; i++) {
                    out_pcm[i] = preroll_buf[read_idx];
                    read_idx = (read_idx + 1U) % preroll_cap;
                }
                recorded = copy_len;
                last_speech_end = recorded;
                update_peak(out_pcm, recorded, &peak);
                if (on_state) {
                    on_state(true, user_ctx);
                }
                if (recorded >= max_samples) {
                    res.status = VAD_CAPTURE_OK;
                    res.stop_reason = "max_len";
                    break;
                }
            } else if (no_speech_timeout_ms > 0 && wait_ms >= no_speech_timeout_ms) {
                res.status = VAD_CAPTURE_NO_SPEECH;
                res.stop_reason = "timeout";
                break;
            }
        } else {
            size_t avail = max_samples - recorded;
            size_t to_copy = (chunk_samples <= avail) ? chunk_samples : avail;
            if (to_copy > 0) {
                memcpy(out_pcm + recorded, chunk_buf, to_copy * sizeof(int16_t));
                update_peak(out_pcm + recorded, to_copy, &peak);
                recorded += to_copy;
            }

            if (st == VAD_SPEECH) {
                silence_ms = 0;
                last_speech_end = recorded;
            } else {
                silence_ms += chunk_ms;
            }

            if (silence_ms >= s_silence_ms) {
                size_t tail_keep = (BOARD_AUDIO_INPUT_SAMPLE_RATE * VAD_TAIL_KEEP_MS) / 1000U;
                size_t min_keep = (BOARD_AUDIO_INPUT_SAMPLE_RATE * VAD_PREROLL_MS) / 1000U;
                size_t target_end = last_speech_end + tail_keep;
                if (target_end < min_keep) {
                    target_end = min_keep;
                }
                if (target_end < recorded) {
                    recorded = target_end;
                }
                res.status = VAD_CAPTURE_OK;
                res.stop_reason = "silence";
                break;
            }

            if (recorded >= max_samples) {
                res.status = VAD_CAPTURE_OK;
                res.stop_reason = "max_len";
                break;
            }
        }
    }

    board_audio_enable_input(false);
    free(chunk_buf);
    free(preroll_buf);

    if (res.status == VAD_CAPTURE_OK && recorded < (BOARD_AUDIO_INPUT_SAMPLE_RATE / 5U)) {
        res.status = VAD_CAPTURE_NO_SPEECH;
        res.stop_reason = "too_short";
    }

    res.sample_count = recorded;
    res.duration_ms = (uint32_t)((recorded * 1000ULL) / BOARD_AUDIO_INPUT_SAMPLE_RATE);
    res.peak_abs = peak;
    if (out_result) {
        *out_result = res;
    }
    return res.status;
}
