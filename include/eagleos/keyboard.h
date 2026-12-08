#ifndef EAGLEOS_KEYBOARD_H
#define EAGLEOS_KEYBOARD_H

#include <eagleos/syscall.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Initialize the PS/2 keyboard and enable IRQ1. */
bool keyboard_init(void);

/* Handle PS/2 keyboard IRQ1. */
void keyboard_handle_irq(void);

/* Inject a Set-1 key event (0x01..0x7F, or 0x100|key for E0 extended) from USB HID. */
void keyboard_inject_scancode(uint16_t scancode, bool pressed);

/* Shared i8042 drain (routes AUX bytes to mouse, KBD bytes to keyboard). */
bool ps2_drain_shared(void);

/* Poll for a TTY character. Returns true when a character is available. */
bool keyboard_poll(char *character);
bool keyboard_has_data(void);

/* Raw key event ring consumers for /dev/input/kbd0. */
bool keyboard_has_raw_events(void);
size_t keyboard_read_raw_events(struct eagleos_key_event *out, size_t max_events);

#endif
