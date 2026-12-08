/*
 * EagleOS v0.11.0 PS/2 Auxiliary Mouse Driver (IRQ12 + IntelliMouse Wheel)
 */
#include <eagleos/mouse.h>
#include <eagleos/keyboard.h>
#include <eagleos/ioapic.h>
#include <eagleos/irq.h>
#include <eagleos/lapic.h>
#include <eagleos/pic.h>
#include <eagleos/sched.h>
#include <eagleos/spinlock.h>
#include <eagleos/timer.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PS2_DATA_PORT     0x60U
#define PS2_STATUS_PORT   0x64U
#define PS2_COMMAND_PORT  0x64U

#define PS2_STATUS_OUTPUT 0x01U
#define PS2_STATUS_INPUT  0x02U
#define PS2_ACK           0xFAU
#define PS2_TIMEOUT       100000U

#define MOUSE_EVENT_CAP   128U

static spinlock_t mouse_lock = SPINLOCK_INIT;
static bool mouse_ready = false;
static bool has_wheel = false;
static bool ps2_suppressed = false;

static uint8_t pkt_bytes[4];
static uint8_t pkt_idx = 0U;

static struct eagleos_mouse_event event_ring[MOUSE_EVENT_CAP];
static volatile uint8_t ev_head = 0U;
static volatile uint8_t ev_tail = 0U;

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
    for (uint32_t i = 0; i < PS2_TIMEOUT; i++) {
        if ((inb(PS2_STATUS_PORT) & PS2_STATUS_INPUT) == 0U) { return true; }
        __asm__ volatile ("pause");
    }
    return false;
}

static bool wait_output_full(void)
{
    for (uint32_t i = 0; i < PS2_TIMEOUT; i++) {
        if ((inb(PS2_STATUS_PORT) & PS2_STATUS_OUTPUT) != 0U) { return true; }
        __asm__ volatile ("pause");
    }
    return false;
}

static bool aux_cmd(uint8_t cmd)
{
    if (!wait_input_clear()) { return false; }
    outb(PS2_COMMAND_PORT, 0xD4U);
    if (!wait_input_clear()) { return false; }
    outb(PS2_DATA_PORT, cmd);
    if (!wait_output_full()) { return false; }
    return inb(PS2_DATA_PORT) == PS2_ACK;
}

static bool aux_set_rate(uint8_t rate)
{
    return aux_cmd(0xF3U) && aux_cmd(rate);
}

void mouse_set_ps2_suppressed(bool suppressed)
{
    __atomic_store_n(&ps2_suppressed, suppressed, __ATOMIC_RELEASE);
}

bool mouse_is_ps2_suppressed(void)
{
    return __atomic_load_n(&ps2_suppressed, __ATOMIC_ACQUIRE);
}

void mouse_push_event(int16_t dx, int16_t dy, int8_t dz, uint8_t buttons)
{
    uint64_t flags = spinlock_irq_save(&mouse_lock);
    uint8_t next = (uint8_t)((ev_head + 1U) % MOUSE_EVENT_CAP);
    if (next == ev_tail) {
        ev_tail = (uint8_t)((ev_tail + 1U) % MOUSE_EVENT_CAP);
    }
    struct eagleos_mouse_event *ev = &event_ring[ev_head];
    ev->dx = dx;
    ev->dy = dy;
    ev->dz = dz;
    ev->buttons = buttons;
    ev->reserved = 0U;
    ev->timestamp_ms = timer_get_ticks() * (1000ULL / TIMER_HZ);
    ev_head = next;
    mouse_ready = true;
    spinlock_irq_restore(&mouse_lock, flags);
    sched_wake_console();
}

