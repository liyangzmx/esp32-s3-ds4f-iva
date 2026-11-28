#pragma once

#include <stdbool.h>
#include <stdint.h>

/**
 * Initialize onboard status LED:
 * - WS2812 RGB mode on ESP32-S3: auto-drives both GPIO48 and GPIO38
 * - WS2812 RGB mode on other targets: drives CONFIG_AGENT_LED_GPIO
 * - Standard GPIO LED mode (default on ESP32): drives CONFIG_AGENT_LED_GPIO
 */
void rgb_led_init(void);

/**
 * Notify the RGB LED controller that an AI output token just arrived.
 * Triggers colorful flashing while tokens are streaming.
 */
void rgb_led_notify_token(void);

/**
 * Immediately stop flashing and turn off the RGB LED.
 */
void rgb_led_stop(void);

/**
 * Run a short colorful test flash (~1.5s) and turn off.
 */
void rgb_led_test(void);
