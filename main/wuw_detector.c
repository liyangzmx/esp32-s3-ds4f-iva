#include "wuw_detector.h"

#include <math.h>
#include <string.h>
#include "board_audio.h"
#include "board_config.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mn_iface.h"
#include "esp_mn_models.h"
#include "esp_mn_speech_commands.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "model_path.h"

static const char *TAG = "wuw_detector";

#define WUW_DEFAULT_WORD "xiao li xiao li"
#define WUW_DEFAULT_THRESHOLD 0.25f
#define WUW_DURATION_MS 3000
#define WUW_TRANSIENT_DISCARD_MS 100U
#define WUW_TASK_STACK 8192
#define WUW_TASK_PRIO 4
#define WUW_TASK_CORE 1
#define WUW_WORD_MAX_LEN 60U

#define WUW_BIT_RUN (1U << 0)
#define WUW_BIT_PAUSED (1U << 1)

static SemaphoreHandle_t s_lock = NULL;
static EventGroupHandle_t s_eg = NULL;
static TaskHandle_t s_task = NULL;

static srmodel_list_t *s_models = NULL;
static char *s_mn_name = NULL;
static const esp_mn_iface_t *s_mn_iface = NULL;
static model_iface_data_t *s_mn_data = NULL;
static int s_chunk_samples = 0;
static int16_t *s_chunk_buf = NULL;

static char s_word[WUW_WORD_MAX_LEN + 1] = WUW_DEFAULT_WORD;
static float s_threshold = WUW_DEFAULT_THRESHOLD;
static float s_last_prob = 0.0f;

static bool s_ready = false;
static bool s_user_enabled = false;
static volatile bool s_paused = true;
static bool s_detected = false;

static bool read_chunk_interruptible(int16_t *dst, size_t chunk_samples)
{
    size_t filled = 0;
    int empty_reads = 0;

    while (filled < chunk_samples) {
        if (s_paused || !s_user_enabled) {
            return false;
        }
        int got = board_audio_read(dst + filled, chunk_samples - filled, 40);
        if (got > 0) {
            filled += (size_t)got;
            empty_reads = 0;
        } else {
            empty_reads++;
            if (empty_reads >= 25) {
                return false;
            }
        }
    }
    return true;
}

static bool validate_pinyin_word(const char *pinyin)
{
    if (!pinyin || pinyin[0] == '\0') {
        return false;
    }
    size_t len = strlen(pinyin);
    if (len < 2 || len > WUW_WORD_MAX_LEN) {
        return false;
    }
    bool has_letter = false;
    for (size_t i = 0; i < len; i++) {
        char c = pinyin[i];
        if (c >= 'a' && c <= 'z') {
            has_letter = true;
        } else if (c != ' ') {
            return false;
        }
    }
    return has_letter;
}

