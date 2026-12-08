#ifndef EAGLEOS_WM_CLIENT_H
#define EAGLEOS_WM_CLIENT_H

#include <eagleos/font_aa.h>
#include <eagleos/wm.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

struct wm_window {
    int sock_fd;
    int shm_fd;
    uint32_t id;
    int width;
    int height;
    size_t shm_size;
    uint32_t *pixels; /* 0x00RRGGBB */
    bool focused;
    char shm_path[96];
};

static bool wm_send_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0U;
    while (sent < len) {
        ssize_t n = write(fd, p + sent, len - sent);
        if (n < 0) {
            if (errno == EINTR) { continue; }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct pollfd pfd = { .fd = fd, .events = POLLOUT, .revents = 0 };
                (void)poll(&pfd, 1, 50);
                continue;
            }
            return false;
        }
        if (n == 0) { return false; }
        sent += (size_t)n;
    }
    return true;
}

static bool wm_recv_all(int fd, void *buf, size_t len)
{
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0U;
    while (got < len) {
        ssize_t n = read(fd, p + got, len - got);
        if (n < 0) {
            if (errno == EINTR) { continue; }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
                if (poll(&pfd, 1, 500) <= 0) { return false; }
                continue;
            }
            return false;
        }
        if (n == 0) { return false; }
        got += (size_t)n;
    }
    return true;
}

static bool wm_create_window(struct wm_window *w, const char *title,
                             int width, int height, int x, int y)
{
    if (!w || width <= 0 || height <= 0) { return false; }
    memset(w, 0, sizeof(*w));
    w->sock_fd = -1;
    w->shm_fd = -1;

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) { return false; }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", EAGLE_WM_SOCK_PATH);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return false;
    }

    struct eagle_wm_msg req;
    memset(&req, 0, sizeof(req));
    req.magic = EAGLE_WM_MAGIC;
    req.type = WM_MSG_CREATE;
    req.a = width;
    req.b = height;
    req.c = x;
    req.d = y;
    snprintf(req.text, sizeof(req.text), "%s", title ? title : "EagleOS App");

    if (!wm_send_all(fd, &req, sizeof(req))) {
        close(fd);
        return false;
    }

    struct eagle_wm_msg rep;
    if (!wm_recv_all(fd, &rep, sizeof(rep)) ||
        rep.magic != EAGLE_WM_MAGIC || rep.type != WM_MSG_CREATED ||
        rep.a <= 0 || rep.b <= 0 || rep.text[0] == '\0') {
        close(fd);
        return false;
    }

    int sfd = open(rep.text, O_RDWR);
    if (sfd < 0) {
        close(fd);
        return false;
    }

    size_t sz = (size_t)rep.a * (size_t)rep.b * sizeof(uint32_t);
    size_t aligned = (sz + 4095U) & ~4095U;
    void *mem = mmap(NULL, aligned, PROT_READ | PROT_WRITE, MAP_SHARED, sfd, 0);
    if (mem == MAP_FAILED || mem == NULL) {
        close(sfd);
        close(fd);
        return false;
    }

    w->sock_fd = fd;
    w->shm_fd = sfd;
    w->id = rep.win_id;
    w->width = rep.a;
    w->height = rep.b;
    w->shm_size = aligned;
    w->pixels = (uint32_t *)mem;
    w->focused = true;
    snprintf(w->shm_path, sizeof(w->shm_path), "%s", rep.text);
    return true;
}

static bool wm_set_menu(struct wm_window *w, const char *menu_spec)
{
    if (!w || w->sock_fd < 0) { return false; }
    struct eagle_wm_msg msg;
    memset(&msg, 0, sizeof(msg));
    msg.magic = EAGLE_WM_MAGIC;
    msg.type = WM_MSG_SET_MENU;
    msg.win_id = w->id;
    snprintf(msg.text, sizeof(msg.text), "%s", menu_spec ? menu_spec : "");
    return wm_send_all(w->sock_fd, &msg, sizeof(msg));
}

static bool wm_damage(struct wm_window *w, int x, int y, int cw, int ch)
{
    if (!w || w->sock_fd < 0) { return false; }
    struct eagle_wm_msg msg;
    memset(&msg, 0, sizeof(msg));
    msg.magic = EAGLE_WM_MAGIC;
    msg.type = WM_MSG_DAMAGE;
    msg.win_id = w->id;
    msg.a = x;
    msg.b = y;
    msg.c = cw;
    msg.d = ch;
    return wm_send_all(w->sock_fd, &msg, sizeof(msg));
}

