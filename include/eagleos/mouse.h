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

/* Handle PS/2 mouse IRQ12 (drains shared i8042 safely). */
void mouse_handle_irq(void);

/* Internal feed called by shared i8042 drainer when PS2_STATUS_AUX is set. */
bool mouse_feed_byte(uint8_t byte);

/* Event ring consumers for /dev/input/mouse0. */
bool mouse_has_events(void);
size_t mouse_read_events(struct eagleos_mouse_event *out, size_t max_events);

#endif
