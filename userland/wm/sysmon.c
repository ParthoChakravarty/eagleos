/*
 * EagleOS v0.20.0-20.1 System Monitor (/Applications/SysMon.app/sysmon, /bin/sysmon)
 * Reads live multi-core CPU busy/idle deltas from /proc/stat on a steady 1 Hz
 * monotonic cadence (decoupled from mouse hover events so cursor motion never
 * triggers /proc spikes or redundant repaints).
 */
#include <eagleos/syscall.h>
#include <eagleos/ui.h>

#include <stdio.h>
#include <string.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

#define SYSMON_MAX_CPUS      8
#define SYSMON_SAMPLE_MS     1000LL

struct cpu_sample {
    unsigned long long busy;
    unsigned long long idle;
    int pct;
    bool valid;
};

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
    unsigned long long ctxt;
    char cpu_model[64];
    char uptime_str[32];
    struct cpu_sample cores[SYSMON_MAX_CPUS];
    int core_count;
    bool has_net;
    struct eagleos_net_info net;
    struct utsname uts;
};

static int64_t monotonic_ms(void)
{
    struct timespec ts;
    memset(&ts, 0, sizeof(ts));
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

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

static void read_proc_telemetry(struct proc_telemetry *pt, struct cpu_sample *prev)
{
    memset(pt, 0, sizeof(*pt));
    snprintf(pt->cpu_model, sizeof(pt->cpu_model), "x86-64 CPU");
    snprintf(pt->uptime_str, sizeof(pt->uptime_str), "0.00s");
    (void)uname(&pt->uts);
    pt->has_net = (query_net_info(0U, &pt->net) == 0);

    FILE *fp = fopen("/proc/meminfo", "r");
    if (fp) {
        char line[128];
        while (fgets(line, (int)sizeof(line), fp) != NULL) {
            unsigned long long v = 0ULL;
            if (sscanf(line, "MemTotal: %llu kB", &v) == 1)            { pt->mem_total_kb = v; }
            else if (sscanf(line, "MemFree: %llu kB", &v) == 1)        { pt->mem_free_kb = v; }
            else if (sscanf(line, "MemUsed: %llu kB", &v) == 1)        { pt->mem_used_kb = v; }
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
            unsigned int cidx = 0U;
            unsigned long long u = 0ULL, ni = 0ULL, sy = 0ULL, id = 0ULL;
            if (sscanf(line, "cpu%u %llu %llu %llu %llu", &cidx, &u, &ni, &sy, &id) == 5) {
                if (cidx < SYSMON_MAX_CPUS) {
                    unsigned long long busy = u + ni + sy;
                    pt->cores[cidx].busy = busy;
                    pt->cores[cidx].idle = id;
                    pt->cores[cidx].valid = true;
                    if ((int)cidx + 1 > pt->core_count) { pt->core_count = (int)cidx + 1; }
                }
            } else if (sscanf(line, "ctxt %llu", &v) == 1)         { pt->ctxt = v; }
            else if (sscanf(line, "processes %llu", &v) == 1)      { pt->procs = v; }
            else if (sscanf(line, "procs_running %llu", &v) == 1)  { pt->running = v; }
            else if (sscanf(line, "ptys_active %llu", &v) == 1)    { pt->ptys = v; }
            else if (sscanf(line, "cpus_online %llu", &v) == 1)    { pt->cpus_online = v; }
            else if (sscanf(line, "tlb_shootdowns %llu", &v) == 1) { pt->tlb_shootdowns = v; }
        }
        fclose(fp);
    }

    for (int i = 0; i < pt->core_count; i++) {
        if (!pt->cores[i].valid) { continue; }
        unsigned long long db = pt->cores[i].busy;
        unsigned long long di = pt->cores[i].idle;
        if (prev[i].valid && db >= prev[i].busy && di >= prev[i].idle) {
            db -= prev[i].busy;
            di -= prev[i].idle;
        }
        unsigned long long dt = db + di;
        int pct = (dt > 0ULL) ? (int)((db * 100ULL) / dt) : prev[i].pct;
        if (pct < 0) { pct = 0; }
        if (pct > 100) { pct = 100; }
        pt->cores[i].pct = pct;
        prev[i] = pt->cores[i];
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

static int sysmon_hover_zone(const struct ui_window *w)
{
    int by = w->surf.height - 36;
    if (w->input.my >= by && w->input.my < by + 26) {
        if (w->input.mx >= 12 && w->input.mx < 120)  { return 1; }
        if (w->input.mx >= 130 && w->input.mx < 258) { return 2; }
    }
    return 0;
}

static bool render_sysmon(struct ui_window *w, ui_font_t *sans, ui_font_t *mono,
                          const struct proc_telemetry *pt, bool *compact)
{
    bool refresh_clicked = false;
    ui_win_begin_frame(w);
    struct ui_surface *s = &w->surf;
    ui_fill_rect(s, 0, 0, s->width, s->height, UI_COL_BG);

    int cw = s->width - 24;
    char line[128];

    int show_cores = pt->core_count;
    if (show_cores < 1) { show_cores = 1; }
    if (show_cores > 4) { show_cores = 4; }
    int cpu_rows = (show_cores + 1) / 2;
    int cpu_card_h = 98 + cpu_rows * 24;

    ui_card(s, sans, 12, 10, cw, cpu_card_h, "SMP Cores & Telemetry (/proc)");
    snprintf(line, sizeof(line), "OS: %.24s %.16s (%.10s)",
             pt->uts.sysname, pt->uts.release, pt->uts.machine);
    ui_draw_text_clipped(s, mono, 22, 38, cw - 20, line, UI_COL_TEXT);

    snprintf(line, sizeof(line), "CPU(%llux): %.36s",
             pt->cpus_online ? pt->cpus_online : (unsigned long long)show_cores, pt->cpu_model);
    ui_draw_text_clipped(s, mono, 22, 56, cw - 20, line, UI_COL_ACCENT_LIGHT);

    snprintf(line, sizeof(line), "Up:%s Tasks:%llu Ctx:%llu TLB:%llu",
             pt->uptime_str, pt->procs, pt->ctxt, pt->tlb_shootdowns);
    ui_draw_text_clipped(s, mono, 22, 74, cw - 20, line, 0xA7F3D0U);

    int col_w = (cw - 28) / 2;
    for (int i = 0; i < show_cores; i++) {
        int col = i & 1;
        int row = i >> 1;
        int bx = 22 + col * (col_w + 8);
        int by_bar = 96 + row * 24;
        int pct = pt->cores[i].pct;
        char clbl[24];
        snprintf(clbl, sizeof(clbl), "C%d %d%%", i, pct);
        uint32_t bar_col = (pct > 80) ? UI_COL_WARN : ((pct > 40) ? UI_COL_ACCENT_LIGHT : UI_COL_SUCCESS);
        ui_progressbar(s, sans, bx, by_bar, col_w, 18, pct, bar_col, clbl);
    }

    int mem_y = 10 + cpu_card_h + 8;
    ui_card(s, sans, 12, mem_y, cw, 78, "Memory (/proc/meminfo)");
    int mem_pct = 0;
    if (pt->mem_total_kb > 0ULL) {
        mem_pct = (int)((pt->mem_used_kb * 100ULL) / pt->mem_total_kb);
        if (mem_pct > 100) { mem_pct = 100; }
    }
    snprintf(line, sizeof(line), "RAM: %llu / %llu MiB  (Free: %llu MiB, Heap: %llu KiB)",
             pt->mem_used_kb / 1024ULL, pt->mem_total_kb / 1024ULL,
             pt->mem_free_kb / 1024ULL, pt->heap_used_kb);
    ui_draw_text_clipped(s, mono, 22, mem_y + 28, cw - 20, line, UI_COL_TEXT_DIM);

    char mlbl[32];
    snprintf(mlbl, sizeof(mlbl), "RAM %d%%", mem_pct);
    ui_progressbar(s, sans, 22, mem_y + 50, cw - 20, 18, mem_pct,
                   (mem_pct > 80) ? UI_COL_WARN : UI_COL_SUCCESS, mlbl);

    if (!(*compact)) {
        int net_y = mem_y + 86;
        if (net_y + 84 <= s->height - 42) {
            ui_card(s, sans, 12, net_y, cw, 82, "Network Interface");
            if (pt->has_net) {
                const struct eagleos_net_info *ni = &pt->net;
                snprintf(line, sizeof(line), "%s: %u.%u.%u.%u  [%s]  RX:%llu TX:%llu",
                         ni->name,
                         (ni->ip >> 24) & 0xFFU, (ni->ip >> 16) & 0xFFU,
                         (ni->ip >> 8) & 0xFFU, ni->ip & 0xFFU,
                         (ni->flags & EAGLEOS_NET_FLAG_LINK) ? "UP" : "DOWN",
                         (unsigned long long)ni->rx_packets, (unsigned long long)ni->tx_packets);
                ui_draw_text_clipped(s, mono, 22, net_y + 30, cw - 20, line, UI_COL_ACCENT_LIGHT);

                snprintf(line, sizeof(line), "MAC: %02x:%02x:%02x:%02x:%02x:%02x  PTYs: %llu",
                         ni->mac[0], ni->mac[1], ni->mac[2], ni->mac[3], ni->mac[4], ni->mac[5], pt->ptys);
                ui_draw_text_clipped(s, mono, 22, net_y + 50, cw - 20, line, UI_COL_TEXT_DIM);
            } else {
                ui_draw_text(s, sans, 22, net_y + 36, "No active network interface", UI_COL_MUTED);
            }
        }
    }

    int by = s->height - 36;
    if (ui_button(s, sans, &w->input, 12, by, 108, 26, "Refresh", UI_COL_ACCENT_LIGHT)) {
        refresh_clicked = true;
    }
    if (ui_button(s, sans, &w->input, 130, by, 128, 26,
                  *compact ? "Full View" : "Compact View", UI_COL_SUCCESS)) {
        *compact = !(*compact);
    }

    ui_win_end_frame(w);
    return refresh_clicked;
}

int main(void)
{
    struct ui_window w;
    if (!ui_win_create(&w, "System Monitor", 424, 386, 20, 44)) {
        fprintf(stderr, "sysmon: cannot connect to %s (start eagledm first)\n", EAGLE_WM_SOCK_PATH);
        return 1;
    }
    (void)ui_win_set_menu(&w, "Refresh|Toggle View|Quit");

    ui_font_t *sans = ui_font_load(UI_FONT_SANS_PATH, 13);
    ui_font_t *mono = ui_font_load(UI_FONT_MONO_PATH, 12);

    bool compact = false;
    struct cpu_sample prev[SYSMON_MAX_CPUS];
    struct proc_telemetry pt;
    memset(prev, 0, sizeof(prev));
    read_proc_telemetry(&pt, prev);
    int64_t next_sample_ms = monotonic_ms() + SYSMON_SAMPLE_MS;
    (void)render_sysmon(&w, sans, mono, &pt, &compact);

    int last_zone = 0;
    struct eagle_wm_msg ev;
    for (;;) {
        int64_t now = monotonic_ms();
        int64_t wait_ms = next_sample_ms - now;
        if (wait_ms < 10LL) { wait_ms = 10LL; }
        if (wait_ms > SYSMON_SAMPLE_MS) { wait_ms = SYSMON_SAMPLE_MS; }

        int rc = ui_win_poll(&w, &ev, (int)wait_ms);
        if (rc < 0) { break; }

        now = monotonic_ms();
        bool need_sample = (now >= next_sample_ms);
        bool need_draw = need_sample;

        if (rc > 0) {
            if (ev.type == WM_MSG_CLOSE_REQ) { break; }
            if (ev.type == WM_MSG_MENU_ACT) {
                if (ev.a == 0) { need_sample = true; need_draw = true; }
                else if (ev.a == 1) { compact = !compact; need_draw = true; }
                else if (ev.a == 2) { break; }
            } else if (ev.type == WM_MSG_RESIZE || ev.type == WM_MSG_FOCUS) {
                need_draw = true;
            } else if (ev.type == WM_MSG_MOUSE) {
                int zone = sysmon_hover_zone(&w);
                if (w.input.buttons != w.input.prev_buttons || zone != last_zone) {
                    need_draw = true;
                }
                last_zone = zone;
            }
        }

        if (need_sample) {
            read_proc_telemetry(&pt, prev);
            next_sample_ms = now + SYSMON_SAMPLE_MS;
        }
        if (need_draw) {
            bool prev_compact = compact;
            bool manual_refresh = render_sysmon(&w, sans, mono, &pt, &compact);
            if (manual_refresh) {
                read_proc_telemetry(&pt, prev);
                next_sample_ms = monotonic_ms() + SYSMON_SAMPLE_MS;
                (void)render_sysmon(&w, sans, mono, &pt, &compact);
            } else if (compact != prev_compact) {
                (void)render_sysmon(&w, sans, mono, &pt, &compact);
            }
        }
    }

    ui_font_free(mono);
    ui_font_free(sans);
    ui_win_destroy(&w);
    return 0;
}
