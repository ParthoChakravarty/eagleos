#include <eagleos/acpi.h>
#include <eagleos/uacpi_glue.h>
#include <eagleos/vmm.h>

#include <stddef.h>
#include <stdint.h>

#define ACPI_RSDP_V1_LEN   20U
#define ACPI_RSDP_V2_LEN   36U
#define ACPI_SDT_HDR_LEN   36U
#define ACPI_MADT_HDR_LEN  44U
#define ACPI_FADT_MIN_LEN  72U
#define ACPI_MAX_TABLE_LEN (1024U * 1024U)
#define ACPI_SLP_EN        (1U << 13)

static struct acpi_apic_info apic_info;
static bool acpi_ready;

static uint16_t pm1a_cnt_blk;
static uint16_t pm1b_cnt_blk;
static uint16_t s5_slp_typa;
static uint16_t s5_slp_typb;
static bool s5_ready;
static struct acpi_i2c_hint i2c_hints[ACPI_MAX_I2C_HINTS];
static size_t i2c_hint_count;
static struct acpi_power_info power_info;
static uint64_t saved_rsdp_phys = 0ULL;

static inline void outw(uint16_t port, uint16_t value)
{
    __asm__ volatile ("outw %0, %1" : : "a"(value), "Nd"(port) : "memory");
}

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
            uint32_t flags = read_u32(entry + 4);
            if ((flags & 0x03U) != 0) {
                apic_info.cpu_count++;
            }
        } else if (entry_type == 1U && entry_len >= 12U) {
            if (apic_info.ioapic_count < ACPI_MAX_IOAPICS) {
                struct acpi_ioapic_info *slot =
                    &apic_info.ioapics[apic_info.ioapic_count++];
                slot->id = entry[2];
                slot->address = (uint64_t)read_u32(entry + 4);
                slot->gsi_base = read_u32(entry + 8);
            }
        } else if (entry_type == 2U && entry_len >= 10U) {
            if (apic_info.override_count < ACPI_MAX_OVERRIDES) {
                struct acpi_iso_info *iso =
                    &apic_info.overrides[apic_info.override_count++];
                iso->bus = entry[2];
                iso->source_irq = entry[3];
                iso->gsi = read_u32(entry + 4);
                iso->flags = read_u16(entry + 8);
            }
        } else if (entry_type == 5U && entry_len >= 12U) {
            apic_info.lapic_address = read_u64(entry + 4);
        }

        offset += entry_len;
    }

    return apic_info.lapic_address != 0 && apic_info.ioapic_count > 0;
}

static bool decode_aml_int_byte(const uint8_t *buf, uint32_t len, uint32_t *pos, uint8_t *val_out)
{
    if (*pos >= len) { return false; }
    uint8_t op = buf[*pos];
    if (op == 0x0AU) { /* BytePrefix */
        if (*pos + 1U >= len) { return false; }
        *val_out = buf[*pos + 1U];
        *pos += 2U;
        return true;
    }
    if (op == 0x00U) { /* ZeroOp */
        *val_out = 0U;
        *pos += 1U;
        return true;
    }
    if (op == 0x01U) { /* OneOp */
        *val_out = 1U;
        *pos += 1U;
        return true;
    }
    if (op == 0x0BU && *pos + 2U < len) { /* WordPrefix */
        *val_out = buf[*pos + 1U];
        *pos += 3U;
        return true;
    }
    if (op < 0x08U) {
        *val_out = op;
        *pos += 1U;
        return true;
    }
    return false;
}

static void parse_dsdt_s5(const uint8_t *dsdt, uint32_t length)
{
    if (dsdt == NULL || length <= ACPI_SDT_HDR_LEN + 8U) {
        return;
    }

    for (uint32_t i = ACPI_SDT_HDR_LEN; i + 8U < length; i++) {
        if (dsdt[i] != '_' || dsdt[i + 1U] != 'S' ||
            dsdt[i + 2U] != '5' || dsdt[i + 3U] != '_') {
            continue;
        }
        bool name_prefix = (i >= 1U && dsdt[i - 1U] == 0x08U) ||
                           (i >= 2U && dsdt[i - 2U] == 0x08U && dsdt[i - 1U] == 0x5CU);
        if (!name_prefix) { continue; }

        uint32_t p = i + 4U;
        if (p >= length || dsdt[p] != 0x12U) { continue; } /* PackageOp */
        p++;
        if (p >= length) { continue; }

        /* Skip AML PkgLength (1..4 bytes) */
        uint8_t lead = dsdt[p];
        uint32_t pkg_len_bytes = ((lead & 0xC0U) == 0U) ? 1U : (1U + (uint32_t)(lead >> 6));
        p += pkg_len_bytes;
        if (p + 2U >= length) { continue; }

        uint8_t num_elems = dsdt[p++];
        if (num_elems < 1U) { continue; }

        uint8_t typa = 0U, typb = 0U;
        if (!decode_aml_int_byte(dsdt, length, &p, &typa)) { continue; }
        if (num_elems >= 2U) {
            (void)decode_aml_int_byte(dsdt, length, &p, &typb);
        }

        s5_slp_typa = (uint16_t)((uint16_t)(typa & 0x07U) << 10);
        s5_slp_typb = (uint16_t)((uint16_t)(typb & 0x07U) << 10);
        s5_ready = true;
        return;
    }
}


