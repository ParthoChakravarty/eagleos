#ifndef EAGLEOS_NVME_H
#define EAGLEOS_NVME_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NVME_MAX_CONTROLLERS 2U
#define NVME_MAX_NAMESPACES  4U

struct nvme_ctrl_info {
    uint8_t  bus;
    uint8_t  slot;
    uint8_t  func;
    uint16_t vendor_id;
    uint16_t device_id;
    uint32_t version;
    uint16_t io_qdepth;
    uint32_t ns_count;
    char     model[44];
    char     serial[24];
};

size_t nvme_init(bool verbose);
size_t nvme_controller_count(void);
bool   nvme_get_controller_info(size_t index, struct nvme_ctrl_info *out);

#endif
