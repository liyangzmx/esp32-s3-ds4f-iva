#include "tts_client.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sdkconfig.h"
#include "ai_client.h"
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"

#define DEEPSEEK_TTS_WS_BASE        "wss://api.deepseek.com/v1/tools/tts"
#define DEEPSEEK_TTS_DEFAULT_VOICE  "tide"

#define TTS_WS_BUF_SIZE             4096
#define TTS_PCM_SAMPLE_RATE         24000
#define TTS_RING_BUF_SIZE_PSRAM     (512 * 1024)
#define TTS_RING_BUF_SIZE_INTERNAL  (48 * 1024)
#define TTS_PREBUF_BYTES            (8 * 1024)
#define TTS_PLAY_CHUNK_BYTES        512

#define TTS_EVT_CONNECTED           BIT0
#define TTS_EVT_NET_DONE            BIT1
#define TTS_EVT_ERROR               BIT2
#define TTS_EVT_CLOSED              BIT3
#define TTS_EVT_PLAY_DONE           BIT4

#define WS_OPCODE_CONT              0x0
#define WS_OPCODE_TEXT              0x1
#define WS_OPCODE_BINARY            0x2
#define WS_OPCODE_CLOSE             0x8

static char s_tts_api_key[192];
static char s_tts_speaker[64] = DEEPSEEK_TTS_DEFAULT_VOICE;
static int s_tts_speech_rate = 0;
static tts_audio_sink_t s_audio_sink = {0};

struct tts_stream {
    esp_websocket_client_handle_t client;
    EventGroupHandle_t eg;
    StreamBufferHandle_t pcm_sb;
    StaticStreamBuffer_t sb_struct;
    uint8_t *psram_buf;

    int64_t t_start;
    uint8_t cur_op_code;

    atomic_bool aborted;
    atomic_bool producer_done;
    bool play_task_started;
    bool has_pushed_text;
    bool got_error;
    bool got_finished;

    esp_err_t playback_err;

    char meta_buf[512];
    char err_msg[256];
    size_t meta_pos;
    size_t audio_bytes;
    uint32_t audio_frames;
};

static const char *effective_api_key(void)
{
    if (s_tts_api_key[0] != '\0') {
        return s_tts_api_key;
    }
    const char *ai_key = ai_client_get_api_key();
    return (ai_key && ai_key[0] != '\0') ? ai_key : "";
}

