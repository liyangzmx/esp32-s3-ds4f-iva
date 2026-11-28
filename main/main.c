#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdbool.h>
#include <math.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"

#include "esp_system.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "nvs_flash.h"
#include "driver/uart.h"

#include "ai_client.h"
#include "rgb_led.h"
#include "tts_client.h"
#include "asr_client.h"
#include "vad_recorder.h"
#include "wuw_detector.h"
#include "wifi_config.h"
#include "board_config.h"
#include "board_audio.h"
#include "board_oled.h"
#include "board_button.h"

#if CONFIG_IDF_TARGET_ESP32S3
#define AGENT_CHIP_NAME     "ESP32-S3"
#elif CONFIG_IDF_TARGET_ESP32
#define AGENT_CHIP_NAME     "ESP32"
#else
#define AGENT_CHIP_NAME     CONFIG_IDF_TARGET
#endif

#define AGENT_UART_PORT     UART_NUM_0
#define AGENT_UART_RX_BUF   4096
#define INPUT_LINE_MAX      2048

#define WIFI_CONNECTED_BIT  BIT0
#define WIFI_FAIL_BIT       BIT1

static EventGroupHandle_t s_wifi_event_group;
static int s_retry_num = 0;
static char s_ip_str[20] = "0.0.0.0";
static bool s_wifi_connected = false;
static bool s_wifi_stack_ready = false;
static bool s_wifi_portal_active = false;
static char s_active_ssid[33] = "";
static bool s_wifi_from_nvs = false;
static bool s_using_nvs_deepseek = false;
static bool s_voice_auto_tts = true;

static void uart_write_str(const char *s, size_t len)
{
    if (s && len > 0) {
        uart_write_bytes(AGENT_UART_PORT, s, len);
    }
}

static void uart_printf(const char *fmt, ...)
{
    char buf[512];
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    if (n > 0) {
        size_t len = (n < (int)sizeof(buf)) ? (size_t)n : (sizeof(buf) - 1);
        uart_write_bytes(AGENT_UART_PORT, buf, len);
    }
}

static void uart_write_crlf_converted(const char *text, size_t len)
{
    size_t start = 0;
    for (size_t i = 0; i < len; i++) {
        if (text[i] == '\n') {
            if (i > start) {
                uart_write_str(text + start, i - start);
            }
            if (i == 0 || text[i - 1] != '\r') {
                uart_write_str("\r\n", 2);
            } else {
                uart_write_str("\n", 1);
            }
            start = i + 1;
        }
    }
    if (start < len) {
        uart_write_str(text + start, len - start);
    }
}

static uint8_t s_last_wifi_disc_reason = 0;

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    if (s_wifi_portal_active) {
        return;
    }
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *disc = (wifi_event_sta_disconnected_t *)event_data;
        s_last_wifi_disc_reason = disc ? disc->reason : 0;
        s_wifi_connected = false;
        if (s_retry_num < CONFIG_AGENT_WIFI_MAX_RETRY) {
            s_retry_num++;
            esp_wifi_connect();
        } else {
            xEventGroupSetBits(s_wifi_event_group, WIFI_FAIL_BIT);
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        snprintf(s_ip_str, sizeof(s_ip_str), IPSTR, IP2STR(&event->ip_info.ip));
        s_retry_num = 0;
        s_wifi_connected = true;
        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
    }
}

static void ensure_wifi_stack_init(void)
{
    if (s_wifi_stack_ready) {
        return;
    }
    s_wifi_event_group = xEventGroupCreate();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    esp_netif_create_default_wifi_ap();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));

    esp_event_handler_instance_t instance_any_id;
    esp_event_handler_instance_t instance_got_ip;
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT,
                                                        ESP_EVENT_ANY_ID,
                                                        &wifi_event_handler,
                                                        NULL,
                                                        &instance_any_id));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT,
                                                        IP_EVENT_STA_GOT_IP,
                                                        &wifi_event_handler,
                                                        NULL,
                                                        &instance_got_ip));
    s_wifi_stack_ready = true;
}

static bool wifi_init_sta(const char *ssid, const char *pass)
{
    if (!ssid || ssid[0] == '\0') {
        return false;
    }
    ensure_wifi_stack_init();
    s_wifi_portal_active = false;
    s_wifi_connected = false;
    s_retry_num = 0;
    s_last_wifi_disc_reason = 0;
    xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT);

    wifi_config_t wifi_config = {
        .sta = {
            .threshold.authmode = (pass && pass[0]) ? WIFI_AUTH_WPA_WPA2_PSK : WIFI_AUTH_OPEN,
            .sae_pwe_h2e = WPA3_SAE_PWE_BOTH,
#ifdef CONFIG_ESP_WIFI_WPA3_COMPATIBLE_SUPPORT
            .disable_wpa3_compatible_mode = 0,
#endif
        },
    };
    strncpy((char *)wifi_config.sta.ssid, ssid, sizeof(wifi_config.sta.ssid) - 1);
    if (pass && pass[0]) {
        strncpy((char *)wifi_config.sta.password, pass, sizeof(wifi_config.sta.password) - 1);
    }

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    EventBits_t bits = xEventGroupWaitBits(s_wifi_event_group,
                                           WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
                                           pdFALSE,
                                           pdFALSE,
                                           pdMS_TO_TICKS(15000));
    if ((bits & WIFI_CONNECTED_BIT) == 0) {
        esp_wifi_disconnect();
        uart_printf("[WARN] Wi-Fi connect failed (retries=%d, last_reason=%u).\r\n",
                    s_retry_num, (unsigned)s_last_wifi_disc_reason);
        return false;
    }
    return true;
}

static void enter_wifi_portal_mode(bool require_ds_token)
{
    wuw_detector_pause();
    ensure_wifi_stack_init();
    s_wifi_portal_active = true;
    s_wifi_connected = false;
    wifi_config_start_portal(require_ds_token);
}

static bool check_uart_abort(void *ctx);

typedef struct {
    bool in_reasoning;
    bool printed_ai_header;
    bool is_voice;
    bool tts_enabled;
    bool tts_failed;
    tts_stream_t *tts;
    char tts_buf[192];
    size_t tts_buf_len;
    char tts_err[128];
} stream_ui_state_t;

static bool buf_is_whitespace_only(const char *buf, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        char c = buf[i];
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
            return false;
        }
    }
    return true;
}

static bool ends_with_clause_punct(const char *buf, size_t len)
{
    if (len == 0) {
        return false;
    }
    char last = buf[len - 1];
    if (last == '\n' || last == '.' || last == '!' || last == '?' ||
        last == ';' || last == ',' || last == ':') {
        return true;
    }
    if (len >= 3) {
        const unsigned char *u = (const unsigned char *)(buf + len - 3);
        // UTF-8: 。(E3 80 82), 、(E3 80 81), ！(EF BC 81), ，(EF BC 8C), ：(EF BC 9A), ；(EF BC 9B), ？(EF BC 9F)
        if (u[0] == 0xE3 && u[1] == 0x80 && (u[2] == 0x82 || u[2] == 0x81)) {
            return true;
        }
        if (u[0] == 0xEF && u[1] == 0xBC &&
            (u[2] == 0x81 || u[2] == 0x8C || u[2] == 0x9A || u[2] == 0x9B || u[2] == 0x9F)) {
            return true;
        }
    }
    return false;
}

static void tts_stream_flush_buf(stream_ui_state_t *st, bool force)
{
    if (!st->tts_enabled || st->tts_failed || st->tts_buf_len == 0) {
        return;
    }
    if (!force && !st->tts && buf_is_whitespace_only(st->tts_buf, st->tts_buf_len)) {
        return;
    }
    if (st->tts == NULL && buf_is_whitespace_only(st->tts_buf, st->tts_buf_len)) {
        st->tts_buf_len = 0;
        return;
    }

    if (!st->tts) {
        esp_err_t oerr = tts_stream_open(&st->tts,
                                         st->is_voice ? NULL : check_uart_abort,
                                         NULL,
                                         st->tts_err, sizeof(st->tts_err));
        if (oerr != ESP_OK) {
            st->tts_failed = true;
            st->tts_buf_len = 0;
            return;
        }
        if (board_oled_is_ready()) {
            const char *mdl = ai_client_get_model();
            board_oled_show_lines((mdl && mdl[0]) ? mdl : AGENT_CHIP_NAME, "AI: Speaking...", "", "");
        }
    }

    esp_err_t perr = tts_stream_push_text(st->tts, st->tts_buf, st->tts_buf_len,
                                          st->tts_err, sizeof(st->tts_err));
    st->tts_buf_len = 0;
    if (perr != ESP_OK) {
        st->tts_failed = true;
        tts_stream_abort(st->tts);
        st->tts = NULL;
    }
}

