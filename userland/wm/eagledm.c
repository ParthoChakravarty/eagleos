/*
 * EagleOS v0.11.0-11.2 Display Manager & Compositor (/bin/eagledm)
 * Features:
 *   - /dev/fb0 VRAM mmap + flicker-free software backbuffer
 *   - /dev/input/mouse0 + /dev/input/kbd0 event loop via non-spinning poll()
 *   - /run/eagle-wm.sock AF_UNIX IPC + /dev/shm zero-copy window surfaces
 *   - Translucent dark-slate Top Panel (System Menu, Global Menu bar, live RTC clock)
 *   - Floating Bottom Dock (built-in launchers + auto-discovered .app bundles in /mnt/Applications)
 *   - Window Z-order, focus, titlebar dragging, minimize, close, drop shadows, AA 9x18 text
 */
#include <eagleos/font_aa.h>
#include <eagleos/syscall.h>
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
#define MAX_WINDOWS     16
#define MAX_DOCK_APPS   12
#define MAX_MENU_ITEMS  6

/* 12x16 arrow cursor sprite (1 = white fill, 2 = dark border) */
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
    uint32_t *pixels; /* client-written 0x00RRGGBB buffer in /dev/shm */
    char shm_path[96];

    int x, y;         /* outer window top-left (including TITLEBAR_H) */
    int cw, ch;       /* client area dimensions */
    char title[64];
    char menu_items[MAX_MENU_ITEMS][20];
    int menu_count;

    uint8_t rx_buf[sizeof(struct eagle_wm_msg)];
    size_t rx_have;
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
    uint32_t stride_px;

    int mx, my;
    uint8_t buttons;

    struct comp_window wins[MAX_WINDOWS];
    int z_order[MAX_WINDOWS]; /* indices into wins[], bottom -> top */
    int z_count;
    uint32_t next_win_id;
    int cascade_step;

    int drag_slot;
    int drag_ox, drag_oy;

    bool sys_menu_open;
    struct dock_entry dock[MAX_DOCK_APPS];
    int dock_count;

    time_t last_sec;
    bool dirty;
    bool running;
};

static struct compositor g_dm;

static inline uint32_t pack_rgb(uint32_t rgb)
{
    uint32_t r = (rgb >> 16) & 0xFFU;
    uint32_t g = (rgb >> 8) & 0xFFU;
    uint32_t b = rgb & 0xFFU;
    return (r << g_dm.fb_info.red_shift) |
           (g << g_dm.fb_info.green_shift) |
           (b << g_dm.fb_info.blue_shift);
}

static inline uint32_t unpack_rgb(uint32_t packed)
{
    uint32_t r = (packed >> g_dm.fb_info.red_shift) & 0xFFU;
    uint32_t g = (packed >> g_dm.fb_info.green_shift) & 0xFFU;
    uint32_t b = (packed >> g_dm.fb_info.blue_shift) & 0xFFU;
    return (r << 16) | (g << 8) | b;
}

static inline void put_px(int x, int y, uint32_t rgb)
{
    if (x < 0 || y < 0 || (uint32_t)x >= g_dm.fb_info.width || (uint32_t)y >= g_dm.fb_info.height) {
        return;
    }
    g_dm.back[(uint32_t)y * g_dm.stride_px + (uint32_t)x] = pack_rgb(rgb);
}

static inline void blend_px(int x, int y, uint32_t rgb, uint32_t alpha)
{
    if (x < 0 || y < 0 || (uint32_t)x >= g_dm.fb_info.width || (uint32_t)y >= g_dm.fb_info.height || alpha == 0U) {
        return;
    }
    uint32_t idx = (uint32_t)y * g_dm.stride_px + (uint32_t)x;
    if (alpha >= 255U) { g_dm.back[idx] = pack_rgb(rgb); return; }
    uint32_t dst = unpack_rgb(g_dm.back[idx]);
    uint32_t inv = 255U - alpha;
    uint32_t r = (((rgb >> 16) & 0xFFU) * alpha + ((dst >> 16) & 0xFFU) * inv + 127U) / 255U;
    uint32_t g = (((rgb >> 8) & 0xFFU) * alpha + ((dst >> 8) & 0xFFU) * inv + 127U) / 255U;
    uint32_t b = ((rgb & 0xFFU) * alpha + (dst & 0xFFU) * inv + 127U) / 255U;
    g_dm.back[idx] = pack_rgb((r << 16) | (g << 8) | b);
}

