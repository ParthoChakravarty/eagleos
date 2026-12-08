#include <eagleos/acpi.h>
#include <eagleos/vmm.h>

#include <stddef.h>
#include <stdint.h>

#define ACPI_RSDP_V1_LEN   20U
#define ACPI_RSDP_V2_LEN   36U
#define ACPI_SDT_HDR_LEN   36U
#define ACPI_MADT_HDR_LEN  44U
#define ACPI_MAX_TABLE_LEN (1024U * 1024U)

static struct acpi_apic_info apic_info;
static bool acpi_ready;

static uint16_t read_u16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t read_u32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t read_u64(const uint8_t *p)
{
    return (uint64_t)read_u32(p) | ((uint64_t)read_u32(p + 4) << 32);
}

static bool bytes_equal(const uint8_t *left, const char *right, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        if (left[i] != (uint8_t)right[i]) {
            return false;
        }
    }
    return true;
}

static bool checksum_valid(const uint8_t *data, size_t length)
{
    uint8_t sum = 0;
    for (size_t i = 0; i < length; i++) {
        sum = (uint8_t)(sum + data[i]);
    }
    return sum == 0;
}

static const uint8_t *map_sdt(uint64_t phys, uint32_t *length_out)
{
    if (phys == 0) {
        return NULL;
    }

    const uint8_t *hdr = (const uint8_t *)vmm_map_ro(phys, ACPI_SDT_HDR_LEN);
    if (hdr == NULL) {
        return NULL;
    }

    uint32_t length = read_u32(hdr + 4);
    if (length < ACPI_SDT_HDR_LEN || length > ACPI_MAX_TABLE_LEN) {
        return NULL;
    }

    const uint8_t *table = (const uint8_t *)vmm_map_ro(phys, length);
    if (table == NULL) {
        return NULL;
    }

    if (!checksum_valid(table, length)) {
        return NULL;
    }

    if (length_out != NULL) {
        *length_out = length;
    }

    return table;
}

static bool parse_madt(const uint8_t *madt, uint32_t length)
{
    if (length < ACPI_MADT_HDR_LEN) {
        return false;
    }

    apic_info.lapic_address = (uint64_t)read_u32(madt + 36);
    apic_info.has_legacy_pic = (read_u32(madt + 40) & 0x01U) != 0;
    apic_info.cpu_count = 0;
    apic_info.ioapic_count = 0;
    apic_info.override_count = 0;

    uint32_t offset = ACPI_MADT_HDR_LEN;
    while (offset + 2U <= length) {
        uint8_t entry_type = madt[offset];
        uint8_t entry_len = madt[offset + 1];

        if (entry_len < 2U || entry_len > length - offset) {
            break;
        }

        const uint8_t *entry = madt + offset;

        if (entry_type == 0U && entry_len >= 8U) {
            /* Processor Local APIC */
            uint32_t flags = read_u32(entry + 4);
            if ((flags & 0x03U) != 0) {
                apic_info.cpu_count++;
            }
        } else if (entry_type == 1U && entry_len >= 12U) {
            /* I/O APIC */
            if (apic_info.ioapic_count < ACPI_MAX_IOAPICS) {
                struct acpi_ioapic_info *slot =
                    &apic_info.ioapics[apic_info.ioapic_count++];
                slot->id = entry[2];
                slot->address = (uint64_t)read_u32(entry + 4);
                slot->gsi_base = read_u32(entry + 8);
            }
        } else if (entry_type == 2U && entry_len >= 10U) {
            /* Interrupt Source Override */
            if (apic_info.override_count < ACPI_MAX_OVERRIDES) {
                struct acpi_iso_info *iso =
                    &apic_info.overrides[apic_info.override_count++];
                iso->bus = entry[2];
                iso->source_irq = entry[3];
                iso->gsi = read_u32(entry + 4);
                iso->flags = read_u16(entry + 8);
            }
        } else if (entry_type == 5U && entry_len >= 12U) {
            /* Local APIC Address Override (64-bit) */
            apic_info.lapic_address = read_u64(entry + 4);
        }

        offset += entry_len;
    }

    return apic_info.lapic_address != 0 && apic_info.ioapic_count > 0;
}

