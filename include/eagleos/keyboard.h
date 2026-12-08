#ifndef EAGLEOS_KEYBOARD_H
#define EAGLEOS_KEYBOARD_H

#include <stdbool.h>

/* Initialize the PS/2 keyboard. */
bool keyboard_init(void);

/* Poll for a character. Returns true when a character is available. */
bool keyboard_poll(char *character);

#endif
