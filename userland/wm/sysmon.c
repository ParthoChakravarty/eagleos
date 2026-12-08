/*
 * EagleOS v0.11.0-11.3 System Monitor (/bin/sysmon, dynamically linked to libeagleui.so)
 */
#include <eagleos/syscall.h>
#include <eagleos/ui.h>

#include <stdio.h>
#include <string.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

static int64_t query_net_info(uint32_t idx, struct eagleos_net_info *out)
{
#ifdef __x86_64__
    int64_t ret;
    __asm__ volatile (
        "syscall"
        : "=a"(ret)
        : "a"((uint64_t)SYS_NET_INFO), "D"((uint64_t)idx), "S"((uint64_t)(uintptr_t)out)
        : "rcx", "r11", "memory"
    );
    return ret;
#else
    (void)idx; (void)out;
    return -1;
#endif
}

static void render_sysmon(struct ui_window *w, ui_font_t *sans, ui_font_t *mono,
                          bool *compact, uint32_t *pulse)
{
    ui_win_begin_frame(w);
    struct ui_surface *s = &w->surf;
    ui_fill_rect(s, 0, 0, s->width, s->height, UI_COL_BG);

    ui_card(s, sans, 12, 10, s->width - 24, 96, "Kernel & Runtime");

    struct utsname u;
    memset(&u, 0, sizeof(u));
    (void)uname(&u);
    char line[96];
    snprintf(line, sizeof(line), "OS: %.24s %.20s (%.12s)", u.sysname, u.release, u.machine);
    ui_draw_text(s, mono, 22, 42, line, UI_COL_TEXT);

    struct timespec mono_ts, real_ts;
    (void)clock_gettime(CLOCK_MONOTONIC, &mono_ts);
    (void)clock_gettime(CLOCK_REALTIME, &real_ts);
    int64_t day_sec = real_ts.tv_sec % 86400;
    if (day_sec < 0) { day_sec += 86400; }
    snprintf(line, sizeof(line), "Uptime: %llds  PID: %d  %02d:%02d:%02d UTC",
             (long long)mono_ts.tv_sec, (int)getpid(),
             (int)(day_sec / 3600), (int)((day_sec % 3600) / 60), (int)(day_sec % 60));
    ui_draw_text(s, mono, 22, 62, line, 0xA7F3D0U);

    snprintf(line, sizeof(line), "Font engine: %s (libeagleui.so)",
             ui_font_is_ttf(sans) ? "Runtime TrueType" : "Fallback AA");
    ui_draw_text(s, sans, 22, 82, line, UI_COL_MUTED);

    if (!(*compact)) {
        ui_card(s, sans, 12, 114, s->width - 24, 110, "Network Interface");
        struct eagleos_net_info ni;
        memset(&ni, 0, sizeof(ni));
        if (query_net_info(0U, &ni) == 0) {
            snprintf(line, sizeof(line), "%s: %u.%u.%u.%u  [%s]",
                     ni.name,
                     (ni.ip >> 24) & 0xFFU, (ni.ip >> 16) & 0xFFU,
                     (ni.ip >> 8) & 0xFFU, ni.ip & 0xFFU,
                     (ni.flags & EAGLEOS_NET_FLAG_LINK) ? "LINK UP" : "DOWN");
            ui_draw_text(s, mono, 22, 146, line, UI_COL_ACCENT_LIGHT);

            snprintf(line, sizeof(line), "MAC: %02x:%02x:%02x:%02x:%02x:%02x",
                     ni.mac[0], ni.mac[1], ni.mac[2], ni.mac[3], ni.mac[4], ni.mac[5]);
            ui_draw_text(s, mono, 22, 165, line, UI_COL_TEXT_DIM);

            snprintf(line, sizeof(line), "RX: %llu pkts  TX: %llu pkts",
                     (unsigned long long)ni.rx_packets, (unsigned long long)ni.tx_packets);
            ui_draw_text(s, mono, 22, 184, line, UI_COL_MUTED);
        } else {
            ui_draw_text(s, sans, 22, 152, "No active network interface", UI_COL_MUTED);
        }

        int pct = (int)((*pulse * 11U) % 101U);
        char plbl[32];
        snprintf(plbl, sizeof(plbl), "Heartbeat %d%%", pct);
        ui_progressbar(s, sans, 22, 202, s->width - 44, 16, pct, UI_COL_ACCENT, plbl);
    }

    int by = s->height - 40;
    if (ui_button(s, sans, &w->input, 12, by, 108, 28, "Refresh", UI_COL_ACCENT_LIGHT)) {
        (*pulse)++;
    }
    if (ui_button(s, sans, &w->input, 130, by, 128, 28,
                  *compact ? "Full View" : "Compact View", UI_COL_SUCCESS)) {
        *compact = !(*compact);
    }

    ui_win_end_frame(w);
}

int main(void)
{
    struct ui_window w;
    if (!ui_win_create(&w, "System Monitor", 364, 276, 20, 44)) {
        fprintf(stderr, "sysmon: cannot connect to %s (start eagledm first)\n", EAGLE_WM_SOCK_PATH);
        return 1;
    }
    (void)ui_win_set_menu(&w, "Refresh|Toggle View|Quit");

    ui_font_t *sans = ui_font_load(UI_FONT_SANS_PATH, 14);
    ui_font_t *mono = ui_font_load(UI_FONT_MONO_PATH, 13);

    bool compact = false;
    uint32_t pulse = 3U;
    render_sysmon(&w, sans, mono, &compact, &pulse);

    struct eagle_wm_msg ev;
    for (;;) {
        int rc = ui_win_poll(&w, &ev, 600);
        if (rc < 0) { break; }
        if (rc == 0) {
            pulse++;
            render_sysmon(&w, sans, mono, &compact, &pulse);
            continue;
        }
        if (ev.type == WM_MSG_CLOSE_REQ) { break; }
        if (ev.type == WM_MSG_MENU_ACT) {
            if (ev.a == 0) { pulse++; }
            else if (ev.a == 1) { compact = !compact; }
            else if (ev.a == 2) { break; }
        }
        render_sysmon(&w, sans, mono, &compact, &pulse);
    }

    ui_font_free(mono);
    ui_font_free(sans);
    ui_win_destroy(&w);
    return 0;
}