static void push_pcm_to_ring(struct tts_stream *s, const uint8_t *data, size_t len)
{
    size_t offset = 0;
    while (offset < len && !atomic_load(&s->aborted)) {
        size_t space = xStreamBufferSpacesAvailable(s->pcm_sb);
        if (space == 0) {
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        size_t chunk = len - offset;
        if (chunk > space) {
            chunk = space;
        }
        size_t sent = xStreamBufferSend(s->pcm_sb, data + offset, chunk, pdMS_TO_TICKS(20));
        offset += sent;
    }
}

static void handle_text_json_event(struct tts_stream *s, const char *json_str)
{
    cJSON *json = cJSON_Parse(json_str);
    if (!json) {
        return;
    }

    cJSON *ev = cJSON_GetObjectItem(json, "event");
    cJSON *err_obj = cJSON_GetObjectItem(json, "error");
    cJSON *msg_obj = cJSON_GetObjectItem(json, "message");
    cJSON *code_obj = cJSON_GetObjectItem(json, "code");

    if (cJSON_IsString(ev) && ev->valuestring) {
        if (strcmp(ev->valuestring, "finish") == 0 ||
            strcmp(ev->valuestring, "done") == 0 ||
            strcmp(ev->valuestring, "completed") == 0) {
            bool is_err = false;
            if (cJSON_IsString(code_obj) && code_obj->valuestring &&
                strcmp(code_obj->valuestring, "success") != 0 &&
                strcmp(code_obj->valuestring, "0") != 0) {
                is_err = true;
            } else if (cJSON_IsNumber(code_obj) && code_obj->valueint != 0) {
                is_err = true;
            }
            if (is_err) {
                const char *msg = (cJSON_IsString(msg_obj) && msg_obj->valuestring)
                                      ? msg_obj->valuestring
                                      : "DeepSeek TTS returned error";
                snprintf(s->err_msg, sizeof(s->err_msg), "%s", msg);
                s->got_error = true;
                atomic_store(&s->producer_done, true);
                xEventGroupSetBits(s->eg, TTS_EVT_ERROR | TTS_EVT_NET_DONE);
            } else {
                s->got_finished = true;
                atomic_store(&s->producer_done, true);
                xEventGroupSetBits(s->eg, TTS_EVT_NET_DONE);
            }
            cJSON_Delete(json);
            return;
        }

        if (strcmp(ev->valuestring, "error") == 0) {
            const char *msg = NULL;
            if (cJSON_IsString(msg_obj) && msg_obj->valuestring) {
                msg = msg_obj->valuestring;
            } else if (cJSON_IsString(err_obj) && err_obj->valuestring) {
                msg = err_obj->valuestring;
            }
            snprintf(s->err_msg, sizeof(s->err_msg), "%s",
                     msg ? msg : json_str);
            s->got_error = true;
            atomic_store(&s->producer_done, true);
            xEventGroupSetBits(s->eg, TTS_EVT_ERROR | TTS_EVT_NET_DONE);
            cJSON_Delete(json);
            return;
        }
    }

    if (err_obj != NULL) {
        const char *msg = cJSON_IsString(err_obj) ? err_obj->valuestring : json_str;
        snprintf(s->err_msg, sizeof(s->err_msg), "%s", msg ? msg : "TTS error");
        s->got_error = true;
        atomic_store(&s->producer_done, true);
        xEventGroupSetBits(s->eg, TTS_EVT_ERROR | TTS_EVT_NET_DONE);
    }

    cJSON_Delete(json);
}

static void tts_ws_event_handler(void *handler_args,
                                 esp_event_base_t base,
                                 int32_t event_id,
                                 void *event_data)
{
    (void)base;
    struct tts_stream *s = (struct tts_stream *)handler_args;
    esp_websocket_event_data_t *data = (esp_websocket_event_data_t *)event_data;
    if (!s) {
        return;
    }

    switch (event_id) {
    case WEBSOCKET_EVENT_CONNECTED:
        xEventGroupSetBits(s->eg, TTS_EVT_CONNECTED);
        break;

    case WEBSOCKET_EVENT_DATA:
        if (!data) {
            break;
        }
        if (data->payload_offset == 0 && data->op_code != WS_OPCODE_CONT) {
            s->cur_op_code = data->op_code;
        }

        if (s->cur_op_code == WS_OPCODE_CLOSE) {
            atomic_store(&s->producer_done, true);
            xEventGroupSetBits(s->eg, TTS_EVT_CLOSED | TTS_EVT_NET_DONE);
            break;
        }

        if (s->cur_op_code == WS_OPCODE_BINARY && data->data_len > 0 && data->data_ptr) {
            if (!atomic_load(&s->aborted)) {
                push_pcm_to_ring(s, (const uint8_t *)data->data_ptr, (size_t)data->data_len);
                s->audio_bytes += (size_t)data->data_len;
                s->audio_frames++;
            }
        } else if (s->cur_op_code == WS_OPCODE_TEXT && data->data_len > 0 && data->data_ptr) {
            if (data->payload_offset == 0) {
                s->meta_pos = 0;
            }
            size_t avail = sizeof(s->meta_buf) - 1 - s->meta_pos;
            size_t copy_n = ((size_t)data->data_len < avail) ? (size_t)data->data_len : avail;
            if (copy_n > 0) {
                memcpy(s->meta_buf + s->meta_pos, data->data_ptr, copy_n);
                s->meta_pos += copy_n;
                s->meta_buf[s->meta_pos] = '\0';
            }
            if (data->payload_offset + data->data_len >= data->payload_len) {
                handle_text_json_event(s, s->meta_buf);
            }
        }
        break;

    case WEBSOCKET_EVENT_ERROR:
        if (data && data->error_handle.error_type == WEBSOCKET_ERROR_TYPE_TCP_TRANSPORT) {
            snprintf(s->err_msg, sizeof(s->err_msg), "WebSocket TLS/TCP transport error (status=%d)",
                     data->error_handle.esp_ws_handshake_status_code);
        } else if (s->err_msg[0] == '\0') {
            snprintf(s->err_msg, sizeof(s->err_msg), "WebSocket error");
        }
        s->got_error = true;
        atomic_store(&s->producer_done, true);
        xEventGroupSetBits(s->eg, TTS_EVT_ERROR | TTS_EVT_NET_DONE);
        break;

    case WEBSOCKET_EVENT_CLOSED:
    case WEBSOCKET_EVENT_DISCONNECTED:
        atomic_store(&s->producer_done, true);
        xEventGroupSetBits(s->eg, TTS_EVT_CLOSED | TTS_EVT_NET_DONE);
        break;

    default:
        break;
    }
}

static void tts_playback_task(void *arg)
{
    struct tts_stream *s = (struct tts_stream *)arg;
    uint8_t buf[TTS_PLAY_CHUNK_BYTES + 2];
    bool sink_started = false;
    bool have_carry = false;
    uint8_t carry = 0;

    while (!atomic_load(&s->aborted)) {
        size_t avail = xStreamBufferBytesAvailable(s->pcm_sb);
        if (avail >= TTS_PREBUF_BYTES || atomic_load(&s->producer_done)) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(15));
    }

    if (!atomic_load(&s->aborted) && xStreamBufferBytesAvailable(s->pcm_sb) > 0) {
        if (s_audio_sink.stream_start) {
            esp_err_t err = s_audio_sink.stream_start(TTS_PCM_SAMPLE_RATE, s_audio_sink.ctx);
            if (err != ESP_OK) {
                s->playback_err = err;
            } else {
                sink_started = true;
            }
        } else {
            sink_started = true;
        }
    }

    while (sink_started && !atomic_load(&s->aborted)) {
        size_t got = xStreamBufferReceive(s->pcm_sb, buf + 1, TTS_PLAY_CHUNK_BYTES, pdMS_TO_TICKS(50));
        if (got > 0) {
            const uint8_t *play_ptr = buf + 1;
            size_t total = got;
            if (have_carry) {
                buf[0] = carry;
                play_ptr = buf;
                total = got + 1;
                have_carry = false;
            }
            if ((total & 1U) != 0U) {
                carry = play_ptr[total - 1];
                have_carry = true;
                total--;
            }
            if (total >= 2 && s_audio_sink.stream_write_pcm16_mono) {
                esp_err_t werr = s_audio_sink.stream_write_pcm16_mono(
                    (const int16_t *)play_ptr, total / 2U, s_audio_sink.ctx);
                if (werr != ESP_OK) {
                    s->playback_err = werr;
                    break;
                }
            }
        } else if (atomic_load(&s->producer_done)) {
            break;
        }
    }

    if (sink_started && s_audio_sink.stream_stop) {
        s_audio_sink.stream_stop(s_audio_sink.ctx);
    }

    xEventGroupSetBits(s->eg, TTS_EVT_PLAY_DONE);
    vTaskDelete(NULL);
}

