/*
 * EagleOS v0.16.0 — USB HID Boot Keyboard & Mouse Driver (Hot-Plug Ready)
 */
#include <eagleos/usb.h>
#include <eagleos/console.h>
#include <eagleos/keyboard.h>
#include <eagleos/mouse.h>
#include <eagleos/serial.h>
#include <eagleos/string.h>
#include <eagleos/timer.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define USB_HID_MAX_DEVS     8U
#define USB_KBD_REPEAT_DELAY 400ULL
#define USB_KBD_REPEAT_RATE  40ULL

struct usb_hid_dev {
    bool     active;
    bool     is_mouse;
    uint8_t  slot_id;
    uint8_t  iface_num;
    uint8_t  ep_addr;
    uint8_t  dci;
    uint8_t  prev_kbd[8];
    uint8_t  prev_mouse_btn;
    uint8_t  repeat_usage;
    uint16_t repeat_scancode;
    uint64_t repeat_next_ms;
};

static struct usb_hid_dev hid_devs[USB_HID_MAX_DEVS];
static struct usb_hid_summary hid_summary;

static void hid_log(bool verbose, const char *msg)
{
    if (verbose) { console_write(msg); }
    else { serial_write(msg); }
}

static const uint16_t hid_usage_to_set1[128] = {
    [0x04] = 0x1E, [0x05] = 0x30, [0x06] = 0x2E, [0x07] = 0x20,
    [0x08] = 0x12, [0x09] = 0x21, [0x0A] = 0x22, [0x0B] = 0x23,
    [0x0C] = 0x17, [0x0D] = 0x24, [0x0E] = 0x25, [0x0F] = 0x26,
    [0x10] = 0x32, [0x11] = 0x31, [0x12] = 0x18, [0x13] = 0x19,
    [0x14] = 0x10, [0x15] = 0x13, [0x16] = 0x1F, [0x17] = 0x14,
    [0x18] = 0x16, [0x19] = 0x2F, [0x1A] = 0x11, [0x1B] = 0x2D,
    [0x1C] = 0x15, [0x1D] = 0x2C,
    [0x1E] = 0x02, [0x1F] = 0x03, [0x20] = 0x04, [0x21] = 0x05,
    [0x22] = 0x06, [0x23] = 0x07, [0x24] = 0x08, [0x25] = 0x09,
    [0x26] = 0x0A, [0x27] = 0x0B,
    [0x28] = 0x1C, [0x29] = 0x01, [0x2A] = 0x0E, [0x2B] = 0x0F,
    [0x2C] = 0x39, [0x2D] = 0x0C, [0x2E] = 0x0D, [0x2F] = 0x1A,
    [0x30] = 0x1B, [0x31] = 0x2B, [0x33] = 0x27, [0x34] = 0x28,
    [0x35] = 0x29, [0x36] = 0x33, [0x37] = 0x34, [0x38] = 0x35,
    [0x39] = 0x3A,
    [0x3A] = 0x3B, [0x3B] = 0x3C, [0x3C] = 0x3D, [0x3D] = 0x3E,
    [0x3E] = 0x3F, [0x3F] = 0x40, [0x40] = 0x41, [0x41] = 0x42,
    [0x42] = 0x43, [0x43] = 0x44, [0x44] = 0x57, [0x45] = 0x58,
    [0x4A] = 0x147, [0x4B] = 0x149, [0x4C] = 0x153, [0x4D] = 0x14F,
    [0x4E] = 0x151, [0x4F] = 0x14D, [0x50] = 0x14B, [0x51] = 0x150,
    [0x52] = 0x148, [0x58] = 0x11C
};

static const uint16_t hid_mod_scancodes[8] = {
    0x1D, 0x2A, 0x38, 0x00, 0x11D, 0x36, 0x138, 0x00
};

static bool usage_in_list(uint8_t u, const uint8_t list[6])
{
    for (int i = 0; i < 6; i++) {
        if (list[i] == u) { return true; }
    }
    return false;
}

