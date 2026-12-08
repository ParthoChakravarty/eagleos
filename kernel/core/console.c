#include <eagleos/console.h>
#include <eagleos/errno.h>
#include <eagleos/framebuffer.h>
#include <eagleos/keyboard.h>
#include <eagleos/sched.h>
#include <eagleos/serial.h>
#include <eagleos/spinlock.h>
#include <eagleos/string.h>

#include <stdint.h>
#include <stddef.h>

#define CONSOLE_MARGIN_X    14U
#define CONSOLE_MARGIN_Y    10U

#define DEFAULT_BG_COLOR    0x0D1117U
#define DEFAULT_FG_COLOR    0xE6EDF3U
#define CURSOR_COLOR        0x58D5B9U
#define CURSOR_HEIGHT       2U

enum ansi_state { ANSI_NORMAL = 0, ANSI_ESC, ANSI_CSI };

static const uint32_t ansi_colors[16] = {
    0x161B22U, /* 0: black */
    0xF85149U, /* 1: red */
    0x3FB950U, /* 2: green */
    0xD29922U, /* 3: yellow */
    0x58A6FFU, /* 4: blue */
    0xBC8CFFU, /* 5: magenta */
    0x58D5B9U, /* 6: cyan/teal */
    0xC9D1D9U, /* 7: white */
    0x6E7681U, /* 8: bright black (gray) */
    0xFF7B72U, /* 9: bright red */
    0x56D364U, /* 10: bright green */
    0xE3B341U, /* 11: bright yellow */
    0x79C0FFU, /* 12: bright blue */
    0xD2A8FFU, /* 13: bright magenta */
    0x76E3CAU, /* 14: bright cyan */
    0xF0F6FCU  /* 15: bright white */
};

static spinlock_t console_lock = SPINLOCK_INIT;
static uint64_t cursor_col = 0;
static uint64_t cursor_row = 0;
static uint64_t cols = 80;
static uint64_t rows = 25;
static uint64_t cell_w = 9;
static uint64_t cell_h = 18;
static uint64_t screen_width = 0;
static uint64_t screen_height = 0;

static uint32_t fg_color = DEFAULT_FG_COLOR;
static uint32_t bg_color = DEFAULT_BG_COLOR;
static bool bold_attr = false;

static bool initialized = false;
static bool graphics_mode = false;
static uint32_t graphics_owner_pid = 0U;
static bool keyboard_available = false;
static bool cursor_drawn = false;

/* ANSI CSI parser state */
static enum ansi_state esc_state = ANSI_NORMAL;
static uint32_t csi_params[4];
static size_t csi_param_count = 0;
static uint32_t csi_cur = 0;
static bool csi_has_digit = false;

/* UTF-8 decoder state */
static uint32_t utf8_cp = 0;
static uint8_t utf8_expected = 0;

/* TTY termios & foreground PID state */
static struct eagleos_termios tty_termios = {
    .c_lflag = EAGLEOS_ISIG
};
static volatile int tty_fg_pid = 0;

static inline uint64_t cell_px_x(uint64_t col) { return CONSOLE_MARGIN_X + col * cell_w; }
static inline uint64_t cell_px_y(uint64_t row) { return CONSOLE_MARGIN_Y + row * cell_h; }

static void cursor_hide_locked(void)
{
    if (!initialized || !cursor_drawn) { return; }
    framebuffer_fill_rect(
        cell_px_x(cursor_col),
        cell_px_y(cursor_row) + cell_h - CURSOR_HEIGHT,
        cell_w,
        CURSOR_HEIGHT,
        bg_color
    );
    cursor_drawn = false;
}

static void cursor_show_locked(void)
{
    if (!initialized) { return; }
    uint64_t col = (cursor_col < cols) ? cursor_col : (cols - 1U);
    uint64_t row = (cursor_row < rows) ? cursor_row : (rows - 1U);
    framebuffer_fill_rect(
        cell_px_x(col),
        cell_px_y(row) + cell_h - CURSOR_HEIGHT,
        cell_w,
        CURSOR_HEIGHT,
        CURSOR_COLOR
    );
    cursor_drawn = true;
}

