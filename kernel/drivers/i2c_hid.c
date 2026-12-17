/*
 * EagleOS v0.12.2 Interrupt-Driven I2C-HID v1.0 Transport Driver
 * Uses real IOAPIC Direct-IRQ (e.g. GSI 51 on Dell Sunrise Point-LP DELL081A:00)
 * with IRQF_ONESHOT-style level-triggered mask/wake/read/unmask threading:
 *   - 0 unsolicited I2C reads while idle
 *   - Sub-millisecond wakeup when touchpad asserts INT# LOW
 *   - Automatic multi-packet draining while INT# stays LOW
 */
#include <eagleos/i2c_hid.h>
#include <eagleos/acpi.h>
#include <eagleos/console.h>
#include <eagleos/heap.h>
#include <eagleos/i2c.h>
#include <eagleos/ioapic.h>
#include <eagleos/irq.h>
#include <eagleos/lapic.h>
#include <eagleos/mouse.h>
#include <eagleos/sched.h>
#include <eagleos/serial.h>
#include <eagleos/string.h>
#include <eagleos/timer.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define I2C_HID_DESC_LEN       30U
#define I2C_HID_BCD_V1         0x0100U
#define I2C_HID_OPCODE_RESET   0x01U
#define I2C_HID_OPCODE_SET_REP 0x03U
#define I2C_HID_OPCODE_SET_PWR 0x08U
#define I2C_HID_REPORT_FEATURE 0x03U

struct i2c_hid_desc {
    uint16_t wHIDDescLength;
    uint16_t bcdVersion;
    uint16_t wReportDescLength;
    uint16_t wReportDescRegister;
    uint16_t wInputRegister;
    uint16_t wMaxInputLength;
    uint16_t wOutputRegister;
    uint16_t wMaxOutputLength;
    uint16_t wCommandRegister;
    uint16_t wDataRegister;
    uint16_t wVendorID;
    uint16_t wProductID;
    uint16_t wVersionID;
    uint32_t reserved;
} __attribute__((packed));

static struct i2c_hid_status hid_status;
static struct i2c_hid_desc hid_desc;
static struct hid_touchpad_layout hid_layout;
static bool hid_verbose = false;
static bool hid_thread_started = false;
static volatile uint32_t hid_irq_pending = 0U;

static void hid_log(const char *msg)
{
    if (hid_verbose) { console_write(msg); }
    else { serial_write(msg); }
}

static void hid_log_hex16(uint16_t v)
{
    static const char hex[] = "0123456789abcdef";
    char buf[7];
    buf[0] = '0'; buf[1] = 'x';
    buf[2] = hex[(v >> 12) & 0xFU];
    buf[3] = hex[(v >> 8) & 0xFU];
    buf[4] = hex[(v >> 4) & 0xFU];
    buf[5] = hex[v & 0xFU];
    buf[6] = '\0';
    hid_log(buf);
}

static void hid_log_dec(uint32_t v)
{
    char tmp[12];
    int n = 0;
    if (v == 0U) { hid_log("0"); return; }
    while (v > 0U && n < 11) {
        tmp[n++] = (char)('0' + (v % 10U));
        v /= 10U;
    }
    char out[12];
    for (int i = 0; i < n; i++) { out[i] = tmp[n - 1 - i]; }
    out[n] = '\0';
    hid_log(out);
}

static void hid_delay_ms(uint32_t ms)
{
    for (uint32_t m = 0U; m < ms; m++) {
        for (uint32_t u = 0U; u < 1200U; u++) {
            uint8_t dummy;
            __asm__ volatile ("inb $0x80, %0" : "=a"(dummy) : : "memory");
        }
    }
}

