#ifndef EAGLEOS_USB_H
#define EAGLEOS_USB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define USB_MAX_DEVICES     16U
#define USB_MAX_INTERFACES   8U
#define USB_MAX_ENDPOINTS    8U

/* USB Speed IDs (xHCI PSIV) */
#define USB_SPEED_FULL       1U  /* 12 Mbps */
#define USB_SPEED_LOW        2U  /* 1.5 Mbps */
#define USB_SPEED_HIGH       3U  /* 480 Mbps */
#define USB_SPEED_SUPER      4U  /* 5 Gbps */
#define USB_SPEED_SUPER_PLUS 5U  /* 10 Gbps */

/* Standard USB Descriptor Types */
#define USB_DESC_DEVICE      1U
#define USB_DESC_CONFIG      2U
#define USB_DESC_STRING      3U
#define USB_DESC_INTERFACE   4U
#define USB_DESC_ENDPOINT    5U

/* Standard USB Class Codes */
#define USB_CLASS_PER_IFACE  0x00U
#define USB_CLASS_AUDIO      0x01U
#define USB_CLASS_CDC        0x02U
#define USB_CLASS_HID        0x03U
#define USB_CLASS_IMAGE      0x06U
#define USB_CLASS_PRINTER    0x07U
#define USB_CLASS_MSC        0x08U
#define USB_CLASS_HUB        0x09U
#define USB_CLASS_SMARTCARD  0x0BU
#define USB_CLASS_VIDEO      0x0EU
#define USB_CLASS_WIRELESS   0xE0U
#define USB_CLASS_MISC       0xEFU
#define USB_CLASS_APP_SPEC   0xFEU
#define USB_CLASS_VENDOR     0xFFU

/* Standard USB Setup Packet (8 bytes) */
struct usb_setup_packet {
    uint8_t  bmRequestType;
    uint8_t  bRequest;
    uint16_t wValue;
    uint16_t wIndex;
    uint16_t wLength;
} __attribute__((packed));

struct usb_endpoint_info {
    uint8_t  address;     /* bit7: 1=IN, 0=OUT; bits[3:0]=ep_num */
    uint8_t  attributes;  /* bits[1:0]: 0=Ctrl, 1=Iso, 2=Bulk, 3=Int */
    uint16_t max_packet;
    uint8_t  interval;
    uint8_t  iface_num;
};

struct usb_interface_info {
    uint8_t iface_num;
    uint8_t alt_setting;
    uint8_t class_code;
    uint8_t subclass;
    uint8_t protocol;
    uint8_t num_endpoints;
};

struct usb_device_info {
    bool     present;
    uint8_t  slot_id;
    uint8_t  port_id;     /* 1-based xHCI Root Hub port */
    uint8_t  speed;       /* USB_SPEED_* */
    uint8_t  proto_major; /* 2 or 3 */
    uint16_t vendor_id;
    uint16_t product_id;
    uint16_t bcd_usb;
    uint8_t  dev_class;
    uint8_t  dev_subclass;
    uint8_t  dev_protocol;
    uint8_t  max_packet0;
    uint8_t  config_value;
    uint8_t  iface_count;
    uint8_t  ep_count;
    struct usb_interface_info ifaces[USB_MAX_INTERFACES];
    struct usb_endpoint_info  eps[USB_MAX_ENDPOINTS];
    char     manufacturer[48];
    char     product[48];
};

struct xhci_controller_info {
    bool     online;
    uint8_t  pci_bus;
    uint8_t  pci_slot;
    uint8_t  pci_func;
    uint16_t vendor_id;
    uint16_t device_id;
    uint64_t bar0_phys;
    uint16_t hci_version;
    uint8_t  max_slots;
    uint8_t  max_ports;
    uint8_t  usb2_ports;
    uint8_t  usb3_ports;
    uint8_t  context_size;     /* 32 or 64 (HCCPARAMS1.CSZ) */
    uint16_t scratchpad_count;
    bool     bios_handoff_done;
    uint32_t cmd_completed;
    uint32_t xfer_completed;
};

/* Parse a raw USB Configuration Descriptor into interface/endpoint metadata */
void usb_parse_config_descriptor(const uint8_t *buf, size_t len, struct usb_device_info *dev);

/* Human-readable USB speed & class names */
const char *usb_speed_name(uint8_t speed);
const char *usb_class_name(uint8_t cls);

/* xHCI Host Controller Lifecycle & Control Transfers */
bool xhci_init(bool verbose);
bool xhci_is_online(void);
bool xhci_get_controller_info(struct xhci_controller_info *out);
size_t xhci_device_count(void);
bool xhci_get_device(size_t index, struct usb_device_info *out);

/* Synchronous Control Transfer on EP0 (returns bytes transferred or negative errno) */
int xhci_control_xfer(uint8_t slot_id, const struct usb_setup_packet *setup,
                      void *data, uint16_t length);


/* Interrupt-IN endpoint callback invoked when xHCI completes a Normal TRB */
typedef void (*xhci_int_cb_t)(uint8_t slot_id, uint8_t dci,
                              const uint8_t *data, size_t len, void *ctx);

/* Set active USB configuration (SET_CONFIGURATION on EP0) */
int xhci_set_configuration(uint8_t slot_id, uint8_t config_value);

/* Configure an Interrupt-IN endpoint and register its report callback.
 * Returns DCI (3..31) on success, or negative errno on failure. */
int xhci_open_int_in(uint8_t slot_id, uint8_t ep_addr, uint16_t max_packet,
                     uint8_t interval, xhci_int_cb_t cb, void *ctx);

/* Drain pending xHCI Event Ring entries and dispatch Interrupt-IN callbacks. */
size_t xhci_poll_events(void);

/* USB HID Boot Keyboard & Mouse Driver (Phase 13.2) */
struct usb_hid_summary {
    uint8_t  kbd_count;
    uint8_t  mouse_count;
    uint64_t kbd_reports;
    uint64_t mouse_reports;
};

size_t usb_hid_init(bool verbose);
bool   usb_hid_start_thread(void);
void   usb_hid_get_summary(struct usb_hid_summary *out);

/* Pure report decoders (exposed for kernel unit testing) */
void usb_hid_decode_boot_kbd(const uint8_t report[8], uint8_t prev_report[8]);
void usb_hid_decode_boot_mouse(const uint8_t *report, size_t len, uint8_t *prev_buttons);


/* Synchronous Bulk Endpoint API (Phase 13.3 — USB Mass Storage) */
int xhci_open_bulk(uint8_t slot_id, uint8_t ep_addr, uint16_t max_packet);
int xhci_bulk_xfer(uint8_t slot_id, uint8_t dci, void *buf, size_t len, uint32_t timeout_ms);
int xhci_clear_bulk_halt(uint8_t slot_id, uint8_t dci);

/* USB Mass Storage Bulk-Only Transport (BOT) + SCSI Driver */
#define USB_MSC_MAX_DRIVES 4U

struct usb_msc_drive_info {
    bool     present;
    char     blk_name[16];
    char     vendor[12];
    char     product[20];
    uint64_t sectors;
    uint32_t block_size;
    uint64_t reads;
    uint64_t writes;
};

struct usb_msc_summary {
    uint8_t drive_count;
    struct usb_msc_drive_info drives[USB_MSC_MAX_DRIVES];
};

size_t usb_msc_init(bool verbose);
void   usb_msc_get_summary(struct usb_msc_summary *out);

#endif
