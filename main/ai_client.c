#include "ai_client.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"

#if CONFIG_IDF_TARGET_ESP32S3
#define AGENT_CHIP_NAME "ESP32-S3"
#elif CONFIG_IDF_TARGET_ESP32
#define AGENT_CHIP_NAME "ESP32"
#else
#define AGENT_CHIP_NAME CONFIG_IDF_TARGET
#endif

#define MAX_HISTORY_MSGS   (CONFIG_AGENT_MAX_HISTORY_TURNS * 2)
#define SSE_LINE_BUF_SIZE  4096
#define HTTP_READ_BUF_SIZE 1024
#define MAX_REPLY_STORE    8192

typedef struct {
    char *role;
    char *content;
} chat_msg_t;

typedef struct {
    char tag_buf[16];
    size_t tag_len;
    bool in_think;
    bool skip_ws_after_close;
} think_filter_t;

static chat_msg_t s_history[MAX_HISTORY_MSGS];
static int s_history_count = 0;

static char s_base_url[192];
static char s_api_key[192];
static char s_model[128];
static char s_system_prompt[512];
static bool s_enable_thinking = false;
static bool s_enable_web_search = true;

static void history_pop_oldest_pair(void)
{
    int remove_n = (s_history_count >= 2) ? 2 : s_history_count;
    for (int i = 0; i < remove_n; i++) {
        free(s_history[i].role);
        free(s_history[i].content);
    }
    for (int i = remove_n; i < s_history_count; i++) {
        s_history[i - remove_n] = s_history[i];
    }
    s_history_count -= remove_n;
}

static void history_append(const char *role, const char *content)
{
    if (s_history_count >= MAX_HISTORY_MSGS) {
        history_pop_oldest_pair();
    }
    char *r = strdup(role);
    char *c = strdup(content);
    if (!r || !c) {
        free(r);
        free(c);
        return;
    }
    s_history[s_history_count].role = r;
    s_history[s_history_count].content = c;
    s_history_count++;
}

void ai_client_init(void)
{
    strncpy(s_base_url, CONFIG_AGENT_API_BASE_URL, sizeof(s_base_url) - 1);
    s_base_url[sizeof(s_base_url) - 1] = '\0';

    strncpy(s_api_key, CONFIG_AGENT_API_KEY, sizeof(s_api_key) - 1);
    s_api_key[sizeof(s_api_key) - 1] = '\0';

    strncpy(s_model, CONFIG_AGENT_DEFAULT_MODEL, sizeof(s_model) - 1);
    s_model[sizeof(s_model) - 1] = '\0';

    strncpy(s_system_prompt,
            "你是运行在 " AGENT_CHIP_NAME " 上的简单语音助手，风格类似干练冷静的智能机器人。"
            "回复会直接用于语音播报，请务必简短干练、直击重点，每次回复尽量不超过100字，通常1到2句话即可；"
            "不要寒暄废话，不要输出Markdown格式、列表符号、引用编号或思考过程，直接给出最终口语化结论。",
            sizeof(s_system_prompt) - 1);
    s_system_prompt[sizeof(s_system_prompt) - 1] = '\0';

    s_enable_thinking = false;
    s_enable_web_search = true;
    s_history_count = 0;
}

void ai_client_clear_history(void)
{
    for (int i = 0; i < s_history_count; i++) {
        free(s_history[i].role);
        free(s_history[i].content);
        s_history[i].role = NULL;
        s_history[i].content = NULL;
    }
    s_history_count = 0;
}

int ai_client_get_history_count(void)
{
    return s_history_count;
}

const char *ai_client_get_last_reply(void)
{
    for (int i = s_history_count - 1; i >= 0; i--) {
        if (s_history[i].role && strcmp(s_history[i].role, "assistant") == 0) {
            return s_history[i].content;
        }
    }
    return NULL;
}

void ai_client_set_model(const char *model)
{
    if (model && model[0]) {
        strncpy(s_model, model, sizeof(s_model) - 1);
        s_model[sizeof(s_model) - 1] = '\0';
    }
}

const char *ai_client_get_model(void)
{
    return s_model;
}

void ai_client_set_base_url(const char *url)
{
    if (url && url[0]) {
        strncpy(s_base_url, url, sizeof(s_base_url) - 1);
        s_base_url[sizeof(s_base_url) - 1] = '\0';
        size_t len = strlen(s_base_url);
        while (len > 1 && s_base_url[len - 1] == '/') {
            s_base_url[--len] = '\0';
        }
    }
}

