/*
 * EagleOS v0.16.0 — USB Hub Driver (Class 0x09: USB 1.1 / 2.0 / 3.0 Hubs)
 */
#include <eagleos/usb.h>
#include <eagleos/console.h>
#include <eagleos/sched.h>
#include <eagleos/serial.h>
#include <eagleos/string.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define HUB_MAX_PORTS         15U
#define HUB_FEAT_PORT_RESET   4U
#define HUB_FEAT_PORT_POWER   8U
#define HUB_FEAT_C_PORT_CONN  16U
#define HUB_FEAT_C_PORT_RESET 20U

#define HUB_PS_CONNECTION     (1U << 0)
#define HUB_PS_ENABLE         (1U << 1)
#define HUB_PS_RESET          (1U << 4)
#define HUB_PS_LOW_SPEED      (1U << 9)
#define HUB_PS_HIGH_SPEED     (1U << 10)

#define HUB_PC_CONNECTION     (1U << 0)
#define HUB_PC_RESET          (1U << 4)

struct usb_hub_state {
    bool     active;
    uint8_t  slot_id;
    uint8_t  root_port;
    uint8_t  speed;
    uint8_t  depth;
    uint32_t route_string;
    uint8_t  num_ports;
    uint8_t  child_slots[HUB_MAX_PORTS + 1U];
};

static struct usb_hub_state g_hubs[USB_MAX_HUBS];

static void hub_delay_ms(uint32_t ms)
{
    if (sched_is_initialized()) {
        sched_sleep_ms(ms);
        return;
    }
    for (uint32_t m = 0U; m < ms; m++) {
        for (uint32_t u = 0U; u < 1000U; u++) {
            uint8_t dummy;
            __asm__ volatile ("inb $0x80, %0" : "=a"(dummy) : : "memory");
        }
    }
}

static void hub_log(bool verbose, const char *s)
{
    if (verbose) { console_write(s); }
    else { serial_write(s); }
}

static int hub_get_port_status(uint8_t slot_id, uint8_t port, uint16_t *st_out, uint16_t *chg_out)
{
    struct usb_setup_packet req = { 0xA3U, 0U, 0U, port, 4U };
    uint8_t buf[4] = { 0, 0, 0, 0 };
    int rc = xhci_control_xfer(slot_id, &req, buf, 4U);
    if (rc < 4) { return -1; }
    if (st_out != NULL)  { *st_out  = (uint16_t)buf[0] | ((uint16_t)buf[1] << 8); }
    if (chg_out != NULL) { *chg_out = (uint16_t)buf[2] | ((uint16_t)buf[3] << 8); }
    return 0;
}

static void hub_set_port_feature(uint8_t slot_id, uint8_t port, uint16_t feat)
{
    struct usb_setup_packet req = { 0x23U, 3U, feat, port, 0U };
    (void)xhci_control_xfer(slot_id, &req, NULL, 0U);
}

static void hub_clear_port_feature(uint8_t slot_id, uint8_t port, uint16_t feat)
{
    struct usb_setup_packet req = { 0x23U, 1U, feat, port, 0U };
    (void)xhci_control_xfer(slot_id, &req, NULL, 0U);
}

