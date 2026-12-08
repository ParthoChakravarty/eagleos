/*
 * EagleOS v0.11.0-11.2 System Monitor Compositor Client (/bin/sysmon)
 * Renders live kernel/network telemetry into a zero-copy /dev/shm surface.
 */
#include "wm_client.h"

#include <eagleos/syscall.h>
#include <sys/utsname.h>
#include <time.h>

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

static void render_sysmon(struct wm_window *w, bool compact, uint32_t pulse)
{
    wm_fill_rect(w, 0, 0, w->width, w->height, 0x0F172AU);

    /* Header banner */
    wm_fill_rect(w, 12, 10, w->width - 24, 34, 0x1E293BU);
    wm_draw_outline(w, 12, 10, w->width - 24, 34, 0x334155U);
    wm_draw_text_aa(w, 22, 18, "EagleOS System Telemetry", 0x38BDF8U);

    struct utsname u;
    memset(&u, 0, sizeof(u));
    (void)uname(&u);
    char line[96];
    snprintf(line, sizeof(line), "Kernel: %.24s %.24s (%.16s)", u.sysname, u.release, u.machine);
    wm_draw_text_aa(w, 16, 56, line, 0xE2E8F0U);

    struct timespec mono, real;
    (void)clock_gettime(CLOCK_MONOTONIC, &mono);
    (void)clock_gettime(CLOCK_REALTIME, &real);
    snprintf(line, sizeof(line), "Uptime: %lld s   PID: %d", (long long)mono.tv_sec, (int)getpid());
    wm_draw_text_aa(w, 16, 78, line, 0xA7F3D0U);

    int64_t day_sec = real.tv_sec % 86400;
    if (day_sec < 0) { day_sec += 86400; }
    snprintf(line, sizeof(line), "Clock:  %02d:%02d:%02d UTC",
             (int)(day_sec / 3600), (int)((day_sec % 3600) / 60), (int)(day_sec % 60));
    wm_draw_text_aa(w, 16, 100, line, 0xFDE68AU);

    if (!compact) {
        wm_fill_rect(w, 12, 128, w->width - 24, 96, 0x111827U);
        wm_draw_outline(w, 12, 128, w->width - 24, 96, 0x334155U);

        struct eagleos_net_info ni;
        memset(&ni, 0, sizeof(ni));
        if (query_net_info(0U, &ni) == 0) {
            snprintf(line, sizeof(line), "NIC %s: %u.%u.%u.%u (%s)",
                     ni.name,
                     (ni.ip >> 24) & 0xFFU, (ni.ip >> 16) & 0xFFU,
                     (ni.ip >> 8) & 0xFFU, ni.ip & 0xFFU,
                     (ni.flags & EAGLEOS_NET_FLAG_LINK) ? "UP" : "DOWN");
            wm_draw_text_aa(w, 20, 136, line, 0x38BDF8U);

            snprintf(line, sizeof(line), "MAC: %02x:%02x:%02x:%02x:%02x:%02x",
                     ni.mac[0], ni.mac[1], ni.mac[2], ni.mac[3], ni.mac[4], ni.mac[5]);
            wm_draw_text_aa(w, 20, 158, line, 0xCBD5E1U);

            snprintf(line, sizeof(line), "RX: %llu pkts  TX: %llu pkts",
                     (unsigned long long)ni.rx_packets, (unsigned long long)ni.tx_packets);
            wm_draw_text_aa(w, 20, 180, line, 0x94A3B8U);
        } else {
            wm_draw_text_aa(w, 20, 156, "No active network interface", 0x94A3B8U);
        }

        /* Animated compositor heartbeat bar */
        int bar_x = 20, bar_y = 204, bar_w = w->width - 40;
        wm_fill_rect(w, bar_x, bar_y, bar_w, 10, 0x1E293BU);
        int fill_w = (int)((pulse * 17U) % (uint32_t)bar_w);
        wm_fill_rect(w, bar_x, bar_y, fill_w, 10, 0x0EA5E9U);
    }

    /* Interactive buttons at bottom */
    int by = w->height - 42;
    wm_fill_rect(w, 16, by, 108, 30, 0x1E293BU);
    wm_draw_outline(w, 16, by, 108, 30, 0x38BDF8U);
    wm_draw_text_aa(w, 34, by + 6, "Refresh", 0xF8FAFCU);

    wm_fill_rect(w, 136, by, 134, 30, 0x1E293BU);
    wm_draw_outline(w, 136, by, 134, 30, 0x10B981U);
    wm_draw_text_aa(w, 148, by + 6, compact ? "Full View" : "Compact", 0xA7F3D0U);

    (void)wm_damage(w, 0, 0, 0, 0);
}

int main(void)
{
    struct wm_window w;
    if (!wm_create_window(&w, "System Monitor", 380, 282, 32, 48)) {
        fprintf(stderr, "sysmon: cannot connect to %s (start eagledm first)\n", EAGLE_WM_SOCK_PATH);
        return 1;
    }
    (void)wm_set_menu(&w, "Refresh|Toggle View|Quit");

    bool compact = false;
    uint32_t pulse = 1U;
    uint8_t prev_btn = 0U;
    render_sysmon(&w, compact, pulse);

    struct eagle_wm_msg ev;
    for (;;) {
        int rc = wm_poll_event(&w, &ev, 500);
        if (rc < 0) { break; }
        if (rc == 0) {
            pulse++;
            render_sysmon(&w, compact, pulse);
            continue;
        }
        if (ev.type == WM_MSG_CLOSE_REQ) {
            break;
        }
        if (ev.type == WM_MSG_MENU_ACT) {
            if (ev.a == 0) { pulse++; render_sysmon(&w, compact, pulse); }
            else if (ev.a == 1) { compact = !compact; render_sysmon(&w, compact, pulse); }
            else if (ev.a == 2) { break; }
        } else if (ev.type == WM_MSG_MOUSE) {
            uint8_t btn = (uint8_t)ev.c;
            bool lclick = ((btn & EAGLEOS_MOUSE_BTN_LEFT) != 0U) &&
                          ((prev_btn & EAGLEOS_MOUSE_BTN_LEFT) == 0U);
            prev_btn = btn;
            int by = w.height - 42;
            if (lclick && ev.b >= by && ev.b < by + 30) {
                if (ev.a >= 16 && ev.a < 124) {
                    pulse++;
                    render_sysmon(&w, compact, pulse);
                } else if (ev.a >= 136 && ev.a < 270) {
                    compact = !compact;
                    render_sysmon(&w, compact, pulse);
                }
            }
        } else if (ev.type == WM_MSG_KEY && ev.b == EAGLEOS_KEY_STATE_PRESS) {
            if (ev.d == 'r' || ev.d == 'R') { pulse++; render_sysmon(&w, compact, pulse); }
            else if (ev.d == 'v' || ev.d == 'V') { compact = !compact; render_sysmon(&w, compact, pulse); }
        }
    }

    wm_destroy_window(&w);
    return 0;
}
