/*
 * EagleOS v0.15.0 Settings.app (/Applications/Settings.app/settings, /bin/settings)
 * Live System Preferences:
 *   - Wallpaper Theme (4 procedural mesh themes applied live via WM_MSG_SET_CONFIG)
 *   - Dock Mode (Ubuntu-style Intellihide vs Always Visible, applied live)
 *   - Precision Touchpad (Pointer Speed, Tap-to-Click, Double-Tap Drag, Natural Scroll
 *     applied live to kernel/drivers/touchpad.c via ioctl(/dev/input/mouse0))
 *   - Persistent Save to /mnt/etc/desktop.conf (fallback /etc/desktop.conf)
 */
#include <eagleos/syscall.h>
#include <eagleos/ui.h>

#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

struct settings_state {
    int wallpaper_theme;
    int dock_intellihide;
    struct eagleos_touchpad_cfg tp;
    char status[96];
};

static void apply_touchpad_cfg(const struct eagleos_touchpad_cfg *cfg)
{
    int fd = open("/dev/input/mouse0", O_RDONLY | O_NONBLOCK);
    if (fd >= 0) {
        (void)ioctl(fd, EAGLEOS_TP_SET_CFG, cfg);
        close(fd);
    }
}

static void load_settings(struct settings_state *st)
{
    st->wallpaper_theme = 0;
    st->dock_intellihide = 1;
    st->tp.speed_level = 1U;
    st->tp.tap_to_click = 1U;
    st->tp.double_tap_drag = 1U;
    st->tp.natural_scroll = 0U;

    int fd = open("/dev/input/mouse0", O_RDONLY | O_NONBLOCK);
    if (fd >= 0) {
        (void)ioctl(fd, EAGLEOS_TP_GET_CFG, &st->tp);
        close(fd);
    }

    FILE *fp = fopen("/mnt/etc/desktop.conf", "r");
    if (!fp) { fp = fopen("/etc/desktop.conf", "r"); }
    if (fp) {
        char line[128];
        while (fgets(line, (int)sizeof(line), fp) != NULL) {
            int v = 0;
            if (sscanf(line, "wallpaper_theme=%d", &v) == 1 && v >= 0 && v <= 3) {
                st->wallpaper_theme = v;
            } else if (sscanf(line, "dock_intellihide=%d", &v) == 1) {
                st->dock_intellihide = (v != 0) ? 1 : 0;
            }
        }
        fclose(fp);
    }
    snprintf(st->status, sizeof(st->status), "Changes apply live; click Save to persist across reboots.");
}

static void save_settings(struct settings_state *st)
{
    const char *path = "/etc/desktop.conf";
    if (access("/mnt", W_OK) == 0) {
        (void)mkdir("/mnt/etc", 0755);
        path = "/mnt/etc/desktop.conf";
    }
    FILE *fp = fopen(path, "w");
    if (!fp) {
        snprintf(st->status, sizeof(st->status), "Failed to write %s", path);
        return;
    }
    fprintf(fp, "wallpaper_theme=%d\n", st->wallpaper_theme);
    fprintf(fp, "dock_intellihide=%d\n", st->dock_intellihide);
    fprintf(fp, "tp_speed=%u\n", (unsigned)st->tp.speed_level);
    fprintf(fp, "tp_tap=%u\n", (unsigned)st->tp.tap_to_click);
    fprintf(fp, "tp_drag=%u\n", (unsigned)st->tp.double_tap_drag);
    fprintf(fp, "tp_natural_scroll=%u\n", (unsigned)st->tp.natural_scroll);
    fclose(fp);
    snprintf(st->status, sizeof(st->status), "Saved preferences to %s", path);
}

