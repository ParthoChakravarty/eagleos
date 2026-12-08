#include <eagleos/keyboard.h>

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define PS2_DATA_PORT       0x60
#define PS2_STATUS_PORT     0x64
#define PS2_COMMAND_PORT    0x64

#define PS2_STATUS_OUTPUT   0x01
#define PS2_STATUS_INPUT    0x02

#define PS2_ACK             0xFA
#define PS2_RESEND          0xFE

#define TIMEOUT             100000

static bool shift_pressed = false;
static bool caps_lock = false;
static bool caps_down = false;

static bool extended_code = false;
static uint8_t pause_bytes = 0;

/* x86 port I/O */
static inline void outb(uint16_t port, uint8_t value)
{
    __asm__ volatile (
        "outb %0, %1"
        :
        : "a"(value), "Nd"(port)
    );
}

static inline uint8_t inb(uint16_t port)
{
    uint8_t value;

    __asm__ volatile (
        "inb %1, %0"
        : "=a"(value)
        : "Nd"(port)
    );

    return value;
}

/* Wait until the controller can receive another byte. */
static bool wait_input_clear(void)
{
    for (uint32_t i = 0; i < TIMEOUT; i++) {
        if (!(inb(PS2_STATUS_PORT) & PS2_STATUS_INPUT)) {
            return true;
        }
    }

    return false;
}

