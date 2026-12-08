/*
 * EagleOS v0.11.0-11.3 Shared GUI Toolkit (/lib/libeagleui.so)
 * Provides 2D clipped primitives, runtime TrueType rendering + 9x18 AA fallback,
 * reusable Dark Slate widgets, and AF_UNIX + /dev/shm window client IPC.
 */
#include <eagleos/font_aa.h>
#include <eagleos/ui.h>
#include "ttf.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

struct ui_font {
    struct ui_ttf_font *ttf;
    int px_size;
    int ascent;
    int descent;
    int line_height;
};

/* ---- Surface & Clipping ---- */
void ui_surface_init_rgb(struct ui_surface *s, uint32_t *pixels, int width, int height, int stride_px)
{
    if (!s) { return; }
    s->pixels = pixels;
    s->width = width;
    s->height = height;
    s->stride_px = stride_px;
    s->red_shift = 16U;
    s->green_shift = 8U;
    s->blue_shift = 0U;
    s->clip_x0 = 0;
    s->clip_y0 = 0;
    s->clip_x1 = width;
    s->clip_y1 = height;
}

void ui_surface_init_fb(struct ui_surface *s, uint32_t *pixels, const struct eagleos_fb_info *fi)
{
    if (!s || !fi) { return; }
    s->pixels = pixels;
    s->width = (int)fi->width;
    s->height = (int)fi->height;
    s->stride_px = (int)(fi->pitch / 4U);
    s->red_shift = fi->red_shift;
    s->green_shift = fi->green_shift;
    s->blue_shift = fi->blue_shift;
    s->clip_x0 = 0;
    s->clip_y0 = 0;
    s->clip_x1 = (int)fi->width;
    s->clip_y1 = (int)fi->height;
}

void ui_surface_set_clip(struct ui_surface *s, int x0, int y0, int x1, int y1)
{
    if (!s) { return; }
    if (x0 < 0) { x0 = 0; }
    if (y0 < 0) { y0 = 0; }
    if (x1 > s->width)  { x1 = s->width; }
    if (y1 > s->height) { y1 = s->height; }
    if (x1 < x0) { x1 = x0; }
    if (y1 < y0) { y1 = y0; }
    s->clip_x0 = x0;
    s->clip_y0 = y0;
    s->clip_x1 = x1;
    s->clip_y1 = y1;
}

void ui_surface_reset_clip(struct ui_surface *s)
{
    if (!s) { return; }
    s->clip_x0 = 0;
    s->clip_y0 = 0;
    s->clip_x1 = s->width;
    s->clip_y1 = s->height;
}

/* ---- 2D Drawing Primitives ---- */
uint32_t ui_pack_rgb(const struct ui_surface *s, uint32_t rgb)
{
    uint32_t r = (rgb >> 16) & 0xFFU;
    uint32_t g = (rgb >> 8) & 0xFFU;
    uint32_t b = rgb & 0xFFU;
    return (r << s->red_shift) | (g << s->green_shift) | (b << s->blue_shift);
}

static inline uint32_t ui_unpack_rgb(const struct ui_surface *s, uint32_t packed)
{
    uint32_t r = (packed >> s->red_shift) & 0xFFU;
    uint32_t g = (packed >> s->green_shift) & 0xFFU;
    uint32_t b = (packed >> s->blue_shift) & 0xFFU;
    return (r << 16) | (g << 8) | b;
}

void ui_put_px(struct ui_surface *s, int x, int y, uint32_t rgb)
{
    if (!s || !s->pixels) { return; }
    if (x < s->clip_x0 || y < s->clip_y0 || x >= s->clip_x1 || y >= s->clip_y1) { return; }
    s->pixels[(size_t)y * (size_t)s->stride_px + (size_t)x] = ui_pack_rgb(s, rgb);
}