static void on_ai_token(const char *text, size_t len, bool is_reasoning, void *ctx)
{
    stream_ui_state_t *st = (stream_ui_state_t *)ctx;
    rgb_led_notify_token();
    if (is_reasoning) {
        if (!st->in_reasoning) {
            st->in_reasoning = true;
            uart_printf("\033[2m[Thinking] ");
        }
        uart_write_crlf_converted(text, len);
    } else {
        if (st->in_reasoning) {
            st->in_reasoning = false;
            uart_printf("\033[0m\r\n");
        }
        if (!st->printed_ai_header) {
            st->printed_ai_header = true;
            uart_printf("\033[1;32mAI (%s)>\033[0m ", ai_client_get_model());
        }
        uart_write_crlf_converted(text, len);

        if (st->tts_enabled && !st->tts_failed && len > 0) {
            if (len >= sizeof(st->tts_buf)) {
                tts_stream_flush_buf(st, true);
                if (!st->tts_failed) {
                    if (!st->tts) {
                        esp_err_t oerr = tts_stream_open(&st->tts,
                                                         st->is_voice ? NULL : check_uart_abort,
                                                         NULL,
                                                         st->tts_err, sizeof(st->tts_err));
                        if (oerr != ESP_OK) {
                            st->tts_failed = true;
                        }
                    }
                    if (!st->tts_failed && st->tts) {
                        esp_err_t perr = tts_stream_push_text(st->tts, text, len,
                                                              st->tts_err, sizeof(st->tts_err));
                        if (perr != ESP_OK) {
                            st->tts_failed = true;
                            tts_stream_abort(st->tts);
                            st->tts = NULL;
                        }
                    }
                }
                return;
            }
            if (st->tts_buf_len + len >= sizeof(st->tts_buf)) {
                tts_stream_flush_buf(st, true);
            }
            if (!st->tts_failed) {
                memcpy(st->tts_buf + st->tts_buf_len, text, len);
                st->tts_buf_len += len;
                if (st->tts_buf_len >= 60 ||
                    (st->tts_buf_len >= 12 && ends_with_clause_punct(st->tts_buf, st->tts_buf_len))) {
                    tts_stream_flush_buf(st, false);
                }
            }
        }
    }
}

static void on_plain_output(const char *text, size_t len, bool is_reasoning, void *ctx)
{
    (void)is_reasoning;
    (void)ctx;
    uart_write_str(text, len);
}

static bool check_uart_abort(void *ctx)
{
    (void)ctx;
    uint8_t ch = 0;
    int r = uart_read_bytes(AGENT_UART_PORT, &ch, 1, 0);
    if (r > 0 && ch == 0x03) { // Ctrl+C
        return true;
    }
    return false;
}

static bool board_tts_sink_is_ready(void *ctx)
{
    (void)ctx;
    return board_audio_is_ready();
}

static esp_err_t board_tts_sink_start(uint32_t sample_rate_hz, void *ctx)
{
    (void)sample_rate_hz;
    (void)ctx;
    esp_err_t err = board_audio_enable_output(true);
    if (err == ESP_OK) {
        err = board_audio_write_silence_ms(60, 1000);
    }
    return err;
}

static esp_err_t board_tts_sink_write(const int16_t *samples, size_t sample_count, void *ctx)
{
    (void)ctx;
    int written = board_audio_write(samples, sample_count, 2000);
    return (written == (int)sample_count) ? ESP_OK : ESP_FAIL;
}

static esp_err_t board_tts_sink_stop(void *ctx)
{
    (void)ctx;
    esp_err_t err = board_audio_write_silence_ms(60, 1000);
    esp_err_t dis = board_audio_enable_output(false);
    return (err == ESP_OK) ? dis : err;
}

static void oled_show_default_status(void)
{
    if (!board_oled_is_ready()) {
        return;
    }
    char l0[24];
    char l1[24];
    char l2[40];
    char l3[24];
    const char *mdl = ai_client_get_model();
    snprintf(l0, sizeof(l0), "%.21s", (mdl && mdl[0]) ? mdl : AGENT_CHIP_NAME);
    if (s_wifi_connected) {
        snprintf(l1, sizeof(l1), "IP:%s", s_ip_str);
    } else {
        snprintf(l1, sizeof(l1), "WiFi connecting...");
    }
    snprintf(l2, sizeof(l2), "SSID:%s", s_active_ssid[0] ? s_active_ssid : CONFIG_AGENT_WIFI_SSID);
    if (board_audio_is_ready()) {
        snprintf(l3, sizeof(l3), "Vol:%.4g%% Ready", (double)board_audio_get_volume());
    } else {
        snprintf(l3, sizeof(l3), "Audio: N/A");
    }
    board_oled_show_lines(l0, l1, l2, l3);
}

static void print_help(void)
{
    uart_printf(
        "\r\nCommands:\r\n"
        "  /help              Show this help\r\n"
        "  /status            Show Wi-Fi, API, audio, OLED, and memory status\r\n"
        "  /wifi [cmd]        Wi-Fi & portal: status | config | clear\r\n"
        "  /dskey <tok|clear> Save/clear DeepSeek token in NVS (https://api.deepseek.com)\r\n"
        "  /models            List models from AI server\r\n"
        "  /model <name>      Switch active model\r\n"
        "  /think on|off      Enable or disable reasoning output\r\n"
        "  /search on|off     Enable or disable DeepSeek web search (default on)\r\n"
        "  /system <prompt>   Update system prompt\r\n"
        "  /tts on|off|<text> Toggle chat auto-TTS or speak text immediately\r\n"
        "  /voice on|off      Alias for /tts on|off\r\n"
        "  /speed [0.5..2.0]  Get/set cloud TTS speech rate (compat)\r\n"
        "  /vol [0..100]      Get/set speaker volume %% (supports decimals e.g. 0.5, 5)\r\n"
        "  /speaker <id>      Switch DeepSeek TTS voice (tide | stella, default tide)\r\n"
        "  /ttskey <key>      Set TTS API key at runtime\r\n"
        "  /asrkey <key>      Set ASR API key at runtime (empty = reuse TTS key)\r\n"
        "  /beep [hz] [ms] [v] Play chime or sine tone via I2S DAC/PA (v=0.01..100)\r\n"
        "  /mic [rec [sec]]   Push-to-talk MIC test (BOOT GPIO0) or timed rec\r\n"
        "  /oled [cmd]        OLED: status | test | clear | on | off | inv on|off | <text>\r\n"
        "  /vad [mode|silence] Show/set VADNet mode (0..4) or silence ms (300..3000)\r\n"
        "  /wuw [cmd]         Wake word: on | off | status | threshold <0.05..0.95> | word <pinyin>\r\n"
        "  /led               Test onboard RGB LED flash\r\n"
        "  /clear             Clear conversation history\r\n"
        "  (Ctrl+C during generation aborts the current response)\r\n\r\n"
    );
}

static void print_status(void)
{
    wifi_ap_record_t ap_info;
    int rssi = 0;
    if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
        rssi = ap_info.rssi;
    }
    uart_printf(
        "\r\nStatus:\r\n"
        "  Wi-Fi     : %s [%s] (IP: %s, RSSI: %d dBm)\r\n"
        "  API Base  : %s\r\n"
        "  Model     : %s\r\n"
        "  API Key   : %s\r\n"
        "  Thinking  : %s\r\n"
        "  Search    : %s (DeepSeek web search)\r\n"
        "  History   : %d messages\r\n"
        "  Free Heap : %lu bytes\r\n",
        s_wifi_connected ? (s_active_ssid[0] ? s_active_ssid : CONFIG_AGENT_WIFI_SSID) : "DISCONNECTED",
        s_wifi_from_nvs ? "NVS" : "default",
        s_ip_str,
        rssi,
        ai_client_get_base_url(),
        ai_client_get_model(),
        s_using_nvs_deepseek ? "configured (DeepSeek NVS)" :
            (ai_client_has_api_key() ? "configured" : "none"),
        ai_client_get_thinking() ? "on" : "off",
        ai_client_get_web_search() ? "on" : "off",
        ai_client_get_history_count(),
        (unsigned long)esp_get_free_heap_size()
    );
