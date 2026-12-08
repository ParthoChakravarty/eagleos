/*
 * EagleOS v0.11.0 Files.app (/mnt/Applications/Files.app/files, /bin/files)
 * Interactive GUI File Manager built with /lib/libeagleui.so:
 *   - Quick navigation buttons (Up, /, /mnt, Apps, Trash) + path bar
 *   - Sorted scrollable directory listing (dirs & .app bundles first, then files)
 *   - Live text preview pane + Open/Launch (.app bundles & executables)
 *   - Move to Trash (/mnt/.Trash) & Empty Trash support
 */
#include <eagleos/ui.h>

#include <dirent.h>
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

#define MAX_ENTRIES 128
#define ROW_H       24
#define TRASH_DIR   "/mnt/.Trash"

struct fs_item {
    char name[64];
    bool is_dir;
    bool is_app;
    bool is_exec;
    uint64_t size;
};

struct files_app {
    char cwd[256];
    struct fs_item items[MAX_ENTRIES];
    int count;
    int selected;
    char status[96];
    char preview[256];
    struct ui_scrollbox_state sb;
};

static bool ends_with(const char *s, const char *suf)
{
    size_t sl = strlen(s), fl = strlen(suf);
    return (sl >= fl && strcmp(s + sl - fl, suf) == 0);
}

static void join_path(char *out, size_t cap, const char *dir, const char *name)
{
    if (strcmp(dir, "/") == 0) {
        snprintf(out, cap, "/%.120s", name);
    } else {
        snprintf(out, cap, "%.180s/%.63s", dir, name);
    }
}

static int cmp_items(const void *a, const void *b)
{
    const struct fs_item *ia = (const struct fs_item *)a;
    const struct fs_item *ib = (const struct fs_item *)b;
    if (ia->is_dir != ib->is_dir) { return ia->is_dir ? -1 : 1; }
    return strcmp(ia->name, ib->name);
}

static void load_preview(struct files_app *app)
{
    app->preview[0] = '\0';
    if (app->selected < 0 || app->selected >= app->count) { return; }
    const struct fs_item *it = &app->items[app->selected];

    char full[300];
    join_path(full, sizeof(full), app->cwd, it->name);

    if (it->is_app) {
        snprintf(app->preview, sizeof(app->preview), "EagleOS .app bundle — click Open to launch");
        return;
    }
    if (it->is_dir) {
        snprintf(app->preview, sizeof(app->preview), "Directory: %.200s", full);
        return;
    }

    FILE *fp = fopen(full, "rb");
    if (!fp) {
        snprintf(app->preview, sizeof(app->preview), "(unreadable)");
        return;
    }
    char raw[180];
    size_t n = fread(raw, 1U, sizeof(raw) - 1U, fp);
    fclose(fp);
    raw[n] = '\0';

    /* Detect ELF binary vs printable text */
    if (n >= 4U && raw[0] == 0x7F && raw[1] == 'E' && raw[2] == 'L' && raw[3] == 'F') {
        snprintf(app->preview, sizeof(app->preview), "ELF64 executable (%llu bytes) — click Open to run",
                 (unsigned long long)it->size);
        return;
    }

    size_t o = 0U;
    for (size_t i = 0U; i < n && o + 1U < sizeof(app->preview); i++) {
        uint8_t c = (uint8_t)raw[i];
        if (c == '\n' || c == '\r' || c == '\t') { app->preview[o++] = ' '; }
        else if (c >= 0x20U && c <= 0x7EU) { app->preview[o++] = (char)c; }
    }
    app->preview[o] = '\0';
    if (o == 0U) { snprintf(app->preview, sizeof(app->preview), "(empty file)"); }
}

static void refresh_dir(struct files_app *app)
{
    app->count = 0;
    app->selected = -1;
    app->sb.scroll_y = 0;
    app->preview[0] = '\0';

    DIR *d = opendir(app->cwd);
    if (!d) {
        snprintf(app->status, sizeof(app->status), "Cannot open %.64s", app->cwd);
        return;
    }

    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && app->count < MAX_ENTRIES) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) { continue; }
        /* Hide .Trash when browsing /mnt root unless inside Trash */
        if (strcmp(app->cwd, "/mnt") == 0 && strcmp(ent->d_name, ".Trash") == 0) { continue; }

        char full[300];
        join_path(full, sizeof(full), app->cwd, ent->d_name);
        struct stat st;
        memset(&st, 0, sizeof(st));
        if (stat(full, &st) != 0) { continue; }

        struct fs_item *it = &app->items[app->count++];
        snprintf(it->name, sizeof(it->name), "%.63s", ent->d_name);
        it->is_dir = S_ISDIR(st.st_mode);
        it->is_app = it->is_dir && ends_with(ent->d_name, ".app");
        it->is_exec = !it->is_dir && ((st.st_mode & 0111U) != 0U);
        it->size = (uint64_t)st.st_size;
    }
    closedir(d);

    if (app->count > 1) {
        qsort(app->items, (size_t)app->count, sizeof(struct fs_item), cmp_items);
    }
    snprintf(app->status, sizeof(app->status), "%d item(s) in %.64s", app->count, app->cwd);
}

