/*
 * EagleOS v0.11.0-11.1 Phase 11.1 Interactive Framebuffer & Input Demo (/bin/fbdemo)
 * Verifies:
 *   - /dev/fb0 EAGLEOS_FBIOGET_INFO + EAGLEOS_FBIOSET_MODE + MAP_SHARED VRAM mmap
 *   - /dev/input/mouse0 (relative X/Y, L/R/M buttons, IntelliMouse scroll wheel)
 *   - /dev/input/kbd0 (raw press/release scancodes, modifiers, codepoints)
 *   - Non-spinning SYS_POLL event loop + clean text console restore on Esc / q
 */
#include <eagleos_user.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Compact 5x7 uppercase/digits/punctuation bitmap font for HUD rendering */
static const uint8_t glyph_digits[10][7] = {
    {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}, /* 0 */
    {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}, /* 1 */
    {0x0E,0x11,0x01,0x06,0x08,0x10,0x1F}, /* 2 */
    {0x1E,0x01,0x01,0x0E,0x01,0x01,0x1E}, /* 3 */
    {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}, /* 4 */
    {0x1F,0x10,0x10,0x1E,0x01,0x01,0x1E}, /* 5 */
    {0x0E,0x10,0x10,0x1E,0x11,0x11,0x0E}, /* 6 */
    {0x1F,0x01,0x02,0x04,0x08,0x08,0x08}, /* 7 */
    {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}, /* 8 */
    {0x0E,0x11,0x11,0x0F,0x01,0x01,0x0E}, /* 9 */
};

static const uint8_t glyph_upper[26][7] = {
    {0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}, /* A */
    {0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E}, /* B */
    {0x0F,0x10,0x10,0x10,0x10,0x10,0x0F}, /* C */
    {0x1E,0x11,0x11,0x11,0x11,0x11,0x1E}, /* D */
    {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}, /* E */
    {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10}, /* F */
    {0x0F,0x10,0x10,0x17,0x11,0x11,0x0F}, /* G */
    {0x11,0x11,0x11,0x1F,0x11,0x11,0x11}, /* H */
    {0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}, /* I */
    {0x07,0x02,0x02,0x02,0x12,0x12,0x0C}, /* J */
    {0x11,0x12,0x14,0x18,0x14,0x12,0x11}, /* K */
    {0x10,0x10,0x10,0x10,0x10,0x10,0x1F}, /* L */
    {0x11,0x1B,0x15,0x15,0x11,0x11,0x11}, /* M */
    {0x11,0x19,0x15,0x13,0x11,0x11,0x11}, /* N */
    {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}, /* O */
    {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10}, /* P */
    {0x0E,0x11,0x11,0x11,0x15,0x12,0x0D}, /* Q */
    {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}, /* R */
    {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}, /* S */
    {0x1F,0x04,0x04,0x04,0x04,0x04,0x04}, /* T */
    {0x11,0x11,0x11,0x11,0x11,0x11,0x0E}, /* U */
    {0x11,0x11,0x11,0x11,0x11,0x0A,0x04}, /* V */
    {0x11,0x11,0x11,0x15,0x15,0x15,0x0A}, /* W */
    {0x11,0x11,0x0A,0x04,0x0A,0x11,0x11}, /* X */
    {0x11,0x11,0x0A,0x04,0x04,0x04,0x04}, /* Y */
    {0x1F,0x01,0x02,0x04,0x08,0x10,0x1F}, /* Z */
};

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

struct surface {
    uint32_t *px;
    uint32_t width;
    uint32_t height;
    uint32_t stride_px;
    struct eagleos_fb_info info;
};

static inline uint32_t pack_rgb(const struct eagleos_fb_info *fi, uint32_t rgb)
{
    uint32_t r = (rgb >> 16) & 0xFFU;
    uint32_t g = (rgb >> 8) & 0xFFU;
    uint32_t b = rgb & 0xFFU;
    return (r << fi->red_shift) | (g << fi->green_shift) | (b << fi->blue_shift);
}

static inline uint32_t unpack_rgb(const struct eagleos_fb_info *fi, uint32_t packed)
{
    uint32_t r = (packed >> fi->red_shift) & 0xFFU;
    uint32_t g = (packed >> fi->green_shift) & 0xFFU;
    uint32_t b = (packed >> fi->blue_shift) & 0xFFU;
    return (r << 16) | (g << 8) | b;
}

