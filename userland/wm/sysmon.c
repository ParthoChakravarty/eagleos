/*
 * EagleOS v0.19.0-19.1 System Monitor (/Applications/SysMon.app/sysmon, /bin/sysmon)
 * Reads live kernel telemetry from /proc/meminfo, /proc/cpuinfo, /proc/stat,
 * /proc/uptime, and SYS_NET_INFO.
 */
#include <eagleos/syscall.h>
#include <eagleos/ui.h>

#include <stdio.h>
#include <string.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

struct proc_telemetry {
    unsigned long long mem_total_kb;
    unsigned long long mem_free_kb;
    unsigned long long mem_used_kb;
    unsigned long long heap_used_kb;
    unsigned long long procs;
    unsigned long long running;
    unsigned long long ptys;
    unsigned long long cpus_online;
    unsigned long long tlb_shootdowns;
    char cpu_model[64];
    char uptime_str[32];
};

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

static void read_proc_telemetry(struct proc_telemetry *pt)
{
    memset(pt, 0, sizeof(*pt));
    snprintf(pt->cpu_model, sizeof(pt->cpu_model), "x86-64 CPU");
    snprintf(pt->uptime_str, sizeof(pt->uptime_str), "0.00s");

    FILE *fp = fopen("/proc/meminfo", "r");
    if (fp) {
        char line[128];
        while (fgets(line, (int)sizeof(line), fp) != NULL) {
            unsigned long long v = 0ULL;
            if (sscanf(line, "MemTotal: %llu kB", &v) == 1)           { pt->mem_total_kb = v; }
            else if (sscanf(line, "MemFree: %llu kB", &v) == 1)       { pt->mem_free_kb = v; }
            else if (sscanf(line, "MemUsed: %llu kB", &v) == 1)       { pt->mem_used_kb = v; }
            else if (sscanf(line, "KernelHeapUsed: %llu kB", &v) == 1) { pt->heap_used_kb = v; }
        }
        fclose(fp);
    }

    fp = fopen("/proc/cpuinfo", "r");
    if (fp) {
        char line[128];
        while (fgets(line, (int)sizeof(line), fp) != NULL) {
            if (strncmp(line, "model name", 10) == 0) {
                const char *col = strchr(line, ':');
                if (col) {
                    col++;
                    while (*col == ' ' || *col == '\t') { col++; }
                    size_t n = strcspn(col, "\r\n");
                    if (n >= sizeof(pt->cpu_model)) { n = sizeof(pt->cpu_model) - 1U; }
                    memcpy(pt->cpu_model, col, n);
                    pt->cpu_model[n] = '\0';
                }
                break;
            }
        }
        fclose(fp);
    }

    fp = fopen("/proc/stat", "r");
    if (fp) {
        char line[128];
        while (fgets(line, (int)sizeof(line), fp) != NULL) {
            unsigned long long v = 0ULL;
            if (sscanf(line, "processes %llu", &v) == 1)          { pt->procs = v; }
            else if (sscanf(line, "procs_running %llu", &v) == 1) { pt->running = v; }
            else if (sscanf(line, "ptys_active %llu", &v) == 1)   { pt->ptys = v; }
            else if (sscanf(line, "cpus_online %llu", &v) == 1)   { pt->cpus_online = v; }
            else if (sscanf(line, "tlb_shootdowns %llu", &v) == 1) { pt->tlb_shootdowns = v; }
        }
        fclose(fp);
    }

    fp = fopen("/proc/uptime", "r");
    if (fp) {
        char up[32];
        if (fscanf(fp, "%31s", up) == 1) {
            snprintf(pt->uptime_str, sizeof(pt->uptime_str), "%.28ss", up);
        }
        fclose(fp);
    }
}