static void navigate_to(struct files_app *app, const char *path)
{
    snprintf(app->cwd, sizeof(app->cwd), "%.255s", path);
    refresh_dir(app);
}

static void navigate_up(struct files_app *app)
{
    if (strcmp(app->cwd, "/") == 0) { return; }
    char *slash = strrchr(app->cwd, '/');
    if (!slash || slash == app->cwd) {
        snprintf(app->cwd, sizeof(app->cwd), "/");
    } else {
        *slash = '\0';
    }
    refresh_dir(app);
}

static void spawn_binary(const char *exec_path, int wm_sock, int wm_shm)
{
    pid_t pid = fork();
    if (pid == 0) {
        if (wm_sock > 2) { close(wm_sock); }
        if (wm_shm > 2)  { close(wm_shm); }
        char *argv[2] = { (char *)exec_path, NULL };
        execv(exec_path, argv);
        _exit(127);
    }
}

static void launch_app_bundle(struct files_app *app, const char *bundle_dir, int wm_sock, int wm_shm)
{
    char pinfo[320];
    snprintf(pinfo, sizeof(pinfo), "%.240s/PKGINFO", bundle_dir);
    FILE *fp = fopen(pinfo, "r");
    if (!fp) {
        navigate_to(app, bundle_dir);
        return;
    }
    char bin[64] = "";
    char line[160];
    while (fgets(line, sizeof(line), fp) != NULL) {
        if (strncmp(line, "binary", 6) == 0) {
            char *q1 = strchr(line, '"');
            char *q2 = q1 ? strchr(q1 + 1, '"') : NULL;
            if (q1 && q2) {
                size_t l = (size_t)(q2 - q1 - 1);
                if (l >= sizeof(bin)) { l = sizeof(bin) - 1U; }
                memcpy(bin, q1 + 1, l);
                bin[l] = '\0';
            }
        }
    }
    fclose(fp);

    if (bin[0] != '\0') {
        char exec_path[320];
        snprintf(exec_path, sizeof(exec_path), "%.240s/%.63s", bundle_dir, bin);
        if (access(exec_path, X_OK) == 0) {
            spawn_binary(exec_path, wm_sock, wm_shm);
            snprintf(app->status, sizeof(app->status), "Launched %.64s", bin);
            return;
        }
    }
    navigate_to(app, bundle_dir);
}

static void open_selected(struct files_app *app, int wm_sock, int wm_shm)
{
    if (app->selected < 0 || app->selected >= app->count) { return; }
    const struct fs_item *it = &app->items[app->selected];
    char full[300];
    join_path(full, sizeof(full), app->cwd, it->name);

    if (it->is_app) {
        launch_app_bundle(app, full, wm_sock, wm_shm);
    } else if (it->is_dir) {
        navigate_to(app, full);
    } else if (it->is_exec) {
        spawn_binary(full, wm_sock, wm_shm);
        snprintf(app->status, sizeof(app->status), "Launched %.64s", it->name);
    } else {
        load_preview(app);
    }
}

static void trash_selected(struct files_app *app)
{
    if (app->selected < 0 || app->selected >= app->count) { return; }
    const struct fs_item *it = &app->items[app->selected];
    char full[300];
    join_path(full, sizeof(full), app->cwd, it->name);

    /* If already in /mnt/.Trash, delete permanently */
    if (strcmp(app->cwd, TRASH_DIR) == 0) {
        int rc = it->is_dir ? rmdir(full) : unlink(full);
        snprintf(app->status, sizeof(app->status),
                 rc == 0 ? "Deleted %.48s" : "Cannot delete %.48s", it->name);
        refresh_dir(app);
        return;
    }

    /* On /mnt, move into /mnt/.Trash via rename() */
    if (strncmp(full, "/mnt/", 5) == 0) {
        (void)mkdir(TRASH_DIR, 0755);
        char dst[320];
        snprintf(dst, sizeof(dst), "%s/%.63s", TRASH_DIR, it->name);
        if (rename(full, dst) == 0) {
            snprintf(app->status, sizeof(app->status), "Moved %.48s to Trash", it->name);
            refresh_dir(app);
            return;
        }
    }

    /* Fallback on RAMFS: unlink regular files */
    if (!it->is_dir && unlink(full) == 0) {
        snprintf(app->status, sizeof(app->status), "Removed %.48s", it->name);
        refresh_dir(app);
    } else {
        snprintf(app->status, sizeof(app->status), "Trash failed for %.48s", it->name);
    }
}