static void record_i2c_hint(uint8_t bus_hint, uint8_t addr, uint16_t hid_reg,
                            uint32_t gsi, bool active_low, bool level_trig, const char *dev_id)
{
    if (addr < 0x08U || addr > 0x77U) { return; }
    for (size_t i = 0U; i < i2c_hint_count; i++) {
        if (i2c_hints[i].addr == addr && i2c_hints[i].bus_hint == bus_hint) {
            if (i2c_hints[i].hid_desc_reg == 0xFFFFU && hid_reg != 0xFFFFU) {
                i2c_hints[i].hid_desc_reg = hid_reg;
            }
            if (i2c_hints[i].irq_gsi == 0U && gsi != 0U) {
                i2c_hints[i].irq_gsi = gsi;
                i2c_hints[i].irq_active_low = active_low;
                i2c_hints[i].irq_level_trig = level_trig;
            }
            return;
        }
    }
    if (i2c_hint_count >= ACPI_MAX_I2C_HINTS) { return; }
    struct acpi_i2c_hint *h = &i2c_hints[i2c_hint_count++];
    h->bus_hint = bus_hint;
    h->addr = addr;
    h->hid_desc_reg = hid_reg;
    h->irq_gsi = gsi;
    h->irq_active_low = active_low;
    h->irq_level_trig = level_trig;
    size_t k = 0U;
    if (dev_id != NULL) {
        while (dev_id[k] != '\0' && k + 1U < sizeof(h->device_id)) {
            h->device_id[k] = dev_id[k];
            k++;
        }
    }
    h->device_id[k] = '\0';
}

static void scan_aml_for_i2c_hid(const uint8_t *aml, uint32_t length)
{
    if (aml == NULL || length < 64U) { return; }

    for (uint32_t i = ACPI_SDT_HDR_LEN; i + 28U < length; i++) {
        if (aml[i] != 0x8EU) { continue; }
        uint16_t rlen = read_u16(aml + i + 1U);
        if (rlen < 16U || rlen > 128U || i + 3U + (uint32_t)rlen > length) { continue; }
        if (aml[i + 5U] != 0x01U) { continue; }
        uint16_t tdlen = read_u16(aml + i + 9U);
        if (tdlen < 6U || (uint32_t)tdlen + 12U > (uint32_t)rlen + 3U) { continue; }

        uint16_t slave = read_u16(aml + i + 16U);
        if (slave < 0x08U || slave > 0x77U) { continue; }

        uint32_t src_off = i + 12U + (uint32_t)tdlen;
        uint32_t src_end = i + 3U + (uint32_t)rlen;
        uint8_t bus_hint = 0xFFU;
        for (uint32_t s = src_off; s + 4U <= src_end; s++) {
            if (aml[s] == 'I' && aml[s + 1U] == '2' && aml[s + 2U] == 'C' &&
                aml[s + 3U] >= '0' && aml[s + 3U] <= '3') {
                bus_hint = (uint8_t)(aml[s + 3U] - '0');
                break;
            }
        }

        const char *tag = "I2C-HID";
        uint32_t win_start = (i > 512U) ? (i - 512U) : ACPI_SDT_HDR_LEN;
        uint32_t win_end = (i + 512U < length) ? (i + 512U) : length;
        for (uint32_t p = win_start; p + 7U < win_end; p++) {
            if (bytes_equal(aml + p, "DELL", 4U) || bytes_equal(aml + p, "PNP0C50", 7U)) {
                tag = bytes_equal(aml + p, "DELL", 4U) ? "DELL-I2C" : "PNP0C50";
                break;
            }
        }

        /* Scan nearby (+/- 384 bytes) for ACPI Extended Interrupt Descriptor (tag 0x89) */
        uint32_t found_gsi = 0U;
        bool found_alow = true;
        bool found_lvl = true;
        uint32_t iscan_start = (i > 384U) ? (i - 384U) : ACPI_SDT_HDR_LEN;
        uint32_t iscan_end = (i + 384U < length) ? (i + 384U) : length;
        for (uint32_t q = iscan_start; q + 9U <= iscan_end; q++) {
            if (aml[q] != 0x89U) { continue; }
            uint16_t ilen = read_u16(aml + q + 1U);
            if (ilen < 6U || ilen > 32U || q + 3U + (uint32_t)ilen > length) { continue; }
            uint8_t iflags = aml[q + 3U];
            uint8_t icnt = aml[q + 4U];
            if ((iflags & 0x01U) == 0U || icnt == 0U || icnt > 4U) { continue; }
            uint32_t g = read_u32(aml + q + 5U);
            if (g >= 16U && g < 120U) {
                found_gsi = g;
                found_lvl = ((iflags & 0x02U) == 0U);  /* bit 1: 0=Level, 1=Edge */
                found_alow = ((iflags & 0x04U) != 0U); /* bit 2: 1=ActiveLow, 0=ActiveHigh */
                break;
            }
        }

        record_i2c_hint(bus_hint, (uint8_t)slave, 0xFFFFU, found_gsi, found_alow, found_lvl, tag);
    }
}