static void wuw_task(void *arg)
{
    (void)arg;
    size_t chunk_samples = (size_t)s_chunk_samples;
    size_t discard_target = (BOARD_AUDIO_INPUT_SAMPLE_RATE * WUW_TRANSIENT_DISCARD_MS) / 1000U;

    while (1) {
        xEventGroupWaitBits(s_eg, WUW_BIT_RUN, pdFALSE, pdFALSE, portMAX_DELAY);

        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool should_run = s_ready && s_user_enabled && !s_paused;
        if (!should_run) {
            xEventGroupClearBits(s_eg, WUW_BIT_RUN);
            xEventGroupSetBits(s_eg, WUW_BIT_PAUSED);
        }
        xSemaphoreGive(s_lock);

        if (!should_run) {
            continue;
        }

        xEventGroupClearBits(s_eg, WUW_BIT_PAUSED);

        if (board_audio_enable_input(true) != ESP_OK) {
            xEventGroupSetBits(s_eg, WUW_BIT_PAUSED);
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        size_t discarded = 0;
        while (discarded < discard_target && !s_paused && s_user_enabled) {
            if (!read_chunk_interruptible(s_chunk_buf, chunk_samples)) {
                break;
            }
            discarded += chunk_samples;
        }

        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (s_mn_iface && s_mn_data) {
            s_mn_iface->clean(s_mn_data);
        }
        xSemaphoreGive(s_lock);

        while (!s_paused && s_user_enabled) {
            if (!read_chunk_interruptible(s_chunk_buf, chunk_samples)) {
                if (!s_paused && s_user_enabled) {
                    vTaskDelay(pdMS_TO_TICKS(20));
                }
                continue;
            }

            xSemaphoreTake(s_lock, portMAX_DELAY);
            if (!s_paused && s_user_enabled && s_mn_iface && s_mn_data) {
                esp_mn_state_t st = s_mn_iface->detect(s_mn_data, s_chunk_buf);
                if (st == ESP_MN_STATE_DETECTED) {
                    esp_mn_results_t *res = s_mn_iface->get_results(s_mn_data);
                    if (res && res->num > 0) {
                        s_last_prob = res->prob[0];
                        s_detected = true;
                        s_paused = true;
                    }
                    s_mn_iface->clean(s_mn_data);
                } else if (st == ESP_MN_STATE_TIMEOUT) {
                    s_mn_iface->clean(s_mn_data);
                }
            }
            xSemaphoreGive(s_lock);
        }

        board_audio_enable_input(false);

        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (s_paused || !s_user_enabled) {
            xEventGroupClearBits(s_eg, WUW_BIT_RUN);
        }
        xEventGroupSetBits(s_eg, WUW_BIT_PAUSED);
        xSemaphoreGive(s_lock);
    }
}

esp_err_t wuw_detector_init(void)
{
    if (s_ready) {
        return ESP_OK;
    }

    s_lock = xSemaphoreCreateMutex();
    s_eg = xEventGroupCreate();
    if (!s_lock || !s_eg) {
        return ESP_ERR_NO_MEM;
    }
    xEventGroupSetBits(s_eg, WUW_BIT_PAUSED);

    s_models = esp_srmodel_init("model");
    if (!s_models) {
        ESP_LOGE(TAG, "Failed to init SR models from 'model' partition");
        return ESP_FAIL;
    }

    s_mn_name = esp_srmodel_filter(s_models, ESP_MN_PREFIX, ESP_MN_CHINESE);
    if (!s_mn_name) {
        s_mn_name = esp_srmodel_filter(s_models, ESP_MN_PREFIX, NULL);
    }
    if (!s_mn_name) {
        ESP_LOGE(TAG, "No MultiNet model found in 'model' partition");
        esp_srmodel_deinit_with_refcount(s_models);
        s_models = NULL;
        return ESP_ERR_NOT_FOUND;
    }

    s_mn_iface = esp_mn_handle_from_name(s_mn_name);
    if (!s_mn_iface) {
        ESP_LOGE(TAG, "Failed to get MultiNet handle for %s", s_mn_name);
        esp_srmodel_deinit_with_refcount(s_models);
        s_models = NULL;
        s_mn_name = NULL;
        return ESP_FAIL;
    }

    s_mn_data = s_mn_iface->create(s_mn_name, WUW_DURATION_MS);
    if (!s_mn_data) {
        ESP_LOGE(TAG, "Failed to create MultiNet instance for %s", s_mn_name);
        esp_srmodel_deinit_with_refcount(s_models);
        s_models = NULL;
        s_mn_name = NULL;
        s_mn_iface = NULL;
        return ESP_FAIL;
    }

    s_chunk_samples = s_mn_iface->get_samp_chunksize(s_mn_data);
    if (s_chunk_samples <= 0) {
        ESP_LOGE(TAG, "Invalid MultiNet chunk size: %d", s_chunk_samples);
        s_mn_iface->destroy(s_mn_data);
        s_mn_data = NULL;
        esp_srmodel_deinit_with_refcount(s_models);
        s_models = NULL;
        s_mn_name = NULL;
        s_mn_iface = NULL;
        return ESP_FAIL;
    }

    s_mn_iface->set_det_threshold(s_mn_data, s_threshold);

    if (esp_mn_commands_alloc(s_mn_iface, s_mn_data) != ESP_OK) {
        ESP_LOGE(TAG, "esp_mn_commands_alloc failed");
        s_mn_iface->destroy(s_mn_data);
        s_mn_data = NULL;
        esp_srmodel_deinit_with_refcount(s_models);
        s_models = NULL;
        s_mn_name = NULL;
        s_mn_iface = NULL;
        return ESP_FAIL;
    }

    esp_mn_commands_clear();
    esp_mn_commands_add(1, s_word);
    esp_mn_error_t *mn_err = esp_mn_commands_update();
    if (mn_err != NULL) {
        ESP_LOGE(TAG, "Failed to register wake word '%s' (err num=%d)", s_word, mn_err->num);
        esp_mn_commands_free();
        s_mn_iface->destroy(s_mn_data);
        s_mn_data = NULL;
        esp_srmodel_deinit_with_refcount(s_models);
        s_models = NULL;
        s_mn_name = NULL;
        s_mn_iface = NULL;
        return ESP_ERR_INVALID_ARG;
    }

    s_chunk_buf = heap_caps_malloc((size_t)s_chunk_samples * sizeof(int16_t),
                                   MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!s_chunk_buf) {
        s_chunk_buf = malloc((size_t)s_chunk_samples * sizeof(int16_t));
    }
    if (!s_chunk_buf) {
        esp_mn_commands_free();
        s_mn_iface->destroy(s_mn_data);
        s_mn_data = NULL;
        esp_srmodel_deinit_with_refcount(s_models);
        s_models = NULL;
        s_mn_name = NULL;
        s_mn_iface = NULL;
        return ESP_ERR_NO_MEM;
    }

    s_ready = true;
    s_user_enabled = true;
    s_paused = true;
    s_detected = false;

    BaseType_t ok = xTaskCreatePinnedToCore(wuw_task,
                                            "wuw_task",
                                            WUW_TASK_STACK,
                                            NULL,
                                            WUW_TASK_PRIO,
                                            &s_task,
                                            WUW_TASK_CORE);
    if (ok != pdPASS) {
        s_ready = false;
        s_user_enabled = false;
        free(s_chunk_buf);
        s_chunk_buf = NULL;
        esp_mn_commands_free();
        s_mn_iface->destroy(s_mn_data);
        s_mn_data = NULL;
        esp_srmodel_deinit_with_refcount(s_models);
        s_models = NULL;
        s_mn_name = NULL;
        s_mn_iface = NULL;
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "WuW ready: model=%s, word='%s', thr=%.2f, chunk=%d",
             s_mn_name, s_word, (double)s_threshold, s_chunk_samples);
    return ESP_OK;
}

bool wuw_detector_is_ready(void)
{
    return s_ready && s_mn_iface && s_mn_data;
}

bool wuw_detector_is_enabled(void)
{
    return s_ready && s_user_enabled;
}

void wuw_detector_pause(void)
{
    if (!s_ready || !s_lock || !s_eg) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_paused = true;
    xEventGroupClearBits(s_eg, WUW_BIT_RUN);
    xSemaphoreGive(s_lock);

    xEventGroupWaitBits(s_eg, WUW_BIT_PAUSED, pdFALSE, pdFALSE, pdMS_TO_TICKS(1000));
}

void wuw_detector_resume(void)
{
    if (!s_ready || !s_lock || !s_eg) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_user_enabled) {
        xSemaphoreGive(s_lock);
        return;
    }
    s_detected = false;
    s_paused = false;
    xEventGroupSetBits(s_eg, WUW_BIT_RUN);
    xSemaphoreGive(s_lock);
}