const char *ai_client_get_base_url(void)
{
    return s_base_url;
}

void ai_client_set_api_key(const char *key)
{
    if (key) {
        strncpy(s_api_key, key, sizeof(s_api_key) - 1);
        s_api_key[sizeof(s_api_key) - 1] = '\0';
    }
}

const char *ai_client_get_api_key(void)
{
    return s_api_key;
}

bool ai_client_has_api_key(void)
{
    return s_api_key[0] != '\0';
}

void ai_client_use_deepseek(const char *token)
{
    if (token && token[0]) {
        ai_client_set_base_url(AI_DEEPSEEK_BASE_URL);
        ai_client_set_model(AI_DEEPSEEK_MODEL);
        ai_client_set_api_key(token);
    }
}

void ai_client_set_thinking(bool enable)
{
    s_enable_thinking = enable;
}

bool ai_client_get_thinking(void)
{
    return s_enable_thinking;
}

void ai_client_set_web_search(bool enable)
{
    s_enable_web_search = enable;
}

bool ai_client_get_web_search(void)
{
    return s_enable_web_search;
}

void ai_client_set_system_prompt(const char *prompt)
{
    if (prompt) {
        strncpy(s_system_prompt, prompt, sizeof(s_system_prompt) - 1);
        s_system_prompt[sizeof(s_system_prompt) - 1] = '\0';
    }
}

const char *ai_client_get_system_prompt(void)
{
    return s_system_prompt;
}

static void emit_clean_chunk(const char *text,
                             size_t len,
                             ai_output_cb_t output_cb,
                             void *ctx,
                             char *reply_buf,
                             size_t *reply_len)
{
    if (!text || len == 0) {
        return;
    }
    if (output_cb) {
        output_cb(text, len, false, ctx);
    }
    if (reply_buf && reply_len && (*reply_len + len < MAX_REPLY_STORE - 1)) {
        memcpy(reply_buf + *reply_len, text, len);
        *reply_len += len;
        reply_buf[*reply_len] = '\0';
    }
}

static void think_filter_feed(think_filter_t *tf,
                              const char *text,
                              size_t len,
                              ai_output_cb_t output_cb,
                              void *ctx,
                              char *reply_buf,
                              size_t *reply_len)
{
    char out_chunk[128];
    size_t out_len = 0;

    for (size_t i = 0; i < len; i++) {
        char c = text[i];

        if (tf->tag_len > 0) {
            if (c == '<') {
                if (!tf->in_think) {
                    if (out_len > 0) {
                        emit_clean_chunk(out_chunk, out_len, output_cb, ctx, reply_buf, reply_len);
                        out_len = 0;
                    }
                    emit_clean_chunk(tf->tag_buf, tf->tag_len, output_cb, ctx, reply_buf, reply_len);
                }
                tf->tag_buf[0] = '<';
                tf->tag_len = 1;
                continue;
            }

            tf->tag_buf[tf->tag_len++] = c;
            if (c == '>') {
                tf->tag_buf[tf->tag_len] = '\0';
                if (strcasecmp(tf->tag_buf, "<think>") == 0 ||
                    strcasecmp(tf->tag_buf, "<thinking>") == 0) {
                    tf->in_think = true;
                    tf->skip_ws_after_close = false;
                } else if (tf->in_think &&
                           (strcasecmp(tf->tag_buf, "</think>") == 0 ||
                            strcasecmp(tf->tag_buf, "</thinking>") == 0)) {
                    tf->in_think = false;
                    tf->skip_ws_after_close = true;
                } else if (!tf->in_think) {
                    if (out_len > 0) {
                        emit_clean_chunk(out_chunk, out_len, output_cb, ctx, reply_buf, reply_len);
                        out_len = 0;
                    }
                    emit_clean_chunk(tf->tag_buf, tf->tag_len, output_cb, ctx, reply_buf, reply_len);
                }
                tf->tag_len = 0;
                continue;
            }

            if (c == '\r' || c == '\n' || tf->tag_len >= 12) {
                if (!tf->in_think) {
                    if (out_len > 0) {
                        emit_clean_chunk(out_chunk, out_len, output_cb, ctx, reply_buf, reply_len);
                        out_len = 0;
                    }
                    emit_clean_chunk(tf->tag_buf, tf->tag_len, output_cb, ctx, reply_buf, reply_len);
                }
                tf->tag_len = 0;
            }
            continue;
        }

        if (c == '<') {
            tf->skip_ws_after_close = false;
            tf->tag_buf[0] = '<';
            tf->tag_len = 1;
            continue;
        }

        if (tf->in_think) {
            continue;
        }

        if (tf->skip_ws_after_close) {
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                continue;
            }
            tf->skip_ws_after_close = false;
        }

        out_chunk[out_len++] = c;
        if (out_len == sizeof(out_chunk)) {
            emit_clean_chunk(out_chunk, out_len, output_cb, ctx, reply_buf, reply_len);
            out_len = 0;
        }
    }

    if (out_len > 0) {
        emit_clean_chunk(out_chunk, out_len, output_cb, ctx, reply_buf, reply_len);
    }
}

