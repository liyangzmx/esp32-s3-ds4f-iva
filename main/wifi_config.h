#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

bool wifi_config_load_wifi(char *ssid, size_t ssid_sz, char *pass, size_t pass_sz, bool *from_nvs_out);
bool wifi_config_load_deepseek_token(char *token, size_t token_sz);
bool wifi_config_has_deepseek_token(void);
bool wifi_config_is_deepseek_required(void);

esp_err_t wifi_config_save_wifi(const char *ssid, const char *pass);
esp_err_t wifi_config_save_deepseek_token(const char *token);
esp_err_t wifi_config_reset_wifi_only(void);
esp_err_t wifi_config_reset_all_for_portal(void);
esp_err_t wifi_config_clear_all(void);

void wifi_config_start_portal(bool require_ds_token);

#ifdef __cplusplus
}
#endif