#if CONFIG_SPIRAM
    uart_printf("  Free PSRAM: %lu bytes\r\n",
                (unsigned long)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
#endif
#ifdef BOARD_AUDIO_I2S_METHOD_SIMPLEX
    uart_printf("  Audio     : %s (Simplex SPK BCK=%d WS=%d DOUT=%d, MIC SCK=%d WS=%d DIN=%d, vol=%.4g%%)\r\n",
                board_audio_is_ready() ? "ready" : "init failed",
                BOARD_AUDIO_I2S_SPK_GPIO_BCLK, BOARD_AUDIO_I2S_SPK_GPIO_LRCK, BOARD_AUDIO_I2S_SPK_GPIO_DOUT,
                BOARD_AUDIO_I2S_MIC_GPIO_SCK, BOARD_AUDIO_I2S_MIC_GPIO_WS, BOARD_AUDIO_I2S_MIC_GPIO_DIN,
                (double)board_audio_get_volume());
#else
    uart_printf("  Audio     : %s (Duplex BCK=%d WS=%d DOUT=%d DIN=%d, vol=%.4g%%)\r\n",
                board_audio_is_ready() ? "ready" : "init failed",
                BOARD_AUDIO_I2S_GPIO_BCLK, BOARD_AUDIO_I2S_GPIO_WS, BOARD_AUDIO_I2S_GPIO_DOUT, BOARD_AUDIO_I2S_GPIO_DIN,
                (double)board_audio_get_volume());
#endif
    uart_printf("  OLED      : %s (%dx%d, SDA=%d, SCL=%d)\r\n",
                board_oled_is_ready() ? "ready" : "not detected",
                BOARD_DISPLAY_WIDTH, BOARD_DISPLAY_HEIGHT,
                BOARD_DISPLAY_SDA_PIN, BOARD_DISPLAY_SCL_PIN);
    uart_printf("  Button    : %s (GPIO%d active-%s, state=%s)\r\n",
                board_button_is_ready() ? "ready" : "init failed",
                BOARD_MIC_BUTTON_GPIO,
                (BOARD_MIC_BUTTON_ACTIVE_LEVEL == 0) ? "LOW" : "HIGH",
                board_button_is_pressed_raw() ? "pressed" : "released");
    uart_printf("  VAD       : %s (%s, mode=%d, silence=%lums)\r\n",
                vad_recorder_is_ready() ? "ready" : "unavailable",
                vad_recorder_get_model_name(),
                vad_recorder_get_mode(),
                (unsigned long)vad_recorder_get_silence_ms());
    uart_printf("  WuW       : %s (%s, %s, word=\"%s\", thr=%.2f)\r\n",
                wuw_detector_is_ready() ? "ready" : "unavailable",
                wuw_detector_get_model_name(),
                wuw_detector_is_enabled() ? "on" : "off",
                wuw_detector_get_word(),
                (double)wuw_detector_get_threshold());
    uart_printf("  ASR       : %s (%s)\r\n",
                asr_client_has_api_key() ? "configured" : "no key",
                asr_client_get_resource_id());
    uart_printf("  TTS       : %s (auto=%s, audio=%s, voice=%s)\r\n\r\n",
                tts_client_has_api_key() ? "configured" : "no key",
                s_voice_auto_tts ? "on" : "off",
                tts_client_has_audio_sink() ? "attached" : "unattached",
                tts_client_get_speaker());
}

static bool check_mic_exit_key(void)
{
    uint8_t ch = 0;
    int r = uart_read_bytes(AGENT_UART_PORT, &ch, 1, 0);
    return (r > 0 && (ch == 0x03 || ch == 'q' || ch == 'Q'));
}

static esp_err_t play_recorded_pcm16k(const int16_t *pcm16k, size_t sample_count)
{
    if (!pcm16k || sample_count == 0 || !board_audio_is_ready()) {
        return ESP_ERR_INVALID_ARG;
    }

    const size_t total_out = (sample_count * 3U) / 2U; // 16 kHz -> 24 kHz
    const size_t fade_len = BOARD_AUDIO_OUTPUT_SAMPLE_RATE / 100U; // 10 ms = 240 samples
    int16_t out_chunk[240];

    esp_err_t err = board_audio_enable_output(true);
    if (err != ESP_OK) {
        return err;
    }
    err = board_audio_write_silence_ms(40, 1000);

    size_t out_idx = 0;
    while (err == ESP_OK && out_idx < total_out) {
        if (check_uart_abort(NULL)) {
            err = ESP_ERR_INVALID_STATE;
            break;
        }
        size_t batch = total_out - out_idx;
        if (batch > sizeof(out_chunk) / sizeof(out_chunk[0])) {
            batch = sizeof(out_chunk) / sizeof(out_chunk[0]);
        }
        for (size_t k = 0; k < batch; k++) {
            size_t pos = out_idx + k;
            size_t pos2 = pos * 2U;
            size_t in_idx = pos2 / 3U;
            size_t rem = pos2 % 3U;
            if (in_idx >= sample_count) {
                in_idx = sample_count - 1U;
            }
            int32_t s0 = pcm16k[in_idx];
            int32_t s1 = (in_idx + 1U < sample_count) ? pcm16k[in_idx + 1U] : s0;
            int32_t val = (s0 * (int32_t)(3U - rem) + s1 * (int32_t)rem) / 3;

            if (fade_len > 0) {
                if (pos < fade_len) {
                    val = (val * (int32_t)pos) / (int32_t)fade_len;
                } else if (pos + fade_len >= total_out) {
                    size_t tail = total_out - 1U - pos;
                    val = (val * (int32_t)tail) / (int32_t)fade_len;
                }
            }
            out_chunk[k] = (int16_t)val;
        }
        int written = board_audio_write(out_chunk, batch, 1000);
        if (written != (int)batch) {
            err = ESP_FAIL;
            break;
        }
        out_idx += batch;
    }

    if (err == ESP_OK) {
        err = board_audio_write_silence_ms(60, 1000);
    }
    board_audio_enable_output(false);
    return err;
}

static int16_t *alloc_mic_buffer(size_t max_psram_samples, size_t *out_max_samples)
{
    int16_t *buf = NULL;
#if CONFIG_SPIRAM
    buf = heap_caps_malloc(max_psram_samples * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf) {
        *out_max_samples = max_psram_samples;
        return buf;
    }
#endif
    size_t fallback = BOARD_AUDIO_INPUT_SAMPLE_RATE * 2U;
    buf = malloc(fallback * sizeof(int16_t));
    *out_max_samples = buf ? fallback : 0;
    return buf;
}

static void discard_mic_startup_transient(void)
{
    int16_t trash[160];
    for (int i = 0; i < 5; i++) { // 5 * 10ms = 50ms @ 16kHz
        board_audio_read(trash, 160, 200);
    }
}

static void mic_update_oled_idle(uint32_t max_sec)
{
    if (!board_oled_is_ready()) {
        return;
    }
    char l1[24];
    char l3[24];
    snprintf(l1, sizeof(l1), "Hold GPIO%d->GND", BOARD_MIC_BUTTON_GPIO);
    snprintf(l3, sizeof(l3), "Max %lus  q:exit", (unsigned long)max_sec);
    board_oled_show_lines("MIC Test Mode", l1, "Release to play", l3);
}

static void run_mic_button_test(void)
{
    if (!board_audio_is_ready()) {
        uart_printf("[ERR] Board audio is not ready.\r\n\r\n");
        return;
    }
    if (!board_button_is_ready()) {
        uart_printf("[ERR] Button GPIO%d is not ready.\r\n\r\n", BOARD_MIC_BUTTON_GPIO);
        return;
    }

    size_t max_samples = 0;
    int16_t *rec_buf = alloc_mic_buffer(BOARD_AUDIO_INPUT_SAMPLE_RATE * 15U, &max_samples);
    if (!rec_buf || max_samples == 0) {
        uart_printf("[ERR] Out of memory allocating MIC recording buffer.\r\n\r\n");
        return;
    }

    uint32_t max_sec = (uint32_t)(max_samples / BOARD_AUDIO_INPUT_SAMPLE_RATE);
    uart_printf("\r\n[MIC] Push-to-Talk test mode (GPIO%d active-%s, %dms debounce, max %lus @ 16kHz).\r\n",
                BOARD_MIC_BUTTON_GPIO,
                (BOARD_MIC_BUTTON_ACTIVE_LEVEL == 0) ? "LOW" : "HIGH",
                BOARD_MIC_BUTTON_DEBOUNCE_MS,
                (unsigned long)max_sec);
    uart_printf("[MIC] Hold button (GPIO%d -> GND) to record, release to stop & play.\r\n",
                BOARD_MIC_BUTTON_GPIO);
    uart_printf("[MIC] Press Ctrl+C or 'q' to exit.\r\n\r\n");

    mic_update_oled_idle(max_sec);
    board_button_debounce_reset();

    while (1) {
        if (check_mic_exit_key()) {
            break;
        }

        bool pressed = false;
        bool changed = false;
        board_button_poll_debounced(&pressed, &changed);

        if (changed && pressed) {
            if (board_audio_enable_input(true) != ESP_OK) {
                uart_printf("[ERR] Failed to enable MIC RX.\r\n");
                vTaskDelay(pdMS_TO_TICKS(100));
                continue;
            }
            discard_mic_startup_transient();

            uart_printf("[MIC] Recording... (release GPIO%d to stop)\r\n", BOARD_MIC_BUTTON_GPIO);
            if (board_oled_is_ready()) {
                char l1[24];
                snprintf(l1, sizeof(l1), "Hold GPIO%d...", BOARD_MIC_BUTTON_GPIO);
                board_oled_show_lines("MIC: Recording", l1, "Release to stop", "");
            }

            size_t recorded = 0;
            int32_t peak = 0;
            uint64_t sum_sq = 0;
            bool aborted = false;

            while (recorded < max_samples) {
                if (check_mic_exit_key()) {
                    aborted = true;
                    break;
                }
                board_button_poll_debounced(&pressed, &changed);
                if (!pressed) {
                    break;
                }

                size_t batch = max_samples - recorded;
                if (batch > 320U) { // 20 ms @ 16 kHz
                    batch = 320U;
                }
                int got = board_audio_read(rec_buf + recorded, batch, 200);
                if (got > 0) {
                    for (int i = 0; i < got; i++) {
                        int32_t s = rec_buf[recorded + (size_t)i];
                        int32_t a = (s < 0) ? -s : s;
                        if (a > peak) peak = a;
                        sum_sq += (uint64_t)((int64_t)s * (int64_t)s);
                    }
                    recorded += (size_t)got;
                }
            }

            board_audio_enable_input(false);

            if (aborted) {
                uart_printf("[MIC] Recording aborted.\r\n");
                break;
            }

            if (recorded == 0) {
                uart_printf("[MIC] No samples captured.\r\n");
                mic_update_oled_idle(max_sec);
                continue;
            }

            uint32_t dur_ms = (uint32_t)((recorded * 1000ULL) / BOARD_AUDIO_INPUT_SAMPLE_RATE);
            int rms = (int)sqrt((double)sum_sq / (double)recorded);
            uart_printf("[MIC] Recorded %lu ms (%u samples, peak=%ld, rms=%d). Playing back...\r\n",
                        (unsigned long)dur_ms, (unsigned)recorded, (long)peak, rms);

            if (board_oled_is_ready()) {
                char l1[24], l2[24], l3[24];
                snprintf(l1, sizeof(l1), "Dur:%lums", (unsigned long)dur_ms);
                snprintf(l2, sizeof(l2), "Peak:%ld RMS:%d", (long)peak, rms);
                snprintf(l3, sizeof(l3), "Vol:%.4g%%", (double)board_audio_get_volume());
                board_oled_show_lines("MIC: Playing...", l1, l2, l3);
            }

            esp_err_t perr = play_recorded_pcm16k(rec_buf, recorded);
            if (perr == ESP_OK) {
                uart_printf("[MIC] Playback done. Hold GPIO%d again or press Ctrl+C/q to exit.\r\n\r\n",
                            BOARD_MIC_BUTTON_GPIO);
            } else if (perr == ESP_ERR_INVALID_STATE) {
                uart_printf("[MIC] Playback aborted.\r\n\r\n");
            } else {
                uart_printf("[ERR] Playback failed: %s\r\n\r\n", esp_err_to_name(perr));
            }
            mic_update_oled_idle(max_sec);
            board_button_debounce_reset();
        }

        vTaskDelay(pdMS_TO_TICKS(10));
    }

    free(rec_buf);
    oled_show_default_status();
    uart_printf("[MIC] Exited MIC test mode.\r\n\r\n");
}

