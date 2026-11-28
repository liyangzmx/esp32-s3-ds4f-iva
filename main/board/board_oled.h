#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_lcd_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Initialize I2C master bus and SSD1306 OLED panel according to board_config.h.
 */
esp_err_t board_oled_init(void);

/**
 * Deinitialize SSD1306 panel, panel IO, and I2C master bus.
 */
void board_oled_deinit(void);

/**
 * Returns true if the OLED panel is initialized and ready.
 */
bool board_oled_is_ready(void);

/**
 * Turn OLED display panel on or off.
 */
esp_err_t board_oled_set_power(bool on);

/**
 * Invert or restore OLED display colors.
 */
esp_err_t board_oled_set_invert(bool invert);

/**
 * Clear the entire OLED display (fill framebuffer with 0x00 and flush).
 */
esp_err_t board_oled_clear(void);

/**
 * Draw a monochrome bitmap buffer to the OLED panel.
 */
esp_err_t board_oled_draw_bitmap(int x_start, int y_start, int x_end, int y_end, const void *color_data);

/**
 * Framebuffer drawing helpers (1-bit SSD1306 horizontal page layout).
 */
void board_oled_fb_clear(void);
void board_oled_fb_set_pixel(int x, int y, bool on);
void board_oled_fb_draw_rect(int x, int y, int w, int h, bool on);
void board_oled_fb_draw_text(int x, int y, const char *text, uint8_t scale);
void board_oled_fb_draw_text_wrapped(int x, int y, const char *text);
esp_err_t board_oled_fb_flush(void);

/**
 * Convenience helpers to display up to 4 lines (at y = 0, 8, 16, 24) or a test pattern.
 */
esp_err_t board_oled_show_lines(const char *line0, const char *line1, const char *line2, const char *line3);
esp_err_t board_oled_show_test_pattern(const char *ip_str);

esp_lcd_panel_handle_t board_oled_get_panel(void);
esp_lcd_panel_io_handle_t board_oled_get_panel_io(void);

#ifdef __cplusplus
}
#endif
