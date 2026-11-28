#include "board_oled.h"
#include "board_config.h"

#include <stdio.h>
#include <string.h>

#include "driver/i2c_master.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_ssd1306.h"
#include "esp_log.h"

#define TAG "board_oled"
#define OLED_FB_SIZE (BOARD_DISPLAY_WIDTH * (BOARD_DISPLAY_HEIGHT / 8))

static i2c_master_bus_handle_t s_i2c_bus = NULL;
static esp_lcd_panel_io_handle_t s_panel_io = NULL;
static esp_lcd_panel_handle_t s_panel = NULL;
static bool s_ready = false;
static uint8_t s_fb[OLED_FB_SIZE];

/* Standard 5x7 ASCII font (0x20..0x7E), column-major, bit 0 = top row */
static const uint8_t s_font5x7[95][5] = {
    {0x00, 0x00, 0x00, 0x00, 0x00}, /* ' ' 0x20 */
    {0x00, 0x00, 0x5F, 0x00, 0x00}, /* '!' */
    {0x00, 0x07, 0x00, 0x07, 0x00}, /* '"' */
    {0x14, 0x7F, 0x14, 0x7F, 0x14}, /* '#' */
    {0x24, 0x2A, 0x7F, 0x2A, 0x12}, /* '$' */
    {0x23, 0x13, 0x08, 0x64, 0x62}, /* '%' */
    {0x36, 0x49, 0x55, 0x22, 0x50}, /* '&' */
    {0x00, 0x05, 0x03, 0x00, 0x00}, /* ''' */
    {0x00, 0x1C, 0x22, 0x41, 0x00}, /* '(' */
    {0x00, 0x41, 0x22, 0x1C, 0x00}, /* ')' */
    {0x14, 0x08, 0x3E, 0x08, 0x14}, /* '*' */
    {0x08, 0x08, 0x3E, 0x08, 0x08}, /* '+' */
    {0x00, 0x50, 0x30, 0x00, 0x00}, /* ',' */
    {0x08, 0x08, 0x08, 0x08, 0x08}, /* '-' */
    {0x00, 0x60, 0x60, 0x00, 0x00}, /* '.' */
    {0x20, 0x10, 0x08, 0x04, 0x02}, /* '/' */
    {0x3E, 0x51, 0x49, 0x45, 0x3E}, /* '0' */
    {0x00, 0x42, 0x7F, 0x40, 0x00}, /* '1' */
    {0x42, 0x61, 0x51, 0x49, 0x46}, /* '2' */
    {0x21, 0x41, 0x45, 0x4B, 0x31}, /* '3' */
    {0x18, 0x14, 0x12, 0x7F, 0x10}, /* '4' */
    {0x27, 0x45, 0x45, 0x45, 0x39}, /* '5' */
    {0x3C, 0x4A, 0x49, 0x49, 0x30}, /* '6' */
    {0x01, 0x71, 0x09, 0x05, 0x03}, /* '7' */
    {0x36, 0x49, 0x49, 0x49, 0x36}, /* '8' */
    {0x06, 0x49, 0x49, 0x29, 0x1E}, /* '9' */
    {0x00, 0x36, 0x36, 0x00, 0x00}, /* ':' */
    {0x00, 0x56, 0x36, 0x00, 0x00}, /* ';' */
    {0x08, 0x14, 0x22, 0x41, 0x00}, /* '<' */
    {0x14, 0x14, 0x14, 0x14, 0x14}, /* '=' */
    {0x00, 0x41, 0x22, 0x14, 0x08}, /* '>' */
    {0x02, 0x01, 0x51, 0x09, 0x06}, /* '?' */
    {0x32, 0x49, 0x79, 0x41, 0x3E}, /* '@' */
    {0x7E, 0x11, 0x11, 0x11, 0x7E}, /* 'A' */
    {0x7F, 0x49, 0x49, 0x49, 0x36}, /* 'B' */
    {0x3E, 0x41, 0x41, 0x41, 0x22}, /* 'C' */
    {0x7F, 0x41, 0x41, 0x22, 0x1C}, /* 'D' */
    {0x7F, 0x49, 0x49, 0x49, 0x41}, /* 'E' */
    {0x7F, 0x09, 0x09, 0x09, 0x01}, /* 'F' */
    {0x3E, 0x41, 0x49, 0x49, 0x7A}, /* 'G' */
    {0x7F, 0x08, 0x08, 0x08, 0x7F}, /* 'H' */
    {0x00, 0x41, 0x7F, 0x41, 0x00}, /* 'I' */
    {0x20, 0x40, 0x41, 0x3F, 0x01}, /* 'J' */
    {0x7F, 0x08, 0x14, 0x22, 0x41}, /* 'K' */
    {0x7F, 0x40, 0x40, 0x40, 0x40}, /* 'L' */
    {0x7F, 0x02, 0x0C, 0x02, 0x7F}, /* 'M' */
    {0x7F, 0x04, 0x08, 0x10, 0x7F}, /* 'N' */
    {0x3E, 0x41, 0x41, 0x41, 0x3E}, /* 'O' */
    {0x7F, 0x09, 0x09, 0x09, 0x06}, /* 'P' */
    {0x3E, 0x41, 0x51, 0x21, 0x5E}, /* 'Q' */
    {0x7F, 0x09, 0x19, 0x29, 0x46}, /* 'R' */
    {0x46, 0x49, 0x49, 0x49, 0x31}, /* 'S' */
    {0x01, 0x01, 0x7F, 0x01, 0x01}, /* 'T' */
    {0x3F, 0x40, 0x40, 0x40, 0x3F}, /* 'U' */
    {0x1F, 0x20, 0x40, 0x20, 0x1F}, /* 'V' */
    {0x3F, 0x40, 0x38, 0x40, 0x3F}, /* 'W' */
    {0x63, 0x14, 0x08, 0x14, 0x63}, /* 'X' */
    {0x07, 0x08, 0x70, 0x08, 0x07}, /* 'Y' */
    {0x61, 0x51, 0x49, 0x45, 0x43}, /* 'Z' */
    {0x00, 0x7F, 0x41, 0x41, 0x00}, /* '[' */
    {0x02, 0x04, 0x08, 0x10, 0x20}, /* '\' */
    {0x00, 0x41, 0x41, 0x7F, 0x00}, /* ']' */
    {0x04, 0x02, 0x01, 0x02, 0x04}, /* '^' */
    {0x40, 0x40, 0x40, 0x40, 0x40}, /* '_' */
    {0x00, 0x01, 0x02, 0x04, 0x00}, /* '`' */
    {0x20, 0x54, 0x54, 0x54, 0x78}, /* 'a' */
    {0x7F, 0x48, 0x44, 0x44, 0x38}, /* 'b' */
    {0x38, 0x44, 0x44, 0x44, 0x20}, /* 'c' */
    {0x38, 0x44, 0x44, 0x48, 0x7F}, /* 'd' */
    {0x38, 0x54, 0x54, 0x54, 0x18}, /* 'e' */
    {0x08, 0x7E, 0x09, 0x01, 0x02}, /* 'f' */
    {0x0C, 0x52, 0x52, 0x52, 0x3E}, /* 'g' */
    {0x7F, 0x08, 0x04, 0x04, 0x78}, /* 'h' */
    {0x00, 0x44, 0x7D, 0x40, 0x00}, /* 'i' */
    {0x20, 0x40, 0x44, 0x3D, 0x00}, /* 'j' */
    {0x7F, 0x10, 0x28, 0x44, 0x00}, /* 'k' */
    {0x00, 0x41, 0x7F, 0x40, 0x00}, /* 'l' */
    {0x7C, 0x04, 0x18, 0x04, 0x78}, /* 'm' */
    {0x7C, 0x08, 0x04, 0x04, 0x78}, /* 'n' */
    {0x38, 0x44, 0x44, 0x44, 0x38}, /* 'o' */
    {0x7C, 0x14, 0x14, 0x14, 0x08}, /* 'p' */
    {0x08, 0x14, 0x14, 0x18, 0x7C}, /* 'q' */
    {0x7C, 0x08, 0x04, 0x04, 0x08}, /* 'r' */
    {0x48, 0x54, 0x54, 0x54, 0x20}, /* 's' */
    {0x04, 0x3F, 0x44, 0x40, 0x20}, /* 't' */
    {0x3C, 0x40, 0x40, 0x20, 0x7C}, /* 'u' */
    {0x1C, 0x20, 0x40, 0x20, 0x1C}, /* 'v' */
    {0x3C, 0x40, 0x30, 0x40, 0x3C}, /* 'w' */
    {0x44, 0x28, 0x10, 0x28, 0x44}, /* 'x' */
    {0x0C, 0x50, 0x50, 0x50, 0x3C}, /* 'y' */
    {0x44, 0x64, 0x54, 0x4C, 0x44}, /* 'z' */
    {0x00, 0x08, 0x36, 0x41, 0x00}, /* '{' */
    {0x00, 0x00, 0x7F, 0x00, 0x00}, /* '|' */
    {0x00, 0x41, 0x36, 0x08, 0x00}, /* '}' */
    {0x10, 0x08, 0x08, 0x10, 0x08}, /* '~' 0x7E */
};