static esp_err_t wait_event_bits(struct tts_stream *s,
                                 EventBits_t target_bits,
                                 uint32_t timeout_ms,
                                 tts_abort_cb_t abort_cb,
                                 void *abort_ctx,
                                 EventBits_t *out_bits)
{
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000LL;
    while (1) {
        if (abort_cb && abort_cb(abort_ctx)) {
            atomic_store(&s->aborted, true);
            return ESP_ERR_INVALID_STATE;
        }
        EventBits_t bits = xEventGroupWaitBits(
            s->eg, target_bits | TTS_EVT_ERROR | TTS_EVT_CLOSED,
            pdFALSE, pdFALSE, pdMS_TO_TICKS(50));
        if (out_bits) {
            *out_bits = bits;
        }
        if (bits & target_bits) {
            return ESP_OK;
        }
        if (bits & (TTS_EVT_ERROR | TTS_EVT_CLOSED)) {
            return ESP_FAIL;
        }
        if (esp_timer_get_time() >= deadline) {
            return ESP_ERR_TIMEOUT;
        }
    }
}

static void stream_destroy_resources(struct tts_stream *s)
{
    if (!s) {
        return;
    }
    if (s->client) {
        esp_websocket_client_close(s->client, pdMS_TO_TICKS(1000));
        esp_websocket_client_destroy(s->client);
        s->client = NULL;
    }
    if (s->pcm_sb) {
        vStreamBufferDelete(s->pcm_sb);
        s->pcm_sb = NULL;
    }
    if (s->psram_buf) {
        heap_caps_free(s->psram_buf);
        s->psram_buf = NULL;
    }
    if (s->eg) {
        vEventGroupDelete(s->eg);
        s->eg = NULL;
    }
    free(s);
}