static void think_filter_flush(think_filter_t *tf,
                               ai_output_cb_t output_cb,
                               void *ctx,
                               char *reply_buf,
                               size_t *reply_len)
{
    if (tf->tag_len > 0 && !tf->in_think) {
        emit_clean_chunk(tf->tag_buf, tf->tag_len, output_cb, ctx, reply_buf, reply_len);
    }
    tf->tag_len = 0;
}

static char *build_request_json(const char *user_prompt)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return NULL;
    }

    cJSON_AddStringToObject(root, "model", s_model);
    cJSON_AddBoolToObject(root, "stream", true);

    if (strstr(s_base_url, "api.deepseek.com") == NULL) {
        cJSON *kwargs = cJSON_CreateObject();
        if (kwargs) {
            cJSON_AddBoolToObject(kwargs, "enable_thinking", s_enable_thinking);
            cJSON_AddItemToObject(root, "chat_template_kwargs", kwargs);
        }
    } else {
        cJSON *thinking = cJSON_CreateObject();
        if (thinking) {
            cJSON_AddStringToObject(thinking, "type", s_enable_thinking ? "enabled" : "disabled");
            cJSON_AddItemToObject(root, "thinking", thinking);
        }
        if (s_enable_web_search) {
            cJSON *tools = cJSON_CreateArray();
            if (tools) {
                cJSON *t_search = cJSON_CreateObject();
                cJSON_AddStringToObject(t_search, "type", "deepseek_web_search");
                cJSON_AddStringToObject(t_search, "name", "deepseek_web_search");
                cJSON_AddItemToArray(tools, t_search);

                cJSON *t_read = cJSON_CreateObject();
                cJSON_AddStringToObject(t_read, "type", "deepseek_read_url");
                cJSON_AddStringToObject(t_read, "name", "deepseek_read_url");
                cJSON_AddItemToArray(tools, t_read);

                cJSON_AddItemToObject(root, "tools", tools);
            }
        }
    }

    cJSON *messages = cJSON_CreateArray();
    if (!messages) {
        cJSON_Delete(root);
        return NULL;
    }
    cJSON_AddItemToObject(root, "messages", messages);

    if (s_system_prompt[0] != '\0') {
        char full_sys[768];
        snprintf(full_sys, sizeof(full_sys),
                 "%s 当前驱动模型为 %s，如果用户询问你的模型或身份，请直接如实说明。",
                 s_system_prompt, s_model);
        cJSON *sys_msg = cJSON_CreateObject();
        cJSON_AddStringToObject(sys_msg, "role", "system");
        cJSON_AddStringToObject(sys_msg, "content", full_sys);
        cJSON_AddItemToArray(messages, sys_msg);
    }

    for (int i = 0; i < s_history_count; i++) {
        cJSON *m = cJSON_CreateObject();
        cJSON_AddStringToObject(m, "role", s_history[i].role);
        cJSON_AddStringToObject(m, "content", s_history[i].content);
        cJSON_AddItemToArray(messages, m);
    }

    cJSON *cur = cJSON_CreateObject();
    cJSON_AddStringToObject(cur, "role", "user");
    cJSON_AddStringToObject(cur, "content", user_prompt);
    cJSON_AddItemToArray(messages, cur);

    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return body;
}