static void console_scroll_locked(void)
{
    if (cursor_row < rows) { return; }

    framebuffer_scroll_region(
        CONSOLE_MARGIN_X,
        CONSOLE_MARGIN_Y,
        cols * cell_w,
        rows * cell_h,
        cell_h,
        DEFAULT_BG_COLOR
    );
    cursor_row = rows - 1U;
}

static void console_newline_locked(void)
{
    cursor_col = 0;
    cursor_row++;
    console_scroll_locked();
}

static void console_clear_locked(void)
{
    if (!initialized || graphics_mode) { return; }
    cursor_drawn = false;
    framebuffer_clear(DEFAULT_BG_COLOR);
    cursor_col = 0;
    cursor_row = 0;
    cursor_show_locked();
}

static void draw_codepoint_locked(uint32_t cp)
{
    if (cursor_col >= cols) {
        console_newline_locked();
    }

    framebuffer_draw_glyph_aa(
        cell_px_x(cursor_col),
        cell_px_y(cursor_row),
        cp,
        fg_color,
        bg_color
    );
    cursor_col++;
    if (cursor_col >= cols) {
        console_newline_locked();
    }
}

static void apply_sgr_locked(uint32_t code)
{
    if (code == 0U) {
        fg_color = DEFAULT_FG_COLOR;
        bg_color = DEFAULT_BG_COLOR;
        bold_attr = false;
    } else if (code == 1U) {
        bold_attr = true;
    } else if (code == 22U) {
        bold_attr = false;
    } else if (code >= 30U && code <= 37U) {
        fg_color = ansi_colors[(code - 30U) + (bold_attr ? 8U : 0U)];
    } else if (code == 39U) {
        fg_color = DEFAULT_FG_COLOR;
    } else if (code >= 40U && code <= 47U) {
        bg_color = ansi_colors[code - 40U];
    } else if (code == 49U) {
        bg_color = DEFAULT_BG_COLOR;
    } else if (code >= 90U && code <= 97U) {
        fg_color = ansi_colors[(code - 90U) + 8U];
    } else if (code >= 100U && code <= 107U) {
        bg_color = ansi_colors[(code - 100U) + 8U];
    }
}

static void handle_csi_locked(char final_byte)
{
    if (csi_has_digit || csi_param_count > 0U) {
        if (csi_param_count < 4U) {
            csi_params[csi_param_count++] = csi_cur;
        }
    }

    uint32_t p0 = (csi_param_count >= 1U && csi_params[0] > 0U) ? csi_params[0] : 1U;
    uint32_t p1 = (csi_param_count >= 2U && csi_params[1] > 0U) ? csi_params[1] : 1U;

    switch (final_byte) {
        case 'm':
            if (csi_param_count == 0U) {
                apply_sgr_locked(0U);
            } else {
                for (size_t i = 0; i < csi_param_count; i++) {
                    apply_sgr_locked(csi_params[i]);
                }
            }
            break;

        case 'D': /* Left */
            cursor_col = (cursor_col > p0) ? (cursor_col - p0) : 0U;
            break;

        case 'C': /* Right */
            cursor_col += p0;
            if (cursor_col >= cols) { cursor_col = cols - 1U; }
            break;

        case 'A': /* Up */
            cursor_row = (cursor_row > p0) ? (cursor_row - p0) : 0U;
            break;

        case 'B': /* Down */
            cursor_row += p0;
            if (cursor_row >= rows) { cursor_row = rows - 1U; }
            break;

        case 'K': /* Erase to end of line */
            if (cursor_col < cols) {
                framebuffer_fill_rect(
                    cell_px_x(cursor_col),
                    cell_px_y(cursor_row),
                    (cols - cursor_col) * cell_w,
                    cell_h,
                    bg_color
                );
            }
            break;

        case 'J': /* Clear screen (CSI 2 J) */
            if (csi_param_count >= 1U && csi_params[0] == 2U) {
                console_clear_locked();
            }
            break;

        case 'H': /* Cursor position (1-based row;col) */
        case 'f':
            cursor_row = (p0 >= 1U && (uint64_t)(p0 - 1U) < rows) ? (uint64_t)(p0 - 1U) : 0U;
            cursor_col = (p1 >= 1U && (uint64_t)(p1 - 1U) < cols) ? (uint64_t)(p1 - 1U) : 0U;
            break;

        default:
            break;
    }
}