static bool search_root_table(uint64_t root_phys, bool is_xsdt)
{
    uint32_t root_len = 0;
    const uint8_t *root = map_sdt(root_phys, &root_len);
    if (root == NULL) {
        return false;
    }

    const char *expected = is_xsdt ? "XSDT" : "RSDT";
    if (!bytes_equal(root, expected, 4)) {
        return false;
    }

    size_t entry_size = is_xsdt ? 8U : 4U;
    size_t entry_count = (root_len - ACPI_SDT_HDR_LEN) / entry_size;

    for (size_t i = 0; i < entry_count; i++) {
        const uint8_t *entry_ptr = root + ACPI_SDT_HDR_LEN + i * entry_size;
        uint64_t table_phys = is_xsdt ? read_u64(entry_ptr)
                                      : (uint64_t)read_u32(entry_ptr);

        uint32_t table_len = 0;
        const uint8_t *table = map_sdt(table_phys, &table_len);
        if (table == NULL) {
            continue;
        }

        if (bytes_equal(table, "APIC", 4)) {
            if (parse_madt(table, table_len)) {
                return true;
            }
        }
    }

    return false;
}

bool acpi_init(const void *rsdp_address, uint64_t hhdm_offset)
{
    acpi_ready = false;

    if (rsdp_address == NULL || !vmm_is_initialized()) {
        return false;
    }

    /*
     * In Limine base revision >= 3, rsdp_response->address is a physical
     * address. Tolerate higher-half pointers as well for compatibility.
     */
    uint64_t raw = (uint64_t)(uintptr_t)rsdp_address;
    uint64_t rsdp_phys = (hhdm_offset != 0 && raw >= hhdm_offset)
                             ? (raw - hhdm_offset)
                             : raw;

    const uint8_t *rsdp = (const uint8_t *)vmm_map_ro(rsdp_phys, ACPI_RSDP_V2_LEN);
    if (rsdp == NULL) {
        return false;
    }

    if (!bytes_equal(rsdp, "RSD PTR ", 8) ||
        !checksum_valid(rsdp, ACPI_RSDP_V1_LEN)) {
        return false;
    }

    uint8_t revision = rsdp[15];
    uint32_t rsdt_phys = read_u32(rsdp + 16);

    if (revision >= 2U) {
        uint32_t ext_len = read_u32(rsdp + 20);
        uint64_t xsdt_phys = read_u64(rsdp + 24);

        if (ext_len >= ACPI_RSDP_V2_LEN && ext_len <= 4096U) {
            const uint8_t *full_rsdp = rsdp;
            if (ext_len > ACPI_RSDP_V2_LEN) {
                full_rsdp = (const uint8_t *)vmm_map_ro(rsdp_phys, ext_len);
            }
            if (full_rsdp != NULL &&
                checksum_valid(full_rsdp, ext_len) &&
                xsdt_phys != 0 &&
                search_root_table(xsdt_phys, true)) {
                acpi_ready = true;
                return true;
            }
        }
    }

    if (rsdt_phys != 0 && search_root_table((uint64_t)rsdt_phys, false)) {
        acpi_ready = true;
        return true;
    }

    return false;
}

bool acpi_is_initialized(void)
{
    return acpi_ready;
}

const struct acpi_apic_info *acpi_get_apic_info(void)
{
    return acpi_ready ? &apic_info : NULL;
}

void acpi_resolve_isa_irq(
    uint8_t isa_irq,
    uint32_t *gsi_out,
    bool *active_low_out,
    bool *level_triggered_out
)
{
    uint32_t gsi = isa_irq;
    bool active_low = false;
    bool level_triggered = false;

    if (acpi_ready) {
        for (size_t i = 0; i < apic_info.override_count; i++) {
            const struct acpi_iso_info *iso = &apic_info.overrides[i];
            if (iso->bus == 0U && iso->source_irq == isa_irq) {
                gsi = iso->gsi;

                uint16_t polarity = iso->flags & 0x03U;
                uint16_t trigger = (iso->flags >> 2) & 0x03U;

                active_low = (polarity == 3U);
                level_triggered = (trigger == 3U);
                break;
            }
        }
    }

    if (gsi_out != NULL) {
        *gsi_out = gsi;
    }
    if (active_low_out != NULL) {
        *active_low_out = active_low;
    }
    if (level_triggered_out != NULL) {
        *level_triggered_out = level_triggered;
    }
}