static void empty_trash(struct files_app *app)
{
    DIR *d = opendir(TRASH_DIR);
    if (!d) { return; }
    char names[64][64];
    int n = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && n < 64) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) { continue; }
        snprintf(names[n++], 64U, "%.63s", ent->d_name);
    }
    closedir(d);

    int deleted = 0;
    for (int i = 0; i < n; i++) {
        char p[320];
        snprintf(p, sizeof(p), "%s/%.63s", TRASH_DIR, names[i]);
        if (unlink(p) == 0 || rmdir(p) == 0) { deleted++; }
    }
    snprintf(app->status, sizeof(app->status), "Emptied Trash (%d item(s))", deleted);
    refresh_dir(app);
}

static void create_sample_note(struct files_app *app)
{
    char path[300];
    join_path(path, sizeof(path), app->cwd, "note.txt");
    FILE *fp = fopen(path, "w");
    if (fp) {
        fprintf(fp, "Created from EagleOS v0.11.0 Files.app!\n");
        fclose(fp);
        refresh_dir(app);
        snprintf(app->status, sizeof(app->status), "Created note.txt");
    } else {
        snprintf(app->status, sizeof(app->status), "Cannot create note.txt here");
    }
}

static void render_files(struct ui_window *w, struct files_app *app, ui_font_t *sans, ui_font_t *mono)
{
    ui_win_begin_frame(w);
    struct ui_surface *s = &w->surf;
    ui_fill_rect(s, 0, 0, s->width, s->height, UI_COL_BG);

    /* Top navigation buttons */
    int bx = 10, by = 8;
    if (ui_button(s, sans, &w->input, bx, by, 44, 26, "Up", UI_COL_ACCENT_LIGHT)) {
        navigate_up(app);
    }
    bx += 50;
    if (ui_button(s, sans, &w->input, bx, by, 40, 26, "/", UI_COL_ACCENT_LIGHT)) {
        navigate_to(app, "/");
    }
    bx += 46;
    if (ui_button(s, sans, &w->input, bx, by, 54, 26, "/mnt", UI_COL_ACCENT_LIGHT)) {
        navigate_to(app, "/mnt");
    }
    bx += 60;
    if (ui_button(s, sans, &w->input, bx, by, 56, 26, "Apps", 0xA855F7U)) {
        navigate_to(app, "/mnt/Applications");
    }
    bx += 62;
    if (ui_button(s, sans, &w->input, bx, by, 60, 26, "Trash", UI_COL_DANGER)) {
        (void)mkdir(TRASH_DIR, 0755);
        navigate_to(app, TRASH_DIR);
    }

    /* Path bar */
    ui_fill_rounded_rect(s, 10, 40, s->width - 20, 24, 4, UI_COL_SURFACE);
    ui_draw_outline(s, 10, 40, s->width - 20, 24, UI_COL_BORDER);
    ui_draw_text_clipped(s, mono, 18, 44, s->width - 36, app->cwd, UI_COL_ACCENT_LIGHT);

    /* Scrollable directory list */
    int list_x = 10, list_y = 70, list_w = s->width - 20, list_h = 136;
    int content_h = app->count * ROW_H + 8;
    ui_scrollbox_begin(s, &w->input, list_x, list_y, list_w, list_h, content_h, &app->sb);

    bool lclick = ((w->input.buttons & EAGLEOS_MOUSE_BTN_LEFT) != 0U) &&
                  ((w->input.prev_buttons & EAGLEOS_MOUSE_BTN_LEFT) == 0U);
    bool in_list = (w->input.mx >= list_x + 2 && w->input.mx < list_x + list_w - 10 &&
                    w->input.my >= list_y + 2 && w->input.my < list_y + list_h - 2);

    for (int i = 0; i < app->count; i++) {
        int ry = list_y + 4 + i * ROW_H - app->sb.scroll_y;
        if (ry + ROW_H < list_y || ry > list_y + list_h) { continue; }

        bool hover = in_list && (w->input.my >= ry && w->input.my < ry + ROW_H);
        if (lclick && hover) {
            if (app->selected == i) {
                /* Second click on same selected item opens/launches it */
                open_selected(app, w->sock_fd, w->shm_fd);
                break;
            }
            app->selected = i;
            load_preview(app);
        }

        if (i == app->selected) {
            ui_fill_rect(s, list_x + 3, ry, list_w - 14, ROW_H - 1, 0x1E3A5FU);
        } else if (hover) {
            ui_fill_rect(s, list_x + 3, ry, list_w - 14, ROW_H - 1, UI_COL_SURFACE);
        }

        const struct fs_item *it = &app->items[i];
        const char *tag = it->is_app ? "[APP]" : (it->is_dir ? "[DIR]" : (it->is_exec ? "[BIN]" : "     "));
        uint32_t tag_col = it->is_app ? 0xC084FCU : (it->is_dir ? UI_COL_WARN : (it->is_exec ? UI_COL_SUCCESS : UI_COL_MUTED));
        ui_draw_text(s, mono, list_x + 8, ry + 4, tag, tag_col);
        ui_draw_text_clipped(s, sans, list_x + 56, ry + 4, list_w - 140, it->name,
                             (i == app->selected) ? UI_COL_TEXT : UI_COL_TEXT_DIM);

        if (!it->is_dir) {
            char sz[24];
            if (it->size >= 1024ULL) {
                snprintf(sz, sizeof(sz), "%llu KB", (unsigned long long)(it->size / 1024ULL));
            } else {
                snprintf(sz, sizeof(sz), "%llu B", (unsigned long long)it->size);
            }
            int sw = ui_text_width(mono, sz);
            ui_draw_text(s, mono, list_x + list_w - 16 - sw, ry + 4, sz, UI_COL_MUTED);
        }
    }
    ui_scrollbox_end(s, &app->sb);

    /* Preview & status strip */
    ui_fill_rect(s, 10, 212, s->width - 20, 26, UI_COL_CARD);
    ui_draw_outline(s, 10, 212, s->width - 20, 26, UI_COL_BORDER);
    const char *info_line = (app->preview[0] != '\0') ? app->preview : app->status;
    ui_draw_text_clipped(s, mono, 16, 217, s->width - 32, info_line, UI_COL_TEXT_DIM);

    /* Bottom action buttons */
    int ay = 244;
    if (ui_button(s, sans, &w->input, 10, ay, 86, 28, "Open", UI_COL_ACCENT_LIGHT)) {
        open_selected(app, w->sock_fd, w->shm_fd);
    }
    if (ui_button(s, sans, &w->input, 104, ay, 114, 28, "Move to Trash", UI_COL_DANGER)) {
        trash_selected(app);
    }
    if (strcmp(app->cwd, TRASH_DIR) == 0) {
        if (ui_button(s, sans, &w->input, 226, ay, 118, 28, "Empty Trash", UI_COL_WARN)) {
            empty_trash(app);
        }
    } else {
        if (ui_button(s, sans, &w->input, 226, ay, 118, 28, "+ New Note", UI_COL_SUCCESS)) {
            create_sample_note(app);
        }
    }

    ui_win_end_frame(w);
}

