#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

typedef bool (*tts_abort_cb_t)(void *ctx);

typedef struct {
    bool (*is_ready)(void *ctx);
    esp_err_t (*stream_start)(uint32_t sample_rate_hz, void *ctx);
    esp_err_t (*stream_write_pcm16_mono)(const int16_t *samples, size_t sample_count, void *ctx);
    esp_err_t (*stream_stop)(void *ctx);
    void *ctx;
} tts_audio_sink_t;

typedef struct {
    size_t audio_bytes;
    uint32_t audio_frames;
    uint32_t elapsed_ms;
} tts_stats_t;

typedef struct tts_stream tts_stream_t;

void tts_client_init(void);

void tts_client_set_audio_sink(const tts_audio_sink_t *sink);
bool tts_client_has_audio_sink(void);

void tts_client_set_api_key(const char *key);
bool tts_client_has_api_key(void);
const char *tts_client_get_api_key(void);

void tts_client_set_speaker(const char *speaker);
const char *tts_client_get_speaker(void);

void tts_client_set_speech_rate(int rate);
int tts_client_get_speech_rate(void);

/**
 * Open a bidirectional streaming TTS session (DeepSeek wss://api.deepseek.com/v1/tools/tts).
 * Text chunks can then be pushed incrementally via tts_stream_push_text().
 */
esp_err_t tts_stream_open(tts_stream_t **out_stream,
                          tts_abort_cb_t abort_cb,
                          void *abort_ctx,
                          char *err_buf,
                          size_t err_buf_size);

/**
 * Push a UTF-8 text chunk to an open TTS stream.
 */
esp_err_t tts_stream_push_text(tts_stream_t *stream,
                               const char *text,
                               size_t len,
                               char *err_buf,
                               size_t err_buf_size);

/**
 * Signal end of text (finish_session), wait for remaining audio to
 * finish streaming and playing, and free the stream handle.
 */
esp_err_t tts_stream_finish(tts_stream_t *stream,
                            tts_abort_cb_t abort_cb,
                            void *abort_ctx,
                            char *err_buf,
                            size_t err_buf_size,
                            tts_stats_t *stats);

/**
 * Immediately abort and free an open TTS stream (e.g. on Ctrl+C or LLM error).
 */
void tts_stream_abort(tts_stream_t *stream);

/**
 * Convenience single-shot TTS wrapper using the bidirectional streaming API.
 */
esp_err_t tts_client_speak(const char *text,
                           tts_abort_cb_t abort_cb,
                           void *abort_ctx,
                           char *err_buf,
                           size_t err_buf_size,
                           tts_stats_t *stats);
