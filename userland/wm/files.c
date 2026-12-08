/*
 * EagleOS v0.20.0-20.1 Files.app (/Applications/Files.app/files, /bin/files)
 * Interactive GUI File Manager:
 *   - Real per-mount Trash (/.Trash on RAMFS & /mnt/.Trash on ext2) with Restore!
 *   - Never permanently deletes on "Move to Trash"; protects critical system dirs
 *   - Automatic /mnt/Applications -> /Applications fallback for bare-metal USB boots
 *   - Full keyboard navigation (Up/Down/Enter/Backspace/PageUp/PageDown) + resize support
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

#define MAX_ENTRIES     128
#define ROW_H           24
#define RAMFS_TRASH_DIR "/.Trash"
#define MNT_TRASH_DIR   "/mnt/.Trash"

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

static bool is_trash_dir(const char *path)
{
    return strcmp(path, RAMFS_TRASH_DIR) == 0 || strcmp(path, MNT_TRASH_DIR) == 0;
}

static bool is_protected_path(const char *full)
{
    static const char *const prot[] = {
        "/bin", "/lib", "/dev", "/etc", "/usr", "/mnt", "/run",
        "/Applications", "/.Trash", "/mnt/.Trash", "/mnt/Applications", "/usb", "/usb2", "/esp"
    };
    for (size_t i = 0U; i < sizeof(prot) / sizeof(prot[0]); i++) {
        if (strcmp(full, prot[i]) == 0) { return true; }
    }
    return false;
}

static int count_visible_in_dir(const char *dir)
{
    DIR *d = opendir(dir);
    if (!d) { return 0; }
    int n = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') { continue; }
        n++;
    }
    closedir(d);
    return n;
}

static const char *resolve_apps_dir(void)
{
    if (count_visible_in_dir("/mnt/Applications") > 0) {
        return "/mnt/Applications";
    }
    if (access("/Applications", R_OK) == 0) {
        return "/Applications";
    }
    return "/mnt/Applications";
}

static const char *choose_trash_to_open(const char *cwd)
{
    int n_ram = count_visible_in_dir(RAMFS_TRASH_DIR);
    int n_mnt = count_visible_in_dir(MNT_TRASH_DIR);

    if (strncmp(cwd, "/mnt", 4) == 0) {
        if (n_mnt > 0 || n_ram == 0) {
            if (access("/mnt", W_OK) == 0) {
                (void)mkdir(MNT_TRASH_DIR, 0755);
                if (access(MNT_TRASH_DIR, R_OK) == 0) { return MNT_TRASH_DIR; }
            }
        }
    } else {
        if (n_ram == 0 && n_mnt > 0) {
            return MNT_TRASH_DIR;
        }
    }
    (void)mkdir(RAMFS_TRASH_DIR, 0755);
    return RAMFS_TRASH_DIR;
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

    if (is_trash_dir(app->cwd)) {
        char meta[340];
        snprintf(meta, sizeof(meta), "%.64s/.orig_%.63s", app->cwd, it->name);
        FILE *mfp = fopen(meta, "r");
        if (mfp) {
            char orig[200] = "";
            if (fgets(orig, (int)sizeof(orig), mfp) != NULL) {
                size_t l = strlen(orig);
                while (l > 0U && (orig[l - 1U] == '\n' || orig[l - 1U] == '\r')) { orig[--l] = '\0'; }
                snprintf(app->preview, sizeof(app->preview), "From: %.180s (click Restore)", orig);
                fclose(mfp);
                return;
            }
            fclose(mfp);
        }
        snprintf(app->preview, sizeof(app->preview), "In Trash — click Restore or Delete");
        return;
    }

    if (it->is_app) {
        snprintf(app->preview, sizeof(app->preview), "EagleOS .app bundle — press Enter or click Open");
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

    if (n >= 4U && raw[0] == 0x7F && raw[1] == 'E' && raw[2] == 'L' && raw[3] == 'F') {
        snprintf(app->preview, sizeof(app->preview), "ELF64 executable (%llu bytes) — press Enter to run",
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

static void ensure_selected_visible(struct files_app *app, int list_h)
{
    if (app->selected < 0 || list_h <= ROW_H) { return; }
    int item_top = app->selected * ROW_H;
    int item_bot = item_top + ROW_H + 6;
    if (item_top < app->sb.scroll_y) {
        app->sb.scroll_y = item_top;
    } else if (item_bot > app->sb.scroll_y + list_h - 6) {
        app->sb.scroll_y = item_bot - (list_h - 6);
    }
    if (app->sb.scroll_y < 0) { app->sb.scroll_y = 0; }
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
        /* Hide .Trash folders and Trash metadata sidecars (.orig_*) */
        if (strcmp(ent->d_name, ".Trash") == 0) { continue; }
        if (strncmp(ent->d_name, ".orig_", 6) == 0) { continue; }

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
    if (app->count > 0) {
        app->selected = 0;
        load_preview(app);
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

static void spawn_binary_arg(const char *exec_path, const char *arg1, int wm_sock, int wm_shm)
{
    pid_t pid = fork();
    if (pid == 0) {
        if (wm_sock > 2) { close(wm_sock); }
        if (wm_shm > 2)  { close(wm_shm); }
        char *argv[3] = { (char *)exec_path, (char *)arg1, NULL };
        execv(exec_path, argv);
        _exit(127);
    }
}

static const char *resolve_notes_bin(void)
{
    if (access("/mnt/Applications/Notes.app/notes", X_OK) == 0) {
        return "/mnt/Applications/Notes.app/notes";
    }
    if (access("/Applications/Notes.app/notes", X_OK) == 0) {
        return "/Applications/Notes.app/notes";
    }
    return "/bin/notes";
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
    if (!fp) { navigate_to(app, bundle_dir); return; }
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
    if (is_trash_dir(app->cwd)) {
        load_preview(app);
        return;
    }
    const struct fs_item *it = &app->items[app->selected];
    char full[300];
    join_path(full, sizeof(full), app->cwd, it->name);

    if (it->is_app) { launch_app_bundle(app, full, wm_sock, wm_shm); }
    else if (it->is_dir) { navigate_to(app, full); }
    else if (it->is_exec) {
        spawn_binary(full, wm_sock, wm_shm);
        snprintf(app->status, sizeof(app->status), "Launched %.64s", it->name);
    } else if ((ends_with(it->name, ".wav") || ends_with(it->name, ".WAV")) &&
               access("/bin/play", X_OK) == 0) {
        spawn_binary_arg("/bin/play", full, wm_sock, wm_shm);
        snprintf(app->status, sizeof(app->status), "Playing %.56s", it->name);
    } else {
        const char *notes_bin = resolve_notes_bin();
        if (access(notes_bin, X_OK) == 0) {
            spawn_binary_arg(notes_bin, full, wm_sock, wm_shm);
            snprintf(app->status, sizeof(app->status), "Opened %.48s in Notes", it->name);
        } else {
            load_preview(app);
        }
    }
}

static void move_to_trash(struct files_app *app)
{
    if (app->selected < 0 || app->selected >= app->count) { return; }
    const struct fs_item *it = &app->items[app->selected];
    char full[300];
    join_path(full, sizeof(full), app->cwd, it->name);

    if (is_protected_path(full)) {
        snprintf(app->status, sizeof(app->status), "Protected system folder: %.48s", it->name);
        app->preview[0] = '\0';
        return;
    }

    const char *tdir = (strncmp(full, "/mnt/", 5) == 0) ? MNT_TRASH_DIR : RAMFS_TRASH_DIR;
    (void)mkdir(tdir, 0755);

    char dst[320];
    snprintf(dst, sizeof(dst), "%.64s/%.63s", tdir, it->name);
    if (rename(full, dst) == 0) {
        char meta[340];
        snprintf(meta, sizeof(meta), "%.64s/.orig_%.63s", tdir, it->name);
        FILE *mfp = fopen(meta, "w");
        if (mfp) {
            fprintf(mfp, "%s\n", app->cwd);
            fclose(mfp);
        }
        char saved[64];
        snprintf(saved, sizeof(saved), "%.63s", it->name);
        refresh_dir(app);
        snprintf(app->status, sizeof(app->status), "Moved %.40s to %.24s", saved, tdir);
        app->preview[0] = '\0';
    } else {
        snprintf(app->status, sizeof(app->status), "Cannot move %.48s to Trash", it->name);
        app->preview[0] = '\0';
    }
}

static void restore_from_trash(struct files_app *app)
{
    if (!is_trash_dir(app->cwd) || app->selected < 0 || app->selected >= app->count) { return; }
    const struct fs_item *it = &app->items[app->selected];
    char src[320];
    join_path(src, sizeof(src), app->cwd, it->name);

    char orig_dir[256];
    snprintf(orig_dir, sizeof(orig_dir), "%s",
             (strcmp(app->cwd, MNT_TRASH_DIR) == 0) ? "/mnt" : "/");

    char meta[340];
    snprintf(meta, sizeof(meta), "%.64s/.orig_%.63s", app->cwd, it->name);
    FILE *mfp = fopen(meta, "r");
    if (mfp) {
        char line[256];
        if (fgets(line, (int)sizeof(line), mfp) != NULL) {
            size_t l = strlen(line);
            while (l > 0U && (line[l - 1U] == '\n' || line[l - 1U] == '\r')) { line[--l] = '\0'; }
            if (line[0] == '/') { snprintf(orig_dir, sizeof(orig_dir), "%.255s", line); }
        }
        fclose(mfp);
    }

    char dst[340];
    join_path(dst, sizeof(dst), orig_dir, it->name);
    if (rename(src, dst) == 0) {
        (void)unlink(meta);
        char saved[64];
        snprintf(saved, sizeof(saved), "%.63s", it->name);
        refresh_dir(app);
        snprintf(app->status, sizeof(app->status), "Restored %.32s -> %.32s", saved, orig_dir);
        app->preview[0] = '\0';
    } else {
        snprintf(app->status, sizeof(app->status), "Restore failed for %.48s", it->name);
        app->preview[0] = '\0';
    }
}

static void delete_from_trash(struct files_app *app)
{
    if (!is_trash_dir(app->cwd) || app->selected < 0 || app->selected >= app->count) { return; }
    const struct fs_item *it = &app->items[app->selected];
    char full[320];
    join_path(full, sizeof(full), app->cwd, it->name);
    char meta[340];
    snprintf(meta, sizeof(meta), "%.64s/.orig_%.63s", app->cwd, it->name);

    int rc = it->is_dir ? rmdir(full) : unlink(full);
    char saved[64];
    snprintf(saved, sizeof(saved), "%.63s", it->name);
    if (rc == 0) {
        (void)unlink(meta);
        refresh_dir(app);
        snprintf(app->status, sizeof(app->status), "Permanently deleted %.48s", saved);
    } else {
        snprintf(app->status, sizeof(app->status), "Cannot delete %.48s", saved);
    }
    app->preview[0] = '\0';
}

static void empty_trash(struct files_app *app)
{
    if (!is_trash_dir(app->cwd)) { return; }
    DIR *d = opendir(app->cwd);
    if (!d) { return; }
    char names[128][64];
    int n = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && n < 128) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) { continue; }
        snprintf(names[n++], 64U, "%.63s", ent->d_name);
    }
    closedir(d);

    int deleted = 0;
    for (int i = 0; i < n; i++) {
        char p[320];
        join_path(p, sizeof(p), app->cwd, names[i]);
        bool is_meta = (strncmp(names[i], ".orig_", 6) == 0);
        if (unlink(p) == 0 || rmdir(p) == 0) {
            if (!is_meta) { deleted++; }
        }
    }
    refresh_dir(app);
    snprintf(app->status, sizeof(app->status), "Emptied Trash (%d item(s))", deleted);
    app->preview[0] = '\0';
}