esp_err_t board_oled_init(void)
{
    if (s_ready) {
        return ESP_OK;
    }

    i2c_master_bus_config_t bus_config = {
        .i2c_port = BOARD_DISPLAY_I2C_PORT,
        .sda_io_num = BOARD_DISPLAY_SDA_PIN,
        .scl_io_num = BOARD_DISPLAY_SCL_PIN,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .intr_priority = 0,
        .trans_queue_depth = 0,
        .flags = {
            .enable_internal_pullup = 1,
        },
    };
    esp_err_t err = i2c_new_master_bus(&bus_config, &s_i2c_bus);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2c_new_master_bus failed: %s", esp_err_to_name(err));
        board_oled_deinit();
        return err;
    }

    esp_lcd_panel_io_i2c_config_t io_config = {
        .dev_addr = BOARD_DISPLAY_I2C_ADDR,
        .scl_speed_hz = BOARD_DISPLAY_I2C_CLK_HZ,
        .control_phase_bytes = 1,
        .dc_bit_offset = 6,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
        .flags = {
            .dc_low_on_data = 0,
            .disable_control_phase = 0,
        },
    };
    err = esp_lcd_new_panel_io_i2c(s_i2c_bus, &io_config, &s_panel_io);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_lcd_new_panel_io_i2c failed: %s", esp_err_to_name(err));
        board_oled_deinit();
        return err;
    }

    esp_lcd_panel_ssd1306_config_t ssd1306_config = {
        .height = (uint8_t)BOARD_DISPLAY_HEIGHT,
    };
    esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = -1,
        .bits_per_pixel = 1,
        .vendor_config = &ssd1306_config,
    };
    err = esp_lcd_new_panel_ssd1306(s_panel_io, &panel_config, &s_panel);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_lcd_new_panel_ssd1306 failed: %s", esp_err_to_name(err));
        board_oled_deinit();
        return err;
    }

    err = esp_lcd_panel_reset(s_panel);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_lcd_panel_reset failed: %s", esp_err_to_name(err));
        board_oled_deinit();
        return err;
    }

    err = esp_lcd_panel_init(s_panel);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_lcd_panel_init failed: %s", esp_err_to_name(err));
        board_oled_deinit();
        return err;
    }

    err = esp_lcd_panel_invert_color(s_panel, false);
    if (err == ESP_OK) {
        err = esp_lcd_panel_mirror(s_panel, BOARD_DISPLAY_MIRROR_X, BOARD_DISPLAY_MIRROR_Y);
    }
    if (err == ESP_OK) {
        err = esp_lcd_panel_disp_on_off(s_panel, true);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OLED panel configuration failed: %s", esp_err_to_name(err));
        board_oled_deinit();
        return err;
    }

    s_ready = true;
    board_oled_clear();
    ESP_LOGI(TAG, "SSD1306 %dx%d OLED initialized (SDA=%d, SCL=%d)",
             BOARD_DISPLAY_WIDTH, BOARD_DISPLAY_HEIGHT,
             BOARD_DISPLAY_SDA_PIN, BOARD_DISPLAY_SCL_PIN);
    return ESP_OK;
}