void tts_client_init(void)
{
    strncpy(s_tts_api_key, "", sizeof(s_tts_api_key) - 1);
    s_tts_api_key[0] = '\0';

    strncpy(s_tts_speaker, DEEPSEEK_TTS_DEFAULT_VOICE, sizeof(s_tts_speaker) - 1);
    s_tts_speaker[sizeof(s_tts_speaker) - 1] = '\0';

    s_tts_speech_rate = 0;
}

void tts_client_set_audio_sink(const tts_audio_sink_t *sink)
{
    if (sink) {
        s_audio_sink = *sink;
    } else {
        memset(&s_audio_sink, 0, sizeof(s_audio_sink));
    }
}

bool tts_client_has_audio_sink(void)
{
    if (!s_audio_sink.stream_write_pcm16_mono) {
        return false;
    }
    if (s_audio_sink.is_ready) {
        return s_audio_sink.is_ready(s_audio_sink.ctx);
    }
    return true;
}

void tts_client_set_api_key(const char *key)
{
    if (key) {
        strncpy(s_tts_api_key, key, sizeof(s_tts_api_key) - 1);
        s_tts_api_key[sizeof(s_tts_api_key) - 1] = '\0';
    }
}

bool tts_client_has_api_key(void)
{
    return effective_api_key()[0] != '\0';
}

const char *tts_client_get_api_key(void)
{
    return effective_api_key();
}

void tts_client_set_speaker(const char *speaker)
{
    if (speaker && speaker[0]) {
        strncpy(s_tts_speaker, speaker, sizeof(s_tts_speaker) - 1);
        s_tts_speaker[sizeof(s_tts_speaker) - 1] = '\0';
    }
}

const char *tts_client_get_speaker(void)
{
    return s_tts_speaker;
}

void tts_client_set_speech_rate(int rate)
{
    if (rate < -50) rate = -50;
    if (rate > 100) rate = 100;
    s_tts_speech_rate = rate;
}

int tts_client_get_speech_rate(void)
{
    return s_tts_speech_rate;
}

esp_err_t tts_stream_open(tts_stream_t **out_stream,
                          tts_abort_cb_t abort_cb,
                          void *abort_ctx,
                          char *err_buf,
                          size_t err_buf_size)
{
    if (out_stream) {
        *out_stream = NULL;
    }
    if (err_buf && err_buf_size > 0) {
        err_buf[0] = '\0';
    }
    if (!out_stream) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!tts_client_has_audio_sink()) {
        snprintf(err_buf, err_buf_size, "TTS audio output sink is not configured");
        return ESP_ERR_INVALID_STATE;
    }
    const char *api_key = effective_api_key();
    if (api_key[0] == '\0') {
        snprintf(err_buf, err_buf_size, "DeepSeek API key not set (set in portal or /dskey)");
        return ESP_ERR_INVALID_STATE;
    }

    struct tts_stream *s = calloc(1, sizeof(struct tts_stream));
    if (!s) {
        snprintf(err_buf, err_buf_size, "Out of memory allocating TTS session");
        return ESP_ERR_NO_MEM;
    }

    s->eg = xEventGroupCreate();
    if (!s->eg) {
        free(s);
        snprintf(err_buf, err_buf_size, "Out of memory creating event group");
        return ESP_ERR_NO_MEM;
    }

#if CONFIG_SPIRAM
    s->psram_buf = heap_caps_malloc(TTS_RING_BUF_SIZE_PSRAM, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s->psram_buf) {
        s->pcm_sb = xStreamBufferCreateStatic(TTS_RING_BUF_SIZE_PSRAM, 2, s->psram_buf, &s->sb_struct);
    }