void ui_blend_px(struct ui_surface *s, int x, int y, uint32_t rgb, uint32_t alpha)
{
    if (!s || !s->pixels || alpha == 0U) { return; }
    if (x < s->clip_x0 || y < s->clip_y0 || x >= s->clip_x1 || y >= s->clip_y1) { return; }
    size_t idx = (size_t)y * (size_t)s->stride_px + (size_t)x;
    if (alpha >= 255U) { s->pixels[idx] = ui_pack_rgb(s, rgb); return; }
    uint32_t dst = ui_unpack_rgb(s, s->pixels[idx]);
    uint32_t inv = 255U - alpha;
    uint32_t r = (((rgb >> 16) & 0xFFU) * alpha + ((dst >> 16) & 0xFFU) * inv + 127U) / 255U;
    uint32_t g = (((rgb >> 8) & 0xFFU) * alpha + ((dst >> 8) & 0xFFU) * inv + 127U) / 255U;
    uint32_t b = ((rgb & 0xFFU) * alpha + (dst & 0xFFU) * inv + 127U) / 255U;
    s->pixels[idx] = ui_pack_rgb(s, (r << 16) | (g << 8) | b);
}

void ui_fill_rect(struct ui_surface *s, int x, int y, int w, int h, uint32_t rgb)
{
    if (!s || !s->pixels || w <= 0 || h <= 0) { return; }
    int x0 = (x < s->clip_x0) ? s->clip_x0 : x;
    int y0 = (y < s->clip_y0) ? s->clip_y0 : y;
    int x1 = x + w;
    int y1 = y + h;
    if (x1 > s->clip_x1) { x1 = s->clip_x1; }
    if (y1 > s->clip_y1) { y1 = s->clip_y1; }
    if (x0 >= x1 || y0 >= y1) { return; }
    uint32_t packed = ui_pack_rgb(s, rgb);
    for (int r = y0; r < y1; r++) {
        uint32_t *line = &s->pixels[(size_t)r * (size_t)s->stride_px];
        for (int c = x0; c < x1; c++) { line[c] = packed; }
    }
}

void ui_fill_rect_alpha(struct ui_surface *s, int x, int y, int w, int h, uint32_t rgb, uint32_t alpha)
{
    if (!s || !s->pixels || w <= 0 || h <= 0 || alpha == 0U) { return; }
    if (alpha >= 255U) { ui_fill_rect(s, x, y, w, h, rgb); return; }
    int x0 = (x < s->clip_x0) ? s->clip_x0 : x;
    int y0 = (y < s->clip_y0) ? s->clip_y0 : y;
    int x1 = x + w;
    int y1 = y + h;
    if (x1 > s->clip_x1) { x1 = s->clip_x1; }
    if (y1 > s->clip_y1) { y1 = s->clip_y1; }
    for (int r = y0; r < y1; r++) {
        for (int c = x0; c < x1; c++) { ui_blend_px(s, c, r, rgb, alpha); }
    }
}

static bool point_in_rounded_rect(int px, int py, int x, int y, int w, int h, int r)
{
    if (r <= 0) { return true; }
    int lx = px - x;
    int ly = py - y;
    if (lx < r && ly < r) {
        int dx = r - 1 - lx, dy = r - 1 - ly;
        return (dx * dx + dy * dy) <= (r * r);
    }
    if (lx >= w - r && ly < r) {
        int dx = lx - (w - r), dy = r - 1 - ly;
        return (dx * dx + dy * dy) <= (r * r);
    }
    if (lx < r && ly >= h - r) {
        int dx = r - 1 - lx, dy = ly - (h - r);
        return (dx * dx + dy * dy) <= (r * r);
    }
    if (lx >= w - r && ly >= h - r) {
        int dx = lx - (w - r), dy = ly - (h - r);
        return (dx * dx + dy * dy) <= (r * r);
    }
    return true;
}

void ui_fill_rounded_rect(struct ui_surface *s, int x, int y, int w, int h, int radius, uint32_t rgb)
{
    ui_fill_rounded_rect_alpha(s, x, y, w, h, radius, rgb, 255U);
}

