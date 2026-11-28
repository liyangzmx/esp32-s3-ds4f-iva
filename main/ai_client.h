#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#define AI_DEEPSEEK_BASE_URL "https://api.deepseek.com"
#define AI_DEEPSEEK_MODEL    "deepseek-flash"

typedef void (*ai_output_cb_t)(const char *text, size_t len, bool is_reasoning, void *ctx);
typedef bool (*ai_abort_cb_t)(void *ctx);

void ai_client_init(void);
void ai_client_clear_history(void);
int  ai_client_get_history_count(void);
const char *ai_client_get_last_reply(void);

void ai_client_set_model(const char *model);
const char *ai_client_get_model(void);

void ai_client_set_base_url(const char *url);
const char *ai_client_get_base_url(void);

void ai_client_set_api_key(const char *key);
const char *ai_client_get_api_key(void);
bool ai_client_has_api_key(void);
void ai_client_use_deepseek(const char *token);

void ai_client_set_thinking(bool enable);
bool ai_client_get_thinking(void);

void ai_client_set_web_search(bool enable);
bool ai_client_get_web_search(void);

void ai_client_set_system_prompt(const char *prompt);
const char *ai_client_get_system_prompt(void);

/**
 * Send a user prompt to the OpenAI-compatible /chat/completions endpoint
 * with SSE streaming. Tokens are delivered incrementally via output_cb.
 */
esp_err_t ai_client_chat(const char *user_prompt,
                         ai_output_cb_t output_cb,
                         ai_abort_cb_t abort_cb,
                         void *ctx,
                         char *err_buf,
                         size_t err_buf_size);

/**
 * Fetch available model IDs from GET <base_url>/models.
 */
esp_err_t ai_client_list_models(ai_output_cb_t output_cb,
                                void *ctx,
                                char *err_buf,
                                size_t err_buf_size);
