#ifndef EAGLEOS_KEYBOARD_H
#define EAGLEOS_KEYBOARD_H

#include <stdbool.h>

/* Initialize the PS/2 keyboard and enable IRQ1. */
bool keyboard_init(void);

/* Handle PS/2 keyboard IRQ1. */
void keyboard_handle_irq(void);

/* Poll for a character. Returns true when a character is available. */
bool keyboard_poll(char *character);
bool keyboard_has_data(void);

#endif
