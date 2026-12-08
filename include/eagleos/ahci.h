#ifndef EAGLEOS_AHCI_H
#define EAGLEOS_AHCI_H

#include <stddef.h>

/* Probe PCI SATA AHCI controllers (class 01:06, prog_if 0x01) and register drives as sda, sdb, ... */
size_t ahci_init(void);

#endif
