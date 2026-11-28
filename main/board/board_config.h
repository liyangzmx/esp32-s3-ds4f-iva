#pragma once

#include "sdkconfig.h"
#include "driver/gpio.h"
#include "driver/i2c_types.h"

/**
 * ESP32-S3 hardware I/O and peripheral pin configuration.
 * Target: ESP32-S3
 * Connected peripherals: I2S MIC (INMP441), I2S DAC/PA (MAX98357A), I2C OLED (SSD1306), WS2812 LED
 */

/* --- I2S Audio --- */
#define BOARD_AUDIO_INPUT_SAMPLE_RATE   16000
#define BOARD_AUDIO_OUTPUT_SAMPLE_RATE  24000
#define BOARD_AUDIO_DMA_DESC_NUM        6
#define BOARD_AUDIO_DMA_FRAME_NUM       240

// Comment out the line below to use Duplex I2S mode (shared BCLK/WS)
#define BOARD_AUDIO_I2S_METHOD_SIMPLEX

#ifdef BOARD_AUDIO_I2S_METHOD_SIMPLEX
#define BOARD_AUDIO_I2S_MIC_GPIO_WS     GPIO_NUM_4
#define BOARD_AUDIO_I2S_MIC_GPIO_SCK    GPIO_NUM_5
#define BOARD_AUDIO_I2S_MIC_GPIO_DIN    GPIO_NUM_6
#define BOARD_AUDIO_I2S_SPK_GPIO_DOUT   GPIO_NUM_7
#define BOARD_AUDIO_I2S_SPK_GPIO_BCLK   GPIO_NUM_15
#define BOARD_AUDIO_I2S_SPK_GPIO_LRCK   GPIO_NUM_16
#else
#define BOARD_AUDIO_I2S_GPIO_WS         GPIO_NUM_4
#define BOARD_AUDIO_I2S_GPIO_BCLK       GPIO_NUM_5
#define BOARD_AUDIO_I2S_GPIO_DIN        GPIO_NUM_6
#define BOARD_AUDIO_I2S_GPIO_DOUT       GPIO_NUM_7
#endif

/* --- Onboard WS2812 RGB LED --- */
#define BOARD_BUILTIN_LED_GPIO          GPIO_NUM_48

/* --- I2C OLED Display (SSD1306) --- */
#define BOARD_DISPLAY_I2C_PORT          I2C_NUM_0
#define BOARD_DISPLAY_SDA_PIN           GPIO_NUM_41
#define BOARD_DISPLAY_SCL_PIN           GPIO_NUM_42
#define BOARD_DISPLAY_I2C_ADDR          0x3C
#define BOARD_DISPLAY_I2C_CLK_HZ        (400 * 1000)
#define BOARD_DISPLAY_WIDTH             128

#if CONFIG_AGENT_BOARD_OLED_SSD1306_128X64
#define BOARD_DISPLAY_HEIGHT            64
#else
#define BOARD_DISPLAY_HEIGHT            32
#endif

#define BOARD_DISPLAY_MIRROR_X          true
#define BOARD_DISPLAY_MIRROR_Y          true

/* --- User / Wake & Reset Button (Onboard BOOT GPIO0, Active-LOW, internal pull-up) --- */
#define BOARD_MIC_BUTTON_GPIO           GPIO_NUM_0
#define BOARD_MIC_BUTTON_ACTIVE_LEVEL   0
#define BOARD_MIC_BUTTON_DEBOUNCE_MS    30
