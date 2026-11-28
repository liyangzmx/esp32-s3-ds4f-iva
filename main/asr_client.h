#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef bool (*asr_abort_cb_t)(void *ctx);

typedef struct {
    uint32_t audio_ms;
    uint32_t elapsed_ms;
} asr_stats_t;

void asr_client_init(void);

void asr_client_set_api_key(const char *key);
bool asr_client_has_api_key(void);
const char *asr_client_get_resource_id(void);

/**
 * Recognize 16 kHz 16-bit signed mono PCM via DeepSeek ASR (POST /v1/tools/asr).
 * Encodes a 44-byte WAV header and streams multipart/form-data audio, returning the transcript in out_text.
 */
esp_err_t asr_client_recognize_pcm16k(const int16_t *pcm16k,
                                      size_t sample_count,
                                      char *out_text,
                                      size_t out_text_size,
                                      asr_abort_cb_t abort_cb,
                                      void *abort_ctx,
                                      char *err_buf,
                                      size_t err_buf_size,
                                      asr_stats_t *stats);

#ifdef __cplusplus
}
#endif
