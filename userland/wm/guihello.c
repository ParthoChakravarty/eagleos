/*
 * EagleOS v0.11.0-11.2 Interactive GUI Studio Client (/bin/guihello)
 * Demonstrates zero-copy /dev/shm painting, color swatches, keyboard focus input,
 * scroll-wheel brush control, and Top Panel Global Menu actions.
 */
#include "wm_client.h"

#include <eagleos/syscall.h>
#include <stdlib.h>

#define PAD_X 14
#define PAD_Y 50
#define PAD_W 322
#define PAD_H 160

static const uint32_t palette[5] = {
    0x38BDF8U, /* Cyan */
    0x10B981U, /* Emerald */
    0xF59E0BU, /* Amber */
    0xF43F5EU, /* Rose */
    0xA855F7U  /* Violet */
};

static void clear_canvas(uint32_t *canvas)
{
    for (int i = 0; i < PAD_W * PAD_H; i++) { canvas[i] = 0x111827U; }
}

static void render_guihello(struct wm_window *w, const uint32_t *canvas,
                            int color_idx, int brush, const char *typed)
{
    wm_fill_rect(w, 0, 0, w->width, w->height, 0x0F172AU);

    /* Color swatches + brush indicator */
    for (int i = 0; i < 5; i++) {
        int sx = 14 + i * 34;
        wm_fill_rect(w, sx, 12, 26, 26, palette[i]);
        if (i == color_idx) {
            wm_draw_outline(w, sx - 2, 10, 30, 30, 0xF8FAFCU);
        }
    }
    char binfo[32];
    snprintf(binfo, sizeof(binfo), "Brush:%d (Wheel)", brush);
    wm_draw_text_aa(w, 192, 16, binfo, 0xCBD5E1U);

    /* Paint canvas */
    for (int r = 0; r < PAD_H; r++) {
        memcpy(&w->pixels[(size_t)(PAD_Y + r) * (size_t)w->width + PAD_X],
               &canvas[r * PAD_W], (size_t)PAD_W * sizeof(uint32_t));
    }
    wm_draw_outline(w, PAD_X - 1, PAD_Y - 1, PAD_W + 2, PAD_H + 2, 0x475569U);

    /* Live keyboard focus echo box */
    int ky = PAD_Y + PAD_H + 14;
    wm_fill_rect(w, 14, ky, PAD_W, 30, 0x1E293BU);
    wm_draw_outline(w, 14, ky, PAD_W, 30, w->focused ? 0x38BDF8U : 0x334155U);
    char line[64];
    snprintf(line, sizeof(line), "> %s_", typed);
    wm_draw_text_aa(w, 22, ky + 6, line, 0xF8FAFCU);

    (void)wm_damage(w, 0, 0, 0, 0);
}

int main(void)
{
    struct wm_window w;
    if (!wm_create_window(&w, "HelloGUI Studio", 350, 268, 428, 64)) {
        fprintf(stderr, "guihello: cannot connect to %s (start eagledm first)\n", EAGLE_WM_SOCK_PATH);
        return 1;
    }
    (void)wm_set_menu(&w, "Next Color|Clear|Quit");

    uint32_t *canvas = (uint32_t *)malloc((size_t)(PAD_W * PAD_H) * sizeof(uint32_t));
    if (!canvas) { wm_destroy_window(&w); return 1; }
    clear_canvas(canvas);

    int color_idx = 0;
    int brush = 3;
    char typed[32] = "Type here";
    size_t tlen = strlen(typed);

    render_guihello(&w, canvas, color_idx, brush, typed);

    struct eagle_wm_msg ev;
    for (;;) {
        int rc = wm_poll_event(&w, &ev, 200);
        if (rc < 0) { break; }
        if (rc == 0) { continue; }

        bool dirty = false;
        if (ev.type == WM_MSG_CLOSE_REQ) {
            break;
        } else if (ev.type == WM_MSG_FOCUS) {
            dirty = true;
        } else if (ev.type == WM_MSG_MENU_ACT) {
            if (ev.a == 0) { color_idx = (color_idx + 1) % 5; dirty = true; }
            else if (ev.a == 1) { clear_canvas(canvas); dirty = true; }
            else if (ev.a == 2) { break; }
        } else if (ev.type == WM_MSG_MOUSE) {
            int lx = ev.a;
            int ly = ev.b;
            uint8_t btn = (uint8_t)ev.c;
            if (ev.d != 0) {
                brush += ev.d;
                if (brush < 1) { brush = 1; }
                if (brush > 10) { brush = 10; }
                dirty = true;
            }
            if ((btn & EAGLEOS_MOUSE_BTN_LEFT) != 0U) {
                /* Swatch hit-test */
                if (ly >= 12 && ly < 38) {
                    for (int i = 0; i < 5; i++) {
                        int sx = 14 + i * 34;
                        if (lx >= sx && lx < sx + 26) {
                            color_idx = i;
                            dirty = true;
                        }
                    }
                }
                /* Canvas paint */
                if (lx >= PAD_X && lx < PAD_X + PAD_W && ly >= PAD_Y && ly < PAD_Y + PAD_H) {
                    int cx = lx - PAD_X;
                    int cy = ly - PAD_Y;
                    uint32_t col = palette[color_idx];
                    for (int dy = -brush; dy <= brush; dy++) {
                        for (int dx = -brush; dx <= brush; dx++) {
                            int px = cx + dx;
                            int py = cy + dy;
                            if (px >= 0 && px < PAD_W && py >= 0 && py < PAD_H) {
                                canvas[py * PAD_W + px] = col;
                            }
                        }
                    }
                    dirty = true;
                }
            } else if ((btn & EAGLEOS_MOUSE_BTN_RIGHT) != 0U &&
                       lx >= PAD_X && lx < PAD_X + PAD_W && ly >= PAD_Y && ly < PAD_Y + PAD_H) {
                clear_canvas(canvas);
                dirty = true;
            }
        } else if (ev.type == WM_MSG_KEY && ev.b == EAGLEOS_KEY_STATE_PRESS) {
            uint32_t cp = (uint32_t)ev.d;
            if (cp == '\b' || cp == 0x7FU) {
                if (tlen > 0U) { typed[--tlen] = '\0'; dirty = true; }
            } else if (cp >= 0x20U && cp <= 0x7EU && tlen + 1U < sizeof(typed)) {
                typed[tlen++] = (char)cp;
                typed[tlen] = '\0';
                dirty = true;
            }
        }

        if (dirty) {
            render_guihello(&w, canvas, color_idx, brush, typed);
        }
    }

    free(canvas);
    wm_destroy_window(&w);
    return 0;
}
