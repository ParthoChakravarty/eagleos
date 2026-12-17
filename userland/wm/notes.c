/*
 * EagleOS v0.15.0 Notes.app (/Applications/Notes.app/notes, /bin/notes)
 * Native GUI Text & C Code Editor integrated with Files.app and tcc:
 *   - Multi-line editing with line numbers, accent caret, wheel + scrollbar
 *   - Full keyboard nav: Arrows, Home/End, PageUp/PageDown, Backspace, Delete, Tab (4 spaces)
 *   - Ctrl+S Save, Ctrl+N New, click-to-place cursor
 *   - Built-in Build (tcc) & Run buttons when editing .c files on EagleOS!
 */
#include <eagleos/ui.h>

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define NOTES_MAX_BYTES (256U * 1024U)
#define NOTES_LINE_H    18
#define GUTTER_W        42

struct notes_app {
    char  path[256];
    char  built_bin[256];
    char *buf;
    size_t len;
    size_t cap;
    size_t cursor;
    bool  modified;
    int   scroll_y;
    int   char_w;
    char  status[128];
    struct ui_scrollbox_state sb;
};

static bool ends_with(const char *s, const char *suf)
{
    size_t sl = strlen(s), fl = strlen(suf);
    return (sl >= fl && strcmp(s + sl - fl, suf) == 0);
}

static const char *basename_of(const char *p)
{
    const char *s = strrchr(p, '/');
    return (s && s[1] != '\0') ? (s + 1) : p;
}

static bool notes_reserve(struct notes_app *app, size_t need)
{
    if (need + 1U <= app->cap) { return true; }
    if (need >= NOTES_MAX_BYTES) { return false; }
    size_t ncap = (app->cap == 0U) ? 4096U : app->cap;
    while (ncap < need + 1U) { ncap *= 2U; }
    if (ncap > NOTES_MAX_BYTES) { ncap = NOTES_MAX_BYTES; }
    char *nb = (char *)realloc(app->buf, ncap);
    if (!nb) { return false; }
    app->buf = nb;
    app->cap = ncap;
    return true;
}

static void notes_insert_bytes(struct notes_app *app, const char *data, size_t n)
{
    if (n == 0U || !notes_reserve(app, app->len + n)) { return; }
    memmove(app->buf + app->cursor + n, app->buf + app->cursor, app->len - app->cursor + 1U);
    memcpy(app->buf + app->cursor, data, n);
    app->len += n;
    app->cursor += n;
    app->modified = true;
}

static void notes_backspace(struct notes_app *app)
{
    if (app->cursor == 0U || app->len == 0U) { return; }
    memmove(app->buf + app->cursor - 1U, app->buf + app->cursor, app->len - app->cursor + 1U);
    app->cursor--;
    app->len--;
    app->modified = true;
}

static void notes_delete(struct notes_app *app)
{
    if (app->cursor >= app->len) { return; }
    memmove(app->buf + app->cursor, app->buf + app->cursor + 1U, app->len - app->cursor);
    app->len--;
    app->modified = true;
}

static void cursor_line_col(const struct notes_app *app, int *line_out, int *col_out)
{
    int line = 0, col = 0;
    for (size_t i = 0U; i < app->cursor && i < app->len; i++) {
        if (app->buf[i] == '\n') { line++; col = 0; }
        else { col++; }
    }
    if (line_out) { *line_out = line; }
    if (col_out)  { *col_out = col; }
}

static int count_lines(const struct notes_app *app)
{
    int lines = 1;
    for (size_t i = 0U; i < app->len; i++) {
        if (app->buf[i] == '\n') { lines++; }
    }
    return lines;
}

static size_t offset_for_line_col(const struct notes_app *app, int target_line, int target_col)
{
    if (target_line < 0) { target_line = 0; }
    if (target_col < 0)  { target_col = 0; }
    int line = 0, col = 0;
    size_t i = 0U;
    while (i < app->len && line < target_line) {
        if (app->buf[i] == '\n') { line++; }
        i++;
    }
    while (i < app->len && app->buf[i] != '\n' && col < target_col) {
        i++;
        col++;
    }
    return i;
}

static void notes_ensure_caret_visible(struct notes_app *app, int view_h)
{
    int line = 0;
    cursor_line_col(app, &line, NULL);
    int cy = line * NOTES_LINE_H;
    if (cy < app->sb.scroll_y) {
        app->sb.scroll_y = cy;
    } else if (cy + NOTES_LINE_H + 8 > app->sb.scroll_y + view_h) {
        app->sb.scroll_y = cy + NOTES_LINE_H + 8 - view_h;
    }
    if (app->sb.scroll_y < 0) { app->sb.scroll_y = 0; }
}

