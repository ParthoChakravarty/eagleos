#ifndef EAGLEOS_UI_H
#define EAGLEOS_UI_H

#include <eagleos/syscall.h>
#include <eagleos/wm.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Default bundled TrueType fonts */
#define UI_FONT_SANS_PATH "/usr/share/fonts/LiberationSans-Regular.ttf"
#define UI_FONT_MONO_PATH "/usr/share/fonts/LiberationMono-Regular.ttf"

/* EagleOS Dark Slate Theme Palette (0x00RRGGBB) */
#define UI_COL_BG           0x0F172AU
#define UI_COL_SURFACE      0x1E293BU
#define UI_COL_CARD         0x111827U
#define UI_COL_BORDER       0x334155U
#define UI_COL_BORDER_FOCUS 0x38BDF8U
#define UI_COL_ACCENT       0x0EA5E9U
#define UI_COL_ACCENT_LIGHT 0x38BDF8U
#define UI_COL_TEXT         0xF8FAFCU
#define UI_COL_TEXT_DIM     0xCBD5E1U
#define UI_COL_MUTED        0x94A3B8U
#define UI_COL_SUCCESS      0x10B981U
#define UI_COL_WARN         0xF59E0BU
#define UI_COL_DANGER       0xEF4444U

/* Pixel surface supporting optional hardware channel shifts and dirty-rect clipping */
struct ui_surface {
    uint32_t *pixels;
    int width;
    int height;
    int stride_px;
    uint8_t red_shift;
    uint8_t green_shift;
    uint8_t blue_shift;
    int clip_x0;
    int clip_y0;
    int clip_x1;
    int clip_y1;
};

typedef struct ui_font ui_font_t;

struct ui_input_state {
    int mx;
    int my;
    uint8_t buttons;
    uint8_t prev_buttons;
    int8_t wheel_dz;
    bool focused;
    bool key_pressed;
    uint16_t key_scancode;
    uint8_t key_mods;
    uint32_t key_cp;
};

struct ui_textbox_state {
    char text[96];
    size_t len;
    bool active;
};

struct ui_scrollbox_state {
    int scroll_y;
    int content_h;
    int view_x, view_y, view_w, view_h;
    int saved_cx0, saved_cy0, saved_cx1, saved_cy1;
};

struct ui_window {
    int sock_fd;
    int shm_fd;
    uint32_t id;
    size_t shm_size;
    char shm_path[96];
    struct ui_surface surf;
    struct ui_input_state input;
};

/* ---- Surface & Clipping ---- */
void ui_surface_init_rgb(struct ui_surface *s, uint32_t *pixels, int width, int height, int stride_px);
void ui_surface_init_fb(struct ui_surface *s, uint32_t *pixels, const struct eagleos_fb_info *fi);
void ui_surface_set_clip(struct ui_surface *s, int x0, int y0, int x1, int y1);
void ui_surface_reset_clip(struct ui_surface *s);

/* ---- 2D Drawing Primitives ---- */
uint32_t ui_pack_rgb(const struct ui_surface *s, uint32_t rgb);
void ui_put_px(struct ui_surface *s, int x, int y, uint32_t rgb);
void ui_blend_px(struct ui_surface *s, int x, int y, uint32_t rgb, uint32_t alpha);
void ui_fill_rect(struct ui_surface *s, int x, int y, int w, int h, uint32_t rgb);
void ui_fill_rect_alpha(struct ui_surface *s, int x, int y, int w, int h, uint32_t rgb, uint32_t alpha);
void ui_fill_rounded_rect(struct ui_surface *s, int x, int y, int w, int h, int radius, uint32_t rgb);
void ui_fill_rounded_rect_alpha(struct ui_surface *s, int x, int y, int w, int h, int radius, uint32_t rgb, uint32_t alpha);
void ui_draw_outline(struct ui_surface *s, int x, int y, int w, int h, uint32_t rgb);
void ui_draw_hline(struct ui_surface *s, int x, int y, int w, uint32_t rgb);
void ui_blit_rgb_buffer(struct ui_surface *dst, int dst_x, int dst_y,
                        const uint32_t *src_rgb, int src_w, int src_h);

/* ---- Runtime TrueType Typography (with built-in 9x18 AA fallback) ---- */
ui_font_t *ui_font_load(const char *ttf_path, int px_size);
void ui_font_free(ui_font_t *font);
bool ui_font_is_ttf(const ui_font_t *font);
int ui_font_px_size(const ui_font_t *font);
int ui_font_ascent(const ui_font_t *font);
int ui_font_line_height(const ui_font_t *font);
int ui_text_width(ui_font_t *font, const char *utf8);
int ui_draw_text(struct ui_surface *s, ui_font_t *font, int x, int y, const char *utf8, uint32_t rgb);
int ui_draw_text_clipped(struct ui_surface *s, ui_font_t *font, int x, int y, int max_w, const char *utf8, uint32_t rgb);

/* ---- Shared Widgets ---- */
void ui_card(struct ui_surface *s, ui_font_t *font, int x, int y, int w, int h, const char *title);
bool ui_button(struct ui_surface *s, ui_font_t *font, const struct ui_input_state *in,
               int x, int y, int w, int h, const char *label, uint32_t accent_rgb);
void ui_progressbar(struct ui_surface *s, ui_font_t *font, int x, int y, int w, int h,
                    int percent, uint32_t accent_rgb, const char *label);
bool ui_textbox(struct ui_surface *s, ui_font_t *font, const struct ui_input_state *in,
                int x, int y, int w, int h, struct ui_textbox_state *tb);
void ui_scrollbox_begin(struct ui_surface *s, const struct ui_input_state *in,
                        int x, int y, int w, int h, int content_h, struct ui_scrollbox_state *sb);
void ui_scrollbox_end(struct ui_surface *s, struct ui_scrollbox_state *sb);

/* ---- Window Manager IPC Client API ---- */
bool ui_win_create(struct ui_window *w, const char *title, int width, int height, int x, int y);
bool ui_win_set_title(struct ui_window *w, const char *title);
bool ui_win_set_menu(struct ui_window *w, const char *menu_spec);
bool ui_win_damage(struct ui_window *w, int x, int y, int cw, int ch);
bool ui_win_damage_all(struct ui_window *w);
int  ui_win_poll(struct ui_window *w, struct eagle_wm_msg *out, int timeout_ms);
void ui_win_begin_frame(struct ui_window *w);
void ui_win_end_frame(struct ui_window *w);
void ui_win_destroy(struct ui_window *w);

#endif
