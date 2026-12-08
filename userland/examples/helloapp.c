/*
 * EagleOS v0.11.0 HelloApp.app — Native GUI + Headless CLI .app Bundle
 * Connects to /run/eagle-wm.sock via /lib/libeagleui.so when eagledm is active,
 * and falls back cleanly to stdout when invoked from the text shell (or --cli).
 */
#include <eagleos/ui.h>

#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/utsname.h>
#include <unistd.h>

static void run_cli(int argc, char **argv, const struct utsname *u)
{
    printf("Hello from HelloApp.app on %s %s (%s), PID=%d!\n",
           u->sysname, u->release, u->machine, (int)getpid());
    if (argc > 1) {
        printf("Args:");
        for (int i = 1; i < argc; i++) { printf(" %s", argv[i]); }
        printf("\n");
    }
}

int main(int argc, char **argv)
{
    struct utsname u;
    memset(&u, 0, sizeof(u));
    (void)uname(&u);

    bool force_cli = false;
    char arg_line[96] = "(none)";
    size_t pos = 0U;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--cli") == 0) { force_cli = true; continue; }
        if (pos == 0U) { arg_line[0] = '\0'; }
        else if (pos + 1U < sizeof(arg_line)) { arg_line[pos++] = ' '; arg_line[pos] = '\0'; }
        size_t l = strlen(argv[i]);
        if (pos + l >= sizeof(arg_line)) { l = sizeof(arg_line) - 1U - pos; }
        memcpy(arg_line + pos, argv[i], l);
        pos += l;
        arg_line[pos] = '\0';
    }

    struct ui_window w;
    if (force_cli || !ui_win_create(&w, "HelloApp.app", 320, 196, -1, -1)) {
        run_cli(argc, argv, &u);
        return 0;
    }
    (void)ui_win_set_menu(&w, "Count +1|Reset|Quit");

    ui_font_t *title_f = ui_font_load(UI_FONT_SANS_PATH, 18);
    ui_font_t *sans    = ui_font_load(UI_FONT_SANS_PATH, 14);
    ui_font_t *mono    = ui_font_load(UI_FONT_MONO_PATH, 13);

    int clicks = 0;
    bool running = true;

    while (running) {
        ui_win_begin_frame(&w);
        struct ui_surface *s = &w.surf;
        ui_fill_rect(s, 0, 0, s->width, s->height, UI_COL_BG);

        ui_card(s, sans, 12, 10, s->width - 24, 130, "Native EagleOS .app Bundle");
        ui_draw_text(s, title_f, 22, 42, "Hello from HelloApp.app!", UI_COL_TEXT);

        char info[96];
        snprintf(info, sizeof(info), "%.18s %.18s  PID=%d", u.sysname, u.release, (int)getpid());
        ui_draw_text(s, mono, 22, 72, info, 0xA7F3D0U);

        snprintf(info, sizeof(info), "Args: %.40s", arg_line);
        ui_draw_text_clipped(s, mono, 22, 92, s->width - 44, info, UI_COL_TEXT_DIM);

        snprintf(info, sizeof(info), "Button clicks: %d", clicks);
        ui_draw_text(s, sans, 22, 114, info, UI_COL_ACCENT_LIGHT);

        if (ui_button(s, sans, &w.input, 12, 152, 130, 30, "Click Me (+1)", UI_COL_ACCENT_LIGHT)) {
            clicks++;
        }
        if (ui_button(s, sans, &w.input, s->width - 102, 152, 90, 30, "Close", UI_COL_DANGER)) {
            running = false;
        }
        ui_win_end_frame(&w);

        if (!running) { break; }
        struct eagle_wm_msg ev;
        int rc = ui_win_poll(&w, &ev, 200);
        if (rc < 0) { break; }
        if (rc > 0) {
            if (ev.type == WM_MSG_CLOSE_REQ) { running = false; }
            else if (ev.type == WM_MSG_MENU_ACT) {
                if (ev.a == 0) { clicks++; }
                else if (ev.a == 1) { clicks = 0; }
                else if (ev.a == 2) { running = false; }
            }
        }
    }

    ui_font_free(mono);
    ui_font_free(sans);
    ui_font_free(title_f);
    ui_win_destroy(&w);
    return 0;
}