static void notes_update_title(struct ui_window *w, const struct notes_app *app)
{
    char title[80];
    snprintf(title, sizeof(title), "Notes - %.48s%s",
             basename_of(app->path), app->modified ? " *" : "");
    (void)ui_win_set_title(w, title);
}

static bool notes_load(struct ui_window *w, struct notes_app *app, const char *path)
{
    snprintf(app->path, sizeof(app->path), "%.255s", path);
    app->built_bin[0] = '\0';
    app->len = 0U;
    app->cursor = 0U;
    app->modified = false;
    app->sb.scroll_y = 0;
    if (app->buf) { app->buf[0] = '\0'; }

    FILE *fp = fopen(path, "rb");
    if (!fp) {
        snprintf(app->status, sizeof(app->status), "New file: %.80s", path);
        notes_update_title(w, app);
        return false;
    }

    char chunk[1024];
    size_t n;
    while ((n = fread(chunk, 1U, sizeof(chunk), fp)) > 0U) {
        for (size_t i = 0U; i < n; i++) {
            char c = chunk[i];
            if (c == '\r') { continue; }
            if (c == '\t') {
                notes_insert_bytes(app, "    ", 4U);
            } else if (c == '\n' || ((uint8_t)c >= 0x20U && (uint8_t)c <= 0x7EU)) {
                notes_insert_bytes(app, &c, 1U);
            }
        }
    }
    fclose(fp);
    app->cursor = 0U;
    app->modified = false;
    snprintf(app->status, sizeof(app->status), "Loaded %.64s (%zu B)", basename_of(path), app->len);
    notes_update_title(w, app);
    return true;
}

static bool notes_save(struct ui_window *w, struct notes_app *app)
{
    FILE *fp = fopen(app->path, "wb");
    if (!fp) {
        snprintf(app->status, sizeof(app->status), "Save failed: %.80s", app->path);
        return false;
    }
    size_t wr = (app->len > 0U) ? fwrite(app->buf, 1U, app->len, fp) : 0U;
    fclose(fp);
    if (wr != app->len) {
        snprintf(app->status, sizeof(app->status), "Short write on %.80s", app->path);
        return false;
    }
    app->modified = false;
    snprintf(app->status, sizeof(app->status), "Saved %.64s (%zu B)", basename_of(app->path), app->len);
    notes_update_title(w, app);
    return true;
}

static void notes_new_file(struct ui_window *w, struct notes_app *app)
{
    const char *base = (access("/mnt", W_OK) == 0) ? "/mnt/untitled.txt" : "/untitled.txt";
    snprintf(app->path, sizeof(app->path), "%s", base);
    app->built_bin[0] = '\0';
    app->len = 0U;
    app->cursor = 0U;
    app->modified = false;
    app->sb.scroll_y = 0;
    if (app->buf) { app->buf[0] = '\0'; }
    snprintf(app->status, sizeof(app->status), "New buffer -> %.64s", app->path);
    notes_update_title(w, app);
}

static void notes_build_c(struct ui_window *w, struct notes_app *app)
{
    if (!ends_with(app->path, ".c")) { return; }
    if (!notes_save(w, app)) { return; }

    const char *tcc = (access("/mnt/bin/tcc", X_OK) == 0) ? "/mnt/bin/tcc" : "/bin/tcc";
    if (access(tcc, X_OK) != 0) {
        snprintf(app->status, sizeof(app->status), "tcc not found (expected /mnt/bin/tcc)");
        return;
    }

    char out_bin[256];
    snprintf(out_bin, sizeof(out_bin), "%.250s", app->path);
    size_t ol = strlen(out_bin);
    if (ol > 2U && strcmp(out_bin + ol - 2U, ".c") == 0) {
        out_bin[ol - 2U] = '\0';
    }

    bool uses_ui = (app->buf && strstr(app->buf, "eagleos/ui.h") != NULL);
    pid_t pid = fork();
    if (pid == 0) {
        if (w->sock_fd > 2) { close(w->sock_fd); }
        if (w->shm_fd > 2)  { close(w->shm_fd); }
        if (uses_ui) {
            char *argv[] = { (char *)tcc, app->path, "-leagleui", "-o", out_bin, NULL };
            execv(tcc, argv);
        } else {
            char *argv[] = { (char *)tcc, app->path, "-o", out_bin, NULL };
            execv(tcc, argv);
        }
        _exit(127);
    }
    if (pid > 0) {
        int st = 0;
        (void)waitpid(pid, &st, 0);
        if (WIFEXITED(st) && WEXITSTATUS(st) == 0) {
            snprintf(app->built_bin, sizeof(app->built_bin), "%s", out_bin);
            snprintf(app->status, sizeof(app->status), "Built %.64s (click Run!)", basename_of(out_bin));
        } else {
            snprintf(app->status, sizeof(app->status), "tcc build failed (exit %d)",
                     WIFEXITED(st) ? WEXITSTATUS(st) : -1);
        }
    }
}

