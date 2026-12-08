/*
 * EagleOS v0.11.0-11.3 Dirty-Rectangle Display Manager & Compositor (/bin/eagledm)
 * Linked dynamically against /lib/libeagleui.so:
 *   - Pre-rendered wallpaper cache + dirty-rectangle compositing & partial VRAM blits
 *   - Runtime TrueType UI typography (LiberationSans-Regular.ttf @ 14px)
 *   - Translucent Top Panel (Eagle System Menu, focused-app Global Menu, live RTC clock)
 *   - Floating Bottom Dock (built-in launchers + auto-discovered .app bundles + minimized tiles)
 */
#include <eagleos/syscall.h>
#include <eagleos/ui.h>
#include <eagleos/wm.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define TOPBAR_H        30
#define TITLEBAR_H      28
#define DOCK_H          50
#define DOCK_MARGIN_B   10
#define SHADOW_PAD      8
#define MAX_WINDOWS     16
#define MAX_DOCK_APPS   12
#define MAX_MENU_ITEMS  6

static const uint8_t cursor_sprite[16][12] = {
    {2,0,0,0,0,0,0,0,0,0,0,0},
    {2,2,0,0,0,0,0,0,0,0,0,0},
    {2,1,2,0,0,0,0,0,0,0,0,0},
    {2,1,1,2,0,0,0,0,0,0,0,0},
    {2,1,1,1,2,0,0,0,0,0,0,0},
    {2,1,1,1,1,2,0,0,0,0,0,0},
    {2,1,1,1,1,1,2,0,0,0,0,0},
    {2,1,1,1,1,1,1,2,0,0,0,0},
    {2,1,1,1,1,1,1,1,2,0,0,0},
    {2,1,1,1,1,1,1,1,1,2,0,0},
    {2,1,1,1,1,1,2,2,2,2,2,0},
    {2,1,1,2,1,1,2,0,0,0,0,0},
    {2,1,2,0,2,1,1,2,0,0,0,0},
    {2,2,0,0,2,1,1,2,0,0,0,0},
    {0,0,0,0,0,2,1,1,2,0,0,0},
    {0,0,0,0,0,0,2,2,0,0,0,0},
};

struct comp_window {
    bool active;
    bool minimized;
    uint32_t id;
    int client_fd;
    int shm_fd;
    size_t shm_size;
    uint32_t *pixels;
    char shm_path[96];

    int x, y;
    int cw, ch;
    char title[64];
    char menu_items[MAX_MENU_ITEMS][20];
    int menu_count;

    uint8_t rx_buf[sizeof(struct eagle_wm_msg)];
    size_t rx_have;
    uint8_t tx_buf[4096];
    size_t tx_len;
};

struct dock_entry {
    char label[20];
    char exec_path[256];
    uint32_t accent_rgb;
    int kind; /* 0 = launch exec_path, 1 = exit compositor */
};

struct compositor {
    int fb_fd;
    int mouse_fd;
    int kbd_fd;
    int srv_fd;

    struct eagleos_fb_info fb_info;
    uint32_t *vram;
    uint32_t *back;
    uint32_t *wallpaper;
    struct ui_surface back_surf;
    ui_font_t *ui_font;
    ui_font_t *title_font;

    int mx, my;
    uint8_t buttons;

    struct comp_window wins[MAX_WINDOWS];
    int z_order[MAX_WINDOWS];
    int z_count;
    uint32_t next_win_id;
    int cascade_step;

    int drag_slot;
    int drag_ox, drag_oy;

    bool sys_menu_open;
    struct dock_entry dock[MAX_DOCK_APPS];
    int dock_count;

    /* Dirty rectangle accumulator [dx0, dx1) x [dy0, dy1) */
    bool dirty_valid;
    int dx0, dy0, dx1, dy1;

    time_t last_sec;
    bool running;
};

static struct compositor g_dm;

static inline bool rects_intersect(int ax0, int ay0, int ax1, int ay1,
                                   int bx0, int by0, int bx1, int by1)
{
    return (ax0 < bx1 && ax1 > bx0 && ay0 < by1 && ay1 > by0);
}

static void mark_dirty(int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0) { return; }
    int x0 = (x < 0) ? 0 : x;
    int y0 = (y < 0) ? 0 : y;
    int x1 = x + w;
    int y1 = y + h;
    if (x1 > (int)g_dm.fb_info.width)  { x1 = (int)g_dm.fb_info.width; }
    if (y1 > (int)g_dm.fb_info.height) { y1 = (int)g_dm.fb_info.height; }
    if (x0 >= x1 || y0 >= y1) { return; }

    if (!g_dm.dirty_valid) {
        g_dm.dirty_valid = true;
        g_dm.dx0 = x0; g_dm.dy0 = y0;
        g_dm.dx1 = x1; g_dm.dy1 = y1;
    } else {
        if (x0 < g_dm.dx0) { g_dm.dx0 = x0; }
        if (y0 < g_dm.dy0) { g_dm.dy0 = y0; }
        if (x1 > g_dm.dx1) { g_dm.dx1 = x1; }
        if (y1 > g_dm.dy1) { g_dm.dy1 = y1; }
    }
}

static void mark_dirty_all(void)
{
    mark_dirty(0, 0, (int)g_dm.fb_info.width, (int)g_dm.fb_info.height);
}

static void mark_window_dirty(const struct comp_window *w)
{
    if (!w || !w->active) { return; }
    mark_dirty(w->x - 1, w->y - 1, w->cw + 4 + SHADOW_PAD, TITLEBAR_H + w->ch + 4 + SHADOW_PAD);
}

static void mark_topbar_dirty(void)
{
    mark_dirty(0, 0, (int)g_dm.fb_info.width, TOPBAR_H);
}

static void mark_sysmenu_dirty(void)
{
    mark_dirty(4, TOPBAR_H, 190, 7 * 26 + 16);
}

static void get_dock_geometry(int *dx_out, int *dy_out, int *dw_out, int *item_w_out)
{
    int item_w = 94;
    int min_slots = 0;
    for (int i = 0; i < g_dm.z_count; i++) {
        if (g_dm.wins[g_dm.z_order[i]].minimized) { min_slots++; }
    }
    int total_items = g_dm.dock_count + min_slots;
    int dw = total_items * item_w + 16;
    int fb_w = (int)g_dm.fb_info.width;
    if (dw > fb_w - 20) {
        dw = fb_w - 20;
        item_w = (total_items > 0) ? ((dw - 16) / total_items) : 76;
    }
    *dx_out = (fb_w - dw) / 2;
    *dy_out = (int)g_dm.fb_info.height - DOCK_H - DOCK_MARGIN_B;
    *dw_out = dw;
    *item_w_out = item_w;
}

static void mark_dock_dirty(void)
{
    mark_dirty(0, (int)g_dm.fb_info.height - DOCK_H - DOCK_MARGIN_B - 4,
               (int)g_dm.fb_info.width, DOCK_H + DOCK_MARGIN_B + 4);
}

