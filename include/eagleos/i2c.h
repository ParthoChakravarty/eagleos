#ifndef EAGLEOS_I2C_H
#define EAGLEOS_I2C_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define I2C_MAX_BUSES 4U

struct i2c_bus_info {
    bool active;
    uint8_t bus_index;
    uint8_t pci_bus;
    uint8_t pci_slot;
    uint8_t pci_func;
    uint16_t vendor_id;
    uint16_t device_id;
    uint64_t bar0_phys;
    uint32_t comp_type;
    uint32_t tx_abrt_last;
};

size_t i2c_init(bool verbose);
size_t i2c_bus_count(void);
bool i2c_get_bus_info(size_t index, struct i2c_bus_info *out);

int i2c_xfer(size_t bus_idx, uint8_t addr7,
             const uint8_t *write_buf, size_t write_len,
             uint8_t *read_buf, size_t read_len);

bool i2c_probe_addr(size_t bus_idx, uint8_t addr7);

#endif
