#include <eagleos/keyboard.h>
#include <eagleos/mouse.h>
#include <eagleos/ioapic.h>
#include <eagleos/irq.h>
#include <eagleos/lapic.h>
#include <eagleos/pic.h>
#include <eagleos/console.h>
#include <eagleos/sched.h>
#include <eagleos/spinlock.h>
#include <eagleos/timer.h>

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define PS2_DATA_PORT        0x60
#define PS2_STATUS_PORT      0x64
#define PS2_COMMAND_PORT     0x64

#define PS2_STATUS_OUTPUT    0x01
#define PS2_STATUS_INPUT     0x02
#define PS2_STATUS_AUX       0x20

#define PS2_ACK              0xFA
#define PS2_RESEND           0xFE

#define TIMEOUT              100000U
#define KEYBOARD_BUFFER_SIZE 128U
#define RAW_EVENT_BUF_SIZE   128U

static spinlock_t ps2_lock = SPINLOCK_INIT;
static bool shift_pressed = false;
static bool ctrl_pressed = false;
static bool alt_pressed = false;
static bool caps_lock = false;
static bool caps_down = false;
static bool extended_code = false;
static uint8_t pause_bytes = 0;

static volatile char rx_buffer[KEYBOARD_BUFFER_SIZE];
static volatile uint8_t rx_head = 0;
static volatile uint8_t rx_tail = 0;

static struct eagleos_key_event raw_buffer[RAW_EVENT_BUF_SIZE];
static volatile uint8_t raw_head = 0;
static volatile uint8_t raw_tail = 0;

static inline void outb(uint16_t port, uint8_t value)
{
    __asm__ volatile ("outb %0, %1" : : "a"(value), "Nd"(port) : "memory");
}

static inline uint8_t inb(uint16_t port)
{
    uint8_t value;
    __asm__ volatile ("inb %1, %0" : "=a"(value) : "Nd"(port) : "memory");
    return value;
}

static bool wait_input_clear(void)
{
    for (uint32_t i = 0; i < TIMEOUT; i++) {
        if (!(inb(PS2_STATUS_PORT) & PS2_STATUS_INPUT)) {
            return true;
        }
    }
    return false;
}

static bool wait_output_full(void)
{
    for (uint32_t i = 0; i < TIMEOUT; i++) {
        if (inb(PS2_STATUS_PORT) & PS2_STATUS_OUTPUT) {
            return true;
        }
    }
    return false;
}

static void flush_output_buffer(void)
{
    for (uint32_t i = 0; i < TIMEOUT; i++) {
        if (!(inb(PS2_STATUS_PORT) & PS2_STATUS_OUTPUT)) {
            break;
        }
        (void)inb(PS2_DATA_PORT);
    }
}

static bool controller_command(uint8_t command)
{
    if (!wait_input_clear()) { return false; }
    outb(PS2_COMMAND_PORT, command);
    return true;
}

static bool controller_write(uint8_t value)
{
    if (!wait_input_clear()) { return false; }
    outb(PS2_DATA_PORT, value);
    return true;
}

static bool keyboard_send(uint8_t command)
{
    for (unsigned int attempt = 0; attempt < 3; attempt++) {
        if (!controller_write(command) || !wait_output_full()) {
            return false;
        }
        uint8_t response = inb(PS2_DATA_PORT);
        if (response == PS2_ACK) { return true; }
        if (response != PS2_RESEND) { return false; }
    }
    return false;
}