static void flush_client_tx(int slot)
{
    struct comp_window *w = &g_dm.wins[slot];
    while (w->active && w->client_fd >= 0 && w->tx_len > 0U) {
        ssize_t n = write(w->client_fd, w->tx_buf, w->tx_len);
        if (n > 0) {
            size_t sent = (size_t)n;
            if (sent < w->tx_len) {
                memmove(w->tx_buf, w->tx_buf + sent, w->tx_len - sent);
            }
            w->tx_len -= sent;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
}

static bool send_msg_to_client(int fd, const struct eagle_wm_msg *msg)
{
    if (fd < 0 || !msg) { return false; }
    int slot = -1;
    for (int i = 0; i < MAX_WINDOWS; i++) {
        if (g_dm.wins[i].active && g_dm.wins[i].client_fd == fd) { slot = i; break; }
    }
    if (slot < 0) { return false; }

    struct comp_window *w = &g_dm.wins[slot];
    flush_client_tx(slot);

    if (msg->type == WM_MSG_MOUSE && w->tx_len >= sizeof(w->tx_buf) / 2U) {
        return true;
    }
    if (w->tx_len + sizeof(*msg) > sizeof(w->tx_buf)) {
        return false;
    }
    memcpy(w->tx_buf + w->tx_len, msg, sizeof(*msg));
    w->tx_len += sizeof(*msg);
    flush_client_tx(slot);
    return true;
}

static void trigger_eagled_cmd(const char *cmd)
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) { return; }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "/run/eagled.sock");
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
        char buf[64];
        int n = snprintf(buf, sizeof(buf), "%s\n", cmd);
        if (n > 0) { (void)write(fd, buf, (size_t)n); }
    }
    close(fd);
}

static void spawn_detached(const char *path)
{
    if (!path || path[0] == '\0') { return; }
    pid_t pid = fork();
    if (pid == 0) {
        if (g_dm.fb_fd >= 0) { close(g_dm.fb_fd); }
        if (g_dm.mouse_fd >= 0) { close(g_dm.mouse_fd); }
        if (g_dm.kbd_fd >= 0) { close(g_dm.kbd_fd); }
        if (g_dm.srv_fd >= 0) { close(g_dm.srv_fd); }
        for (int i = 0; i < MAX_WINDOWS; i++) {
            if (g_dm.wins[i].active) {
                if (g_dm.wins[i].client_fd >= 0) { close(g_dm.wins[i].client_fd); }
                if (g_dm.wins[i].shm_fd >= 0) { close(g_dm.wins[i].shm_fd); }
            }
        }
        char *argv[2];
        argv[0] = (char *)path;
        argv[1] = NULL;
        execv(path, argv);
        _exit(127);
    }
}

static int focused_window_slot(void)
{
    for (int i = g_dm.z_count - 1; i >= 0; i--) {
        int s = g_dm.z_order[i];
        if (g_dm.wins[s].active && !g_dm.wins[s].minimized) { return s; }
    }
    return -1;
}

static void notify_focus_change(int old_slot, int new_slot)
{
    if (old_slot == new_slot) { return; }
    struct eagle_wm_msg msg;
    if (old_slot >= 0 && g_dm.wins[old_slot].active) {
        memset(&msg, 0, sizeof(msg));
        msg.magic = EAGLE_WM_MAGIC;
        msg.type = WM_MSG_FOCUS;
        msg.win_id = g_dm.wins[old_slot].id;
        msg.a = 0;
        (void)send_msg_to_client(g_dm.wins[old_slot].client_fd, &msg);
        mark_window_dirty(&g_dm.wins[old_slot]);
    }
    if (new_slot >= 0 && g_dm.wins[new_slot].active) {
        memset(&msg, 0, sizeof(msg));
        msg.magic = EAGLE_WM_MAGIC;
        msg.type = WM_MSG_FOCUS;
        msg.win_id = g_dm.wins[new_slot].id;
        msg.a = 1;
        (void)send_msg_to_client(g_dm.wins[new_slot].client_fd, &msg);
        mark_window_dirty(&g_dm.wins[new_slot]);
    }
    mark_topbar_dirty();
}

static void raise_window(int slot)
{
    int old_focus = focused_window_slot();
    bool was_min = g_dm.wins[slot].minimized;
    int pos = -1;
    for (int i = 0; i < g_dm.z_count; i++) {
        if (g_dm.z_order[i] == slot) { pos = i; break; }
    }
    if (pos >= 0) {
        for (int i = pos; i + 1 < g_dm.z_count; i++) {
            g_dm.z_order[i] = g_dm.z_order[i + 1];
        }
        g_dm.z_order[g_dm.z_count - 1] = slot;
    }
    g_dm.wins[slot].minimized = false;
    notify_focus_change(old_focus, focused_window_slot());
    mark_window_dirty(&g_dm.wins[slot]);
    if (was_min) { mark_dock_dirty(); }
}

static void destroy_window_slot(int slot)
{
    if (slot < 0 || slot >= MAX_WINDOWS || !g_dm.wins[slot].active) { return; }
    int old_focus = focused_window_slot();
    struct comp_window *w = &g_dm.wins[slot];
    bool was_min = w->minimized;
    mark_window_dirty(w);

    if (w->pixels != NULL && w->shm_size > 0U) { munmap(w->pixels, w->shm_size); }
    if (w->shm_fd >= 0) { close(w->shm_fd); }
    if (w->shm_path[0] != '\0') { (void)unlink(w->shm_path); }
    if (w->client_fd >= 0) { close(w->client_fd); }

    memset(w, 0, sizeof(*w));
    w->client_fd = -1;
    w->shm_fd = -1;

    for (int i = 0; i < g_dm.z_count; i++) {
        if (g_dm.z_order[i] == slot) {
            for (int j = i; j + 1 < g_dm.z_count; j++) {
                g_dm.z_order[j] = g_dm.z_order[j + 1];
            }
            g_dm.z_count--;
            break;
        }
    }
    if (g_dm.drag_slot == slot) { g_dm.drag_slot = -1; }
    notify_focus_change(old_focus, focused_window_slot());
    if (was_min) { mark_dock_dirty(); }
}

static void parse_menu_spec(struct comp_window *w, const char *spec)
{
    w->menu_count = 0;
    if (!spec || spec[0] == '\0') { return; }
    const char *p = spec;
    while (*p != '\0' && w->menu_count < MAX_MENU_ITEMS) {
        while (*p == ' ' || *p == '|') { p++; }
        if (*p == '\0') { break; }
        const char *start = p;
        while (*p != '\0' && *p != '|') { p++; }
        size_t len = (size_t)(p - start);
        while (len > 0U && start[len - 1U] == ' ') { len--; }
        if (len >= sizeof(w->menu_items[0])) { len = sizeof(w->menu_items[0]) - 1U; }
        memcpy(w->menu_items[w->menu_count], start, len);
        w->menu_items[w->menu_count][len] = '\0';
        w->menu_count++;
    }
}