static void fill_rect(int x, int y, int w, int h, uint32_t rgb)
{
    if (w <= 0 || h <= 0) { return; }
    int x0 = (x < 0) ? 0 : x;
    int y0 = (y < 0) ? 0 : y;
    int x1 = x + w;
    int y1 = y + h;
    if (x1 > (int)g_dm.fb_info.width)  { x1 = (int)g_dm.fb_info.width; }
    if (y1 > (int)g_dm.fb_info.height) { y1 = (int)g_dm.fb_info.height; }
    uint32_t packed = pack_rgb(rgb);
    for (int r = y0; r < y1; r++) {
        uint32_t *line = &g_dm.back[(uint32_t)r * g_dm.stride_px];
        for (int c = x0; c < x1; c++) { line[c] = packed; }
    }
}

static void fill_rect_alpha(int x, int y, int w, int h, uint32_t rgb, uint32_t alpha)
{
    if (w <= 0 || h <= 0) { return; }
    int x0 = (x < 0) ? 0 : x;
    int y0 = (y < 0) ? 0 : y;
    int x1 = x + w;
    int y1 = y + h;
    if (x1 > (int)g_dm.fb_info.width)  { x1 = (int)g_dm.fb_info.width; }
    if (y1 > (int)g_dm.fb_info.height) { y1 = (int)g_dm.fb_info.height; }
    for (int r = y0; r < y1; r++) {
        for (int c = x0; c < x1; c++) { blend_px(c, r, rgb, alpha); }
    }
}

static void draw_outline(int x, int y, int w, int h, uint32_t rgb)
{
    fill_rect(x, y, w, 1, rgb);
    fill_rect(x, y + h - 1, w, 1, rgb);
    fill_rect(x, y, 1, h, rgb);
    fill_rect(x + w - 1, y, 1, h, rgb);
}

static void draw_text_aa(int x, int y, const char *txt, uint32_t rgb)
{
    if (!txt) { return; }
    int cx = x;
    while (*txt != '\0') {
        uint8_t ch = (uint8_t)*txt++;
        const uint8_t *alpha = (ch >= CONSOLE_FONT_ASCII_FIRST && ch <= CONSOLE_FONT_ASCII_LAST)
                                   ? console_font_ascii[ch - CONSOLE_FONT_ASCII_FIRST]
                                   : console_font_ascii['?' - CONSOLE_FONT_ASCII_FIRST];
        for (int r = 0; r < (int)CONSOLE_FONT_HEIGHT; r++) {
            for (int c = 0; c < (int)CONSOLE_FONT_WIDTH; c++) {
                uint8_t a = alpha[r * (int)CONSOLE_FONT_WIDTH + c];
                if (a != 0U) { blend_px(cx + c, y + r, rgb, a); }
            }
        }
        cx += (int)CONSOLE_FONT_WIDTH;
    }
}

static void draw_text_aa_clipped(int x, int y, int max_px, const char *txt, uint32_t rgb)
{
    if (!txt || max_px < (int)CONSOLE_FONT_WIDTH) { return; }
    int max_chars = max_px / (int)CONSOLE_FONT_WIDTH;
    char tmp[96];
    int len = (int)strlen(txt);
    if (len > max_chars) { len = max_chars; }
    if (len >= (int)sizeof(tmp)) { len = (int)sizeof(tmp) - 1; }
    memcpy(tmp, txt, (size_t)len);
    tmp[len] = '\0';
    draw_text_aa(x, y, tmp, rgb);
}

