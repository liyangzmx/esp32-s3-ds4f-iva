#include "rgb_led.h"

#include <stdbool.h>
#include <stdint.h>

#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#if CONFIG_AGENT_LED_MODE_WS2812
#include "led_strip.h"
#elif CONFIG_AGENT_LED_MODE_GPIO
#include "driver/gpio.h"
#endif

#define LED_ACTIVE_TIMEOUT_MS 320
#define LED_TASK_PERIOD_MS    35
#define LED_BRIGHTNESS_MAX    48

#if CONFIG_AGENT_LED_MODE_WS2812
#if CONFIG_IDF_TARGET_ESP32S3
// ESP32-S3-DevKitC-1 v1.0 / common N16R8 boards use GPIO48;
// ESP32-S3-DevKitC-1 v1.1 uses GPIO38.
// Driving both safe GPIOs ensures the onboard WS2812 works on either revision.
static const int s_led_gpios[] = { 48, 38 };
#else
static const int s_led_gpios[] = { CONFIG_AGENT_LED_GPIO };
#endif
#define LED_GPIO_COUNT (sizeof(s_led_gpios) / sizeof(s_led_gpios[0]))

static led_strip_handle_t s_strips[LED_GPIO_COUNT];
#endif

#if !CONFIG_AGENT_LED_MODE_NONE
static SemaphoreHandle_t s_led_mutex = NULL;
static volatile bool s_active = false;
static volatile TickType_t s_last_token_tick = 0;
static volatile uint32_t s_token_pulse = 0;
#endif

#if CONFIG_AGENT_LED_MODE_WS2812
static void hsv_to_rgb(uint16_t h, uint8_t s, uint8_t v, uint8_t *r, uint8_t *g, uint8_t *b)
{
    h %= 360;
    uint8_t region = h / 60;
    uint16_t remainder = (h % 60) * 255 / 60;

    uint8_t p = (uint8_t)(((uint16_t)v * (255 - s)) >> 8);
    uint8_t q = (uint8_t)(((uint16_t)v * (255 - (((uint16_t)s * remainder) >> 8))) >> 8);
    uint8_t t = (uint8_t)(((uint16_t)v * (255 - (((uint16_t)s * (255 - remainder)) >> 8))) >> 8);

    switch (region) {
        case 0: *r = v; *g = t; *b = p; break;
        case 1: *r = q; *g = v; *b = p; break;
        case 2: *r = p; *g = v; *b = t; break;
        case 3: *r = p; *g = q; *b = v; break;
        case 4: *r = t; *g = p; *b = v; break;
        default: *r = v; *g = p; *b = q; break;
    }
}

static void strips_set_rgb(uint8_t r, uint8_t g, uint8_t b)
{
    if (s_led_mutex) xSemaphoreTake(s_led_mutex, portMAX_DELAY);
    for (size_t i = 0; i < LED_GPIO_COUNT; i++) {
        if (s_strips[i]) {
            led_strip_set_pixel(s_strips[i], 0, r, g, b);
            led_strip_refresh(s_strips[i]);
        }
    }
    if (s_led_mutex) xSemaphoreGive(s_led_mutex);
}
#elif CONFIG_AGENT_LED_MODE_GPIO
static void gpio_led_set(bool on)
{
    if (s_led_mutex) xSemaphoreTake(s_led_mutex, portMAX_DELAY);
    gpio_set_level((gpio_num_t)CONFIG_AGENT_LED_GPIO, on ? 1 : 0);
    if (s_led_mutex) xSemaphoreGive(s_led_mutex);
}
#endif

#if !CONFIG_AGENT_LED_MODE_NONE
static void led_clear_all(void)
{
#if CONFIG_AGENT_LED_MODE_WS2812
    if (s_led_mutex) xSemaphoreTake(s_led_mutex, portMAX_DELAY);
    for (size_t i = 0; i < LED_GPIO_COUNT; i++) {
        if (s_strips[i]) {
            led_strip_clear(s_strips[i]);
        }
    }
    if (s_led_mutex) xSemaphoreGive(s_led_mutex);
#elif CONFIG_AGENT_LED_MODE_GPIO
    gpio_led_set(false);
#endif
}