void board_oled_deinit(void)
{
    if (s_panel) {
        esp_lcd_panel_del(s_panel);
        s_panel = NULL;
    }
    if (s_panel_io) {
        esp_lcd_panel_io_del(s_panel_io);
        s_panel_io = NULL;
    }
    if (s_i2c_bus) {
        i2c_del_master_bus(s_i2c_bus);
        s_i2c_bus = NULL;
    }
    s_ready = false;
}

bool board_oled_is_ready(void)
{
    return s_ready;
}

esp_err_t board_oled_set_power(bool on)
{
    if (!s_ready || !s_panel) {
        return ESP_ERR_INVALID_STATE;
    }
    return esp_lcd_panel_disp_on_off(s_panel, on);
}

esp_err_t board_oled_set_invert(bool invert)
{
    if (!s_ready || !s_panel) {
        return ESP_ERR_INVALID_STATE;
    }
    return esp_lcd_panel_invert_color(s_panel, invert);
}

esp_err_t board_oled_clear(void)
{
    board_oled_fb_clear();
    return board_oled_fb_flush();
}

esp_err_t board_oled_draw_bitmap(int x_start, int y_start, int x_end, int y_end, const void *color_data)
{
    if (!s_ready || !s_panel) {
        return ESP_ERR_INVALID_STATE;
    }
    return esp_lcd_panel_draw_bitmap(s_panel, x_start, y_start, x_end, y_end, color_data);
}