void usb_hid_decode_boot_kbd(const uint8_t report[8], uint8_t prev_report[8])
{
    if (report == NULL || prev_report == NULL) { return; }
    if (report[2] == 0x01U && report[3] == 0x01U) { return; }

    uint8_t old_mod = prev_report[0];
    uint8_t new_mod = report[0];
    uint8_t diff_mod = old_mod ^ new_mod;
    for (int b = 0; b < 8; b++) {
        if ((diff_mod & (1U << b)) != 0U && hid_mod_scancodes[b] != 0U) {
            keyboard_inject_scancode(hid_mod_scancodes[b], (new_mod & (1U << b)) != 0U);
        }
    }

    for (int i = 2; i < 8; i++) {
        uint8_t u = prev_report[i];
        if (u >= 0x04U && u < 128U && !usage_in_list(u, &report[2])) {
            uint16_t sc = hid_usage_to_set1[u];
            if (sc != 0U) { keyboard_inject_scancode(sc, false); }
        }
    }

    for (int i = 2; i < 8; i++) {
        uint8_t u = report[i];
        if (u >= 0x04U && u < 128U && !usage_in_list(u, &prev_report[2])) {
            uint16_t sc = hid_usage_to_set1[u];
            if (sc != 0U) { keyboard_inject_scancode(sc, true); }
        }
    }

    memcpy(prev_report, report, 8U);
}

void usb_hid_decode_boot_mouse(const uint8_t *report, size_t len, uint8_t *prev_buttons)
{
    if (report == NULL || len < 3U || prev_buttons == NULL) { return; }
    uint8_t btns = (uint8_t)(report[0] & 0x07U);
    int16_t dx   = (int16_t)(int8_t)report[1];
    int16_t dy   = (int16_t)(int8_t)report[2];
    int8_t  dz   = (len >= 4U) ? (int8_t)report[3] : 0;

    if (dx != 0 || dy != 0 || dz != 0 || btns != *prev_buttons) {
        *prev_buttons = btns;
        mouse_push_event(dx, dy, dz, btns);
    }
}

static void on_usb_hid_report(uint8_t slot_id, uint8_t dci,
                              const uint8_t *data, size_t len, void *ctx)
{
    (void)slot_id; (void)dci;
    struct usb_hid_dev *hd = (struct usb_hid_dev *)ctx;
    if (hd == NULL || !hd->active || data == NULL) { return; }

    if (hd->is_mouse) {
        hid_summary.mouse_reports++;
        usb_hid_decode_boot_mouse(data, len, &hd->prev_mouse_btn);
    } else if (len >= 8U) {
        hid_summary.kbd_reports++;
        uint8_t old_keys[6];
        memcpy(old_keys, &hd->prev_kbd[2], 6U);
        usb_hid_decode_boot_kbd(data, hd->prev_kbd);

        if (data[2] == 0x01U && data[3] == 0x01U) { return; }

        if (hd->repeat_usage != 0U && !usage_in_list(hd->repeat_usage, &data[2])) {
            hd->repeat_usage = 0U;
            hd->repeat_scancode = 0U;
        }

        uint64_t now_ms = timer_get_ticks() * (1000ULL / TIMER_HZ);
        for (int i = 2; i < 8; i++) {
            uint8_t u = data[i];
            if (u >= 0x04U && u < 128U && u != 0x39U && u != 0x29U &&
                !usage_in_list(u, old_keys)) {
                uint16_t sc = hid_usage_to_set1[u];
                if (sc != 0U) {
                    hd->repeat_usage = u;
                    hd->repeat_scancode = sc;
                    hd->repeat_next_ms = now_ms + USB_KBD_REPEAT_DELAY;
                }
            }
        }
    }
}

static bool find_int_in_ep(const struct usb_device_info *dev, uint8_t iface_num,
                           struct usb_endpoint_info *out)
{
    for (uint8_t i = 0U; i < dev->ep_count; i++) {
        const struct usb_endpoint_info *ep = &dev->eps[i];
        if (ep->iface_num == iface_num &&
            (ep->address & 0x80U) != 0U &&
            (ep->attributes & 0x03U) == 3U) {
            *out = *ep;
            return true;
        }
    }
    return false;
}