static void handle_client_msg(int slot, const struct eagle_wm_msg *msg)
{
    struct comp_window *w = &g_dm.wins[slot];
    if (msg->magic != EAGLE_WM_MAGIC) {
        destroy_window_slot(slot);
        return;
    }

    switch (msg->type) {
        case WM_MSG_CREATE: {
            int cw = msg->a;
            int ch = msg->b;
            if (cw < 120) { cw = 120; }
            if (ch < 80)  { ch = 80; }
            if (cw > (int)g_dm.fb_info.width - 20) { cw = (int)g_dm.fb_info.width - 20; }
            if (ch > (int)g_dm.fb_info.height - TOPBAR_H - DOCK_H - 40) {
                ch = (int)g_dm.fb_info.height - TOPBAR_H - DOCK_H - 40;
            }

            size_t raw_sz = (size_t)cw * (size_t)ch * sizeof(uint32_t);
            size_t aligned = (raw_sz + 4095U) & ~4095U;
            uint32_t wid = ++g_dm.next_win_id;
            char spath[96];
            snprintf(spath, sizeof(spath), "/dev/shm/wm_%u", wid);
            (void)unlink(spath);

            int sfd = open(spath, O_CREAT | O_RDWR | O_TRUNC, 0666);
            if (sfd < 0 || ftruncate(sfd, (off_t)aligned) != 0) {
                if (sfd >= 0) { close(sfd); (void)unlink(spath); }
                struct eagle_wm_msg err;
                memset(&err, 0, sizeof(err));
                err.magic = EAGLE_WM_MAGIC;
                err.type = WM_MSG_ERROR;
                err.a = errno;
                snprintf(err.text, sizeof(err.text), "shm allocation failed");
                (void)send_msg_to_client(w->client_fd, &err);
                return;
            }

            void *mem = mmap(NULL, aligned, PROT_READ | PROT_WRITE, MAP_SHARED, sfd, 0);
            if (mem == MAP_FAILED || mem == NULL) {
                close(sfd);
                (void)unlink(spath);
                return;
            }

            int old_focus = focused_window_slot();
            w->id = wid;
            w->shm_fd = sfd;
            w->shm_size = aligned;
            w->pixels = (uint32_t *)mem;
            snprintf(w->shm_path, sizeof(w->shm_path), "%s", spath);
            w->cw = cw;
            w->ch = ch;
            w->minimized = false;
            snprintf(w->title, sizeof(w->title), "%.63s", msg->text[0] ? msg->text : "Window");

            if (msg->c >= 0 && msg->d >= TOPBAR_H) {
                w->x = msg->c;
                w->y = msg->d;
            } else {
                int step = g_dm.cascade_step++ % 6;
                w->x = 32 + step * 34;
                w->y = TOPBAR_H + 18 + step * 26;
            }
            if (w->x + w->cw > (int)g_dm.fb_info.width - 8) {
                w->x = (int)g_dm.fb_info.width - w->cw - 8;
            }
            if (w->x < 8) { w->x = 8; }
            if (w->y < TOPBAR_H + 4) { w->y = TOPBAR_H + 4; }

            g_dm.z_order[g_dm.z_count++] = slot;

            struct eagle_wm_msg rep;
            memset(&rep, 0, sizeof(rep));
            rep.magic = EAGLE_WM_MAGIC;
            rep.type = WM_MSG_CREATED;
            rep.win_id = wid;
            rep.a = cw;
            rep.b = ch;
            snprintf(rep.text, sizeof(rep.text), "%s", spath);
            (void)send_msg_to_client(w->client_fd, &rep);

            notify_focus_change(old_focus, slot);
            mark_window_dirty(w);
            break;
        }
        case WM_MSG_DAMAGE:
            if (!w->minimized) {
                if (msg->c > 0 && msg->d > 0) {
                    mark_dirty(w->x + 1 + msg->a, w->y + TITLEBAR_H + msg->b, msg->c, msg->d);
                } else {
                    mark_dirty(w->x + 1, w->y + TITLEBAR_H, w->cw, w->ch);
                }
            }
            break;
        case WM_MSG_SET_TITLE:
            snprintf(w->title, sizeof(w->title), "%.63s", msg->text);
            mark_dirty(w->x, w->y, w->cw + 2, TITLEBAR_H);
            mark_topbar_dirty();
            break;
        case WM_MSG_SET_MENU:
            parse_menu_spec(w, msg->text);
            mark_topbar_dirty();
            break;
        case WM_MSG_DESTROY:
            destroy_window_slot(slot);
            break;
        default:
            break;
    }
}

static bool dock_has_label_ci(const char *label)
{
    for (int i = 0; i < g_dm.dock_count; i++) {
        const char *a = g_dm.dock[i].label;
        const char *b = label;
        bool same = true;
        while (*a || *b) {
            char ca = (*a >= 'A' && *a <= 'Z') ? (char)(*a + 32) : *a;
            char cb = (*b >= 'A' && *b <= 'Z') ? (char)(*b + 32) : *b;
            if (ca != cb) { same = false; break; }
            a++; b++;
        }
        if (same) { return true; }
    }
    return false;
}

static void add_dock_launcher(const char *label, const char *bundle_bin,
                              const char *fallback_bin, uint32_t accent)
{
    if (g_dm.dock_count >= MAX_DOCK_APPS - 1) { return; }
    const char *chosen = (bundle_bin && access(bundle_bin, X_OK) == 0) ? bundle_bin : fallback_bin;
    snprintf(g_dm.dock[g_dm.dock_count].label, sizeof(g_dm.dock[0].label), "%.19s", label);
    snprintf(g_dm.dock[g_dm.dock_count].exec_path, sizeof(g_dm.dock[0].exec_path), "%.255s", chosen);
    g_dm.dock[g_dm.dock_count].accent_rgb = accent;
    g_dm.dock[g_dm.dock_count].kind = 0;
    g_dm.dock_count++;
}