/* EISA compressed 32-bit PNP IDs in AML (DWordConst little-endian):
 *   PNP0C0A (Control Method Battery) -> bytes 41 D0 0C 0A
 *   PNP0C09 (Embedded Controller)    -> bytes 41 D0 0C 09
 *   PNP0C0D (ACPI Lid Device)        -> bytes 41 D0 0C 0D
 * Plus ASCII string HIDs "ACPI0003" (AC Adapter), "PNP0C0A", "PNP0C09", "PNP0C0D".
 */
static void scan_aml_for_power_devices(const uint8_t *aml, uint32_t length)
{
    if (aml == NULL || length <= ACPI_SDT_HDR_LEN + 8U) { return; }
    for (uint32_t i = ACPI_SDT_HDR_LEN; i + 4U <= length; i++) {
        if (aml[i] == 0x41U && aml[i + 1U] == 0xD0U && aml[i + 2U] == 0x0CU) {
            if (aml[i + 3U] == 0x0AU) { power_info.battery_present = true; }
            else if (aml[i + 3U] == 0x09U) { power_info.ec_present = true; }
            else if (aml[i + 3U] == 0x0DU) { power_info.lid_present = true; }
        }
        if (i + 8U <= length) {
            if (bytes_equal(aml + i, "ACPI0003", 8U)) {
                power_info.ac_adapter_present = true;
            } else if (bytes_equal(aml + i, "PNP0C0A", 7U)) {
                power_info.battery_present = true;
            } else if (bytes_equal(aml + i, "PNP0C09", 7U)) {
                power_info.ec_present = true;
            } else if (bytes_equal(aml + i, "PNP0C0D", 7U)) {
                power_info.lid_present = true;
            }
        }
    }
}

static void parse_ecdt(const uint8_t *ecdt, uint32_t length)
{
    if (length < 62U) { return; }
    power_info.ecdt_present = true;
    power_info.ec_present   = true;
    /* GAS for EC_CONTROL at offset 36 (12 bytes), EC_DATA at offset 48 (12 bytes) */
    if (ecdt[36] == 1U) { /* System I/O space */
        uint64_t cmd_p = read_u64(ecdt + 40U);
        if (cmd_p > 0ULL && cmd_p <= 0xFFFFULL) { power_info.ec_cmd_port = (uint16_t)cmd_p; }
    }
    if (ecdt[48] == 1U) {
        uint64_t dat_p = read_u64(ecdt + 52U);
        if (dat_p > 0ULL && dat_p <= 0xFFFFULL) { power_info.ec_data_port = (uint16_t)dat_p; }
    }
}