static void rgb_led_task(void *arg)
{
    (void)arg;
#if CONFIG_AGENT_LED_MODE_WS2812
    uint16_t hue = 0;
#endif
    uint8_t phase = 0;
    bool was_on = false;
    uint32_t last_pulse = 0;

    while (1) {
        TickType_t now = xTaskGetTickCount();
        bool should_be_on = s_active &&
                            ((now - s_last_token_tick) <= pdMS_TO_TICKS(LED_ACTIVE_TIMEOUT_MS));

        if (should_be_on) {
            uint32_t cur_pulse = s_token_pulse;
#if CONFIG_AGENT_LED_MODE_WS2812
            // Jump hue slightly faster whenever new tokens arrive for a lively colorful flash
            if (cur_pulse != last_pulse) {
                last_pulse = cur_pulse;
                hue = (hue + 28) % 360;
            } else {
                hue = (hue + 10) % 360;
            }

            // Flash brightness rhythm (pulse between dim and bright while streaming)
            phase = (phase + 1) % 6;
            uint8_t val = (phase < 3) ? LED_BRIGHTNESS_MAX : (LED_BRIGHTNESS_MAX / 4);

            uint8_t r = 0, g = 0, b = 0;
            hsv_to_rgb(hue, 255, val, &r, &g, &b);
            strips_set_rgb(r, g, b);
#elif CONFIG_AGENT_LED_MODE_GPIO
            if (cur_pulse != last_pulse) {
                last_pulse = cur_pulse;
                phase = (phase + 1) % 4;
            } else {
                phase = (phase + 1) % 4;
            }
            gpio_led_set(phase < 2);
#endif
            was_on = true;
        } else {
            if (was_on) {
                led_clear_all();
                was_on = false;
            }
            s_active = false;
        }

        vTaskDelay(pdMS_TO_TICKS(LED_TASK_PERIOD_MS));
    }
}
#endif

void rgb_led_init(void)
{
#if CONFIG_AGENT_LED_MODE_NONE
    return;
#else
    s_led_mutex = xSemaphoreCreateMutex();
#if CONFIG_AGENT_LED_MODE_WS2812
    for (size_t i = 0; i < LED_GPIO_COUNT; i++) {
        led_strip_config_t strip_config = {
            .strip_gpio_num = s_led_gpios[i],
            .max_leds = 1,
        };
        led_strip_rmt_config_t rmt_config = {
            .resolution_hz = 10 * 1000 * 1000, // 10MHz
            .flags.with_dma = false,
        };
        if (led_strip_new_rmt_device(&strip_config, &rmt_config, &s_strips[i]) == ESP_OK) {
            led_strip_clear(s_strips[i]);
        } else {
            s_strips[i] = NULL;
        }
    }
#elif CONFIG_AGENT_LED_MODE_GPIO
    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << CONFIG_AGENT_LED_GPIO),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io_conf);
    gpio_set_level((gpio_num_t)CONFIG_AGENT_LED_GPIO, 0);
#endif

    xTaskCreate(rgb_led_task, "rgb_led", 2560, NULL, 2, NULL);
#endif
}

void rgb_led_notify_token(void)
{
#if !CONFIG_AGENT_LED_MODE_NONE
    s_last_token_tick = xTaskGetTickCount();
    s_token_pulse++;
    s_active = true;
#endif
}

void rgb_led_stop(void)
{
#if !CONFIG_AGENT_LED_MODE_NONE
    s_active = false;
    led_clear_all();
#endif
}

void rgb_led_test(void)
{
#if CONFIG_AGENT_LED_MODE_WS2812
    for (int i = 0; i < 36; i++) {
        uint8_t r = 0, g = 0, b = 0;
        hsv_to_rgb((uint16_t)(i * 10), 255, LED_BRIGHTNESS_MAX, &r, &g, &b);
        strips_set_rgb(r, g, b);
        vTaskDelay(pdMS_TO_TICKS(40));
    }
    led_clear_all();
#elif CONFIG_AGENT_LED_MODE_GPIO
    for (int i = 0; i < 10; i++) {
        gpio_led_set((i % 2) == 0);
        vTaskDelay(pdMS_TO_TICKS(120));
    }
    led_clear_all();
#endif
}