#endif
    if (!s->pcm_sb) {
        if (s->psram_buf) {
            heap_caps_free(s->psram_buf);
            s->psram_buf = NULL;
        }
        s->pcm_sb = xStreamBufferCreate(TTS_RING_BUF_SIZE_INTERNAL, 2);
    }
    if (!s->pcm_sb) {
        stream_destroy_resources(s);
        snprintf(err_buf, err_buf_size, "Out of memory allocating TTS audio buffer");
        return ESP_ERR_NO_MEM;
    }

    char uri[256];
    snprintf(uri, sizeof(uri), "%s?voice_id=%s&format=pcm&filter_markdown=true",
             DEEPSEEK_TTS_WS_BASE, s_tts_speaker);

    char headers[256];
    snprintf(headers, sizeof(headers), "Authorization: Bearer %s\r\n", api_key);

    esp_websocket_client_config_t ws_cfg = {
        .uri = uri,
        .headers = headers,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = TTS_WS_BUF_SIZE,
        .task_stack = 8192,
        .disable_auto_reconnect = true,
        .network_timeout_ms = 15000,
    };

    s->t_start = esp_timer_get_time();
    s->client = esp_websocket_client_init(&ws_cfg);
    if (!s->client) {
        snprintf(err_buf, err_buf_size, "esp_websocket_client_init failed");
        stream_destroy_resources(s);
        return ESP_FAIL;
    }

    esp_websocket_register_events(s->client, WEBSOCKET_EVENT_ANY, tts_ws_event_handler, s);
    esp_err_t ret = esp_websocket_client_start(s->client);
    if (ret != ESP_OK) {
        snprintf(err_buf, err_buf_size, "WS start failed: %s", esp_err_to_name(ret));
        stream_destroy_resources(s);
        return ret;
    }

    EventBits_t bits = 0;
    ret = wait_event_bits(s, TTS_EVT_CONNECTED, 15000, abort_cb, abort_ctx, &bits);
    if (ret != ESP_OK) {
        if (ret != ESP_ERR_INVALID_STATE) {
            snprintf(err_buf, err_buf_size, "%s",
                     s->err_msg[0] ? s->err_msg : "DeepSeek TTS WebSocket connect failed");
        }
        stream_destroy_resources(s);
        return ret;
    }

    if (xTaskCreate(tts_playback_task, "tts_play", 4096, s, 6, NULL) != pdPASS) {
        snprintf(err_buf, err_buf_size, "Failed to start TTS playback task");
        stream_destroy_resources(s);
        return ESP_ERR_NO_MEM;
    }
    s->play_task_started = true;

    *out_stream = s;
    return ESP_OK;
}

esp_err_t tts_stream_push_text(tts_stream_t *stream,
                               const char *text,
                               size_t len,
                               char *err_buf,
                               size_t err_buf_size)
{
    if (err_buf && err_buf_size > 0) {
        err_buf[0] = '\0';
    }
    if (!stream || !text || len == 0) {
        return ESP_OK;
    }
    if (stream->got_error || atomic_load(&stream->aborted)) {
        if (stream->err_msg[0]) {
            snprintf(err_buf, err_buf_size, "%s", stream->err_msg);
        }
        return ESP_FAIL;
    }

    char *chunk = malloc(len + 1);
    if (!chunk) {
        snprintf(err_buf, err_buf_size, "Out of memory copying TTS text chunk");
        return ESP_ERR_NO_MEM;
    }
    memcpy(chunk, text, len);
    chunk[len] = '\0';

    cJSON *root = cJSON_CreateObject();
    if (!root) {
        free(chunk);
        return ESP_ERR_NO_MEM;
    }
    cJSON_AddStringToObject(root, "event", "text");
    cJSON_AddStringToObject(root, "text", chunk);
    char *payload = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    free(chunk);
    if (!payload) {
        return ESP_ERR_NO_MEM;
    }

    int sent = esp_websocket_client_send_text(stream->client, payload, (int)strlen(payload), pdMS_TO_TICKS(5000));
    free(payload);
    if (sent < 0) {
        snprintf(err_buf, err_buf_size, "Failed to send TTS text frame");
        return ESP_FAIL;
    }

    stream->has_pushed_text = true;
    return ESP_OK;
}