static const char keymap[128] = {
    [0x01] = 0x1B,
    [0x02] = '1', [0x03] = '2', [0x04] = '3', [0x05] = '4', [0x06] = '5',
    [0x07] = '6', [0x08] = '7', [0x09] = '8', [0x0A] = '9', [0x0B] = '0',
    [0x0C] = '-', [0x0D] = '=', [0x0E] = '\b', [0x0F] = '\t',
    [0x10] = 'q', [0x11] = 'w', [0x12] = 'e', [0x13] = 'r', [0x14] = 't',
    [0x15] = 'y', [0x16] = 'u', [0x17] = 'i', [0x18] = 'o', [0x19] = 'p',
    [0x1A] = '[', [0x1B] = ']', [0x1C] = '\n',
    [0x1E] = 'a', [0x1F] = 's', [0x20] = 'd', [0x21] = 'f', [0x22] = 'g',
    [0x23] = 'h', [0x24] = 'j', [0x25] = 'k', [0x26] = 'l',
    [0x27] = ';', [0x28] = '\'', [0x29] = '`', [0x2B] = '\\',
    [0x2C] = 'z', [0x2D] = 'x', [0x2E] = 'c', [0x2F] = 'v', [0x30] = 'b',
    [0x31] = 'n', [0x32] = 'm', [0x33] = ',', [0x34] = '.', [0x35] = '/',
    [0x39] = ' '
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

static uint8_t current_modifiers(void)
{
    uint8_t m = 0U;
    if (shift_pressed) { m |= EAGLEOS_MOD_SHIFT; }
    if (ctrl_pressed)  { m |= EAGLEOS_MOD_CTRL; }
    if (alt_pressed)   { m |= EAGLEOS_MOD_ALT; }
    if (caps_lock)     { m |= EAGLEOS_MOD_CAPS; }
    return m;
}

static void raw_push(uint16_t scancode, bool pressed, uint32_t codepoint)
{
    uint8_t next = (uint8_t)((raw_head + 1U) % RAW_EVENT_BUF_SIZE);
    if (next == raw_tail) {
        /* Drop oldest event if ring overflows so newest input stays responsive. */
        raw_tail = (uint8_t)((raw_tail + 1U) % RAW_EVENT_BUF_SIZE);
    }
    struct eagleos_key_event *ev = &raw_buffer[raw_head];
    ev->scancode = scancode;
    ev->state = pressed ? EAGLEOS_KEY_STATE_PRESS : EAGLEOS_KEY_STATE_RELEASE;
    ev->modifiers = current_modifiers();
    ev->codepoint = codepoint;
    ev->timestamp_ms = timer_get_ticks() * (1000ULL / TIMER_HZ);
    raw_head = next;
}

static void buffer_push(char c)
{
    uint8_t next = (uint8_t)((rx_head + 1U) % KEYBOARD_BUFFER_SIZE);
    if (next != rx_tail) {
        rx_buffer[rx_head] = c;
        rx_head = next;
    }
}

static void buffer_push_str(const char *s)
{
    while (*s != '\0') {
        buffer_push(*s++);
    }
}

static bool buffer_pop(char *character)
{
    if (rx_head == rx_tail) { return false; }
    *character = rx_buffer[rx_tail];
    rx_tail = (uint8_t)((rx_tail + 1U) % KEYBOARD_BUFFER_SIZE);
    return true;
}

static bool process_scancode(uint8_t scancode)
{
    if (pause_bytes > 0) { pause_bytes--; return false; }
    if (scancode == 0xE1) { extended_code = false; pause_bytes = 5; return false; }
    if (scancode == 0xE0) { extended_code = true; return false; }

    bool released = (scancode & 0x80U) != 0;
    uint8_t key = scancode & 0x7FU;
    bool gfx = console_is_graphics_mode();

    if (extended_code) {
        extended_code = false;
        if (key == 0x1D) { ctrl_pressed = !released; }
        else if (key == 0x38) { alt_pressed = !released; }

        uint32_t cp = 0U;
        if (key == 0x1C) { cp = '\n'; }
        else if (key == 0x35) { cp = '/'; }
        raw_push((uint16_t)(0x100U | key), !released, cp);

        if (released || gfx) { return true; }
        switch (key) {
            case 0x1C: buffer_push('\n'); return true;
            case 0x35: buffer_push('/'); return true;
            case 0x48: buffer_push_str("\x1b[A"); return true;
            case 0x50: buffer_push_str("\x1b[B"); return true;
            case 0x4D: buffer_push_str("\x1b[C"); return true;
            case 0x4B: buffer_push_str("\x1b[D"); return true;
            case 0x47: buffer_push_str("\x1b[H"); return true;
            case 0x4F: buffer_push_str("\x1b[F"); return true;
            case 0x53: buffer_push_str("\x1b[3~"); return true;
            default: return true;
        }
    }

    if (key == 0x2A || key == 0x36) { shift_pressed = !released; }
    else if (key == 0x1D) { ctrl_pressed = !released; }
    else if (key == 0x38) { alt_pressed = !released; }
    else if (key == 0x3A) {
        if (released) { caps_down = false; }
        else if (!caps_down) { caps_lock = !caps_lock; caps_down = true; }
    }

    char c = keymap[key];
    char cooked = c;
    if (c != '\0') {
        if (ctrl_pressed && c >= 'a' && c <= 'z') {
            cooked = (char)(c - 'a' + 1);
        } else {
            bool letter = (c >= 'a' && c <= 'z');
            if (letter) {
                if (shift_pressed != caps_lock) { cooked = (char)(c - 'a' + 'A'); }
            } else if (shift_pressed) {
                cooked = shift_character(c);
            }
        }
    }

    raw_push((uint16_t)key, !released, (uint32_t)(uint8_t)cooked);

    if (released || c == '\0') { return true; }

    /* Always honor Ctrl+C SIGINT emergency escape even in graphics mode. */
    if (ctrl_pressed && c >= 'a' && c <= 'z') {
        char ctrl = (char)(c - 'a' + 1);
        if (console_handle_sig_char(ctrl)) {
            return true;
        }
        if (!gfx) { buffer_push(ctrl); }
        return true;
    }

    if (!gfx) {
        buffer_push(cooked);
    }
    return true;
}

static bool drain_controller_locked(void)
{
    bool got_any = false;
    for (unsigned int i = 0; i < 64; i++) {
        uint8_t status = inb(PS2_STATUS_PORT);
        if (!(status & PS2_STATUS_OUTPUT)) { break; }
        uint8_t data = inb(PS2_DATA_PORT);
        if (status & PS2_STATUS_AUX) {
            if (mouse_feed_byte(data)) { got_any = true; }
        } else {
            if (process_scancode(data)) { got_any = true; }
        }
    }
    return got_any;
}

bool ps2_drain_shared(void)
{
    uint64_t flags = spinlock_irq_save(&ps2_lock);
    bool got_any = drain_controller_locked();
    spinlock_irq_restore(&ps2_lock, flags);
    if (got_any) { sched_wake_console(); }
    return got_any;
}

bool keyboard_init(void)
{
    spinlock_init(&ps2_lock);
    shift_pressed = false;
    ctrl_pressed = false;
    alt_pressed = false;
    caps_lock = false;
    caps_down = false;
    extended_code = false;
    pause_bytes = 0;
    rx_head = 0;
    rx_tail = 0;
    raw_head = 0;
    raw_tail = 0;

    if (!controller_command(0xAD) || !controller_command(0xA7)) { return false; }
    flush_output_buffer();
    if (!controller_command(0x20) || !wait_output_full()) { return false; }

    uint8_t config = inb(PS2_DATA_PORT);
    config &= (uint8_t)~0x9A;
    config |= 0x61;

    if (!controller_command(0x60) || !controller_write(config) || !controller_command(0xAE)) {
        return false;
    }
    if (!keyboard_send(0xF5)) { return false; }
    if (keyboard_send(0xF0)) { (void)keyboard_send(0x02); }
    if (!keyboard_send(0xF4)) { return false; }

    flush_output_buffer();

    if (irq_is_apic_mode()) {
        (void)ioapic_route_isa_irq(1U, (uint8_t)IRQ_KBD_VECTOR, lapic_get_id());
    } else {
        pic_unmask(1);
    }
    return true;
}


void keyboard_inject_scancode(uint16_t scancode, bool pressed)
{
    uint8_t key = (uint8_t)(scancode & 0x7FU);
    if (key == 0U) { return; }
    bool is_ext = (scancode & 0x100U) != 0U;
    uint8_t byte = (uint8_t)(key | (pressed ? 0x00U : 0x80U));

    uint64_t flags = spinlock_irq_save(&ps2_lock);
    bool got = false;
    if (is_ext) {
        (void)process_scancode(0xE0U);
        got = process_scancode(byte);
    } else {
        extended_code = false;
        got = process_scancode(byte);
    }
    spinlock_irq_restore(&ps2_lock, flags);
    if (got) { sched_wake_console(); }
}

void keyboard_handle_irq(void)
{
    (void)ps2_drain_shared();
}

bool keyboard_poll(char *character)
{
    if (character == NULL) { return false; }
    uint64_t flags = spinlock_irq_save(&ps2_lock);
    if (rx_head == rx_tail) { (void)drain_controller_locked(); }
    bool available = buffer_pop(character);
    spinlock_irq_restore(&ps2_lock, flags);
    return available;
}

bool keyboard_has_data(void)
{
    uint64_t flags = spinlock_irq_save(&ps2_lock);
    if (rx_head == rx_tail) { (void)drain_controller_locked(); }
    bool avail = (rx_head != rx_tail);
    spinlock_irq_restore(&ps2_lock, flags);
    return avail;
}

bool keyboard_has_raw_events(void)
{
    uint64_t flags = spinlock_irq_save(&ps2_lock);
    if (raw_head == raw_tail) { (void)drain_controller_locked(); }
    bool avail = (raw_head != raw_tail);
    spinlock_irq_restore(&ps2_lock, flags);
    return avail;
}

size_t keyboard_read_raw_events(struct eagleos_key_event *out, size_t max_events)
{
    if (out == NULL || max_events == 0U) { return 0U; }
    uint64_t flags = spinlock_irq_save(&ps2_lock);
    if (raw_head == raw_tail) { (void)drain_controller_locked(); }
    size_t count = 0U;
    while (count < max_events && raw_head != raw_tail) {
        out[count++] = raw_buffer[raw_tail];
        raw_tail = (uint8_t)((raw_tail + 1U) % RAW_EVENT_BUF_SIZE);
    }
    spinlock_irq_restore(&ps2_lock, flags);
    return count;
}