bool mouse_feed_byte(uint8_t byte)
{
    if (!mouse_ready) { return false; }

    /* Byte 0 must have always-1 bit (bit 3) set; discard misaligned bytes to resync. */
    if (pkt_idx == 0U && (byte & 0x08U) == 0U) {
        return false;
    }

    pkt_bytes[pkt_idx++] = byte;
    uint8_t expected = has_wheel ? 4U : 3U;
    if (pkt_idx < expected) {
        return false;
    }
    pkt_idx = 0U;

    uint8_t b0 = pkt_bytes[0];
    uint8_t b1 = pkt_bytes[1];
    uint8_t b2 = pkt_bytes[2];

    /* Discard overflow packets. */
    if ((b0 & 0xC0U) != 0U) {
        return false;
    }

    int16_t dx = (int16_t)((b0 & 0x10U) ? (uint16_t)(b1 | 0xFF00U) : (uint16_t)b1);
    int16_t raw_dy = (int16_t)((b0 & 0x20U) ? (uint16_t)(b2 | 0xFF00U) : (uint16_t)b2);
    int16_t dy = (int16_t)(-raw_dy); /* Invert PS/2 upward Y to screen downward Y */

    int8_t dz = 0;
    if (has_wheel) {
        int8_t z4 = (int8_t)(pkt_bytes[3] & 0x0FU);
        if ((z4 & 0x08) != 0) { z4 = (int8_t)(z4 | ~0x0F); }
        dz = (int8_t)(-z4); /* +1 scroll up, -1 scroll down */
    }

    uint8_t buttons = (uint8_t)(b0 & 0x07U);

    if (__atomic_load_n(&ps2_suppressed, __ATOMIC_ACQUIRE)) {
        return false;
    }
    mouse_push_event(dx, dy, dz, buttons);
    return true;
}

bool mouse_init(void)
{
    spinlock_init(&mouse_lock);
    mouse_ready = false;
    has_wheel = false;
    pkt_idx = 0U;
    ev_head = 0U;
    ev_tail = 0U;

    /* Enable auxiliary PS/2 device port (0xA8). */
    if (!wait_input_clear()) { return false; }
    outb(PS2_COMMAND_PORT, 0xA8U);

    /* Read controller configuration byte (0x20), enable IRQ12 (bit 1) & aux clock (clear bit 5). */
    if (!wait_input_clear()) { return false; }
    outb(PS2_COMMAND_PORT, 0x20U);
    if (!wait_output_full()) { return false; }
    uint8_t cfg = inb(PS2_DATA_PORT);
    cfg |= 0x02U;
    cfg &= (uint8_t)~0x20U;

    if (!wait_input_clear()) { return false; }
    outb(PS2_COMMAND_PORT, 0x60U);
    if (!wait_input_clear()) { return false; }
    outb(PS2_DATA_PORT, cfg);

    /* Set mouse defaults (0xF6). */
    if (!aux_cmd(0xF6U)) {
        return false;
    }

    /* Probe IntelliMouse scroll-wheel extension (sample rates 200, 100, 80 -> Get ID == 3). */
    if (aux_set_rate(200U) && aux_set_rate(100U) && aux_set_rate(80U) && aux_cmd(0xF2U)) {
        if (wait_output_full()) {
            uint8_t id = inb(PS2_DATA_PORT);
            if (id == 3U || id == 4U) {
                has_wheel = true;
            }
        }
    }

    /* Set comfortable 100 reports/sec rate and enable streaming (0xF4). */
    (void)aux_set_rate(100U);
    if (!aux_cmd(0xF4U)) {
        return false;
    }

    mouse_ready = true;

    if (irq_is_apic_mode()) {
        (void)ioapic_route_isa_irq(12U, (uint8_t)IRQ_MOUSE_VECTOR, lapic_get_id());
    } else {
        pic_unmask(12);
    }
    return true;
}

bool mouse_is_available(void) { return mouse_ready; }
bool mouse_has_scroll_wheel(void) { return has_wheel; }

void mouse_handle_irq(void)
{
    (void)ps2_drain_shared();
}

bool mouse_has_events(void)
{
    if (!mouse_ready) { return false; }
    uint64_t flags = spinlock_irq_save(&mouse_lock);
    bool avail = (ev_head != ev_tail);
    spinlock_irq_restore(&mouse_lock, flags);
    if (!avail) {
        (void)ps2_drain_shared();
        flags = spinlock_irq_save(&mouse_lock);
        avail = (ev_head != ev_tail);
        spinlock_irq_restore(&mouse_lock, flags);
    }
    return avail;
}

size_t mouse_read_events(struct eagleos_mouse_event *out, size_t max_events)
{
    if (!mouse_ready || out == NULL || max_events == 0U) { return 0U; }
    uint64_t flags = spinlock_irq_save(&mouse_lock);
    size_t count = 0U;
    while (count < max_events && ev_head != ev_tail) {
        out[count++] = event_ring[ev_tail];
        ev_tail = (uint8_t)((ev_tail + 1U) % MOUSE_EVENT_CAP);
    }
    spinlock_irq_restore(&mouse_lock, flags);
    return count;
}