static bool try_read_hid_desc(size_t bus_idx, uint8_t addr7, uint16_t reg, struct i2c_hid_desc *out)
{
    uint8_t wbuf[2] = { (uint8_t)(reg & 0xFFU), (uint8_t)((reg >> 8) & 0xFFU) };
    struct i2c_hid_desc d;
    memset(&d, 0, sizeof(d));

    if (i2c_xfer(bus_idx, addr7, wbuf, 2U, (uint8_t *)&d, sizeof(d)) != 0) {
        return false;
    }
    if (d.wHIDDescLength != I2C_HID_DESC_LEN ||
        d.bcdVersion != I2C_HID_BCD_V1 ||
        d.wReportDescLength < 16U || d.wReportDescLength > 2048U ||
        d.wMaxInputLength < 3U || d.wMaxInputLength > 512U ||
        d.wVendorID == 0x0000U || d.wVendorID == 0xFFFFU) {
        return false;
    }
    *out = d;
    return true;
}

static bool probe_candidate(size_t bus_idx, uint8_t addr7, uint16_t hint_reg,
                            uint16_t *matched_reg, struct i2c_hid_desc *out)
{
    static const uint16_t regs[] = { 0x0020U, 0x0001U, 0x0000U, 0x0005U, 0x0010U };
    if (hint_reg != 0xFFFFU && try_read_hid_desc(bus_idx, addr7, hint_reg, out)) {
        *matched_reg = hint_reg;
        return true;
    }
    for (size_t r = 0U; r < sizeof(regs) / sizeof(regs[0]); r++) {
        if (try_read_hid_desc(bus_idx, addr7, regs[r], out)) {
            *matched_reg = regs[r];
            return true;
        }
    }
    return false;
}

static bool i2c_hid_send_cmd(size_t bus_idx, uint8_t addr7, uint8_t low_byte, uint8_t opcode)
{
    uint8_t frame[4] = {
        (uint8_t)(hid_desc.wCommandRegister & 0xFFU),
        (uint8_t)((hid_desc.wCommandRegister >> 8) & 0xFFU),
        low_byte,
        opcode
    };
    return i2c_xfer(bus_idx, addr7, frame, sizeof(frame), NULL, 0U) == 0;
}

static bool i2c_hid_set_feature_byte(size_t bus_idx, uint8_t addr7, uint8_t report_id, uint8_t value)
{
    if (report_id >= 15U) { return false; }
    uint8_t frame[10] = {
        (uint8_t)(hid_desc.wCommandRegister & 0xFFU),
        (uint8_t)((hid_desc.wCommandRegister >> 8) & 0xFFU),
        (uint8_t)((I2C_HID_REPORT_FEATURE << 4) | (report_id & 0x0FU)),
        I2C_HID_OPCODE_SET_REP,
        (uint8_t)(hid_desc.wDataRegister & 0xFFU),
        (uint8_t)((hid_desc.wDataRegister >> 8) & 0xFFU),
        0x04U, 0x00U,
        report_id,
        value
    };
    return i2c_xfer(bus_idx, addr7, frame, sizeof(frame), NULL, 0U) == 0;
}

static bool i2c_hid_enable_ptp_mode(size_t bus_idx, uint8_t addr7)
{
    if (!hid_layout.has_ptp || !hid_layout.has_input_mode) { return false; }
    bool ok = i2c_hid_set_feature_byte(bus_idx, addr7, hid_layout.input_mode_report_id, 0x03U);
    if (ok && hid_layout.has_selective_rep) {
        hid_delay_ms(2U);
        (void)i2c_hid_set_feature_byte(bus_idx, addr7, hid_layout.selective_rep_report_id, 0x03U);
    }
    return ok;
}

static void on_touchpad_emit(int16_t dx, int16_t dy, int8_t dz, uint8_t buttons)
{
    hid_status.events_emitted++;
    if (dz != 0) { hid_status.scroll_events++; }
    mouse_push_event(dx, dy, dz, buttons);
}