static void console_putc_locked(char c)
{
    uint8_t byte = (uint8_t)c;

    if (!initialized || graphics_mode) {
        serial_putc(c);
        return;
    }

    cursor_hide_locked();

    /* ANSI escape state machine */
    if (esc_state == ANSI_ESC) {
        serial_putc(c);
        if (c == '[') {
            esc_state = ANSI_CSI;
            csi_param_count = 0;
            csi_cur = 0;
            csi_has_digit = false;
        } else {
            esc_state = ANSI_NORMAL;
        }
        cursor_show_locked();
        return;
    }

    if (esc_state == ANSI_CSI) {
        serial_putc(c);
        if (c >= '0' && c <= '9') {
            csi_has_digit = true;
            if (csi_cur < 1000U) { csi_cur = csi_cur * 10U + (uint32_t)(c - '0'); }
        } else if (c == ';') {
            if (csi_param_count < 4U) {
                csi_params[csi_param_count++] = csi_has_digit ? csi_cur : 0U;
            }
            csi_cur = 0;
            csi_has_digit = false;
        } else {
            handle_csi_locked(c);
            esc_state = ANSI_NORMAL;
        }
        cursor_show_locked();
        return;
    }

    if (byte == 0x1BU) {
        serial_putc(c);
        esc_state = ANSI_ESC;
        utf8_expected = 0;
        cursor_show_locked();
        return;
    }

    /* Multi-byte UTF-8 continuation */
    if (utf8_expected > 0U) {
        serial_putc(c);
        if ((byte & 0xC0U) == 0x80U) {
            utf8_cp = (utf8_cp << 6) | (uint32_t)(byte & 0x3FU);
            utf8_expected--;
            if (utf8_expected == 0U) {
                draw_codepoint_locked(utf8_cp);
            }
            cursor_show_locked();
            return;
        }
        /* Invalid continuation: emit replacement glyph and re-process byte. */
        utf8_expected = 0;
        draw_codepoint_locked(0xFFFDU);
    }

    if (byte >= 0x80U) {
        serial_putc(c);
        if ((byte & 0xE0U) == 0xC0U) {
            utf8_cp = (uint32_t)(byte & 0x1FU);
            utf8_expected = 1U;
        } else if ((byte & 0xF0U) == 0xE0U) {
            utf8_cp = (uint32_t)(byte & 0x0FU);
            utf8_expected = 2U;
        } else if ((byte & 0xF8U) == 0xF0U) {
            utf8_cp = (uint32_t)(byte & 0x07U);
            utf8_expected = 3U;
        } else {
            draw_codepoint_locked(0xFFFDU);
        }
        cursor_show_locked();
        return;
    }

    switch (c) {
        case '\r':
            serial_putc(c);
            cursor_col = 0;
            break;

        case '\n':
            serial_putc(c);
            console_newline_locked();
            break;

        case '\t': {
            serial_putc(c);
            uint64_t spaces = 4U - (cursor_col % 4U);
            while (spaces-- > 0U) {
                draw_codepoint_locked(' ');
            }
            break;
        }

        case '\b':
            serial_putc('\b');
            if (cursor_col > 0U) {
                cursor_col--;
            }
            break;

        default:
            serial_putc(c);
            if (byte >= 0x20U && byte <= 0x7EU) {
                draw_codepoint_locked(byte);
            }
            break;
    }

    cursor_show_locked();
}

