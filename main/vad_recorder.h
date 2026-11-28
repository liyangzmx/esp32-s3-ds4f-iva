#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    VAD_CAPTURE_OK = 0,
    VAD_CAPTURE_NO_SPEECH,
    VAD_CAPTURE_ERROR,
} vad_capture_status_t;

typedef struct {
    vad_capture_status_t status;
    size_t sample_count;
    uint32_t duration_ms;
    int32_t peak_abs;
    const char *stop_reason;
} vad_capture_result_t;

typedef void (*vad_state_cb_t)(bool speech_active, void *user_ctx);

esp_err_t vad_recorder_init(void);
bool vad_recorder_is_ready(void);
const char *vad_recorder_get_model_name(void);

int vad_recorder_get_mode(void);
esp_err_t vad_recorder_set_mode(int mode);

uint32_t vad_recorder_get_silence_ms(void);
esp_err_t vad_recorder_set_silence_ms(uint32_t ms);

vad_capture_status_t vad_recorder_capture(int16_t *out_pcm,
                                          size_t max_samples,
                                          uint32_t no_speech_timeout_ms,
                                          vad_state_cb_t on_state,
                                          void *user_ctx,
                                          vad_capture_result_t *out_result);

#ifdef __cplusplus
}
#endif
