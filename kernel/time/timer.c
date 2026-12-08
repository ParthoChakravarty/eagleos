#include <eagleos/timer.h>
#include <eagleos/irq.h>
#include <eagleos/lapic.h>
#include <eagleos/pic.h>

#include <stdint.h>

#define PIT_COMMAND  0x43
#define PIT_CHANNEL0 0x40
#define PIT_INPUT_HZ 1193182U

static volatile uint64_t ticks;
static bool apic_timer_active;

static inline void outb(uint16_t port, uint8_t value)
{
    __asm__ volatile ("outb %0, %1" : : "a"(value), "Nd"(port) : "memory");
}

bool timer_init(bool use_apic)
{
    ticks = 0;
    apic_timer_active = false;

    if (use_apic && lapic_is_initialized()) {
        if (lapic_timer_init((uint8_t)IRQ_TIMER_VECTOR, (uint32_t)TIMER_HZ)) {
            apic_timer_active = true;
            return true;
        }
        return false;
    }

    uint16_t divisor = (uint16_t)(PIT_INPUT_HZ / TIMER_HZ);

    /* Channel 0, low byte/high byte, rate generator, binary mode. */
    outb(PIT_COMMAND, 0x36);
    outb(PIT_CHANNEL0, (uint8_t)(divisor & 0xFF));
    outb(PIT_CHANNEL0, (uint8_t)(divisor >> 8));

    pic_unmask(0);
    return true;
}

bool timer_using_apic(void)
{
    return apic_timer_active;
}

void timer_tick(void)
{
    ticks++;
}

uint64_t timer_get_ticks(void)
{
    return ticks;
}

uint64_t timer_get_seconds(void)
{
    return ticks / TIMER_HZ;
}