void ui_fill_rounded_rect_alpha(struct ui_surface *s, int x, int y, int w, int h,
                                int radius, uint32_t rgb, uint32_t alpha)
{
    if (!s || !s->pixels || w <= 0 || h <= 0 || alpha == 0U) { return; }
    if (radius <= 0) { ui_fill_rect_alpha(s, x, y, w, h, rgb, alpha); return; }
    if (radius * 2 > w) { radius = w / 2; }
    if (radius * 2 > h) { radius = h / 2; }

    /* Fast interior band without corner checks */
    ui_fill_rect_alpha(s, x, y + radius, w, h - 2 * radius, rgb, alpha);

    int x0 = (x < s->clip_x0) ? s->clip_x0 : x;
    int x1 = x + w;
    if (x1 > s->clip_x1) { x1 = s->clip_x1; }

    /* Top & bottom corner strips */
    int ty0 = (y < s->clip_y0) ? s->clip_y0 : y;
    int ty1 = y + radius;
    if (ty1 > s->clip_y1) { ty1 = s->clip_y1; }
    for (int py = ty0; py < ty1; py++) {
        for (int px = x0; px < x1; px++) {
            if (point_in_rounded_rect(px, py, x, y, w, h, radius)) {
                ui_blend_px(s, px, py, rgb, alpha);
            }
        }
    }

    int by0 = y + h - radius;
    if (by0 < s->clip_y0) { by0 = s->clip_y0; }
    int by1 = y + h;
    if (by1 > s->clip_y1) { by1 = s->clip_y1; }
    for (int py = by0; py < by1; py++) {
        for (int px = x0; px < x1; px++) {
            if (point_in_rounded_rect(px, py, x, y, w, h, radius)) {
                ui_blend_px(s, px, py, rgb, alpha);
            }
        }
    }
}

void ui_draw_outline(struct ui_surface *s, int x, int y, int w, int h, uint32_t rgb)
{
    ui_fill_rect(s, x, y, w, 1, rgb);
    ui_fill_rect(s, x, y + h - 1, w, 1, rgb);
    ui_fill_rect(s, x, y, 1, h, rgb);
    ui_fill_rect(s, x + w - 1, y, 1, h, rgb);
}

void ui_draw_hline(struct ui_surface *s, int x, int y, int w, uint32_t rgb)
{
    ui_fill_rect(s, x, y, w, 1, rgb);
}

void ui_blit_rgb_buffer(struct ui_surface *dst, int dst_x, int dst_y,
                        const uint32_t *src_rgb, int src_w, int src_h)
{
    if (!dst || !dst->pixels || !src_rgb || src_w <= 0 || src_h <= 0) { return; }
    int x0 = dst_x;
    int y0 = dst_y;
    int x1 = dst_x + src_w;
    int y1 = dst_y + src_h;
    if (x0 < dst->clip_x0) { x0 = dst->clip_x0; }
    if (y0 < dst->clip_y0) { y0 = dst->clip_y0; }
    if (x1 > dst->clip_x1) { x1 = dst->clip_x1; }
    if (y1 > dst->clip_y1) { y1 = dst->clip_y1; }
    if (x0 >= x1 || y0 >= y1) { return; }

    bool identity = (dst->red_shift == 16U && dst->green_shift == 8U && dst->blue_shift == 0U);
    int copy_w = x1 - x0;
    int sx0 = x0 - dst_x;

    for (int py = y0; py < y1; py++) {
        int sy = py - dst_y;
        const uint32_t *src_line = &src_rgb[(size_t)sy * (size_t)src_w + (size_t)sx0];
        uint32_t *dst_line = &dst->pixels[(size_t)py * (size_t)dst->stride_px + (size_t)x0];
        if (identity) {
            memcpy(dst_line, src_line, (size_t)copy_w * sizeof(uint32_t));
        } else {
            for (int c = 0; c < copy_w; c++) {
                dst_line[c] = ui_pack_rgb(dst, src_line[c]);
            }
        }
    }
}

/* ---- Runtime TrueType Typography (with built-in 9x18 AA fallback) ---- */
static uint32_t utf8_next(const char **p)
{
    const uint8_t *s = (const uint8_t *)(*p);
    if (*s == 0U) { return 0U; }
    if (s[0] < 0x80U) { *p += 1; return s[0]; }
    if ((s[0] & 0xE0U) == 0xC0U && (s[1] & 0xC0U) == 0x80U) {
        uint32_t cp = ((uint32_t)(s[0] & 0x1FU) << 6) | (uint32_t)(s[1] & 0x3FU);
        *p += 2;
        return cp;
    }
    if ((s[0] & 0xF0U) == 0xE0U && (s[1] & 0xC0U) == 0x80U && (s[2] & 0xC0U) == 0x80U) {
        uint32_t cp = ((uint32_t)(s[0] & 0x0FU) << 12) |
                      ((uint32_t)(s[1] & 0x3FU) << 6) |
                      (uint32_t)(s[2] & 0x3FU);
        *p += 3;
        return cp;
    }
    *p += 1;
    return '?';
}

