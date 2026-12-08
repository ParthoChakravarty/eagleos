#include <eagleos/pci.h>
#include <eagleos/string.h>

#include <stdint.h>

#define PCI_CONFIG_ADDR 0x0CF8U
#define PCI_CONFIG_DATA 0x0CFCU

static struct pci_device devices[PCI_MAX_DEVICES];
static size_t device_count = 0;

static inline void outl(uint16_t port, uint32_t value)
{
    __asm__ volatile ("outl %0, %1" : : "a"(value), "Nd"(port) : "memory");
}

static inline uint32_t inl(uint16_t port)
{
    uint32_t value;
    __asm__ volatile ("inl %1, %0" : "=a"(value) : "Nd"(port) : "memory");
    return value;
}

static uint32_t pci_address(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset)
{
    return (1U << 31) |
           ((uint32_t)bus << 16) |
           ((uint32_t)(slot & 0x1FU) << 11) |
           ((uint32_t)(func & 0x07U) << 8) |
           ((uint32_t)offset & 0xFCU);
}

uint32_t pci_read_config32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset)
{
    outl((uint16_t)PCI_CONFIG_ADDR, pci_address(bus, slot, func, offset));
    return inl((uint16_t)PCI_CONFIG_DATA);
}

void pci_write_config32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset, uint32_t value)
{
    outl((uint16_t)PCI_CONFIG_ADDR, pci_address(bus, slot, func, offset));
    outl((uint16_t)PCI_CONFIG_DATA, value);
}

uint16_t pci_read_config16(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset)
{
    uint32_t dword = pci_read_config32(bus, slot, func, offset & 0xFCU);
    return (uint16_t)((dword >> ((offset & 2U) * 8U)) & 0xFFFFU);
}

void pci_write_config16(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset, uint16_t value)
{
    uint8_t aligned = offset & 0xFCU;
    uint32_t shift = (uint32_t)(offset & 2U) * 8U;
    uint32_t dword = pci_read_config32(bus, slot, func, aligned);
    dword &= ~(0xFFFFU << shift);
    dword |= ((uint32_t)value << shift);
    pci_write_config32(bus, slot, func, aligned, dword);
}

void pci_enable_bus_mastering(const struct pci_device *dev)
{
    if (dev == NULL) { return; }
    uint16_t cmd = pci_read_config16(dev->bus, dev->slot, dev->func, 0x04U);
    /* Enable I/O space (bit 0), Memory space (bit 1), and Bus Master (bit 2). */
    cmd |= 0x0007U;
    pci_write_config16(dev->bus, dev->slot, dev->func, 0x04U, cmd);
}

static void probe_function(uint8_t bus, uint8_t slot, uint8_t func)
{
    if (device_count >= PCI_MAX_DEVICES) { return; }

    uint32_t id = pci_read_config32(bus, slot, func, 0x00U);
    uint16_t vendor = (uint16_t)(id & 0xFFFFU);
    if (vendor == 0xFFFFU || vendor == 0x0000U) { return; }

    struct pci_device *dev = &devices[device_count++];
    memset(dev, 0, sizeof(*dev));

    dev->bus = bus;
    dev->slot = slot;
    dev->func = func;
    dev->vendor_id = vendor;
    dev->device_id = (uint16_t)((id >> 16) & 0xFFFFU);

    uint32_t class_reg = pci_read_config32(bus, slot, func, 0x08U);
    dev->revision = (uint8_t)(class_reg & 0xFFU);
    dev->prog_if = (uint8_t)((class_reg >> 8) & 0xFFU);
    dev->subclass = (uint8_t)((class_reg >> 16) & 0xFFU);
    dev->class_code = (uint8_t)((class_reg >> 24) & 0xFFU);

    uint32_t hdr_reg = pci_read_config32(bus, slot, func, 0x0CU);
    dev->header_type = (uint8_t)((hdr_reg >> 16) & 0xFFU);

    uint32_t irq_reg = pci_read_config32(bus, slot, func, 0x3CU);
    dev->irq_line = (uint8_t)(irq_reg & 0xFFU);

    if ((dev->header_type & 0x7FU) == 0U) {
        for (uint8_t b = 0; b < 6U; b++) {
            dev->bar[b] = pci_read_config32(bus, slot, func, (uint8_t)(0x10U + b * 4U));
        }
    }
}

void pci_init(void)
{
    device_count = 0;
    memset(devices, 0, sizeof(devices));

    for (uint16_t bus = 0; bus < 256U; bus++) {
        for (uint8_t slot = 0; slot < 32U; slot++) {
            uint32_t id = pci_read_config32((uint8_t)bus, slot, 0U, 0x00U);
            uint16_t vendor = (uint16_t)(id & 0xFFFFU);
            if (vendor == 0xFFFFU || vendor == 0x0000U) {
                continue;
            }

            probe_function((uint8_t)bus, slot, 0U);

            uint32_t hdr_reg = pci_read_config32((uint8_t)bus, slot, 0U, 0x0CU);
            uint8_t header_type = (uint8_t)((hdr_reg >> 16) & 0xFFU);
            if ((header_type & 0x80U) != 0U) {
                for (uint8_t func = 1U; func < 8U; func++) {
                    probe_function((uint8_t)bus, slot, func);
                }
            }
        }
    }
}

size_t pci_device_count(void) { return device_count; }

const struct pci_device *pci_get_device(size_t index)
{
    return (index < device_count) ? &devices[index] : NULL;
}

const struct pci_device *pci_find_device(uint16_t vendor_id, uint16_t device_id)
{
    for (size_t i = 0; i < device_count; i++) {
        if (devices[i].vendor_id == vendor_id && devices[i].device_id == device_id) {
            return &devices[i];
        }
    }
    return NULL;
}

const char *pci_class_name(uint8_t class_code, uint8_t subclass)
{
    switch (class_code) {
        case 0x01U:
            if (subclass == 0x00U) { return "SCSI storage"; }
            if (subclass == 0x06U) { return "SATA AHCI controller"; }
            if (subclass == 0x08U) { return "NVMe controller"; }
            return "Mass storage controller";
        case 0x02U: return "Network controller";
        case 0x03U: return "Display controller";
        case 0x04U: return "Multimedia controller";
        case 0x06U:
            if (subclass == 0x00U) { return "Host bridge"; }
            if (subclass == 0x01U) { return "ISA bridge"; }
            if (subclass == 0x04U) { return "PCI-to-PCI bridge"; }
            return "Bridge device";
        case 0x07U: return "Communication controller";
        case 0x08U: return "System peripheral";
        case 0x0CU:
            if (subclass == 0x03U) { return "USB controller"; }
            if (subclass == 0x05U) { return "SMBus controller"; }
            return "Serial bus controller";
        default: return "PCI device";
    }
}
