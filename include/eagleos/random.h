#ifndef EAGLEOS_RANDOM_H
#define EAGLEOS_RANDOM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

void random_init(void);
bool random_is_initialized(void);
bool random_has_hw_rdrand(void);
void random_add_entropy(const void *data, size_t len);
void random_bytes(void *out, size_t len);

#endif
