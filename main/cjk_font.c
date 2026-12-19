#include "cjk_font.h"
#include <string.h>

/* Embedded 16x16 Traditional Chinese + ASCII bitmap binary (lives in Flash XIP .rodata: 0B RAM!) */
extern const uint8_t _binary_cjk16_bin_start[];
extern const uint8_t _binary_cjk16_bin_end[];

typedef struct __attribute__((packed)) {
    uint16_t codepoint;
    uint8_t  bitmap[32];
} cjk16_entry_t;

static uint32_t font_glyph_count(void)
{
    const uint8_t *base = _binary_cjk16_bin_start;
    if ((size_t)(_binary_cjk16_bin_end - base) < 12) return 0;
    if (base[0] != 'C' || base[1] != 'K' || base[2] != '1' || base[3] != '6') return 0;
    uint32_t cnt = 0;
    memcpy(&cnt, base + 4, sizeof(cnt));
    return cnt;
}

static const uint8_t *font_find_glyph(uint16_t cp)
{
    uint32_t cnt = font_glyph_count();
    if (cnt == 0) return NULL;
    const cjk16_entry_t *entries = (const cjk16_entry_t *)(_binary_cjk16_bin_start + 12);

    uint32_t lo = 0, hi = cnt;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        uint16_t mcp = entries[mid].codepoint;
        if (mcp == cp) return entries[mid].bitmap;
        if (mcp < cp) lo = mid + 1;
        else hi = mid;
    }
    return NULL;
}

/* Decode one UTF-8 codepoint and advance pointer */
static uint16_t utf8_next(const char **p)
{
    const uint8_t *s = (const uint8_t *)(*p);
    if (!s || *s == 0) return 0;

    uint32_t cp = 0;
    if (s[0] < 0x80) {
        cp = s[0];
        *p += 1;
    } else if ((s[0] & 0xE0) == 0xC0 && s[1]) {
        cp = ((uint32_t)(s[0] & 0x1F) << 6) | (s[1] & 0x3F);
        *p += 2;
    } else if ((s[0] & 0xF0) == 0xE0 && s[1] && s[2]) {
        cp = ((uint32_t)(s[0] & 0x0F) << 12) | ((uint32_t)(s[1] & 0x3F) << 6) | (s[2] & 0x3F);
        *p += 3;
    } else if ((s[0] & 0xF8) == 0xF0 && s[1] && s[2] && s[3]) {
        cp = '?'; /* Skip 4-byte emoji cleanly */
        *p += 4;
    } else {
        cp = ' ';
        *p += 1;
    }
    return (cp < 0x10000) ? (uint16_t)cp : (uint16_t)'?';
}

static inline int glyph_advance(uint16_t cp)
{
    return (cp < 0x80) ? 9 : 17; /* 8px ASCII + 1px gap; 16px CJK + 1px gap */
}

static void draw_glyph_band(uint16_t *strip_buf, int strip_w, int band_y0, int band_h,
                            int gx, int gy, uint16_t cp, uint16_t col)
{
    if (cp == ' ' || cp == '\t') return;
    if (gy + 16 <= band_y0 || gy >= band_y0 + band_h) return; /* Entire glyph outside band */

    const uint8_t *bmp = font_find_glyph(cp);
    if (!bmp) bmp = font_find_glyph('?');
    if (!bmp) return;

    int gw = (cp < 0x80) ? 8 : 16;
    for (int row = 0; row < 16; row++) {
        int py = gy + row;
        if (py < band_y0 || py >= band_y0 + band_h) continue;
        int ly = py - band_y0;
        uint16_t bits = ((uint16_t)bmp[row * 2] << 8) | bmp[row * 2 + 1];
        if (bits == 0) continue;
        for (int col_i = 0; col_i < gw; col_i++) {
            if (bits & (1U << (15 - col_i))) {
                int px = gx + col_i;
                if (px >= 0 && px < strip_w) {
                    strip_buf[ly * strip_w + px] = col;
                }
            }
        }
    }
}

int cjk_draw_wrapped_band(uint16_t *strip_buf, int strip_w, int band_y0, int band_h,
                          int box_x, int box_y, int box_w, int line_h, int max_lines,
                          const char *utf8_str, uint16_t col)
{
    if (!utf8_str || !utf8_str[0] || max_lines <= 0) return 0;

    int line = 0;
    int cx = box_x;
    int cy = box_y;
    int max_x = box_x + box_w;

    const char *p = utf8_str;
    while (*p && line < max_lines) {
        uint16_t cp = utf8_next(&p);
        if (cp == 0) break;
        if (cp == '\r') continue;
        if (cp == '\n') {
            line++;
            cx = box_x;
            cy = box_y + line * line_h;
            continue;
        }

        int adv = glyph_advance(cp);
        if (cx + (adv - 1) > max_x) {
            line++;
            if (line >= max_lines) break;
            cx = box_x;
            cy = box_y + line * line_h;
            if (cp == ' ') continue; /* Don't start wrapped line with space */
        }

        draw_glyph_band(strip_buf, strip_w, band_y0, band_h, cx, cy, cp, col);
        cx += adv;
    }
    return (line < max_lines) ? (line + 1) : max_lines;
}

void cjk_draw_centered_band(uint16_t *strip_buf, int strip_w, int band_y0, int band_h,
                            int box_x, int y, int box_w,
                            const char *utf8_str, uint16_t col)
{
    if (!utf8_str || !utf8_str[0]) return;
    int total_w = 0;
    const char *p = utf8_str;
    while (*p) {
        uint16_t cp = utf8_next(&p);
        if (cp == 0 || cp == '\n' || cp == '\r') break;
        total_w += glyph_advance(cp);
    }
    if (total_w > 0) total_w -= 1;
    int sx = box_x + (box_w - total_w) / 2;
    if (sx < box_x) sx = box_x;

    p = utf8_str;
    int cx = sx;
    while (*p) {
        uint16_t cp = utf8_next(&p);
        if (cp == 0 || cp == '\n' || cp == '\r') break;
        int adv = glyph_advance(cp);
        if (cx + (adv - 1) > box_x + box_w) break;
        draw_glyph_band(strip_buf, strip_w, band_y0, band_h, cx, y, cp, col);
        cx += adv;
    }
}
