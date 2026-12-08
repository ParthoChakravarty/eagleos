/*
 * EagleOS v0.15.0 Native Self-Hosting GUI App Example (/mnt/hello_gui.c)
 * Compile directly inside EagleOS Terminal.app (or click 'Build C' in Notes.app):
 *   tcc /mnt/hello_gui.c -leagleui -o /mnt/hello_gui
 *   /mnt/hello_gui
 */
#include <eagleos/ui.h>
#include <stdio.h>

int main(void)
{
    struct ui_window w;
    if (!ui_win_create(&w, "My Native GUI App", 360, 210, 220, 120)) {
        fprintf(stderr, "Start eagledm first!\n");
        return 1;
    }
    (void)ui_win_set_menu(&w, "Reset|Quit");

    ui_font_t *sans = ui_font_load(UI_FONT_SANS_PATH, 15);
    ui_font_t *mono = ui_font_load(UI_FONT_MONO_PATH, 13);

    int clicks = 0;
    struct eagle_wm_msg ev;
    for (;;) {
        ui_win_begin_frame(&w);
        ui_fill_rect(&w.surf, 0, 0, w.surf.width, w.surf.height, UI_COL_BG);
        ui_card(&w.surf, sans, 12, 12, w.surf.width - 24, w.surf.height - 24,
                "Built Natively on EagleOS with tcc!");

        char msg[64];
        snprintf(msg, sizeof(msg), "Button clicks: %d", clicks);
        ui_draw_text(&w.surf, mono, 28, 62, msg, UI_COL_TEXT);

        if (ui_button(&w.surf, sans, &w.input, 28, 102, 140, 34, "+1 Click", UI_COL_ACCENT_LIGHT)) {
            clicks++;
        }
        if (ui_button(&w.surf, sans, &w.input, 182, 102, 120, 34, "Reset", UI_COL_DANGER)) {
            clicks = 0;
        }
        ui_draw_text(&w.surf, mono, 28, 158, "Edit me in Notes.app & click Build C!", UI_COL_MUTED);
        ui_win_end_frame(&w);

        int rc = ui_win_poll(&w, &ev, 250);
        if (rc < 0) { break; }
        if (rc == 0) { continue; }
        if (ev.type == WM_MSG_CLOSE_REQ) { break; }
        if (ev.type == WM_MSG_MENU_ACT) {
            if (ev.a == 0) { clicks = 0; }
            else if (ev.a == 1) { break; }
        }
    }

    ui_font_free(mono);
    ui_font_free(sans);
    ui_win_destroy(&w);
    return 0;
}