static void scan_dock_apps(void)
{
    g_dm.dock_count = 0;

    add_dock_launcher("Terminal", "/mnt/Applications/Terminal.app/terminal", "/bin/terminal", UI_COL_ACCENT_LIGHT);
    add_dock_launcher("Files",    "/mnt/Applications/Files.app/files",       "/bin/files",    UI_COL_WARN);
    add_dock_launcher("SysMon",   NULL,                                      "/bin/sysmon",   UI_COL_SUCCESS);
    add_dock_launcher("FontView", NULL,                                      "/bin/fontview", 0xA855F7U);

    /* Auto-discover installed .app bundles in /mnt/Applications */
    DIR *d = opendir("/mnt/Applications");
    if (d != NULL) {
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL && g_dm.dock_count < MAX_DOCK_APPS - 1) {
            if (ent->d_name[0] == '.') { continue; }
            size_t nlen = strlen(ent->d_name);
            if (nlen < 5U || strcmp(ent->d_name + nlen - 4U, ".app") != 0) { continue; }

            char pinfo[320];
            snprintf(pinfo, sizeof(pinfo), "/mnt/Applications/%.120s/PKGINFO", ent->d_name);
            FILE *fp = fopen(pinfo, "r");
            if (!fp) { continue; }

            char name[32] = "";
            char bin[64] = "";
            char line[160];
            while (fgets(line, sizeof(line), fp) != NULL) {
                if (strncmp(line, "name", 4) == 0) {
                    char *q1 = strchr(line, '"');
                    char *q2 = q1 ? strchr(q1 + 1, '"') : NULL;
                    if (q1 && q2) {
                        size_t l = (size_t)(q2 - q1 - 1);
                        if (l >= sizeof(name)) { l = sizeof(name) - 1U; }
                        memcpy(name, q1 + 1, l);
                        name[l] = '\0';
                    }
                } else if (strncmp(line, "binary", 6) == 0) {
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

            if (name[0] != '\0' && bin[0] != '\0' && !dock_has_label_ci(name)) {
                snprintf(g_dm.dock[g_dm.dock_count].label, sizeof(g_dm.dock[0].label), "%.15s", name);
                snprintf(g_dm.dock[g_dm.dock_count].exec_path, sizeof(g_dm.dock[0].exec_path),
                         "/mnt/Applications/%.120s/%.60s", ent->d_name, bin);
                g_dm.dock[g_dm.dock_count].accent_rgb = 0xEC4899U;
                g_dm.dock[g_dm.dock_count].kind = 0;
                g_dm.dock_count++;
            }
        }
        closedir(d);
    }

    snprintf(g_dm.dock[g_dm.dock_count].label, sizeof(g_dm.dock[0].label), "Exit");
    g_dm.dock[g_dm.dock_count].exec_path[0] = '\0';
    g_dm.dock[g_dm.dock_count].accent_rgb = UI_COL_DANGER;
    g_dm.dock[g_dm.dock_count].kind = 1;
    g_dm.dock_count++;
}

static void prerender_wallpaper(void)
{
    struct ui_surface ws;
    ui_surface_init_fb(&ws, g_dm.wallpaper, &g_dm.fb_info);
    uint32_t h = g_dm.fb_info.height;
    uint32_t w = g_dm.fb_info.width;
    for (uint32_t y = 0U; y < h; y++) {
        uint32_t r = 11U + (y * 18U) / h;
        uint32_t g = 18U + (y * 28U) / h;
        uint32_t b = 32U + (y * 44U) / h;
        uint32_t packed = ui_pack_rgb(&ws, (r << 16) | (g << 8) | b);
        uint32_t *line = &ws.pixels[y * (uint32_t)ws.stride_px];
        for (uint32_t x = 0U; x < w; x++) { line[x] = packed; }
    }
    ui_font_t *wm_font = ui_font_load(UI_FONT_SANS_PATH, 26);
    const char *wm = "EagleOS v0.11.0";
    int tw = ui_text_width(wm_font, wm);
    int lh = ui_font_line_height(wm_font);
    ui_draw_text(&ws, wm_font, ((int)w - tw) / 2, ((int)h - lh) / 2, wm, 0x24344EU);
    ui_font_free(wm_font);
}

static void blit_window(int slot, bool is_focused)
{
    struct comp_window *w = &g_dm.wins[slot];
    if (!w->active || w->minimized || w->pixels == NULL) { return; }

    int total_h = TITLEBAR_H + w->ch;
    if (!rects_intersect(g_dm.dx0, g_dm.dy0, g_dm.dx1, g_dm.dy1,
                         w->x, w->y, w->x + w->cw + 2 + SHADOW_PAD, w->y + total_h + 2 + SHADOW_PAD)) {
        return;
    }

    struct ui_surface *s = &g_dm.back_surf;
    ui_fill_rect_alpha(s, w->x + 6, w->y + 6, w->cw + 2, total_h + 2, 0x020617U, 125U);

    uint32_t tb_bg = is_focused ? UI_COL_BG : UI_COL_SURFACE;
    uint32_t border = is_focused ? UI_COL_BORDER_FOCUS : UI_COL_BORDER;
    ui_fill_rect(s, w->x, w->y, w->cw + 2, TITLEBAR_H, tb_bg);

    ui_fill_rounded_rect(s, w->x + 10, w->y + 9, 10, 10, 4, is_focused ? UI_COL_DANGER : 0x475569U);
    ui_fill_rounded_rect(s, w->x + 26, w->y + 9, 10, 10, 4, is_focused ? UI_COL_WARN : 0x475569U);
    ui_fill_rounded_rect(s, w->x + 42, w->y + 9, 10, 10, 4, is_focused ? UI_COL_SUCCESS : 0x475569U);

    int ty = w->y + (TITLEBAR_H - ui_font_line_height(g_dm.title_font)) / 2;
    ui_draw_text_clipped(s, g_dm.title_font, w->x + 62, ty, w->cw - 70, w->title,
                         is_focused ? UI_COL_TEXT : UI_COL_MUTED);

    ui_blit_rgb_buffer(s, w->x + 1, w->y + TITLEBAR_H, w->pixels, w->cw, w->ch);
    ui_draw_outline(s, w->x, w->y, w->cw + 2, total_h + 1, border);
}

static void draw_topbar(void)
{
    int fb_w = (int)g_dm.fb_info.width;
    if (!rects_intersect(g_dm.dx0, g_dm.dy0, g_dm.dx1, g_dm.dy1, 0, 0, fb_w, TOPBAR_H)) {
        return;
    }

    struct ui_surface *s = &g_dm.back_surf;
    ui_fill_rect_alpha(s, 0, 0, fb_w, TOPBAR_H, 0x0B1120U, 228U);
    ui_draw_hline(s, 0, TOPBAR_H - 1, fb_w, UI_COL_BORDER);

    int ty = (TOPBAR_H - ui_font_line_height(g_dm.ui_font)) / 2;
    if (g_dm.sys_menu_open) {
        ui_fill_rounded_rect(s, 6, 3, 66, TOPBAR_H - 6, 4, UI_COL_SURFACE);
    }
    ui_draw_text(s, g_dm.ui_font, 16, ty, "Eagle", UI_COL_ACCENT_LIGHT);

    int fslot = focused_window_slot();
    if (fslot >= 0) {
        struct comp_window *fw = &g_dm.wins[fslot];
        int gx = 84;
        int tw = ui_draw_text_clipped(s, g_dm.title_font, gx, ty, 196, fw->title, UI_COL_TEXT);
        gx += tw + 20;
        for (int i = 0; i < fw->menu_count; i++) {
            int mw = ui_draw_text(s, g_dm.ui_font, gx, ty, fw->menu_items[i], UI_COL_TEXT_DIM);
            gx += mw + 18;
        }
    } else {
        ui_draw_text(s, g_dm.ui_font, 84, ty, "Desktop", UI_COL_MUTED);
    }

    struct timespec ts;
    char clk[32] = "00:00:00 UTC";
    if (clock_gettime(CLOCK_REALTIME, &ts) == 0) {
        int64_t day_sec = ts.tv_sec % 86400;
        if (day_sec < 0) { day_sec += 86400; }
        snprintf(clk, sizeof(clk), "%02d:%02d:%02d UTC",
                 (int)(day_sec / 3600), (int)((day_sec % 3600) / 60), (int)(day_sec % 60));
    }
    int cw = ui_text_width(g_dm.ui_font, clk);
    ui_draw_text(s, g_dm.ui_font, fb_w - cw - 12, ty, clk, UI_COL_TEXT_DIM);
}

static void draw_sys_menu_dropdown(void)
{
    if (!g_dm.sys_menu_open) { return; }
    static const char *items[7] = {
        "Terminal",
        "Files",
        "System Monitor",
        "Font & Widget View",
        "Exit to Shell",
        "Reboot",
        "Shutdown"
    };
    int mx = 6, my = TOPBAR_H + 2, mw = 176, row_h = 26;
    int mh = 7 * row_h + 8;
    if (!rects_intersect(g_dm.dx0, g_dm.dy0, g_dm.dx1, g_dm.dy1,
                         mx, my, mx + mw + 6, my + mh + 6)) {
        return;
    }

    struct ui_surface *s = &g_dm.back_surf;
    ui_fill_rect_alpha(s, mx + 4, my + 4, mw, mh, 0x020617U, 145U);
    ui_fill_rounded_rect_alpha(s, mx, my, mw, mh, 5, UI_COL_BG, 244U);
    ui_draw_outline(s, mx, my, mw, mh, 0x475569U);

    int lh = ui_font_line_height(g_dm.ui_font);
    for (int i = 0; i < 7; i++) {
        int ry = my + 4 + i * row_h;
        bool hover = (g_dm.mx >= mx && g_dm.mx < mx + mw &&
                      g_dm.my >= ry && g_dm.my < ry + row_h);
        if (hover) { ui_fill_rect(s, mx + 3, ry, mw - 6, row_h, UI_COL_SURFACE); }
        uint32_t col = (i >= 5) ? 0xFCA5A5U : UI_COL_TEXT_DIM;
        ui_draw_text(s, g_dm.ui_font, mx + 12, ry + (row_h - lh) / 2, items[i], col);
    }
}

static void draw_dock(void)
{
    int dx, dy, dw, item_w;
    get_dock_geometry(&dx, &dy, &dw, &item_w);
    if (!rects_intersect(g_dm.dx0, g_dm.dy0, g_dm.dx1, g_dm.dy1,
                         dx, dy, dx + dw + 6, dy + DOCK_H + 6)) {
        return;
    }

    struct ui_surface *s = &g_dm.back_surf;
    ui_fill_rect_alpha(s, dx + 4, dy + 4, dw, DOCK_H, 0x020617U, 120U);
    ui_fill_rounded_rect_alpha(s, dx, dy, dw, DOCK_H, 8, UI_COL_BG, 222U);
    ui_draw_outline(s, dx, dy, dw, DOCK_H, UI_COL_BORDER);

    int lh = ui_font_line_height(g_dm.ui_font);
    int slot_idx = 0;
    for (int i = 0; i < g_dm.dock_count; i++, slot_idx++) {
        int ix = dx + 8 + slot_idx * item_w;
        int iy = dy + 6;
        int iw = item_w - 8;
        int ih = DOCK_H - 12;
        bool hover = (g_dm.mx >= ix && g_dm.mx < ix + iw && g_dm.my >= iy && g_dm.my < iy + ih);
        ui_fill_rounded_rect(s, ix, iy, iw, ih, 5, hover ? 0x334155U : UI_COL_SURFACE);
        ui_fill_rect(s, ix + 4, iy, iw - 8, 3, g_dm.dock[i].accent_rgb);
        int tw = ui_text_width(g_dm.ui_font, g_dm.dock[i].label);
        int tx = ix + (iw - tw) / 2;
        if (tx < ix + 6) { tx = ix + 6; }
        ui_draw_text_clipped(s, g_dm.ui_font, tx, iy + (ih - lh) / 2 + 1, iw - 10,
                             g_dm.dock[i].label, UI_COL_TEXT);
    }

    for (int i = 0; i < g_dm.z_count; i++) {
        struct comp_window *w = &g_dm.wins[g_dm.z_order[i]];
        if (!w->minimized) { continue; }
        int ix = dx + 8 + slot_idx * item_w;
        int iy = dy + 6;
        int iw = item_w - 8;
        int ih = DOCK_H - 12;
        bool hover = (g_dm.mx >= ix && g_dm.mx < ix + iw && g_dm.my >= iy && g_dm.my < iy + ih);
        ui_fill_rounded_rect(s, ix, iy, iw, ih, 5, hover ? 0x334155U : UI_COL_SURFACE);
        ui_fill_rect(s, ix + 4, iy, iw - 8, 3, UI_COL_WARN);
        ui_draw_text_clipped(s, g_dm.ui_font, ix + 8, iy + (ih - lh) / 2 + 1, iw - 12,
                             w->title, 0xFDE68AU);
        slot_idx++;
    }
}

static void draw_cursor(void)
{
    if (!rects_intersect(g_dm.dx0, g_dm.dy0, g_dm.dx1, g_dm.dy1,
                         g_dm.mx, g_dm.my, g_dm.mx + 12, g_dm.my + 16)) {
        return;
    }
    struct ui_surface *s = &g_dm.back_surf;
    for (int r = 0; r < 16; r++) {
        for (int c = 0; c < 12; c++) {
            uint8_t p = cursor_sprite[r][c];
            if (p == 1U) { ui_put_px(s, g_dm.mx + c, g_dm.my + r, UI_COL_TEXT); }
            else if (p == 2U) { ui_put_px(s, g_dm.mx + c, g_dm.my + r, UI_COL_BG); }
        }
    }
}

static void composite_dirty(void)
{
    if (!g_dm.dirty_valid) { return; }

    int x0 = g_dm.dx0, y0 = g_dm.dy0, x1 = g_dm.dx1, y1 = g_dm.dy1;
    int copy_w = x1 - x0;
    size_t row_bytes = (size_t)copy_w * sizeof(uint32_t);
    size_t stride = (size_t)g_dm.back_surf.stride_px;

    /* 1. Restore dirty slice from cached wallpaper */
    for (int y = y0; y < y1; y++) {
        size_t off = (size_t)y * stride + (size_t)x0;
        memcpy(&g_dm.back[off], &g_dm.wallpaper[off], row_bytes);
    }

    /* 2. Clip all drawing strictly to the dirty rect */
    ui_surface_set_clip(&g_dm.back_surf, x0, y0, x1, y1);

    int fslot = focused_window_slot();
    for (int i = 0; i < g_dm.z_count; i++) {
        int s = g_dm.z_order[i];
        blit_window(s, s == fslot);
    }
    draw_dock();
    draw_topbar();
    draw_sys_menu_dropdown();
    draw_cursor();

    ui_surface_reset_clip(&g_dm.back_surf);

    /* 3. Partial VRAM blit: copy ONLY the dirty scanline segments */
    for (int y = y0; y < y1; y++) {
        size_t off = (size_t)y * stride + (size_t)x0;
        memcpy(&g_dm.vram[off], &g_dm.back[off], row_bytes);
    }

    g_dm.dirty_valid = false;
}

static bool handle_topbar_click(int mx, int my)
{
    if (my >= TOPBAR_H) { return false; }
    if (mx >= 4 && mx < 76) {
        g_dm.sys_menu_open = !g_dm.sys_menu_open;
        mark_topbar_dirty();
        mark_sysmenu_dirty();
        return true;
    }

    int fslot = focused_window_slot();
    if (fslot >= 0) {
        struct comp_window *fw = &g_dm.wins[fslot];
        int tw = ui_text_width(g_dm.title_font, fw->title);
        if (tw > 196) { tw = 196; }
        int gx = 84 + tw + 20;
        for (int i = 0; i < fw->menu_count; i++) {
            int mw = ui_text_width(g_dm.ui_font, fw->menu_items[i]);
            if (mx >= gx - 6 && mx <= gx + mw + 6) {
                struct eagle_wm_msg act;
                memset(&act, 0, sizeof(act));
                act.magic = EAGLE_WM_MAGIC;
                act.type = WM_MSG_MENU_ACT;
                act.win_id = fw->id;
                act.a = i;
                (void)send_msg_to_client(fw->client_fd, &act);
                if (g_dm.sys_menu_open) {
                    g_dm.sys_menu_open = false;
                    mark_sysmenu_dirty();
                }
                return true;
            }
            gx += mw + 18;
        }
    }
    if (g_dm.sys_menu_open) {
        g_dm.sys_menu_open = false;
        mark_topbar_dirty();
        mark_sysmenu_dirty();
    }
    return true;
}

static bool handle_sys_menu_click(int mx, int my)
{
    if (!g_dm.sys_menu_open) { return false; }
    int x0 = 6, y0 = TOPBAR_H + 2, mw = 176, row_h = 26, mh = 7 * row_h + 8;
    g_dm.sys_menu_open = false;
    mark_topbar_dirty();
    mark_sysmenu_dirty();
    if (mx < x0 || mx >= x0 + mw || my < y0 || my >= y0 + mh) { return false; }

    int idx = (my - (y0 + 4)) / row_h;
    if (idx == 0) {
        spawn_detached(access("/mnt/Applications/Terminal.app/terminal", X_OK) == 0
                           ? "/mnt/Applications/Terminal.app/terminal" : "/bin/terminal");
    } else if (idx == 1) {
        spawn_detached(access("/mnt/Applications/Files.app/files", X_OK) == 0
                           ? "/mnt/Applications/Files.app/files" : "/bin/files");
    } else if (idx == 2) { spawn_detached("/bin/sysmon"); }
    else if (idx == 3) { spawn_detached("/bin/fontview"); }
    else if (idx == 4) { g_dm.running = false; }
    else if (idx == 5) { trigger_eagled_cmd("reboot"); g_dm.running = false; }
    else if (idx == 6) { trigger_eagled_cmd("poweroff"); g_dm.running = false; }
    return true;
}

static bool handle_dock_click(int mx, int my)
{
    int dx, dy, dw, item_w;
    get_dock_geometry(&dx, &dy, &dw, &item_w);
    if (mx < dx || mx >= dx + dw || my < dy || my >= dy + DOCK_H) { return false; }

    int slot_idx = 0;
    for (int i = 0; i < g_dm.dock_count; i++, slot_idx++) {
        int ix = dx + 8 + slot_idx * item_w;
        int iw = item_w - 8;
        if (mx >= ix && mx < ix + iw) {
            if (g_dm.dock[i].kind == 1) { g_dm.running = false; }
            else { spawn_detached(g_dm.dock[i].exec_path); }
            return true;
        }
    }

    for (int i = 0; i < g_dm.z_count; i++) {
        int s = g_dm.z_order[i];
        if (!g_dm.wins[s].minimized) { continue; }
        int ix = dx + 8 + slot_idx * item_w;
        int iw = item_w - 8;
        if (mx >= ix && mx < ix + iw) {
            raise_window(s);
            return true;
        }
        slot_idx++;
    }
    return true;
}

static void handle_mouse_event(const struct eagleos_mouse_event *ev)
{
    int old_mx = g_dm.mx;
    int old_my = g_dm.my;
    uint8_t prev_btn = g_dm.buttons;

    g_dm.mx += (int)ev->dx;
    g_dm.my += (int)ev->dy;
    if (g_dm.mx < 0) { g_dm.mx = 0; }
    if (g_dm.my < 0) { g_dm.my = 0; }
    if (g_dm.mx >= (int)g_dm.fb_info.width)  { g_dm.mx = (int)g_dm.fb_info.width - 1; }
    if (g_dm.my >= (int)g_dm.fb_info.height) { g_dm.my = (int)g_dm.fb_info.height - 1; }
    g_dm.buttons = ev->buttons;

    /* Mark ONLY old and new cursor bounds dirty (12x16 px!) */
    mark_dirty(old_mx, old_my, 12, 16);
    mark_dirty(g_dm.mx, g_dm.my, 12, 16);

    int dock_top = (int)g_dm.fb_info.height - DOCK_H - DOCK_MARGIN_B;
    if (old_my >= dock_top - 4 || g_dm.my >= dock_top - 4) { mark_dock_dirty(); }
    if (g_dm.sys_menu_open && (old_mx < 190 || g_dm.mx < 190) && (old_my < 250 || g_dm.my < 250)) {
        mark_sysmenu_dirty();
    }

    bool left_down = (g_dm.buttons & EAGLEOS_MOUSE_BTN_LEFT) != 0U;
    bool left_press = left_down && ((prev_btn & EAGLEOS_MOUSE_BTN_LEFT) == 0U);

    if (!left_down) { g_dm.drag_slot = -1; }
    if (g_dm.drag_slot >= 0) {
        struct comp_window *dw = &g_dm.wins[g_dm.drag_slot];
        mark_window_dirty(dw);
        dw->x = g_dm.mx - g_dm.drag_ox;
        dw->y = g_dm.my - g_dm.drag_oy;
        if (dw->y < TOPBAR_H) { dw->y = TOPBAR_H; }
        mark_window_dirty(dw);
        return;
    }

    if (left_press) {
        if (handle_sys_menu_click(g_dm.mx, g_dm.my)) { return; }
        if (handle_topbar_click(g_dm.mx, g_dm.my)) { return; }
        if (handle_dock_click(g_dm.mx, g_dm.my)) { return; }

        for (int i = g_dm.z_count - 1; i >= 0; i--) {
            int s = g_dm.z_order[i];
            struct comp_window *w = &g_dm.wins[s];
            if (!w->active || w->minimized) { continue; }
            if (g_dm.mx >= w->x && g_dm.mx < w->x + w->cw + 2 &&
                g_dm.my >= w->y && g_dm.my < w->y + TITLEBAR_H + w->ch + 1) {
                raise_window(s);
                if (g_dm.my < w->y + TITLEBAR_H) {
                    if (g_dm.mx >= w->x + 8 && g_dm.mx <= w->x + 22 &&
                        g_dm.my >= w->y + 7 && g_dm.my <= w->y + 21) {
                        struct eagle_wm_msg cr;
                        memset(&cr, 0, sizeof(cr));
                        cr.magic = EAGLE_WM_MAGIC;
                        cr.type = WM_MSG_CLOSE_REQ;
                        cr.win_id = w->id;
                        (void)send_msg_to_client(w->client_fd, &cr);
                        return;
                    }
                    if (g_dm.mx >= w->x + 24 && g_dm.mx <= w->x + 38 &&
                        g_dm.my >= w->y + 7 && g_dm.my <= w->y + 21) {
                        int old_focus = focused_window_slot();
                        mark_window_dirty(w);
                        w->minimized = true;
                        notify_focus_change(old_focus, focused_window_slot());
                        mark_dock_dirty();
                        return;
                    }
                    if (g_dm.mx >= w->x + 40 && g_dm.mx <= w->x + 54 &&
                        g_dm.my >= w->y + 7 && g_dm.my <= w->y + 21) {
                        mark_window_dirty(w);
                        w->x = ((int)g_dm.fb_info.width - w->cw) / 2;
                        w->y = TOPBAR_H + ((int)g_dm.fb_info.height - TOPBAR_H - DOCK_H - TITLEBAR_H - w->ch) / 2;
                        if (w->y < TOPBAR_H + 4) { w->y = TOPBAR_H + 4; }
                        mark_window_dirty(w);
                        return;
                    }
                    g_dm.drag_slot = s;
                    g_dm.drag_ox = g_dm.mx - w->x;
                    g_dm.drag_oy = g_dm.my - w->y;
                    return;
                }
                break;
            }
        }
    }

    int fslot = focused_window_slot();
    if (fslot >= 0) {
        struct comp_window *fw = &g_dm.wins[fslot];
        int lx = g_dm.mx - (fw->x + 1);
        int ly = g_dm.my - (fw->y + TITLEBAR_H);
        if ((lx >= 0 && ly >= 0 && lx < fw->cw && ly < fw->ch) || g_dm.buttons != 0U) {
            struct eagle_wm_msg mm;
            memset(&mm, 0, sizeof(mm));
            mm.magic = EAGLE_WM_MAGIC;
            mm.type = WM_MSG_MOUSE;
            mm.win_id = fw->id;
            mm.a = lx;
            mm.b = ly;
            mm.c = (int32_t)g_dm.buttons;
            mm.d = (int32_t)ev->dz;
            (void)send_msg_to_client(fw->client_fd, &mm);
        }
    }
}

static void handle_key_event(const struct eagleos_key_event *ev)
{
    if (ev->state == EAGLEOS_KEY_STATE_PRESS &&
        (ev->modifiers & EAGLEOS_MOD_ALT) != 0U &&
        (ev->codepoint == 'q' || ev->codepoint == 'Q')) {
        g_dm.running = false;
        return;
    }

    int fslot = focused_window_slot();
    if (fslot >= 0) {
        struct comp_window *fw = &g_dm.wins[fslot];
        struct eagle_wm_msg km;
        memset(&km, 0, sizeof(km));
        km.magic = EAGLE_WM_MAGIC;
        km.type = WM_MSG_KEY;
        km.win_id = fw->id;
        km.a = (int32_t)ev->scancode;
        km.b = (int32_t)ev->state;
        km.c = (int32_t)ev->modifiers;
        km.d = (int32_t)ev->codepoint;
        (void)send_msg_to_client(fw->client_fd, &km);
    }
}

static void on_sigterm(int sig) { (void)sig; g_dm.running = false; }

int main(int argc, char **argv)
{
    bool demo_mode = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--demo") == 0) { demo_mode = true; }
    }

    memset(&g_dm, 0, sizeof(g_dm));
    g_dm.fb_fd = -1;
    g_dm.mouse_fd = -1;
    g_dm.kbd_fd = -1;
    g_dm.srv_fd = -1;
    g_dm.drag_slot = -1;
    for (int i = 0; i < MAX_WINDOWS; i++) {
        g_dm.wins[i].client_fd = -1;
        g_dm.wins[i].shm_fd = -1;
    }

    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, on_sigterm);
    signal(SIGINT, on_sigterm);

    g_dm.fb_fd = open("/dev/fb0", O_RDWR);
    if (g_dm.fb_fd < 0) { perror("eagledm: /dev/fb0"); return 1; }
    if (ioctl(g_dm.fb_fd, EAGLEOS_FBIOGET_INFO, &g_dm.fb_info) != 0 ||
        g_dm.fb_info.width == 0U || g_dm.fb_info.size == 0U) {
        fprintf(stderr, "eagledm: FBIOGET_INFO failed\n");
        close(g_dm.fb_fd);
        return 1;
    }

    g_dm.vram = (uint32_t *)mmap(NULL, g_dm.fb_info.size, PROT_READ | PROT_WRITE,
                                 MAP_SHARED, g_dm.fb_fd, 0);
    g_dm.back = (uint32_t *)mmap(NULL, g_dm.fb_info.size, PROT_READ | PROT_WRITE,
                                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    g_dm.wallpaper = (uint32_t *)mmap(NULL, g_dm.fb_info.size, PROT_READ | PROT_WRITE,
                                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (g_dm.vram == MAP_FAILED || g_dm.back == MAP_FAILED || g_dm.wallpaper == MAP_FAILED) {
        fprintf(stderr, "eagledm: framebuffer mmap failed\n");
        close(g_dm.fb_fd);
        return 1;
    }
    ui_surface_init_fb(&g_dm.back_surf, g_dm.back, &g_dm.fb_info);

    g_dm.ui_font = ui_font_load(UI_FONT_SANS_PATH, 14);
    g_dm.title_font = ui_font_load(UI_FONT_SANS_PATH, 14);

    g_dm.mouse_fd = open("/dev/input/mouse0", O_RDONLY | O_NONBLOCK);
    g_dm.kbd_fd   = open("/dev/input/kbd0",   O_RDONLY | O_NONBLOCK);

    (void)mkdir("/run", 0755);
    (void)unlink(EAGLE_WM_SOCK_PATH);
    g_dm.srv_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    if (g_dm.srv_fd < 0) { perror("eagledm: socket"); return 1; }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", EAGLE_WM_SOCK_PATH);
    if (bind(g_dm.srv_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(g_dm.srv_fd, 16) != 0) {
        perror("eagledm: bind/listen");
        close(g_dm.srv_fd);
        return 1;
    }

    uint32_t gfx_on = 1U;
    (void)ioctl(g_dm.fb_fd, EAGLEOS_FBIOSET_MODE, &gfx_on);

    g_dm.mx = (int)g_dm.fb_info.width / 2;
    g_dm.my = (int)g_dm.fb_info.height / 2;
    g_dm.running = true;
    scan_dock_apps();
    prerender_wallpaper();
    mark_dirty_all();

    if (demo_mode) {
        spawn_detached(access("/mnt/Applications/Terminal.app/terminal", X_OK) == 0
                           ? "/mnt/Applications/Terminal.app/terminal" : "/bin/terminal");
        spawn_detached(access("/mnt/Applications/Files.app/files", X_OK) == 0
                           ? "/mnt/Applications/Files.app/files" : "/bin/files");
    }

    while (g_dm.running) {
        while (waitpid(-1, NULL, WNOHANG) > 0) {}

        struct timespec now_ts;
        if (clock_gettime(CLOCK_REALTIME, &now_ts) == 0 && now_ts.tv_sec != g_dm.last_sec) {
            g_dm.last_sec = now_ts.tv_sec;
            mark_dirty((int)g_dm.fb_info.width - 140, 0, 140, TOPBAR_H);
        }

        if (g_dm.dirty_valid) {
            composite_dirty();
        }

        struct pollfd pfds[3 + MAX_WINDOWS];
        int pmap[3 + MAX_WINDOWS];
        nfds_t nfds = 0;

        if (g_dm.mouse_fd >= 0) {
            pfds[nfds].fd = g_dm.mouse_fd; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0;
            pmap[nfds++] = -1;
        }
        if (g_dm.kbd_fd >= 0) {
            pfds[nfds].fd = g_dm.kbd_fd; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0;
            pmap[nfds++] = -2;
        }
        pfds[nfds].fd = g_dm.srv_fd; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0;
        pmap[nfds++] = -3;

        for (int i = 0; i < MAX_WINDOWS; i++) {
            if (g_dm.wins[i].active && g_dm.wins[i].client_fd >= 0) {
                pfds[nfds].fd = g_dm.wins[i].client_fd;
                pfds[nfds].events = POLLIN | ((g_dm.wins[i].tx_len > 0U) ? POLLOUT : 0);
                pfds[nfds].revents = 0;
                pmap[nfds++] = i;
            }
        }

        int pr = poll(pfds, nfds, 100);
        if (pr <= 0) { continue; }

        for (nfds_t i = 0; i < nfds; i++) {
            if (pfds[i].revents == 0) { continue; }
            int tag = pmap[i];
            if (tag == -1) {
                struct eagleos_mouse_event mev[32];
                ssize_t n = read(g_dm.mouse_fd, mev, sizeof(mev));
                if (n > 0) {
                    size_t cnt = (size_t)n / sizeof(mev[0]);
                    size_t k = 0U;
                    while (k < cnt) {
                        struct eagleos_mouse_event acc = mev[k++];
                        while (k < cnt && mev[k].buttons == acc.buttons) {
                            int32_t sdx = (int32_t)acc.dx + (int32_t)mev[k].dx;
                            int32_t sdy = (int32_t)acc.dy + (int32_t)mev[k].dy;
                            int32_t sdz = (int32_t)acc.dz + (int32_t)mev[k].dz;
                            if (sdz > 120) { sdz = 120; }
                            if (sdz < -120) { sdz = -120; }
                            acc.dx = (int16_t)sdx;
                            acc.dy = (int16_t)sdy;
                            acc.dz = (int8_t)sdz;
                            k++;
                        }
                        handle_mouse_event(&acc);
                    }
                }
            } else if (tag == -2) {
                struct eagleos_key_event kev[16];
                ssize_t n = read(g_dm.kbd_fd, kev, sizeof(kev));
                if (n > 0) {
                    size_t cnt = (size_t)n / sizeof(kev[0]);
                    for (size_t k = 0U; k < cnt; k++) { handle_key_event(&kev[k]); }
                }
            } else if (tag == -3) {
                int cfd = accept(g_dm.srv_fd, NULL, NULL);
                if (cfd >= 0) {
                    int free_slot = -1;
                    for (int s = 0; s < MAX_WINDOWS; s++) {
                        if (!g_dm.wins[s].active) { free_slot = s; break; }
                    }
                    if (free_slot >= 0) {
                        int fl = fcntl(cfd, F_GETFL, 0);
                        if (fl >= 0) { (void)fcntl(cfd, F_SETFL, fl | O_NONBLOCK); }
                        memset(&g_dm.wins[free_slot], 0, sizeof(g_dm.wins[free_slot]));
                        g_dm.wins[free_slot].active = true;
                        g_dm.wins[free_slot].client_fd = cfd;
                        g_dm.wins[free_slot].shm_fd = -1;
                    } else {
                        close(cfd);
                    }
                }
            } else if (tag >= 0) {
                struct comp_window *w = &g_dm.wins[tag];
                if (!w->active) { continue; }
                if ((pfds[i].revents & POLLOUT) != 0) {
                    flush_client_tx(tag);
                }
                if ((pfds[i].revents & (POLLIN | POLLHUP | POLLERR)) == 0) { continue; }
                ssize_t n = read(w->client_fd, w->rx_buf + w->rx_have,
                                 sizeof(struct eagle_wm_msg) - w->rx_have);
                if (n > 0) {
                    w->rx_have += (size_t)n;
                    if (w->rx_have == sizeof(struct eagle_wm_msg)) {
                        struct eagle_wm_msg msg;
                        memcpy(&msg, w->rx_buf, sizeof(msg));
                        w->rx_have = 0U;
                        handle_client_msg(tag, &msg);
                    }
                } else if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                    destroy_window_slot(tag);
                }
            }
        }
    }

    for (int i = 0; i < MAX_WINDOWS; i++) {
        if (g_dm.wins[i].active) { destroy_window_slot(i); }
    }
    if (g_dm.srv_fd >= 0) { close(g_dm.srv_fd); }
    (void)unlink(EAGLE_WM_SOCK_PATH);

    uint32_t gfx_off = 0U;
    (void)ioctl(g_dm.fb_fd, EAGLEOS_FBIOSET_MODE, &gfx_off);
    ui_font_free(g_dm.title_font);
    ui_font_free(g_dm.ui_font);
    if (g_dm.kbd_fd >= 0) { close(g_dm.kbd_fd); }
    if (g_dm.mouse_fd >= 0) { close(g_dm.mouse_fd); }
    munmap(g_dm.wallpaper, g_dm.fb_info.size);
    munmap(g_dm.back, g_dm.fb_info.size);
    munmap(g_dm.vram, g_dm.fb_info.size);
    close(g_dm.fb_fd);
    return 0;
}