static void put_px(struct surface *s, int x, int y, uint32_t rgb)
{
    if (x < 0 || y < 0 || (uint32_t)x >= s->width || (uint32_t)y >= s->height) { return; }
    s->px[(uint32_t)y * s->stride_px + (uint32_t)x] = pack_rgb(&s->info, rgb);
}

static void blend_px(struct surface *s, int x, int y, uint32_t rgb, uint32_t alpha)
{
    if (x < 0 || y < 0 || (uint32_t)x >= s->width || (uint32_t)y >= s->height) { return; }
    uint32_t idx = (uint32_t)y * s->stride_px + (uint32_t)x;
    uint32_t dst = unpack_rgb(&s->info, s->px[idx]);
    uint32_t inv = 255U - alpha;
    uint32_t r = (((rgb >> 16) & 0xFFU) * alpha + ((dst >> 16) & 0xFFU) * inv + 127U) / 255U;
    uint32_t g = (((rgb >> 8) & 0xFFU) * alpha + ((dst >> 8) & 0xFFU) * inv + 127U) / 255U;
    uint32_t b = ((rgb & 0xFFU) * alpha + (dst & 0xFFU) * inv + 127U) / 255U;
    s->px[idx] = pack_rgb(&s->info, (r << 16) | (g << 8) | b);
}

static void fill_rect(struct surface *s, int x, int y, int w, int h, uint32_t rgb)
{
    if (w <= 0 || h <= 0) { return; }
    int x0 = (x < 0) ? 0 : x;
    int y0 = (y < 0) ? 0 : y;
    int x1 = x + w;
    int y1 = y + h;
    if (x1 > (int)s->width)  { x1 = (int)s->width; }
    if (y1 > (int)s->height) { y1 = (int)s->height; }
    uint32_t packed = pack_rgb(&s->info, rgb);
    for (int row = y0; row < y1; row++) {
        uint32_t *line = &s->px[(uint32_t)row * s->stride_px];
        for (int col = x0; col < x1; col++) {
            line[col] = packed;
        }
    }
}

static void fill_rect_alpha(struct surface *s, int x, int y, int w, int h, uint32_t rgb, uint32_t alpha)
{
    if (w <= 0 || h <= 0) { return; }
    int x0 = (x < 0) ? 0 : x;
    int y0 = (y < 0) ? 0 : y;
    int x1 = x + w;
    int y1 = y + h;
    if (x1 > (int)s->width)  { x1 = (int)s->width; }
    if (y1 > (int)s->height) { y1 = (int)s->height; }
    for (int row = y0; row < y1; row++) {
        for (int col = x0; col < x1; col++) {
            blend_px(s, col, row, rgb, alpha);
        }
    }
}

static void draw_rect_outline(struct surface *s, int x, int y, int w, int h, uint32_t rgb)
{
    fill_rect(s, x, y, w, 1, rgb);
    fill_rect(s, x, y + h - 1, w, 1, rgb);
    fill_rect(s, x, y, 1, h, rgb);
    fill_rect(s, x + w - 1, y, 1, h, rgb);
}

