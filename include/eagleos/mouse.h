#ifndef EAGLEOS_MOUSE_H
#define EAGLEOS_MOUSE_H

#include <eagleos/syscall.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Initialize PS/2 auxiliary mouse (IRQ12) with optional IntelliMouse scroll wheel. */
bool mouse_init(void);
bool mouse_is_available(void);
bool mouse_has_scroll_wheel(void);

/* Suppress legacy PS/2 IRQ12 packets once native I2C-HID touchpad is active. */
void mouse_set_ps2_suppressed(bool suppressed);
bool mouse_is_ps2_suppressed(void);

/* Push a decoded pointer/scroll event from any input driver (PS/2 or I2C-HID). */
void mouse_push_event(int16_t dx, int16_t dy, int8_t dz, uint8_t buttons);

/* Handle PS/2 mouse IRQ12 (drains shared i8042 safely). */
void mouse_handle_irq(void);

/* Internal feed called by shared i8042 drainer when PS2_STATUS_AUX is set. */
bool mouse_feed_byte(uint8_t byte);

/* Event ring consumers for /dev/input/mouse0. */
bool mouse_has_events(void);
size_t mouse_read_events(struct eagleos_mouse_event *out, size_t max_events);

#endif
