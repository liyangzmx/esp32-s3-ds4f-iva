#include "asr_client.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sdkconfig.h"
#include "ai_client.h"
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_timer.h"

#define DEEPSEEK_ASR_URL    "https://api.deepseek.com/v1/tools/asr"
#define ASR_BOUNDARY        "----ESP32S3DeepSeekASRBoundary"
#define ASR_TX_CHUNK_BYTES  4096

static char s_asr_api_key[192];

static const char *effective_api_key(void)
{
    if (s_asr_api_key[0] != '\0') {
        return s_asr_api_key;
    }
    const char *ai_key = ai_client_get_api_key();
    return (ai_key && ai_key[0] != '\0') ? ai_key : "";
}

static inline void put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
}

static inline void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static void fill_wav_header(uint8_t hdr[44], uint32_t sample_rate, uint32_t data_bytes)
{
    uint32_t riff_size = 36U + data_bytes;
    uint32_t byte_rate = sample_rate * 2U;

    memcpy(hdr + 0, "RIFF", 4);
    put_le32(hdr + 4, riff_size);
    memcpy(hdr + 8, "WAVE", 4);
    memcpy(hdr + 12, "fmt ", 4);
    put_le32(hdr + 16, 16U);
    put_le16(hdr + 20, 1U);         // PCM
    put_le16(hdr + 22, 1U);         // Mono
    put_le32(hdr + 24, sample_rate);
    put_le32(hdr + 28, byte_rate);
    put_le16(hdr + 32, 2U);         // Block align
    put_le16(hdr + 34, 16U);        // Bits per sample
    memcpy(hdr + 36, "data", 4);
    put_le32(hdr + 40, data_bytes);
}

static esp_err_t http_write_all(esp_http_client_handle_t client, const uint8_t *data, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        int w = esp_http_client_write(client, (const char *)(data + sent), (int)(len - sent));
        if (w <= 0) {
            return ESP_FAIL;
        }
        sent += (size_t)w;
    }
    return ESP_OK;
}

void asr_client_init(void)
{
    s_asr_api_key[0] = '\0';
}

void asr_client_set_api_key(const char *key)
{
    if (key) {
        strncpy(s_asr_api_key, key, sizeof(s_asr_api_key) - 1);
        s_asr_api_key[sizeof(s_asr_api_key) - 1] = '\0';
    }
}

bool asr_client_has_api_key(void)
{
    return effective_api_key()[0] != '\0';
}

const char *asr_client_get_resource_id(void)
{
    return "deepseek-asr";
}