static void draw_char(struct surface *s, int x, int y, char c, uint32_t rgb, int scale)
{
    static const uint8_t colon[7] = {0x00,0x04,0x00,0x00,0x00,0x04,0x00};
    static const uint8_t dash[7]  = {0x00,0x00,0x00,0x1F,0x00,0x00,0x00};
    static const uint8_t dot[7]   = {0x00,0x00,0x00,0x00,0x00,0x04,0x04};
    static const uint8_t slash[7] = {0x01,0x02,0x02,0x04,0x08,0x08,0x10};
    static const uint8_t eq[7]    = {0x00,0x00,0x1F,0x00,0x1F,0x00,0x00};
    static const uint8_t comma[7] = {0x00,0x00,0x00,0x00,0x00,0x04,0x08};
    static const uint8_t lparen[7]= {0x02,0x04,0x08,0x08,0x08,0x04,0x02};
    static const uint8_t rparen[7]= {0x08,0x04,0x02,0x02,0x02,0x04,0x08};
    static const uint8_t plus[7]  = {0x00,0x04,0x04,0x1F,0x04,0x04,0x00};

    const uint8_t *rows = NULL;
    if (c >= '0' && c <= '9') { rows = glyph_digits[c - '0']; }
    else if (c >= 'A' && c <= 'Z') { rows = glyph_upper[c - 'A']; }
    else if (c >= 'a' && c <= 'z') { rows = glyph_upper[c - 'a']; }
    else if (c == ':') { rows = colon; }
    else if (c == '-') { rows = dash; }
    else if (c == '.') { rows = dot; }
    else if (c == '/') { rows = slash; }
    else if (c == '=') { rows = eq; }
    else if (c == ',') { rows = comma; }
    else if (c == '(') { rows = lparen; }
    else if (c == ')') { rows = rparen; }
    else if (c == '+') { rows = plus; }
    else { return; }

    for (int r = 0; r < 7; r++) {
        for (int col = 0; col < 5; col++) {
            if ((rows[r] & (1U << (4 - col))) != 0U) {
                fill_rect(s, x + col * scale, y + r * scale, scale, scale, rgb);
            }
        }
    }
}

static void draw_text(struct surface *s, int x, int y, const char *txt, uint32_t rgb, int scale)
{
    int cx = x;
    while (*txt != '\0') {
        draw_char(s, cx, y, *txt++, rgb, scale);
        cx += 6 * scale;
    }
}

static char *append_str(char *dst, const char *src)
{
    while (*src != '\0') { *dst++ = *src++; }
    *dst = '\0';
    return dst;
}

static char *append_i32(char *dst, int32_t val)
{
    if (val < 0) {
        *dst++ = '-';
        val = -val;
    }
    char tmp[16];
    int n = 0;
    uint32_t u = (uint32_t)val;
    if (u == 0U) { tmp[n++] = '0'; }
    while (u > 0U && n < 15) {
        tmp[n++] = (char)('0' + (u % 10U));
        u /= 10U;
    }
    while (n > 0) { *dst++ = tmp[--n]; }
    *dst = '\0';
    return dst;
}

static char *append_hex16(char *dst, uint16_t val)
{
    static const char hex[] = "0123456789ABCDEF";
    *dst++ = '0'; *dst++ = 'X';
    *dst++ = hex[(val >> 12) & 0xFU];
    *dst++ = hex[(val >> 8) & 0xFU];
    *dst++ = hex[(val >> 4) & 0xFU];
    *dst++ = hex[val & 0xFU];
    *dst = '\0';
    return dst;
}

static void draw_backdrop(struct surface *s)
{
    for (uint32_t y = 0U; y < s->height; y++) {
        uint32_t r = 13U + (y * 16U) / s->height;
        uint32_t g = 18U + (y * 24U) / s->height;
        uint32_t b = 28U + (y * 36U) / s->height;
        uint32_t packed = pack_rgb(&s->info, (r << 16) | (g << 8) | b);
        uint32_t *line = &s->px[y * s->stride_px];
        for (uint32_t x = 0U; x < s->width; x++) {
            line[x] = packed;
        }
    }
}

static void draw_cursor(struct surface *s, int mx, int my)
{
    for (int r = 0; r < 16; r++) {
        for (int c = 0; c < 12; c++) {
            uint8_t p = cursor_sprite[r][c];
            if (p == 1U) { put_px(s, mx + c, my + r, 0xF8FAFCU); }
            else if (p == 2U) { put_px(s, mx + c, my + r, 0x0F172AU); }
        }
    }
}

