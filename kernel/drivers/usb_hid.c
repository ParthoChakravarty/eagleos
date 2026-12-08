/*
 * EagleOS v0.13.0 Phase 13.2 — USB HID Boot Keyboard & Mouse Driver
 * Binds Boot Protocol HID interfaces (Class 0x03, Protocol 1=Keyboard / 2=Mouse)
 * over xHCI Interrupt-IN endpoints, translating USB HID Usage Page 0x07 reports
 * into Set-1 keyboard events and relative mouse/wheel packets into /dev/input/mouse0.
 */
#include <eagleos/usb.h>
#include <eagleos/console.h>
#include <eagleos/keyboard.h>
#include <eagleos/mouse.h>
#include <eagleos/sched.h>
#include <eagleos/serial.h>
#include <eagleos/string.h>
#include <eagleos/timer.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define USB_HID_MAX_DEVS     4U
#define USB_KBD_REPEAT_DELAY 400ULL /* ms before first auto-repeat */
#define USB_KBD_REPEAT_RATE  40ULL  /* ms between repeats (~25 Hz) */

struct usb_hid_dev {
    bool    active;
    bool    is_mouse;
    uint8_t slot_id;
    uint8_t iface_num;
    uint8_t ep_addr;
    uint8_t dci;
    uint8_t prev_kbd[8];
    uint8_t prev_mouse_btn;
    uint8_t repeat_usage;
    uint16_t repeat_scancode;
    uint64_t repeat_next_ms;
};

static struct usb_hid_dev hid_devs[USB_HID_MAX_DEVS];
static size_t hid_dev_count = 0U;
static struct usb_hid_summary hid_summary;
static bool hid_verbose = false;
static bool hid_thread_started = false;

static void hid_log(const char *msg)
{
    if (hid_verbose) { console_write(msg); }
    else { serial_write(msg); }
}

/* USB HID Usage Page 0x07 (Keyboard) -> PS/2 Set-1 scancode (0x100|sc = E0 extended) */
static const uint16_t hid_usage_to_set1[128] = {
    [0x04] = 0x1E, /* A */ [0x05] = 0x30, /* B */ [0x06] = 0x2E, /* C */
    [0x07] = 0x20, /* D */ [0x08] = 0x12, /* E */ [0x09] = 0x21, /* F */
    [0x0A] = 0x22, /* G */ [0x0B] = 0x23, /* H */ [0x0C] = 0x17, /* I */
    [0x0D] = 0x24, /* J */ [0x0E] = 0x25, /* K */ [0x0F] = 0x26, /* L */
    [0x10] = 0x32, /* M */ [0x11] = 0x31, /* N */ [0x12] = 0x18, /* O */
    [0x13] = 0x19, /* P */ [0x14] = 0x10, /* Q */ [0x15] = 0x13, /* R */
    [0x16] = 0x1F, /* S */ [0x17] = 0x14, /* T */ [0x18] = 0x16, /* U */
    [0x19] = 0x2F, /* V */ [0x1A] = 0x11, /* W */ [0x1B] = 0x2D, /* X */
    [0x1C] = 0x15, /* Y */ [0x1D] = 0x2C, /* Z */
    [0x1E] = 0x02, /* 1 */ [0x1F] = 0x03, /* 2 */ [0x20] = 0x04, /* 3 */
    [0x21] = 0x05, /* 4 */ [0x22] = 0x06, /* 5 */ [0x23] = 0x07, /* 6 */
    [0x24] = 0x08, /* 7 */ [0x25] = 0x09, /* 8 */ [0x26] = 0x0A, /* 9 */
    [0x27] = 0x0B, /* 0 */
    [0x28] = 0x1C, /* Enter */
    [0x29] = 0x01, /* Escape */
    [0x2A] = 0x0E, /* Backspace */
    [0x2B] = 0x0F, /* Tab */
    [0x2C] = 0x39, /* Space */
    [0x2D] = 0x0C, /* - */
    [0x2E] = 0x0D, /* = */
    [0x2F] = 0x1A, /* [ */
    [0x30] = 0x1B, /* ] */
    [0x31] = 0x2B, /* \ */
    [0x33] = 0x27, /* ; */
    [0x34] = 0x28, /* ' */
    [0x35] = 0x29, /* ` */
    [0x36] = 0x33, /* , */
    [0x37] = 0x34, /* . */
    [0x38] = 0x35, /* / */
    [0x39] = 0x3A, /* CapsLock */
    [0x3A] = 0x3B, /* F1 */  [0x3B] = 0x3C, /* F2 */  [0x3C] = 0x3D, /* F3 */
    [0x3D] = 0x3E, /* F4 */  [0x3E] = 0x3F, /* F5 */  [0x3F] = 0x40, /* F6 */
    [0x40] = 0x41, /* F7 */  [0x41] = 0x42, /* F8 */  [0x42] = 0x43, /* F9 */
    [0x43] = 0x44, /* F10 */ [0x44] = 0x57, /* F11 */ [0x45] = 0x58, /* F12 */
    [0x4A] = 0x147, /* Home */
    [0x4B] = 0x149, /* PageUp */
    [0x4C] = 0x153, /* Delete */
    [0x4D] = 0x14F, /* End */
    [0x4E] = 0x151, /* PageDown */
    [0x4F] = 0x14D, /* Right */
    [0x50] = 0x14B, /* Left */
    [0x51] = 0x150, /* Down */
    [0x52] = 0x148, /* Up */
    [0x58] = 0x11C  /* Keypad Enter */
};

