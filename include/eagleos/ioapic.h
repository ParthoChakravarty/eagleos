#ifndef EAGLEOS_IOAPIC_H
#define EAGLEOS_IOAPIC_H

#include <eagleos/acpi.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

bool ioapic_init(const struct acpi_apic_info *info);
bool ioapic_is_initialized(void);
size_t ioapic_get_count(void);
bool ioapic_get_details(
    size_t index,
    uint8_t *id_out,
    uint64_t *phys_out,
    uint32_t *gsi_base_out,
    uint32_t *pin_count_out
);
bool ioapic_route_isa_irq(uint8_t isa_irq, uint8_t vector, uint8_t dest_lapic_id);
bool ioapic_route_gsi(uint32_t gsi, uint8_t vector, uint8_t dest_lapic_id,
                      bool active_low, bool level_triggered, bool initially_masked);
bool ioapic_set_gsi_mask(uint32_t gsi, bool masked);

#endif
