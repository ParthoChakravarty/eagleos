#include <eagleos/keyboard.h>
#include <eagleos/pic.h>

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define PS2_DATA_PORT       0x60
#define PS2_STATUS_PORT     0x64
#define PS2_COMMAND_PORT    0x64

#define PS2_STATUS_OUTPUT   0x01
#define PS2_STATUS_INPUT    0x02
#define PS2_STATUS_AUX      0x20

#define PS2_ACK             0xFA
#define PS2_RESEND          0xFE
#define TIMEOUT             100000U

static bool left_shift_pressed;
static bool right_shift_pressed;
static bool caps_lock;
static bool caps_down;
static bool extended_code;
static uint8_t pause_bytes;

static inline void outb(uint16_t port, uint8_t value)
{
    __asm__ volatile (
        "outb %0, %1"
        :
        : "a"(value), "Nd"(port)
        : "memory"
    );
}

static inline uint8_t inb(uint16_t port)
{
    uint8_t value;

    __asm__ volatile (
        "inb %1, %0"
        : "=a"(value)
        : "Nd"(port)
        : "memory"
    );

    return value;
}

static bool wait_input_clear(void)
{
    for (uint32_t i = 0; i < TIMEOUT; ++i) {
        if ((inb(PS2_STATUS_PORT) & PS2_STATUS_INPUT) == 0) {
            return true;
        }
    }

    return false;
}

static bool wait_output_full(void)
{
    for (uint32_t i = 0; i < TIMEOUT; ++i) {
        if ((inb(PS2_STATUS_PORT) & PS2_STATUS_OUTPUT) != 0) {
            return true;
        }
    }

    return false;
}

static bool controller_command(uint8_t command)
{
    if (!wait_input_clear()) {
        return false;
    }

    outb(PS2_COMMAND_PORT, command);
    return true;
}

static bool controller_write(uint8_t value)
{
    if (!wait_input_clear()) {
        return false;
    }

    outb(PS2_DATA_PORT, value);
    return true;
}

/* Send a device command and consume its ACK/RESEND response. */
static bool keyboard_send(uint8_t command)
{
    for (unsigned int attempt = 0; attempt < 3; ++attempt) {
        if (!controller_write(command) || !wait_output_full()) {
            return false;
        }

        uint8_t response = inb(PS2_DATA_PORT);

        if (response == PS2_ACK) {
            return true;
        }

        if (response != PS2_RESEND) {
            return false;
        }
    }

    return false;
}

/*
 * Initialize the first PS/2 port for polling.
 *
 * This deliberately does NOT enable controller IRQ1. The shell already has
 * a periodic PIT interrupt, so HLT wakes periodically and keyboard_poll()
 * can read the controller's output buffer. This avoids depending on the
 * current IRQ1 assembly path while keeping keyboard input functional.
 */
bool keyboard_init(void)
{
    left_shift_pressed = false;
    right_shift_pressed = false;
    caps_lock = false;
    caps_down = false;
    extended_code = false;
    pause_bytes = 0;

    /* Keep IRQ1 masked; this driver is intentionally polling-based. */
    pic_mask(1);

    /* Disable both PS/2 ports while configuring the controller. */
    if (!controller_command(0xAD) || !controller_command(0xA7)) {
        return false;
    }

    /* Discard bytes left over from firmware or the bootloader. */
    for (uint32_t i = 0; i < TIMEOUT; ++i) {
        uint8_t status = inb(PS2_STATUS_PORT);
        if ((status & PS2_STATUS_OUTPUT) == 0) {
            break;
        }
        (void)inb(PS2_DATA_PORT);
    }

    /* Read the 8042 controller configuration byte. */
    if (!controller_command(0x20) || !wait_output_full()) {
        return false;
    }

    uint8_t config = inb(PS2_DATA_PORT);

    /*
     * Bit 0 = IRQ1 disabled (polling mode).
     * Bit 1 = IRQ12 disabled.
     * Bit 4 = first-port clock enabled (clear disable bit).
     * Bit 5 = second-port clock disabled.
     * Bit 6 = set-2-to-set-1 translation enabled.
     */
    config &= (uint8_t)~0x13U;
    config |= 0x60U;

    if (!controller_command(0x60) || !controller_write(config)) {
        return false;
    }

    /* Re-enable the first PS/2 port. */
    if (!controller_command(0xAE)) {
        return false;
    }

    /*
     * Explicitly re-enable keyboard scanning and select scan-code set 2.
     * The 8042 translates set 2 to set 1, which is what keymap[] expects.
     * Some controllers/keyboards do not ACK these commands; polling is still
     * useful in that case, so treat these as best-effort configuration.
     */
    (void)keyboard_send(0xF5); /* Disable scanning while configuring. */
    (void)keyboard_send(0xF0); /* Select scan-code set. */
    (void)keyboard_send(0x02); /* Scan-code set 2. */
    (void)keyboard_send(0xF4); /* Enable scanning. */

    /* Discard any ACK or stale bytes remaining after initialization. */
    for (uint32_t i = 0; i < TIMEOUT; ++i) {
        uint8_t status = inb(PS2_STATUS_PORT);
        if ((status & PS2_STATUS_OUTPUT) == 0) {
            break;
        }
        (void)inb(PS2_DATA_PORT);
    }

    return true;
}