int main(int argc, char **argv)
{
    struct ui_window w;
    if (!ui_win_create(&w, "Files", 354, 282, 434, 46)) {
        fprintf(stderr, "files: cannot connect to %s (start eagledm first)\n", EAGLE_WM_SOCK_PATH);
        return 1;
    }
    (void)ui_win_set_menu(&w, "Refresh|New Note|Trash|Quit");

    ui_font_t *sans = ui_font_load(UI_FONT_SANS_PATH, 14);
    ui_font_t *mono = ui_font_load(UI_FONT_MONO_PATH, 12);

    struct files_app *app = (struct files_app *)calloc(1U, sizeof(*app));
    if (!app) { ui_font_free(mono); ui_font_free(sans); ui_win_destroy(&w); return 1; }

    const char *start_dir = (argc >= 2 && argv[1][0] == '/') ? argv[1]
                            : ((access("/mnt", R_OK) == 0) ? "/mnt" : "/");
    navigate_to(app, start_dir);
    render_files(&w, app, sans, mono);

    struct eagle_wm_msg ev;
    for (;;) {
        while (waitpid(-1, NULL, WNOHANG) > 0) {}
        int rc = ui_win_poll(&w, &ev, 250);
        if (rc < 0) { break; }
        if (rc == 0) { continue; }
        if (ev.type == WM_MSG_CLOSE_REQ) { break; }
        if (ev.type == WM_MSG_MENU_ACT) {
            if (ev.a == 0) { refresh_dir(app); }
            else if (ev.a == 1) { create_sample_note(app); }
            else if (ev.a == 2) { (void)mkdir(TRASH_DIR, 0755); navigate_to(app, TRASH_DIR); }
            else if (ev.a == 3) { break; }
        }
        render_files(&w, app, sans, mono);
    }

    free(app);
    ui_font_free(mono);
    ui_font_free(sans);
    ui_win_destroy(&w);
    return 0;
}