void wuw_detector_set_enabled(bool enable)
{
    if (!s_ready || !s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_user_enabled = enable;
    if (!enable) {
        s_detected = false;
    }
    xSemaphoreGive(s_lock);

    if (!enable) {
        wuw_detector_pause();
    }
}

bool wuw_detector_take_trigger(float *out_prob)
{
    if (!s_ready || !s_lock) {
        return false;
    }
    bool triggered = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_detected) {
        s_detected = false;
        triggered = true;
        if (out_prob) {
            *out_prob = s_last_prob;
        }
    }
    xSemaphoreGive(s_lock);
    return triggered;
}

const char *wuw_detector_get_model_name(void)
{
    return s_mn_name ? s_mn_name : "none";
}

const char *wuw_detector_get_word(void)
{
    return s_word;
}

float wuw_detector_get_threshold(void)
{
    return s_threshold;
}

esp_err_t wuw_detector_set_threshold(float threshold)
{
    if (!isfinite(threshold) || threshold < 0.05f || threshold > 0.95f) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_ready || !s_lock || !s_mn_iface || !s_mn_data) {
        s_threshold = threshold;
        return ESP_OK;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_threshold = threshold;
    s_mn_iface->set_det_threshold(s_mn_data, threshold);
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

esp_err_t wuw_detector_set_word(const char *pinyin)
{
    if (!validate_pinyin_word(pinyin)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_ready || !s_lock || !s_mn_iface || !s_mn_data) {
        return ESP_ERR_INVALID_STATE;
    }

    bool was_paused = s_paused;
    wuw_detector_pause();

    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_mn_commands_clear();
    esp_mn_commands_add(1, pinyin);
    esp_mn_error_t *mn_err = esp_mn_commands_update();
    if (mn_err != NULL) {
        esp_mn_commands_clear();
        esp_mn_commands_add(1, s_word);
        esp_mn_commands_update();
        xSemaphoreGive(s_lock);
        if (!was_paused && s_user_enabled) {
            wuw_detector_resume();
        }
        return ESP_ERR_INVALID_ARG;
    }

    strncpy(s_word, pinyin, WUW_WORD_MAX_LEN);
    s_word[WUW_WORD_MAX_LEN] = '\0';
    s_mn_iface->clean(s_mn_data);
    s_detected = false;
    xSemaphoreGive(s_lock);

    if (!was_paused && s_user_enabled) {
        wuw_detector_resume();
    }
    return ESP_OK;
}