static bool send_msg_to_client(int fd, const struct eagle_wm_msg *msg)
{
    if (fd < 0 || !msg) { return false; }
    const uint8_t *p = (const uint8_t *)msg;
    size_t sent = 0U;
    while (sent < sizeof(*msg)) {
        ssize_t n = write(fd, p + sent, sizeof(*msg) - sent);
        if (n < 0) {
            if (errno == EINTR) { continue; }
            return false;
        }
        if (n == 0) { return false; }
        sent += (size_t)n;
    }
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
        if (g_dm.wins[s].active && !g_dm.wins[s].minimized) {
            return s;
        }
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
    }
    if (new_slot >= 0 && g_dm.wins[new_slot].active) {
        memset(&msg, 0, sizeof(msg));
        msg.magic = EAGLE_WM_MAGIC;
        msg.type = WM_MSG_FOCUS;
        msg.win_id = g_dm.wins[new_slot].id;
        msg.a = 1;
        (void)send_msg_to_client(g_dm.wins[new_slot].client_fd, &msg);
    }
}

static void raise_window(int slot)
{
    int old_focus = focused_window_slot();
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
    g_dm.dirty = true;
}

static void destroy_window_slot(int slot)
{
    if (slot < 0 || slot >= MAX_WINDOWS || !g_dm.wins[slot].active) { return; }
    int old_focus = focused_window_slot();
    struct comp_window *w = &g_dm.wins[slot];

    if (w->pixels != NULL && w->shm_size > 0U) {
        munmap(w->pixels, w->shm_size);
    }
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
    g_dm.dirty = true;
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
                w->x = 40 + step * 36;
                w->y = TOPBAR_H + 22 + step * 28;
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
            g_dm.dirty = true;
            break;
        }
        case WM_MSG_DAMAGE:
            g_dm.dirty = true;
            break;
        case WM_MSG_SET_TITLE:
            snprintf(w->title, sizeof(w->title), "%.63s", msg->text);
            g_dm.dirty = true;
            break;
        case WM_MSG_SET_MENU:
            parse_menu_spec(w, msg->text);
            g_dm.dirty = true;
            break;
        case WM_MSG_DESTROY:
            destroy_window_slot(slot);
            break;
        default:
            break;
    }
}

static void scan_dock_apps(void)
{
    g_dm.dock_count = 0;

    /* Built-in launchers */
    snprintf(g_dm.dock[g_dm.dock_count].label, sizeof(g_dm.dock[0].label), "SysMon");
    snprintf(g_dm.dock[g_dm.dock_count].exec_path, sizeof(g_dm.dock[0].exec_path), "/bin/sysmon");
    g_dm.dock[g_dm.dock_count].accent_rgb = 0x38BDF8U;
    g_dm.dock[g_dm.dock_count].kind = 0;
    g_dm.dock_count++;

    snprintf(g_dm.dock[g_dm.dock_count].label, sizeof(g_dm.dock[0].label), "HelloGUI");
    snprintf(g_dm.dock[g_dm.dock_count].exec_path, sizeof(g_dm.dock[0].exec_path), "/bin/guihello");
    g_dm.dock[g_dm.dock_count].accent_rgb = 0x10B981U;
    g_dm.dock[g_dm.dock_count].kind = 0;
    g_dm.dock_count++;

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

            if (name[0] != '\0' && bin[0] != '\0') {
                snprintf(g_dm.dock[g_dm.dock_count].label, sizeof(g_dm.dock[0].label), "%.15s", name);
                snprintf(g_dm.dock[g_dm.dock_count].exec_path, sizeof(g_dm.dock[0].exec_path),
                         "/mnt/Applications/%.120s/%.60s", ent->d_name, bin);
                g_dm.dock[g_dm.dock_count].accent_rgb = 0xA855F7U;
                g_dm.dock[g_dm.dock_count].kind = 0;
                g_dm.dock_count++;
            }
        }
        closedir(d);
    }

    /* Exit-to-shell button at right edge of Dock */
    snprintf(g_dm.dock[g_dm.dock_count].label, sizeof(g_dm.dock[0].label), "Exit");
    g_dm.dock[g_dm.dock_count].exec_path[0] = '\0';
    g_dm.dock[g_dm.dock_count].accent_rgb = 0xEF4444U;
    g_dm.dock[g_dm.dock_count].kind = 1;
    g_dm.dock_count++;
}

