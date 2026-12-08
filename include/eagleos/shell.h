#ifndef EAGLEOS_SHELL_H
#define EAGLEOS_SHELL_H

#include <stdbool.h>
#include <stdint.h>

int64_t kernel_sysctl(uint32_t cmd);

__attribute__((noreturn))
void shell_run(bool keyboard_available);

#endif
