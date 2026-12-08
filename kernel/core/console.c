#include <eagleos/console.h>
#include <eagleos/framebuffer.h>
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

#define FONT_WIDTH          5
#define FONT_HEIGHT         7

#define CHARACTER_WIDTH     (6 * CONSOLE_SCALE)
#define CHARACTER_HEIGHT    (9 * CONSOLE_SCALE)

static spinlock_t console_lock = SPINLOCK_INIT;
static uint64_t cursor_x;
static uint64_t cursor_y;

static bool initialized = false;

static uint64_t screen_width;
static uint64_t screen_height;

static void console_scroll_if_needed(void)
{
    uint64_t bottom = screen_height - CONSOLE_BOTTOM;

    if (cursor_y + CHARACTER_HEIGHT <= bottom) {
        return;
    }

    framebuffer_scroll_region(
        16,
        CONSOLE_TOP,
        screen_width - 32,
        screen_height - CONSOLE_TOP - CONSOLE_BOTTOM,
        CHARACTER_HEIGHT,
        BACKGROUND_COLOR
    );

    if (cursor_y >= CHARACTER_HEIGHT) {
        cursor_y -= CHARACTER_HEIGHT;
    } else {
        cursor_y = CONSOLE_TOP;
    }
}

static void console_newline(void)
{
    cursor_x = CONSOLE_MARGIN_X;
    cursor_y += CHARACTER_HEIGHT;

    console_scroll_if_needed();
}

static void console_draw_character(char c)
{
    uint64_t right = screen_width - CONSOLE_MARGIN_X;

    if (cursor_x + FONT_WIDTH * CONSOLE_SCALE > right) {
        console_newline();
    }

    char character[2] = { c, '\0' };

    framebuffer_draw_text(
        cursor_x,
        cursor_y,
        character,
        TEXT_COLOR,
        CONSOLE_SCALE
    );

    cursor_x += CHARACTER_WIDTH;
}

static void console_putc_locked(char c)
{
    if (!initialized) {
        serial_putc(c);
        return;
    }

    switch (c) {
        case '\r':
            serial_putc(c);
            cursor_x = CONSOLE_MARGIN_X;
            return;

        case '\n':
            serial_putc(c);
            console_newline();
            return;

        case '\t': {
            serial_putc(c);

            uint64_t column =
                (cursor_x - CONSOLE_MARGIN_X) / CHARACTER_WIDTH;

            uint64_t spaces = 4 - (column % 4);

            while (spaces-- > 0) {
                console_draw_character(' ');
            }

            return;
        }

        case '\b':
            serial_write("\b \b");

            if (cursor_x >= CONSOLE_MARGIN_X + CHARACTER_WIDTH) {
                cursor_x -= CHARACTER_WIDTH;

                framebuffer_fill_rect(
                    cursor_x,
                    cursor_y,
                    CHARACTER_WIDTH,
                    CHARACTER_HEIGHT,
                    BACKGROUND_COLOR
                );
            }

            return;

        default:
            serial_putc(c);
            console_draw_character(c);
            return;
    }
}

bool console_init(void)
{
    spinlock_init(&console_lock);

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

    console_clear();

    return true;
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

void console_clear(void)
{
    uint64_t flags = spinlock_irq_save(&console_lock);
    if (!initialized) {
        spinlock_irq_restore(&console_lock, flags);
        return;
    }

    framebuffer_fill_rect(
        16,
        CONSOLE_TOP,
        screen_width - 32,
        screen_height - CONSOLE_TOP - CONSOLE_BOTTOM,
        BACKGROUND_COLOR
    );

    cursor_x = CONSOLE_MARGIN_X;
    cursor_y = CONSOLE_TOP;
    spinlock_irq_restore(&console_lock, flags);
}
