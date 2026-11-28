#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t wuw_detector_init(void);
bool wuw_detector_is_ready(void);
bool wuw_detector_is_enabled(void);
void wuw_detector_set_enabled(bool enable);

void wuw_detector_resume(void);
void wuw_detector_pause(void);
bool wuw_detector_take_trigger(float *out_prob);

const char *wuw_detector_get_model_name(void);
const char *wuw_detector_get_word(void);
float wuw_detector_get_threshold(void);
esp_err_t wuw_detector_set_threshold(float threshold);
esp_err_t wuw_detector_set_word(const char *pinyin);

#ifdef __cplusplus
}
#endif
