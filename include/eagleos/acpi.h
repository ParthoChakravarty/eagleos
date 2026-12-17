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
uint64_t acpi_get_rsdp_phys(void);
const struct acpi_apic_info *acpi_get_apic_info(void);
void acpi_resolve_isa_irq(
    uint8_t isa_irq,
    uint32_t *gsi_out,
    bool *active_low_out,
    bool *level_triggered_out
);

#define ACPI_MAX_I2C_HINTS 8U

struct acpi_i2c_hint {
    uint8_t bus_hint;     /* 0..3 for I2C0..I2C3, 0xFF if unknown */
    uint8_t addr;         /* 7-bit I2C slave address */
    uint16_t hid_desc_reg;/* 0xFFFF if unknown */
    uint32_t irq_gsi;     /* 0 if unknown, else IOAPIC GSI (e.g. 51) */
    bool irq_active_low;
    bool irq_level_trig;
    char device_id[12];   /* e.g. "DELL081A" or "PNP0C50" */
};

size_t acpi_get_i2c_hid_hints(struct acpi_i2c_hint *out, size_t max_entries);
bool acpi_has_poweroff(void);
bool acpi_poweroff(void);

struct acpi_power_info {
    uint8_t  pm_profile;      /* FADT Preferred_PM_Profile (1=Desktop, 2=Mobile) */
    uint32_t fadt_flags;
    bool     fadt_present;
    bool     s5_poweroff;
    bool     ecdt_present;
    bool     ec_present;      /* ECDT or PNP0C09 in AML */
    bool     battery_present; /* PNP0C0A Control Method Battery in AML */
    bool     ac_adapter_present; /* ACPI0003 AC Adapter in AML */
    bool     lid_present;     /* PNP0C0D Lid Switch in AML */
    bool     ac_online;       /* Conservative true until AML _PSR/_BST evaluator */
    int32_t  battery_pct;     /* -1 when unknown (pending uACPI AML eval) */
    uint16_t ec_cmd_port;
    uint16_t ec_data_port;
    bool     aml_ready;
    bool     lid_open;
    bool     battery_charging;
    bool     battery_discharging;
    bool     battery_critical;
    uint32_t battery_rem_mwh;
    uint32_t battery_full_mwh;
    uint32_t battery_rate_mw;
    uint32_t battery_voltage_mv;
};

void acpi_get_power_info(struct acpi_power_info *out);
const char *acpi_pm_profile_name(uint8_t profile);

#endif