int main(void)
{
    int fb_fd = sys_open("/dev/fb0", EAGLEOS_O_RDWR, 0U);
    if (fb_fd < 0) {
        print_err("fbdemo", "/dev/fb0", fb_fd);
        return 1;
    }

    struct eagleos_fb_info info;
    int rc = sys_ioctl(fb_fd, EAGLEOS_FBIOGET_INFO, &info);
    if (rc < 0 || info.width == 0U || info.height == 0U || info.size == 0U) {
        println("fbdemo: FBIOGET_INFO failed");
        (void)sys_close(fb_fd);
        return 1;
    }

    void *vram = sys_mmap_file(NULL, info.size,
                               EAGLEOS_PROT_READ | EAGLEOS_PROT_WRITE,
                               EAGLEOS_MAP_SHARED, fb_fd, 0);
    if (vram == NULL) {
        println("fbdemo: mmap(/dev/fb0) failed");
        (void)sys_close(fb_fd);
        return 1;
    }

    void *back = sys_mmap(NULL, info.size,
                          EAGLEOS_PROT_READ | EAGLEOS_PROT_WRITE,
                          EAGLEOS_MAP_PRIVATE | EAGLEOS_MAP_ANONYMOUS);
    if (back == NULL) {
        println("fbdemo: backbuffer mmap failed");
        (void)sys_munmap(vram, info.size);
        (void)sys_close(fb_fd);
        return 1;
    }

    int mouse_fd = sys_open("/dev/input/mouse0", EAGLEOS_O_RDONLY | EAGLEOS_O_NONBLOCK, 0U);
    int kbd_fd   = sys_open("/dev/input/kbd0",   EAGLEOS_O_RDONLY | EAGLEOS_O_NONBLOCK, 0U);

    uint32_t gfx_on = 1U;
    (void)sys_ioctl(fb_fd, EAGLEOS_FBIOSET_MODE, &gfx_on);

    struct surface surf;
    surf.px = (uint32_t *)back;
    surf.width = info.width;
    surf.height = info.height;
    surf.stride_px = info.pitch / 4U;
    surf.info = info;

    /* Interactive paint canvas stored in a compact 320x200 RGB buffer */
    const int pad_w = 320;
    const int pad_h = 200;
    uint32_t *canvas = (uint32_t *)malloc((size_t)(pad_w * pad_h) * sizeof(uint32_t));
    if (canvas != NULL) {
        for (int i = 0; i < pad_w * pad_h; i++) { canvas[i] = 0x111827U; }
    }

    int mx = (int)info.width / 2;
    int my = (int)info.height / 2;
    uint8_t buttons = 0U;
    int32_t wheel_total = 0;
    int brush = 3;
    uint16_t last_scancode = 0U;
    uint32_t last_cp = 0U;
    uint64_t ev_count = 0ULL;

    int win_x = 36;
    int win_y = 64;
    const int win_w = 340;
    const int win_h = 230;
    bool dragging = false;
    int drag_ox = 0;
    int drag_oy = 0;

    int pad_x = (int)info.width - pad_w - 36;
    if (pad_x < win_x + win_w + 16) { pad_x = win_x; }
    int pad_y = (pad_x == win_x) ? (win_y + win_h + 24) : 64;

    bool running = true;
    bool dirty = true;

    while (running) {
        if (dirty) {
            draw_backdrop(&surf);

            /* Translucent top bar */
            fill_rect_alpha(&surf, 0, 0, (int)surf.width, 32, 0x0B1120U, 210U);
            fill_rect(&surf, 0, 32, (int)surf.width, 1, 0x334155U);
            draw_text(&surf, 14, 12, "EAGLEOS V0.11.0-11.1  /DEV/FB0 + PS/2 INPUT DEMO", 0xE2E8F0U, 1);

            char res_str[64];
            char *p = append_i32(res_str, (int32_t)info.width);
            p = append_str(p, "X");
            p = append_i32(p, (int32_t)info.height);
            p = append_str(p, " 32BPP  ESC/Q TO EXIT");
            draw_text(&surf, (int)surf.width - 250, 12, res_str, 0x38BDF8U, 1);

            /* Draggable Telemetry Window */
            fill_rect_alpha(&surf, win_x + 6, win_y + 6, win_w, win_h, 0x020617U, 130U);
            fill_rect_alpha(&surf, win_x, win_y, win_w, win_h, 0x1E293BU, 230U);
            fill_rect(&surf, win_x, win_y, win_w, 28, 0x0F172AU);
            draw_rect_outline(&surf, win_x, win_y, win_w, win_h, 0x475569U);
            fill_rect(&surf, win_x + 10, win_y + 9, 10, 10, 0xEF4444U); /* Close dot */
            fill_rect(&surf, win_x + 26, win_y + 9, 10, 10, 0xF59E0BU);
            fill_rect(&surf, win_x + 42, win_y + 9, 10, 10, 0x22C55EU);
            draw_text(&surf, win_x + 64, win_y + 11, "INPUT TELEMETRY (DRAG BAR)", 0xF1F5F9U, 1);

            char line[96];
            p = append_str(line, "MOUSE: X="); p = append_i32(p, mx);
            p = append_str(p, " Y="); p = append_i32(p, my);
            draw_text(&surf, win_x + 16, win_y + 46, line, 0x38BDF8U, 1);

            p = append_str(line, "BUTTONS: ");
            p = append_str(p, (buttons & EAGLEOS_MOUSE_BTN_LEFT)   ? "L " : "- ");
            p = append_str(p, (buttons & EAGLEOS_MOUSE_BTN_MIDDLE) ? "M " : "- ");
            p = append_str(p, (buttons & EAGLEOS_MOUSE_BTN_RIGHT)  ? "R"  : "-");
            draw_text(&surf, win_x + 16, win_y + 70, line, 0xA7F3D0U, 1);

            p = append_str(line, "WHEEL: "); p = append_i32(p, wheel_total);
            p = append_str(p, "  BRUSH: "); p = append_i32(p, brush);
            draw_text(&surf, win_x + 16, win_y + 94, line, 0xFDE68AU, 1);

            p = append_str(line, "LAST KEY: "); p = append_hex16(p, last_scancode);
            if (last_cp >= 0x20U && last_cp <= 0x7EU) {
                p = append_str(p, " (");
                *p++ = (char)last_cp;
                *p = '\0';
                p = append_str(p, ")");
            }
            draw_text(&surf, win_x + 16, win_y + 118, line, 0xE2E8F0U, 1);

            p = append_str(line, "EVENTS: "); p = append_i32(p, (int32_t)ev_count);
            draw_text(&surf, win_x + 16, win_y + 142, line, 0x94A3B8U, 1);

            draw_text(&surf, win_x + 16, win_y + 174, "LEFT DRAG TITLE BAR TO MOVE", 0xCBD5E1U, 1);
            draw_text(&surf, win_x + 16, win_y + 194, "CLICK RED DOT OR ESC TO QUIT", 0xFCA5A5U, 1);

            /* Paint Canvas Card */
            if (canvas != NULL && pad_y + pad_h + 36 <= (int)surf.height) {
                fill_rect_alpha(&surf, pad_x - 8 + 6, pad_y - 28 + 6, pad_w + 16, pad_h + 36, 0x020617U, 130U);
                fill_rect_alpha(&surf, pad_x - 8, pad_y - 28, pad_w + 16, pad_h + 36, 0x1E293BU, 230U);
                fill_rect(&surf, pad_x - 8, pad_y - 28, pad_w + 16, 24, 0x0F172AU);
                draw_rect_outline(&surf, pad_x - 8, pad_y - 28, pad_w + 16, pad_h + 36, 0x475569U);
                draw_text(&surf, pad_x, pad_y - 20, "DRAW PAD (L=PAINT R=CLEAR)", 0x38BDF8U, 1);

                for (int r = 0; r < pad_h; r++) {
                    for (int c = 0; c < pad_w; c++) {
                        put_px(&surf, pad_x + c, pad_y + r, canvas[r * pad_w + c]);
                    }
                }
                draw_rect_outline(&surf, pad_x - 1, pad_y - 1, pad_w + 2, pad_h + 2, 0x334155U);
            }

            /* Hardware-style arrow cursor sprite on top */
            draw_cursor(&surf, mx, my);

            /* Present full software backbuffer to mapped /dev/fb0 VRAM */
            memcpy(vram, back, info.size);
            dirty = false;
        }

        struct eagleos_pollfd pfds[2];
        size_t nfds = 0U;
        if (mouse_fd >= 0) {
            pfds[nfds].fd = mouse_fd;
            pfds[nfds].events = EAGLEOS_POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }
        if (kbd_fd >= 0) {
            pfds[nfds].fd = kbd_fd;
            pfds[nfds].events = EAGLEOS_POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }

        if (nfds > 0U) {
            int pr = sys_poll(pfds, nfds, 30);
            if (pr < 0) { break; }
        } else {
            (void)sys_sleep_ms(30);
        }

        if (mouse_fd >= 0) {
            struct eagleos_mouse_event mev[16];
            int64_t n = sys_read(mouse_fd, mev, sizeof(mev));
            if (n > 0) {
                size_t cnt = (size_t)n / sizeof(mev[0]);
                for (size_t i = 0U; i < cnt; i++) {
                    uint8_t prev_btn = buttons;
                    mx += (int)mev[i].dx;
                    my += (int)mev[i].dy;
                    if (mx < 0) { mx = 0; }
                    if (my < 0) { my = 0; }
                    if (mx >= (int)info.width)  { mx = (int)info.width - 1; }
                    if (my >= (int)info.height) { my = (int)info.height - 1; }
                    buttons = mev[i].buttons;
                    if (mev[i].dz != 0) {
                        wheel_total += (int32_t)mev[i].dz;
                        brush += (int)mev[i].dz;
                        if (brush < 1) { brush = 1; }
                        if (brush > 10) { brush = 10; }
                    }
                    ev_count++;

                    bool left_down = (buttons & EAGLEOS_MOUSE_BTN_LEFT) != 0U;
                    bool left_edge = left_down && ((prev_btn & EAGLEOS_MOUSE_BTN_LEFT) == 0U);
                    bool right_down = (buttons & EAGLEOS_MOUSE_BTN_RIGHT) != 0U;

                    if (left_edge) {
                        /* Red close dot hit-test */
                        if (mx >= win_x + 8 && mx <= win_x + 22 && my >= win_y + 7 && my <= win_y + 21) {
                            running = false;
                        } else if (mx >= win_x && mx < win_x + win_w && my >= win_y && my < win_y + 28) {
                            dragging = true;
                            drag_ox = mx - win_x;
                            drag_oy = my - win_y;
                        }
                    }
                    if (!left_down) { dragging = false; }
                    if (dragging) {
                        win_x = mx - drag_ox;
                        win_y = my - drag_oy;
                        if (win_y < 34) { win_y = 34; }
                    }

                    if (canvas != NULL) {
                        if (left_down && !dragging &&
                            mx >= pad_x && mx < pad_x + pad_w &&
                            my >= pad_y && my < pad_y + pad_h) {
                            int cx = mx - pad_x;
                            int cy = my - pad_y;
                            for (int dy = -brush; dy <= brush; dy++) {
                                for (int dx = -brush; dx <= brush; dx++) {
                                    int px = cx + dx;
                                    int py = cy + dy;
                                    if (px >= 0 && px < pad_w && py >= 0 && py < pad_h) {
                                        canvas[py * pad_w + px] = 0x38BDF8U;
                                    }
                                }
                            }
                        } else if (right_down &&
                                   mx >= pad_x && mx < pad_x + pad_w &&
                                   my >= pad_y && my < pad_y + pad_h) {
                            for (int k = 0; k < pad_w * pad_h; k++) { canvas[k] = 0x111827U; }
                        }
                    }
                    dirty = true;
                }
            }
        }

        if (kbd_fd >= 0) {
            struct eagleos_key_event kev[16];
            int64_t n = sys_read(kbd_fd, kev, sizeof(kev));
            if (n > 0) {
                size_t cnt = (size_t)n / sizeof(kev[0]);
                for (size_t i = 0U; i < cnt; i++) {
                    ev_count++;
                    if (kev[i].state == EAGLEOS_KEY_STATE_PRESS) {
                        last_scancode = kev[i].scancode;
                        last_cp = kev[i].codepoint;
                        if (kev[i].scancode == 0x01U ||
                            kev[i].codepoint == 'q' ||
                            kev[i].codepoint == 'Q') {
                            running = false;
                        }
                    }
                    dirty = true;
                }
            }
        }
    }

    uint32_t gfx_off = 0U;
    (void)sys_ioctl(fb_fd, EAGLEOS_FBIOSET_MODE, &gfx_off);

    if (canvas != NULL) { free(canvas); }
    if (kbd_fd >= 0) { (void)sys_close(kbd_fd); }
    if (mouse_fd >= 0) { (void)sys_close(mouse_fd); }
    (void)sys_munmap(back, info.size);
    (void)sys_munmap(vram, info.size);
    (void)sys_close(fb_fd);
    return 0;
}