ui_font_t *ui_font_load(const char *ttf_path, int px_size)
{
    if (px_size < 8) { px_size = 8; }
    if (px_size > 72) { px_size = 72; }

    ui_font_t *f = (ui_font_t *)calloc(1U, sizeof(*f));
    if (!f) { return NULL; }
    f->px_size = px_size;

    const char *try_paths[3];
    size_t ntry = 0U;
    if (ttf_path && ttf_path[0] != '\0') { try_paths[ntry++] = ttf_path; }
    try_paths[ntry++] = UI_FONT_SANS_PATH;
    try_paths[ntry++] = "/mnt/usr/share/fonts/LiberationSans-Regular.ttf";

    for (size_t i = 0U; i < ntry; i++) {
        f->ttf = ui_ttf_open(try_paths[i]);
        if (f->ttf != NULL) { break; }
    }

    if (f->ttf != NULL) {
        ui_ttf_metrics(f->ttf, px_size, &f->ascent, &f->descent, &f->line_height);
    } else {
        f->ascent = 14;
        f->descent = -4;
        f->line_height = (int)CONSOLE_FONT_HEIGHT;
    }
    return f;
}

void ui_font_free(ui_font_t *font)
{
    if (!font) { return; }
    if (font->ttf) { ui_ttf_close(font->ttf); }
    free(font);
}

bool ui_font_is_ttf(const ui_font_t *font) { return font && font->ttf != NULL; }
int ui_font_px_size(const ui_font_t *font) { return font ? font->px_size : 14; }
int ui_font_ascent(const ui_font_t *font)  { return font ? font->ascent : 14; }
int ui_font_line_height(const ui_font_t *font) { return font ? font->line_height : (int)CONSOLE_FONT_HEIGHT; }

int ui_text_width(ui_font_t *font, const char *utf8)
{
    if (!utf8) { return 0; }
    int w = 0;
    const char *p = utf8;
    while (*p != '\0') {
        uint32_t cp = utf8_next(&p);
        if (font && font->ttf) {
            const struct ui_ttf_glyph *g = ui_ttf_get_glyph(font->ttf, cp, font->px_size);
            w += g ? g->advance : (font->px_size / 2);
        } else {
            w += (int)CONSOLE_FONT_WIDTH;
        }
    }
    return w;
}

static int draw_text_impl(struct ui_surface *s, ui_font_t *font, int x, int y,
                          int max_w, const char *utf8, uint32_t rgb)
{
    if (!s || !s->pixels || !utf8) { return 0; }
    int pen_x = x;
    int limit_x = (max_w > 0) ? (x + max_w) : s->clip_x1;
    const char *p = utf8;

    if (font && font->ttf) {
        int baseline = y + font->ascent;
        while (*p != '\0') {
            uint32_t cp = utf8_next(&p);
            const struct ui_ttf_glyph *g = ui_ttf_get_glyph(font->ttf, cp, font->px_size);
            if (!g) { continue; }
            if (max_w > 0 && pen_x + g->advance > limit_x) { break; }
            if (g->alpha && g->width > 0 && g->height > 0) {
                int gx0 = pen_x + g->bearing_x;
                int gy0 = baseline - g->bearing_y;
                for (int r = 0; r < g->height; r++) {
                    int py = gy0 + r;
                    if (py < s->clip_y0 || py >= s->clip_y1) { continue; }
                    const uint8_t *row = &g->alpha[(size_t)r * (size_t)g->width];
                    for (int c = 0; c < g->width; c++) {
                        uint8_t a = row[c];
                        if (a != 0U) {
                            int px = gx0 + c;
                            if (px >= s->clip_x0 && px < s->clip_x1 && (max_w <= 0 || px < limit_x)) {
                                ui_blend_px(s, px, py, rgb, a);
                            }
                        }
                    }
                }
            }
            pen_x += g->advance;
        }
    } else {
        while (*p != '\0') {
            uint32_t cp = utf8_next(&p);
            if (max_w > 0 && pen_x + (int)CONSOLE_FONT_WIDTH > limit_x) { break; }
            const uint8_t *alpha = (cp >= CONSOLE_FONT_ASCII_FIRST && cp <= CONSOLE_FONT_ASCII_LAST)
                                       ? console_font_ascii[cp - CONSOLE_FONT_ASCII_FIRST]
                                       : console_font_ascii['?' - CONSOLE_FONT_ASCII_FIRST];
            for (int r = 0; r < (int)CONSOLE_FONT_HEIGHT; r++) {
                for (int c = 0; c < (int)CONSOLE_FONT_WIDTH; c++) {
                    uint8_t a = alpha[r * (int)CONSOLE_FONT_WIDTH + c];
                    if (a != 0U) { ui_blend_px(s, pen_x + c, y + r, rgb, a); }
                }
            }
            pen_x += (int)CONSOLE_FONT_WIDTH;
        }
    }
    return pen_x - x;
}

