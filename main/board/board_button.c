#include "board_button.h"
#include "board_config.h"

#include "driver/gpio.h"
#include "esp_timer.h"

static bool s_ready = false;
static bool s_stable_pressed = false;
static bool s_last_raw = false;
static int64_t s_last_change_us = 0;

bool board_button_is_pressed_raw(void)
{
    if (!s_ready) {
        return false;
    }
    return gpio_get_level(BOARD_MIC_BUTTON_GPIO) == BOARD_MIC_BUTTON_ACTIVE_LEVEL;
}

void board_button_debounce_reset(void)
{
    bool raw = board_button_is_pressed_raw();
    s_stable_pressed = raw;
    s_last_raw = raw;
    s_last_change_us = esp_timer_get_time();
}

esp_err_t board_button_init(void)
{
    if (s_ready) {
        return ESP_OK;
    }

    gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << BOARD_MIC_BUTTON_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = (BOARD_MIC_BUTTON_ACTIVE_LEVEL == 0) ? GPIO_PULLUP_ENABLE : GPIO_PULLUP_DISABLE,
        .pull_down_en = (BOARD_MIC_BUTTON_ACTIVE_LEVEL != 0) ? GPIO_PULLDOWN_ENABLE : GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t err = gpio_config(&cfg);
    if (err != ESP_OK) {
        return err;
    }

    s_ready = true;
    board_button_debounce_reset();
    return ESP_OK;
}

bool board_button_is_ready(void)
{
    return s_ready;
}

bool board_button_poll_debounced(bool *pressed_out, bool *changed_out)
{
    if (changed_out) {
        *changed_out = false;
    }
    if (!s_ready) {
        if (pressed_out) {
            *pressed_out = false;
        }
        return false;
    }

    bool raw = board_button_is_pressed_raw();
    int64_t now_us = esp_timer_get_time();

    if (raw != s_last_raw) {
        s_last_raw = raw;
        s_last_change_us = now_us;
    } else if (raw != s_stable_pressed) {
        if ((now_us - s_last_change_us) >= ((int64_t)BOARD_MIC_BUTTON_DEBOUNCE_MS * 1000LL)) {
            s_stable_pressed = raw;
            if (changed_out) {
                *changed_out = true;
            }
        }
    }

    if (pressed_out) {
        *pressed_out = s_stable_pressed;
    }
    return s_stable_pressed;
}