static void render_settings(struct ui_window *w, struct settings_state *st,
                            ui_font_t *sans, ui_font_t *mono)
{
    ui_win_begin_frame(w);
    struct ui_surface *s = &w->surf;
    ui_fill_rect(s, 0, 0, s->width, s->height, UI_COL_BG);

    bool changed_dm = false;
    bool changed_tp = false;

    int cw = s->width - 20;
    ui_card(s, sans, 10, 10, cw, 78, "Wallpaper Theme");
    static const char *const themes[4] = { "Sequoia", "Ocean", "Aurora", "Obsidian" };
    static const uint32_t tcols[4] = { 0x8B5CF6U, 0x0EA5E9U, 0x10B981U, 0x64748BU };
    int bw = (cw - 36) / 4;
    if (bw < 64) { bw = 64; }
    for (int i = 0; i < 4; i++) {
        int bx = 18 + i * (bw + 6);
        uint32_t col = (st->wallpaper_theme == i) ? tcols[i] : UI_COL_SURFACE;
        if (ui_button(s, sans, &w->input, bx, 46, bw, 30, themes[i], col)) {
            st->wallpaper_theme = i;
            changed_dm = true;
            snprintf(st->status, sizeof(st->status), "Applied wallpaper: %s", themes[i]);
        }
        if (st->wallpaper_theme == i) {
            ui_draw_rounded_outline(s, bx, 46, bw, 30, 6, tcols[i], 240U);
        }
    }

    ui_card(s, sans, 10, 96, cw, 76, "Dock Behavior");
    int dw = (cw - 24) / 2;
    if (ui_button(s, sans, &w->input, 18, 132, dw, 30, "Ubuntu Intellihide",
                  st->dock_intellihide ? UI_COL_ACCENT_LIGHT : UI_COL_SURFACE)) {
        st->dock_intellihide = 1;
        changed_dm = true;
        snprintf(st->status, sizeof(st->status), "Dock: Auto-hide when windows maximize or overlap");
    }
    if (st->dock_intellihide) {
        ui_draw_rounded_outline(s, 18, 132, dw, 30, 6, UI_COL_ACCENT_LIGHT, 230U);
    }
    if (ui_button(s, sans, &w->input, 26 + dw, 132, dw, 30, "Always Visible",
                  !st->dock_intellihide ? UI_COL_ACCENT_LIGHT : UI_COL_SURFACE)) {
        st->dock_intellihide = 0;
        changed_dm = true;
        snprintf(st->status, sizeof(st->status), "Dock: Always visible");
    }
    if (!st->dock_intellihide) {
        ui_draw_rounded_outline(s, 26 + dw, 132, dw, 30, 6, UI_COL_ACCENT_LIGHT, 230U);
    }

    ui_card(s, sans, 10, 180, cw, 118, "Precision Touchpad (I2C-HID)");
    ui_draw_text(s, sans, 20, 217, "Speed:", UI_COL_TEXT_DIM);
    static const char *const speeds[3] = { "Slow", "Normal", "Fast" };
    int sw = (cw - 102) / 3;
    if (sw < 60) { sw = 60; }
    for (int i = 0; i < 3; i++) {
        int sx = 82 + i * (sw + 6);
        bool active = (st->tp.speed_level == (uint8_t)i);
        if (ui_button(s, sans, &w->input, sx, 212, sw, 28, speeds[i],
                      active ? UI_COL_SUCCESS : UI_COL_SURFACE)) {
            st->tp.speed_level = (uint8_t)i;
            changed_tp = true;
            snprintf(st->status, sizeof(st->status), "Touchpad speed: %s", speeds[i]);
        }
        if (active) { ui_draw_rounded_outline(s, sx, 212, sw, 28, 6, UI_COL_SUCCESS, 230U); }
    }

    int tw = (cw - 28) / 3;
    if (ui_button(s, sans, &w->input, 18, 254, tw, 30,
                  st->tp.tap_to_click ? "Tap Click: ON" : "Tap Click: OFF",
                  st->tp.tap_to_click ? UI_COL_SUCCESS : UI_COL_SURFACE)) {
        st->tp.tap_to_click ^= 1U;
        changed_tp = true;
        snprintf(st->status, sizeof(st->status), "Tap-to-Click %s", st->tp.tap_to_click ? "ON" : "OFF");
    }
    if (ui_button(s, sans, &w->input, 24 + tw, 254, tw, 30,
                  st->tp.double_tap_drag ? "Tap Drag: ON" : "Tap Drag: OFF",
                  st->tp.double_tap_drag ? UI_COL_SUCCESS : UI_COL_SURFACE)) {
        st->tp.double_tap_drag ^= 1U;
        changed_tp = true;
        snprintf(st->status, sizeof(st->status), "Double-Tap Drag %s", st->tp.double_tap_drag ? "ON" : "OFF");
    }
    if (ui_button(s, sans, &w->input, 30 + tw * 2, 254, tw, 30,
                  st->tp.natural_scroll ? "Natural: ON" : "Natural: OFF",
                  st->tp.natural_scroll ? UI_COL_WARN : UI_COL_SURFACE)) {
        st->tp.natural_scroll ^= 1U;
        changed_tp = true;
        snprintf(st->status, sizeof(st->status), "Natural Scroll %s", st->tp.natural_scroll ? "ON" : "OFF");
    }

    if (changed_dm) {
        (void)ui_win_set_desktop_config(w, st->wallpaper_theme, st->dock_intellihide);
    }
    if (changed_tp) {
        apply_touchpad_cfg(&st->tp);
    }

    int fy = s->height - 40;
    if (ui_button(s, sans, &w->input, 10, fy, 118, 30, "Save Settings", UI_COL_ACCENT_LIGHT)) {
        (void)ui_win_set_desktop_config(w, st->wallpaper_theme, st->dock_intellihide);
        apply_touchpad_cfg(&st->tp);
        save_settings(st);
    }
    ui_draw_text_clipped(s, mono, 138, fy + 8, s->width - 148, st->status, UI_COL_TEXT_DIM);

    ui_win_end_frame(w);
}