bool console_init(void)
{
    spinlock_init(&console_lock);
    esc_state = ANSI_NORMAL;
    utf8_expected = 0;
    cursor_drawn = false;
    fg_color = DEFAULT_FG_COLOR;
    bg_color = DEFAULT_BG_COLOR;
    bold_attr = false;
    tty_termios.c_lflag = EAGLEOS_ISIG | EAGLEOS_ICANON | EAGLEOS_ECHO;
    tty_fg_pid = 0;

    if (!framebuffer_is_initialized()) { return false; }

    screen_width = framebuffer_get_width();
    screen_height = framebuffer_get_height();
    cell_w = framebuffer_font_width();
    cell_h = framebuffer_font_height();

    if (screen_width <= CONSOLE_MARGIN_X * 2U + cell_w ||
        screen_height <= CONSOLE_MARGIN_Y * 2U + cell_h) {
        return false;
    }

    cols = (screen_width - CONSOLE_MARGIN_X * 2U) / cell_w;
    rows = (screen_height - CONSOLE_MARGIN_Y * 2U) / cell_h;
    cursor_col = 0;
    cursor_row = 0;
    initialized = true;

    console_clear_locked();
    return true;
}

void console_set_keyboard_available(bool available) { keyboard_available = available; }
void console_force_unlock(void)
{
    spinlock_init(&console_lock);
    if (graphics_mode) {
        graphics_mode = false;
        graphics_owner_pid = 0U;
        framebuffer_refresh_from_backbuffer();
    }
}

void console_set_graphics_mode(bool enabled, uint32_t owner_pid)
{
    uint64_t flags = spinlock_irq_save(&console_lock);
    bool was = graphics_mode;
    graphics_mode = enabled;
    graphics_owner_pid = enabled ? owner_pid : 0U;
    if (was && !enabled) {
        if (framebuffer_has_backbuffer()) {
            framebuffer_refresh_from_backbuffer();
        } else {
            console_clear_locked();
        }
    }
    spinlock_irq_restore(&console_lock, flags);
}

bool console_is_graphics_mode(void)
{
    return __atomic_load_n(&graphics_mode, __ATOMIC_ACQUIRE);
}

void console_on_process_exit(uint32_t pid)
{
    if (pid == 0U) { return; }
    uint64_t flags = spinlock_irq_save(&console_lock);
    if (graphics_mode && graphics_owner_pid == pid) {
        graphics_mode = false;
        graphics_owner_pid = 0U;
        if (framebuffer_has_backbuffer()) {
            framebuffer_refresh_from_backbuffer();
        } else {
            console_clear_locked();
        }
    }
    spinlock_irq_restore(&console_lock, flags);
}

void console_putc(char c)
{
    uint64_t flags = spinlock_irq_save(&console_lock);
    console_putc_locked(c);
    spinlock_irq_restore(&console_lock, flags);
}

void console_write(const char *text)
{
    if (text == NULL) { return; }
    uint64_t flags = spinlock_irq_save(&console_lock);
    while (*text != '\0') { console_putc_locked(*text++); }
    spinlock_irq_restore(&console_lock, flags);
}

void console_write_n(const char *text, size_t len)
{
    if (text == NULL || len == 0) { return; }
    uint64_t flags = spinlock_irq_save(&console_lock);
    for (size_t i = 0; i < len; i++) { console_putc_locked(text[i]); }
    spinlock_irq_restore(&console_lock, flags);
}

void console_clear(void)
{
    uint64_t flags = spinlock_irq_save(&console_lock);
    console_clear_locked();
    spinlock_irq_restore(&console_lock, flags);
}

bool console_handle_sig_char(char c)
{
    if (c == 0x03 && (tty_termios.c_lflag & EAGLEOS_ISIG) != 0U) {
        int fg = __atomic_load_n(&tty_fg_pid, __ATOMIC_ACQUIRE);
        if (fg > 1) {
            if (sched_send_signal(-fg, SIGINT) == -ESRCH) {
                (void)sched_send_signal(fg, SIGINT);
            }
            return true;
        }
    }
    return false;
}

bool console_try_getc(char *out)
{
    if (out == NULL) { return false; }
    if (keyboard_available && keyboard_poll(out)) { return true; }
    if (serial_try_getc(out)) { return true; }
    return false;
}