int ui_draw_text(struct ui_surface *s, ui_font_t *font, int x, int y, const char *utf8, uint32_t rgb)
{
    return draw_text_impl(s, font, x, y, 0, utf8, rgb);
}

int ui_draw_text_clipped(struct ui_surface *s, ui_font_t *font, int x, int y,
                         int max_w, const char *utf8, uint32_t rgb)
{
    return draw_text_impl(s, font, x, y, max_w, utf8, rgb);
}

/* ---- Shared Widgets ---- */
void ui_card(struct ui_surface *s, ui_font_t *font, int x, int y, int w, int h, const char *title)
{
    ui_fill_rounded_rect(s, x, y, w, h, 6, UI_COL_CARD);
    ui_draw_outline(s, x, y, w, h, UI_COL_BORDER);
    if (title && title[0] != '\0') {
        ui_fill_rect(s, x + 1, y + 1, w - 2, 26, UI_COL_SURFACE);
        ui_draw_hline(s, x + 1, y + 27, w - 2, UI_COL_BORDER);
        int ty = y + (26 - ui_font_line_height(font)) / 2;
        ui_draw_text_clipped(s, font, x + 10, ty, w - 20, title, UI_COL_ACCENT_LIGHT);
    }
}

bool ui_button(struct ui_surface *s, ui_font_t *font, const struct ui_input_state *in,
               int x, int y, int w, int h, const char *label, uint32_t accent_rgb)
{
    bool hover = in && (in->mx >= x && in->mx < x + w && in->my >= y && in->my < y + h);
    bool ldown = in && ((in->buttons & EAGLEOS_MOUSE_BTN_LEFT) != 0U);
    bool lprev = in && ((in->prev_buttons & EAGLEOS_MOUSE_BTN_LEFT) != 0U);
    bool clicked = hover && ldown && !lprev;

    uint32_t bg = (hover && ldown) ? accent_rgb : (hover ? 0x263449U : UI_COL_SURFACE);
    uint32_t border = hover ? accent_rgb : UI_COL_BORDER;
    uint32_t txt_col = (hover && ldown) ? 0x0B1120U : UI_COL_TEXT;

    ui_fill_rounded_rect(s, x, y, w, h, 5, bg);
    ui_draw_outline(s, x, y, w, h, border);
    if (label && label[0] != '\0') {
        int tw = ui_text_width(font, label);
        int lh = ui_font_line_height(font);
        int tx = x + (w - tw) / 2;
        if (tx < x + 6) { tx = x + 6; }
        int ty = y + (h - lh) / 2;
        ui_draw_text_clipped(s, font, tx, ty, w - 12, label, txt_col);
    }
    return clicked;
}

void ui_progressbar(struct ui_surface *s, ui_font_t *font, int x, int y, int w, int h,
                    int percent, uint32_t accent_rgb, const char *label)
{
    if (percent < 0) { percent = 0; }
    if (percent > 100) { percent = 100; }
    ui_fill_rounded_rect(s, x, y, w, h, 4, UI_COL_SURFACE);
    int fw = ((w - 2) * percent) / 100;
    if (fw > 0) {
        ui_fill_rect(s, x + 1, y + 1, fw, h - 2, accent_rgb);
    }
    ui_draw_outline(s, x, y, w, h, UI_COL_BORDER);
    if (label && label[0] != '\0' && font) {
        int tw = ui_text_width(font, label);
        int lh = ui_font_line_height(font);
        ui_draw_text_clipped(s, font, x + (w - tw) / 2, y + (h - lh) / 2, w - 8, label, UI_COL_TEXT);
    }
}