void board_oled_fb_clear(void)
{
    memset(s_fb, 0, sizeof(s_fb));
}

void board_oled_fb_set_pixel(int x, int y, bool on)
{
    if (x < 0 || x >= BOARD_DISPLAY_WIDTH || y < 0 || y >= BOARD_DISPLAY_HEIGHT) {
        return;
    }
    size_t idx = (size_t)(y >> 3) * BOARD_DISPLAY_WIDTH + (size_t)x;
    uint8_t mask = (uint8_t)(1U << (y & 7));
    if (on) {
        s_fb[idx] |= mask;
    } else {
        s_fb[idx] &= (uint8_t)~mask;
    }
}

void board_oled_fb_draw_rect(int x, int y, int w, int h, bool on)
{
    if (w <= 0 || h <= 0) {
        return;
    }
    for (int i = 0; i < w; i++) {
        board_oled_fb_set_pixel(x + i, y, on);
        board_oled_fb_set_pixel(x + i, y + h - 1, on);
    }
    for (int j = 0; j < h; j++) {
        board_oled_fb_set_pixel(x, y + j, on);
        board_oled_fb_set_pixel(x + w - 1, y + j, on);
    }
}

static void draw_char5x7(int x, int y, char c, uint8_t scale)
{
    if (scale == 0) scale = 1;
    uint8_t uc = (uint8_t)c;
    if (uc < 0x20 || uc > 0x7E) {
        uc = '?';
    }
    const uint8_t *glyph = s_font5x7[uc - 0x20];
    for (int col = 0; col < 5; col++) {
        uint8_t bits = glyph[col];
        for (int row = 0; row < 7; row++) {
            if (bits & (1U << row)) {
                for (uint8_t sy = 0; sy < scale; sy++) {
                    for (uint8_t sx = 0; sx < scale; sx++) {
                        board_oled_fb_set_pixel(x + col * scale + sx,
                                                y + row * scale + sy,
                                                true);
                    }
                }
            }
        }
    }
}

