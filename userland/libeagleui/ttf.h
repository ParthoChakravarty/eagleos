#ifndef EAGLEOS_UI_TTF_H
#define EAGLEOS_UI_TTF_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct ui_ttf_glyph {
    uint32_t codepoint;
    int px_size;
    int width;
    int height;
    int bearing_x;
    int bearing_y; /* offset from baseline upward (+up) */
    int advance;
    uint8_t *alpha; /* width * height 8-bit coverage */
};

struct ui_ttf_font;

struct ui_ttf_font *ui_ttf_open(const char *path);
void ui_ttf_close(struct ui_ttf_font *font);
void ui_ttf_metrics(const struct ui_ttf_font *font, int px_size,
                    int *ascent_out, int *descent_out, int *line_height_out);
const struct ui_ttf_glyph *ui_ttf_get_glyph(struct ui_ttf_font *font, uint32_t codepoint, int px_size);

#endif