static void draw_wallpaper(void)
{
    uint32_t h = g_dm.fb_info.height;
    uint32_t w = g_dm.fb_info.width;
    for (uint32_t y = 0U; y < h; y++) {
        uint32_t r = 11U + (y * 18U) / h;
        uint32_t g = 18U + (y * 28U) / h;
        uint32_t b = 32U + (y * 44U) / h;
        uint32_t packed = pack_rgb((r << 16) | (g << 8) | b);
        uint32_t *line = &g_dm.back[y * g_dm.stride_px];
        for (uint32_t x = 0U; x < w; x++) { line[x] = packed; }
    }
    /* Subtle center-desktop EagleOS watermark */
    const char *wm = "EagleOS v0.11.0 Desktop";
    int tw = (int)strlen(wm) * (int)CONSOLE_FONT_WIDTH;
    draw_text_aa(((int)w - tw) / 2, ((int)h - (int)CONSOLE_FONT_HEIGHT) / 2, wm, 0x26354FU);
}

static void blit_window(int slot, bool is_focused)
{
    struct comp_window *w = &g_dm.wins[slot];
    if (!w->active || w->minimized || w->pixels == NULL) { return; }

    int total_h = TITLEBAR_H + w->ch;
    /* Soft drop shadow */
    fill_rect_alpha(w->x + 6, w->y + 6, w->cw + 2, total_h + 2, 0x020617U, 130U);

    /* Titlebar */
    uint32_t tb_bg = is_focused ? 0x0F172AU : 0x1E293BU;
    uint32_t border = is_focused ? 0x38BDF8U : 0x334155U;
    fill_rect(w->x, w->y, w->cw + 2, TITLEBAR_H, tb_bg);

    /* Traffic lights: Close (red), Minimize (amber), Center (green) */
    fill_rect(w->x + 10, w->y + 9, 10, 10, is_focused ? 0xEF4444U : 0x475569U);
    fill_rect(w->x + 26, w->y + 9, 10, 10, is_focused ? 0xF59E0BU : 0x475569U);
    fill_rect(w->x + 42, w->y + 9, 10, 10, is_focused ? 0x22C55EU : 0x475569U);

    draw_text_aa_clipped(w->x + 62, w->y + 5, w->cw - 70, w->title,
                         is_focused ? 0xF8FAFCU : 0x94A3B8U);

    /* Blit zero-copy /dev/shm client pixels into software backbuffer */
    int dst_x0 = w->x + 1;
    int dst_y0 = w->y + TITLEBAR_H;
    int fb_w = (int)g_dm.fb_info.width;
    int fb_h = (int)g_dm.fb_info.height;

    int row_start = (dst_y0 < TOPBAR_H) ? (TOPBAR_H - dst_y0) : 0;
    int row_end = (dst_y0 + w->ch > fb_h) ? (fb_h - dst_y0) : w->ch;
    int col_start = (dst_x0 < 0) ? (-dst_x0) : 0;
    int col_end = (dst_x0 + w->cw > fb_w) ? (fb_w - dst_x0) : w->cw;

    for (int r = row_start; r < row_end; r++) {
        const uint32_t *src = &w->pixels[(size_t)r * (size_t)w->cw];
        uint32_t *dst = &g_dm.back[(uint32_t)(dst_y0 + r) * g_dm.stride_px + (uint32_t)(dst_x0 + col_start)];
        for (int c = col_start; c < col_end; c++) {
            *dst++ = pack_rgb(src[c]);
        }
    }

    draw_outline(w->x, w->y, w->cw + 2, total_h + 1, border);
}