static void render_sysmon(struct ui_window *w, ui_font_t *sans, ui_font_t *mono,
                          bool *compact, uint32_t *pulse)
{
    ui_win_begin_frame(w);
    struct ui_surface *s = &w->surf;
    ui_fill_rect(s, 0, 0, s->width, s->height, UI_COL_BG);

    struct proc_telemetry pt;
    read_proc_telemetry(&pt);

    struct utsname u;
    memset(&u, 0, sizeof(u));
    (void)uname(&u);

    int cw = s->width - 24;
    char line[128];

    ui_card(s, sans, 12, 10, cw, 100, "System & CPU (/proc)");
    snprintf(line, sizeof(line), "OS: %.24s %.16s (%.10s)", u.sysname, u.release, u.machine);
    ui_draw_text_clipped(s, mono, 22, 40, cw - 20, line, UI_COL_TEXT);

    snprintf(line, sizeof(line), "CPU(%llux): %.38s", pt.cpus_online ? pt.cpus_online : 1ULL, pt.cpu_model);
    ui_draw_text_clipped(s, mono, 22, 58, cw - 20, line, UI_COL_ACCENT_LIGHT);

    snprintf(line, sizeof(line), "Up:%s Tasks:%llu PTY:%llu TLB-IPI:%llu",
             pt.uptime_str, pt.procs, pt.ptys, pt.tlb_shootdowns);
    ui_draw_text_clipped(s, mono, 22, 78, cw - 20, line, 0xA7F3D0U);

    ui_card(s, sans, 12, 118, cw, 82, "Memory (/proc/meminfo)");
    int mem_pct = 0;
    if (pt.mem_total_kb > 0ULL) {
        mem_pct = (int)((pt.mem_used_kb * 100ULL) / pt.mem_total_kb);
        if (mem_pct > 100) { mem_pct = 100; }
    }
    snprintf(line, sizeof(line), "RAM: %llu / %llu MiB  (Free: %llu MiB, Heap: %llu KiB)",
             pt.mem_used_kb / 1024ULL, pt.mem_total_kb / 1024ULL,
             pt.mem_free_kb / 1024ULL, pt.heap_used_kb);
    ui_draw_text_clipped(s, mono, 22, 148, cw - 20, line, UI_COL_TEXT_DIM);

    char mlbl[32];
    snprintf(mlbl, sizeof(mlbl), "RAM %d%%", mem_pct);
    ui_progressbar(s, sans, 22, 170, cw - 20, 18, mem_pct,
                   (mem_pct > 80) ? UI_COL_WARN : UI_COL_SUCCESS, mlbl);

    if (!(*compact)) {
        ui_card(s, sans, 12, 208, cw, 92, "Network Interface");
        struct eagleos_net_info ni;
        memset(&ni, 0, sizeof(ni));
        if (query_net_info(0U, &ni) == 0) {
            snprintf(line, sizeof(line), "%s: %u.%u.%u.%u  [%s]",
                     ni.name,
                     (ni.ip >> 24) & 0xFFU, (ni.ip >> 16) & 0xFFU,
                     (ni.ip >> 8) & 0xFFU, ni.ip & 0xFFU,
                     (ni.flags & EAGLEOS_NET_FLAG_LINK) ? "LINK UP" : "DOWN");
            ui_draw_text_clipped(s, mono, 22, 238, cw - 20, line, UI_COL_ACCENT_LIGHT);

            snprintf(line, sizeof(line), "MAC: %02x:%02x:%02x:%02x:%02x:%02x",
                     ni.mac[0], ni.mac[1], ni.mac[2], ni.mac[3], ni.mac[4], ni.mac[5]);
            ui_draw_text_clipped(s, mono, 22, 256, cw - 20, line, UI_COL_TEXT_DIM);

            snprintf(line, sizeof(line), "RX: %llu pkts  TX: %llu pkts",
                     (unsigned long long)ni.rx_packets, (unsigned long long)ni.tx_packets);
            ui_draw_text_clipped(s, mono, 22, 274, cw - 20, line, UI_COL_MUTED);
        } else {
            ui_draw_text(s, sans, 22, 246, "No active network interface", UI_COL_MUTED);
        }
    }

    int by = s->height - 38;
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
    if (!ui_win_create(&w, "System Monitor", 408, 352, 20, 44)) {
        fprintf(stderr, "sysmon: cannot connect to %s (start eagledm first)\n", EAGLE_WM_SOCK_PATH);
        return 1;
    }
    (void)ui_win_set_menu(&w, "Refresh|Toggle View|Quit");

    ui_font_t *sans = ui_font_load(UI_FONT_SANS_PATH, 13);
    ui_font_t *mono = ui_font_load(UI_FONT_MONO_PATH, 12);

    bool compact = false;
    uint32_t pulse = 0U;
    render_sysmon(&w, sans, mono, &compact, &pulse);

    struct eagle_wm_msg ev;
    for (;;) {
        int rc = ui_win_poll(&w, &ev, 1000);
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
