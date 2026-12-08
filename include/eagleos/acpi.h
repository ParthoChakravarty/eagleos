#ifndef EAGLEOS_ACPI_H
#define EAGLEOS_ACPI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ACPI_MAX_IOAPICS   8U
#define ACPI_MAX_OVERRIDES 16U

struct acpi_ioapic_info {
    uint8_t id;
    uint64_t address;
    uint32_t gsi_base;
};

struct acpi_iso_info {
    uint8_t bus;
    uint8_t source_irq;
    uint32_t gsi;
    uint16_t flags;
};

struct acpi_apic_info {
    uint64_t lapic_address;
    bool has_legacy_pic;
    uint32_t cpu_count;
    size_t ioapic_count;
    struct acpi_ioapic_info ioapics[ACPI_MAX_IOAPICS];
    size_t override_count;
    struct acpi_iso_info overrides[ACPI_MAX_OVERRIDES];
};

bool acpi_init(const void *rsdp_address, uint64_t hhdm_offset);
bool acpi_is_initialized(void);
const struct acpi_apic_info *acpi_get_apic_info(void);
void acpi_resolve_isa_irq(
    uint8_t isa_irq,
    uint32_t *gsi_out,
    bool *active_low_out,
    bool *level_triggered_out
);

bool acpi_has_poweroff(void);
bool acpi_poweroff(void);

#endif
