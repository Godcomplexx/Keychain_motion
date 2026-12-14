#ifndef ROUND_DISPLAY_H
#define ROUND_DISPLAY_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

esp_err_t round_display_init(void);
void round_display_touch_marker(uint16_t x, uint16_t y, bool visible);
/* Backlight brightness, 0 (off) .. 255 (full). */
void round_display_set_backlight(uint8_t level);

/*
 * Direct access for renderers that keep a persistent picture instead of
 * redrawing from black every frame (figma_face). The buffer is
 * ROUND_LCD_WIDTH x ROUND_LCD_HEIGHT pixels, row-major, and holds RGB565 with
 * the two bytes already swapped into the order the panel consumes. After
 * writing rows, report them so present() sends them and oled_display_clear()
 * knows they may hold non-black pixels.
 */
uint16_t *round_display_frame(void);
void round_display_mark_rows(int top, int bottom);

#endif