bool ui_textbox(struct ui_surface *s, ui_font_t *font, const struct ui_input_state *in,
                int x, int y, int w, int h, struct ui_textbox_state *tb)
{
    if (!tb) { return false; }
    bool changed = false;
    if (in) {
        bool lclick = ((in->buttons & EAGLEOS_MOUSE_BTN_LEFT) != 0U) &&
                      ((in->prev_buttons & EAGLEOS_MOUSE_BTN_LEFT) == 0U);
        if (lclick) {
            tb->active = (in->mx >= x && in->mx < x + w && in->my >= y && in->my < y + h);
        }
        if (tb->active && in->focused && in->key_pressed) {
            uint32_t cp = in->key_cp;
            if (cp == '\b' || cp == 0x7FU) {
                if (tb->len > 0U) {
                    tb->text[--tb->len] = '\0';
                    changed = true;
                }
            } else if (cp >= 0x20U && cp <= 0x7EU && tb->len + 1U < sizeof(tb->text)) {
                tb->text[tb->len++] = (char)cp;
                tb->text[tb->len] = '\0';
                changed = true;
            }
        }
    }

    ui_fill_rounded_rect(s, x, y, w, h, 4, UI_COL_SURFACE);
    ui_draw_outline(s, x, y, w, h, (tb->active && (!in || in->focused)) ? UI_COL_BORDER_FOCUS : UI_COL_BORDER);

    int lh = ui_font_line_height(font);
    int ty = y + (h - lh) / 2;
    int drawn_w = ui_draw_text_clipped(s, font, x + 8, ty, w - 18, tb->text, UI_COL_TEXT);
    if (tb->active && (!in || in->focused)) {
        ui_fill_rect(s, x + 8 + drawn_w + 1, y + 6, 2, h - 12, UI_COL_ACCENT_LIGHT);
    }
    return changed;
}

void ui_scrollbox_begin(struct ui_surface *s, const struct ui_input_state *in,
                        int x, int y, int w, int h, int content_h, struct ui_scrollbox_state *sb)
{
    if (!s || !sb) { return; }
    sb->view_x = x;
    sb->view_y = y;
    sb->view_w = w;
    sb->view_h = h;
    sb->content_h = content_h;

    if (in && in->wheel_dz != 0 &&
        in->mx >= x && in->mx < x + w && in->my >= y && in->my < y + h) {
        sb->scroll_y -= (int)in->wheel_dz * 24;
    }
    int max_scroll = (content_h > h - 4) ? (content_h - (h - 4)) : 0;
    if (sb->scroll_y < 0) { sb->scroll_y = 0; }
    if (sb->scroll_y > max_scroll) { sb->scroll_y = max_scroll; }

    ui_fill_rect(s, x, y, w, h, UI_COL_CARD);
    ui_draw_outline(s, x, y, w, h, UI_COL_BORDER);

    sb->saved_cx0 = s->clip_x0;
    sb->saved_cy0 = s->clip_y0;
    sb->saved_cx1 = s->clip_x1;
    sb->saved_cy1 = s->clip_y1;
    ui_surface_set_clip(s, x + 2, y + 2, x + w - 10, y + h - 2);
}

void ui_scrollbox_end(struct ui_surface *s, struct ui_scrollbox_state *sb)
{
    if (!s || !sb) { return; }
    ui_surface_set_clip(s, sb->saved_cx0, sb->saved_cy0, sb->saved_cx1, sb->saved_cy1);

    /* Draw vertical scrollbar track & proportional thumb */
    int track_x = sb->view_x + sb->view_w - 8;
    int track_y = sb->view_y + 2;
    int track_h = sb->view_h - 4;
    ui_fill_rect(s, track_x, track_y, 6, track_h, UI_COL_SURFACE);

    if (sb->content_h > track_h && track_h > 12) {
        int thumb_h = (track_h * track_h) / sb->content_h;
        if (thumb_h < 18) { thumb_h = 18; }
        int max_scroll = sb->content_h - track_h;
        int thumb_y = track_y + ((track_h - thumb_h) * sb->scroll_y) / (max_scroll > 0 ? max_scroll : 1);
        ui_fill_rect(s, track_x + 1, thumb_y, 4, thumb_h, UI_COL_ACCENT_LIGHT);
    }
}

/* ---- Window Manager IPC Client API ---- */
static bool send_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0U;
    while (sent < len) {
        ssize_t n = write(fd, p + sent, len - sent);
        if (n < 0) {
            if (errno == EINTR) { continue; }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct pollfd pfd = { .fd = fd, .events = POLLOUT, .revents = 0 };
                (void)poll(&pfd, 1, 50);
                continue;
            }
            return false;
        }
        if (n == 0) { return false; }
        sent += (size_t)n;
    }
    return true;
}