int main(void)
{
    struct ui_window w;
    if (!ui_win_create(&w, "Settings", 420, 354, 180, 74)) {
        fprintf(stderr, "settings: cannot connect to %s (start eagledm first)\n", EAGLE_WM_SOCK_PATH);
        return 1;
    }
    (void)ui_win_set_menu(&w, "Save|Defaults|Quit");

    ui_font_t *sans = ui_font_load(UI_FONT_SANS_PATH, 13);
    ui_font_t *mono = ui_font_load(UI_FONT_MONO_PATH, 12);

    struct settings_state st;
    load_settings(&st);
    render_settings(&w, &st, sans, mono);

    int last_zone = -1;
    struct eagle_wm_msg ev;
    for (;;) {
        int rc = ui_win_poll(&w, &ev, 250);
        if (rc < 0) { break; }
        if (rc == 0) { continue; }
        if (ev.type == WM_MSG_CLOSE_REQ) { break; }
        if (ev.type == WM_MSG_MENU_ACT) {
            if (ev.a == 0) { save_settings(&st); }
            else if (ev.a == 1) {
                st.wallpaper_theme = 0;
                st.dock_intellihide = 1;
                st.tp.speed_level = 1U;
                st.tp.tap_to_click = 1U;
                st.tp.double_tap_drag = 1U;
                st.tp.natural_scroll = 0U;
                (void)ui_win_set_desktop_config(&w, st.wallpaper_theme, st.dock_intellihide);
                apply_touchpad_cfg(&st.tp);
                snprintf(st.status, sizeof(st.status), "Restored default settings.");
            } else if (ev.a == 2) { break; }
            render_settings(&w, &st, sans, mono);
            continue;
        }
        if (ev.type == WM_MSG_MOUSE) {
            int zone = (w.input.my / 32) * 10 + (w.input.mx / 80);
            bool need = (w.input.buttons != w.input.prev_buttons) || (zone != last_zone);
            last_zone = zone;
            if (!need) { continue; }
        }
        render_settings(&w, &st, sans, mono);
    }

    ui_font_free(mono);
    ui_font_free(sans);
    ui_win_destroy(&w);
    return 0;
}