static void run_mic_timed_test(int seconds)
{
    if (!board_audio_is_ready()) {
        uart_printf("[ERR] Board audio is not ready.\r\n\r\n");
        return;
    }
    if (seconds < 1) seconds = 1;
    if (seconds > 10) seconds = 10;

    size_t max_samples = 0;
    int16_t *rec_buf = alloc_mic_buffer(BOARD_AUDIO_INPUT_SAMPLE_RATE * (size_t)seconds, &max_samples);
    if (!rec_buf || max_samples == 0) {
        uart_printf("[ERR] Out of memory allocating MIC buffer.\r\n\r\n");
        return;
    }
    if (max_samples > BOARD_AUDIO_INPUT_SAMPLE_RATE * (size_t)seconds) {
        max_samples = BOARD_AUDIO_INPUT_SAMPLE_RATE * (size_t)seconds;
    }

    if (board_audio_enable_input(true) != ESP_OK) {
        free(rec_buf);
        uart_printf("[ERR] Failed to enable MIC RX.\r\n\r\n");
        return;
    }
    discard_mic_startup_transient();

    uart_printf("[MIC] Recording %d s @ 16kHz (Ctrl+C to abort)...\r\n", seconds);
    if (board_oled_is_ready()) {
        char l1[24];
        snprintf(l1, sizeof(l1), "Timed %ds @16kHz", seconds);
        board_oled_show_lines("MIC: Recording", l1, "Speak now...", "");
    }

    size_t recorded = 0;
    int32_t peak = 0;
    uint64_t sum_sq = 0;
    bool aborted = false;

    while (recorded < max_samples) {
        if (check_mic_exit_key()) {
            aborted = true;
            break;
        }
        size_t batch = max_samples - recorded;
        if (batch > 320U) batch = 320U;
        int got = board_audio_read(rec_buf + recorded, batch, 200);
        if (got > 0) {
            for (int i = 0; i < got; i++) {
                int32_t s = rec_buf[recorded + (size_t)i];
                int32_t a = (s < 0) ? -s : s;
                if (a > peak) peak = a;
                sum_sq += (uint64_t)((int64_t)s * (int64_t)s);
            }
            recorded += (size_t)got;
        }
    }
    board_audio_enable_input(false);

    if (!aborted && recorded > 0) {
        int rms = (int)sqrt((double)sum_sq / (double)recorded);
        uart_printf("[MIC] Recorded %u samples (peak=%ld, rms=%d). Playing back...\r\n",
                    (unsigned)recorded, (long)peak, rms);
        if (board_oled_is_ready()) {
            char l1[24];
            snprintf(l1, sizeof(l1), "Peak:%ld RMS:%d", (long)peak, rms);
            board_oled_show_lines("MIC: Playing...", l1, "", "");
        }
        esp_err_t perr = play_recorded_pcm16k(rec_buf, recorded);
        uart_printf(perr == ESP_OK ? "[MIC] Playback done.\r\n\r\n"
                                   : "[MIC] Playback stopped (%s).\r\n\r\n",
                    esp_err_to_name(perr));
    } else {
        uart_printf("[MIC] Aborted.\r\n\r\n");
    }

    free(rec_buf);
    oled_show_default_status();
}

static void on_vad_state(bool speech_active, void *user_ctx)
{
    (void)user_ctx;
    if (speech_active) {
        uart_printf("[VAD] Speech detected...\r\n");
        if (board_oled_is_ready()) {
            board_oled_show_lines("Recording...", "Speech active", "Auto-stop VAD", "");
        }
    }
}

static bool capture_voice_and_asr(char *out_text, size_t out_size)
{
    if (!out_text || out_size == 0) {
        return false;
    }
    out_text[0] = '\0';

    size_t max_samples = 0;
    int16_t *rec_buf = alloc_mic_buffer(BOARD_AUDIO_INPUT_SAMPLE_RATE * 15U, &max_samples);
    if (!rec_buf || max_samples == 0) {
        uart_printf("\r\n[ASR ERR] Out of memory allocating recording buffer.\r\n");
        return false;
    }

    size_t recorded = 0;
    int32_t peak = 0;
    uint32_t dur_ms = 0;

    if (vad_recorder_is_ready()) {
        uart_printf("\r\n[VAD] Listening... (speak now; auto-stops on silence, or press GPIO%d to stop)\r\n",
                    BOARD_MIC_BUTTON_GPIO);
        if (board_oled_is_ready()) {
            board_oled_show_lines("Listening...", "Speak now", "Auto-stop VAD", "");
        }

        vad_capture_result_t vad_res = {0};
        vad_capture_status_t st = vad_recorder_capture(rec_buf, max_samples, 5000,
                                                       on_vad_state, NULL, &vad_res);
        if (st == VAD_CAPTURE_NO_SPEECH) {
            free(rec_buf);
            oled_show_default_status();
            uart_flush_input(AGENT_UART_PORT);
            uart_printf("[VAD] Stopped (%s), no speech sent.\r\n",
                        vad_res.stop_reason ? vad_res.stop_reason : "none");
            return false;
        }
        if (st != VAD_CAPTURE_OK) {
            free(rec_buf);
            oled_show_default_status();
            uart_flush_input(AGENT_UART_PORT);
            uart_printf("[VAD ERR] Capture failed (%s).\r\n",
                        vad_res.stop_reason ? vad_res.stop_reason : "error");
            return false;
        }

        recorded = vad_res.sample_count;
        dur_ms = vad_res.duration_ms;
        peak = vad_res.peak_abs;
        uart_printf("[ASR] Captured %lu ms (peak=%ld, stop=%s). Recognizing...\r\n",
                    (unsigned long)dur_ms, (long)peak,
                    vad_res.stop_reason ? vad_res.stop_reason : "vad");
    } else {
        if (board_audio_enable_input(true) != ESP_OK) {
            free(rec_buf);
            uart_printf("\r\n[ASR ERR] Failed to enable MIC RX.\r\n");
            return false;
        }
        discard_mic_startup_transient();

        uart_printf("\r\n[ASR] Listening... (release GPIO%d to send)\r\n", BOARD_MIC_BUTTON_GPIO);
        if (board_oled_is_ready()) {
            char l1[24];
            snprintf(l1, sizeof(l1), "Hold GPIO%d", BOARD_MIC_BUTTON_GPIO);
            board_oled_show_lines("Listening...", l1, "Speak now", "");
        }

        while (recorded < max_samples) {
            bool pressed = false;
            board_button_poll_debounced(&pressed, NULL);
            if (!pressed) {
                break;
            }
            size_t batch = max_samples - recorded;
            if (batch > 320U) {
                batch = 320U;
            }
            int got = board_audio_read(rec_buf + recorded, batch, 200);
            if (got > 0) {
                for (int i = 0; i < got; i++) {
                    int32_t s = rec_buf[recorded + (size_t)i];
                    int32_t a = (s < 0) ? -s : s;
                    if (a > peak) peak = a;
                }
                recorded += (size_t)got;
            }
        }

        board_audio_enable_input(false);

        dur_ms = (uint32_t)((recorded * 1000ULL) / BOARD_AUDIO_INPUT_SAMPLE_RATE);
        if (recorded < (BOARD_AUDIO_INPUT_SAMPLE_RATE / 5U)) { // < 200 ms
            free(rec_buf);
            oled_show_default_status();
            uart_flush_input(AGENT_UART_PORT);
            uart_printf("[ASR] Too short (%lu ms), ignored.\r\n", (unsigned long)dur_ms);
            return false;
        }

        uart_printf("[ASR] Recorded %lu ms (peak=%ld). Recognizing...\r\n",
                    (unsigned long)dur_ms, (long)peak);
    }
    if (board_oled_is_ready()) {
        board_oled_show_lines("Recognizing...", "Uploading ASR", "", "");
    }

    char err_buf[256] = {0};
    asr_stats_t stats = {0};
    esp_err_t err = asr_client_recognize_pcm16k(rec_buf, recorded,
                                                out_text, out_size,
                                                NULL, NULL,
                                                err_buf, sizeof(err_buf),
                                                &stats);
    free(rec_buf);

    if (err != ESP_OK) {
        oled_show_default_status();
        uart_flush_input(AGENT_UART_PORT);
        uart_printf("[ASR ERR] %s\r\n", err_buf[0] ? err_buf : esp_err_to_name(err));
        return false;
    }
    if (out_text[0] == '\0') {
        oled_show_default_status();
        uart_flush_input(AGENT_UART_PORT);
        uart_printf("[ASR] Empty transcript (%lu ms).\r\n", (unsigned long)stats.elapsed_ms);
        return false;
    }

    uart_flush_input(AGENT_UART_PORT);
    uart_printf("[ASR] Done in %lu ms.\r\n", (unsigned long)stats.elapsed_ms);
    return true;
}

