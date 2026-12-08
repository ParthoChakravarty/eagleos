#ifndef EAGLEOS_CONSOLE_H
#define EAGLEOS_CONSOLE_H

#include <stdbool.h>

bool console_init(void);
void console_force_unlock(void);

void console_putc(char c);
void console_write(const char *text);
void console_clear(void);

#endif
