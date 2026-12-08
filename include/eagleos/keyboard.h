#ifndef EAGLEOS_KEYBOARD_H
#define EAGLEOS_KEYBOARD_H

#include <stdbool.h>

/* Initialize the PS/2 keyboard. */
bool keyboard_init(void);

/* IRQ1 entry: read one scan code and queue it for the shell. */
void keyboard_irq_handler(void);

/* Poll for a translated character. Returns true when one is available. */
bool keyboard_poll(char *character);

#endif