static bool recv_all(int fd, void *buf, size_t len)
{
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0U;
    while (got < len) {
        ssize_t n = read(fd, p + got, len - got);
        if (n < 0) {
            if (errno == EINTR) { continue; }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
                if (poll(&pfd, 1, 500) <= 0) { return false; }
                continue;
            }
            return false;
        }
        if (n == 0) { return false; }
        got += (size_t)n;
    }
    return true;
}

bool ui_win_create(struct ui_window *w, const char *title, int width, int height, int x, int y)
{
    if (!w || width <= 0 || height <= 0) { return false; }
    memset(w, 0, sizeof(*w));
    w->sock_fd = -1;
    w->shm_fd = -1;

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) { return false; }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", EAGLE_WM_SOCK_PATH);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return false;
    }

    struct eagle_wm_msg req;
    memset(&req, 0, sizeof(req));
    req.magic = EAGLE_WM_MAGIC;
    req.type = WM_MSG_CREATE;
    req.a = width;
    req.b = height;
    req.c = x;
    req.d = y;
    snprintf(req.text, sizeof(req.text), "%.95s", title ? title : "EagleOS App");

    if (!send_all(fd, &req, sizeof(req))) { close(fd); return false; }

    struct eagle_wm_msg rep;
    if (!recv_all(fd, &rep, sizeof(rep)) ||
        rep.magic != EAGLE_WM_MAGIC || rep.type != WM_MSG_CREATED ||
        rep.a <= 0 || rep.b <= 0 || rep.text[0] == '\0') {
        close(fd);
        return false;
    }

    int sfd = open(rep.text, O_RDWR);
    if (sfd < 0) { close(fd); return false; }

    size_t sz = (size_t)rep.a * (size_t)rep.b * sizeof(uint32_t);
    size_t aligned = (sz + 4095U) & ~4095U;
    void *mem = mmap(NULL, aligned, PROT_READ | PROT_WRITE, MAP_SHARED, sfd, 0);
    if (mem == MAP_FAILED || mem == NULL) {
        close(sfd);
        close(fd);
        return false;
    }

    w->sock_fd = fd;
    w->shm_fd = sfd;
    w->id = rep.win_id;
    w->shm_size = aligned;
    snprintf(w->shm_path, sizeof(w->shm_path), "%.95s", rep.text);
    ui_surface_init_rgb(&w->surf, (uint32_t *)mem, rep.a, rep.b, rep.a);
    w->input.focused = true;
    return true;
}

bool ui_win_set_title(struct ui_window *w, const char *title)
{
    if (!w || w->sock_fd < 0) { return false; }
    struct eagle_wm_msg msg;
    memset(&msg, 0, sizeof(msg));
    msg.magic = EAGLE_WM_MAGIC;
    msg.type = WM_MSG_SET_TITLE;
    msg.win_id = w->id;
    snprintf(msg.text, sizeof(msg.text), "%.95s", title ? title : "");
    return send_all(w->sock_fd, &msg, sizeof(msg));
}

bool ui_win_set_menu(struct ui_window *w, const char *menu_spec)
{
    if (!w || w->sock_fd < 0) { return false; }
    struct eagle_wm_msg msg;
    memset(&msg, 0, sizeof(msg));
    msg.magic = EAGLE_WM_MAGIC;
    msg.type = WM_MSG_SET_MENU;
    msg.win_id = w->id;
    snprintf(msg.text, sizeof(msg.text), "%.95s", menu_spec ? menu_spec : "");
    return send_all(w->sock_fd, &msg, sizeof(msg));
}

bool ui_win_damage(struct ui_window *w, int x, int y, int cw, int ch)
{
    if (!w || w->sock_fd < 0) { return false; }
    struct eagle_wm_msg msg;
    memset(&msg, 0, sizeof(msg));
    msg.magic = EAGLE_WM_MAGIC;
    msg.type = WM_MSG_DAMAGE;
    msg.win_id = w->id;
    msg.a = x;
    msg.b = y;
    msg.c = cw;
    msg.d = ch;
    return send_all(w->sock_fd, &msg, sizeof(msg));
}

bool ui_win_damage_all(struct ui_window *w)
{
    return ui_win_damage(w, 0, 0, 0, 0);
}