int64_t console_read(char *buf, size_t count)
{
    if (buf == NULL) { return -EINVAL; }
    if (count == 0) { return 0; }

    size_t read_bytes = 0;
    while (read_bytes < count) {
        if (sched_has_pending_fatal_signal()) {
            return -EINTR;
        }

        char ch = '\0';
        if (console_try_getc(&ch)) {
            if ((tty_termios.c_lflag & EAGLEOS_ICANON) != 0U) {
                if (ch == '\r') { ch = '\n'; }
                if (ch == 0x04 && read_bytes == 0U) {
                    return 0; /* Ctrl+D EOF on empty line */
                }
                if (ch == '\b' || ch == 0x7F) {
                    if (read_bytes > 0U) {
                        read_bytes--;
                        if ((tty_termios.c_lflag & EAGLEOS_ECHO) != 0U) {
                            console_write("\b \b");
                        }
                    }
                    continue;
                }
                if ((tty_termios.c_lflag & EAGLEOS_ECHO) != 0U) {
                    console_putc(ch);
                }
                buf[read_bytes++] = ch;
                if (ch == '\n') {
                    return (int64_t)read_bytes;
                }
                continue;
            }
            if ((tty_termios.c_lflag & EAGLEOS_ECHO) != 0U) {
                console_putc(ch);
            }
            buf[read_bytes++] = ch;
            while (read_bytes < count && console_try_getc(&ch)) {
                if ((tty_termios.c_lflag & EAGLEOS_ECHO) != 0U) {
                    console_putc(ch);
                }
                buf[read_bytes++] = ch;
            }
            return (int64_t)read_bytes;
        }

        if (sched_is_initialized()) {
            sched_wait_console();
        } else {
            __asm__ volatile ("sti\n\thlt" ::: "memory");
        }
    }

    return (int64_t)read_bytes;
}

void console_get_winsize(struct eagleos_winsize *out)
{
    if (out == NULL) { return; }
    out->ws_row = (uint16_t)rows;
    out->ws_col = (uint16_t)cols;
    out->ws_xpixel = (uint16_t)screen_width;
    out->ws_ypixel = (uint16_t)screen_height;
}

int console_ioctl(uint32_t req, void *arg)
{
    if (arg == NULL) { return -EINVAL; }

    uint64_t flags = spinlock_irq_save(&console_lock);
    int rc = 0;
    switch (req) {
        case EAGLEOS_TCGETS:
            *(struct eagleos_termios *)arg = tty_termios;
            break;
        case EAGLEOS_TCSETS:
        case EAGLEOS_TCSETSW:
        case EAGLEOS_TCSETSF:
            tty_termios = *(const struct eagleos_termios *)arg;
            break;
        case EAGLEOS_TIOCGPGRP:
            *(int *)arg = tty_fg_pid;
            break;
        case EAGLEOS_TIOCSPGRP:
            __atomic_store_n(&tty_fg_pid, *(const int *)arg, __ATOMIC_RELEASE);
            break;
        case EAGLEOS_TIOCGWINSZ:
            console_get_winsize((struct eagleos_winsize *)arg);
            break;
        default:
            rc = -ENOTTY;
            break;
    }
    spinlock_irq_restore(&console_lock, flags);
    return rc;
}

static int64_t console_vnode_read(struct vfs_node *node, uint64_t offset, void *buf, size_t count)
{
    (void)node; (void)offset;
    return console_read((char *)buf, count);
}

static int64_t console_vnode_write(struct vfs_node *node, uint64_t offset, const void *buf, size_t count)
{
    (void)node; (void)offset;
    console_write_n((const char *)buf, count);
    return (int64_t)count;
}

static int console_vnode_poll(struct vfs_node *node, uint32_t events)
{
    (void)node;
    int rev = 0;
    if ((events & 0x0001U) != 0U) {
        if ((keyboard_available && keyboard_has_data()) || serial_has_data()) {
            rev |= 0x0001;
        }
    }
    if ((events & 0x0004U) != 0U) {
        rev |= 0x0004;
    }
    return rev;
}

static const struct vfs_ops console_vnode_ops = {
    .read = console_vnode_read,
    .write = console_vnode_write,
    .poll = console_vnode_poll
};

static struct vfs_node console_vnode = {
    .ino = 0xFFFFFFFEULL,
    .type = VFS_TYPE_CHARDEV,
    .mode = 0666U,
    .size = 0,
    .nlink = 1U,
    .refcount = 1U,
    .ops = &console_vnode_ops
};

struct vfs_node *console_get_vnode(void) { return &console_vnode; }