static int wm_poll_event(struct wm_window *w, struct eagle_wm_msg *out, int timeout_ms)
{
    if (!w || w->sock_fd < 0 || !out) { return -1; }
    struct pollfd pfd = { .fd = w->sock_fd, .events = POLLIN, .revents = 0 };
    int pr = poll(&pfd, 1, timeout_ms);
    if (pr < 0) { return (errno == EINTR) ? 0 : -1; }
    if (pr == 0) { return 0; }
    if ((pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) != 0 && (pfd.revents & POLLIN) == 0) {
        return -1;
    }
    if (!wm_recv_all(w->sock_fd, out, sizeof(*out))) {
        return -1;
    }
    if (out->magic != EAGLE_WM_MAGIC) { return -1; }
    if (out->type == WM_MSG_FOCUS) { w->focused = (out->a != 0); }
    return 1;
}

static void wm_destroy_window(struct wm_window *w)
{
    if (!w) { return; }
    if (w->sock_fd >= 0) {
        struct eagle_wm_msg msg;
        memset(&msg, 0, sizeof(msg));
        msg.magic = EAGLE_WM_MAGIC;
        msg.type = WM_MSG_DESTROY;
        msg.win_id = w->id;
        (void)wm_send_all(w->sock_fd, &msg, sizeof(msg));
        close(w->sock_fd);
        w->sock_fd = -1;
    }
    if (w->pixels != NULL && w->shm_size > 0U) {
        munmap(w->pixels, w->shm_size);
        w->pixels = NULL;
    }
    if (w->shm_fd >= 0) {
        close(w->shm_fd);
        w->shm_fd = -1;
    }
}

/* ---- 2D Drawing Primitives (0x00RRGGBB client surface) ---- */
static inline void wm_put_px(struct wm_window *w, int x, int y, uint32_t rgb)
{
    if (x < 0 || y < 0 || x >= w->width || y >= w->height) { return; }
    w->pixels[(size_t)y * (size_t)w->width + (size_t)x] = rgb & 0x00FFFFFFU;
}

static inline void wm_blend_px(struct wm_window *w, int x, int y, uint32_t rgb, uint32_t alpha)
{
    if (x < 0 || y < 0 || x >= w->width || y >= w->height || alpha == 0U) { return; }
    size_t idx = (size_t)y * (size_t)w->width + (size_t)x;
    if (alpha >= 255U) { w->pixels[idx] = rgb & 0x00FFFFFFU; return; }
    uint32_t dst = w->pixels[idx];
    uint32_t inv = 255U - alpha;
    uint32_t r = (((rgb >> 16) & 0xFFU) * alpha + ((dst >> 16) & 0xFFU) * inv + 127U) / 255U;
    uint32_t g = (((rgb >> 8) & 0xFFU) * alpha + ((dst >> 8) & 0xFFU) * inv + 127U) / 255U;
    uint32_t b = ((rgb & 0xFFU) * alpha + (dst & 0xFFU) * inv + 127U) / 255U;
    w->pixels[idx] = (r << 16) | (g << 8) | b;
}

static void wm_fill_rect(struct wm_window *w, int x, int y, int rw, int rh, uint32_t rgb)
{
    if (rw <= 0 || rh <= 0) { return; }
    int x0 = (x < 0) ? 0 : x;
    int y0 = (y < 0) ? 0 : y;
    int x1 = x + rw;
    int y1 = y + rh;
    if (x1 > w->width)  { x1 = w->width; }
    if (y1 > w->height) { y1 = w->height; }
    uint32_t col = rgb & 0x00FFFFFFU;
    for (int row = y0; row < y1; row++) {
        uint32_t *line = &w->pixels[(size_t)row * (size_t)w->width];
        for (int c = x0; c < x1; c++) { line[c] = col; }
    }
}

static void wm_draw_outline(struct wm_window *w, int x, int y, int rw, int rh, uint32_t rgb)
{
    wm_fill_rect(w, x, y, rw, 1, rgb);
    wm_fill_rect(w, x, y + rh - 1, rw, 1, rgb);
    wm_fill_rect(w, x, y, 1, rh, rgb);
    wm_fill_rect(w, x + rw - 1, y, 1, rh, rgb);
}

static const uint8_t *wm_glyph_aa(uint8_t ch)
{
    if (ch >= CONSOLE_FONT_ASCII_FIRST && ch <= CONSOLE_FONT_ASCII_LAST) {
        return console_font_ascii[ch - CONSOLE_FONT_ASCII_FIRST];
    }
    return console_font_ascii['?' - CONSOLE_FONT_ASCII_FIRST];
}

static void wm_draw_text_aa(struct wm_window *w, int x, int y, const char *txt, uint32_t rgb)
{
    if (!txt) { return; }
    int cx = x;
    while (*txt != '\0') {
        const uint8_t *alpha = wm_glyph_aa((uint8_t)*txt++);
        for (int r = 0; r < (int)CONSOLE_FONT_HEIGHT; r++) {
            for (int c = 0; c < (int)CONSOLE_FONT_WIDTH; c++) {
                uint8_t a = alpha[r * (int)CONSOLE_FONT_WIDTH + c];
                if (a != 0U) {
                    wm_blend_px(w, cx + c, y + r, rgb, a);
                }
            }
        }
        cx += (int)CONSOLE_FONT_WIDTH;
    }
}

#endif
