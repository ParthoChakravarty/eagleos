#include <eagleos/console.h>
#include <eagleos/errno.h>
#include <eagleos/framebuffer.h>
#include <eagleos/keyboard.h>
#include <eagleos/sched.h>
#include <eagleos/serial.h>
#include <eagleos/spinlock.h>

#include <stdint.h>
#include <stddef.h>

#define CONSOLE_SCALE       2
#define CONSOLE_MARGIN_X    32
#define CONSOLE_TOP         128
#define CONSOLE_BOTTOM      24
#define BACKGROUND_COLOR    0x0B1020
#define TEXT_COLOR          0xD9E6F2
#define CURSOR_COLOR        0x64E6BE
#define FONT_WIDTH          5
#define FONT_HEIGHT         7
#define CHARACTER_WIDTH     (6 * CONSOLE_SCALE)
#define CHARACTER_HEIGHT    (9 * CONSOLE_SCALE)
#define CURSOR_Y_OFFSET     (FONT_HEIGHT * CONSOLE_SCALE + 1)
#define CURSOR_HEIGHT       2

enum ansi_state { ANSI_NORMAL = 0, ANSI_ESC, ANSI_CSI };

static spinlock_t console_lock = SPINLOCK_INIT;
static uint64_t cursor_x;
static uint64_t cursor_y;
static uint64_t screen_width;
static uint64_t screen_height;
static bool initialized = false;
static bool keyboard_available = false;
static bool cursor_drawn = false;
static enum ansi_state esc_state = ANSI_NORMAL;
static uint32_t csi_param = 0;
static bool csi_has_param = false;

static void cursor_hide_locked(void)
{
    if (!initialized || !cursor_drawn) {
        return;
    }
    framebuffer_fill_rect(
        cursor_x, cursor_y + CURSOR_Y_OFFSET,
        FONT_WIDTH * CONSOLE_SCALE, CURSOR_HEIGHT, BACKGROUND_COLOR
    );
    cursor_drawn = false;
}

static void cursor_show_locked(void)
{
    if (!initialized) {
        return;
    }
    uint64_t right = screen_width - CONSOLE_MARGIN_X;
    uint64_t draw_x = cursor_x;
    if (draw_x + FONT_WIDTH * CONSOLE_SCALE > right) {
        draw_x = right - FONT_WIDTH * CONSOLE_SCALE;
    }
    framebuffer_fill_rect(
        draw_x, cursor_y + CURSOR_Y_OFFSET,
        FONT_WIDTH * CONSOLE_SCALE, CURSOR_HEIGHT, CURSOR_COLOR
    );
    cursor_drawn = true;
}

static void console_scroll_if_needed(void)
{
    uint64_t bottom = screen_height - CONSOLE_BOTTOM;
    if (cursor_y + CHARACTER_HEIGHT <= bottom) {
        return;
    }
    framebuffer_scroll_region(
        16, CONSOLE_TOP,
        screen_width - 32, screen_height - CONSOLE_TOP - CONSOLE_BOTTOM,
        CHARACTER_HEIGHT, BACKGROUND_COLOR
    );
    cursor_y = (cursor_y >= CHARACTER_HEIGHT) ? (cursor_y - CHARACTER_HEIGHT) : CONSOLE_TOP;
}

static void console_newline(void)
{
    cursor_x = CONSOLE_MARGIN_X;
    cursor_y += CHARACTER_HEIGHT;
    console_scroll_if_needed();
}

static void console_clear_locked(void)
{
    if (!initialized) {
        return;
    }
    cursor_drawn = false;
    framebuffer_fill_rect(
        16, CONSOLE_TOP,
        screen_width - 32, screen_height - CONSOLE_TOP - CONSOLE_BOTTOM,
        BACKGROUND_COLOR
    );
    cursor_x = CONSOLE_MARGIN_X;
    cursor_y = CONSOLE_TOP;
    cursor_show_locked();
}

static void console_draw_character(char c)
{
    uint64_t right = screen_width - CONSOLE_MARGIN_X;
    if (cursor_x + FONT_WIDTH * CONSOLE_SCALE > right) {
        console_newline();
    }
    framebuffer_fill_rect(cursor_x, cursor_y, CHARACTER_WIDTH, CHARACTER_HEIGHT, BACKGROUND_COLOR);
    char character[2] = { c, '\0' };
    framebuffer_draw_text(cursor_x, cursor_y, character, TEXT_COLOR, CONSOLE_SCALE);
    cursor_x += CHARACTER_WIDTH;
}

static void handle_csi_locked(char final_byte)
{
    uint32_t count = (csi_has_param && csi_param > 0U) ? csi_param : 1U;
    uint64_t right = screen_width - CONSOLE_MARGIN_X;
    switch (final_byte) {
        case 'D':
            while (count-- > 0U && cursor_x >= CONSOLE_MARGIN_X + CHARACTER_WIDTH) {
                cursor_x -= CHARACTER_WIDTH;
            }
            break;
        case 'C':
            while (count-- > 0U && cursor_x + CHARACTER_WIDTH + FONT_WIDTH * CONSOLE_SCALE <= right) {
                cursor_x += CHARACTER_WIDTH;
            }
            break;
        case 'K':
            if (cursor_x < screen_width - 16U) {
                framebuffer_fill_rect(
                    cursor_x, cursor_y,
                    (screen_width - 16U) - cursor_x, CHARACTER_HEIGHT, BACKGROUND_COLOR
                );
            }
            break;
        case 'J':
            if (csi_has_param && csi_param == 2U) {
                console_clear_locked();
            }
            break;
        case 'H':
            cursor_x = CONSOLE_MARGIN_X;
            cursor_y = CONSOLE_TOP;
            break;
        default:
            break;
    }
}

