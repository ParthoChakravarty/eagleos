/*
 * EagleOS v0.11.0-11.3 Interactive GUI Studio (/bin/guihello, linked to libeagleui.so)
 */
#include <eagleos/ui.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PAD_X 14
#define PAD_Y 48
#define PAD_W 322
#define PAD_H 148

static const uint32_t palette[5] = {
    0x38BDF8U, 0x10B981U, 0xF59E0BU, 0xF43F5EU, 0xA855F7U
};

static void clear_canvas(uint32_t *canvas)
{
    for (int i = 0; i < PAD_W * PAD_H; i++) { canvas[i] = UI_COL_CARD; }
}

static void render_guihello(struct ui_window *w, ui_font_t *sans, uint32_t *canvas,
                            int *color_idx, int *brush, struct ui_textbox_state *tb)
{
    ui_win_begin_frame(w);
    struct ui_surface *s = &w->surf;
    ui_fill_rect(s, 0, 0, s->width, s->height, UI_COL_BG);

    /* Color swatches + Clear button */
    bool ldown = (w->input.buttons & EAGLEOS_MOUSE_BTN_LEFT) != 0U;
    if (w->input.wheel_dz != 0) {
        *brush += (int)w->input.wheel_dz;
        if (*brush < 1) { *brush = 1; }
        if (*brush > 10) { *brush = 10; }
    }

    for (int i = 0; i < 5; i++) {
        int sx = 14 + i * 32;
        if (ldown && w->input.mx >= sx && w->input.mx < sx + 24 &&
            w->input.my >= 12 && w->input.my < 36) {
            *color_idx = i;
        }
        ui_fill_rounded_rect(s, sx, 12, 24, 24, 4, palette[i]);
        if (i == *color_idx) {
            ui_draw_outline(s, sx - 2, 10, 28, 28, UI_COL_TEXT);
        }
    }

    char blbl[28];
    snprintf(blbl, sizeof(blbl), "Brush %d", *brush);
    ui_draw_text(s, sans, 182, 15, blbl, UI_COL_TEXT_DIM);

    if (ui_button(s, sans, &w->input, s->width - 80, 10, 66, 28, "Clear", UI_COL_DANGER)) {
        clear_canvas(canvas);
    }

    /* Paint interaction */
    if (w->input.mx >= PAD_X && w->input.mx < PAD_X + PAD_W &&
        w->input.my >= PAD_Y && w->input.my < PAD_Y + PAD_H) {
        if (ldown) {
            int cx = w->input.mx - PAD_X;
            int cy = w->input.my - PAD_Y;
            uint32_t col = palette[*color_idx];
            for (int dy = -(*brush); dy <= *brush; dy++) {
                for (int dx = -(*brush); dx <= *brush; dx++) {
                    int px = cx + dx, py = cy + dy;
                    if (px >= 0 && px < PAD_W && py >= 0 && py < PAD_H) {
                        canvas[py * PAD_W + px] = col;
                    }
                }
            }
        } else if ((w->input.buttons & EAGLEOS_MOUSE_BTN_RIGHT) != 0U) {
            clear_canvas(canvas);
        }
    }

    ui_blit_rgb_buffer(s, PAD_X, PAD_Y, canvas, PAD_W, PAD_H);
    ui_draw_outline(s, PAD_X - 1, PAD_Y - 1, PAD_W + 2, PAD_H + 2, UI_COL_BORDER);

    int ty = PAD_Y + PAD_H + 14;
    (void)ui_textbox(s, sans, &w->input, 14, ty, PAD_W, 30, tb);

    ui_win_end_frame(w);
}

int main(void)
{
    struct ui_window w;
    if (!ui_win_create(&w, "HelloGUI Studio", 350, 254, 420, 88)) {
        fprintf(stderr, "guihello: cannot connect to %s (start eagledm first)\n", EAGLE_WM_SOCK_PATH);
        return 1;
    }
    (void)ui_win_set_menu(&w, "Next Color|Clear|Quit");

    ui_font_t *sans = ui_font_load(UI_FONT_SANS_PATH, 14);
    uint32_t *canvas = (uint32_t *)malloc((size_t)(PAD_W * PAD_H) * sizeof(uint32_t));
    if (!canvas) { ui_font_free(sans); ui_win_destroy(&w); return 1; }
    clear_canvas(canvas);

    int color_idx = 0;
    int brush = 3;
    struct ui_textbox_state tb;
    memset(&tb, 0, sizeof(tb));
    snprintf(tb.text, sizeof(tb.text), "Type with libeagleui.so");
    tb.len = strlen(tb.text);
    tb.active = true;

    render_guihello(&w, sans, canvas, &color_idx, &brush, &tb);

    struct eagle_wm_msg ev;
    for (;;) {
        int rc = ui_win_poll(&w, &ev, 200);
        if (rc < 0) { break; }
        if (rc == 0) { continue; }
        if (ev.type == WM_MSG_CLOSE_REQ) { break; }
        if (ev.type == WM_MSG_MENU_ACT) {
            if (ev.a == 0) { color_idx = (color_idx + 1) % 5; }
            else if (ev.a == 1) { clear_canvas(canvas); }
            else if (ev.a == 2) { break; }
        }
        render_guihello(&w, sans, canvas, &color_idx, &brush, &tb);
    }

    free(canvas);
    ui_font_free(sans);
    ui_win_destroy(&w);
    return 0;
}
