#pragma once
#include <stdint.h>
#include <stdbool.h>

/*
 * Draw UTF-8 Traditional Chinese (16x16) & ASCII (8x16) wrapped text into a
 * horizontal strip buffer covering screen rows [band_y0 .. band_y0 + band_h - 1].
 *
 * Returns total number of lines rendered (capped at max_lines).
 */
int cjk_draw_wrapped_band(uint16_t *strip_buf, int strip_w, int band_y0, int band_h,
                          int box_x, int box_y, int box_w, int line_h, int max_lines,
                          const char *utf8_str, uint16_t col);

/* Draw single-line UTF-8 text centered horizontally within box_x..box_x+box_w */
void cjk_draw_centered_band(uint16_t *strip_buf, int strip_w, int band_y0, int band_h,
                            int box_x, int y, int box_w,
                            const char *utf8_str, uint16_t col);