static void draw_topbar(void)
{
    int fb_w = (int)g_dm.fb_info.width;
    fill_rect_alpha(0, 0, fb_w, TOPBAR_H, 0x0B1120U, 225U);
    fill_rect(0, TOPBAR_H - 1, fb_w, 1, 0x334155U);

    /* System button */
    if (g_dm.sys_menu_open) {
        fill_rect(6, 3, 74, TOPBAR_H - 6, 0x1E293BU);
    }
    draw_text_aa(14, 6, "Eagle", 0x38BDF8U);

    /* Focused window title + Global Menu bar */
    int fslot = focused_window_slot();
    if (fslot >= 0) {
        struct comp_window *fw = &g_dm.wins[fslot];
        int gx = 92;
        draw_text_aa_clipped(gx, 6, 150, fw->title, 0xF8FAFCU);
        gx += (int)strlen(fw->title) * (int)CONSOLE_FONT_WIDTH + 18;
        if (gx > 256) { gx = 256; }
        for (int i = 0; i < fw->menu_count; i++) {
            draw_text_aa(gx, 6, fw->menu_items[i], 0xCBD5E1U);
            gx += (int)strlen(fw->menu_items[i]) * (int)CONSOLE_FONT_WIDTH + 18;
        }
    } else {
        draw_text_aa(92, 6, "Desktop", 0x94A3B8U);
    }

    /* Live RTC clock (UTC HH:MM:SS) */
    struct timespec ts;
    char clk[32] = "00:00:00";
    if (clock_gettime(CLOCK_REALTIME, &ts) == 0) {
        int64_t day_sec = ts.tv_sec % 86400;
        if (day_sec < 0) { day_sec += 86400; }
        int hh = (int)(day_sec / 3600);
        int mm = (int)((day_sec % 3600) / 60);
        int ss = (int)(day_sec % 60);
        snprintf(clk, sizeof(clk), "%02d:%02d:%02d UTC", hh, mm, ss);
    }
    int cw = (int)strlen(clk) * (int)CONSOLE_FONT_WIDTH;
    draw_text_aa(fb_w - cw - 12, 6, clk, 0xE2E8F0U);
}

static void draw_sys_menu_dropdown(void)
{
    if (!g_dm.sys_menu_open) { return; }
    static const char *items[5] = {
        "System Monitor",
        "GUI HelloApp",
        "Exit to Shell",
        "Reboot",
        "Shutdown"
    };
    int mx = 6, my = TOPBAR_H + 2, mw = 176, row_h = 26;
    int mh = 5 * row_h + 8;
    fill_rect_alpha(mx + 4, my + 4, mw, mh, 0x020617U, 150U);
    fill_rect_alpha(mx, my, mw, mh, 0x0F172AU, 240U);
    draw_outline(mx, my, mw, mh, 0x475569U);

    for (int i = 0; i < 5; i++) {
        int ry = my + 4 + i * row_h;
        bool hover = (g_dm.mx >= mx && g_dm.mx < mx + mw &&
                      g_dm.my >= ry && g_dm.my < ry + row_h);
        if (hover) { fill_rect(mx + 3, ry, mw - 6, row_h, 0x1E293BU); }
        uint32_t col = (i >= 3) ? 0xFCA5A5U : 0xE2E8F0U;
        draw_text_aa(mx + 12, ry + 4, items[i], col);
    }
}

static void get_dock_geometry(int *dx_out, int *dy_out, int *dw_out, int *item_w_out)
{
    int item_w = 96;
    int min_slots = 0;
    for (int i = 0; i < g_dm.z_count; i++) {
        if (g_dm.wins[g_dm.z_order[i]].minimized) { min_slots++; }
    }
    int total_items = g_dm.dock_count + min_slots;
    int dw = total_items * item_w + 16;
    int fb_w = (int)g_dm.fb_info.width;
    if (dw > fb_w - 20) {
        dw = fb_w - 20;
        item_w = (total_items > 0) ? ((dw - 16) / total_items) : 80;
    }
    *dx_out = (fb_w - dw) / 2;
    *dy_out = (int)g_dm.fb_info.height - DOCK_H - DOCK_MARGIN_B;
    *dw_out = dw;
    *item_w_out = item_w;
}