static void create_sample_note(struct files_app *app)
{
    char path[300];
    join_path(path, sizeof(path), app->cwd, "note.txt");
    FILE *fp = fopen(path, "w");
    if (fp) {
        fprintf(fp, "Created from EagleOS v0.20.0-20.1 Files.app!\n");
        fclose(fp);
        refresh_dir(app);
        snprintf(app->status, sizeof(app->status), "Created note.txt");
        app->preview[0] = '\0';
    } else {
        snprintf(app->status, sizeof(app->status), "Cannot create note.txt here");
        app->preview[0] = '\0';
    }
}

static void render_files(struct ui_window *w, struct files_app *app, ui_font_t *sans, ui_font_t *mono)
{
    ui_win_begin_frame(w);
    struct ui_surface *s = &w->surf;
    ui_fill_rect(s, 0, 0, s->width, s->height, UI_COL_BG);

    int list_x = 10, list_y = 70, list_w = s->width - 20;
    int ay = s->height - 38;
    int prev_y = ay - 32;
    int list_h = prev_y - list_y - 6;
    if (list_h < 60) { list_h = 60; }

    if (w->input.focused && w->input.key_pressed) {
        uint16_t sc = w->input.key_scancode;
        uint32_t cp = w->input.key_cp;
        if (sc == 0x148U) {
            if (app->count > 0) {
                app->selected = (app->selected > 0) ? (app->selected - 1) : 0;
                load_preview(app);
                ensure_selected_visible(app, list_h);
            }
        } else if (sc == 0x150U) {
            if (app->count > 0) {
                if (app->selected < 0) { app->selected = 0; }
                else if (app->selected + 1 < app->count) { app->selected++; }
                load_preview(app);
                ensure_selected_visible(app, list_h);
            }
        } else if (sc == 0x1CU || cp == '\n') {
            open_selected(app, w->sock_fd, w->shm_fd);
        } else if (sc == 0x0EU || cp == '\b') {
            navigate_up(app);
        }
    }

    int bx = 10, by = 8;
    if (ui_button(s, sans, &w->input, bx, by, 38, 26, "Up", UI_COL_ACCENT_LIGHT)) { navigate_up(app); }
    bx += 43;
    if (ui_button(s, sans, &w->input, bx, by, 30, 26, "/", UI_COL_ACCENT_LIGHT)) { navigate_to(app, "/"); }
    bx += 35;
    if (ui_button(s, sans, &w->input, bx, by, 48, 26, "/mnt", UI_COL_ACCENT_LIGHT)) { navigate_to(app, "/mnt"); }
    bx += 53;
    if (ui_button(s, sans, &w->input, bx, by, 48, 26, "/usb", UI_COL_SUCCESS)) { navigate_to(app, "/usb"); }
    bx += 53;
    if (ui_button(s, sans, &w->input, bx, by, 50, 26, "Apps", 0xA855F7U)) { navigate_to(app, resolve_apps_dir()); }
    bx += 55;
    if (ui_button(s, sans, &w->input, bx, by, 54, 26, "Trash", UI_COL_DANGER)) {
        navigate_to(app, choose_trash_to_open(app->cwd));
    }

    ui_fill_rounded_rect(s, 10, 40, s->width - 20, 24, 5, UI_COL_SURFACE);
    ui_draw_rounded_outline(s, 10, 40, s->width - 20, 24, 5, 0xFFFFFFU, 26U);
    ui_draw_text_clipped(s, mono, 18, 44, s->width - 36, app->cwd, UI_COL_ACCENT_LIGHT);

    int content_h = app->count * ROW_H + 8;
    ui_scrollbox_begin(s, &w->input, list_x, list_y, list_w, list_h, content_h, &app->sb);

    bool lclick = ((w->input.buttons & EAGLEOS_MOUSE_BTN_LEFT) != 0U) &&
                  ((w->input.prev_buttons & EAGLEOS_MOUSE_BTN_LEFT) == 0U);
    bool in_list = !app->sb.dragging &&
                   (w->input.mx >= list_x + 2 && w->input.mx < list_x + list_w - 14 &&
                    w->input.my >= list_y + 2 && w->input.my < list_y + list_h - 2);

    for (int i = 0; i < app->count; i++) {
        int ry = list_y + 4 + i * ROW_H - app->sb.scroll_y;
        if (ry + ROW_H < list_y || ry > list_y + list_h) { continue; }

        bool hover = in_list && (w->input.my >= ry && w->input.my < ry + ROW_H);
        if (lclick && hover) {
            if (app->selected == i) {
                open_selected(app, w->sock_fd, w->shm_fd);
                break;
            }
            app->selected = i;
            load_preview(app);
        }

        if (i == app->selected) {
            ui_fill_rounded_rect(s, list_x + 4, ry, list_w - 18, ROW_H - 1, 4, UI_COL_ACCENT);
        } else if (hover) {
            ui_fill_rounded_rect(s, list_x + 4, ry, list_w - 18, ROW_H - 1, 4, UI_COL_SURFACE);
        }

        const struct fs_item *it = &app->items[i];
        const char *tag = it->is_app ? "[APP]" : (it->is_dir ? "[DIR]" : (it->is_exec ? "[BIN]" : "     "));
        uint32_t tag_col = (i == app->selected) ? 0xFFFFFFU
                                                : (it->is_app ? 0xC084FCU : (it->is_dir ? UI_COL_WARN : (it->is_exec ? UI_COL_SUCCESS : UI_COL_MUTED)));
        ui_draw_text(s, mono, list_x + 10, ry + 4, tag, tag_col);
        ui_draw_text_clipped(s, sans, list_x + 58, ry + 4, list_w - 144, it->name,
                             (i == app->selected) ? 0xFFFFFFU : UI_COL_TEXT_DIM);

        if (!it->is_dir) {
            char sz[24];
            if (it->size >= 1024ULL) {
                snprintf(sz, sizeof(sz), "%llu KB", (unsigned long long)(it->size / 1024ULL));
            } else {
                snprintf(sz, sizeof(sz), "%llu B", (unsigned long long)it->size);
            }
            int sw = ui_text_width(mono, sz);
            ui_draw_text(s, mono, list_x + list_w - 20 - sw, ry + 4, sz,
                         (i == app->selected) ? 0xE2E8F0U : UI_COL_MUTED);
        }
    }
    ui_scrollbox_end(s, &app->sb);

    ui_fill_rounded_rect(s, 10, prev_y, s->width - 20, 26, 5, UI_COL_CARD);
    ui_draw_rounded_outline(s, 10, prev_y, s->width - 20, 26, 5, 0xFFFFFFU, 24U);
    const char *info_line = (app->preview[0] != '\0') ? app->preview : app->status;
    ui_draw_text_clipped(s, mono, 16, prev_y + 5, s->width - 32, info_line, UI_COL_TEXT_DIM);

    if (is_trash_dir(app->cwd)) {
        if (ui_button(s, sans, &w->input, 10, ay, 86, 28, "Restore", UI_COL_SUCCESS)) {
            restore_from_trash(app);
        }
        if (ui_button(s, sans, &w->input, 104, ay, 92, 28, "Delete", UI_COL_DANGER)) {
            delete_from_trash(app);
        }
        if (ui_button(s, sans, &w->input, 204, ay, 118, 28, "Empty Trash", UI_COL_WARN)) {
            empty_trash(app);
        }
    } else {
        if (ui_button(s, sans, &w->input, 10, ay, 82, 28, "Open", UI_COL_ACCENT_LIGHT)) {
            open_selected(app, w->sock_fd, w->shm_fd);
        }
        if (ui_button(s, sans, &w->input, 98, ay, 114, 28, "Move to Trash", UI_COL_DANGER)) {
            move_to_trash(app);
        }
        if (ui_button(s, sans, &w->input, 218, ay, 114, 28, "+ New Note", UI_COL_SUCCESS)) {
            create_sample_note(app);
        }
        bool on_usb = (strncmp(app->cwd, "/usb", 4) == 0 || strncmp(app->cwd, "/esp", 4) == 0);
        if (on_usb && s->width >= 416) {
            if (ui_button(s, sans, &w->input, 338, ay, 68, 28, "Eject", UI_COL_WARN)) {
                const char *mp = (strncmp(app->cwd, "/usb3", 5) == 0) ? "/usb3"
                                 : (strncmp(app->cwd, "/usb2", 5) == 0) ? "/usb2"
                                 : (strncmp(app->cwd, "/esp", 4) == 0) ? "/esp" : "/usb";
                if (ui_umount_path(mp, true) == 0) {
                    navigate_to(app, "/");
                    snprintf(app->status, sizeof(app->status), "Safely ejected %s", mp);
                    app->preview[0] = '\0';
                } else {
                    snprintf(app->status, sizeof(app->status), "Cannot eject %s", mp);
                    app->preview[0] = '\0';
                }
            }
        }
    }

    ui_win_end_frame(w);
}