static void handle_command(char *line)
{
    if (strcmp(line, "/help") == 0) {
        print_help();
    } else if (strcmp(line, "/clear") == 0) {
        ai_client_clear_history();
        uart_printf("[OK] Conversation history cleared.\r\n\r\n");
    } else if (strcmp(line, "/status") == 0) {
        print_status();
    } else if (strcmp(line, "/models") == 0) {
        char err_buf[256];
        uart_printf("Available models:\r\n");
        if (ai_client_list_models(on_plain_output, NULL, err_buf, sizeof(err_buf)) != ESP_OK) {
            uart_printf("[ERR] %s\r\n", err_buf);
        }
        uart_printf("\r\n");
    } else if (strncmp(line, "/model ", 7) == 0) {
        const char *m = line + 7;
        while (*m == ' ') m++;
        if (*m) {
            ai_client_set_model(m);
            oled_show_default_status();
            uart_printf("[OK] Model set to: %s\r\n\r\n", ai_client_get_model());
        } else {
            uart_printf("[ERR] Usage: /model <model_name>\r\n\r\n");
        }
    } else if (strncmp(line, "/think ", 7) == 0) {
        const char *arg = line + 7;
        while (*arg == ' ') arg++;
        if (strcmp(arg, "on") == 0 || strcmp(arg, "1") == 0) {
            ai_client_set_thinking(true);
            uart_printf("[OK] Thinking mode: ON\r\n\r\n");
        } else if (strcmp(arg, "off") == 0 || strcmp(arg, "0") == 0) {
            ai_client_set_thinking(false);
            uart_printf("[OK] Thinking mode: OFF\r\n\r\n");
        } else {
            uart_printf("[ERR] Usage: /think on|off\r\n\r\n");
        }
    } else if (strcmp(line, "/search") == 0) {
        uart_printf("[OK] DeepSeek web search: %s (usage: /search on|off)\r\n\r\n",
                    ai_client_get_web_search() ? "ON" : "OFF");
    } else if (strncmp(line, "/search ", 8) == 0) {
        const char *arg = line + 8;
        while (*arg == ' ') arg++;
        if (strcmp(arg, "on") == 0 || strcmp(arg, "1") == 0) {
            ai_client_set_web_search(true);
            uart_printf("[OK] DeepSeek web search: ON\r\n\r\n");
        } else if (strcmp(arg, "off") == 0 || strcmp(arg, "0") == 0) {
            ai_client_set_web_search(false);
            uart_printf("[OK] DeepSeek web search: OFF\r\n\r\n");
        } else {
            uart_printf("[ERR] Usage: /search on|off\r\n\r\n");
        }
    } else if (strcmp(line, "/tts") == 0) {
        uart_printf("[OK] Chat auto-TTS: %s (usage: /tts on|off|<text>)\r\n\r\n",
                    s_voice_auto_tts ? "ON" : "OFF");
    } else if (strncmp(line, "/tts ", 5) == 0) {
        const char *text = line + 5;
        while (*text == ' ') text++;
        if (!*text) {
            uart_printf("[ERR] Usage: /tts on|off|<text>\r\n\r\n");
            return;
        }
        if (strcmp(text, "on") == 0) {
            s_voice_auto_tts = true;
            uart_printf("[OK] Chat auto-TTS: ON\r\n");
            if (!tts_client_has_api_key()) {
                uart_printf("[WARN] TTS API key not set (use /ttskey <key> or menuconfig).\r\n");
            }
            if (!tts_client_has_audio_sink()) {
                uart_printf("[WARN] TTS audio sink not attached.\r\n");
            }
            uart_printf("\r\n");
            return;
        }
        if (strcmp(text, "off") == 0) {
            s_voice_auto_tts = false;
            uart_printf("[OK] Chat auto-TTS: OFF\r\n\r\n");
            return;
        }
        uart_printf("[TTS] Synthesizing & streaming...\r\n");
        char err_buf[256] = {0};
        tts_stats_t st = {0};
        esp_err_t err = tts_client_speak(text, check_uart_abort, NULL, err_buf, sizeof(err_buf), &st);
        if (err == ESP_OK) {
            uart_printf("[OK] TTS done: %u bytes (%u frames) in %lu ms\r\n\r\n",
                        (unsigned)st.audio_bytes, (unsigned)st.audio_frames, (unsigned long)st.elapsed_ms);
        } else if (err == ESP_ERR_INVALID_STATE && err_buf[0] == '\0') {
            uart_printf("[Aborted]\r\n\r\n");
        } else {
            uart_printf("[ERR] %s\r\n\r\n", err_buf[0] ? err_buf : esp_err_to_name(err));
        }
    } else if (strncmp(line, "/voice ", 7) == 0) {
        const char *arg = line + 7;
        while (*arg == ' ') arg++;
        if (strcmp(arg, "on") == 0 || strcmp(arg, "1") == 0) {
            s_voice_auto_tts = true;
            uart_printf("[OK] Auto TTS voice: ON\r\n\r\n");
        } else if (strcmp(arg, "off") == 0 || strcmp(arg, "0") == 0) {
            s_voice_auto_tts = false;
            uart_printf("[OK] Auto TTS voice: OFF\r\n\r\n");
        } else {
            uart_printf("[ERR] Usage: /voice on|off\r\n\r\n");
        }
    } else if (strncmp(line, "/speaker ", 9) == 0) {
        const char *sp = line + 9;
        while (*sp == ' ') sp++;
        if (*sp) {
            tts_client_set_speaker(sp);
            uart_printf("[OK] TTS speaker set to: %s\r\n\r\n", tts_client_get_speaker());
        } else {
            uart_printf("[ERR] Usage: /speaker <speaker_id>\r\n\r\n");
        }
    } else if (strncmp(line, "/ttskey ", 8) == 0) {
        const char *k = line + 8;
        while (*k == ' ') k++;
        if (*k) {
            tts_client_set_api_key(k);
            uart_printf("[OK] TTS API key updated in RAM.\r\n\r\n");
        } else {
            uart_printf("[ERR] Usage: /ttskey <api_key>\r\n\r\n");
        }
    } else if (strncmp(line, "/asrkey ", 8) == 0) {
        const char *k = line + 8;
        while (*k == ' ') k++;
        if (*k) {
            asr_client_set_api_key(k);
            uart_printf("[OK] ASR API key updated in RAM.\r\n\r\n");
        } else {
            uart_printf("[ERR] Usage: /asrkey <api_key>\r\n\r\n");
        }
    } else if (strcmp(line, "/speed") == 0) {
        int rate = tts_client_get_speech_rate();
        uart_printf("[OK] TTS speed: %.2fx (speech_rate=%d)\r\n\r\n",
                    1.0 + (double)rate / 100.0, rate);
    } else if (strncmp(line, "/speed ", 7) == 0) {
        float spd = 0.0f;
        if (sscanf(line + 7, "%f", &spd) == 1 && spd >= 0.5f && spd <= 2.0f) {
            int rate = (int)lroundf((spd - 1.0f) * 100.0f);
            tts_client_set_speech_rate(rate);
            uart_printf("[OK] TTS speed set to %.2fx (speech_rate=%d)\r\n\r\n",
                        1.0 + (double)tts_client_get_speech_rate() / 100.0,
                        tts_client_get_speech_rate());
        } else {
            uart_printf("[ERR] Usage: /speed <0.5..2.0>\r\n\r\n");
        }
    } else if (strcmp(line, "/vol") == 0) {
        uart_printf("[OK] Current volume: %.4g%%\r\n\r\n", (double)board_audio_get_volume());
    } else if (strncmp(line, "/vol ", 5) == 0) {
        float vf = 0.0f;
        if (sscanf(line + 5, "%f", &vf) == 1 && vf >= 0.0f && vf <= 100.0f) {
            board_audio_set_volume(vf);
            oled_show_default_status();
            uart_printf("[OK] Volume set to %.4g%%\r\n\r\n", (double)board_audio_get_volume());
        } else {
            uart_printf("[ERR] Usage: /vol <0..100>\r\n\r\n");
        }
    } else if (strcmp(line, "/beep") == 0 || strncmp(line, "/beep ", 6) == 0) {
        if (!board_audio_is_ready()) {
            uart_printf("[ERR] Board I2S audio is not ready.\r\n\r\n");
        } else {
            unsigned int freq = 0;
            unsigned int dur = 300;
            float vol_f = 0.0f;
            if (line[5] == ' ') {
                int parsed = sscanf(line + 6, "%u %u %f", &freq, &dur, &vol_f);
                if (parsed <= 0) {
                    freq = 0;
                }
            }
            float show_v = (vol_f > 0.0f) ? (vol_f > 100.0f ? 100.0f : vol_f) : board_audio_get_volume();
            if (freq == 0) {
                uart_printf("[OK] Playing chime (C5-E5-G5, vol=%.4g%%)...\r\n", (double)show_v);
            } else {
                uart_printf("[OK] Playing %u Hz for %u ms (vol=%.4g%%)...\r\n",
                            freq, dur, (double)show_v);
            }
            esp_err_t err = board_audio_beep(freq, dur, vol_f);
            if (err == ESP_OK) {
                uart_printf("[OK] Done.\r\n\r\n");
            } else {
                uart_printf("[ERR] Audio beep failed: %s\r\n\r\n", esp_err_to_name(err));
            }
        }
    } else if (strcmp(line, "/mic") == 0 || strcmp(line, "/mic test") == 0) {
        run_mic_button_test();
    } else if (strcmp(line, "/mic rec") == 0 || strncmp(line, "/mic rec ", 9) == 0) {
        int sec = 3;
        if (line[8] == ' ') {
            sscanf(line + 9, "%d", &sec);
        }
        run_mic_timed_test(sec);
    } else if (strcmp(line, "/vad") == 0 || strcmp(line, "/vad status") == 0) {
        uart_printf("[VAD] %s | model=%s | mode=%d (0..4) | silence=%lu ms\r\n",
                    vad_recorder_is_ready() ? "ready" : "unavailable",
                    vad_recorder_get_model_name(),
                    vad_recorder_get_mode(),
                    (unsigned long)vad_recorder_get_silence_ms());
    } else if (strncmp(line, "/vad mode ", 10) == 0) {
        int mode = -1;
        if (sscanf(line + 10, "%d", &mode) == 1 && mode >= 0 && mode <= 4) {
            if (vad_recorder_set_mode(mode) == ESP_OK) {
                uart_printf("[OK] VADNet mode set to %d.\r\n", mode);
            } else {
                uart_printf("[ERR] Failed to update VADNet mode.\r\n");
            }
        } else {
            uart_printf("[ERR] Usage: /vad mode <0..4>\r\n");
        }
    } else if (strncmp(line, "/vad silence ", 13) == 0) {
        uint32_t ms = 0;
        if (sscanf(line + 13, "%lu", (unsigned long *)&ms) == 1 &&
            vad_recorder_set_silence_ms(ms) == ESP_OK) {
            uart_printf("[OK] VADNet trailing silence set to %lu ms.\r\n", (unsigned long)ms);
        } else {
            uart_printf("[ERR] Usage: /vad silence <300..3000>\r\n");
        }
    } else if (strncmp(line, "/vad ", 5) == 0) {
        uart_printf("[ERR] Usage: /vad [status | mode <0..4> | silence <300..3000>]\r\n");
    } else if (strcmp(line, "/wuw") == 0 || strcmp(line, "/wuw status") == 0) {
        uart_printf("[WuW] %s | %s | model=%s | word=\"%s\" | thr=%.2f\r\n",
                    wuw_detector_is_ready() ? "ready" : "unavailable",
                    wuw_detector_is_enabled() ? "on" : "off",
                    wuw_detector_get_model_name(),
                    wuw_detector_get_word(),
                    (double)wuw_detector_get_threshold());
    } else if (strcmp(line, "/wuw on") == 0) {
        if (!wuw_detector_is_ready()) {
            uart_printf("[ERR] WuW detector is unavailable.\r\n");
        } else {
            wuw_detector_set_enabled(true);
            uart_printf("[OK] WuW enabled (word=\"%s\", thr=%.2f).\r\n",
                        wuw_detector_get_word(), (double)wuw_detector_get_threshold());
        }
    } else if (strcmp(line, "/wuw off") == 0) {
        wuw_detector_set_enabled(false);
        uart_printf("[OK] WuW disabled.\r\n");
    } else if (strncmp(line, "/wuw threshold ", 15) == 0) {
        float thr = 0.0f;
        if (sscanf(line + 15, "%f", &thr) == 1 && wuw_detector_set_threshold(thr) == ESP_OK) {
            uart_printf("[OK] WuW threshold set to %.2f.\r\n", (double)wuw_detector_get_threshold());
        } else {
            uart_printf("[ERR] Usage: /wuw threshold <0.05..0.95>\r\n");
        }
    } else if (strncmp(line, "/wuw word ", 10) == 0) {
        const char *p = line + 10;
        while (*p == ' ') p++;
        char word_buf[64];
        snprintf(word_buf, sizeof(word_buf), "%s", p);
        size_t wlen = strlen(word_buf);
        while (wlen > 0 && word_buf[wlen - 1] == ' ') {
            word_buf[--wlen] = '\0';
        }
        if (wuw_detector_set_word(word_buf) == ESP_OK) {
            uart_printf("[OK] WuW phrase set to \"%s\".\r\n", wuw_detector_get_word());
        } else {
            uart_printf("[ERR] Failed to set WuW phrase (use lowercase pinyin, e.g. xiao li xiao li).\r\n");
        }
    } else if (strncmp(line, "/wuw ", 5) == 0) {
        uart_printf("[ERR] Usage: /wuw [on | off | status | threshold <0.05..0.95> | word <pinyin>]\r\n");
    } else if (strcmp(line, "/wifi") == 0 || strcmp(line, "/wifi status") == 0) {
        uart_printf("[Wi-Fi] SSID=%s (%s) | IP=%s | DeepSeek Token=%s\r\n\r\n",
                    s_active_ssid[0] ? s_active_ssid : CONFIG_AGENT_WIFI_SSID,
                    s_wifi_from_nvs ? "NVS" : "default",
                    s_ip_str,
                    wifi_config_has_deepseek_token() ? "saved in NVS" : "not set");
    } else if (strcmp(line, "/wifi config") == 0) {
        uart_printf("[PORTAL] Entering Wi-Fi Captive Portal config mode...\r\n");
        enter_wifi_portal_mode(wifi_config_is_deepseek_required());
    } else if (strcmp(line, "/wifi clear") == 0) {
        if (wifi_config_clear_all() == ESP_OK) {
            uart_printf("[OK] Cleared saved Wi-Fi & DeepSeek config. Rebooting...\r\n");
            vTaskDelay(pdMS_TO_TICKS(500));
            esp_restart();
        } else {
            uart_printf("[ERR] Failed to clear NVS config.\r\n\r\n");
        }
    } else if (strncmp(line, "/wifi ", 6) == 0) {
        uart_printf("[ERR] Usage: /wifi [status | config | clear]\r\n\r\n");
    } else if (strcmp(line, "/dskey clear") == 0) {
        wifi_config_save_deepseek_token("");
        ai_client_set_base_url(CONFIG_AGENT_API_BASE_URL);
        ai_client_set_model(CONFIG_AGENT_DEFAULT_MODEL);
        ai_client_set_api_key(CONFIG_AGENT_API_KEY);
        s_using_nvs_deepseek = false;
        oled_show_default_status();
        uart_printf("[OK] DeepSeek token cleared from NVS. Restored %s (%s).\r\n\r\n",
                    ai_client_get_base_url(), ai_client_get_model());
    } else if (strncmp(line, "/dskey ", 7) == 0) {
        const char *k = line + 7;
        while (*k == ' ') k++;
        char tok[192];
        snprintf(tok, sizeof(tok), "%s", k);
        size_t tlen = strlen(tok);
        while (tlen > 0 && tok[tlen - 1] == ' ') {
            tok[--tlen] = '\0';
        }
        if (tok[0] == '\0') {
            uart_printf("[ERR] Usage: /dskey <token | clear>\r\n\r\n");
        } else if (wifi_config_save_deepseek_token(tok) == ESP_OK) {
            ai_client_use_deepseek(tok);
            s_using_nvs_deepseek = true;
            oled_show_default_status();
            uart_printf("[OK] DeepSeek token saved to NVS (url=%s, model=%s).\r\n\r\n",
                        ai_client_get_base_url(), ai_client_get_model());
        } else {
            uart_printf("[ERR] Failed to save DeepSeek token to NVS.\r\n\r\n");
        }
    } else if (strcmp(line, "/dskey") == 0) {
        uart_printf("[ERR] Usage: /dskey <token | clear>\r\n\r\n");
    } else if (strcmp(line, "/oled") == 0 || strcmp(line, "/oled status") == 0) {
        if (!board_oled_is_ready()) {
            uart_printf("[ERR] OLED is not detected/initialized.\r\n\r\n");
        } else {
            oled_show_default_status();
            uart_printf("[OK] OLED showing default status (IP: %s).\r\n\r\n", s_ip_str);
        }
    } else if (strncmp(line, "/oled ", 6) == 0) {
        if (!board_oled_is_ready()) {
            uart_printf("[ERR] OLED is not detected/initialized.\r\n\r\n");
        } else {
            const char *arg = line + 6;
            while (*arg == ' ') arg++;
            esp_err_t err = ESP_OK;
            if (strcmp(arg, "test") == 0) {
                err = board_oled_show_test_pattern(s_ip_str);
                uart_printf(err == ESP_OK ? "[OK] OLED test pattern displayed.\r\n\r\n"
                                          : "[ERR] OLED failed: %s\r\n\r\n", esp_err_to_name(err));
            } else if (strcmp(arg, "clear") == 0) {
                err = board_oled_clear();
                uart_printf(err == ESP_OK ? "[OK] OLED cleared.\r\n\r\n"
                                          : "[ERR] OLED failed: %s\r\n\r\n", esp_err_to_name(err));
            } else if (strcmp(arg, "on") == 0) {
                err = board_oled_set_power(true);
                uart_printf(err == ESP_OK ? "[OK] OLED display ON.\r\n\r\n"
                                          : "[ERR] OLED failed: %s\r\n\r\n", esp_err_to_name(err));
            } else if (strcmp(arg, "off") == 0) {
                err = board_oled_set_power(false);
                uart_printf(err == ESP_OK ? "[OK] OLED display OFF.\r\n\r\n"
                                          : "[ERR] OLED failed: %s\r\n\r\n", esp_err_to_name(err));
            } else if (strcmp(arg, "inv on") == 0) {
                err = board_oled_set_invert(true);
                uart_printf(err == ESP_OK ? "[OK] OLED inverted.\r\n\r\n"
                                          : "[ERR] OLED failed: %s\r\n\r\n", esp_err_to_name(err));
            } else if (strcmp(arg, "inv off") == 0) {
                err = board_oled_set_invert(false);
                uart_printf(err == ESP_OK ? "[OK] OLED normal polarity.\r\n\r\n"
                                          : "[ERR] OLED failed: %s\r\n\r\n", esp_err_to_name(err));
            } else if (*arg) {
                board_oled_fb_clear();
                board_oled_fb_draw_text_wrapped(0, 0, arg);
                err = board_oled_fb_flush();
                uart_printf(err == ESP_OK ? "[OK] OLED text updated.\r\n\r\n"
                                          : "[ERR] OLED failed: %s\r\n\r\n", esp_err_to_name(err));
            } else {
                oled_show_default_status();
                uart_printf("[OK] OLED showing default status.\r\n\r\n");
            }
        }
    } else if (strcmp(line, "/led") == 0 || strcmp(line, "/led test") == 0) {
#if CONFIG_AGENT_LED_MODE_NONE
        uart_printf("[INFO] Status LED is disabled in configuration.\r\n\r\n");
#else
        uart_printf("[OK] Flashing status LED...\r\n");
        rgb_led_test();
        uart_printf("[OK] Done.\r\n\r\n");
#endif
    } else if (strcmp(line, "/system") == 0) {
        uart_printf("[System] (model=%s)\r\n%s 当前驱动模型为 %s，如果用户询问你的模型或身份，请直接如实说明。\r\n\r\n",
                    ai_client_get_model(), ai_client_get_system_prompt(), ai_client_get_model());
    } else if (strncmp(line, "/system ", 8) == 0) {
        const char *p = line + 8;
        while (*p == ' ') p++;
        ai_client_set_system_prompt(p);
        uart_printf("[OK] System prompt updated.\r\n\r\n");
    } else {
        uart_printf("[ERR] Unknown command: %s (type /help)\r\n\r\n", line);
    }
}