static void process_sse_line(const char *line,
                             think_filter_t *tf,
                             ai_output_cb_t output_cb,
                             void *ctx,
                             char *reply_buf,
                             size_t *reply_len,
                             bool *done_flag)
{
    if (!line || line[0] == '\0' || line[0] == ':') {
        return;
    }

    if (strncmp(line, "data:", 5) != 0) {
        return;
    }

    const char *payload = line + 5;
    while (*payload == ' ') {
        payload++;
    }

    if (strcmp(payload, "[DONE]") == 0) {
        *done_flag = true;
        return;
    }

    cJSON *json = cJSON_Parse(payload);
    if (!json) {
        return;
    }

    cJSON *choices = cJSON_GetObjectItem(json, "choices");
    if (cJSON_IsArray(choices) && cJSON_GetArraySize(choices) > 0) {
        cJSON *choice0 = cJSON_GetArrayItem(choices, 0);
        cJSON *delta = cJSON_GetObjectItem(choice0, "delta");
        if (cJSON_IsObject(delta)) {
            cJSON *reasoning = cJSON_GetObjectItem(delta, "reasoning_content");
            if (!cJSON_IsString(reasoning)) {
                reasoning = cJSON_GetObjectItem(delta, "reasoning");
            }
            if (s_enable_thinking && cJSON_IsString(reasoning) &&
                reasoning->valuestring && reasoning->valuestring[0] != '\0') {
                if (output_cb) {
                    output_cb(reasoning->valuestring, strlen(reasoning->valuestring), true, ctx);
                }
            }

            cJSON *content = cJSON_GetObjectItem(delta, "content");
            if (cJSON_IsString(content) && content->valuestring && content->valuestring[0] != '\0') {
                think_filter_feed(tf, content->valuestring, strlen(content->valuestring),
                                  output_cb, ctx, reply_buf, reply_len);
            }
        }
    }

    cJSON_Delete(json);
}

esp_err_t ai_client_chat(const char *user_prompt,
                         ai_output_cb_t output_cb,
                         ai_abort_cb_t abort_cb,
                         void *ctx,
                         char *err_buf,
                         size_t err_buf_size)
{
    if (err_buf && err_buf_size > 0) {
        err_buf[0] = '\0';
    }

    char *body = build_request_json(user_prompt);
    if (!body) {
        snprintf(err_buf, err_buf_size, "Failed to allocate JSON request body");
        return ESP_ERR_NO_MEM;
    }

    char url[256];
    snprintf(url, sizeof(url), "%s/chat/completions", s_base_url);

    esp_http_client_config_t config = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 60000,
        .buffer_size = 4096,
        .buffer_size_tx = 2048,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        free(body);
        snprintf(err_buf, err_buf_size, "esp_http_client_init failed");
        return ESP_FAIL;
    }

    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_header(client, "Accept", "text/event-stream");
    if (s_api_key[0] != '\0') {
        char auth[224];
        snprintf(auth, sizeof(auth), "Bearer %s", s_api_key);
        esp_http_client_set_header(client, "Authorization", auth);
    }

    size_t body_len = strlen(body);
    esp_err_t err = esp_http_client_open(client, (int)body_len);
    if (err != ESP_OK) {
        snprintf(err_buf, err_buf_size, "HTTP connect failed: %s (%s)", esp_err_to_name(err), url);
        esp_http_client_cleanup(client);
        free(body);
        return err;
    }

    size_t written_total = 0;
    while (written_total < body_len) {
        int w = esp_http_client_write(client, body + written_total, (int)(body_len - written_total));
        if (w < 0) {
            snprintf(err_buf, err_buf_size, "HTTP write failed");
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            free(body);
            return ESP_FAIL;
        }
        written_total += (size_t)w;
    }
    free(body);

    int64_t content_len = esp_http_client_fetch_headers(client);
    if (content_len < 0) {
        snprintf(err_buf, err_buf_size, "HTTP fetch headers failed");
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return ESP_FAIL;
    }

    int status = esp_http_client_get_status_code(client);
    if (status != 200) {
        char resp[384] = {0};
        int r = esp_http_client_read(client, resp, sizeof(resp) - 1);
        if (r > 0) {
            resp[r] = '\0';
        }
        snprintf(err_buf, err_buf_size, "HTTP %d: %s", status, resp[0] ? resp : "(empty)");
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return ESP_FAIL;
    }

    char *line_buf = malloc(SSE_LINE_BUF_SIZE);
    char *read_buf = malloc(HTTP_READ_BUF_SIZE);
    char *reply_buf = malloc(MAX_REPLY_STORE);
    if (!line_buf || !read_buf || !reply_buf) {
        free(line_buf);
        free(read_buf);
        free(reply_buf);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        snprintf(err_buf, err_buf_size, "Out of memory allocating stream buffers");
        return ESP_ERR_NO_MEM;
    }

    size_t line_len = 0;
    size_t reply_len = 0;
    reply_buf[0] = '\0';
    bool done = false;
    bool aborted = false;
    think_filter_t tf = {0};

    while (!done) {
        if (abort_cb && abort_cb(ctx)) {
            aborted = true;
            break;
        }

        int r = esp_http_client_read(client, read_buf, HTTP_READ_BUF_SIZE);
        if (r < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
            snprintf(err_buf, err_buf_size, "HTTP stream read error (errno=%d)", errno);
            err = ESP_FAIL;
            break;
        }
        if (r == 0) {
            if (esp_http_client_is_complete_data_received(client)) {
                break;
            }
            // Connection closed by server cleanly
            break;
        }

        for (int i = 0; i < r; i++) {
            char ch = read_buf[i];
            if (ch == '\n') {
                while (line_len > 0 && line_buf[line_len - 1] == '\r') {
                    line_len--;
                }
                line_buf[line_len] = '\0';
                process_sse_line(line_buf, &tf, output_cb, ctx, reply_buf, &reply_len, &done);
                line_len = 0;
                if (done) {
                    break;
                }
            } else if (line_len < SSE_LINE_BUF_SIZE - 1) {
                line_buf[line_len++] = ch;
            }
        }
    }

    if (!aborted && err == ESP_OK) {
        think_filter_flush(&tf, output_cb, ctx, reply_buf, &reply_len);
    }

    if (!aborted && err == ESP_OK && reply_len > 0) {
        history_append("user", user_prompt);
        history_append("assistant", reply_buf);
    }

    free(line_buf);
    free(read_buf);
    free(reply_buf);
    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    return aborted ? ESP_ERR_INVALID_STATE : err;
}

