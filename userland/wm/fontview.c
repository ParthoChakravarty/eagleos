/*
 * EagleOS v0.11.0-11.3 Font & Widget Showcase (/bin/fontview, linked to libeagleui.so)
 * Demonstrates runtime TrueType multi-size rendering, ui_scrollbox, ui_textbox,
 * ui_button, and ui_progressbar inside a tiny dynamically-linked binary.
 */
#include <eagleos/ui.h>

#include <stdio.h>
#include <string.h>

static void render_fontview(struct ui_window *w,
                            ui_font_t *f12, ui_font_t *f14, ui_font_t *f18,
                            ui_font_t *f26, ui_font_t *fmono,
                            struct ui_textbox_state *tb,
                            struct ui_scrollbox_state *sb,
                            int *progress)
{
    ui_win_begin_frame(w);
    struct ui_surface *s = &w->surf;
    ui_fill_rect(s, 0, 0, s->width, s->height, UI_COL_BG);

    /* Top sample text editor */
    ui_draw_text(s, f12, 12, 8, "Live TrueType Preview Text (click & type):", UI_COL_MUTED);
    (void)ui_textbox(s, f14, &w->input, 12, 24, s->width - 24, 28, tb);

    /* Scrollable multi-size specimen box (scroll with mouse wheel!) */
    int by = s->height - 38;
    int py = by - 26;
    int sb_h = py - 68;
    if (sb_h < 60) { sb_h = 60; }
    int content_h = 260;
    ui_scrollbox_begin(s, &w->input, 12, 60, s->width - 24, sb_h, content_h, sb);
    int y = 66 - sb->scroll_y;
    const char *sample = (tb->len > 0U) ? tb->text : "The quick brown fox jumps over 0123456789";

    ui_draw_text(s, f12, 20, y, "Liberation Sans 26px (TTF):", UI_COL_ACCENT_LIGHT);
    y += 16;
    ui_draw_text(s, f26, 20, y, sample, UI_COL_TEXT);
    y += ui_font_line_height(f26) + 8;

    ui_draw_text(s, f12, 20, y, "Liberation Sans 18px (TTF):", UI_COL_ACCENT_LIGHT);
    y += 16;
    ui_draw_text(s, f18, 20, y, sample, UI_COL_TEXT);
    y += ui_font_line_height(f18) + 8;

    ui_draw_text(s, f12, 20, y, "Liberation Sans 14px (UI Default):", UI_COL_ACCENT_LIGHT);
    y += 16;
    ui_draw_text(s, f14, 20, y, sample, UI_COL_TEXT_DIM);
    y += ui_font_line_height(f14) + 8;

    ui_draw_text(s, f12, 20, y, "Liberation Mono 14px (Code / Terminal):", 0xA7F3D0U);
    y += 16;
    ui_draw_text(s, fmono, 20, y, "int main(void) { return 0; } // 0x15D7", 0xA7F3D0U);
    y += ui_font_line_height(fmono) + 8;

    ui_draw_text(s, f12, 20, y, "Liberation Sans 12px (Caption): Scroll wheel moves viewport!", UI_COL_MUTED);
    ui_scrollbox_end(s, sb);

    /* Bottom interactive widget strip */
    char plbl[32];
    snprintf(plbl, sizeof(plbl), "Widget Progress: %d%%", *progress);
    ui_progressbar(s, f12, 12, py, s->width - 24, 18, *progress, UI_COL_SUCCESS, plbl);
    if (ui_button(s, f14, &w->input, 12, by, 90, 28, "-10%", UI_COL_WARN)) {
        *progress -= 10;
        if (*progress < 0) { *progress = 0; }
    }
    if (ui_button(s, f14, &w->input, 110, by, 90, 28, "+10%", UI_COL_ACCENT_LIGHT)) {
        *progress += 10;
        if (*progress > 100) { *progress = 100; }
    }
    if (ui_button(s, f14, &w->input, 208, by, 152, 28, "Reset Sample", UI_COL_SURFACE)) {
        snprintf(tb->text, sizeof(tb->text), "EagleOS TrueType UI");
        tb->len = strlen(tb->text);
        sb->scroll_y = 0;
        *progress = 65;
    }

    ui_win_end_frame(w);
}

int main(void)
{
    struct ui_window w;
    if (!ui_win_create(&w, "Font & Widget Showcase", 374, 286, 404, 52)) {
        fprintf(stderr, "fontview: cannot connect to %s (start eagledm first)\n", EAGLE_WM_SOCK_PATH);
        return 1;
    }
    (void)ui_win_set_menu(&w, "Reset|Top|Quit");

    ui_font_t *f12   = ui_font_load(UI_FONT_SANS_PATH, 12);
    ui_font_t *f14   = ui_font_load(UI_FONT_SANS_PATH, 14);
    ui_font_t *f18   = ui_font_load(UI_FONT_SANS_PATH, 18);
    ui_font_t *f26   = ui_font_load(UI_FONT_SANS_PATH, 26);
    ui_font_t *fmono = ui_font_load(UI_FONT_MONO_PATH, 14);

    struct ui_textbox_state tb;
    memset(&tb, 0, sizeof(tb));
    snprintf(tb.text, sizeof(tb.text), "EagleOS TrueType UI");
    tb.len = strlen(tb.text);
    tb.active = true;

    struct ui_scrollbox_state sb;
    memset(&sb, 0, sizeof(sb));
    int progress = 65;

    render_fontview(&w, f12, f14, f18, f26, fmono, &tb, &sb, &progress);

    int last_zone = -1;
    struct eagle_wm_msg ev;
    for (;;) {
        int rc = ui_win_poll(&w, &ev, 250);
        if (rc < 0) { break; }
        if (rc == 0) { continue; }
        if (ev.type == WM_MSG_CLOSE_REQ) { break; }
        if (ev.type == WM_MSG_MENU_ACT) {
            if (ev.a == 0) {
                snprintf(tb.text, sizeof(tb.text), "EagleOS TrueType UI");
                tb.len = strlen(tb.text);
                progress = 65;
            } else if (ev.a == 1) {
                sb.scroll_y = 0;
            } else if (ev.a == 2) {
                break;
            }
        } else if (ev.type == WM_MSG_MOUSE) {
            int zone = (w.input.my >= w.surf.height - 46) ? (w.input.mx / 72)
                       : ((w.input.mx >= w.surf.width - 26) ? 100 : -1);
            bool need = (w.input.buttons != w.input.prev_buttons) ||
                        (w.input.wheel_dz != 0) ||
                        sb.dragging ||
                        (zone != last_zone);
            last_zone = zone;
            if (!need) { continue; }
        }
        render_fontview(&w, f12, f14, f18, f26, fmono, &tb, &sb, &progress);
    }

    ui_font_free(fmono);
    ui_font_free(f26);
    ui_font_free(f18);
    ui_font_free(f14);
    ui_font_free(f12);
    ui_win_destroy(&w);
    return 0;
}
