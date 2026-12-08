#ifndef EAGLEOS_SERIAL_H
#define EAGLEOS_SERIAL_H

#include <stdbool.h>

void serial_init(void);
bool serial_is_present(void);
void serial_enable_irq(void);
void serial_handle_irq(void);
void serial_putc(char c);
void serial_write(const char *text);
void serial_force_unlock(void);
bool serial_try_getc(char *character);
bool serial_has_data(void);

#endif