bool i2c_hid_init(bool verbose)
{
    hid_verbose = verbose;
    memset(&hid_status, 0, sizeof(hid_status));
    memset(&hid_desc, 0, sizeof(hid_desc));
    memset(&hid_layout, 0, sizeof(hid_layout));
    hid_irq_pending = 0U;

    if (!irq_is_apic_mode() || !ioapic_is_initialized()) {
        return false;
    }

    size_t n_buses = i2c_bus_count();
    if (n_buses == 0U) { return false; }

    bool found = false;
    size_t found_bus = 0U;
    uint8_t found_addr = 0U;
    uint16_t found_reg = 0U;
    uint32_t found_gsi = 0U;
    bool found_alow = true;
    bool found_lvl = true;

    struct acpi_i2c_hint hints[ACPI_MAX_I2C_HINTS];
    size_t nhints = acpi_get_i2c_hid_hints(hints, ACPI_MAX_I2C_HINTS);
    for (size_t h = 0U; h < nhints && !found; h++) {
        if (hints[h].bus_hint < n_buses) {
            if (probe_candidate(hints[h].bus_hint, hints[h].addr, hints[h].hid_desc_reg,
                                &found_reg, &hid_desc)) {
                found = true;
                found_bus = hints[h].bus_hint;
                found_addr = hints[h].addr;
                found_gsi = hints[h].irq_gsi;
                found_alow = hints[h].irq_active_low;
                found_lvl = hints[h].irq_level_trig;
            }
        } else {
            for (size_t b = 0U; b < n_buses && !found; b++) {
                if (probe_candidate(b, hints[h].addr, hints[h].hid_desc_reg, &found_reg, &hid_desc)) {
                    found = true;
                    found_bus = b;
                    found_addr = hints[h].addr;
                    found_gsi = hints[h].irq_gsi;
                    found_alow = hints[h].irq_active_low;
                    found_lvl = hints[h].irq_level_trig;
                }
            }
        }
    }

    static const uint8_t common_addrs[] = { 0x2CU, 0x15U, 0x20U, 0x38U, 0x10U, 0x09U, 0x2AU, 0x4AU };
    for (size_t b = 0U; b < n_buses && !found; b++) {
        for (size_t a = 0U; a < sizeof(common_addrs) && !found; a++) {
            if (probe_candidate(b, common_addrs[a], 0xFFFFU, &found_reg, &hid_desc)) {
                found = true;
                found_bus = b;
                found_addr = common_addrs[a];
            }
        }
    }

    if (!found) { return false; }

    /* Known-good Intel Sunrise Point-LP Dell ALPS 044E:120A Direct IOAPIC GSI 51 fallback */
    if (found_gsi == 0U && hid_desc.wVendorID == 0x044EU && hid_desc.wProductID == 0x120AU) {
        found_gsi = 51U;
        found_alow = true;
        found_lvl = true;
    }

    hid_log("  [i2c-hid] Found VID="); hid_log_hex16(hid_desc.wVendorID);
    hid_log(" PID="); hid_log_hex16(hid_desc.wProductID);
    hid_log(" addr="); hid_log_hex16(found_addr);
    hid_log(" reg="); hid_log_hex16(found_reg);
    hid_log(" GSI="); hid_log_dec(found_gsi);
    hid_log("\n");

    /* Require a valid IOAPIC GSI so we NEVER stall the touchpad with unsolicited polling! */
    if (found_gsi == 0U ||
        !ioapic_route_gsi(found_gsi, (uint8_t)IRQ_I2C_HID_VECTOR, lapic_get_id(),
                          found_alow, found_lvl, true /* keep masked until thread starts */)) {
        hid_log("  [i2c-hid] No routable IOAPIC GSI; keeping PS/2 mouse active.\n");
        return false;
    }

    /* Power ON + RESET, then drain 0x0000 reset sentinel */
    (void)i2c_hid_send_cmd(found_bus, found_addr, 0x00U, I2C_HID_OPCODE_SET_PWR);
    hid_delay_ms(10U);
    (void)i2c_hid_send_cmd(found_bus, found_addr, 0x00U, I2C_HID_OPCODE_RESET);
    hid_delay_ms(60U);

    uint8_t sentinel[2] = { 0xFFU, 0xFFU };
    (void)i2c_xfer(found_bus, found_addr, NULL, 0U, sentinel, 2U);

    uint16_t rlen = hid_desc.wReportDescLength;
    uint8_t *rdesc = (uint8_t *)kmalloc(rlen);
    if (rdesc == NULL) { return false; }

    uint8_t reg_w[2] = {
        (uint8_t)(hid_desc.wReportDescRegister & 0xFFU),
        (uint8_t)((hid_desc.wReportDescRegister >> 8) & 0xFFU)
    };
    if (i2c_xfer(found_bus, found_addr, reg_w, 2U, rdesc, rlen) != 0) {
        kfree(rdesc);
        hid_log("  [i2c-hid] Failed to read HID report descriptor\n");
        return false;
    }

    bool parsed = hid_parse_report_descriptor(rdesc, rlen, &hid_layout);
    kfree(rdesc);
    if (!parsed) {
        hid_log("  [i2c-hid] Report descriptor has no mouse/touchpad collection\n");
        return false;
    }

    bool ptp_ok = i2c_hid_enable_ptp_mode(found_bus, found_addr);
    hid_delay_ms(5U);

    touchpad_init(&hid_layout, on_touchpad_emit);

    hid_status.online = true;
    hid_status.bus_idx = (uint8_t)found_bus;
    hid_status.addr7 = found_addr;
    hid_status.hid_desc_reg = found_reg;
    hid_status.vendor_id = hid_desc.wVendorID;
    hid_status.product_id = hid_desc.wProductID;
    hid_status.report_desc_len = rlen;
    hid_status.max_input_len = hid_desc.wMaxInputLength;
    hid_status.w_input_reg = hid_desc.wInputRegister;
    hid_status.w_cmd_reg = hid_desc.wCommandRegister;
    hid_status.w_data_reg = hid_desc.wDataRegister;
    hid_status.irq_gsi = found_gsi;
    hid_status.irq_active_low = found_alow;
    hid_status.irq_level_trig = found_lvl;
    hid_status.ptp_mode_active = ptp_ok;

    hid_log(ptp_ok ? "  [i2c-hid] Precision Touchpad IRQ mode ENABLED (zero-poll).\n"
                   : "  [i2c-hid] Mouse IRQ mode enabled.\n");
    return true;
}

