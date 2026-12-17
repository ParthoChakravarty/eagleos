/*
 * EagleOS v0.22.0 macOS-Style Compositor (/bin/eagledm)
 * Features:
 *   - Multi-rect dirty compositing + pre-rendered mesh-gradient wallpaper
 *   - 8-way live window resizing (all 4 edges + all 4 corners) with dedicated resize cursors
 *   - Full-height Maximize / Restore + Ubuntu-style Intellihide Icon Dock
 *   - Glitch-free hover traffic lights (x, -, +) with unified hitbox
 *   - Dual /mnt/Applications + /Applications .app bundle discovery
 */
#include <eagleos/syscall.h>
#include <eagleos/ui.h>
#include <eagleos/wm.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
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

#define TOPBAR_H        28
#define TITLEBAR_H      30
#define WIN_RADIUS      10
#define DOCK_H          58
#define DOCK_MARGIN_B   10
#define DOCK_ICON_SZ    40
#define DOCK_SLOT_W     52
#define SHADOW_PAD      2
#define RESIZE_BORDER   6
#define RESIZE_CORNER   13
#define MIN_WIN_W       260
#define MIN_WIN_H       180
#define MAX_WINDOWS     16
#define MAX_DOCK_APPS   12
#define MAX_MENU_ITEMS  6
#define MAX_DIRTY_RECTS 8

/* Resize edge bitmask */
#define EDGE_LEFT   (1 << 0)
#define EDGE_RIGHT  (1 << 1)
#define EDGE_TOP    (1 << 2)
#define EDGE_BOTTOM (1 << 3)

enum cursor_kind {
    CURSOR_ARROW = 0,
    CURSOR_RESIZE_H,
    CURSOR_RESIZE_V,
    CURSOR_RESIZE_NWSE,
    CURSOR_RESIZE_NESW,
    CURSOR_IBEAM
};