static void draw_dock(void)
{
    int dx, dy, dw, item_w;
    get_dock_geometry(&dx, &dy, &dw, &item_w);

    fill_rect_alpha(dx + 4, dy + 4, dw, DOCK_H, 0x020617U, 120U);
    fill_rect_alpha(dx, dy, dw, DOCK_H, 0x0F172AU, 218U);
    draw_outline(dx, dy, dw, DOCK_H, 0x334155U);

    int slot_idx = 0;
    for (int i = 0; i < g_dm.dock_count; i++, slot_idx++) {
        int ix = dx + 8 + slot_idx * item_w;
        int iy = dy + 6;
        int iw = item_w - 8;
        int ih = DOCK_H - 12;
        bool hover = (g_dm.mx >= ix && g_dm.mx < ix + iw && g_dm.my >= iy && g_dm.my < iy + ih);
        fill_rect(ix, iy, iw, ih, hover ? 0x334155U : 0x1E293BU);
        fill_rect(ix, iy, iw, 3, g_dm.dock[i].accent_rgb);
        draw_text_aa_clipped(ix + 8, iy + 10, iw - 12, g_dm.dock[i].label, 0xF1F5F9U);
    }

    /* Minimized windows appear as amber-badged tiles on the right of the Dock */
    for (int i = 0; i < g_dm.z_count; i++) {
        struct comp_window *w = &g_dm.wins[g_dm.z_order[i]];
        if (!w->minimized) { continue; }
        int ix = dx + 8 + slot_idx * item_w;
        int iy = dy + 6;
        int iw = item_w - 8;
        int ih = DOCK_H - 12;
        bool hover = (g_dm.mx >= ix && g_dm.mx < ix + iw && g_dm.my >= iy && g_dm.my < iy + ih);
        fill_rect(ix, iy, iw, ih, hover ? 0x334155U : 0x1E293BU);
        fill_rect(ix, iy, iw, 3, 0xF59E0BU);
        draw_text_aa_clipped(ix + 8, iy + 10, iw - 12, w->title, 0xFDE68AU);
        slot_idx++;
    }
}

static void draw_cursor(void)
{
    for (int r = 0; r < 16; r++) {
        for (int c = 0; c < 12; c++) {
            uint8_t p = cursor_sprite[r][c];
            if (p == 1U) { put_px(g_dm.mx + c, g_dm.my + r, 0xF8FAFCU); }
            else if (p == 2U) { put_px(g_dm.mx + c, g_dm.my + r, 0x0F172AU); }
        }
    }
}

static void composite_frame(void)
{
    draw_wallpaper();
    int fslot = focused_window_slot();
    for (int i = 0; i < g_dm.z_count; i++) {
        int s = g_dm.z_order[i];
        blit_window(s, s == fslot);
    }
    draw_dock();
    draw_topbar();
    draw_sys_menu_dropdown();
    draw_cursor();

    memcpy(g_dm.vram, g_dm.back, g_dm.fb_info.size);
    g_dm.dirty = false;
}

static bool handle_topbar_click(int mx, int my)
{
    if (my >= TOPBAR_H) { return false; }
    if (mx >= 4 && mx < 82) {
        g_dm.sys_menu_open = !g_dm.sys_menu_open;
        g_dm.dirty = true;
        return true;
    }

    int fslot = focused_window_slot();
    if (fslot >= 0) {
        struct comp_window *fw = &g_dm.wins[fslot];
        int gx = 92 + (int)strlen(fw->title) * (int)CONSOLE_FONT_WIDTH + 18;
        if (gx > 256) { gx = 256; }
        for (int i = 0; i < fw->menu_count; i++) {
            int mw = (int)strlen(fw->menu_items[i]) * (int)CONSOLE_FONT_WIDTH;
            if (mx >= gx - 4 && mx <= gx + mw + 4) {
                struct eagle_wm_msg act;
                memset(&act, 0, sizeof(act));
                act.magic = EAGLE_WM_MAGIC;
                act.type = WM_MSG_MENU_ACT;
                act.win_id = fw->id;
                act.a = i;
                (void)send_msg_to_client(fw->client_fd, &act);
                g_dm.sys_menu_open = false;
                g_dm.dirty = true;
                return true;
            }
            gx += mw + 18;
        }
    }
    g_dm.sys_menu_open = false;
    g_dm.dirty = true;
    return true;
}