static void notes_run_built(struct ui_window *w, struct notes_app *app)
{
    if (app->built_bin[0] == '\0' || access(app->built_bin, X_OK) != 0) { return; }
    pid_t pid = fork();
    if (pid == 0) {
        if (w->sock_fd > 2) { close(w->sock_fd); }
        if (w->shm_fd > 2)  { close(w->shm_fd); }
        char *argv[] = { app->built_bin, NULL };
        execv(app->built_bin, argv);
        _exit(127);
    }
    snprintf(app->status, sizeof(app->status), "Launched %.64s", basename_of(app->built_bin));
}

static void render_notes(struct ui_window *w, struct notes_app *app, ui_font_t *sans, ui_font_t *mono)
{
    ui_win_begin_frame(w);
    struct ui_surface *s = &w->surf;
    ui_fill_rect(s, 0, 0, s->width, s->height, UI_COL_BG);

    int ed_x = 8, ed_y = 40;
    int ed_w = s->width - 16;
    int status_h = 24;
    int ed_h = s->height - ed_y - status_h - 8;
    if (ed_h < 60) { ed_h = 60; }

    if (w->input.focused && w->input.key_pressed) {
        uint16_t sc = w->input.key_scancode;
        uint8_t mods = w->input.key_mods;
        uint32_t cp = w->input.key_cp;

        if ((mods & EAGLEOS_MOD_CTRL) != 0U && (cp == 19U || cp == 's' || cp == 'S')) {
            (void)notes_save(w, app);
        } else if ((mods & EAGLEOS_MOD_CTRL) != 0U && (cp == 14U || cp == 'n' || cp == 'N')) {
            notes_new_file(w, app);
        } else if (sc == 0x14BU) {
            if (app->cursor > 0U) { app->cursor--; }
        } else if (sc == 0x14DU) {
            if (app->cursor < app->len) { app->cursor++; }
        } else if (sc == 0x148U) {
            int ln = 0, col = 0;
            cursor_line_col(app, &ln, &col);
            if (ln > 0) { app->cursor = offset_for_line_col(app, ln - 1, col); }
        } else if (sc == 0x150U) {
            int ln = 0, col = 0;
            cursor_line_col(app, &ln, &col);
            app->cursor = offset_for_line_col(app, ln + 1, col);
        } else if (sc == 0x147U) {
            int ln = 0;
            cursor_line_col(app, &ln, NULL);
            app->cursor = offset_for_line_col(app, ln, 0);
        } else if (sc == 0x14FU) {
            int ln = 0;
            cursor_line_col(app, &ln, NULL);
            app->cursor = offset_for_line_col(app, ln, 100000);
        } else if (sc == 0x149U) {
            int ln = 0, col = 0;
            cursor_line_col(app, &ln, &col);
            int step = ed_h / NOTES_LINE_H;
            app->cursor = offset_for_line_col(app, (ln > step) ? (ln - step) : 0, col);
        } else if (sc == 0x151U) {
            int ln = 0, col = 0;
            cursor_line_col(app, &ln, &col);
            app->cursor = offset_for_line_col(app, ln + ed_h / NOTES_LINE_H, col);
        } else if (sc == 0x0EU || cp == '\b') {
            notes_backspace(app);
            notes_update_title(w, app);
        } else if (sc == 0x153U) {
            notes_delete(app);
            notes_update_title(w, app);
        } else if (sc == 0x1CU || cp == '\n') {
            notes_insert_bytes(app, "\n", 1U);
            notes_update_title(w, app);
        } else if (cp == '\t') {
            notes_insert_bytes(app, "    ", 4U);
            notes_update_title(w, app);
        } else if (cp >= 0x20U && cp <= 0x7EU) {
            char ch = (char)cp;
            notes_insert_bytes(app, &ch, 1U);
            notes_update_title(w, app);
        }
        notes_ensure_caret_visible(app, ed_h);
    }

    int bx = 8, by = 7;
    if (ui_button(s, sans, &w->input, bx, by, 58, 26, "Save", UI_COL_ACCENT_LIGHT)) {
        (void)notes_save(w, app);
    }
    bx += 64;
    if (ui_button(s, sans, &w->input, bx, by, 52, 26, "New", UI_COL_SURFACE)) {
        notes_new_file(w, app);
    }
    bx += 58;
    if (ui_button(s, sans, &w->input, bx, by, 66, 26, "Reload", UI_COL_SURFACE)) {
        (void)notes_load(w, app, app->path);
    }
    bx += 72;

    if (ends_with(app->path, ".c")) {
        if (ui_button(s, sans, &w->input, bx, by, 76, 26, "Build C", UI_COL_SUCCESS)) {
            notes_build_c(w, app);
        }
        bx += 82;
        if (app->built_bin[0] != '\0') {
            if (ui_button(s, sans, &w->input, bx, by, 54, 26, "Run", 0xF59E0BU)) {
                notes_run_built(w, app);
            }
            bx += 60;
        }
    }

    ui_draw_text_clipped(s, mono, bx + 4, by + 6, s->width - bx - 12, app->path, UI_COL_MUTED);

    int total_lines = count_lines(app);
    int content_h = total_lines * NOTES_LINE_H + 24;
    ui_scrollbox_begin(s, &w->input, ed_x, ed_y, ed_w, ed_h, content_h, &app->sb);

    ui_fill_rect(s, ed_x + 1, ed_y + 1, GUTTER_W, ed_h - 2, 0x131926U);
    ui_fill_rect(s, ed_x + GUTTER_W + 1, ed_y + 1, 1, ed_h - 2, 0x263147U);

    bool lclick = ((w->input.buttons & EAGLEOS_MOUSE_BTN_LEFT) != 0U) &&
                  ((w->input.prev_buttons & EAGLEOS_MOUSE_BTN_LEFT) == 0U);
    if (lclick && !app->sb.dragging &&
        w->input.mx >= ed_x + GUTTER_W + 2 && w->input.mx < ed_x + ed_w - 14 &&
        w->input.my >= ed_y + 2 && w->input.my < ed_y + ed_h - 2) {
        int click_line = (w->input.my - (ed_y + 4) + app->sb.scroll_y) / NOTES_LINE_H;
        int click_col  = (w->input.mx - (ed_x + GUTTER_W + 8)) / (app->char_w > 0 ? app->char_w : 7);
        app->cursor = offset_for_line_col(app, click_line, click_col);
    }

    int cur_line = 0, cur_col = 0;
    cursor_line_col(app, &cur_line, &cur_col);

    int line_idx = 0;
    size_t pos = 0U;
    while (pos <= app->len) {
        size_t lstart = pos;
        while (pos < app->len && app->buf[pos] != '\n') { pos++; }
        size_t llen = pos - lstart;

        int ly = ed_y + 4 + line_idx * NOTES_LINE_H - app->sb.scroll_y;
        if (ly + NOTES_LINE_H >= ed_y && ly <= ed_y + ed_h) {
            if (line_idx == cur_line) {
                ui_fill_rect(s, ed_x + GUTTER_W + 2, ly - 1, ed_w - GUTTER_W - 16, NOTES_LINE_H, 0x1E293BU);
            }
            char lnum[12];
            snprintf(lnum, sizeof(lnum), "%3d", line_idx + 1);
            ui_draw_text(s, mono, ed_x + 6, ly + 2, lnum,
                         (line_idx == cur_line) ? UI_COL_ACCENT_LIGHT : UI_COL_MUTED);

            char line_txt[256];
            size_t cpy = (llen < sizeof(line_txt) - 1U) ? llen : (sizeof(line_txt) - 1U);
            if (cpy > 0U) { memcpy(line_txt, app->buf + lstart, cpy); }
            line_txt[cpy] = '\0';

            uint32_t tcol = UI_COL_TEXT;
            if (cpy > 0U && line_txt[0] == '#') { tcol = 0xC084FCU; }
            else if (cpy >= 2U && line_txt[0] == '/' && (line_txt[1] == '/' || line_txt[1] == '*')) {
                tcol = 0x64748BU;
            }
            ui_draw_text_clipped(s, mono, ed_x + GUTTER_W + 8, ly + 2,
                                 ed_w - GUTTER_W - 22, line_txt, tcol);

            if (w->input.focused && line_idx == cur_line) {
                size_t caret_c = ((size_t)cur_col < cpy) ? (size_t)cur_col : cpy;
                char pref[256];
                memcpy(pref, line_txt, caret_c);
                pref[caret_c] = '\0';
                int cx = ed_x + GUTTER_W + 8 + ui_text_width(mono, pref);
                if (cx < ed_x + ed_w - 14) {
                    ui_fill_rect(s, cx, ly + 1, 2, NOTES_LINE_H - 3, UI_COL_ACCENT_LIGHT);
                }
            }
        }

        if (pos == app->len) { break; }
        pos++;
        line_idx++;
    }

    ui_scrollbox_end(s, &app->sb);

    int sy = s->height - status_h - 4;
    ui_fill_rounded_rect(s, 8, sy, s->width - 16, status_h, 5, UI_COL_CARD);
    ui_draw_rounded_outline(s, 8, sy, s->width - 16, status_h, 5, 0xFFFFFFU, 22U);

    char pos_str[48];
    snprintf(pos_str, sizeof(pos_str), "Ln %d, Col %d | %zu B", cur_line + 1, cur_col + 1, app->len);
    int pw = ui_text_width(mono, pos_str);
    ui_draw_text_clipped(s, mono, 14, sy + 5, s->width - pw - 36, app->status, UI_COL_TEXT_DIM);
    ui_draw_text(s, mono, s->width - pw - 16, sy + 5, pos_str, UI_COL_ACCENT_LIGHT);

    ui_win_end_frame(w);
}

