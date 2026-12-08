/*
 * EagleOS v0.20.0-20.1 Settings.app (/Applications/Settings.app/settings, /bin/settings)
 * Live System Preferences:
 *   - Wallpaper Theme (4 procedural mesh themes applied live via WM_MSG_SET_CONFIG)
 *   - Dock Mode (Ubuntu-style Intellihide vs Always Visible, applied live)
 *   - Precision Touchpad (Speed, Tap-to-Click, Double-Tap Drag, Natural Scroll)
 *   - Intel HDA Audio (Volume 25/50/75/100%, Mute, Route Auto/Spk/HP, Test Chime)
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
#include <sys/wait.h>
#include <unistd.h>

struct settings_state {
    int wallpaper_theme;
    int dock_intellihide;
    struct eagleos_touchpad_cfg tp;
    struct eagleos_audio_info audio;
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

static void apply_audio_cfg(const struct eagleos_audio_info *ai)
{
    int fd = open("/dev/audio", O_RDWR);
    if (fd >= 0) {
        struct eagleos_audio_vol vc = { ai->volume, ai->muted, ai->route_mode, 0U };
        (void)ioctl(fd, EAGLEOS_AUDIO_SET_VOL, &vc);
        close(fd);
    }
}

static void spawn_test_chime(struct ui_window *w)
{
    if (access("/bin/play", X_OK) != 0) { return; }
    pid_t pid = fork();
    if (pid == 0) {
        if (w->sock_fd > 2) { close(w->sock_fd); }
        if (w->shm_fd > 2)  { close(w->shm_fd); }
        char *argv[] = { (char *)"/bin/play", (char *)"--chime", NULL };
        execv("/bin/play", argv);
        _exit(127);
    }
}

static void load_settings(struct settings_state *st)
{
    memset(st, 0, sizeof(*st));
    st->wallpaper_theme = 0;
    st->dock_intellihide = 1;
    st->tp.speed_level = 1U;
    st->tp.tap_to_click = 1U;
    st->tp.double_tap_drag = 1U;
    st->tp.natural_scroll = 0U;
    st->audio.volume = 75U;
    st->audio.muted = 0U;
    st->audio.route_mode = EAGLEOS_AUDIO_ROUTE_AUTO;

    int fd = open("/dev/input/mouse0", O_RDONLY | O_NONBLOCK);
    if (fd >= 0) {
        (void)ioctl(fd, EAGLEOS_TP_GET_CFG, &st->tp);
        close(fd);
    }
    int afd = open("/dev/audio", O_RDWR);
    if (afd >= 0) {
        (void)ioctl(afd, EAGLEOS_AUDIO_GET_INFO, &st->audio);
        close(afd);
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
    fprintf(fp, "audio_vol=%u\n", (unsigned)st->audio.volume);
    fprintf(fp, "audio_mute=%u\n", (unsigned)st->audio.muted);
    fprintf(fp, "audio_route=%u\n", (unsigned)st->audio.route_mode);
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
    bool changed_au = false;

    int cw = s->width - 20;

    /* Card 1: Wallpaper Theme */
    ui_card(s, sans, 10, 8, cw, 74, "Wallpaper Theme");
    static const char *const themes[4] = { "Sequoia", "Ocean", "Aurora", "Obsidian" };
    static const uint32_t tcols[4] = { 0x8B5CF6U, 0x0EA5E9U, 0x10B981U, 0x64748BU };
    int bw = (cw - 36) / 4;
    if (bw < 64) { bw = 64; }
    for (int i = 0; i < 4; i++) {
        int bx = 18 + i * (bw + 6);
        uint32_t col = (st->wallpaper_theme == i) ? tcols[i] : UI_COL_SURFACE;
        if (ui_button(s, sans, &w->input, bx, 42, bw, 28, themes[i], col)) {
            st->wallpaper_theme = i;
            changed_dm = true;
            snprintf(st->status, sizeof(st->status), "Applied wallpaper: %s", themes[i]);
        }
        if (st->wallpaper_theme == i) {
            ui_draw_rounded_outline(s, bx, 42, bw, 28, 6, tcols[i], 240U);
        }
    }

    /* Card 2: Dock Behavior */
    ui_card(s, sans, 10, 88, cw, 70, "Dock Behavior");
    int dw = (cw - 24) / 2;
    if (ui_button(s, sans, &w->input, 18, 122, dw, 28, "Ubuntu Intellihide",
                  st->dock_intellihide ? UI_COL_ACCENT_LIGHT : UI_COL_SURFACE)) {
        st->dock_intellihide = 1;
        changed_dm = true;
        snprintf(st->status, sizeof(st->status), "Dock: Auto-hide when windows maximize or overlap");
    }
    if (st->dock_intellihide) {
        ui_draw_rounded_outline(s, 18, 122, dw, 28, 6, UI_COL_ACCENT_LIGHT, 230U);
    }
    if (ui_button(s, sans, &w->input, 26 + dw, 122, dw, 28, "Always Visible",
                  !st->dock_intellihide ? UI_COL_ACCENT_LIGHT : UI_COL_SURFACE)) {
        st->dock_intellihide = 0;
        changed_dm = true;
        snprintf(st->status, sizeof(st->status), "Dock: Always visible");
    }
    if (!st->dock_intellihide) {
        ui_draw_rounded_outline(s, 26 + dw, 122, dw, 28, 6, UI_COL_ACCENT_LIGHT, 230U);
    }

    /* Card 3: Precision Touchpad */
    ui_card(s, sans, 10, 164, cw, 108, "Precision Touchpad (I2C-HID)");
    ui_draw_text(s, sans, 20, 200, "Speed:", UI_COL_TEXT_DIM);
    static const char *const speeds[3] = { "Slow", "Normal", "Fast" };
    int sw = (cw - 102) / 3;
    if (sw < 60) { sw = 60; }
    for (int i = 0; i < 3; i++) {
        int sx = 82 + i * (sw + 6);
        bool active = (st->tp.speed_level == (uint8_t)i);
        if (ui_button(s, sans, &w->input, sx, 194, sw, 26, speeds[i],
                      active ? UI_COL_SUCCESS : UI_COL_SURFACE)) {
            st->tp.speed_level = (uint8_t)i;
            changed_tp = true;
            snprintf(st->status, sizeof(st->status), "Touchpad speed: %s", speeds[i]);
        }
        if (active) { ui_draw_rounded_outline(s, sx, 194, sw, 26, 6, UI_COL_SUCCESS, 230U); }
    }
    int tw = (cw - 28) / 3;
    if (ui_button(s, sans, &w->input, 18, 230, tw, 28,
                  st->tp.tap_to_click ? "Tap Click: ON" : "Tap Click: OFF",
                  st->tp.tap_to_click ? UI_COL_SUCCESS : UI_COL_SURFACE)) {
        st->tp.tap_to_click ^= 1U;
        changed_tp = true;
    }
    if (ui_button(s, sans, &w->input, 24 + tw, 230, tw, 28,
                  st->tp.double_tap_drag ? "Tap Drag: ON" : "Tap Drag: OFF",
                  st->tp.double_tap_drag ? UI_COL_SUCCESS : UI_COL_SURFACE)) {
        st->tp.double_tap_drag ^= 1U;
        changed_tp = true;
    }
    if (ui_button(s, sans, &w->input, 30 + tw * 2, 230, tw, 28,
                  st->tp.natural_scroll ? "Natural: ON" : "Natural: OFF",
                  st->tp.natural_scroll ? UI_COL_WARN : UI_COL_SURFACE)) {
        st->tp.natural_scroll ^= 1U;
        changed_tp = true;
    }

    /* Card 4: Intel HDA Audio */
    ui_card(s, sans, 10, 278, cw, 112,
            st->audio.online ? "Audio Output (Intel HDA - Online)" : "Audio Output (No HDA Device)");
    static const uint8_t vsteps[4] = { 25U, 50U, 75U, 100U };
    static const char *const vlbls[4] = { "25%", "50%", "75%", "100%" };
    int vw = (cw - 110) / 4;
    if (vw < 48) { vw = 48; }
    if (ui_button(s, sans, &w->input, 18, 310, 68, 28,
                  st->audio.muted ? "Muted" : "Mute",
                  st->audio.muted ? UI_COL_DANGER : UI_COL_SURFACE)) {
        st->audio.muted ^= 1U;
        changed_au = true;
        snprintf(st->status, sizeof(st->status), "Audio %s", st->audio.muted ? "muted" : "unmuted");
    }
    for (int i = 0; i < 4; i++) {
        int vx = 92 + i * (vw + 6);
        bool active = (!st->audio.muted && st->audio.volume == vsteps[i]);
        if (ui_button(s, sans, &w->input, vx, 310, vw, 28, vlbls[i],
                      active ? UI_COL_ACCENT_LIGHT : UI_COL_SURFACE)) {
            st->audio.volume = vsteps[i];
            st->audio.muted = 0U;
            changed_au = true;
            snprintf(st->status, sizeof(st->status), "Audio volume: %u%%", (unsigned)vsteps[i]);
        }
        if (active) { ui_draw_rounded_outline(s, vx, 310, vw, 28, 6, UI_COL_ACCENT_LIGHT, 230U); }
    }

    static const char *const rlbls[3] = { "Auto Jack", "Speakers", "Headphones" };
    int rw = (cw - 122) / 3;
    if (rw < 64) { rw = 64; }
    for (int i = 0; i < 3; i++) {
        int rx = 18 + i * (rw + 6);
        bool active = (st->audio.route_mode == (uint8_t)i);
        if (ui_button(s, sans, &w->input, rx, 348, rw, 28, rlbls[i],
                      active ? UI_COL_SUCCESS : UI_COL_SURFACE)) {
            st->audio.route_mode = (uint8_t)i;
            changed_au = true;
            snprintf(st->status, sizeof(st->status), "Audio route: %s", rlbls[i]);
        }
        if (active) { ui_draw_rounded_outline(s, rx, 348, rw, 28, 6, UI_COL_SUCCESS, 230U); }
    }
    if (ui_button(s, sans, &w->input, 18 + 3 * (rw + 6), 348, 86, 28, "Test Chime", 0xF59E0BU)) {
        apply_audio_cfg(&st->audio);
        spawn_test_chime(w);
        snprintf(st->status, sizeof(st->status), "Playing startup chime on /dev/audio...");
    }

    if (changed_dm) { (void)ui_win_set_desktop_config(w, st->wallpaper_theme, st->dock_intellihide); }
    if (changed_tp) { apply_touchpad_cfg(&st->tp); }
    if (changed_au) { apply_audio_cfg(&st->audio); }

    /* Footer */
    int fy = s->height - 38;
    if (ui_button(s, sans, &w->input, 10, fy, 118, 28, "Save Settings", UI_COL_ACCENT_LIGHT)) {
        (void)ui_win_set_desktop_config(w, st->wallpaper_theme, st->dock_intellihide);
        apply_touchpad_cfg(&st->tp);
        apply_audio_cfg(&st->audio);
        save_settings(st);
    }
    ui_draw_text_clipped(s, mono, 138, fy + 7, s->width - 148, st->status, UI_COL_TEXT_DIM);

    ui_win_end_frame(w);
}

int main(void)
{
    struct ui_window w;
    if (!ui_win_create(&w, "Settings", 440, 440, 170, 48)) {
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
        while (waitpid(-1, NULL, WNOHANG) > 0) {}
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
                st.audio.volume = 75U;
                st.audio.muted = 0U;
                st.audio.route_mode = EAGLEOS_AUDIO_ROUTE_AUTO;
                (void)ui_win_set_desktop_config(&w, st.wallpaper_theme, st.dock_intellihide);
                apply_touchpad_cfg(&st.tp);
                apply_audio_cfg(&st.audio);
                snprintf(st.status, sizeof(st.status), "Restored default settings.");
            } else if (ev.a == 2) { break; }
            render_settings(&w, &st, sans, mono);
            continue;
        }
        if (ev.type == WM_MSG_MOUSE) {
            int zone = (w.input.my / 30) * 10 + (w.input.mx / 72);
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