static bool handle_sys_menu_click(int mx, int my)
{
    if (!g_dm.sys_menu_open) { return false; }
    int x0 = 6, y0 = TOPBAR_H + 2, mw = 176, row_h = 26, mh = 5 * row_h + 8;
    g_dm.sys_menu_open = false;
    g_dm.dirty = true;
    if (mx < x0 || mx >= x0 + mw || my < y0 || my >= y0 + mh) {
        return false;
    }
    int idx = (my - (y0 + 4)) / row_h;
    if (idx == 0) { spawn_detached("/bin/sysmon"); }
    else if (idx == 1) { spawn_detached("/bin/guihello"); }
    else if (idx == 2) { g_dm.running = false; }
    else if (idx == 3) { trigger_eagled_cmd("reboot"); g_dm.running = false; }
    else if (idx == 4) { trigger_eagled_cmd("poweroff"); g_dm.running = false; }
    return true;
}

static bool handle_dock_click(int mx, int my)
{
    int dx, dy, dw, item_w;
    get_dock_geometry(&dx, &dy, &dw, &item_w);
    if (mx < dx || mx >= dx + dw || my < dy || my >= dy + DOCK_H) {
        return false;
    }

    int slot_idx = 0;
    for (int i = 0; i < g_dm.dock_count; i++, slot_idx++) {
        int ix = dx + 8 + slot_idx * item_w;
        int iw = item_w - 8;
        if (mx >= ix && mx < ix + iw) {
            if (g_dm.dock[i].kind == 1) {
                g_dm.running = false;
            } else {
                spawn_detached(g_dm.dock[i].exec_path);
            }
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
    uint8_t prev_btn = g_dm.buttons;
    g_dm.mx += (int)ev->dx;
    g_dm.my += (int)ev->dy;
    if (g_dm.mx < 0) { g_dm.mx = 0; }
    if (g_dm.my < 0) { g_dm.my = 0; }
    if (g_dm.mx >= (int)g_dm.fb_info.width)  { g_dm.mx = (int)g_dm.fb_info.width - 1; }
    if (g_dm.my >= (int)g_dm.fb_info.height) { g_dm.my = (int)g_dm.fb_info.height - 1; }
    g_dm.buttons = ev->buttons;
    g_dm.dirty = true;

    bool left_down = (g_dm.buttons & EAGLEOS_MOUSE_BTN_LEFT) != 0U;
    bool left_press = left_down && ((prev_btn & EAGLEOS_MOUSE_BTN_LEFT) == 0U);

    if (!left_down) { g_dm.drag_slot = -1; }
    if (g_dm.drag_slot >= 0) {
        struct comp_window *dw = &g_dm.wins[g_dm.drag_slot];
        dw->x = g_dm.mx - g_dm.drag_ox;
        dw->y = g_dm.my - g_dm.drag_oy;
        if (dw->y < TOPBAR_H) { dw->y = TOPBAR_H; }
        return;
    }

    if (left_press) {
        if (handle_sys_menu_click(g_dm.mx, g_dm.my)) { return; }
        if (handle_topbar_click(g_dm.mx, g_dm.my)) { return; }
        if (handle_dock_click(g_dm.mx, g_dm.my)) { return; }

        /* Hit-test windows top -> bottom */
        for (int i = g_dm.z_count - 1; i >= 0; i--) {
            int s = g_dm.z_order[i];
            struct comp_window *w = &g_dm.wins[s];
            if (!w->active || w->minimized) { continue; }
            if (g_dm.mx >= w->x && g_dm.mx < w->x + w->cw + 2 &&
                g_dm.my >= w->y && g_dm.my < w->y + TITLEBAR_H + w->ch + 1) {
                raise_window(s);
                if (g_dm.my < w->y + TITLEBAR_H) {
                    /* Red close dot */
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
                    /* Amber minimize dot */
                    if (g_dm.mx >= w->x + 24 && g_dm.mx <= w->x + 38 &&
                        g_dm.my >= w->y + 7 && g_dm.my <= w->y + 21) {
                        int old_focus = focused_window_slot();
                        w->minimized = true;
                        notify_focus_change(old_focus, focused_window_slot());
                        g_dm.dirty = true;
                        return;
                    }
                    /* Green center dot */
                    if (g_dm.mx >= w->x + 40 && g_dm.mx <= w->x + 54 &&
                        g_dm.my >= w->y + 7 && g_dm.my <= w->y + 21) {
                        w->x = ((int)g_dm.fb_info.width - w->cw) / 2;
                        w->y = TOPBAR_H + ((int)g_dm.fb_info.height - TOPBAR_H - DOCK_H - TITLEBAR_H - w->ch) / 2;
                        if (w->y < TOPBAR_H + 4) { w->y = TOPBAR_H + 4; }
                        g_dm.dirty = true;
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

    /* Forward mouse events to focused client if inside client area or dragging inside it */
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
    /* Alt+Q exits compositor cleanly back to text shell */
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

static void on_sigterm(int sig)
{
    (void)sig;
    g_dm.running = false;
}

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
    if (g_dm.fb_fd < 0) {
        perror("eagledm: /dev/fb0");
        return 1;
    }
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
    if (g_dm.vram == MAP_FAILED || g_dm.back == MAP_FAILED) {
        fprintf(stderr, "eagledm: framebuffer mmap failed\n");
        close(g_dm.fb_fd);
        return 1;
    }
    g_dm.stride_px = g_dm.fb_info.pitch / 4U;

    g_dm.mouse_fd = open("/dev/input/mouse0", O_RDONLY | O_NONBLOCK);
    g_dm.kbd_fd   = open("/dev/input/kbd0",   O_RDONLY | O_NONBLOCK);

    (void)mkdir("/run", 0755);
    (void)unlink(EAGLE_WM_SOCK_PATH);
    g_dm.srv_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    if (g_dm.srv_fd < 0) {
        perror("eagledm: socket");
        return 1;
    }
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
    g_dm.dirty = true;
    scan_dock_apps();

    if (demo_mode) {
        spawn_detached("/bin/sysmon");
        spawn_detached("/bin/guihello");
    }

    while (g_dm.running) {
        /* Reap exited child GUI apps cleanly */
        while (waitpid(-1, NULL, WNOHANG) > 0) {}

        /* Redraw clock once per second */
        struct timespec now_ts;
        if (clock_gettime(CLOCK_REALTIME, &now_ts) == 0 && now_ts.tv_sec != g_dm.last_sec) {
            g_dm.last_sec = now_ts.tv_sec;
            g_dm.dirty = true;
        }

        if (g_dm.dirty) {
            composite_frame();
        }

        struct pollfd pfds[3 + MAX_WINDOWS];
        int pmap[3 + MAX_WINDOWS]; /* -1=mouse, -2=kbd, -3=srv, >=0=window slot */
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
                pfds[nfds].events = POLLIN;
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
                struct eagleos_mouse_event mev[16];
                ssize_t n = read(g_dm.mouse_fd, mev, sizeof(mev));
                if (n > 0) {
                    size_t cnt = (size_t)n / sizeof(mev[0]);
                    for (size_t k = 0U; k < cnt; k++) { handle_mouse_event(&mev[k]); }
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
    if (g_dm.kbd_fd >= 0) { close(g_dm.kbd_fd); }
    if (g_dm.mouse_fd >= 0) { close(g_dm.mouse_fd); }
    munmap(g_dm.back, g_dm.fb_info.size);
    munmap(g_dm.vram, g_dm.fb_info.size);
    close(g_dm.fb_fd);
    return 0;
}