typedef enum {
    INPUT_NONE = 0,
    INPUT_TEXT,
    INPUT_VOICE,
} input_kind_t;

static input_kind_t read_user_input(char *buf, size_t max_len, size_t *out_len)
{
    size_t pos = 0;
    bool prev_cr = false;
    *out_len = 0;

    if (board_button_is_ready()) {
        board_button_debounce_reset();
    }
    if (wuw_detector_is_ready() && wuw_detector_is_enabled() &&
        board_audio_is_ready() && asr_client_has_api_key()) {
        wuw_detector_resume();
    }

    while (1) {
        uint8_t ch = 0;
        int r = uart_read_bytes(AGENT_UART_PORT, &ch, 1, pdMS_TO_TICKS(10));
        if (r <= 0) {
            if (pos == 0 && board_audio_is_ready() && asr_client_has_api_key()) {
                float wake_prob = 0.0f;
                if (wuw_detector_take_trigger(&wake_prob)) {
                    wuw_detector_pause();
                    uart_printf("\r\n[WUW] Wake word detected (\"%s\", prob=%.2f)!\r\n",
                                wuw_detector_get_word(), (double)wake_prob);
                    if (board_oled_is_ready()) {
                        board_oled_show_lines("Wake: XiaoLi", "Listening...", "Speak now", "");
                    }
                    board_audio_beep(1046, 90, 0);
                    if (capture_voice_and_asr(buf, max_len)) {
                        *out_len = strlen(buf);
                        return INPUT_VOICE;
                    }
                    board_button_debounce_reset();
                    wuw_detector_resume();
                    uart_printf("\r\n\033[1;36mYou>\033[0m ");
                    continue;
                }
            }
            if (pos == 0 && board_button_is_ready()) {
                bool pressed = false;
                bool changed = false;
                board_button_poll_debounced(&pressed, &changed);
                if (changed && pressed) {
                    int64_t press_start_us = esp_timer_get_time();
                    bool beeped_5s = false;
                    bool beeped_10s = false;
                    bool paused_wuw = false;

                    while (pressed) {
                        int64_t elapsed_ms = (esp_timer_get_time() - press_start_us) / 1000;
                        if (!beeped_5s && elapsed_ms >= 5000) {
                            beeped_5s = true;
                            if (!paused_wuw) {
                                wuw_detector_pause();
                                paused_wuw = true;
                            }
                            uart_printf("\r\n[BTN] BOOT held 5s (release for Wi-Fi AP, keep holding 10s to clear DeepSeek Key)...\r\n");
                            if (board_oled_is_ready()) {
                                board_oled_show_lines("BOOT 5s: WiFi", "Release -> AP", "Hold 10s: Reset", "DeepSeek Key");
                            }
                            board_audio_beep(1046, 120, 0);
                        }
                        if (!beeped_10s && elapsed_ms >= 10000) {
                            beeped_10s = true;
                            uart_printf("[BTN] BOOT held 10s: clearing Wi-Fi & DeepSeek Key...\r\n");
                            if (board_oled_is_ready()) {
                                board_oled_show_lines("BOOT 10s: Reset", "Clearing WiFi", "& DeepSeek Key", "Opening AP...");
                            }
                            board_audio_beep(784, 500, 0);
                            break;
                        }
                        vTaskDelay(pdMS_TO_TICKS(20));
                        board_button_poll_debounced(&pressed, NULL);
                    }

                    if (beeped_10s) {
                        wifi_config_reset_all_for_portal();
                        enter_wifi_portal_mode(true);
                    } else if (beeped_5s) {
                        wifi_config_reset_wifi_only();
                        enter_wifi_portal_mode(false);
                    } else if (board_audio_is_ready() && asr_client_has_api_key()) {
                        wuw_detector_pause();
                        if (capture_voice_and_asr(buf, max_len)) {
                            *out_len = strlen(buf);
                            return INPUT_VOICE;
                        }
                        board_button_debounce_reset();
                        wuw_detector_resume();
                        uart_printf("\r\n\033[1;36mYou>\033[0m ");
                    } else {
                        board_button_debounce_reset();
                    }
                }
            }
            continue;
        }

        if (ch == '\r') {
            prev_cr = true;
            uart_write_str("\r\n", 2);
            break;
        }
        if (ch == '\n') {
            if (prev_cr) {
                prev_cr = false;
                continue;
            }
            uart_write_str("\r\n", 2);
            break;
        }
        prev_cr = false;

        if (ch == 0x03) { // Ctrl+C: cancel current input
            uart_write_str("^C\r\n", 4);
            pos = 0;
            buf[0] = '\0';
            return INPUT_NONE;
        }

        if (ch == 0x08 || ch == 0x7F) { // Backspace / DEL (UTF-8 aware)
            if (pos > 0) {
                bool multibyte = ((uint8_t)buf[pos - 1] & 0x80) != 0;
                while (pos > 0 && ((uint8_t)buf[pos - 1] & 0xC0) == 0x80) {
                    pos--;
                }
                if (pos > 0) {
                    pos--;
                }
                if (multibyte) {
                    uart_write_str("\b\b  \b\b", 6);
                } else {
                    uart_write_str("\b \b", 3);
                }
            }
            continue;
        }

        if (ch < 0x20 && ch != '\t') {
            continue;
        }

        if (pos < max_len - 1) {
            buf[pos++] = (char)ch;
            uart_write_str((const char *)&ch, 1);
        }
    }

    if (pos > 0) {
        wuw_detector_pause();
    }
    buf[pos] = '\0';
    *out_len = pos;
    return (pos > 0) ? INPUT_TEXT : INPUT_NONE;
}