/*
 * IRQ1 is intentionally masked in this polling implementation.
 * Keep this symbol because irq.c still references it. If IRQ1 is accidentally
 * delivered, consume one byte so the controller does not remain wedged.
 */
void keyboard_irq_handler(void)
{
    uint8_t status = inb(PS2_STATUS_PORT);
    if ((status & PS2_STATUS_OUTPUT) != 0 && (status & PS2_STATUS_AUX) == 0) {
        (void)inb(PS2_DATA_PORT);
    }
}

/* US QWERTY scan-code set 1 keymap. */
static const char keymap[128] = {
    [0x02] = '1', [0x03] = '2', [0x04] = '3', [0x05] = '4',
    [0x06] = '5', [0x07] = '6', [0x08] = '7', [0x09] = '8',
    [0x0A] = '9', [0x0B] = '0',
    [0x0C] = '-', [0x0D] = '=', [0x0E] = '\b', [0x0F] = '\t',
    [0x10] = 'q', [0x11] = 'w', [0x12] = 'e', [0x13] = 'r',
    [0x14] = 't', [0x15] = 'y', [0x16] = 'u', [0x17] = 'i',
    [0x18] = 'o', [0x19] = 'p', [0x1A] = '[', [0x1B] = ']',
    [0x1C] = '\n',
    [0x1E] = 'a', [0x1F] = 's', [0x20] = 'd', [0x21] = 'f',
    [0x22] = 'g', [0x23] = 'h', [0x24] = 'j', [0x25] = 'k',
    [0x26] = 'l', [0x27] = ';', [0x28] = '\'', [0x29] = '`',
    [0x2B] = '\\',
    [0x2C] = 'z', [0x2D] = 'x', [0x2E] = 'c', [0x2F] = 'v',
    [0x30] = 'b', [0x31] = 'n', [0x32] = 'm', [0x33] = ',',
    [0x34] = '.', [0x35] = '/', [0x39] = ' '
};

static char shift_character(char c)
{
    if (c >= 'a' && c <= 'z') {
        return (char)(c - 'a' + 'A');
    }

    switch (c) {
        case '1': return '!'; case '2': return '@'; case '3': return '#';
        case '4': return '$'; case '5': return '%'; case '6': return '^';
        case '7': return '&'; case '8': return '*'; case '9': return '(';
        case '0': return ')'; case '-': return '_'; case '=': return '+';
        case '[': return '{'; case ']': return '}'; case ';': return ':';
        case '\'': return '"'; case '`': return '~'; case '\\': return '|';
        case ',': return '<'; case '.': return '>'; case '/': return '?';
        default: return c;
    }
}

/* Read one scan code directly from the controller and translate it. */
bool keyboard_poll(char *character)
{
    if (character == NULL) {
        return false;
    }

    uint8_t status = inb(PS2_STATUS_PORT);
    if ((status & PS2_STATUS_OUTPUT) == 0) {
        return false;
    }

    /* Ignore auxiliary-device bytes (mouse), if any. */
    if ((status & PS2_STATUS_AUX) != 0) {
        (void)inb(PS2_DATA_PORT);
        return false;
    }

    uint8_t scancode = inb(PS2_DATA_PORT);

    if (pause_bytes > 0) {
        --pause_bytes;
        return false;
    }

    if (scancode == 0xE1) {
        extended_code = false;
        pause_bytes = 5;
        return false;
    }

    if (scancode == 0xE0) {
        extended_code = true;
        return false;
    }

    if (extended_code) {
        extended_code = false;
        return false;
    }

    bool released = (scancode & 0x80U) != 0;
    uint8_t key = scancode & 0x7FU;

    if (key == 0x2A) {
        left_shift_pressed = !released;
        return false;
    }

    if (key == 0x36) {
        right_shift_pressed = !released;
        return false;
    }

    if (key == 0x3A) {
        if (released) {
            caps_down = false;
        } else if (!caps_down) {
            caps_lock = !caps_lock;
            caps_down = true;
        }
        return false;
    }

    if (released || key >= 128) {
        return false;
    }

    char c = keymap[key];
    if (c == '\0') {
        return false;
    }

    bool shift = left_shift_pressed || right_shift_pressed;
    bool letter = c >= 'a' && c <= 'z';

    if (letter) {
        if (shift != caps_lock) {
            c = (char)(c - 'a' + 'A');
        }
    } else if (shift) {
        c = shift_character(c);
    }

    *character = c;
    return true;
}