/* Top-half hardware interrupt handler (runs in irq_dispatch with cli active). */
void i2c_hid_handle_irq(void)
{
    if (!hid_status.online || hid_status.irq_gsi == 0U) { return; }
    /* IRQF_ONESHOT: mask level-triggered GSI before LAPIC EOI to prevent storms */
    (void)ioapic_set_gsi_mask(hid_status.irq_gsi, true);
    hid_status.irqs_rx++;
    __atomic_store_n(&hid_irq_pending, 1U, __ATOMIC_RELEASE);
    sched_wake_i2c_hid();
}

/* Bottom-half threaded IRQ service routine: ONLY reads I2C when INT# asserted! */
static void i2c_hid_irq_thread(void *arg)
{
    (void)arg;
    size_t read_len = hid_desc.wMaxInputLength;
    if (read_len < 3U)  { read_len = 3U; }
    if (read_len > 64U) { read_len = 64U; }

    uint8_t buf[64];
    bool ps2_muted = false;
    uint32_t reassert_budget = 5U;

    /* Unmask IOAPIC GSI now that our bottom-half thread is alive! */
    __atomic_store_n(&hid_irq_pending, 0U, __ATOMIC_RELEASE);
    (void)ioapic_set_gsi_mask(hid_status.irq_gsi, false);

    for (;;) {
        while (__atomic_load_n(&hid_irq_pending, __ATOMIC_ACQUIRE) == 0U) {
            uint64_t tmo_ms = touchpad_next_timeout_ms();
            if (tmo_ms != 0ULL) {
                uint64_t now_ms = timer_get_ticks() * (1000ULL / TIMER_HZ);
                if (now_ms >= tmo_ms) {
                    touchpad_handle_timeout(now_ms);
                    continue;
                }
                uint64_t dl_tick = (tmo_ms + (1000ULL / TIMER_HZ) - 1ULL) / (1000ULL / TIMER_HZ);
                sched_wait_i2c_hid_timeout(&hid_irq_pending, dl_tick, true);
                now_ms = timer_get_ticks() * (1000ULL / TIMER_HZ);
                if (__atomic_load_n(&hid_irq_pending, __ATOMIC_ACQUIRE) == 0U && now_ms >= tmo_ms) {
                    touchpad_handle_timeout(now_ms);
                }
            } else {
                sched_wait_i2c_hid(&hid_irq_pending);
            }
        }

        /* Service the asserted interrupt (GSI is currently masked by top-half) */
        memset(buf, 0, read_len);
        int rc = i2c_xfer(hid_status.bus_idx, hid_status.addr7, NULL, 0U, buf, read_len);
        if (rc != 0) {
            hid_status.xfer_errors++;
            hid_status.last_err = (int32_t)rc;
            struct i2c_bus_info bi;
            if (i2c_get_bus_info(hid_status.bus_idx, &bi)) {
                hid_status.last_tx_abrt = bi.tx_abrt_last;
            }
        } else {
            uint16_t pkt_len = (uint16_t)buf[0] | ((uint16_t)buf[1] << 8);
            if (pkt_len >= 3U && pkt_len <= hid_desc.wMaxInputLength) {
                size_t avail = (pkt_len <= read_len) ? (size_t)pkt_len : read_len;
                uint8_t rid = buf[2];

                uint8_t rslot = (uint8_t)(hid_status.reports_rx & 3U);
                hid_status.reports_rx++;
                hid_status.last_rid = rid;
                size_t copy_diag = (avail < sizeof(hid_status.ring_pkts[0]))
                                       ? avail : sizeof(hid_status.ring_pkts[0]);
                memcpy(hid_status.ring_pkts[rslot], buf, copy_diag);
                hid_status.ring_lens[rslot] = (uint8_t)copy_diag;
                if (hid_status.ring_count < 4U) { hid_status.ring_count++; }

                if (hid_layout.has_ptp && rid == hid_layout.ptp_report_id) {
                    hid_status.ptp_reports++;
                } else if (hid_layout.has_mouse && rid == hid_layout.mouse_report_id) {
                    hid_status.mouse_reports++;
                    if (hid_layout.has_ptp && reassert_budget > 0U) {
                        reassert_budget--;
                        (void)i2c_hid_enable_ptp_mode(hid_status.bus_idx, hid_status.addr7);
                    }
                }

                if (!ps2_muted) {
                    mouse_set_ps2_suppressed(true);
                    ps2_muted = true;
                }

                uint64_t now_ms = timer_get_ticks() * (1000ULL / TIMER_HZ);
                touchpad_process_report(buf + 2U, avail - 2U, now_ms);
            }
        }

        /* Clear pending flag BEFORE unmasking GSI so if INT# is still LOW
         * (e.g. finger #2 waiting in FIFO), IOAPIC immediately re-triggers vector 48! */
        __atomic_store_n(&hid_irq_pending, 0U, __ATOMIC_RELEASE);
        (void)ioapic_set_gsi_mask(hid_status.irq_gsi, false);
    }
}

bool i2c_hid_start_thread(void)
{
    if (!hid_status.online || hid_thread_started) { return false; }
    int tid = kthread_create("i2c-hid", i2c_hid_irq_thread, NULL, false);
    if (tid > 0) {
        hid_thread_started = true;
        return true;
    }
    return false;
}

bool i2c_hid_get_status(struct i2c_hid_status *out)
{
    if (out == NULL) { return false; }
    *out = hid_status;
    return hid_status.online;
}