esp_err_t ai_client_list_models(ai_output_cb_t output_cb,
                                void *ctx,
                                char *err_buf,
                                size_t err_buf_size)
{
    if (err_buf && err_buf_size > 0) {
        err_buf[0] = '\0';
    }

    char url[256];
    snprintf(url, sizeof(url), "%s/models", s_base_url);

    esp_http_client_config_t config = {
        .url = url,
        .method = HTTP_METHOD_GET,
        .timeout_ms = 10000,
        .buffer_size = 2048,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        snprintf(err_buf, err_buf_size, "esp_http_client_init failed");
        return ESP_FAIL;
    }

    if (s_api_key[0] != '\0') {
        char auth[224];
        snprintf(auth, sizeof(auth), "Bearer %s", s_api_key);
        esp_http_client_set_header(client, "Authorization", auth);
    }

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        snprintf(err_buf, err_buf_size, "HTTP connect failed: %s", esp_err_to_name(err));
        esp_http_client_cleanup(client);
        return err;
    }

    esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);

    char *resp = malloc(8192);
    if (!resp) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        snprintf(err_buf, err_buf_size, "Out of memory");
        return ESP_ERR_NO_MEM;
    }

    size_t total = 0;
    int r;
    while ((r = esp_http_client_read(client, resp + total, (int)(8191 - total))) > 0) {
        total += (size_t)r;
        if (total >= 8191) {
            break;
        }
    }
    resp[total] = '\0';

    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    if (status != 200) {
        snprintf(err_buf, err_buf_size, "HTTP %d: %s", status, resp);
        free(resp);
        return ESP_FAIL;
    }

    cJSON *json = cJSON_Parse(resp);
    free(resp);
    if (!json) {
        snprintf(err_buf, err_buf_size, "Invalid JSON from /models");
        return ESP_FAIL;
    }

    cJSON *data = cJSON_GetObjectItem(json, "data");
    if (cJSON_IsArray(data)) {
        int n = cJSON_GetArraySize(data);
        for (int i = 0; i < n; i++) {
            cJSON *item = cJSON_GetArrayItem(data, i);
            cJSON *id = cJSON_GetObjectItem(item, "id");
            if (cJSON_IsString(id) && id->valuestring) {
                char line[192];
                int len = snprintf(line, sizeof(line), "  - %s%s\r\n",
                                   id->valuestring,
                                   (strcmp(id->valuestring, s_model) == 0) ? " (current)" : "");
                if (output_cb && len > 0) {
                    output_cb(line, (size_t)len, false, ctx);
                }
            }
        }
    }

    cJSON_Delete(json);
    return ESP_OK;
}