/* 16x16 cursor sprites (0 = transparent, 1 = white fill, 2 = dark border) */
static const uint8_t spr_arrow[16][16] = {
    {2,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
    {2,2,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
    {2,1,2,0,0,0,0,0,0,0,0,0,0,0,0,0},
    {2,1,1,2,0,0,0,0,0,0,0,0,0,0,0,0},
    {2,1,1,1,2,0,0,0,0,0,0,0,0,0,0,0},
    {2,1,1,1,1,2,0,0,0,0,0,0,0,0,0,0},
    {2,1,1,1,1,1,2,0,0,0,0,0,0,0,0,0},
    {2,1,1,1,1,1,1,2,0,0,0,0,0,0,0,0},
    {2,1,1,1,1,1,1,1,2,0,0,0,0,0,0,0},
    {2,1,1,1,1,1,1,1,1,2,0,0,0,0,0,0},
    {2,1,1,1,1,1,2,2,2,2,2,0,0,0,0,0},
    {2,1,1,2,1,1,2,0,0,0,0,0,0,0,0,0},
    {2,1,2,0,2,1,1,2,0,0,0,0,0,0,0,0},
    {2,2,0,0,2,1,1,2,0,0,0,0,0,0,0,0},
    {0,0,0,0,0,2,1,1,2,0,0,0,0,0,0,0},
    {0,0,0,0,0,0,2,2,0,0,0,0,0,0,0,0},
};

/* Horizontal resize <-> (hotspot 8,8) */
static const uint8_t spr_resize_h[16][16] = {
    {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
    {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
    {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
    {0,0,0,0,2,2,0,0,0,0,2,2,0,0,0,0},
    {0,0,0,2,1,2,0,0,0,0,2,1,2,0,0,0},
    {0,0,2,1,1,2,0,0,0,0,2,1,1,2,0,0},
    {0,2,1,1,1,2,2,2,2,2,2,1,1,1,2,0},
    {2,1,1,1,1,1,1,1,1,1,1,1,1,1,1,2},
    {2,1,1,1,1,1,1,1,1,1,1,1,1,1,1,2},
    {0,2,1,1,1,2,2,2,2,2,2,1,1,1,2,0},
    {0,0,2,1,1,2,0,0,0,0,2,1,1,2,0,0},
    {0,0,0,2,1,2,0,0,0,0,2,1,2,0,0,0},
    {0,0,0,0,2,2,0,0,0,0,2,2,0,0,0,0},
    {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
    {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
    {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
};

/* Vertical resize ^/v (hotspot 8,8) */
static const uint8_t spr_resize_v[16][16] = {
    {0,0,0,0,0,0,0,2,2,0,0,0,0,0,0,0},
    {0,0,0,0,0,0,2,1,1,2,0,0,0,0,0,0},
    {0,0,0,0,0,2,1,1,1,1,2,0,0,0,0,0},
    {0,0,0,0,2,1,1,1,1,1,1,2,0,0,0,0},
    {0,0,0,2,1,1,1,1,1,1,1,1,2,0,0,0},
    {0,0,0,2,2,2,2,1,1,2,2,2,2,0,0,0},
    {0,0,0,0,0,0,2,1,1,2,0,0,0,0,0,0},
    {0,0,0,0,0,0,2,1,1,2,0,0,0,0,0,0},
    {0,0,0,0,0,0,2,1,1,2,0,0,0,0,0,0},
    {0,0,0,0,0,0,2,1,1,2,0,0,0,0,0,0},
    {0,0,0,2,2,2,2,1,1,2,2,2,2,0,0,0},
    {0,0,0,2,1,1,1,1,1,1,1,1,2,0,0,0},
    {0,0,0,0,2,1,1,1,1,1,1,2,0,0,0,0},
    {0,0,0,0,0,2,1,1,1,1,2,0,0,0,0,0},
    {0,0,0,0,0,0,2,1,1,2,0,0,0,0,0,0},
    {0,0,0,0,0,0,0,2,2,0,0,0,0,0,0,0},
};

/* Diagonal NW-SE resize (hotspot 8,8) */
static const uint8_t spr_resize_nwse[16][16] = {
    {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
    {0,2,2,2,2,2,2,0,0,0,0,0,0,0,0,0},
    {0,2,1,1,1,1,2,0,0,0,0,0,0,0,0,0},
    {0,2,1,1,1,2,0,0,0,0,0,0,0,0,0,0},
    {0,2,1,1,1,1,2,0,0,0,0,0,0,0,0,0},
    {0,2,1,2,1,1,1,2,0,0,0,0,0,0,0,0},
    {0,2,2,0,2,1,1,1,2,0,0,0,0,0,0,0},
    {0,0,0,0,0,2,1,1,1,2,0,0,0,0,0,0},
    {0,0,0,0,0,0,2,1,1,1,2,0,0,0,0,0},
    {0,0,0,0,0,0,0,2,1,1,1,2,0,2,2,0},
    {0,0,0,0,0,0,0,0,2,1,1,1,2,1,2,0},
    {0,0,0,0,0,0,0,0,0,2,1,1,1,1,2,0},
    {0,0,0,0,0,0,0,0,0,0,2,1,1,1,2,0},
    {0,0,0,0,0,0,0,0,0,2,1,1,1,1,2,0},
    {0,0,0,0,0,0,0,0,0,2,2,2,2,2,2,0},
    {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
};

/* Diagonal NE-SW resize (hotspot 8,8) */
static const uint8_t spr_resize_nesw[16][16] = {
    {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
    {0,0,0,0,0,0,0,0,0,2,2,2,2,2,2,0},
    {0,0,0,0,0,0,0,0,0,2,1,1,1,1,2,0},
    {0,0,0,0,0,0,0,0,0,0,2,1,1,1,2,0},
    {0,0,0,0,0,0,0,0,0,2,1,1,1,1,2,0},
    {0,0,0,0,0,0,0,0,2,1,1,1,2,1,2,0},
    {0,0,0,0,0,0,0,2,1,1,1,2,0,2,2,0},
    {0,0,0,0,0,0,2,1,1,1,2,0,0,0,0,0},
    {0,0,0,0,0,2,1,1,1,2,0,0,0,0,0,0},
    {0,2,2,0,2,1,1,1,2,0,0,0,0,0,0,0},
    {0,2,1,2,1,1,1,2,0,0,0,0,0,0,0,0},
    {0,2,1,1,1,1,2,0,0,0,0,0,0,0,0,0},
    {0,2,1,1,1,2,0,0,0,0,0,0,0,0,0,0},
    {0,2,1,1,1,1,2,0,0,0,0,0,0,0,0,0},
    {0,2,2,2,2,2,2,0,0,0,0,0,0,0,0,0},
    {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
};

static const uint8_t spr_ibeam[16][16] = {
    {0,0,0,0,2,2,2,2,2,2,2,2,0,0,0,0},
    {0,0,0,0,2,1,1,1,1,1,1,2,0,0,0,0},
    {0,0,0,0,2,2,2,1,1,2,2,2,0,0,0,0},
    {0,0,0,0,0,0,2,1,1,2,0,0,0,0,0,0},
    {0,0,0,0,0,0,2,1,1,2,0,0,0,0,0,0},
    {0,0,0,0,0,0,2,1,1,2,0,0,0,0,0,0},
    {0,0,0,0,0,0,2,1,1,2,0,0,0,0,0,0},
    {0,0,0,0,0,0,2,1,1,2,0,0,0,0,0,0},
    {0,0,0,0,0,0,2,1,1,2,0,0,0,0,0,0},
    {0,0,0,0,0,0,2,1,1,2,0,0,0,0,0,0},
    {0,0,0,0,0,0,2,1,1,2,0,0,0,0,0,0},
    {0,0,0,0,0,0,2,1,1,2,0,0,0,0,0,0},
    {0,0,0,0,0,0,2,1,1,2,0,0,0,0,0,0},
    {0,0,0,0,2,2,2,1,1,2,2,2,0,0,0,0},
    {0,0,0,0,2,1,1,1,1,1,1,2,0,0,0,0},
    {0,0,0,0,2,2,2,2,2,2,2,2,0,0,0,0},
};

struct comp_window {
    bool active;
    bool minimized;
    bool maximized;
    uint32_t id;
    uint32_t shm_gen;
    int client_fd;
    int shm_fd;
    size_t shm_size;
    size_t frame_stride_bytes;
    uint32_t num_bufs;
    void *shm_base;
    char shm_path[96];

    int x, y;
    int cw, ch;
    int restore_x, restore_y, restore_cw, restore_ch;
    char title[64];
    char menu_items[MAX_MENU_ITEMS][20];
    int menu_count;
    enum cursor_kind client_cursor;

    uint8_t rx_buf[sizeof(struct eagle_wm_msg)];
    size_t rx_have;
    uint8_t tx_buf[4096];
    size_t tx_len;
};

enum dock_icon_kind {
    ICON_TERMINAL = 0,
    ICON_FILES,
    ICON_NOTES,
    ICON_SETTINGS,
    ICON_SYSMON,
    ICON_FONTVIEW,
    ICON_BUNDLE,
    ICON_EXIT
};

struct dock_entry {
    char label[20];
    char exec_path[256];
    uint32_t accent_rgb;
    enum dock_icon_kind icon;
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
    ui_font_t *small_font;
    ui_font_t *icon_font;

    int mx, my;
    uint8_t buttons;
    enum cursor_kind cursor;

    struct comp_window wins[MAX_WINDOWS];
    int z_order[MAX_WINDOWS];
    int z_count;
    uint32_t next_win_id;
    int cascade_step;

    int drag_slot;
    int drag_ox, drag_oy;

    int resize_slot;
    int resize_edge;
    int resize_start_mx, resize_start_my;
    int resize_start_x, resize_start_y;
    int resize_start_w, resize_start_h;

    bool sys_menu_open;
    bool dock_revealed;
    bool dock_was_visible;
    int  wallpaper_theme;
    bool dock_intellihide;
    struct dock_entry dock[MAX_DOCK_APPS];
    int dock_count;

    struct { int x0, y0, x1, y1; } dirty_rects[MAX_DIRTY_RECTS];
    int dirty_count;
    int dx0, dy0, dx1, dy1;
    int last_dock_hover;

    time_t last_sec;
    time_t last_power_poll;
    bool   pwr_ac_online;
    bool   pwr_bat_found;
    int    pwr_bat_pct;
    char   pwr_label[24];
    bool running;
};

static struct compositor g_dm;

static inline bool rects_intersect(int ax0, int ay0, int ax1, int ay1,
                                   int bx0, int by0, int bx1, int by1)
{
    return (ax0 < bx1 && ax1 > bx0 && ay0 < by1 && ay1 > by0);
}

static enum cursor_kind compute_hover_cursor(int mx, int my);

static void cursor_hotspot(enum cursor_kind ck, int *hx, int *hy)
{
    if (ck == CURSOR_ARROW) { *hx = 0; *hy = 0; }
    else { *hx = 8; *hy = 8; }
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

    for (int i = 0; i < g_dm.dirty_count; i++) {
        if (x0 <= g_dm.dirty_rects[i].x1 + 16 && x1 + 16 >= g_dm.dirty_rects[i].x0 &&
            y0 <= g_dm.dirty_rects[i].y1 + 16 && y1 + 16 >= g_dm.dirty_rects[i].y0) {
            if (x0 < g_dm.dirty_rects[i].x0) { g_dm.dirty_rects[i].x0 = x0; }
            if (y0 < g_dm.dirty_rects[i].y0) { g_dm.dirty_rects[i].y0 = y0; }
            if (x1 > g_dm.dirty_rects[i].x1) { g_dm.dirty_rects[i].x1 = x1; }
            if (y1 > g_dm.dirty_rects[i].y1) { g_dm.dirty_rects[i].y1 = y1; }
            return;
        }
    }

    if (g_dm.dirty_count < MAX_DIRTY_RECTS) {
        int idx = g_dm.dirty_count++;
        g_dm.dirty_rects[idx].x0 = x0;
        g_dm.dirty_rects[idx].y0 = y0;
        g_dm.dirty_rects[idx].x1 = x1;
        g_dm.dirty_rects[idx].y1 = y1;
    } else {
        if (x0 < g_dm.dirty_rects[0].x0) { g_dm.dirty_rects[0].x0 = x0; }
        if (y0 < g_dm.dirty_rects[0].y0) { g_dm.dirty_rects[0].y0 = y0; }
        if (x1 > g_dm.dirty_rects[0].x1) { g_dm.dirty_rects[0].x1 = x1; }
        if (y1 > g_dm.dirty_rects[0].y1) { g_dm.dirty_rects[0].y1 = y1; }
    }
}

static void mark_dirty_all(void)
{
    mark_dirty(0, 0, (int)g_dm.fb_info.width, (int)g_dm.fb_info.height);
}

static void mark_window_dirty(const struct comp_window *w)
{
    if (!w || !w->active) { return; }
    mark_dirty(w->x - SHADOW_PAD, w->y - SHADOW_PAD,
               w->cw + 2 + SHADOW_PAD * 2, TITLEBAR_H + w->ch + 2 + SHADOW_PAD * 2);
}

static void mark_topbar_dirty(void)
{
    mark_dirty(0, 0, (int)g_dm.fb_info.width, TOPBAR_H + 2);
}

static void mark_sysmenu_dirty(void)
{
    mark_dirty(4, TOPBAR_H, 200, 9 * 26 + 24);
}

static void get_dock_geometry(int *dx_out, int *dy_out, int *dw_out, int *slot_w_out)
{
    int slot_w = DOCK_SLOT_W;
    int min_slots = 0;
    for (int i = 0; i < g_dm.z_count; i++) {
        if (g_dm.wins[g_dm.z_order[i]].minimized) { min_slots++; }
    }
    int total_items = g_dm.dock_count + min_slots;
    int dw = total_items * slot_w + 24;
    int fb_w = (int)g_dm.fb_info.width;
    if (dw > fb_w - 20) {
        dw = fb_w - 20;
        slot_w = (total_items > 0) ? ((dw - 24) / total_items) : 44;
    }
    *dx_out = (fb_w - dw) / 2;
    *dy_out = (int)g_dm.fb_info.height - DOCK_H - DOCK_MARGIN_B;
    *dw_out = dw;
    *slot_w_out = slot_w;
}

static void mark_dock_dirty(void)
{
    mark_dirty(0, (int)g_dm.fb_info.height - DOCK_H - DOCK_MARGIN_B - 34,
               (int)g_dm.fb_info.width, DOCK_H + DOCK_MARGIN_B + 34);
}

/* Ubuntu-style Intellihide: hide Dock when any visible window is maximized or touches Dock */
static bool dock_should_auto_hide(void)
{
    if (!g_dm.dock_intellihide) { return false; }
    int dx, dy, dw, sw;
    get_dock_geometry(&dx, &dy, &dw, &sw);
    for (int i = 0; i < g_dm.z_count; i++) {
        const struct comp_window *w = &g_dm.wins[g_dm.z_order[i]];
        if (!w->active || w->minimized) { continue; }
        if (w->maximized) { return true; }
        int wx1 = w->x + w->cw + 2;
        int wy1 = w->y + TITLEBAR_H + w->ch + 2;
        if (wy1 > dy - 2 && w->x < dx + dw + 6 && wx1 > dx - 6) {
            return true;
        }
    }
    return false;
}

static bool dock_is_visible(void)
{
    return !dock_should_auto_hide() || g_dm.dock_revealed;
}

static void sync_dock_visibility(void)
{
    bool vis = dock_is_visible();
    if (vis != g_dm.dock_was_visible) {
        g_dm.dock_was_visible = vis;
        if (!vis) { g_dm.last_dock_hover = -1; }
        mark_dock_dirty();
    }
}

/* Unified traffic-light hitbox used by BOTH draw_traffic_lights() and mouse hover dirtying */
static bool in_traffic_lights(const struct comp_window *w, int mx, int my)
{
    return (mx >= w->x + 8 && mx <= w->x + 66 &&
            my >= w->y + 4 && my <= w->y + TITLEBAR_H - 4);
}

/* 8-way window border/corner resize hit-test */
static int hit_test_resize_edge(const struct comp_window *w, int mx, int my)
{
    if (!w || !w->active || w->minimized || w->maximized) { return 0; }
    int x0 = w->x;
    int y0 = w->y;
    int x1 = w->x + w->cw + 2;
    int y1 = w->y + TITLEBAR_H + w->ch + 1;

    if (mx < x0 - 2 || mx > x1 + 3 || my < y0 - 2 || my > y1 + 3) { return 0; }

    /* Never steal top-edge resize over traffic-light buttons */
    if (in_traffic_lights(w, mx, my)) { return 0; }

    /* Check 4 corners first (larger 13px grab zones) */
    if (mx <= x0 + RESIZE_CORNER && my <= y0 + RESIZE_CORNER && mx < x0 + 8) {
        return EDGE_LEFT | EDGE_TOP;
    }
    if (mx >= x1 - RESIZE_CORNER && my <= y0 + RESIZE_CORNER) {
        return EDGE_RIGHT | EDGE_TOP;
    }
    if (mx <= x0 + RESIZE_CORNER && my >= y1 - RESIZE_CORNER) {
        return EDGE_LEFT | EDGE_BOTTOM;
    }
    if (mx >= x1 - RESIZE_CORNER && my >= y1 - RESIZE_CORNER) {
        return EDGE_RIGHT | EDGE_BOTTOM;
    }

    int edge = 0;
    if (mx <= x0 + RESIZE_BORDER) { edge |= EDGE_LEFT; }
    else if (mx >= x1 - RESIZE_BORDER) { edge |= EDGE_RIGHT; }
    if (my <= y0 + 4) { edge |= EDGE_TOP; }
    else if (my >= y1 - RESIZE_BORDER) { edge |= EDGE_BOTTOM; }
    return edge;
}

static enum cursor_kind edge_to_cursor(int edge)
{
    if (edge == (EDGE_LEFT | EDGE_TOP) || edge == (EDGE_RIGHT | EDGE_BOTTOM)) {
        return CURSOR_RESIZE_NWSE;
    }
    if (edge == (EDGE_RIGHT | EDGE_TOP) || edge == (EDGE_LEFT | EDGE_BOTTOM)) {
        return CURSOR_RESIZE_NESW;
    }
    if ((edge & (EDGE_LEFT | EDGE_RIGHT)) != 0) {
        return CURSOR_RESIZE_H;
    }
    if ((edge & (EDGE_TOP | EDGE_BOTTOM)) != 0) {
        return CURSOR_RESIZE_V;
    }
    return CURSOR_ARROW;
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

static const char *resolve_app_bin(const char *app_bundle, const char *bin_name, const char *fallback)
{
    static char resolved[256];
    if (app_bundle && bin_name) {
        snprintf(resolved, sizeof(resolved), "/mnt/Applications/%s/%s", app_bundle, bin_name);
        if (access(resolved, X_OK) == 0) { return resolved; }
        snprintf(resolved, sizeof(resolved), "/Applications/%s/%s", app_bundle, bin_name);
        if (access(resolved, X_OK) == 0) { return resolved; }
    }
    return fallback;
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
        char *argv[2] = { (char *)path, NULL };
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
    sync_dock_visibility();
}

static bool resize_window_slot(int slot, int new_cw, int new_ch)
{
    struct comp_window *w = &g_dm.wins[slot];
    if (!w->active || w->client_fd < 0) { return false; }

    int max_w = (int)g_dm.fb_info.width - 2;
    int max_h = (int)g_dm.fb_info.height - TOPBAR_H - TITLEBAR_H - 1;
    if (new_cw < MIN_WIN_W) { new_cw = MIN_WIN_W; }
    if (new_ch < MIN_WIN_H) { new_ch = MIN_WIN_H; }
    if (new_cw > max_w) { new_cw = max_w; }
    if (new_ch > max_h) { new_ch = max_h; }
    if (new_cw == w->cw && new_ch == w->ch) { return true; }

    size_t raw_sz = (size_t)new_cw * (size_t)new_ch * sizeof(uint32_t);
    size_t frame_stride = (raw_sz + 4095U) & ~4095U;
    uint32_t num_bufs = (WM_SHM_HDR_BYTES + frame_stride * 3U <= 30U * 1024U * 1024U) ? 3U : 2U;
    size_t aligned = WM_SHM_HDR_BYTES + frame_stride * (size_t)num_bufs;
    uint32_t gen = ++w->shm_gen;
    char new_path[96];
    snprintf(new_path, sizeof(new_path), "/dev/shm/wm_%u_%u", w->id, gen);
    (void)unlink(new_path);

    int sfd = open(new_path, O_CREAT | O_RDWR | O_TRUNC, 0666);
    if (sfd < 0 || ftruncate(sfd, (off_t)aligned) != 0) {
        if (sfd >= 0) { close(sfd); (void)unlink(new_path); }
        return false;
    }
    void *mem = mmap(NULL, aligned, PROT_READ | PROT_WRITE, MAP_SHARED, sfd, 0);
    if (mem == MAP_FAILED || mem == NULL) {
        close(sfd);
        (void)unlink(new_path);
        return false;
    }

    struct eagle_wm_shm_hdr *nhdr = (struct eagle_wm_shm_hdr *)mem;
    memset(nhdr, 0, sizeof(*nhdr));
    nhdr->magic = EAGLE_SHM_MAGIC;
    nhdr->num_bufs = num_bufs;
    nhdr->frame_stride_bytes = (uint32_t)frame_stride;
    nhdr->width = (uint32_t)new_cw;
    nhdr->height = (uint32_t)new_ch;
    nhdr->latest_buf = 0U;
    nhdr->comp_buf = -1;
    nhdr->frame_seq = 0U;

    uint32_t *new_px = (uint32_t *)((uint8_t *)mem + WM_SHM_HDR_BYTES);
    for (int i = 0; i < new_cw * new_ch; i++) { new_px[i] = UI_COL_BG; }
    if (w->shm_base != NULL) {
        struct eagle_wm_shm_hdr *ohdr = (struct eagle_wm_shm_hdr *)w->shm_base;
        uint32_t ob = __atomic_load_n(&ohdr->latest_buf, __ATOMIC_ACQUIRE);
        if (ob >= w->num_bufs) { ob = 0U; }
        const uint32_t *old_px = (const uint32_t *)((const uint8_t *)w->shm_base +
                                                    WM_SHM_HDR_BYTES + (size_t)ob * w->frame_stride_bytes);
        int copy_w = (w->cw < new_cw) ? w->cw : new_cw;
        int copy_h = (w->ch < new_ch) ? w->ch : new_ch;
        for (int r = 0; r < copy_h; r++) {
            memcpy(&new_px[(size_t)r * (size_t)new_cw],
                   &old_px[(size_t)r * (size_t)w->cw],
                   (size_t)copy_w * sizeof(uint32_t));
        }
    }

    mark_window_dirty(w);

    if (w->shm_base != NULL && w->shm_size > 0U) { munmap(w->shm_base, w->shm_size); }
    if (w->shm_fd >= 0) { close(w->shm_fd); }
    if (w->shm_path[0] != '\0') { (void)unlink(w->shm_path); }

    w->shm_fd = sfd;
    w->shm_size = aligned;
    w->frame_stride_bytes = frame_stride;
    w->num_bufs = num_bufs;
    w->shm_base = mem;
    w->cw = new_cw;
    w->ch = new_ch;
    snprintf(w->shm_path, sizeof(w->shm_path), "%s", new_path);

    mark_window_dirty(w);

    struct eagle_wm_msg rmsg;
    memset(&rmsg, 0, sizeof(rmsg));
    rmsg.magic = EAGLE_WM_MAGIC;
    rmsg.type = WM_MSG_RESIZE;
    rmsg.win_id = w->id;
    rmsg.flags = WM_FLAG_SHM_RING;
    rmsg.a = new_cw;
    rmsg.b = new_ch;
    snprintf(rmsg.text, sizeof(rmsg.text), "%s", new_path);
    (void)send_msg_to_client(w->client_fd, &rmsg);
    sync_dock_visibility();
    return true;
}

static void toggle_maximize_window(int slot)
{
    struct comp_window *w = &g_dm.wins[slot];
    if (!w->active) { return; }
    mark_window_dirty(w);

    if (!w->maximized) {
        w->restore_x = w->x;
        w->restore_y = w->y;
        w->restore_cw = w->cw;
        w->restore_ch = w->ch;
        w->maximized = true;
        w->x = 0;
        w->y = TOPBAR_H;
        g_dm.dock_revealed = false;
        int max_w = (int)g_dm.fb_info.width - 2;
        int max_h = (int)g_dm.fb_info.height - TOPBAR_H - TITLEBAR_H - 1;
        (void)resize_window_slot(slot, max_w, max_h);
    } else {
        w->maximized = false;
        w->x = w->restore_x;
        w->y = w->restore_y;
        (void)resize_window_slot(slot, w->restore_cw, w->restore_ch);
    }
    mark_window_dirty(w);
    sync_dock_visibility();
    mark_dock_dirty();
}

#define DM_DRAG_THRESHOLD_PX 8
static int g_drag_pending_slot = -1;
static int g_drag_start_mx = 0;
static int g_drag_start_my = 0;
static int g_tl_pressed_slot = -1;
static int g_tl_pressed_btn = 0; /* 1=close, 2=minimize, 3=maximize */

static void destroy_window_slot(int slot)
{
    if (slot < 0 || slot >= MAX_WINDOWS || !g_dm.wins[slot].active) { return; }
    if (g_drag_pending_slot == slot) { g_drag_pending_slot = -1; }
    if (g_tl_pressed_slot == slot)   { g_tl_pressed_slot = -1; g_tl_pressed_btn = 0; }
    int old_focus = focused_window_slot();
    struct comp_window *w = &g_dm.wins[slot];
    mark_window_dirty(w);

    if (w->shm_base != NULL && w->shm_size > 0U) { munmap(w->shm_base, w->shm_size); }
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
    if (g_dm.resize_slot == slot) { g_dm.resize_slot = -1; }
    notify_focus_change(old_focus, focused_window_slot());
    sync_dock_visibility();
    mark_dock_dirty();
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

static void prerender_wallpaper(void);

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
            int max_w = (int)g_dm.fb_info.width - 20;
            int max_h = (int)g_dm.fb_info.height - TOPBAR_H - DOCK_H - DOCK_MARGIN_B - TITLEBAR_H - 18;
            if (cw < MIN_WIN_W) { cw = MIN_WIN_W; }
            if (ch < MIN_WIN_H) { ch = MIN_WIN_H; }
            if (cw > max_w) { cw = max_w; }
            if (ch > max_h) { ch = max_h; }

            size_t raw_sz = (size_t)cw * (size_t)ch * sizeof(uint32_t);
            size_t frame_stride = (raw_sz + 4095U) & ~4095U;
            uint32_t num_bufs = (WM_SHM_HDR_BYTES + frame_stride * 3U <= 30U * 1024U * 1024U) ? 3U : 2U;
            size_t aligned = WM_SHM_HDR_BYTES + frame_stride * (size_t)num_bufs;
            uint32_t wid = ++g_dm.next_win_id;
            char spath[96];
            snprintf(spath, sizeof(spath), "/dev/shm/wm_%u_0", wid);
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

            struct eagle_wm_shm_hdr *hdr = (struct eagle_wm_shm_hdr *)mem;
            memset(hdr, 0, sizeof(*hdr));
            hdr->magic = EAGLE_SHM_MAGIC;
            hdr->num_bufs = num_bufs;
            hdr->frame_stride_bytes = (uint32_t)frame_stride;
            hdr->width = (uint32_t)cw;
            hdr->height = (uint32_t)ch;
            hdr->latest_buf = 0U;
            hdr->comp_buf = -1;
            hdr->frame_seq = 0U;

            uint32_t *buf0 = (uint32_t *)((uint8_t *)mem + WM_SHM_HDR_BYTES);
            for (int pi = 0; pi < cw * ch; pi++) { buf0[pi] = UI_COL_BG; }

            int old_focus = focused_window_slot();
            w->id = wid;
            w->shm_gen = 0U;
            w->shm_fd = sfd;
            w->shm_size = aligned;
            w->frame_stride_bytes = frame_stride;
            w->num_bufs = num_bufs;
            w->shm_base = mem;
            snprintf(w->shm_path, sizeof(w->shm_path), "%s", spath);
            w->cw = cw;
            w->ch = ch;
            w->minimized = false;
            w->maximized = false;
            snprintf(w->title, sizeof(w->title), "%.63s", msg->text[0] ? msg->text : "Window");

            if (msg->c >= 0 && msg->d >= TOPBAR_H) {
                w->x = msg->c;
                w->y = msg->d;
            } else {
                int step = g_dm.cascade_step++ % 6;
                w->x = 40 + step * 34;
                w->y = TOPBAR_H + 18 + step * 26;
            }
            if (w->x + w->cw > (int)g_dm.fb_info.width - 8) {
                w->x = (int)g_dm.fb_info.width - w->cw - 8;
            }
            if (w->x < 8) { w->x = 8; }
            if (w->y < TOPBAR_H + 6) { w->y = TOPBAR_H + 6; }

            g_dm.z_order[g_dm.z_count++] = slot;

            struct eagle_wm_msg rep;
            memset(&rep, 0, sizeof(rep));
            rep.magic = EAGLE_WM_MAGIC;
            rep.type = WM_MSG_CREATED;
            rep.win_id = wid;
            rep.flags = WM_FLAG_SHM_RING;
            rep.a = cw;
            rep.b = ch;
            snprintf(rep.text, sizeof(rep.text), "%s", spath);
            (void)send_msg_to_client(w->client_fd, &rep);

            notify_focus_change(old_focus, slot);
            mark_window_dirty(w);
            sync_dock_visibility();
            mark_dock_dirty();
            break;
        }
        case WM_MSG_DAMAGE:
            if (!w->minimized) {
                if (msg->c > 0 && msg->d > 0) {
                    mark_dirty(w->x + 1 + msg->a, w->y + TITLEBAR_H + msg->b, msg->c, msg->d);
                } else {
                    mark_dirty(w->x, w->y + TITLEBAR_H, w->cw + 2, w->ch + 2);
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
        case WM_MSG_SET_CONFIG:
            if (msg->a >= 0 && msg->a <= 3 && msg->a != g_dm.wallpaper_theme) {
                g_dm.wallpaper_theme = msg->a;
                prerender_wallpaper();
                mark_dirty_all();
            }
            if (msg->b == 0 || msg->b == 1) {
                g_dm.dock_intellihide = (msg->b != 0);
                sync_dock_visibility();
                mark_dock_dirty();
            }
            break;
        case WM_MSG_SET_CURSOR: {
            enum cursor_kind next_c = (msg->a == (int32_t)WM_CURSOR_IBEAM)
                                          ? CURSOR_IBEAM : CURSOR_ARROW;
            if (w->client_cursor != next_c) {
                enum cursor_kind old_c = g_dm.cursor;
                w->client_cursor = next_c;
                g_dm.cursor = compute_hover_cursor(g_dm.mx, g_dm.my);
                if (g_dm.cursor != old_c) {
                    int ohx, ohy, nhx, nhy;
                    cursor_hotspot(old_c, &ohx, &ohy);
                    cursor_hotspot(g_dm.cursor, &nhx, &nhy);
                    mark_dirty(g_dm.mx - ohx, g_dm.my - ohy, 16, 16);
                    mark_dirty(g_dm.mx - nhx, g_dm.my - nhy, 16, 16);
                }
            }
            break;
        }
        case WM_MSG_DESTROY:
            destroy_window_slot(slot);
            break;
        default:
            break;
    }
}

static bool str_eq_ci(const char *a, const char *b)
{
    while (*a || *b) {
        char ca = (*a >= 'A' && *a <= 'Z') ? (char)(*a + 32) : *a;
        char cb = (*b >= 'A' && *b <= 'Z') ? (char)(*b + 32) : *b;
        if (ca != cb) { return false; }
        a++; b++;
    }
    return true;
}

static bool dock_has_label_ci(const char *label)
{
    for (int i = 0; i < g_dm.dock_count; i++) {
        if (str_eq_ci(g_dm.dock[i].label, label)) { return true; }
    }
    return false;
}

static bool dock_app_has_open_window(const struct dock_entry *de)
{
    for (int i = 0; i < g_dm.z_count; i++) {
        const struct comp_window *w = &g_dm.wins[g_dm.z_order[i]];
        if (!w->active) { continue; }
        if (de->icon == ICON_TERMINAL && strstr(w->title, "Terminal")) { return true; }
        if (de->icon == ICON_FILES    && strstr(w->title, "Files"))    { return true; }
        if (de->icon == ICON_NOTES    && strstr(w->title, "Notes"))    { return true; }
        if (de->icon == ICON_SETTINGS && strstr(w->title, "Settings")) { return true; }
        if (de->icon == ICON_SYSMON   && strstr(w->title, "System"))   { return true; }
        if (de->icon == ICON_FONTVIEW && strstr(w->title, "Font"))     { return true; }
        if (de->icon == ICON_BUNDLE   && strstr(w->title, de->label))  { return true; }
    }
    return false;
}

static void add_dock_launcher(const char *label, const char *app_bundle,
                              const char *bin_name, const char *fallback_bin,
                              uint32_t accent, enum dock_icon_kind icon)
{
    if (g_dm.dock_count >= MAX_DOCK_APPS - 1) { return; }
    const char *chosen = resolve_app_bin(app_bundle, bin_name, fallback_bin);
    snprintf(g_dm.dock[g_dm.dock_count].label, sizeof(g_dm.dock[0].label), "%.19s", label);
    snprintf(g_dm.dock[g_dm.dock_count].exec_path, sizeof(g_dm.dock[0].exec_path), "%.255s", chosen);
    g_dm.dock[g_dm.dock_count].accent_rgb = accent;
    g_dm.dock[g_dm.dock_count].icon = icon;
    g_dm.dock_count++;
}

static void scan_apps_dir(const char *apps_dir)
{
    DIR *d = opendir(apps_dir);
    if (d == NULL) { return; }
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && g_dm.dock_count < MAX_DOCK_APPS - 1) {
        if (ent->d_name[0] == '.') { continue; }
        size_t nlen = strlen(ent->d_name);
        if (nlen < 5U || strcmp(ent->d_name + nlen - 4U, ".app") != 0) { continue; }

        char pinfo[320];
        snprintf(pinfo, sizeof(pinfo), "%.80s/%.120s/PKGINFO", apps_dir, ent->d_name);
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
                     "%.80s/%.100s/%.60s", apps_dir, ent->d_name, bin);
            g_dm.dock[g_dm.dock_count].accent_rgb = 0xEC4899U;
            g_dm.dock[g_dm.dock_count].icon = ICON_BUNDLE;
            g_dm.dock_count++;
        }
    }
    closedir(d);
}

static void scan_dock_apps(void)
{
    g_dm.dock_count = 0;

    add_dock_launcher("Terminal", "Terminal.app", "terminal", "/bin/terminal", 0x22C55EU, ICON_TERMINAL);
    add_dock_launcher("Files",    "Files.app",    "files",    "/bin/files",    0x38BDF8U, ICON_FILES);
    add_dock_launcher("Notes",    "Notes.app",    "notes",    "/bin/notes",    0xF59E0BU, ICON_NOTES);
    add_dock_launcher("Settings", "Settings.app", "settings", "/bin/settings", 0x94A3B8U, ICON_SETTINGS);
    add_dock_launcher("SysMon",   "SysMon.app",   "sysmon",   "/bin/sysmon",   0x10B981U, ICON_SYSMON);
    add_dock_launcher("FontView", "FontView.app", "fontview", "/bin/fontview", 0x8B5CF6U, ICON_FONTVIEW);

    scan_apps_dir("/mnt/Applications");
    scan_apps_dir("/Applications");

    snprintf(g_dm.dock[g_dm.dock_count].label, sizeof(g_dm.dock[0].label), "Exit");
    g_dm.dock[g_dm.dock_count].exec_path[0] = '\0';
    g_dm.dock[g_dm.dock_count].accent_rgb = UI_COL_DANGER;
    g_dm.dock[g_dm.dock_count].icon = ICON_EXIT;
    g_dm.dock_count++;
}

static void prerender_wallpaper(void)
{
    struct ui_surface ws;
    ui_surface_init_fb(&ws, g_dm.wallpaper, &g_dm.fb_info);
    int w = (int)g_dm.fb_info.width;
    int h = (int)g_dm.fb_info.height;
    float fw = (float)w, fh = (float)h;
    int theme = g_dm.wallpaper_theme;

    for (int y = 0; y < h; y++) {
        float ny = (float)y / fh;
        uint32_t *line = &ws.pixels[(size_t)y * (size_t)ws.stride_px];
        for (int x = 0; x < w; x++) {
            float nx = (float)x / fw;
            float r, g, b;

            float dx1 = nx - 0.78f, dy1 = ny - 0.22f;
            float d1 = dx1 * dx1 * 1.4f + dy1 * dy1 * 2.2f;
            float glow1 = (d1 < 0.65f) ? (1.0f - d1 / 0.65f) : 0.0f;
            glow1 *= glow1;

            float dx2 = nx - 0.22f, dy2 = ny - 0.78f;
            float d2 = dx2 * dx2 * 1.3f + dy2 * dy2 * 2.0f;
            float glow2 = (d2 < 0.75f) ? (1.0f - d2 / 0.75f) : 0.0f;
            glow2 *= glow2;

            float dy3 = ny - (0.48f + 0.06f * (nx - 0.5f));
            float d3 = dy3 * dy3 * 18.0f;
            float glow3 = (d3 < 1.0f) ? (1.0f - d3) : 0.0f;
            glow3 *= glow3;

            if (theme == 1) { /* Midnight Ocean */
                r = 6.0f + 8.0f * (1.0f - ny) + glow1 * 14.0f + glow2 * 8.0f + glow3 * 10.0f;
                g = 18.0f + 22.0f * ny + glow1 * 54.0f + glow2 * 78.0f + glow3 * 36.0f;
                b = 36.0f + 38.0f * (1.0f - ny * 0.4f) + glow1 * 96.0f + glow2 * 90.0f + glow3 * 52.0f;
            } else if (theme == 2) { /* Emerald Aurora */
                r = 7.0f + 8.0f * (1.0f - ny) + glow1 * 16.0f + glow2 * 12.0f + glow3 * 18.0f;
                g = 20.0f + 24.0f * ny + glow1 * 84.0f + glow2 * 64.0f + glow3 * 44.0f;
                b = 20.0f + 18.0f * (1.0f - ny * 0.5f) + glow1 * 56.0f + glow2 * 72.0f + glow3 * 34.0f;
            } else if (theme == 3) { /* Obsidian Graphite */
                r = 14.0f + 12.0f * (1.0f - ny) + glow1 * 26.0f + glow2 * 18.0f + glow3 * 14.0f;
                g = 16.0f + 14.0f * (1.0f - ny) + glow1 * 28.0f + glow2 * 22.0f + glow3 * 16.0f;
                b = 22.0f + 18.0f * (1.0f - ny) + glow1 * 38.0f + glow2 * 30.0f + glow3 * 22.0f;
            } else { /* 0: Sequoia Dusk */
                r = 10.0f + 12.0f * (1.0f - ny) + glow1 * 72.0f + glow2 * 10.0f + glow3 * 14.0f;
                g = 14.0f + 16.0f * ny + glow1 * 22.0f + glow2 * 64.0f + glow3 * 28.0f;
                b = 28.0f + 26.0f * (1.0f - ny * 0.5f) + glow1 * 96.0f + glow2 * 88.0f + glow3 * 48.0f;
            }

            int ir = (int)r, ig = (int)g, ib = (int)b;
            if (ir > 255) { ir = 255; }
            if (ig > 255) { ig = 255; }
            if (ib > 255) { ib = 255; }
            line[x] = ui_pack_rgb(&ws, ((uint32_t)ir << 16) | ((uint32_t)ig << 8) | (uint32_t)ib);
        }
    }
}

static void draw_traffic_lights(struct ui_surface *s, const struct comp_window *w, bool is_focused)
{
    int lx0 = w->x + 12;
    int ly = w->y + 9;
    bool hover_group = is_focused && in_traffic_lights(w, g_dm.mx, g_dm.my);

    uint32_t c_red   = (is_focused || hover_group) ? 0xFF5F57U : 0x454E5EU;
    uint32_t c_amber = (is_focused || hover_group) ? 0xFEBC2EU : 0x454E5EU;
    uint32_t c_green = (is_focused || hover_group) ? 0x28C840U : 0x454E5EU;

    ui_fill_rounded_rect(s, lx0,      ly, 12, 12, 6, c_red);
    ui_fill_rounded_rect(s, lx0 + 20, ly, 12, 12, 6, c_amber);
    ui_fill_rounded_rect(s, lx0 + 40, ly, 12, 12, 6, c_green);

    if (hover_group) {
        /* Crisp, centered 2px-thick icons inside each 12x12 circle */
        for (int k = 0; k < 6; k++) {
            ui_put_px(s, lx0 + 3 + k, ly + 3 + k, 0x4D0000U);
            ui_put_px(s, lx0 + 8 - k, ly + 3 + k, 0x4D0000U);
        }
        ui_fill_rect(s, lx0 + 23, ly + 5, 6, 2, 0x6E4800U);
        ui_fill_rect(s, lx0 + 43, ly + 5, 6, 2, 0x004D12U);
        ui_fill_rect(s, lx0 + 45, ly + 3, 2, 6, 0x004D12U);
    }
}

static void blit_window(int slot, bool is_focused)
{
    struct comp_window *w = &g_dm.wins[slot];
    if (!w->active || w->minimized || w->shm_base == NULL) { return; }

    int total_w = w->cw + 2;
    int total_h = TITLEBAR_H + w->ch + 1;
    if (!rects_intersect(g_dm.dx0, g_dm.dy0, g_dm.dx1, g_dm.dy1,
                         w->x - SHADOW_PAD, w->y - SHADOW_PAD,
                         w->x + total_w + SHADOW_PAD, w->y + total_h + SHADOW_PAD)) {
        return;
    }

    struct ui_surface *s = &g_dm.back_surf;
    int rad = w->maximized ? 0 : WIN_RADIUS;

    /* Clean border-only chrome (blurred shadows deferred to visual polish phase) */

    uint32_t tb_bg = is_focused ? 0x1D2432U : 0x181E2AU;
    if (rad > 0) {
        ui_fill_rounded_rect(s, w->x, w->y, total_w, TITLEBAR_H + rad, rad, tb_bg);
    } else {
        ui_fill_rect(s, w->x, w->y, total_w, TITLEBAR_H, tb_bg);
    }
    ui_draw_hline_alpha(s, w->x + 1, w->y + TITLEBAR_H - 1, total_w - 2, 0xFFFFFFU, 20U);

    draw_traffic_lights(s, w, is_focused);

    int tw = ui_text_width(g_dm.ui_font, w->title);
    int max_tw = w->cw - 140;
    if (max_tw < 40) { max_tw = 40; }
    int tx = w->x + (total_w - ((tw < max_tw) ? tw : max_tw)) / 2;
    if (tx < w->x + 76) { tx = w->x + 76; }
    int ty = w->y + (TITLEBAR_H - ui_font_line_height(g_dm.ui_font)) / 2;
    ui_draw_text_clipped(s, g_dm.ui_font, tx, ty, max_tw, w->title,
                         is_focused ? UI_COL_TEXT : UI_COL_MUTED);

    struct eagle_wm_shm_hdr *hdr = (struct eagle_wm_shm_hdr *)w->shm_base;
    uint32_t front_idx = 0U;
    for (int tries = 0; tries < 8; tries++) {
        front_idx = __atomic_load_n(&hdr->latest_buf, __ATOMIC_ACQUIRE);
        if (front_idx >= w->num_bufs) { front_idx = 0U; }
        __atomic_store_n(&hdr->comp_buf, (int32_t)front_idx, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&hdr->latest_buf, __ATOMIC_SEQ_CST) == front_idx) {
            break;
        }
    }
    const uint32_t *front_px = (const uint32_t *)((const uint8_t *)w->shm_base +
                                                  WM_SHM_HDR_BYTES +
                                                  (size_t)front_idx * w->frame_stride_bytes);
    if (rad > 0) {
        ui_blit_rgb_rounded_bottom(s, w->x + 1, w->y + TITLEBAR_H, front_px, w->cw, w->ch, rad - 1);
    } else {
        ui_blit_rgb_buffer(s, w->x + 1, w->y + TITLEBAR_H, front_px, w->cw, w->ch);
    }
    __atomic_store_n(&hdr->comp_buf, -1, __ATOMIC_RELEASE);

    if (is_focused && !w->maximized) {
        int gx = w->x + total_w - 9;
        int gy = w->y + total_h - 9;
        ui_blend_px(s, gx + 4, gy + 4, 0xFFFFFFU, 95U);
        ui_blend_px(s, gx + 4, gy + 1, 0xFFFFFFU, 75U);
        ui_blend_px(s, gx + 1, gy + 4, 0xFFFFFFU, 75U);
    }

    ui_draw_rounded_outline(s, w->x, w->y, total_w, total_h, rad,
                            0xFFFFFFU, is_focused ? 44U : 22U);
}

static void refresh_power_telemetry(void)
{
    g_dm.pwr_ac_online = true;
    g_dm.pwr_bat_found = false;
    g_dm.pwr_bat_pct   = -1;

    FILE *fp = fopen("/proc/power", "r");
    if (fp != NULL) {
        char line[96];
        while (fgets(line, sizeof(line), fp) != NULL) {
            if (strncmp(line, "ac_online:", 10) == 0) {
                g_dm.pwr_ac_online = (atoi(line + 10) != 0);
            } else if (strncmp(line, "battery_found:", 14) == 0) {
                g_dm.pwr_bat_found = (atoi(line + 14) != 0);
            } else if (strncmp(line, "battery_pct:", 12) == 0) {
                g_dm.pwr_bat_pct = atoi(line + 12);
            }
        }
        fclose(fp);
    }

    if (g_dm.pwr_bat_pct >= 0) {
        snprintf(g_dm.pwr_label, sizeof(g_dm.pwr_label), "%s %d%%",
                 g_dm.pwr_ac_online ? "CHG" : "BAT", g_dm.pwr_bat_pct);
    } else if (g_dm.pwr_bat_found) {
        snprintf(g_dm.pwr_label, sizeof(g_dm.pwr_label), "%s",
                 g_dm.pwr_ac_online ? "AC/BAT" : "BAT ?");
    } else {
        snprintf(g_dm.pwr_label, sizeof(g_dm.pwr_label), "AC");
    }
}

static void draw_topbar(void)
{
    int fb_w = (int)g_dm.fb_info.width;
    if (!rects_intersect(g_dm.dx0, g_dm.dy0, g_dm.dx1, g_dm.dy1, 0, 0, fb_w, TOPBAR_H)) {
        return;
    }

    struct ui_surface *s = &g_dm.back_surf;
    ui_fill_rect_alpha(s, 0, 0, fb_w, TOPBAR_H, 0x0D131FU, 210U);
    ui_draw_hline_alpha(s, 0, TOPBAR_H - 1, fb_w, 0xFFFFFFU, 28U);

    int ty = (TOPBAR_H - ui_font_line_height(g_dm.ui_font)) / 2;
    if (g_dm.sys_menu_open) {
        ui_fill_rounded_rect_alpha(s, 6, 3, 62, TOPBAR_H - 6, 5, 0xFFFFFFU, 36U);
    }
    ui_draw_text(s, g_dm.ui_font, 16, ty, "Eagle", UI_COL_TEXT);

    int fslot = focused_window_slot();
    if (fslot >= 0) {
        struct comp_window *fw = &g_dm.wins[fslot];
        int gx = 80;
        int tw = ui_draw_text_clipped(s, g_dm.ui_font, gx, ty, 196, fw->title, UI_COL_TEXT);
        gx += tw + 20;
        for (int i = 0; i < fw->menu_count; i++) {
            int mw = ui_draw_text(s, g_dm.ui_font, gx, ty, fw->menu_items[i], UI_COL_TEXT_DIM);
            gx += mw + 16;
        }
    } else {
        ui_draw_text(s, g_dm.ui_font, 80, ty, "Desktop", UI_COL_TEXT_DIM);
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
    int clk_x = fb_w - cw - 12;
    ui_draw_text(s, g_dm.ui_font, clk_x, ty, clk, UI_COL_TEXT);

    /* Power / Battery pill badge left of the UTC clock */
    const char *plbl = g_dm.pwr_label[0] ? g_dm.pwr_label : "AC";
    int pw = ui_text_width(g_dm.ui_font, plbl);
    int pill_w = 24 + pw + 10;
    int pill_x = clk_x - pill_w - 14;
    int pill_y = 4;
    int pill_h = TOPBAR_H - 8;
    ui_fill_rounded_rect_alpha(s, pill_x, pill_y, pill_w, pill_h, 5, 0xFFFFFFU, 20U);
    int bx = pill_x + 6, by = pill_y + (pill_h - 10) / 2;
    ui_draw_outline(s, bx, by, 14, 10, UI_COL_TEXT_DIM);
    ui_fill_rect(s, bx + 14, by + 3, 2, 4, UI_COL_TEXT_DIM);
    uint32_t bcol = (g_dm.pwr_bat_pct >= 0 && g_dm.pwr_bat_pct <= 20 && !g_dm.pwr_ac_online)
                        ? 0xEF4444U : (g_dm.pwr_ac_online ? 0x34D399U : 0x60A5FAU);
    int fill_w = (g_dm.pwr_bat_pct >= 0) ? (10 * g_dm.pwr_bat_pct) / 100 : 10;
    if (fill_w < 2) { fill_w = 2; }
    if (fill_w > 10) { fill_w = 10; }
    ui_fill_rect(s, bx + 2, by + 2, fill_w, 6, bcol);
    ui_draw_text(s, g_dm.ui_font, bx + 20, ty, plbl, UI_COL_TEXT);
}

static void draw_sys_menu_dropdown(void)
{
    if (!g_dm.sys_menu_open) { return; }
    static const char *items[9] = {
        "Terminal",
        "Files",
        "Notes",
        "Settings",
        "System Monitor",
        "Font & Widget View",
        "Exit to Shell",
        "Reboot",
        "Shutdown"
    };
    int mx = 6, my = TOPBAR_H + 4, mw = 184, row_h = 26;
    int mh = 9 * row_h + 10;
    if (!rects_intersect(g_dm.dx0, g_dm.dy0, g_dm.dx1, g_dm.dy1,
                         mx - 6, my - 4, mx + mw + 10, my + mh + 10)) {
        return;
    }

    struct ui_surface *s = &g_dm.back_surf;
    ui_fill_rounded_rect_alpha(s, mx, my, mw, mh, 8, 0x161D2BU, 232U);
    ui_draw_rounded_outline(s, mx, my, mw, mh, 8, 0xFFFFFFU, 40U);

    int lh = ui_font_line_height(g_dm.ui_font);
    for (int i = 0; i < 9; i++) {
        int ry = my + 5 + i * row_h;
        bool hover = (g_dm.mx >= mx + 4 && g_dm.mx < mx + mw - 4 &&
                      g_dm.my >= ry && g_dm.my < ry + row_h);
        if (hover) {
            ui_fill_rounded_rect(s, mx + 5, ry + 1, mw - 10, row_h - 2, 5, UI_COL_ACCENT);
        }
        uint32_t col = hover ? 0xFFFFFFU : ((i >= 7) ? 0xFF8A80U : UI_COL_TEXT);
        ui_draw_text(s, g_dm.ui_font, mx + 14, ry + (row_h - lh) / 2, items[i], col);
    }
}

static void draw_dock_icon(struct ui_surface *s, int ix, int iy, const struct dock_entry *de)
{
    int sz = DOCK_ICON_SZ;
    switch (de->icon) {
        case ICON_TERMINAL: {
            ui_fill_rounded_rect(s, ix, iy, sz, sz, 9, 0x181B22U);
            ui_draw_rounded_outline(s, ix, iy, sz, sz, 9, 0xFFFFFFU, 42U);
            ui_draw_text(s, g_dm.icon_font, ix + 8, iy + 10, ">_", 0x4ADE80U);
            break;
        }
        case ICON_FILES: {
            ui_fill_rounded_rect(s, ix, iy, sz, sz, 9, 0x2563EBU);
            ui_fill_rounded_rect(s, ix, iy, sz / 2 + 2, sz, 9, 0x38BDF8U);
            ui_draw_rounded_outline(s, ix, iy, sz, sz, 9, 0xFFFFFFU, 46U);
            ui_fill_rect(s, ix + 11, iy + 13, 3, 5, 0x0F172AU);
            ui_fill_rect(s, ix + 26, iy + 13, 3, 5, 0x0F172AU);
            ui_fill_rect(s, ix + 12, iy + 27, 16, 2, 0x0F172AU);
            ui_fill_rect(s, ix + 10, iy + 25, 2, 2, 0x0F172AU);
            ui_fill_rect(s, ix + 28, iy + 25, 2, 2, 0x0F172AU);
            break;
        }
        case ICON_NOTES: {
            ui_fill_rounded_rect(s, ix, iy, sz, sz, 9, 0xFEF3C7U);
            ui_fill_rounded_rect(s, ix, iy, sz, 11, 9, 0xF59E0BU);
            ui_fill_rect(s, ix, iy + 7, sz, 4, 0xF59E0BU);
            ui_draw_rounded_outline(s, ix, iy, sz, sz, 9, 0xFCD34DU, 130U);
            ui_fill_rect(s, ix + 7, iy + 16, sz - 14, 2, 0x92400EU);
            ui_fill_rect(s, ix + 7, iy + 22, sz - 14, 2, 0xB45309U);
            ui_fill_rect(s, ix + 7, iy + 28, sz - 20, 2, 0xB45309U);
            break;
        }
        case ICON_SETTINGS: {
            ui_fill_rounded_rect(s, ix, iy, sz, sz, 9, 0x334155U);
            ui_draw_rounded_outline(s, ix, iy, sz, sz, 9, 0xCBD5E1U, 90U);
            ui_fill_rect(s, ix + 8,  iy + 12, 24, 2, 0x94A3B8U);
            ui_fill_rounded_rect(s, ix + 20, iy + 9, 8, 8, 4, 0x38BDF8U);
            ui_fill_rect(s, ix + 8,  iy + 21, 24, 2, 0x94A3B8U);
            ui_fill_rounded_rect(s, ix + 11, iy + 18, 8, 8, 4, 0x4ADE80U);
            ui_fill_rect(s, ix + 8,  iy + 30, 24, 2, 0x94A3B8U);
            ui_fill_rounded_rect(s, ix + 23, iy + 27, 8, 8, 4, 0xF59E0BU);
            break;
        }
        case ICON_SYSMON: {
            ui_fill_rounded_rect(s, ix, iy, sz, sz, 9, 0x064E3BU);
            ui_draw_rounded_outline(s, ix, iy, sz, sz, 9, 0x34D399U, 95U);
            ui_fill_rect(s, ix + 5,  iy + 21, 7,  2, 0x34D399U);
            ui_fill_rect(s, ix + 12, iy + 14, 2,  9, 0x34D399U);
            ui_fill_rect(s, ix + 14, iy + 10, 2, 18, 0x6EE7B7U);
            ui_fill_rect(s, ix + 16, iy + 24, 2,  6, 0x34D399U);
            ui_fill_rect(s, ix + 18, iy + 16, 2, 10, 0x34D399U);
            ui_fill_rect(s, ix + 20, iy + 21, 15, 2, 0x34D399U);
            break;
        }
        case ICON_FONTVIEW: {
            ui_fill_rounded_rect(s, ix, iy, sz, sz, 9, 0x4C1D95U);
            ui_draw_rounded_outline(s, ix, iy, sz, sz, 9, 0xC4B5FDU, 80U);
            ui_draw_text(s, g_dm.icon_font, ix + 9, iy + 10, "Aa", 0xF5F3FFU);
            break;
        }
        case ICON_EXIT: {
            ui_fill_rounded_rect(s, ix, iy, sz, sz, 9, 0x7F1D1DU);
            ui_draw_rounded_outline(s, ix, iy, sz, sz, 9, 0xFCA5A5U, 90U);
            ui_draw_rounded_outline(s, ix + 11, iy + 11, 18, 18, 9, 0xFECACAU, 230U);
            ui_fill_rect(s, ix + 19, iy + 8, 2, 10, 0xFFFFFFU);
            break;
        }
        default: {
            ui_fill_rounded_rect(s, ix, iy, sz, sz, 9, 0x831843U);
            ui_draw_rounded_outline(s, ix, iy, sz, sz, 9, 0xF9A8D4U, 80U);
            char mono2[3] = { de->label[0], de->label[1] ? de->label[1] : '\0', '\0' };
            int tw = ui_text_width(g_dm.icon_font, mono2);
            ui_draw_text(s, g_dm.icon_font, ix + (sz - tw) / 2, iy + 10, mono2, 0xFDF2F8U);
            break;
        }
    }
}

static void draw_dock(void)
{
    if (!dock_is_visible()) { return; }

    int dx, dy, dw, slot_w;
    get_dock_geometry(&dx, &dy, &dw, &slot_w);
    if (!rects_intersect(g_dm.dx0, g_dm.dy0, g_dm.dx1, g_dm.dy1,
                         dx - 10, dy - 34, dx + dw + 10, dy + DOCK_H + 10)) {
        return;
    }

    struct ui_surface *s = &g_dm.back_surf;
    ui_fill_rounded_rect_alpha(s, dx, dy, dw, DOCK_H, 16, 0x161D2CU, 206U);
    ui_draw_rounded_outline(s, dx, dy, dw, DOCK_H, 16, 0xFFFFFFU, 44U);

    int hovered_cx = -1;
    const char *hovered_label = NULL;

    int slot_idx = 0;
    for (int i = 0; i < g_dm.dock_count; i++, slot_idx++) {
        int sx = dx + 12 + slot_idx * slot_w;
        int ix = sx + (slot_w - DOCK_ICON_SZ) / 2;
        int iy = dy + 7;
        bool hover = (g_dm.mx >= sx && g_dm.mx < sx + slot_w &&
                      g_dm.my >= dy && g_dm.my < dy + DOCK_H);
        if (hover) {
            iy -= 4;
            hovered_cx = ix + DOCK_ICON_SZ / 2;
            hovered_label = g_dm.dock[i].label;
        }

        draw_dock_icon(s, ix, iy, &g_dm.dock[i]);

        if (g_dm.dock[i].icon != ICON_EXIT && dock_app_has_open_window(&g_dm.dock[i])) {
            ui_fill_rounded_rect(s, ix + DOCK_ICON_SZ / 2 - 2, dy + DOCK_H - 7, 4, 4, 2, 0xE2E8F0U);
        }
    }

    for (int i = 0; i < g_dm.z_count; i++) {
        struct comp_window *w = &g_dm.wins[g_dm.z_order[i]];
        if (!w->minimized) { continue; }
        int sx = dx + 12 + slot_idx * slot_w;
        int ix = sx + (slot_w - DOCK_ICON_SZ) / 2;
        int iy = dy + 7;
        bool hover = (g_dm.mx >= sx && g_dm.mx < sx + slot_w &&
                      g_dm.my >= dy && g_dm.my < dy + DOCK_H);
        if (hover) {
            iy -= 4;
            hovered_cx = ix + DOCK_ICON_SZ / 2;
            hovered_label = w->title;
        }
        ui_fill_rounded_rect(s, ix, iy, DOCK_ICON_SZ, DOCK_ICON_SZ, 9, 0x262E3EU);
        ui_fill_rect(s, ix + 4, iy + 5, DOCK_ICON_SZ - 8, 5, UI_COL_WARN);
        ui_draw_rounded_outline(s, ix, iy, DOCK_ICON_SZ, DOCK_ICON_SZ, 9, UI_COL_WARN, 160U);
        char two[3] = { w->title[0], w->title[1] ? w->title[1] : '\0', '\0' };
        int tw = ui_text_width(g_dm.ui_font, two);
        ui_draw_text(s, g_dm.ui_font, ix + (DOCK_ICON_SZ - tw) / 2, iy + 15, two, 0xFDE68AU);
        slot_idx++;
    }

    if (hovered_label && hovered_cx >= 0) {
        int tw = ui_text_width(g_dm.small_font, hovered_label);
        int pw = tw + 18;
        int ph = 22;
        int px = hovered_cx - pw / 2;
        int py = dy - ph - 6;
        if (px < 6) { px = 6; }
        if (px + pw > (int)g_dm.fb_info.width - 6) { px = (int)g_dm.fb_info.width - 6 - pw; }
        ui_fill_rounded_rect_alpha(s, px, py, pw, ph, 6, 0x0F172AU, 232U);
        ui_draw_rounded_outline(s, px, py, pw, ph, 6, 0xFFFFFFU, 42U);
        int ty = py + (ph - ui_font_line_height(g_dm.small_font)) / 2;
        ui_draw_text(s, g_dm.small_font, px + 9, ty, hovered_label, UI_COL_TEXT);
    }
}

static void draw_cursor(void)
{
    int hx, hy;
    cursor_hotspot(g_dm.cursor, &hx, &hy);
    int cx = g_dm.mx - hx;
    int cy = g_dm.my - hy;
    if (!rects_intersect(g_dm.dx0, g_dm.dy0, g_dm.dx1, g_dm.dy1, cx, cy, cx + 16, cy + 16)) {
        return;
    }

    const uint8_t (*spr)[16] = spr_arrow;
    if (g_dm.cursor == CURSOR_RESIZE_H)         { spr = spr_resize_h; }
    else if (g_dm.cursor == CURSOR_RESIZE_V)    { spr = spr_resize_v; }
    else if (g_dm.cursor == CURSOR_RESIZE_NWSE) { spr = spr_resize_nwse; }
    else if (g_dm.cursor == CURSOR_RESIZE_NESW) { spr = spr_resize_nesw; }
    else if (g_dm.cursor == CURSOR_IBEAM)       { spr = spr_ibeam; }

    struct ui_surface *s = &g_dm.back_surf;
    for (int r = 0; r < 16; r++) {
        for (int c = 0; c < 16; c++) {
            uint8_t p = spr[r][c];
            if (p == 1U) { ui_put_px(s, cx + c, cy + r, 0xFFFFFFU); }
            else if (p == 2U) { ui_put_px(s, cx + c, cy + r, 0x0B1120U); }
        }
    }
}

static void composite_one_rect(int x0, int y0, int x1, int y1)
{
    if (x0 >= x1 || y0 >= y1) { return; }
    g_dm.dx0 = x0; g_dm.dy0 = y0; g_dm.dx1 = x1; g_dm.dy1 = y1;

    int copy_w = x1 - x0;
    size_t row_bytes = (size_t)copy_w * sizeof(uint32_t);
    size_t stride = (size_t)g_dm.back_surf.stride_px;

    for (int y = y0; y < y1; y++) {
        size_t off = (size_t)y * stride + (size_t)x0;
        memcpy(&g_dm.back[off], &g_dm.wallpaper[off], row_bytes);
    }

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

    for (int y = y0; y < y1; y++) {
        size_t off = (size_t)y * stride + (size_t)x0;
        memcpy(&g_dm.vram[off], &g_dm.back[off], row_bytes);
    }
}

static void composite_dirty(void)
{
    int count = g_dm.dirty_count;
    if (count <= 0) { return; }
    g_dm.dirty_count = 0;
    for (int i = 0; i < count; i++) {
        composite_one_rect(g_dm.dirty_rects[i].x0, g_dm.dirty_rects[i].y0,
                           g_dm.dirty_rects[i].x1, g_dm.dirty_rects[i].y1);
    }
}

static bool handle_topbar_click(int mx, int my)
{
    if (my >= TOPBAR_H) { return false; }
    if (mx >= 4 && mx < 72) {
        g_dm.sys_menu_open = !g_dm.sys_menu_open;
        mark_topbar_dirty();
        mark_sysmenu_dirty();
        return true;
    }

    int fslot = focused_window_slot();
    if (fslot >= 0) {
        struct comp_window *fw = &g_dm.wins[fslot];
        int tw = ui_text_width(g_dm.ui_font, fw->title);
        if (tw > 196) { tw = 196; }
        int gx = 80 + tw + 20;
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
            gx += mw + 16;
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
    int x0 = 6, y0 = TOPBAR_H + 4, mw = 184, row_h = 26, mh = 9 * row_h + 10;
    g_dm.sys_menu_open = false;
    mark_topbar_dirty();
    mark_sysmenu_dirty();
    if (mx < x0 || mx >= x0 + mw || my < y0 || my >= y0 + mh) { return false; }

    int idx = (my - (y0 + 5)) / row_h;
    if (idx == 0)      { spawn_detached(resolve_app_bin("Terminal.app", "terminal", "/bin/terminal")); }
    else if (idx == 1) { spawn_detached(resolve_app_bin("Files.app", "files", "/bin/files")); }
    else if (idx == 2) { spawn_detached(resolve_app_bin("Notes.app", "notes", "/bin/notes")); }
    else if (idx == 3) { spawn_detached(resolve_app_bin("Settings.app", "settings", "/bin/settings")); }
    else if (idx == 4) { spawn_detached(resolve_app_bin("SysMon.app", "sysmon", "/bin/sysmon")); }
    else if (idx == 5) { spawn_detached(resolve_app_bin("FontView.app", "fontview", "/bin/fontview")); }
    else if (idx == 6) { g_dm.running = false; }
    else if (idx == 7) { trigger_eagled_cmd("reboot"); g_dm.running = false; }
    else if (idx == 8) { trigger_eagled_cmd("poweroff"); g_dm.running = false; }
    return true;
}

static bool handle_dock_click(int mx, int my)
{
    if (!dock_is_visible()) { return false; }

    int dx, dy, dw, slot_w;
    get_dock_geometry(&dx, &dy, &dw, &slot_w);
    if (mx < dx || mx >= dx + dw || my < dy || my >= dy + DOCK_H) { return false; }

    int slot_idx = 0;
    for (int i = 0; i < g_dm.dock_count; i++, slot_idx++) {
        int sx = dx + 12 + slot_idx * slot_w;
        if (mx >= sx && mx < sx + slot_w) {
            g_dm.dock_revealed = false;
            sync_dock_visibility();
            if (g_dm.dock[i].icon == ICON_EXIT) { g_dm.running = false; }
            else { spawn_detached(g_dm.dock[i].exec_path); }
            return true;
        }
    }

    for (int i = 0; i < g_dm.z_count; i++) {
        int s = g_dm.z_order[i];
        if (!g_dm.wins[s].minimized) { continue; }
        int sx = dx + 12 + slot_idx * slot_w;
        if (mx >= sx && mx < sx + slot_w) {
            g_dm.dock_revealed = false;
            raise_window(s);
            return true;
        }
        slot_idx++;
    }
    return true;
}

static enum cursor_kind compute_hover_cursor(int mx, int my)
{
    if (g_dm.resize_slot >= 0) {
        return edge_to_cursor(g_dm.resize_edge);
    }
    if (g_dm.drag_slot >= 0 || g_dm.sys_menu_open || my < TOPBAR_H) {
        return CURSOR_ARROW;
    }
    if (dock_is_visible()) {
        int dx, dy, dw, sw;
        get_dock_geometry(&dx, &dy, &dw, &sw);
        if (mx >= dx && mx < dx + dw && my >= dy && my < dy + DOCK_H) {
            return CURSOR_ARROW;
        }
    }
    for (int i = g_dm.z_count - 1; i >= 0; i--) {
        const struct comp_window *w = &g_dm.wins[g_dm.z_order[i]];
        if (!w->active || w->minimized) { continue; }
        int total_w = w->cw + 2;
        int total_h = TITLEBAR_H + w->ch + 1;
        if (mx >= w->x - 2 && mx <= w->x + total_w + 3 &&
            my >= w->y - 2 && my <= w->y + total_h + 3) {
            int edge = hit_test_resize_edge(w, mx, my);
            if (edge != 0) { return edge_to_cursor(edge); }
            if (mx >= w->x + 1 && mx < w->x + 1 + w->cw &&
                my >= w->y + TITLEBAR_H && my < w->y + TITLEBAR_H + w->ch) {
                return w->client_cursor;
            }
            return CURSOR_ARROW;
        }
    }
    return CURSOR_ARROW;
}

static void handle_mouse_event(const struct eagleos_mouse_event *ev)
{
    int old_mx = g_dm.mx;
    int old_my = g_dm.my;
    enum cursor_kind old_cursor = g_dm.cursor;
    uint8_t prev_btn = g_dm.buttons;

    g_dm.mx += (int)ev->dx;
    g_dm.my += (int)ev->dy;
    if (g_dm.mx < 0) { g_dm.mx = 0; }
    if (g_dm.my < 0) { g_dm.my = 0; }
    if (g_dm.mx >= (int)g_dm.fb_info.width)  { g_dm.mx = (int)g_dm.fb_info.width - 1; }
    if (g_dm.my >= (int)g_dm.fb_info.height) { g_dm.my = (int)g_dm.fb_info.height - 1; }
    g_dm.buttons = ev->buttons;

    /* Intellihide Dock reveal / hide on bottom edge */
    int d_x, d_y, d_w, d_sw;
    get_dock_geometry(&d_x, &d_y, &d_w, &d_sw);
    if (g_dm.drag_slot < 0 && g_dm.resize_slot < 0) {
        if (g_dm.my >= (int)g_dm.fb_info.height - 4) {
            g_dm.dock_revealed = true;
        } else if (g_dm.dock_revealed && g_dm.my < d_y - 28) {
            g_dm.dock_revealed = false;
        }
        sync_dock_visibility();
    }

    if (dock_is_visible()) {
        int cur_dock_hover = -1;
        if (g_dm.mx >= d_x + 12 && g_dm.mx < d_x + d_w - 12 &&
            g_dm.my >= d_y && g_dm.my < d_y + DOCK_H && d_sw > 0) {
            cur_dock_hover = (g_dm.mx - (d_x + 12)) / d_sw;
        }
        if (cur_dock_hover != g_dm.last_dock_hover) {
            g_dm.last_dock_hover = cur_dock_hover;
            mark_dock_dirty();
        }
    }

    if (g_dm.sys_menu_open && (old_mx < 200 || g_dm.mx < 200) && (old_my < 260 || g_dm.my < 260)) {
        mark_sysmenu_dirty();
    }

    /* Unified traffic-light hover dirty check */
    int fslot_h = focused_window_slot();
    if (fslot_h >= 0) {
        const struct comp_window *fw = &g_dm.wins[fslot_h];
        bool was_tl = in_traffic_lights(fw, old_mx, old_my);
        bool now_tl = in_traffic_lights(fw, g_dm.mx, g_dm.my);
        if (was_tl != now_tl) {
            mark_dirty(fw->x, fw->y, 76, TITLEBAR_H);
        }
    }

    bool left_down = (g_dm.buttons & EAGLEOS_MOUSE_BTN_LEFT) != 0U;
    bool left_press = left_down && ((prev_btn & EAGLEOS_MOUSE_BTN_LEFT) == 0U);
    bool left_release = !left_down && ((prev_btn & EAGLEOS_MOUSE_BTN_LEFT) != 0U);
    int rel_tl_slot = left_release ? g_tl_pressed_slot : -1;
    int rel_tl_btn  = left_release ? g_tl_pressed_btn  : 0;

    if (!left_down) {
        g_dm.drag_slot = -1;
        g_dm.resize_slot = -1;
        g_drag_pending_slot = -1;
        g_tl_pressed_slot = -1;
        g_tl_pressed_btn = 0;
    }

    /* Update cursor shape & mark old/new 16x16 cursor boxes dirty */
    g_dm.cursor = compute_hover_cursor(g_dm.mx, g_dm.my);
    int ohx, ohy, nhx, nhy;
    cursor_hotspot(old_cursor, &ohx, &ohy);
    cursor_hotspot(g_dm.cursor, &nhx, &nhy);
    mark_dirty(old_mx - ohx, old_my - ohy, 16, 16);
    mark_dirty(g_dm.mx - nhx, g_dm.my - nhy, 16, 16);

    /* Click-on-release for titlebar traffic-light buttons */
    if (rel_tl_slot >= 0 && rel_tl_slot < MAX_WINDOWS) {
        struct comp_window *tw = &g_dm.wins[rel_tl_slot];
        if (tw->active && !tw->minimized &&
            g_dm.my >= tw->y + 4 && g_dm.my <= tw->y + TITLEBAR_H - 2) {
            if (rel_tl_btn == 1 && g_dm.mx >= tw->x + 8 && g_dm.mx <= tw->x + 27) {
                struct eagle_wm_msg cr;
                memset(&cr, 0, sizeof(cr));
                cr.magic = EAGLE_WM_MAGIC;
                cr.type = WM_MSG_CLOSE_REQ;
                cr.win_id = tw->id;
                (void)send_msg_to_client(tw->client_fd, &cr);
            } else if (rel_tl_btn == 2 && g_dm.mx >= tw->x + 28 && g_dm.mx <= tw->x + 47) {
                int old_focus = focused_window_slot();
                mark_window_dirty(tw);
                tw->minimized = true;
                notify_focus_change(old_focus, focused_window_slot());
                sync_dock_visibility();
                mark_dock_dirty();
            } else if (rel_tl_btn == 3 && g_dm.mx >= tw->x + 48 && g_dm.mx <= tw->x + 68) {
                toggle_maximize_window(rel_tl_slot);
            }
        }
        return;
    }

    /* Suppress drags & client events while holding on a traffic-light button */
    if (left_down && g_tl_pressed_slot >= 0) {
        return;
    }

    /* 8 px titlebar drag threshold before promoting pending drag to active drag */
    if (left_down && g_drag_pending_slot >= 0 && g_dm.drag_slot < 0) {
        int pdx = g_dm.mx - g_drag_start_mx;
        int pdy = g_dm.my - g_drag_start_my;
        if (pdx * pdx + pdy * pdy >= DM_DRAG_THRESHOLD_PX * DM_DRAG_THRESHOLD_PX) {
            int ps = g_drag_pending_slot;
            g_drag_pending_slot = -1;
            if (ps >= 0 && ps < MAX_WINDOWS && g_dm.wins[ps].active && !g_dm.wins[ps].minimized) {
                g_dm.drag_slot = ps;
                g_dm.drag_ox = g_drag_start_mx - g_dm.wins[ps].x;
                g_dm.drag_oy = g_drag_start_my - g_dm.wins[ps].y;
            }
        } else {
            return;
        }
    }

    /* Active 8-way resize drag */
    if (g_dm.resize_slot >= 0) {
        struct comp_window *rw = &g_dm.wins[g_dm.resize_slot];
        int dx = g_dm.mx - g_dm.resize_start_mx;
        int dy = g_dm.my - g_dm.resize_start_my;
        int nx = g_dm.resize_start_x;
        int ny = g_dm.resize_start_y;
        int nw = g_dm.resize_start_w;
        int nh = g_dm.resize_start_h;
        int max_w = (int)g_dm.fb_info.width - 2;
        int max_h = (int)g_dm.fb_info.height - TOPBAR_H - TITLEBAR_H - 1;

        if ((g_dm.resize_edge & EDGE_RIGHT) != 0) {
            nw = (g_dm.resize_start_w + dx) & ~3;
            if (nw < MIN_WIN_W) { nw = MIN_WIN_W; }
            if (nw > max_w) { nw = max_w; }
        } else if ((g_dm.resize_edge & EDGE_LEFT) != 0) {
            nw = (g_dm.resize_start_w - dx) & ~3;
            if (nw < MIN_WIN_W) { nw = MIN_WIN_W; }
            if (nw > max_w) { nw = max_w; }
            nx = g_dm.resize_start_x + (g_dm.resize_start_w - nw);
            if (nx < 0) {
                nw += nx;
                nx = 0;
            }
        }

        if ((g_dm.resize_edge & EDGE_BOTTOM) != 0) {
            nh = (g_dm.resize_start_h + dy) & ~3;
            if (nh < MIN_WIN_H) { nh = MIN_WIN_H; }
            if (nh > max_h) { nh = max_h; }
        } else if ((g_dm.resize_edge & EDGE_TOP) != 0) {
            nh = (g_dm.resize_start_h - dy) & ~3;
            if (nh < MIN_WIN_H) { nh = MIN_WIN_H; }
            if (nh > max_h) { nh = max_h; }
            ny = g_dm.resize_start_y + (g_dm.resize_start_h - nh);
            if (ny < TOPBAR_H) {
                nh -= (TOPBAR_H - ny);
                ny = TOPBAR_H;
            }
        }

        mark_window_dirty(rw);
        rw->maximized = false;
        rw->x = nx;
        rw->y = ny;
        (void)resize_window_slot(g_dm.resize_slot, nw, nh);
        mark_window_dirty(rw);
        sync_dock_visibility();
        return;
    }

    /* Active titlebar move drag */
    if (g_dm.drag_slot >= 0) {
        struct comp_window *dw = &g_dm.wins[g_dm.drag_slot];
        mark_window_dirty(dw);
        dw->maximized = false;
        dw->x = g_dm.mx - g_dm.drag_ox;
        dw->y = g_dm.my - g_dm.drag_oy;
        if (dw->y < TOPBAR_H) { dw->y = TOPBAR_H; }
        mark_window_dirty(dw);
        sync_dock_visibility();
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
            int total_w = w->cw + 2;
            int total_h = TITLEBAR_H + w->ch + 1;
            if (g_dm.mx >= w->x - 2 && g_dm.mx <= w->x + total_w + 3 &&
                g_dm.my >= w->y - 2 && g_dm.my <= w->y + total_h + 3) {
                raise_window(s);

                /* 1. Check 8-way resize edges/corners first */
                int edge = hit_test_resize_edge(w, g_dm.mx, g_dm.my);
                if (edge != 0) {
                    g_dm.resize_slot = s;
                    g_dm.resize_edge = edge;
                    g_dm.resize_start_mx = g_dm.mx;
                    g_dm.resize_start_my = g_dm.my;
                    g_dm.resize_start_x = w->x;
                    g_dm.resize_start_y = w->y;
                    g_dm.resize_start_w = w->cw;
                    g_dm.resize_start_h = w->ch;
                    g_dm.cursor = edge_to_cursor(edge);
                    return;
                }

                /* 2. Titlebar controls (arm on press, fire on release) & 8 px pending drag */
                if (g_dm.my < w->y + TITLEBAR_H) {
                    if (g_dm.my >= w->y + 4 && g_dm.my <= w->y + TITLEBAR_H - 2) {
                        if (g_dm.mx >= w->x + 8 && g_dm.mx <= w->x + 27) {
                            g_tl_pressed_slot = s; g_tl_pressed_btn = 1; return;
                        }
                        if (g_dm.mx >= w->x + 28 && g_dm.mx <= w->x + 47) {
                            g_tl_pressed_slot = s; g_tl_pressed_btn = 2; return;
                        }
                        if (g_dm.mx >= w->x + 48 && g_dm.mx <= w->x + 68) {
                            g_tl_pressed_slot = s; g_tl_pressed_btn = 3; return;
                        }
                    }
                    g_drag_pending_slot = s;
                    g_drag_start_mx = g_dm.mx;
                    g_drag_start_my = g_dm.my;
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

static void load_desktop_config(void)
{
    g_dm.wallpaper_theme = 0;
    g_dm.dock_intellihide = true;

    struct eagleos_touchpad_cfg tp = { 1U, 1U, 1U, 0U };
    struct eagleos_audio_vol au = { 75U, 0U, EAGLEOS_AUDIO_ROUTE_AUTO, 0U };
    bool have_tp = false;
    bool have_au = false;

    FILE *fp = fopen("/mnt/etc/desktop.conf", "r");
    if (!fp) { fp = fopen("/etc/desktop.conf", "r"); }
    if (!fp) { return; }

    char line[128];
    while (fgets(line, (int)sizeof(line), fp) != NULL) {
        int v = 0;
        if (sscanf(line, "wallpaper_theme=%d", &v) == 1 && v >= 0 && v <= 3) {
            g_dm.wallpaper_theme = v;
        } else if (sscanf(line, "dock_intellihide=%d", &v) == 1) {
            g_dm.dock_intellihide = (v != 0);
        } else if (sscanf(line, "tp_speed=%d", &v) == 1 && v >= 0 && v <= 2) {
            tp.speed_level = (uint8_t)v; have_tp = true;
        } else if (sscanf(line, "tp_tap=%d", &v) == 1) {
            tp.tap_to_click = (uint8_t)(v != 0); have_tp = true;
        } else if (sscanf(line, "tp_drag=%d", &v) == 1) {
            tp.double_tap_drag = (uint8_t)(v != 0); have_tp = true;
        } else if (sscanf(line, "tp_natural_scroll=%d", &v) == 1) {
            tp.natural_scroll = (uint8_t)(v != 0); have_tp = true;
        } else if (sscanf(line, "audio_vol=%d", &v) == 1 && v >= 0 && v <= 100) {
            au.volume = (uint8_t)v; have_au = true;
        } else if (sscanf(line, "audio_mute=%d", &v) == 1) {
            au.muted = (uint8_t)(v != 0); have_au = true;
        } else if (sscanf(line, "audio_route=%d", &v) == 1 && v >= 0 && v <= 3) {
            au.route_mode = (uint8_t)v; have_au = true;
        }
    }
    fclose(fp);

    if (have_tp && g_dm.mouse_fd >= 0) {
        (void)ioctl(g_dm.mouse_fd, EAGLEOS_TP_SET_CFG, &tp);
    }
    if (have_au) {
        int afd = open("/dev/audio", O_RDWR);
        if (afd >= 0) { (void)ioctl(afd, EAGLEOS_AUDIO_SET_VOL, &au); close(afd); }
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
    g_dm.resize_slot = -1;
    g_dm.last_dock_hover = -1;
    g_dm.dock_was_visible = true;
    g_dm.cursor = CURSOR_ARROW;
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

    g_dm.ui_font    = ui_font_load(UI_FONT_SANS_PATH, 14);
    g_dm.small_font = ui_font_load(UI_FONT_SANS_PATH, 12);
    g_dm.icon_font  = ui_font_load(UI_FONT_SANS_PATH, 16);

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
    refresh_power_telemetry();
    load_desktop_config();
    scan_dock_apps();
    prerender_wallpaper();
    mark_dirty_all();

    if (demo_mode) {
        spawn_detached(resolve_app_bin("Terminal.app", "terminal", "/bin/terminal"));
        spawn_detached(resolve_app_bin("Files.app", "files", "/bin/files"));
    }

    while (g_dm.running) {
        while (waitpid(-1, NULL, WNOHANG) > 0) {}

        struct timespec now_ts;
        if (clock_gettime(CLOCK_REALTIME, &now_ts) == 0 && now_ts.tv_sec != g_dm.last_sec) {
            g_dm.last_sec = now_ts.tv_sec;
            if (g_dm.last_power_poll == 0 || (now_ts.tv_sec - g_dm.last_power_poll) >= 5) {
                g_dm.last_power_poll = now_ts.tv_sec;
                refresh_power_telemetry();
            }
            mark_dirty((int)g_dm.fb_info.width - 260, 0, 260, TOPBAR_H);
        }

        if (g_dm.dirty_count > 0) {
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
                for (int rx_burst = 0; rx_burst < 32 && w->active && w->client_fd >= 0; rx_burst++) {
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
                        break;
                    } else {
                        break;
                    }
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
    ui_font_free(g_dm.icon_font);
    ui_font_free(g_dm.small_font);
    ui_font_free(g_dm.ui_font);
    if (g_dm.kbd_fd >= 0) { close(g_dm.kbd_fd); }
    if (g_dm.mouse_fd >= 0) { close(g_dm.mouse_fd); }
    munmap(g_dm.wallpaper, g_dm.fb_info.size);
    munmap(g_dm.back, g_dm.fb_info.size);
    munmap(g_dm.vram, g_dm.fb_info.size);
    close(g_dm.fb_fd);
    return 0;
}