void ui_win_begin_frame(struct ui_window *w)
{
    if (!w) { return; }
    ui_surface_reset_clip(&w->surf);
}

void ui_win_end_frame(struct ui_window *w)
{
    if (!w) { return; }
    w->input.prev_buttons = w->input.buttons;
    w->input.wheel_dz = 0;
    w->input.key_pressed = false;
    w->input.key_cp = 0U;
    (void)ui_win_damage_all(w);
}

int ui_win_poll(struct ui_window *w, struct eagle_wm_msg *out, int timeout_ms)
{
    if (!w || w->sock_fd < 0 || !out) { return -1; }
    struct pollfd pfd = { .fd = w->sock_fd, .events = POLLIN, .revents = 0 };
    int pr = poll(&pfd, 1, timeout_ms);
    if (pr < 0) { return (errno == EINTR) ? 0 : -1; }
    if (pr == 0) { return 0; }
    if ((pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) != 0 && (pfd.revents & POLLIN) == 0) {
        return -1;
    }
    if (!recv_all(w->sock_fd, out, sizeof(*out))) { return -1; }
    if (out->magic != EAGLE_WM_MAGIC) { return -1; }

    if (out->type == WM_MSG_FOCUS) {
        w->input.focused = (out->a != 0);
    } else if (out->type == WM_MSG_MOUSE) {
        w->input.mx = out->a;
        w->input.my = out->b;
        w->input.buttons = (uint8_t)out->c;
        int32_t dz_sum = out->d;
        for (int burst = 0; burst < 24; burst++) {
            struct pollfd np = { .fd = w->sock_fd, .events = POLLIN, .revents = 0 };
            if (poll(&np, 1, 0) <= 0 || (np.revents & POLLIN) == 0) { break; }
            struct eagle_wm_msg peek;
            if (!recv_all(w->sock_fd, &peek, sizeof(peek)) || peek.magic != EAGLE_WM_MAGIC) {
                break;
            }
            if (peek.type == WM_MSG_MOUSE && (uint8_t)peek.c == w->input.buttons) {
                w->input.mx = peek.a;
                w->input.my = peek.b;
                dz_sum += peek.d;
                out->a = peek.a;
                out->b = peek.b;
                out->d = dz_sum;
            } else {
                *out = peek;
                if (peek.type == WM_MSG_FOCUS) { w->input.focused = (peek.a != 0); }
                else if (peek.type == WM_MSG_MOUSE) {
                    w->input.mx = peek.a;
                    w->input.my = peek.b;
                    w->input.buttons = (uint8_t)peek.c;
                    dz_sum += peek.d;
                } else if (peek.type == WM_MSG_KEY) {
                    w->input.key_pressed = (peek.b == EAGLEOS_KEY_STATE_PRESS);
                    w->input.key_scancode = (uint16_t)peek.a;
                    w->input.key_mods = (uint8_t)peek.c;
                    w->input.key_cp = (uint32_t)peek.d;
                }
                break;
            }
        }
        if (dz_sum > 120) { dz_sum = 120; }
        if (dz_sum < -120) { dz_sum = -120; }
        w->input.wheel_dz = (int8_t)dz_sum;
    } else if (out->type == WM_MSG_KEY) {
        w->input.key_pressed = (out->b == EAGLEOS_KEY_STATE_PRESS);
        w->input.key_scancode = (uint16_t)out->a;
        w->input.key_mods = (uint8_t)out->c;
        w->input.key_cp = (uint32_t)out->d;
    }
    return 1;
}

void ui_win_destroy(struct ui_window *w)
{
    if (!w) { return; }
    if (w->sock_fd >= 0) {
        struct eagle_wm_msg msg;
        memset(&msg, 0, sizeof(msg));
        msg.magic = EAGLE_WM_MAGIC;
        msg.type = WM_MSG_DESTROY;
        msg.win_id = w->id;
        (void)send_all(w->sock_fd, &msg, sizeof(msg));
        close(w->sock_fd);
        w->sock_fd = -1;
    }
    if (w->surf.pixels != NULL && w->shm_size > 0U) {
        munmap(w->surf.pixels, w->shm_size);
        w->surf.pixels = NULL;
    }
    if (w->shm_fd >= 0) {
        close(w->shm_fd);
        w->shm_fd = -1;
    }
}