static void run_chat_turn(const char *prompt, bool is_voice)
{
    if (board_oled_is_ready()) {
        const char *mdl = ai_client_get_model();
        board_oled_show_lines((mdl && mdl[0]) ? mdl : AGENT_CHIP_NAME, "AI: Thinking...", "", "");
    }

    stream_ui_state_t ui = {
        .in_reasoning = false,
        .printed_ai_header = false,
        .is_voice = is_voice,
        .tts_enabled = (s_voice_auto_tts && tts_client_has_audio_sink() && tts_client_has_api_key()),
    };
    char err_buf[256] = {0};

    esp_err_t err = ai_client_chat(prompt, on_ai_token,
                                   is_voice ? NULL : check_uart_abort,
                                   &ui, err_buf, sizeof(err_buf));
    rgb_led_stop();

    if (ui.in_reasoning) {
        uart_printf("\033[0m");
    }

    if (err == ESP_ERR_INVALID_STATE) {
        if (ui.tts) {
            tts_stream_abort(ui.tts);
            ui.tts = NULL;
        }
        uart_printf("\r\n[Aborted]\r\n\r\n");
    } else if (err != ESP_OK) {
        if (ui.tts) {
            tts_stream_abort(ui.tts);
            ui.tts = NULL;
        }
        uart_printf("\r\n[ERR] %s\r\n\r\n", err_buf[0] ? err_buf : esp_err_to_name(err));
    } else {
        uart_printf("\r\n\r\n");
        if (ui.tts_enabled && !ui.tts_failed) {
            tts_stream_flush_buf(&ui, true);
        }
        if (ui.tts) {
            char tts_err[256] = {0};
            esp_err_t terr = tts_stream_finish(ui.tts,
                                               is_voice ? NULL : check_uart_abort,
                                               NULL,
                                               tts_err, sizeof(tts_err), NULL);
            ui.tts = NULL;
            if (terr == ESP_ERR_INVALID_STATE) {
                uart_printf("[TTS Aborted]\r\n\r\n");
            } else if (terr != ESP_OK) {
                uart_printf("[TTS ERR] %s\r\n\r\n", tts_err[0] ? tts_err : esp_err_to_name(terr));
            }
        } else if (ui.tts_failed && ui.tts_err[0]) {
            uart_printf("[TTS ERR] %s\r\n\r\n", ui.tts_err);
        }
    }

    if (is_voice) {
        uart_flush_input(AGENT_UART_PORT);
    }
    oled_show_default_status();
    if (board_button_is_ready()) {
        board_button_debounce_reset();
    }
}