static const uint16_t hid_mod_scancodes[8] = {
    0x1D,  /* bit 0: Left Ctrl */
    0x2A,  /* bit 1: Left Shift */
    0x38,  /* bit 2: Left Alt */
    0x00,  /* bit 3: Left GUI */
    0x11D, /* bit 4: Right Ctrl */
    0x36,  /* bit 5: Right Shift */
    0x138, /* bit 6: Right Alt */
    0x00   /* bit 7: Right GUI */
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

    /* Ignore keyboard phantom/rollover error reports (0x01 in key slots) */
    if (report[2] == 0x01U && report[3] == 0x01U) { return; }

    /* 1. Diff modifier byte (byte 0) */
    uint8_t old_mod = prev_report[0];
    uint8_t new_mod = report[0];
    uint8_t diff_mod = old_mod ^ new_mod;
    for (int b = 0; b < 8; b++) {
        if ((diff_mod & (1U << b)) != 0U && hid_mod_scancodes[b] != 0U) {
            bool pressed = (new_mod & (1U << b)) != 0U;
            keyboard_inject_scancode(hid_mod_scancodes[b], pressed);
        }
    }

    /* 2. Released keys (present in prev_report[2..7], absent in report[2..7]) */
    for (int i = 2; i < 8; i++) {
        uint8_t u = prev_report[i];
        if (u >= 0x04U && u < 128U && !usage_in_list(u, &report[2])) {
            uint16_t sc = hid_usage_to_set1[u];
            if (sc != 0U) { keyboard_inject_scancode(sc, false); }
        }
    }

    /* 3. Newly pressed keys (present in report[2..7], absent in prev_report[2..7]) */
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

size_t usb_hid_init(bool verbose)
{
    hid_verbose = verbose;
    hid_dev_count = 0U;
    memset(hid_devs, 0, sizeof(hid_devs));
    memset(&hid_summary, 0, sizeof(hid_summary));

    if (!xhci_is_online()) { return 0U; }

    size_t ndev = xhci_device_count();
    for (size_t i = 0U; i < ndev && hid_dev_count < USB_HID_MAX_DEVS; i++) {
        struct usb_device_info dev;
        if (!xhci_get_device(i, &dev)) { continue; }

        for (uint8_t k = 0U; k < dev.iface_count && hid_dev_count < USB_HID_MAX_DEVS; k++) {
            const struct usb_interface_info *ifc = &dev.ifaces[k];
            if (ifc->class_code != USB_CLASS_HID) { continue; }
            if (ifc->protocol != 1U && ifc->protocol != 2U) { continue; }

            struct usb_endpoint_info ep;
            if (!find_int_in_ep(&dev, ifc->iface_num, &ep)) { continue; }

            if (xhci_set_configuration(dev.slot_id, dev.config_value) != 0) {
                continue;
            }

            /* Switch Boot-capable HID device to Boot Protocol (wValue=0) & disable idle repeat */
            if (ifc->subclass == 1U) {
                struct usb_setup_packet sproto;
                sproto.bmRequestType = 0x21U;
                sproto.bRequest = 0x0BU; /* SET_PROTOCOL */
                sproto.wValue = 0U;      /* Boot Protocol */
                sproto.wIndex = ifc->iface_num;
                sproto.wLength = 0U;
                (void)xhci_control_xfer(dev.slot_id, &sproto, NULL, 0U);
            }

            struct usb_setup_packet sidle;
            sidle.bmRequestType = 0x21U;
            sidle.bRequest = 0x0AU; /* SET_IDLE */
            sidle.wValue = 0U;      /* Indefinite */
            sidle.wIndex = ifc->iface_num;
            sidle.wLength = 0U;
            (void)xhci_control_xfer(dev.slot_id, &sidle, NULL, 0U);

            struct usb_hid_dev *hd = &hid_devs[hid_dev_count];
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
            hid_dev_count++;

            if (hd->is_mouse) {
                hid_summary.mouse_count++;
                hid_log("  [usb-hid] Bound Boot Mouse (Interrupt-IN)\n");
            } else {
                hid_summary.kbd_count++;
                hid_log("  [usb-hid] Bound Boot Keyboard (Interrupt-IN)\n");
            }
        }
    }

    return hid_dev_count;
}

static void usb_hid_tick_repeat(uint64_t now_ms)
{
    for (size_t i = 0U; i < hid_dev_count; i++) {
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

static void usb_hid_poll_thread(void *arg)
{
    (void)arg;
    for (;;) {
        (void)xhci_poll_events();
        uint64_t now_ms = timer_get_ticks() * (1000ULL / TIMER_HZ);
        usb_hid_tick_repeat(now_ms);
        sched_sleep_ms(10ULL);
    }
}

bool usb_hid_start_thread(void)
{
    if (hid_dev_count == 0U || hid_thread_started) { return false; }
    int tid = kthread_create("usb-hid", usb_hid_poll_thread, NULL, false);
    if (tid > 0) {
        hid_thread_started = true;
        return true;
    }
    return false;
}

void usb_hid_get_summary(struct usb_hid_summary *out)
{
    if (out != NULL) { *out = hid_summary; }
}