int main(int argc, char **argv)
{
    struct ui_window w;
    if (!ui_win_create(&w, "Files", 424, 296, 360, 46)) {
        fprintf(stderr, "files: cannot connect to %s (start eagledm first)\n", EAGLE_WM_SOCK_PATH);
        return 1;
    }
    (void)ui_win_set_menu(&w, "Refresh|New Note|Trash|Quit");

    ui_font_t *sans = ui_font_load(UI_FONT_SANS_PATH, 14);
    ui_font_t *mono = ui_font_load(UI_FONT_MONO_PATH, 12);

    struct files_app *app = (struct files_app *)calloc(1U, sizeof(*app));
    if (!app) { ui_font_free(mono); ui_font_free(sans); ui_win_destroy(&w); return 1; }

    /* Default to /mnt if populated (persistent ext2), otherwise / (live USB RAMFS) */
    const char *start_dir = (argc >= 2 && argv[1][0] == '/') ? argv[1]
                            : ((count_visible_in_dir("/mnt") > 0) ? "/mnt" : "/");
    navigate_to(app, start_dir);
    render_files(&w, app, sans, mono);

    int last_hover_zone = -1;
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
            else if (ev.a == 2) { navigate_to(app, choose_trash_to_open(app->cwd)); }
            else if (ev.a == 3) { break; }
            render_files(&w, app, sans, mono);
            continue;
        }
        if (ev.type == WM_MSG_MOUSE) {
            int zone = -1;
            if (w.input.my < 38) {
                zone = 1000 + (w.input.mx / 48);
            } else if (w.input.my >= w.surf.height - 42) {
                zone = 2000 + (w.input.mx / 96);
            } else if (w.input.mx >= w.surf.width - 26) {
                zone = 3000;
            } else if (w.input.my >= 70 && w.input.my < w.surf.height - 74) {
                zone = (w.input.my - 74 + app->sb.scroll_y) / ROW_H;
            }
            bool need = (w.input.buttons != w.input.prev_buttons) ||
                        (w.input.wheel_dz != 0) ||
                        app->sb.dragging ||
                        (zone != last_hover_zone);
            last_hover_zone = zone;
            if (!need) { continue; }
        }
        render_files(&w, app, sans, mono);
    }

    free(app);
    ui_font_free(mono);
    ui_font_free(sans);
    ui_win_destroy(&w);
    return 0;
}