static void console_putc_locked(char c)
{
    if (!initialized) {
        serial_putc(c);
        return;
    }

    cursor_hide_locked();

    if (esc_state == ANSI_ESC) {
        serial_putc(c);
        if (c == '[') {
            esc_state = ANSI_CSI;
            csi_param = 0;
            csi_has_param = false;
        } else {
            esc_state = ANSI_NORMAL;
        }
        cursor_show_locked();
        return;
    }

    if (esc_state == ANSI_CSI) {
        serial_putc(c);
        if (c >= '0' && c <= '9') {
            csi_has_param = true;
            if (csi_param < 1000U) {
                csi_param = csi_param * 10U + (uint32_t)(c - '0');
            }
        } else if (c != ';') {
            handle_csi_locked(c);
            esc_state = ANSI_NORMAL;
        }
        cursor_show_locked();
        return;
    }

    if (c == 0x1B) {
        serial_putc(c);
        esc_state = ANSI_ESC;
        cursor_show_locked();
        return;
    }

    switch (c) {
        case '\r':
            serial_putc(c);
            cursor_x = CONSOLE_MARGIN_X;
            break;
        case '\n':
            serial_putc(c);
            console_newline();
            break;
        case '\t': {
            serial_putc(c);
            uint64_t column = (cursor_x - CONSOLE_MARGIN_X) / CHARACTER_WIDTH;
            uint64_t spaces = 4U - (column % 4U);
            while (spaces-- > 0U) {
                console_draw_character(' ');
            }
            break;
        }
        case '\b':
            serial_putc('\b');
            if (cursor_x >= CONSOLE_MARGIN_X + CHARACTER_WIDTH) {
                cursor_x -= CHARACTER_WIDTH;
            }
            break;
        default:
            serial_putc(c);
            console_draw_character(c);
            break;
    }

    cursor_show_locked();
}

bool console_init(void)
{
    spinlock_init(&console_lock);
    esc_state = ANSI_NORMAL;
    cursor_drawn = false;

    if (!framebuffer_is_initialized()) {
        return false;
    }
    screen_width = framebuffer_get_width();
    screen_height = framebuffer_get_height();
    if (screen_width <= CONSOLE_MARGIN_X * 2 + CHARACTER_WIDTH ||
        screen_height <= CONSOLE_TOP + CONSOLE_BOTTOM + CHARACTER_HEIGHT) {
        return false;
    }
    cursor_x = CONSOLE_MARGIN_X;
    cursor_y = CONSOLE_TOP;
    initialized = true;
    console_clear_locked();
    return true;
}

void console_set_keyboard_available(bool available)
{
    keyboard_available = available;
}

void console_force_unlock(void)
{
    spinlock_init(&console_lock);
}

void console_putc(char c)
{
    uint64_t flags = spinlock_irq_save(&console_lock);
    console_putc_locked(c);
    spinlock_irq_restore(&console_lock, flags);
}

void console_write(const char *text)
{
    if (text == NULL) {
        return;
    }
    uint64_t flags = spinlock_irq_save(&console_lock);
    while (*text != '\0') {
        console_putc_locked(*text++);
    }
    spinlock_irq_restore(&console_lock, flags);
}

void console_write_n(const char *text, size_t len)
{
    if (text == NULL || len == 0) {
        return;
    }
    uint64_t flags = spinlock_irq_save(&console_lock);
    for (size_t i = 0; i < len; i++) {
        console_putc_locked(text[i]);
    }
    spinlock_irq_restore(&console_lock, flags);
}

void console_clear(void)
{
    uint64_t flags = spinlock_irq_save(&console_lock);
    console_clear_locked();
    spinlock_irq_restore(&console_lock, flags);
}

bool console_try_getc(char *out)
{
    if (out == NULL) {
        return false;
    }
    if (keyboard_available && keyboard_poll(out)) {
        return true;
    }
    return serial_try_getc(out);
}

int64_t console_read(char *buf, size_t count)
{
    if (buf == NULL) {
        return -EINVAL;
    }
    if (count == 0) {
        return 0;
    }
    size_t read_bytes = 0;
    while (read_bytes < count) {
        char ch = '\0';
        if (console_try_getc(&ch)) {
            buf[read_bytes++] = ch;
            while (read_bytes < count && console_try_getc(&ch)) {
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

static int64_t console_vnode_read(struct vfs_node *node, uint64_t offset, void *buf, size_t count)
{
    (void)node;
    (void)offset;
    return console_read((char *)buf, count);
}

static int64_t console_vnode_write(struct vfs_node *node, uint64_t offset, const void *buf, size_t count)
{
    (void)node;
    (void)offset;
    console_write_n((const char *)buf, count);
    return (int64_t)count;
}

static const struct vfs_ops console_vnode_ops = {
    .read = console_vnode_read,
    .write = console_vnode_write,
    .truncate = NULL,
    .lookup = NULL,
    .create = NULL,
    .mkdir = NULL,
    .unlink = NULL,
    .rmdir = NULL,
    .readdir = NULL,
    .release = NULL
};

static struct vfs_node console_vnode = {
    .ino = 0xFFFFFFFEULL,
    .type = VFS_TYPE_CHARDEV,
    .mode = 0666U,
    .size = 0,
    .nlink = 1U,
    .refcount = 1U,
    .ops = &console_vnode_ops,
    .parent = NULL,
    .fs_data = NULL
};

struct vfs_node *console_get_vnode(void)
{
    return &console_vnode;
}