static void parse_fadt(const uint8_t *fadt, uint32_t length)
{
    if (length < ACPI_FADT_MIN_LEN) {
        return;
    }

    power_info.fadt_present = true;
    power_info.pm_profile   = fadt[45];
    if (length >= 116U) {
        power_info.fadt_flags = read_u32(fadt + 112);
    }

    uint32_t p1a = read_u32(fadt + 64);
    uint32_t p1b = read_u32(fadt + 68);
    if (p1a != 0U && p1a <= 0xFFFFU) { pm1a_cnt_blk = (uint16_t)p1a; }
    if (p1b != 0U && p1b <= 0xFFFFU) { pm1b_cnt_blk = (uint16_t)p1b; }

    uint64_t dsdt_phys = (uint64_t)read_u32(fadt + 40);
    if (length >= 148U) {
        uint64_t x_dsdt = read_u64(fadt + 140);
        if (x_dsdt != 0ULL) { dsdt_phys = x_dsdt; }
    }

    if (dsdt_phys != 0ULL) {
        uint32_t dsdt_len = 0U;
        const uint8_t *dsdt = map_sdt(dsdt_phys, &dsdt_len);
        if (dsdt != NULL) {
            if (pm1a_cnt_blk != 0U) {
                parse_dsdt_s5(dsdt, dsdt_len);
            }
            scan_aml_for_power_devices(dsdt, dsdt_len);
        }
    }
    power_info.s5_poweroff = (s5_ready && pm1a_cnt_blk != 0U);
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
    bool madt_ok = false;

    for (size_t i = 0; i < entry_count; i++) {
        const uint8_t *entry_ptr = root + ACPI_SDT_HDR_LEN + i * entry_size;
        uint64_t table_phys = is_xsdt ? read_u64(entry_ptr)
                                      : (uint64_t)read_u32(entry_ptr);

        uint32_t table_len = 0;
        const uint8_t *table = map_sdt(table_phys, &table_len);
        if (table == NULL) {
            continue;
        }

        if (bytes_equal(table, "APIC", 4) && !madt_ok) {
            madt_ok = parse_madt(table, table_len);
        } else if (bytes_equal(table, "FACP", 4) && !s5_ready) {
            parse_fadt(table, table_len);
        } else if (bytes_equal(table, "SSDT", 4)) {
            scan_aml_for_i2c_hid(table, table_len);
            scan_aml_for_power_devices(table, table_len);
        } else if (bytes_equal(table, "ECDT", 4)) {
            parse_ecdt(table, table_len);
        }
    }

    return madt_ok;
}

bool acpi_init(const void *rsdp_address, uint64_t hhdm_offset)
{
    acpi_ready = false;
    pm1a_cnt_blk = 0U;
    pm1b_cnt_blk = 0U;
    s5_slp_typa = 0U;
    s5_slp_typb = 0U;
    s5_ready = false;
    i2c_hint_count = 0U;
    for (size_t i = 0U; i < sizeof(power_info); i++) { ((uint8_t *)&power_info)[i] = 0U; }
    power_info.ac_online = true;
    power_info.battery_pct = -1;

    if (rsdp_address == NULL || !vmm_is_initialized()) {
        return false;
    }

    uint64_t raw = (uint64_t)(uintptr_t)rsdp_address;
    uint64_t rsdp_phys = (hhdm_offset != 0 && raw >= hhdm_offset)
                             ? (raw - hhdm_offset)
                             : raw;

    saved_rsdp_phys = rsdp_phys;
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

    if (gsi_out != NULL) { *gsi_out = gsi; }
    if (active_low_out != NULL) { *active_low_out = active_low; }
    if (level_triggered_out != NULL) { *level_triggered_out = level_triggered; }
}

bool acpi_has_poweroff(void)
{
    return s5_ready && pm1a_cnt_blk != 0U;
}

bool acpi_poweroff(void)
{
    __asm__ volatile ("cli" ::: "memory");

    if (s5_ready && pm1a_cnt_blk != 0U) {
        outw(pm1a_cnt_blk, (uint16_t)(s5_slp_typa | ACPI_SLP_EN));
        if (pm1b_cnt_blk != 0U) {
            outw(pm1b_cnt_blk, (uint16_t)(s5_slp_typb | ACPI_SLP_EN));
        }
        for (uint32_t i = 0; i < 200000U; i++) {
            __asm__ volatile ("pause" ::: "memory");
        }
    }

    /* QEMU q35 / PIIX4 / Bochs / VirtualBox ACPI S5 fallbacks */
    outw(0x0604U, 0x2000U);
    outw(0xB004U, 0x2000U);
    outw(0x4004U, 0x3400U);

    for (uint32_t i = 0; i < 200000U; i++) {
        __asm__ volatile ("pause" ::: "memory");
    }
    return false;
}

size_t acpi_get_i2c_hid_hints(struct acpi_i2c_hint *out, size_t max_entries)
{
    if (!acpi_ready) { return 0U; }
    size_t n = (i2c_hint_count < max_entries) ? i2c_hint_count : max_entries;
    if (out != NULL) {
        for (size_t i = 0U; i < n; i++) { out[i] = i2c_hints[i]; }
    }
    return i2c_hint_count;
}

const char *acpi_pm_profile_name(uint8_t profile)
{
    switch (profile) {
        case 1U: return "Desktop";
        case 2U: return "Mobile";
        case 3U: return "Workstation";
        case 4U: return "Enterprise Server";
        case 5U: return "SOHO Server";
        case 6U: return "Appliance PC";
        case 7U: return "Performance Server";
        case 8U: return "Tablet";
        default: return "Unspecified";
    }
}

void acpi_get_power_info(struct acpi_power_info *out)
{
    if (out == NULL) { return; }
    *out = power_info;
    uacpi_power_populate(out);
    out->s5_poweroff = acpi_has_poweroff();
}

uint64_t acpi_get_rsdp_phys(void)
{
    return saved_rsdp_phys;
}