esp_err_t asr_client_recognize_pcm16k(const int16_t *pcm16k,
                                      size_t sample_count,
                                      char *out_text,
                                      size_t out_text_size,
                                      asr_abort_cb_t abort_cb,
                                      void *abort_ctx,
                                      char *err_buf,
                                      size_t err_buf_size,
                                      asr_stats_t *stats)
{
    if (out_text && out_text_size > 0) {
        out_text[0] = '\0';
    }
    if (err_buf && err_buf_size > 0) {
        err_buf[0] = '\0';
    }
    if (!pcm16k || sample_count == 0 || !out_text || out_text_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    const char *api_key = effective_api_key();
    if (api_key[0] == '\0') {
        snprintf(err_buf, err_buf_size, "DeepSeek API key not set (set in portal or /dskey)");
        return ESP_ERR_INVALID_STATE;
    }

    int64_t t_start = esp_timer_get_time();
    uint32_t data_bytes = (uint32_t)(sample_count * sizeof(int16_t));
    uint8_t wav_hdr[44];
    fill_wav_header(wav_hdr, 16000U, data_bytes);

    static const char part_prefix[] =
        "--" ASR_BOUNDARY "\r\n"
        "Content-Disposition: form-data; name=\"file\"; filename=\"speech.wav\"\r\n"
        "Content-Type: audio/wav\r\n\r\n";
    static const char part_suffix[] =
        "\r\n--" ASR_BOUNDARY "--\r\n";

    size_t prefix_len = sizeof(part_prefix) - 1;
    size_t suffix_len = sizeof(part_suffix) - 1;
    size_t total_len = prefix_len + sizeof(wav_hdr) + (size_t)data_bytes + suffix_len;

    esp_http_client_config_t config = {
        .url = DEEPSEEK_ASR_URL,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 30000,
        .buffer_size = 2048,
        .buffer_size_tx = 2048,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        snprintf(err_buf, err_buf_size, "esp_http_client_init failed");
        return ESP_FAIL;
    }

    char auth[224];
    snprintf(auth, sizeof(auth), "Bearer %s", api_key);
    esp_http_client_set_header(client, "Authorization", auth);
    esp_http_client_set_header(client, "Content-Type", "multipart/form-data; boundary=" ASR_BOUNDARY);

    esp_err_t err = esp_http_client_open(client, (int)total_len);
    if (err != ESP_OK) {
        snprintf(err_buf, err_buf_size, "ASR HTTP connect failed: %s", esp_err_to_name(err));
        esp_http_client_cleanup(client);
        return err;
    }

    err = http_write_all(client, (const uint8_t *)part_prefix, prefix_len);
    if (err == ESP_OK) {
        err = http_write_all(client, wav_hdr, sizeof(wav_hdr));
    }

    const uint8_t *pcm_bytes = (const uint8_t *)pcm16k;
    size_t offset = 0;
    while (err == ESP_OK && offset < data_bytes) {
        if (abort_cb && abort_cb(abort_ctx)) {
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            return ESP_ERR_INVALID_STATE;
        }
        size_t chunk = data_bytes - offset;
        if (chunk > ASR_TX_CHUNK_BYTES) {
            chunk = ASR_TX_CHUNK_BYTES;
        }
        err = http_write_all(client, pcm_bytes + offset, chunk);
        offset += chunk;
    }

    if (err == ESP_OK) {
        err = http_write_all(client, (const uint8_t *)part_suffix, suffix_len);
    }

    if (err != ESP_OK) {
        snprintf(err_buf, err_buf_size, "ASR HTTP upload failed");
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return ESP_FAIL;
    }

    int64_t content_len = esp_http_client_fetch_headers(client);
    if (content_len < 0) {
        snprintf(err_buf, err_buf_size, "ASR HTTP fetch headers failed");
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return ESP_FAIL;
    }

    int status = esp_http_client_get_status_code(client);
    char *resp = calloc(1, 4096);
    if (!resp) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        snprintf(err_buf, err_buf_size, "Out of memory reading ASR response");
        return ESP_ERR_NO_MEM;
    }

    size_t total_read = 0;
    int r;
    while ((r = esp_http_client_read(client, resp + total_read, (int)(4095 - total_read))) > 0) {
        total_read += (size_t)r;
        if (total_read >= 4095) {
            break;
        }
    }
    resp[total_read] = '\0';

    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    if (status != 200) {
        snprintf(err_buf, err_buf_size, "HTTP %d: %s", status, resp[0] ? resp : "(empty)");
        free(resp);
        return ESP_FAIL;
    }

    cJSON *json = cJSON_Parse(resp);
    free(resp);
    if (!json) {
        snprintf(err_buf, err_buf_size, "Invalid JSON from DeepSeek ASR");
        return ESP_FAIL;
    }

    cJSON *text_item = cJSON_GetObjectItem(json, "text");
    if (cJSON_IsString(text_item) && text_item->valuestring) {
        strncpy(out_text, text_item->valuestring, out_text_size - 1);
        out_text[out_text_size - 1] = '\0';
    }
    cJSON_Delete(json);

    if (stats) {
        stats->audio_ms = (uint32_t)((sample_count * 1000ULL) / 16000ULL);
        stats->elapsed_ms = (uint32_t)((esp_timer_get_time() - t_start) / 1000ULL);
    }
    return ESP_OK;
}