int main(int argc, char **argv)
{
    struct ui_window w;
    if (!ui_win_create(&w, "Notes", 480, 340, 140, 62)) {
        fprintf(stderr, "notes: cannot connect to %s (start eagledm first)\n", EAGLE_WM_SOCK_PATH);
        return 1;
    }
    (void)ui_win_set_menu(&w, "Save|New|Reload|Quit");

    ui_font_t *sans = ui_font_load(UI_FONT_SANS_PATH, 14);
    ui_font_t *mono = ui_font_load(UI_FONT_MONO_PATH, 13);

    struct notes_app *app = (struct notes_app *)calloc(1U, sizeof(*app));
    if (!app) { ui_font_free(mono); ui_font_free(sans); ui_win_destroy(&w); return 1; }
    app->char_w = ui_text_width(mono, "M");
    if (app->char_w < 5) { app->char_w = 7; }
    (void)notes_reserve(app, 4096U);
    if (app->buf) { app->buf[0] = '\0'; }

    if (argc >= 2 && argv[1][0] != '\0') {
        (void)notes_load(&w, app, argv[1]);
    } else if (access("/mnt/hello_gui.c", R_OK) == 0) {
        (void)notes_load(&w, app, "/mnt/hello_gui.c");
    } else {
        notes_new_file(&w, app);
    }

    render_notes(&w, app, sans, mono);

    int last_zone = -1;
    struct eagle_wm_msg ev;
    for (;;) {
        while (waitpid(-1, NULL, WNOHANG) > 0) {}
        int rc = ui_win_poll(&w, &ev, 250);
        if (rc < 0) { break; }
        if (rc == 0) { continue; }
        if (ev.type == WM_MSG_CLOSE_REQ) { break; }
        if (ev.type == WM_MSG_MENU_ACT) {
            if (ev.a == 0) { (void)notes_save(&w, app); }
            else if (ev.a == 1) { notes_new_file(&w, app); }
            else if (ev.a == 2) { (void)notes_load(&w, app, app->path); }
            else if (ev.a == 3) { break; }
            render_notes(&w, app, sans, mono);
            continue;
        }
        if (ev.type == WM_MSG_MOUSE) {
            int zone = -1;
            if (w.input.my < 38) {
                zone = 100 + (w.input.mx / 56);
            } else if (w.input.mx >= w.surf.width - 22) {
                zone = 200;
            }
            bool over_ed = (w.input.mx >= 8 + GUTTER_W + 2 && w.input.mx < w.surf.width - 22 &&
                            w.input.my >= 42 && w.input.my < w.surf.height - 30);
            (void)ui_win_set_cursor(&w, over_ed ? WM_CURSOR_IBEAM : WM_CURSOR_ARROW);
            bool wheel_moves = false;
            if (w.input.wheel_dz != 0) {
                int max_s = (app->sb.content_h > app->sb.view_h)
                                ? (app->sb.content_h - app->sb.view_h) : 0;
                int next_s = app->sb.scroll_y - (int)w.input.wheel_dz * 16;
                if (next_s < 0) { next_s = 0; }
                if (next_s > max_s) { next_s = max_s; }
                wheel_moves = (next_s != app->sb.scroll_y);
            }
            bool need = (w.input.buttons != w.input.prev_buttons) ||
                        wheel_moves ||
                        app->sb.dragging ||
                        (zone != last_zone);
            last_zone = zone;
            if (!need) { continue; }
        }
        render_notes(&w, app, sans, mono);
    }

    free(app->buf);
    free(app);
    ui_font_free(mono);
    ui_font_free(sans);
    ui_win_destroy(&w);
    return 0;
}