size_t usb_hid_attach_slot(uint8_t slot_id, bool verbose)
{
    struct usb_device_info dev;
    if (!xhci_get_device_by_slot(slot_id, &dev)) { return 0U; }

    size_t bound = 0U;
    for (uint8_t k = 0U; k < dev.iface_count; k++) {
        const struct usb_interface_info *ifc = &dev.ifaces[k];
        if (ifc->class_code != USB_CLASS_HID) { continue; }
        if (ifc->protocol != 1U && ifc->protocol != 2U) { continue; }

        bool dup = false;
        int free_idx = -1;
        for (size_t s = 0U; s < USB_HID_MAX_DEVS; s++) {
            if (hid_devs[s].active && hid_devs[s].slot_id == slot_id &&
                hid_devs[s].iface_num == ifc->iface_num) {
                dup = true;
                break;
            }
            if (!hid_devs[s].active && free_idx < 0) { free_idx = (int)s; }
        }
        if (dup || free_idx < 0) { continue; }

        struct usb_endpoint_info ep;
        memset(&ep, 0, sizeof(ep));
        if (!find_int_in_ep(&dev, ifc->iface_num, &ep)) { continue; }
        if (xhci_set_configuration(dev.slot_id, dev.config_value) != 0) { continue; }

        if (ifc->subclass == 1U) {
            struct usb_setup_packet sproto = { 0x21U, 0x0BU, 0U, ifc->iface_num, 0U };
            (void)xhci_control_xfer(dev.slot_id, &sproto, NULL, 0U);
        }
        struct usb_setup_packet sidle = { 0x21U, 0x0AU, 0U, ifc->iface_num, 0U };
        (void)xhci_control_xfer(dev.slot_id, &sidle, NULL, 0U);

        struct usb_hid_dev *hd = &hid_devs[free_idx];
        memset(hd, 0, sizeof(*hd));
        hd->active    = true;
        hd->is_mouse  = (ifc->protocol == 2U);
        hd->slot_id   = dev.slot_id;
        hd->iface_num = ifc->iface_num;
        hd->ep_addr   = ep.address;

        int dci = xhci_open_int_in(dev.slot_id, ep.address, ep.max_packet,
                                   ep.interval, on_usb_hid_report, hd);
        if (dci < 0) {
            hd->active = false;
            continue;
        }
        hd->dci = (uint8_t)dci;
        bound++;

        if (hd->is_mouse) {
            hid_summary.mouse_count++;
            hid_log(verbose, "  [usb-hid] Bound Boot Mouse (Interrupt-IN)\n");
        } else {
            hid_summary.kbd_count++;
            hid_log(verbose, "  [usb-hid] Bound Boot Keyboard (Interrupt-IN)\n");
        }
    }
    return bound;
}

void usb_hid_detach_slot(uint8_t slot_id)
{
    for (size_t i = 0U; i < USB_HID_MAX_DEVS; i++) {
        struct usb_hid_dev *hd = &hid_devs[i];
        if (!hd->active || hd->slot_id != slot_id) { continue; }
        if (!hd->is_mouse) {
            uint8_t empty[8] = { 0 };
            usb_hid_decode_boot_kbd(empty, hd->prev_kbd);
            if (hid_summary.kbd_count > 0U) { hid_summary.kbd_count--; }
        } else {
            if (hd->prev_mouse_btn != 0U) {
                mouse_push_event(0, 0, 0, 0U);
            }
            if (hid_summary.mouse_count > 0U) { hid_summary.mouse_count--; }
        }
        memset(hd, 0, sizeof(*hd));
    }
}

void usb_hid_tick_repeat(uint64_t now_ms)
{
    for (size_t i = 0U; i < USB_HID_MAX_DEVS; i++) {
        struct usb_hid_dev *hd = &hid_devs[i];
        if (!hd->active || hd->is_mouse || hd->repeat_usage == 0U || hd->repeat_scancode == 0U) {
            continue;
        }
        if (now_ms >= hd->repeat_next_ms) {
            keyboard_inject_scancode(hd->repeat_scancode, true);
            hd->repeat_next_ms = now_ms + USB_KBD_REPEAT_RATE;
        }
    }
}

size_t usb_hid_init(bool verbose)
{
    memset(hid_devs, 0, sizeof(hid_devs));
    memset(&hid_summary, 0, sizeof(hid_summary));
    if (!xhci_is_online()) { return 0U; }

    size_t bound = 0U;
    size_t ndev = xhci_device_count();
    for (size_t i = 0U; i < ndev; i++) {
        struct usb_device_info dev;
        if (xhci_get_device(i, &dev)) {
            bound += usb_hid_attach_slot(dev.slot_id, verbose);
        }
    }
    return bound;
}

void usb_hid_get_summary(struct usb_hid_summary *out)
{
    if (out != NULL) { *out = hid_summary; }
}