esp_err_t tts_stream_finish(tts_stream_t *stream,
                            tts_abort_cb_t abort_cb,
                            void *abort_ctx,
                            char *err_buf,
                            size_t err_buf_size,
                            tts_stats_t *stats)
{
    if (err_buf && err_buf_size > 0) {
        err_buf[0] = '\0';
    }
    if (!stream) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!stream->has_pushed_text) {
        tts_stream_abort(stream);
        return ESP_OK;
    }

    static const char finish_msg[] = "{\"event\":\"finish_text\"}";
    esp_websocket_client_send_text(stream->client, finish_msg, sizeof(finish_msg) - 1, pdMS_TO_TICKS(5000));

    EventBits_t bits = 0;
    esp_err_t ret = wait_event_bits(stream, TTS_EVT_NET_DONE, 30000, abort_cb, abort_ctx, &bits);
    if (ret == ESP_ERR_INVALID_STATE) {
        tts_stream_abort(stream);
        return ESP_ERR_INVALID_STATE;
    }

    atomic_store(&stream->producer_done, true);

    if (stream->play_task_started) {
        int64_t play_deadline = esp_timer_get_time() + 60000000LL;
        while (1) {
            if (abort_cb && abort_cb(abort_ctx)) {
                atomic_store(&stream->aborted, true);
                xEventGroupWaitBits(stream->eg, TTS_EVT_PLAY_DONE, pdFALSE, pdFALSE, pdMS_TO_TICKS(2000));
                stream_destroy_resources(stream);
                return ESP_ERR_INVALID_STATE;
            }
            EventBits_t pbits = xEventGroupWaitBits(stream->eg, TTS_EVT_PLAY_DONE,
                                                    pdFALSE, pdFALSE, pdMS_TO_TICKS(50));
            if (pbits & TTS_EVT_PLAY_DONE) {
                break;
            }
            if (esp_timer_get_time() >= play_deadline) {
                atomic_store(&stream->aborted, true);
                xEventGroupWaitBits(stream->eg, TTS_EVT_PLAY_DONE, pdFALSE, pdFALSE, pdMS_TO_TICKS(1000));
                break;
            }
        }
    }

    if (stats) {
        stats->audio_bytes = stream->audio_bytes;
        stats->audio_frames = stream->audio_frames;
        stats->elapsed_ms = (uint32_t)((esp_timer_get_time() - stream->t_start) / 1000ULL);
    }

    esp_err_t final_err = ESP_OK;
    if (stream->got_error) {
        snprintf(err_buf, err_buf_size, "%s",
                 stream->err_msg[0] ? stream->err_msg : "DeepSeek TTS failed");
        final_err = ESP_FAIL;
    } else if (stream->playback_err != ESP_OK) {
        snprintf(err_buf, err_buf_size, "Audio sink error: %s", esp_err_to_name(stream->playback_err));
        final_err = stream->playback_err;
    } else if (ret == ESP_ERR_TIMEOUT && stream->audio_bytes == 0) {
        snprintf(err_buf, err_buf_size, "DeepSeek TTS timeout (no audio received)");
        final_err = ESP_ERR_TIMEOUT;
    } else if (stream->audio_bytes == 0 && !stream->got_finished) {
        snprintf(err_buf, err_buf_size, "%s",
                 stream->err_msg[0] ? stream->err_msg : "DeepSeek TTS connection closed without audio");
        final_err = ESP_FAIL;
    }

    stream_destroy_resources(stream);
    return final_err;
}

void tts_stream_abort(tts_stream_t *stream)
{
    if (!stream) {
        return;
    }
    atomic_store(&stream->aborted, true);
    atomic_store(&stream->producer_done, true);
    if (stream->play_task_started && stream->eg) {
        xEventGroupWaitBits(stream->eg, TTS_EVT_PLAY_DONE, pdFALSE, pdFALSE, pdMS_TO_TICKS(2000));
    }
    stream_destroy_resources(stream);
}

esp_err_t tts_client_speak(const char *text,
                           tts_abort_cb_t abort_cb,
                           void *abort_ctx,
                           char *err_buf,
                           size_t err_buf_size,
                           tts_stats_t *stats)
{
    if (!text || text[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    tts_stream_t *stream = NULL;
    esp_err_t err = tts_stream_open(&stream, abort_cb, abort_ctx, err_buf, err_buf_size);
    if (err != ESP_OK) {
        return err;
    }
    err = tts_stream_push_text(stream, text, strlen(text), err_buf, err_buf_size);
    if (err != ESP_OK) {
        tts_stream_abort(stream);
        return err;
    }
    return tts_stream_finish(stream, abort_cb, abort_ctx, err_buf, err_buf_size, stats);
}
