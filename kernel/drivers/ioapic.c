#include <eagleos/ioapic.h>
#include <eagleos/vmm.h>

#include <stddef.h>
#include <stdint.h>

#define IOAPIC_REG_VER    0x01U
#define IOAPIC_REG_REDIR  0x10U

#define IOAPIC_ACTIVE_LOW (1U << 13)
#define IOAPIC_LEVEL_TRIG (1U << 15)
#define IOAPIC_MASKED     (1U << 16)

struct ioapic_device {
    uint8_t id;
    uint64_t phys_base;
    volatile uint32_t *mmio;
    uint32_t gsi_base;
    uint32_t pin_count;
};

static struct ioapic_device ioapics[ACPI_MAX_IOAPICS];
static size_t ioapic_count;
static bool ioapic_ready;

static uint32_t ioapic_read(volatile uint32_t *mmio, uint8_t reg)
{
    mmio[0] = (uint32_t)reg;
    return mmio[4];
}

static void ioapic_write(volatile uint32_t *mmio, uint8_t reg, uint32_t value)
{
    mmio[0] = (uint32_t)reg;
    mmio[4] = value;
}

bool ioapic_init(const struct acpi_apic_info *info)
{
    ioapic_ready = false;
    ioapic_count = 0;

    if (info == NULL || info->ioapic_count == 0 || !vmm_is_initialized()) {
        return false;
    }

    for (size_t i = 0; i < info->ioapic_count && i < ACPI_MAX_IOAPICS; i++) {
        uint64_t phys = info->ioapics[i].address;
        if (phys == 0) {
            continue;
        }

        volatile uint32_t *mmio = (volatile uint32_t *)vmm_map_mmio(phys, 4096U);
        if (mmio == NULL) {
            continue;
        }

        uint32_t ver = ioapic_read(mmio, IOAPIC_REG_VER);
        uint32_t pins = ((ver >> 16) & 0xFFU) + 1U;
        if (pins > 120U) { pins = 120U; }

        /* Mask every redirection entry until explicitly routed. */
        for (uint32_t pin = 0; pin < pins; pin++) {
            uint8_t reg_low = (uint8_t)(IOAPIC_REG_REDIR + pin * 2U);
            uint8_t reg_high = (uint8_t)(reg_low + 1U);
            ioapic_write(mmio, reg_low, IOAPIC_MASKED);
            ioapic_write(mmio, reg_high, 0);
        }

        struct ioapic_device *dev = &ioapics[ioapic_count++];
        dev->id = info->ioapics[i].id;
        dev->phys_base = phys;
        dev->mmio = mmio;
        dev->gsi_base = info->ioapics[i].gsi_base;
        dev->pin_count = pins;
    }

    ioapic_ready = (ioapic_count > 0);
    return ioapic_ready;
}

bool ioapic_is_initialized(void)
{
    return ioapic_ready;
}

size_t ioapic_get_count(void)
{
    return ioapic_count;
}

bool ioapic_get_details(
    size_t index,
    uint8_t *id_out,
    uint64_t *phys_out,
    uint32_t *gsi_base_out,
    uint32_t *pin_count_out
)
{
    if (!ioapic_ready || index >= ioapic_count) {
        return false;
    }

    const struct ioapic_device *dev = &ioapics[index];
    if (id_out != NULL) {
        *id_out = dev->id;
    }
    if (phys_out != NULL) {
        *phys_out = dev->phys_base;
    }
    if (gsi_base_out != NULL) {
        *gsi_base_out = dev->gsi_base;
    }
    if (pin_count_out != NULL) {
        *pin_count_out = dev->pin_count;
    }

    return true;
}

bool ioapic_route_isa_irq(uint8_t isa_irq, uint8_t vector, uint8_t dest_lapic_id)
{
    if (!ioapic_ready) {
        return false;
    }

    uint32_t gsi = 0;
    bool active_low = false;
    bool level_triggered = false;

    acpi_resolve_isa_irq(isa_irq, &gsi, &active_low, &level_triggered);

    for (size_t i = 0; i < ioapic_count; i++) {
        struct ioapic_device *dev = &ioapics[i];
        if (gsi >= dev->gsi_base && gsi < dev->gsi_base + dev->pin_count) {
            uint32_t pin = gsi - dev->gsi_base;
            uint8_t reg_low = (uint8_t)(IOAPIC_REG_REDIR + pin * 2U);
            uint8_t reg_high = (uint8_t)(reg_low + 1U);

            uint32_t low = (uint32_t)vector;
            if (active_low) {
                low |= IOAPIC_ACTIVE_LOW;
            }
            if (level_triggered) {
                low |= IOAPIC_LEVEL_TRIG;
            }

            uint32_t high = (uint32_t)dest_lapic_id << 24;

            /* Mask while updating destination, then unmask atomically. */
            ioapic_write(dev->mmio, reg_low, low | IOAPIC_MASKED);
            ioapic_write(dev->mmio, reg_high, high);
            ioapic_write(dev->mmio, reg_low, low);
            return true;
        }
    }

    return false;
}


bool ioapic_route_gsi(uint32_t gsi, uint8_t vector, uint8_t dest_lapic_id,
                      bool active_low, bool level_triggered, bool initially_masked)
{
    if (!ioapic_ready) { return false; }

    for (size_t i = 0U; i < ioapic_count; i++) {
        struct ioapic_device *dev = &ioapics[i];
        if (gsi >= dev->gsi_base && gsi < dev->gsi_base + dev->pin_count) {
            uint32_t pin = gsi - dev->gsi_base;
            uint8_t reg_low = (uint8_t)(IOAPIC_REG_REDIR + pin * 2U);
            uint8_t reg_high = (uint8_t)(reg_low + 1U);

            uint32_t low = (uint32_t)vector;
            if (active_low) { low |= IOAPIC_ACTIVE_LOW; }
            if (level_triggered) { low |= IOAPIC_LEVEL_TRIG; }
            uint32_t high = (uint32_t)dest_lapic_id << 24;

            ioapic_write(dev->mmio, reg_low, low | IOAPIC_MASKED);
            ioapic_write(dev->mmio, reg_high, high);
            if (!initially_masked) {
                ioapic_write(dev->mmio, reg_low, low);
            }
            return true;
        }
    }
    return false;
}

bool ioapic_set_gsi_mask(uint32_t gsi, bool masked)
{
    if (!ioapic_ready) { return false; }

    for (size_t i = 0U; i < ioapic_count; i++) {
        struct ioapic_device *dev = &ioapics[i];
        if (gsi >= dev->gsi_base && gsi < dev->gsi_base + dev->pin_count) {
            uint32_t pin = gsi - dev->gsi_base;
            uint8_t reg_low = (uint8_t)(IOAPIC_REG_REDIR + pin * 2U);
            uint32_t low = ioapic_read(dev->mmio, reg_low);
            if (masked) { low |= IOAPIC_MASKED; }
            else { low &= ~IOAPIC_MASKED; }
            ioapic_write(dev->mmio, reg_low, low);
            return true;
        }
    }
    return false;
}