/* Wait until the controller has data available. */
static bool wait_output_full(void)
{
    for (uint32_t i = 0; i < TIMEOUT; i++) {
        if (inb(PS2_STATUS_PORT) & PS2_STATUS_OUTPUT) {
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

/* Send a command to the keyboard and wait for acknowledgement. */
static bool keyboard_send(uint8_t command)
{
    for (unsigned int attempt = 0; attempt < 3; attempt++) {

        if (!controller_write(command)) {
            return false;
        }

        if (!wait_output_full()) {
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

/* Stop keyboard scanning and configure the controller. */
bool keyboard_init(void)
{
    shift_pressed = false;
    caps_lock = false;
    caps_down = false;
    extended_code = false;
    pause_bytes = 0;

    /* Disable both PS/2 ports during configuration. */
    if (!controller_command(0xAD)) {
        return false;
    }

    if (!controller_command(0xA7)) {
        return false;
    }

    /* Discard stale data from the controller. */
    for (uint32_t i = 0; i < TIMEOUT; i++) {
        if (!(inb(PS2_STATUS_PORT) & PS2_STATUS_OUTPUT)) {
            break;
        }

        (void)inb(PS2_DATA_PORT);
    }

    /* Read the controller configuration byte. */
    if (!controller_command(0x20)) {
        return false;
    }

    if (!wait_output_full()) {
        return false;
    }

    uint8_t config = inb(PS2_DATA_PORT);

    /*
     * Disable keyboard and mouse interrupts.
     * Enable keyboard clock and scan-code translation.
     * Keep the auxiliary port disabled.
     */
    config &= (uint8_t)~0x13;
    config |= 0x60;

    if (!controller_command(0x60)) {
        return false;
    }

    if (!controller_write(config)) {
        return false;
    }

    /* Enable the first PS/2 port. */
    if (!controller_command(0xAE)) {
        return false;
    }

    /* Disable scanning while changing keyboard settings. */
    if (!keyboard_send(0xF5)) {
        return false;
    }

    /* Select scan-code set 2. Controller translates it to set 1. */
    if (!keyboard_send(0xF0)) {
        return false;
    }

    if (!keyboard_send(0x02)) {
        return false;
    }

    /* Enable keyboard scanning. */
    if (!keyboard_send(0xF4)) {
        return false;
    }

    return true;
}

/* US QWERTY scan-code set 1 keymap. */
static const char keymap[128] = {
    [0x02] = '1',
    [0x03] = '2',
    [0x04] = '3',
    [0x05] = '4',
    [0x06] = '5',
    [0x07] = '6',
    [0x08] = '7',
    [0x09] = '8',
    [0x0A] = '9',
    [0x0B] = '0',

    [0x0C] = '-',
    [0x0D] = '=',
    [0x0E] = '\b',
    [0x0F] = '\t',

    [0x10] = 'q',
    [0x11] = 'w',
    [0x12] = 'e',
    [0x13] = 'r',
    [0x14] = 't',
    [0x15] = 'y',
    [0x16] = 'u',
    [0x17] = 'i',
    [0x18] = 'o',
    [0x19] = 'p',

    [0x1A] = '[',
    [0x1B] = ']',
    [0x1C] = '\n',

    [0x1E] = 'a',
    [0x1F] = 's',
    [0x20] = 'd',
    [0x21] = 'f',
    [0x22] = 'g',
    [0x23] = 'h',
    [0x24] = 'j',
    [0x25] = 'k',
    [0x26] = 'l',

    [0x27] = ';',
    [0x28] = '\'',
    [0x29] = '`',

    [0x2B] = '\\',

    [0x2C] = 'z',
    [0x2D] = 'x',
    [0x2E] = 'c',
    [0x2F] = 'v',
    [0x30] = 'b',
    [0x31] = 'n',
    [0x32] = 'm',

    [0x33] = ',',
    [0x34] = '.',
    [0x35] = '/',

    [0x39] = ' '
};

/* Translate characters when Shift is pressed. */
static char shift_character(char c)
{
    if (c >= 'a' && c <= 'z') {
        return (char)(c - 'a' + 'A');
    }

    switch (c) {
        case '1': return '!';
        case '2': return '@';
        case '3': return '#';
        case '4': return '$';
        case '5': return '%';
        case '6': return '^';
        case '7': return '&';
        case '8': return '*';
        case '9': return '(';
        case '0': return ')';

        case '-': return '_';
        case '=': return '+';

        case '[': return '{';
        case ']': return '}';

        case ';': return ':';
        case '\'': return '"';
        case '`': return '~';
        case '\\': return '|';

        case ',': return '<';
        case '.': return '>';
        case '/': return '?';

        default:
            return c;
    }
}

/*
 * Poll one scan-code byte.
 * Returns true only when a printable/control character is available.
 */
bool keyboard_poll(char *character)
{
    if (character == NULL) {
        return false;
    }

    if (!(inb(PS2_STATUS_PORT) & PS2_STATUS_OUTPUT)) {
        return false;
    }

    uint8_t scancode = inb(PS2_DATA_PORT);

    /* Ignore the remaining bytes of the Pause key sequence. */
    if (pause_bytes > 0) {
        pause_bytes--;
        return false;
    }

    if (scancode == 0xE1) {
        extended_code = false;
        pause_bytes = 5;
        return false;
    }

    /* Extended keys use an E0 prefix. */
    if (scancode == 0xE0) {
        extended_code = true;
        return false;
    }

    if (extended_code) {
        extended_code = false;
        return false;
    }

    bool released = (scancode & 0x80) != 0;
    uint8_t key = scancode & 0x7F;

    /* Left and right Shift. */
    if (key == 0x2A || key == 0x36) {
        shift_pressed = !released;
        return false;
    }

    /* Caps Lock toggles only on the initial press. */
    if (key == 0x3A) {
        if (released) {
            caps_down = false;
        } else if (!caps_down) {
            caps_lock = !caps_lock;
            caps_down = true;
        }

        return false;
    }

    /* Ignore other key-release events. */
    if (released) {
        return false;
    }

    char c = keymap[key];

    if (c == '\0') {
        return false;
    }

    bool letter = c >= 'a' && c <= 'z';

    if (letter) {
        if (shift_pressed != caps_lock) {
            c = (char)(c - 'a' + 'A');
        }
    } else if (shift_pressed) {
        c = shift_character(c);
    }

    *character = c;
    return true;
}