static uint8_t hub_reset_and_enumerate_port(struct usb_hub_state *hub, uint8_t port,
                                            bool verbose, bool runtime_hotplug)
{
    hub_clear_port_feature(hub->slot_id, port, HUB_FEAT_C_PORT_CONN);
    hub_set_port_feature(hub->slot_id, port, HUB_FEAT_PORT_RESET);

    uint16_t pst = 0U, pchg = 0U;
    bool reset_done = false;
    for (uint32_t tries = 0U; tries < 40U; tries++) {
        hub_delay_ms(5U);
        if (hub_get_port_status(hub->slot_id, port, &pst, &pchg) < 0) { return 0U; }
        if ((pchg & HUB_PC_RESET) != 0U || (pst & HUB_PS_RESET) == 0U) {
            reset_done = true;
            break;
        }
    }
    hub_clear_port_feature(hub->slot_id, port, HUB_FEAT_C_PORT_RESET);
    if (!reset_done) { return 0U; }

    hub_delay_ms(15U);
    if (hub_get_port_status(hub->slot_id, port, &pst, &pchg) < 0) { return 0U; }
    if ((pst & HUB_PS_CONNECTION) == 0U || (pst & HUB_PS_ENABLE) == 0U) { return 0U; }

    uint8_t child_speed;
    if (hub->speed >= USB_SPEED_SUPER) {
        child_speed = USB_SPEED_SUPER;
    } else if ((pst & HUB_PS_LOW_SPEED) != 0U) {
        child_speed = USB_SPEED_LOW;
    } else if ((pst & HUB_PS_HIGH_SPEED) != 0U) {
        child_speed = USB_SPEED_HIGH;
    } else {
        child_speed = USB_SPEED_FULL;
    }

    uint32_t shift = (uint32_t)hub->depth * 4U;
    uint32_t child_route = hub->route_string | (((uint32_t)(port & 0x0FU)) << shift);

    uint8_t tt_hub = 0U, tt_port = 0U;
    if (hub->speed == USB_SPEED_HIGH &&
        (child_speed == USB_SPEED_LOW || child_speed == USB_SPEED_FULL)) {
        tt_hub = hub->slot_id;
        tt_port = port;
    }

    uint8_t child_slot = xhci_enumerate_hub_child(
        hub->root_port, child_route, (uint8_t)(hub->depth + 1U),
        child_speed, tt_hub, tt_port, hub->slot_id, port
    );
    if (child_slot != 0U) {
        hub->child_slots[port] = child_slot;
        if (runtime_hotplug) {
            usb_hotplug_on_device_attached(child_slot, verbose, true);
        } else {
            struct usb_device_info cinfo;
            if (xhci_get_device_by_slot(child_slot, &cinfo) &&
                cinfo.dev_class == USB_CLASS_HUB &&
                cinfo.depth < USB_MAX_HUB_DEPTH) {
                (void)usb_hub_attach_slot(child_slot, verbose);
            }
        }
    }
    return child_slot;
}

static bool usb_hub_attach_slot_ex(uint8_t slot_id, bool verbose, bool runtime_hotplug)
{
    struct usb_device_info dev;
    if (!xhci_get_device_by_slot(slot_id, &dev)) { return false; }

    bool is_hub = (dev.dev_class == USB_CLASS_HUB);
    if (!is_hub) {
        for (uint8_t i = 0U; i < dev.iface_count; i++) {
            if (dev.ifaces[i].class_code == USB_CLASS_HUB) { is_hub = true; break; }
        }
    }
    if (!is_hub || dev.depth >= USB_MAX_HUB_DEPTH) { return false; }

    for (size_t i = 0U; i < USB_MAX_HUBS; i++) {
        if (g_hubs[i].active && g_hubs[i].slot_id == slot_id) { return true; }
    }

    int idx = -1;
    for (size_t i = 0U; i < USB_MAX_HUBS; i++) {
        if (!g_hubs[i].active) { idx = (int)i; break; }
    }
    if (idx < 0) { return false; }

    if (xhci_set_configuration(slot_id, dev.config_value) != 0) { return false; }

    uint8_t desc[16];
    memset(desc, 0, sizeof(desc));
    uint16_t dtype = (dev.speed >= USB_SPEED_SUPER) ? USB_DESC_SS_HUB : USB_DESC_HUB;
    struct usb_setup_packet ghub = { 0xA0U, 6U, (uint16_t)(dtype << 8), 0U, 12U };
    if (xhci_control_xfer(slot_id, &ghub, desc, 12U) < 7) {
        ghub.wValue = (uint16_t)(USB_DESC_HUB << 8);
        if (xhci_control_xfer(slot_id, &ghub, desc, 9U) < 7) { return false; }
    }

    uint8_t nports = desc[2];
    if (nports == 0U) { return false; }
    if (nports > HUB_MAX_PORTS) { nports = HUB_MAX_PORTS; }
    uint32_t pwr_ms = (uint32_t)desc[5] * 2U;
    if (pwr_ms < 20U)  { pwr_ms = 20U; }
    if (pwr_ms > 200U) { pwr_ms = 200U; }

    if (dev.speed >= USB_SPEED_SUPER) {
        struct usb_setup_packet sdepth = { 0x20U, 12U, dev.depth, 0U, 0U };
        (void)xhci_control_xfer(slot_id, &sdepth, NULL, 0U);
    }

    bool multi_tt = (dev.dev_protocol == 2U);
    (void)xhci_configure_hub_slot(slot_id, nports, multi_tt);

    struct usb_hub_state *hub = &g_hubs[idx];
    memset(hub, 0, sizeof(*hub));
    hub->active       = true;
    hub->slot_id      = slot_id;
    hub->root_port    = dev.port_id;
    hub->speed        = dev.speed;
    hub->depth        = dev.depth;
    hub->route_string = dev.route_string;
    hub->num_ports    = nports;

    hub_log(verbose, "  [usb-hub] Configured Hub online (powering downstream ports)\n");

    for (uint8_t p = 1U; p <= nports; p++) {
        hub_set_port_feature(slot_id, p, HUB_FEAT_PORT_POWER);
    }
    hub_delay_ms(pwr_ms);

    for (uint8_t p = 1U; p <= nports; p++) {
        uint16_t pst = 0U, pchg = 0U;
        if (hub_get_port_status(slot_id, p, &pst, &pchg) == 0 &&
            (pst & HUB_PS_CONNECTION) != 0U) {
            (void)hub_reset_and_enumerate_port(hub, p, verbose, runtime_hotplug);
        }
    }
    return true;
}