void app_main(void)
{
    // Suppress noisy INFO logs to keep serial chat clean
    esp_log_level_set("*", ESP_LOG_ERROR);

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    // Install UART0 driver for buffered RX & clean interactive I/O
    ESP_ERROR_CHECK(uart_driver_install(AGENT_UART_PORT, AGENT_UART_RX_BUF, 0, 0, NULL, 0));

    rgb_led_init();
    esp_err_t audio_err = board_audio_init();
    esp_err_t oled_err = board_oled_init();
    esp_err_t btn_err = board_button_init();
    (void)btn_err;

    char wifi_ssid[33] = {0};
    char wifi_pass[65] = {0};
    bool has_ssid = wifi_config_load_wifi(wifi_ssid, sizeof(wifi_ssid),
                                          wifi_pass, sizeof(wifi_pass),
                                          &s_wifi_from_nvs);
    snprintf(s_active_ssid, sizeof(s_active_ssid), "%s", wifi_ssid);

    if (board_oled_is_ready()) {
        char boot_ssid[40];
        snprintf(boot_ssid, sizeof(boot_ssid), "SSID:%s", s_active_ssid[0] ? s_active_ssid : "(none)");
        board_oled_show_lines(AGENT_CHIP_NAME,
                              "Booting...",
                              boot_ssid,
                              (audio_err == ESP_OK) ? "Audio: OK" : "Audio: ERR");
    }

    uart_printf("\r\n========================================\r\n");
    uart_printf("  %s Serial AI Agent\r\n", AGENT_CHIP_NAME);
    uart_printf("========================================\r\n");
    uart_printf("Board Audio: %s (vol=%.4g%%)\r\n",
                (audio_err == ESP_OK) ? "ready" : esp_err_to_name(audio_err),
                (double)board_audio_get_volume());
    uart_printf("Board OLED : %s (%dx%d)\r\n",
                (oled_err == ESP_OK) ? "ready" : esp_err_to_name(oled_err),
                BOARD_DISPLAY_WIDTH, BOARD_DISPLAY_HEIGHT);

    if (!has_ssid) {
        uart_printf("[WARN] No Wi-Fi configured; entering Captive Portal config mode...\r\n");
        enter_wifi_portal_mode(wifi_config_is_deepseek_required());
    }

    uart_printf("Connecting to Wi-Fi '%s' (%s)...\r\n",
                wifi_ssid, s_wifi_from_nvs ? "NVS" : "default");

    if (!wifi_init_sta(wifi_ssid, wifi_pass)) {
        uart_printf("[WARN] Failed to connect to Wi-Fi '%s'; entering Captive Portal config mode...\r\n",
                    wifi_ssid);
        enter_wifi_portal_mode(wifi_config_is_deepseek_required());
    }

    ai_client_init();
    char ds_tok[192] = {0};
    if (wifi_config_load_deepseek_token(ds_tok, sizeof(ds_tok))) {
        ai_client_use_deepseek(ds_tok);
        s_using_nvs_deepseek = true;
    }
    tts_client_init();
    asr_client_init();
    esp_err_t vad_err = vad_recorder_init();
    if (vad_err != ESP_OK) {
        uart_printf("[WARN] VADNet init failed (%s); using hold-to-talk.\r\n",
                    esp_err_to_name(vad_err));
    }
    esp_err_t wuw_err = wuw_detector_init();
    if (wuw_err != ESP_OK) {
        uart_printf("[WARN] WuW init failed (%s).\r\n", esp_err_to_name(wuw_err));
    }
    if (board_audio_is_ready()) {
        const tts_audio_sink_t sink = {
            .is_ready = board_tts_sink_is_ready,
            .stream_start = board_tts_sink_start,
            .stream_write_pcm16_mono = board_tts_sink_write,
            .stream_stop = board_tts_sink_stop,
            .ctx = NULL,
        };
        tts_client_set_audio_sink(&sink);
    }
    oled_show_default_status();

    uart_printf("[OK] Wi-Fi connected! IP: %s\r\n", s_ip_str);
    uart_printf("[OK] AI Server: %s | Model: %s\r\n", ai_client_get_base_url(), ai_client_get_model());
    uart_printf("Type your prompt + Enter, say \"小李小李\", or press BOOT (GPIO%d) to talk (hold 5s=Wi-Fi AP, 10s=reset all). Type /help for commands.\r\n\r\n",
                BOARD_MIC_BUTTON_GPIO);

    static char input_buf[INPUT_LINE_MAX];

    while (1) {
        uart_printf("\033[1;36mYou>\033[0m ");
        size_t len = 0;
        input_kind_t kind = read_user_input(input_buf, sizeof(input_buf), &len);
        if (kind == INPUT_NONE || len == 0) {
            continue;
        }

        // Trim leading/trailing whitespace
        char *start = input_buf;
        while (*start == ' ' || *start == '\t') {
            start++;
        }
        size_t slen = strlen(start);
        while (slen > 0 && (start[slen - 1] == ' ' || start[slen - 1] == '\t')) {
            start[--slen] = '\0';
        }

        if (slen == 0) {
            continue;
        }

        if (kind == INPUT_VOICE) {
            uart_printf("\033[1;36mYou (Voice)>\033[0m %s\r\n", start);
            run_chat_turn(start, true);
            continue;
        }

        if (start[0] == '/') {
            handle_command(start);
            continue;
        }

        run_chat_turn(start, false);
    }
}