void board_oled_fb_draw_text(int x, int y, const char *text, uint8_t scale)
{
    if (!text) {
        return;
    }
    if (scale == 0) {
        scale = 1;
    }
    int cur_x = x;
    int cur_y = y;
    int step_x = 6 * scale;
    int step_y = 8 * scale;

    for (size_t i = 0; text[i] != '\0'; i++) {
        char c = text[i];
        if (c == '\r') {
            continue;
        }
        if (c == '\n') {
            cur_x = x;
            cur_y += step_y;
            continue;
        }
        if (cur_x + 5 * scale <= BOARD_DISPLAY_WIDTH) {
            draw_char5x7(cur_x, cur_y, c, scale);
        }
        cur_x += step_x;
    }
}

void board_oled_fb_draw_text_wrapped(int x, int y, const char *text)
{
    if (!text) {
        return;
    }
    int cur_x = x;
    int cur_y = y;

    for (size_t i = 0; text[i] != '\0'; i++) {
        char c = text[i];
        if (c == '\r') {
            continue;
        }
        if (c == '\n') {
            cur_x = x;
            cur_y += 8;
            if (cur_y + 7 > BOARD_DISPLAY_HEIGHT) {
                break;
            }
            continue;
        }
        if (cur_x + 5 > BOARD_DISPLAY_WIDTH) {
            cur_x = x;
            cur_y += 8;
        }
        if (cur_y + 7 > BOARD_DISPLAY_HEIGHT) {
            break;
        }
        draw_char5x7(cur_x, cur_y, c, 1);
        cur_x += 6;
    }
}

esp_err_t board_oled_fb_flush(void)
{
    if (!s_ready || !s_panel) {
        return ESP_ERR_INVALID_STATE;
    }
    return esp_lcd_panel_draw_bitmap(s_panel, 0, 0,
                                     BOARD_DISPLAY_WIDTH, BOARD_DISPLAY_HEIGHT,
                                     s_fb);
}

esp_err_t board_oled_show_lines(const char *line0, const char *line1, const char *line2, const char *line3)
{
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    board_oled_fb_clear();
    if (line0) board_oled_fb_draw_text(0, 0, line0, 1);
    if (line1) board_oled_fb_draw_text(0, 8, line1, 1);
    if (line2) board_oled_fb_draw_text(0, 16, line2, 1);
    if (line3) board_oled_fb_draw_text(0, 24, line3, 1);
    return board_oled_fb_flush();
}

esp_err_t board_oled_show_test_pattern(const char *ip_str)
{
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    char line1[24];
    char line2[24];
    snprintf(line1, sizeof(line1), "OLED %dx%d OK", BOARD_DISPLAY_WIDTH, BOARD_DISPLAY_HEIGHT);
    snprintf(line2, sizeof(line2), "IP:%s", (ip_str && ip_str[0]) ? ip_str : "0.0.0.0");

    board_oled_fb_clear();
    board_oled_fb_draw_rect(0, 0, BOARD_DISPLAY_WIDTH, BOARD_DISPLAY_HEIGHT, true);
    board_oled_fb_draw_text(4, 4, "ESP32-S3 TEST", 1);
    board_oled_fb_draw_text(4, 13, line1, 1);
    board_oled_fb_draw_text(4, 22, line2, 1);
    return board_oled_fb_flush();
}

esp_lcd_panel_handle_t board_oled_get_panel(void)
{
    return s_panel;
}

esp_lcd_panel_io_handle_t board_oled_get_panel_io(void)
{
    return s_panel_io;
}
