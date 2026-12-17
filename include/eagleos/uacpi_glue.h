#ifndef EAGLEOS_UACPI_GLUE_H
#define EAGLEOS_UACPI_GLUE_H

#include <eagleos/acpi.h>
#include <stdbool.h>

bool uacpi_subsystem_init(bool verbose);
bool uacpi_subsystem_is_ready(void);

/* Implemented in kernel/drivers/uacpi_power.c */
void uacpi_power_early_ec_init(bool verbose);
void uacpi_power_post_ns_init(bool verbose);
void uacpi_power_populate(struct acpi_power_info *info);

#endif
