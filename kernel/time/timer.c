#include <eagleos/timer.h>
#include <eagleos/pic.h>
#include <stdint.h>

#define PIT_COMMAND 0x43
#define PIT_CHANNEL0 0x40
#define PIT_INPUT_HZ 1193182U

static volatile uint64_t ticks;

static inline void outb(uint16_t port, uint8_t value)
{
    __asm__ volatile ("outb %0, %1" : : "a"(value), "Nd"(port) : "memory");
}

void timer_init(void)
{
    ticks = 0;

    uint16_t divisor = (uint16_t)(PIT_INPUT_HZ / TIMER_HZ);

    /* Channel 0, low byte/high byte, rate generator, binary mode. */
    outb(PIT_COMMAND, 0x36);
    outb(PIT_CHANNEL0, (uint8_t)(divisor & 0xFF));
    outb(PIT_CHANNEL0, (uint8_t)(divisor >> 8));

    pic_unmask(0);
    __asm__ volatile ("sti" ::: "memory");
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