bool usb_hub_attach_slot(uint8_t slot_id, bool verbose)
{
    return usb_hub_attach_slot_ex(slot_id, verbose, sched_is_initialized());
}

void usb_hub_detach_slot(uint8_t slot_id)
{
    for (size_t i = 0U; i < USB_MAX_HUBS; i++) {
        struct usb_hub_state *hub = &g_hubs[i];
        if (!hub->active || hub->slot_id != slot_id) { continue; }
        for (uint8_t p = 1U; p <= hub->num_ports; p++) {
            if (hub->child_slots[p] != 0U) {
                uint8_t cslot = hub->child_slots[p];
                hub->child_slots[p] = 0U;
                usb_hotplug_on_device_detached(cslot, false);
            }
        }
        memset(hub, 0, sizeof(*hub));
        return;
    }
}

size_t usb_hub_init(bool verbose)
{
    memset(g_hubs, 0, sizeof(g_hubs));
    if (!xhci_is_online()) { return 0U; }

    uint8_t initial_slots[USB_MAX_DEVICES];
    size_t init_cnt = xhci_device_count();
    if (init_cnt > USB_MAX_DEVICES) { init_cnt = USB_MAX_DEVICES; }
    for (size_t i = 0U; i < init_cnt; i++) {
        struct usb_device_info d;
        initial_slots[i] = xhci_get_device(i, &d) ? d.slot_id : 0U;
    }

    size_t bound = 0U;
    for (size_t i = 0U; i < init_cnt; i++) {
        if (initial_slots[i] != 0U && usb_hub_attach_slot_ex(initial_slots[i], verbose, false)) {
            bound++;
        }
    }
    return bound;
}

void usb_hub_poll_hotplug(bool verbose)
{
    for (size_t i = 0U; i < USB_MAX_HUBS; i++) {
        struct usb_hub_state *hub = &g_hubs[i];
        if (!hub->active) { continue; }

        for (uint8_t p = 1U; p <= hub->num_ports; p++) {
            uint16_t pst = 0U, pchg = 0U;
            if (hub_get_port_status(hub->slot_id, p, &pst, &pchg) < 0) {
                continue;
            }
            bool connected = (pst & HUB_PS_CONNECTION) != 0U;
            uint8_t cur_slot = hub->child_slots[p];

            if (!connected && cur_slot != 0U) {
                hub_clear_port_feature(hub->slot_id, p, HUB_FEAT_C_PORT_CONN);
                hub->child_slots[p] = 0U;
                usb_hotplug_on_device_detached(cur_slot, verbose);
            } else if (connected && cur_slot == 0U) {
                hub_delay_ms(40U);
                (void)hub_reset_and_enumerate_port(hub, p, verbose, true);
            } else if ((pchg & HUB_PC_CONNECTION) != 0U) {
                hub_clear_port_feature(hub->slot_id, p, HUB_FEAT_C_PORT_CONN);
            }
        }
    }
}

void usb_hub_get_summary(struct usb_hub_summary *out)
{
    if (out == NULL) { return; }
    memset(out, 0, sizeof(*out));
    for (size_t i = 0U; i < USB_MAX_HUBS; i++) {
        if (g_hubs[i].active) {
            out->hub_count++;
            out->total_ports = (uint8_t)(out->total_ports + g_hubs[i].num_ports);
        }
    }
}
