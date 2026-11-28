#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Initialize I2S audio channels according to board_config.h:
 * - Simplex mode: I2S_NUM_0 TX (speaker/PA @ 24 kHz) + I2S_NUM_1 RX (INMP441 mic @ 16 kHz)
 * - Duplex mode:  I2S_NUM_0 TX+RX shared clock
 */
esp_err_t board_audio_init(void);

/**
 * Deinitialize I2S audio channels and free driver resources.
 */
void board_audio_deinit(void);

/**
 * Returns true if board audio I2S channels are initialized.
 */
bool board_audio_is_ready(void);

/**
 * Enable or disable the I2S TX (speaker/PA) channel.
 */
esp_err_t board_audio_enable_output(bool enable);

/**
 * Enable or disable the I2S RX (microphone) channel.
 */
esp_err_t board_audio_enable_input(bool enable);

/**
 * Set/get output volume percentage (0.0f .. 100.0f, default CONFIG_AGENT_TTS_VOLUME = 5).
 * Uses a quadratic loudness curve gain = (volume / 100)^2 computed in double precision
 * into 32-bit I2S slots, preserving precision even at ultra-low levels (e.g. 0.1f, 1.0f).
 */
void board_audio_set_volume(float volume);
float board_audio_get_volume(void);

/**
 * Write mono 16-bit PCM samples to the I2S TX channel (auto-enables TX if needed).
 * Returns the number of samples written, or -1 on error.
 */
int board_audio_write(const int16_t *samples, size_t sample_count, uint32_t timeout_ms);

/**
 * Read mono 16-bit PCM samples from the I2S RX channel (auto-enables RX if needed).
 * Converts 32-bit INMP441 I2S frames via arithmetic shift (>> 12) and clamping.
 * Returns the number of samples read, or -1 on error.
 */
int board_audio_read(int16_t *dest, size_t sample_count, uint32_t timeout_ms);

/**
 * Write silent PCM frames for the specified duration in milliseconds.
 */
esp_err_t board_audio_write_silence_ms(uint32_t duration_ms, uint32_t timeout_ms);

/**
 * Play a pure sine wave beep or 3-note chime (C5-E5-G5 when freq_hz == 0).
 * If vol_pct > 0, temporarily applies vol_pct (0..100) and restores previous volume.
 * Automatically enables TX before playback and disables TX afterwards.
 */
esp_err_t board_audio_beep(uint32_t freq_hz, uint32_t duration_ms, float vol_pct);

#ifdef __cplusplus
}
#endif
