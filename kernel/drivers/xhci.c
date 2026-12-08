/*
 * EagleOS v0.13.0 Phase 13.1 — USB 3.0 xHCI Host Controller & Enumeration Driver
 * Supports PCI 0C:03:30 controllers including QEMU qemu-xhci (32-byte contexts)
 * and Intel Sunrise Point-LP 8086:9d2f (64-byte contexts, scratchpad buffers,
 * USBLEGSUP BIOS->OS handoff, and 18 USB 2.0/3.0 Root Hub ports).
 */
#include <eagleos/usb.h>
#include <eagleos/console.h>
#include <eagleos/errno.h>
#include <eagleos/pci.h>
#include <eagleos/pmm.h>
#include <eagleos/sched.h>
#include <eagleos/serial.h>
#include <eagleos/string.h>
#include <eagleos/vmm.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define XHCI_MMIO_MAP_SIZE   0x10000U /* 64 KiB covers Cap/Op/Run/DB + Intel xECP @ 0x8000 */
#define XHCI_MAX_SLOTS       32U
#define XHCI_MAX_PORTS       64U
#define XHCI_CMD_RING_TRBS   64U
#define XHCI_EV_RING_TRBS    128U
#define XHCI_EP0_RING_TRBS   64U

/* Operational Register Offsets (from op_base) */
#define XHCI_OP_USBCMD       0x00U
#define XHCI_OP_USBSTS       0x04U
#define XHCI_OP_PAGESIZE     0x08U
#define XHCI_OP_DNCTRL       0x14U
#define XHCI_OP_CRCR         0x18U
#define XHCI_OP_DCBAAP       0x30U
#define XHCI_OP_CONFIG       0x38U
#define XHCI_OP_PORTSC_BASE  0x400U

#define XHCI_CMD_RS          (1U << 0)
#define XHCI_CMD_HCRST       (1U << 1)
#define XHCI_CMD_INTE        (1U << 2)

#define XHCI_STS_HCH         (1U << 0)
#define XHCI_STS_HSE         (1U << 2)
#define XHCI_STS_EINT        (1U << 3)
#define XHCI_STS_CNR         (1U << 11)

/* PORTSC bits */
#define XHCI_PORTSC_CCS      (1U << 0)
#define XHCI_PORTSC_PED      (1U << 1)
#define XHCI_PORTSC_PR       (1U << 4)
#define XHCI_PORTSC_PP       (1U << 9)
#define XHCI_PORTSC_CSC      (1U << 17)
#define XHCI_PORTSC_PRC      (1U << 21)
#define XHCI_PORTSC_RW1C     0x00FE0000U
#define XHCI_PORTSC_PRESERVE 0x00000200U /* Preserve Port Power (PP), never set PED or RW1C */

/* Runtime Interrupter 0 Offsets (from rt_base + 0x20) */
#define XHCI_IR_IMAN         0x00U
#define XHCI_IR_IMOD         0x04U
#define XHCI_IR_ERSTSZ       0x08U
#define XHCI_IR_ERSTBA       0x10U
#define XHCI_IR_ERDP         0x18U

/* TRB Types */
#define TRB_TYPE_NORMAL         1U
#define TRB_TYPE_SETUP          2U
#define TRB_TYPE_DATA           3U
#define TRB_TYPE_STATUS         4U
#define TRB_TYPE_LINK           6U
#define TRB_TYPE_ENABLE_SLOT    9U
#define TRB_TYPE_DISABLE_SLOT   10U
#define TRB_TYPE_ADDRESS_DEV    11U
#define TRB_TYPE_CONFIG_EP      12U
#define TRB_TYPE_EVAL_CTX       13U
#define TRB_TYPE_RESET_EP       14U
#define TRB_TYPE_SET_TR_DEQ     16U
#define TRB_TYPE_NOOP_CMD       23U
#define TRB_TYPE_TRANSFER_EV    32U
#define TRB_TYPE_CMD_COMP_EV    33U
#define TRB_TYPE_PORT_CHG_EV    34U

/* TRB Completion Codes */
#define TRB_CC_SUCCESS          1U
#define TRB_CC_STALL            6U
#define TRB_CC_SHORT_PACKET     13U

#define TRB_CYCLE               (1U << 0)
#define TRB_LINK_TC             (1U << 1)
#define TRB_ISP                 (1U << 2)
#define TRB_IOC                 (1U << 5)
#define TRB_IDT                 (1U << 6)
#define TRB_DIR_IN              (1U << 16)
#define TRB_TYPE(t)             ((uint32_t)(t) << 10)
#define TRB_GET_TYPE(ctrl)      (((ctrl) >> 10) & 0x3FU)

struct xhci_trb {
    uint64_t param;
    uint32_t status;
    uint32_t control;
} __attribute__((packed));

struct xhci_erst_entry {
    uint64_t ring_base;
    uint32_t ring_size;
    uint32_t reserved;
} __attribute__((packed));

#define XHCI_MAX_INT_PIPES   8U
#define XHCI_INT_RING_TRBS   32U
#define XHCI_MAX_BULK_PIPES  8U
#define XHCI_BULK_RING_TRBS  64U
#define XHCI_BULK_DMA_PAGES  4U   /* 16 KiB contiguous DMA bounce buffer per pipe */
#define XHCI_BULK_DMA_BYTES  (XHCI_BULK_DMA_PAGES * PMM_PAGE_SIZE)

struct xhci_bulk_pipe {
    bool     active;
    uint8_t  slot_id;
    uint8_t  ep_addr;
    uint8_t  dci;
    bool     is_in;
    uint16_t max_packet;
    struct xhci_trb *ring;
    uint64_t ring_phys;
    uint32_t enq;
    uint8_t  pcs;
    uint8_t *buf;
    uint64_t buf_phys;
};

struct xhci_int_pipe {
    bool     active;
    uint8_t  slot_id;
    uint8_t  dci;
    uint16_t max_packet;
    struct xhci_trb *ring;
    uint64_t ring_phys;
    uint32_t enq;
    uint8_t  pcs;
    uint8_t *buf;
    uint64_t buf_phys;
    xhci_int_cb_t cb;
    void    *ctx;
};

struct xhci_slot_state {
    bool     active;
    uint8_t  slot_id;
    uint8_t  port_id;
    uint8_t  speed;
    uint8_t  configured_val;
    uint8_t  max_dci;
    void    *dev_ctx_virt;
    uint64_t dev_ctx_phys;
    struct xhci_trb *ep0_ring;
    uint64_t ep0_ring_phys;
    uint32_t ep0_enq;
    uint8_t  ep0_pcs;
};

struct xhci_state {
    struct xhci_controller_info info;
    volatile uint8_t *mmio;
    volatile uint8_t *op;
    volatile uint8_t *rt;
    volatile uint32_t *db;

    uint64_t *dcbaa;
    uint64_t  dcbaa_phys;

    uint64_t *scratch_arr;
    uint64_t  scratch_arr_phys;

    struct xhci_trb *cmd_ring;
    uint64_t cmd_ring_phys;
    uint32_t cmd_enq;
    uint8_t  cmd_pcs;

    struct xhci_trb *ev_ring;
    uint64_t ev_ring_phys;
    struct xhci_erst_entry *erst;
    uint64_t erst_phys;
    uint32_t ev_deq;
    uint8_t  ev_ccs;

    void    *input_ctx_virt;
    uint64_t input_ctx_phys;
    uint8_t *dma_buf_virt;
    uint64_t dma_buf_phys;

    uint8_t  port_proto[XHCI_MAX_PORTS + 1U]; /* 2 or 3 */
    struct xhci_slot_state slots[XHCI_MAX_SLOTS + 1U];
    struct xhci_int_pipe int_pipes[XHCI_MAX_INT_PIPES];
    struct xhci_bulk_pipe bulk_pipes[XHCI_MAX_BULK_PIPES];
    volatile uint32_t busy;
    volatile uint64_t port_change_mask;
    struct usb_device_info devices[USB_MAX_DEVICES];
    size_t   device_count;
};

static struct xhci_state g_xhci;
static bool xhci_verbose = false;

static void xhci_log(const char *msg)
{
    if (xhci_verbose) { console_write(msg); }
    else { serial_write(msg); }
}

static void xhci_log_hex32(uint32_t v)
{
    static const char hex[] = "0123456789abcdef";
    char buf[11];
    buf[0] = '0'; buf[1] = 'x';
    for (int i = 0; i < 8; i++) { buf[2 + i] = hex[(v >> (28 - i * 4)) & 0xFU]; }
    buf[10] = '\0';
    xhci_log(buf);
}

static void xhci_log_u32(uint32_t v)
{
    char rev[12], out[12];
    int n = 0;
    if (v == 0U) { xhci_log("0"); return; }
    while (v > 0U && n < 11) { rev[n++] = (char)('0' + (v % 10U)); v /= 10U; }
    for (int i = 0; i < n; i++) { out[i] = rev[n - 1 - i]; }
    out[n] = '\0';
    xhci_log(out);
}

static void xhci_delay_us(uint32_t us)
{
    for (uint32_t i = 0U; i < us; i++) {
        uint8_t dummy;
        __asm__ volatile ("inb $0x80, %0" : "=a"(dummy) : : "memory");
    }
}

static void xhci_delay_ms(uint32_t ms)
{
    for (uint32_t m = 0U; m < ms; m++) { xhci_delay_us(1000U); }
}

static inline uint32_t rd32(volatile const uint8_t *base, uint32_t off)
{
    return *(volatile const uint32_t *)(base + off);
}

static inline void wr32(volatile uint8_t *base, uint32_t off, uint32_t val)
{
    *(volatile uint32_t *)(base + off) = val;
}

static inline void wr64(volatile uint8_t *base, uint32_t off, uint64_t val)
{
    /* xHCI 1.2 spec section 5.5: 64-bit MMIO registers may be written as two 32-bit writes (lo then hi) */
    wr32(base, off, (uint32_t)(val & 0xFFFFFFFFULL));
    wr32(base, off + 4U, (uint32_t)(val >> 32));
}

static void pci_wake_d0(const struct pci_device *dev)
{
    uint16_t status = pci_read_config16(dev->bus, dev->slot, dev->func, 0x06U);
    if ((status & (1U << 4)) == 0U) { return; }
    uint8_t cap = (uint8_t)(pci_read_config16(dev->bus, dev->slot, dev->func, 0x34U) & 0xFCU);
    for (uint32_t hops = 0U; cap != 0U && hops < 48U; hops++) {
        uint16_t hdr = pci_read_config16(dev->bus, dev->slot, dev->func, cap);
        uint8_t cap_id = (uint8_t)(hdr & 0xFFU);
        uint8_t next = (uint8_t)((hdr >> 8) & 0xFCU);
        if (cap_id == 0x01U) {
            uint16_t pmcsr = pci_read_config16(dev->bus, dev->slot, dev->func, (uint8_t)(cap + 4U));
            if ((pmcsr & 0x0003U) != 0U) {
                pmcsr = (uint16_t)(pmcsr & ~0x0003U);
                pci_write_config16(dev->bus, dev->slot, dev->func, (uint8_t)(cap + 4U), pmcsr);
                xhci_delay_ms(10U);
            }
            return;
        }
        if (next == cap) { break; }
        cap = next;
    }
}


static uint32_t *ctx_ptr(void *base, size_t index);

static void xhci_lock(void)
{
    while (__atomic_exchange_n(&g_xhci.busy, 1U, __ATOMIC_ACQUIRE) != 0U) {
        if (sched_is_initialized()) { sched_yield(); }
        else { __asm__ volatile ("pause" ::: "memory"); }
    }
}

static void xhci_unlock(void)
{
    __atomic_store_n(&g_xhci.busy, 0U, __ATOMIC_RELEASE);
}

static void xhci_queue_int_trb_locked(struct xhci_int_pipe *p)
{
    if (p->enq >= XHCI_INT_RING_TRBS - 1U) {
        struct xhci_trb *link = &p->ring[XHCI_INT_RING_TRBS - 1U];
        link->param = p->ring_phys;
        link->status = 0U;
        link->control = TRB_TYPE(TRB_TYPE_LINK) | TRB_LINK_TC | (uint32_t)p->pcs;
        __asm__ volatile ("sfence" ::: "memory");
        p->enq = 0U;
        p->pcs ^= 1U;
    }

    uint32_t len = (p->max_packet > 64U) ? 64U : (uint32_t)p->max_packet;
    if (len == 0U) { len = 8U; }
    memset(p->buf, 0, len);

    struct xhci_trb *trb = &p->ring[p->enq++];
    trb->param = p->buf_phys;
    trb->status = len;
    __asm__ volatile ("sfence" ::: "memory");
    trb->control = TRB_TYPE(TRB_TYPE_NORMAL) | TRB_ISP | TRB_IOC | (uint32_t)p->pcs;
    __asm__ volatile ("sfence" ::: "memory");

    g_xhci.db[p->slot_id] = (uint32_t)p->dci;
}

static void xhci_dispatch_int_ev_locked(const struct xhci_trb *ev)
{
    uint8_t slot = (uint8_t)((ev->control >> 24) & 0xFFU);
    uint8_t dci  = (uint8_t)((ev->control >> 16) & 0x1FU);
    uint8_t cc   = (uint8_t)((ev->status >> 24) & 0xFFU);
    uint32_t res = ev->status & 0xFFFFFFU;

    for (size_t i = 0U; i < XHCI_MAX_INT_PIPES; i++) {
        struct xhci_int_pipe *p = &g_xhci.int_pipes[i];
        if (!p->active || p->slot_id != slot || p->dci != dci) { continue; }

        g_xhci.info.xfer_completed++;
        uint32_t req_len = (p->max_packet > 64U) ? 64U : (uint32_t)p->max_packet;
        if (req_len == 0U) { req_len = 8U; }
        uint32_t got = (req_len > res) ? (req_len - res) : 0U;

        uint8_t copy[64];
        bool ok = (cc == TRB_CC_SUCCESS || cc == TRB_CC_SHORT_PACKET) && got > 0U;
        if (ok) {
            __asm__ volatile ("lfence" ::: "memory");
            if (got > sizeof(copy)) { got = sizeof(copy); }
            memcpy(copy, p->buf, got);
        }

        /* Re-arm next Interrupt-IN TRB immediately before invoking callback */
        xhci_queue_int_trb_locked(p);

        if (ok && p->cb != NULL) {
            p->cb(slot, dci, copy, got, p->ctx);
        }
        return;
    }
}

/* ---- Event Ring Polling ---- */
static bool xhci_pop_event(struct xhci_trb *out)
{
    volatile struct xhci_trb *ev = &g_xhci.ev_ring[g_xhci.ev_deq];
    __asm__ volatile ("lfence" ::: "memory");
    uint32_t ctrl = ev->control;
    if ((ctrl & TRB_CYCLE) != (uint32_t)g_xhci.ev_ccs) {
        return false;
    }

    if (out != NULL) {
        out->param = ev->param;
        out->status = ev->status;
        out->control = ctrl;
    }

    g_xhci.ev_deq++;
    if (g_xhci.ev_deq >= XHCI_EV_RING_TRBS) {
        g_xhci.ev_deq = 0U;
        g_xhci.ev_ccs ^= 1U;
    }

    uint64_t new_erdp = g_xhci.ev_ring_phys + (uint64_t)g_xhci.ev_deq * sizeof(struct xhci_trb);
    volatile uint8_t *ir0 = g_xhci.rt + 0x20U;
    wr64(ir0, XHCI_IR_ERDP, new_erdp | (1ULL << 3)); /* EHB = 1 clears busy */
    wr32(g_xhci.op, XHCI_OP_USBSTS, XHCI_STS_EINT);
    return true;
}

static bool xhci_wait_event_dci(uint32_t want_type, uint8_t want_slot, uint8_t want_dci,
                                uint64_t want_trb_phys, uint32_t timeout_ms, struct xhci_trb *out)
{
    uint32_t waited_us = 0U;
    uint32_t limit_us = timeout_ms * 1000U;
    while (waited_us < limit_us) {
        struct xhci_trb ev;
        while (xhci_pop_event(&ev)) {
            uint32_t etype = TRB_GET_TYPE(ev.control);
            if (etype == want_type) {
                if (want_type == TRB_TYPE_CMD_COMP_EV) {
                    if (want_trb_phys == 0ULL || ev.param == want_trb_phys) {
                        g_xhci.info.cmd_completed++;
                        if (out != NULL) { *out = ev; }
                        return true;
                    }
                } else if (want_type == TRB_TYPE_TRANSFER_EV) {
                    uint8_t ev_slot = (uint8_t)((ev.control >> 24) & 0xFFU);
                    uint8_t ev_dci  = (uint8_t)((ev.control >> 16) & 0x1FU);
                    if ((want_slot == 0U || ev_slot == want_slot) &&
                        (want_dci == 0U || ev_dci == want_dci)) {
                        g_xhci.info.xfer_completed++;
                        if (out != NULL) { *out = ev; }
                        return true;
                    }
                    xhci_dispatch_int_ev_locked(&ev);
                }
            } else if (etype == TRB_TYPE_TRANSFER_EV) {
                xhci_dispatch_int_ev_locked(&ev);
            } else if (etype == TRB_TYPE_PORT_CHG_EV) {
                uint8_t p = (uint8_t)((ev.param >> 24) & 0xFFU);
                if (p >= 1U && p < 64U) {
                    __atomic_or_fetch(&g_xhci.port_change_mask, (1ULL << p), __ATOMIC_RELEASE);
                }
            }
        }
        xhci_delay_us(20U);
        waited_us += 20U;
    }
    return false;
}

static bool xhci_wait_event(uint32_t want_type, uint8_t want_slot, uint64_t want_trb_phys,
                            uint32_t timeout_ms, struct xhci_trb *out)
{
    uint8_t dci = (want_type == TRB_TYPE_TRANSFER_EV) ? 1U : 0U;
    return xhci_wait_event_dci(want_type, want_slot, dci, want_trb_phys, timeout_ms, out);
}

/* ---- Command Ring Submission ---- */
static uint64_t xhci_enqueue_cmd(uint64_t param, uint32_t status, uint32_t control)
{
    if (g_xhci.cmd_enq >= XHCI_CMD_RING_TRBS - 1U) {
        struct xhci_trb *link = &g_xhci.cmd_ring[XHCI_CMD_RING_TRBS - 1U];
        link->param = g_xhci.cmd_ring_phys;
        link->status = 0U;
        link->control = TRB_TYPE(TRB_TYPE_LINK) | TRB_LINK_TC | (uint32_t)g_xhci.cmd_pcs;
        __asm__ volatile ("sfence" ::: "memory");
        g_xhci.cmd_enq = 0U;
        g_xhci.cmd_pcs ^= 1U;
    }

    uint32_t idx = g_xhci.cmd_enq++;
    struct xhci_trb *trb = &g_xhci.cmd_ring[idx];
    trb->param = param;
    trb->status = status;
    __asm__ volatile ("sfence" ::: "memory");
    trb->control = (control & ~TRB_CYCLE) | (uint32_t)g_xhci.cmd_pcs;
    __asm__ volatile ("sfence" ::: "memory");

    return g_xhci.cmd_ring_phys + (uint64_t)idx * sizeof(struct xhci_trb);
}

static bool xhci_run_cmd(uint64_t param, uint32_t status, uint32_t control,
                         struct xhci_trb *ev_out, uint8_t *cc_out)
{
    uint64_t trb_phys = xhci_enqueue_cmd(param, status, control);
    g_xhci.db[0] = 0U; /* Ring Host Controller Command Doorbell */
    struct xhci_trb ev;
    if (!xhci_wait_event(TRB_TYPE_CMD_COMP_EV, 0U, trb_phys, 500U, &ev)) {
        if (cc_out != NULL) { *cc_out = 0U; }
        return false;
    }
    uint8_t cc = (uint8_t)((ev.status >> 24) & 0xFFU);
    if (ev_out != NULL) { *ev_out = ev; }
    if (cc_out != NULL) { *cc_out = cc; }
    return (cc == TRB_CC_SUCCESS);
}

/* ---- EP0 Control Transfer ---- */
static void xhci_ep0_push(struct xhci_slot_state *st, uint64_t param, uint32_t status, uint32_t control)
{
    if (st->ep0_enq >= XHCI_EP0_RING_TRBS - 1U) {
        struct xhci_trb *link = &st->ep0_ring[XHCI_EP0_RING_TRBS - 1U];
        link->param = st->ep0_ring_phys;
        link->status = 0U;
        link->control = TRB_TYPE(TRB_TYPE_LINK) | TRB_LINK_TC | (uint32_t)st->ep0_pcs;
        __asm__ volatile ("sfence" ::: "memory");
        st->ep0_enq = 0U;
        st->ep0_pcs ^= 1U;
    }
    struct xhci_trb *trb = &st->ep0_ring[st->ep0_enq++];
    trb->param = param;
    trb->status = status;
    __asm__ volatile ("sfence" ::: "memory");
    trb->control = (control & ~TRB_CYCLE) | (uint32_t)st->ep0_pcs;
}

static int xhci_control_xfer_locked(uint8_t slot_id, const struct usb_setup_packet *setup,
                                    void *data, uint16_t length)
{
    if (!g_xhci.info.online || setup == NULL || slot_id == 0U || slot_id > g_xhci.info.max_slots) {
        return -EINVAL;
    }
    struct xhci_slot_state *st = &g_xhci.slots[slot_id];
    if (!st->active || st->ep0_ring == NULL) { return -ENODEV; }
    if (length > 2048U) { return -EINVAL; }
    if (length > 0U && data == NULL) { return -EINVAL; }

    bool dir_in = (setup->bmRequestType & 0x80U) != 0U;
    uint32_t trt = 0U;
    if (length > 0U) {
        trt = dir_in ? 3U : 2U; /* 3=IN Data Stage, 2=OUT Data Stage */
        if (!dir_in) {
            memcpy(g_xhci.dma_buf_virt, data, length);
        } else {
            memset(g_xhci.dma_buf_virt, 0, length);
        }
    }

    uint64_t setup_raw = 0ULL;
    memcpy(&setup_raw, setup, sizeof(setup_raw));

    /* 1. Setup Stage TRB */
    xhci_ep0_push(st, setup_raw, 8U, TRB_TYPE(TRB_TYPE_SETUP) | TRB_IDT | (trt << 16));

    /* 2. Optional Data Stage TRB */
    if (length > 0U) {
        uint32_t dctrl = TRB_TYPE(TRB_TYPE_DATA) | (dir_in ? TRB_DIR_IN : 0U);
        xhci_ep0_push(st, g_xhci.dma_buf_phys, (uint32_t)length, dctrl);
    }

    /* 3. Status Stage TRB (direction opposite to Data Stage, or IN when no data) */
    uint32_t sctrl = TRB_TYPE(TRB_TYPE_STATUS) | TRB_IOC | ((length > 0U && dir_in) ? 0U : TRB_DIR_IN);
    xhci_ep0_push(st, 0ULL, 0U, sctrl);

    __asm__ volatile ("sfence" ::: "memory");
    g_xhci.db[slot_id] = 1U; /* Ring DCI 1 (EP0) */

    struct xhci_trb ev;
    if (!xhci_wait_event(TRB_TYPE_TRANSFER_EV, slot_id, 0ULL, 500U, &ev)) {
        return -ETIMEDOUT;
    }

    uint8_t cc = (uint8_t)((ev.status >> 24) & 0xFFU);
    if (cc != TRB_CC_SUCCESS && cc != TRB_CC_SHORT_PACKET) {
        return -EIO;
    }

    uint32_t residual = ev.status & 0xFFFFFFU;
    uint32_t xferred = (length > residual) ? ((uint32_t)length - residual) : 0U;
    if (length > 0U && dir_in) {
        __asm__ volatile ("lfence" ::: "memory");
        memcpy(data, g_xhci.dma_buf_virt, length);
    }
    return (int)xferred;
}

int xhci_control_xfer(uint8_t slot_id, const struct usb_setup_packet *setup,
                      void *data, uint16_t length)
{
    xhci_lock();
    int rc = xhci_control_xfer_locked(slot_id, setup, data, length);
    xhci_unlock();
    return rc;
}

int xhci_set_configuration(uint8_t slot_id, uint8_t config_value)
{
    if (!g_xhci.info.online || slot_id == 0U || slot_id > g_xhci.info.max_slots) {
        return -EINVAL;
    }
    struct xhci_slot_state *st = &g_xhci.slots[slot_id];
    if (!st->active) { return -ENODEV; }
    if (config_value == 0U) { config_value = 1U; }
    if (st->configured_val == config_value) { return 0; }

    struct usb_setup_packet req;
    req.bmRequestType = 0x00U;
    req.bRequest = 9U; /* SET_CONFIGURATION */
    req.wValue = config_value;
    req.wIndex = 0U;
    req.wLength = 0U;

    int rc = xhci_control_xfer(slot_id, &req, NULL, 0U);
    if (rc >= 0) { st->configured_val = config_value; return 0; }
    return rc;
}

static uint8_t compute_xhci_int_interval(uint8_t speed, uint8_t b_interval)
{
    if (speed == USB_SPEED_FULL || speed == USB_SPEED_LOW) {
        /* USB bInterval is in 1 ms frames (1..255); xHCI Interval is 125us * 2^val -> val in [3..10] */
        uint32_t ms = (b_interval == 0U) ? 8U : (uint32_t)b_interval;
        uint8_t exp = 3U; /* 1 ms */
        uint32_t cur = 1U;
        while (exp < 10U && (cur * 2U) <= ms) {
            cur *= 2U;
            exp++;
        }
        return exp;
    }
    /* High/SuperSpeed: bInterval is 1..16 -> xHCI Interval = bInterval - 1 */
    if (b_interval <= 1U) { return 0U; }
    if (b_interval > 16U) { return 15U; }
    return (uint8_t)(b_interval - 1U);
}

int xhci_open_int_in(uint8_t slot_id, uint8_t ep_addr, uint16_t max_packet,
                     uint8_t interval, xhci_int_cb_t cb, void *ctx)
{
    if (!g_xhci.info.online || slot_id == 0U || slot_id > g_xhci.info.max_slots || cb == NULL) {
        return -EINVAL;
    }
    if ((ep_addr & 0x80U) == 0U) { return -EINVAL; }
    uint8_t ep_num = ep_addr & 0x0FU;
    if (ep_num == 0U || ep_num > 15U) { return -EINVAL; }
    uint8_t dci = (uint8_t)(ep_num * 2U + 1U);

    xhci_lock();
    struct xhci_slot_state *st = &g_xhci.slots[slot_id];
    if (!st->active) { xhci_unlock(); return -ENODEV; }

    int p_idx = -1;
    for (size_t i = 0U; i < XHCI_MAX_INT_PIPES; i++) {
        if (!g_xhci.int_pipes[i].active) { p_idx = (int)i; break; }
    }
    if (p_idx < 0) { xhci_unlock(); return -ENOMEM; }

    struct xhci_trb *ring = (struct xhci_trb *)pmm_alloc_page();
    uint8_t *buf = (uint8_t *)pmm_alloc_page();
    if (ring == NULL || buf == NULL) {
        if (ring != NULL) { (void)pmm_free_page(ring); }
        if (buf != NULL)  { (void)pmm_free_page(buf); }
        xhci_unlock();
        return -ENOMEM;
    }

    uint64_t ring_phys = pmm_virt_to_phys(ring);
    uint64_t buf_phys  = pmm_virt_to_phys(buf);
    if (max_packet == 0U) { max_packet = 8U; }
    if (max_packet > 64U) { max_packet = 64U; }

    /* Build Input Context for Configure Endpoint command */
    memset(g_xhci.input_ctx_virt, 0, PMM_PAGE_SIZE);
    uint32_t *icc  = ctx_ptr(g_xhci.input_ctx_virt, 0U);
    uint32_t *sctx = ctx_ptr(g_xhci.input_ctx_virt, 1U);
    uint32_t *epc  = ctx_ptr(g_xhci.input_ctx_virt, 1U + (size_t)dci);

    /* Copy existing Slot Context from Output Device Context and raise Context Entries */
    memcpy(sctx, st->dev_ctx_virt, g_xhci.info.context_size);
    uint8_t new_max_dci = (dci > st->max_dci) ? dci : st->max_dci;
    sctx[0] = (sctx[0] & ~(0x1FU << 27)) | ((uint32_t)new_max_dci << 27);

    icc[1] = (1U << 0) | (1U << dci); /* Add Slot Context + Interrupt-IN Endpoint Context */

    uint8_t xhci_iv = compute_xhci_int_interval(st->speed, interval);
    epc[0] = ((uint32_t)xhci_iv << 16);
    epc[1] = (3U << 1) | (7U << 3) | ((uint32_t)max_packet << 16); /* CErr=3, EPType=7 (Int IN) */
    epc[2] = (uint32_t)((ring_phys & 0xFFFFFFFFULL) | 1ULL);       /* DCS = 1 */
    epc[3] = (uint32_t)(ring_phys >> 32);
    epc[4] = (uint32_t)max_packet | ((uint32_t)max_packet << 16);  /* AvgTRBLen + MaxESITLo */

    __asm__ volatile ("sfence" ::: "memory");
    uint8_t cc = 0U;
    bool ok = xhci_run_cmd(g_xhci.input_ctx_phys, 0U,
                           TRB_TYPE(TRB_TYPE_CONFIG_EP) | ((uint32_t)slot_id << 24),
                           NULL, &cc);
    if (!ok) {
        (void)pmm_free_page(ring);
        (void)pmm_free_page(buf);
        xhci_unlock();
        return -EIO;
    }

    st->max_dci = new_max_dci;
    struct xhci_int_pipe *p = &g_xhci.int_pipes[p_idx];
    memset(p, 0, sizeof(*p));
    p->active     = true;
    p->slot_id    = slot_id;
    p->dci        = dci;
    p->max_packet = max_packet;
    p->ring       = ring;
    p->ring_phys  = ring_phys;
    p->enq        = 0U;
    p->pcs        = 1U;
    p->buf        = buf;
    p->buf_phys   = buf_phys;
    p->cb         = cb;
    p->ctx        = ctx;

    /* Arm the first Interrupt-IN transfer TRB immediately */
    xhci_queue_int_trb_locked(p);

    xhci_unlock();
    return (int)dci;
}

size_t xhci_poll_events(void)
{
    if (!g_xhci.info.online) { return 0U; }
    /* Lock-free fast-path: single cached RAM read when Event Ring is idle! */
    volatile struct xhci_trb *ev = &g_xhci.ev_ring[g_xhci.ev_deq];
    __asm__ volatile ("lfence" ::: "memory");
    if ((ev->control & TRB_CYCLE) != (uint32_t)g_xhci.ev_ccs) {
        return 0U;
    }

    xhci_lock();
    size_t handled = 0U;
    struct xhci_trb item;
    while (handled < 32U && xhci_pop_event(&item)) {
        uint32_t et = TRB_GET_TYPE(item.control);
        if (et == TRB_TYPE_TRANSFER_EV) {
            xhci_dispatch_int_ev_locked(&item);
        } else if (et == TRB_TYPE_PORT_CHG_EV) {
            uint8_t p = (uint8_t)((item.param >> 24) & 0xFFU);
            if (p >= 1U && p < 64U) {
                __atomic_or_fetch(&g_xhci.port_change_mask, (1ULL << p), __ATOMIC_RELEASE);
            }
        }
        handled++;
    }
    xhci_unlock();
    return handled;
}



static struct xhci_bulk_pipe *find_bulk_pipe_locked(uint8_t slot_id, uint8_t dci)
{
    for (size_t i = 0U; i < XHCI_MAX_BULK_PIPES; i++) {
        if (g_xhci.bulk_pipes[i].active &&
            g_xhci.bulk_pipes[i].slot_id == slot_id &&
            g_xhci.bulk_pipes[i].dci == dci) {
            return &g_xhci.bulk_pipes[i];
        }
    }
    return NULL;
}

int xhci_open_bulk(uint8_t slot_id, uint8_t ep_addr, uint16_t max_packet)
{
    if (!g_xhci.info.online || slot_id == 0U || slot_id > g_xhci.info.max_slots) {
        return -EINVAL;
    }
    uint8_t ep_num = ep_addr & 0x0FU;
    if (ep_num == 0U || ep_num > 15U) { return -EINVAL; }
    bool is_in = (ep_addr & 0x80U) != 0U;
    uint8_t dci = (uint8_t)(ep_num * 2U + (is_in ? 1U : 0U));

    xhci_lock();
    struct xhci_slot_state *st = &g_xhci.slots[slot_id];
    if (!st->active) { xhci_unlock(); return -ENODEV; }

    struct xhci_bulk_pipe *existing = find_bulk_pipe_locked(slot_id, dci);
    if (existing != NULL) {
        xhci_unlock();
        return (int)dci;
    }

    int p_idx = -1;
    for (size_t i = 0U; i < XHCI_MAX_BULK_PIPES; i++) {
        if (!g_xhci.bulk_pipes[i].active) { p_idx = (int)i; break; }
    }
    if (p_idx < 0) { xhci_unlock(); return -ENOMEM; }

    struct xhci_trb *ring = (struct xhci_trb *)pmm_alloc_page();
    uint8_t *buf = (uint8_t *)pmm_alloc_contiguous_low32(XHCI_BULK_DMA_PAGES);
    if (ring == NULL || buf == NULL) {
        if (ring != NULL) { (void)pmm_free_page(ring); }
        if (buf != NULL)  { pmm_free_contiguous(buf, XHCI_BULK_DMA_PAGES); }
        xhci_unlock();
        return -ENOMEM;
    }

    uint64_t ring_phys = pmm_virt_to_phys(ring);
    uint64_t buf_phys  = pmm_virt_to_phys(buf);
    if (max_packet == 0U) {
        max_packet = (st->speed >= USB_SPEED_SUPER) ? 1024U :
                     ((st->speed == USB_SPEED_HIGH) ? 512U : 64U);
    }

    memset(g_xhci.input_ctx_virt, 0, PMM_PAGE_SIZE);
    uint32_t *icc  = ctx_ptr(g_xhci.input_ctx_virt, 0U);
    uint32_t *sctx = ctx_ptr(g_xhci.input_ctx_virt, 1U);
    uint32_t *epc  = ctx_ptr(g_xhci.input_ctx_virt, 1U + (size_t)dci);

    memcpy(sctx, st->dev_ctx_virt, g_xhci.info.context_size);
    uint8_t new_max_dci = (dci > st->max_dci) ? dci : st->max_dci;
    sctx[0] = (sctx[0] & ~(0x1FU << 27)) | ((uint32_t)new_max_dci << 27);

    icc[1] = (1U << 0) | (1U << dci);

    uint32_t ep_type = is_in ? 6U : 2U; /* 6 = Bulk IN, 2 = Bulk OUT */
    epc[0] = 0U;
    epc[1] = (3U << 1) | (ep_type << 3) | ((uint32_t)max_packet << 16);
    epc[2] = (uint32_t)((ring_phys & 0xFFFFFFFFULL) | 1ULL);
    epc[3] = (uint32_t)(ring_phys >> 32);
    epc[4] = 3072U;

    __asm__ volatile ("sfence" ::: "memory");
    uint8_t cc = 0U;
    bool ok = xhci_run_cmd(g_xhci.input_ctx_phys, 0U,
                           TRB_TYPE(TRB_TYPE_CONFIG_EP) | ((uint32_t)slot_id << 24),
                           NULL, &cc);
    if (!ok) {
        (void)pmm_free_page(ring);
        pmm_free_contiguous(buf, XHCI_BULK_DMA_PAGES);
        xhci_unlock();
        return -EIO;
    }

    st->max_dci = new_max_dci;
    struct xhci_bulk_pipe *p = &g_xhci.bulk_pipes[p_idx];
    memset(p, 0, sizeof(*p));
    p->active     = true;
    p->slot_id    = slot_id;
    p->ep_addr    = ep_addr;
    p->dci        = dci;
    p->is_in      = is_in;
    p->max_packet = max_packet;
    p->ring       = ring;
    p->ring_phys  = ring_phys;
    p->enq        = 0U;
    p->pcs        = 1U;
    p->buf        = buf;
    p->buf_phys   = buf_phys;

    xhci_unlock();
    return (int)dci;
}

int xhci_bulk_xfer(uint8_t slot_id, uint8_t dci, void *buf, size_t len, uint32_t timeout_ms)
{
    if (!g_xhci.info.online || slot_id == 0U || slot_id > g_xhci.info.max_slots || dci < 2U) {
        return -EINVAL;
    }
    if (len == 0U) { return 0; }
    if (buf == NULL) { return -EINVAL; }
    if (timeout_ms == 0U) { timeout_ms = 2000U; }

    xhci_lock();
    struct xhci_bulk_pipe *p = find_bulk_pipe_locked(slot_id, dci);
    if (p == NULL) { xhci_unlock(); return -ENODEV; }

    uint8_t *io = (uint8_t *)buf;
    size_t done = 0U;

    while (done < len) {
        size_t chunk = len - done;
        if (chunk > XHCI_BULK_DMA_BYTES) { chunk = XHCI_BULK_DMA_BYTES; }

        if (!p->is_in) {
            memcpy(p->buf, io + done, chunk);
        }

        if (p->enq >= XHCI_BULK_RING_TRBS - 1U) {
            struct xhci_trb *link = &p->ring[XHCI_BULK_RING_TRBS - 1U];
            link->param = p->ring_phys;
            link->status = 0U;
            link->control = TRB_TYPE(TRB_TYPE_LINK) | TRB_LINK_TC | (uint32_t)p->pcs;
            __asm__ volatile ("sfence" ::: "memory");
            p->enq = 0U;
            p->pcs ^= 1U;
        }

        struct xhci_trb *trb = &p->ring[p->enq++];
        trb->param = p->buf_phys;
        trb->status = (uint32_t)chunk;
        __asm__ volatile ("sfence" ::: "memory");
        uint32_t ctrl = TRB_TYPE(TRB_TYPE_NORMAL) | TRB_IOC | (p->is_in ? TRB_ISP : 0U);
        trb->control = ctrl | (uint32_t)p->pcs;
        __asm__ volatile ("sfence" ::: "memory");

        g_xhci.db[slot_id] = (uint32_t)dci;

        struct xhci_trb ev;
        if (!xhci_wait_event_dci(TRB_TYPE_TRANSFER_EV, slot_id, dci, 0ULL, timeout_ms, &ev)) {
            xhci_unlock();
            return -ETIMEDOUT;
        }

        uint8_t cc = (uint8_t)((ev.status >> 24) & 0xFFU);
        if (cc == TRB_CC_STALL) {
            xhci_unlock();
            return -EPIPE;
        }
        if (cc != TRB_CC_SUCCESS && cc != TRB_CC_SHORT_PACKET) {
            xhci_unlock();
            return -EIO;
        }

        uint32_t residual = ev.status & 0xFFFFFFU;
        size_t got = (chunk > (size_t)residual) ? (chunk - (size_t)residual) : 0U;
        if (p->is_in && got > 0U) {
            __asm__ volatile ("lfence" ::: "memory");
            memcpy(io + done, p->buf, got);
        }
        done += got;
        if (cc == TRB_CC_SHORT_PACKET || got < chunk) {
            break;
        }
    }

    xhci_unlock();
    return (int)done;
}

int xhci_clear_bulk_halt(uint8_t slot_id, uint8_t dci)
{
    if (!g_xhci.info.online || slot_id == 0U || slot_id > g_xhci.info.max_slots || dci < 2U) {
        return -EINVAL;
    }

    xhci_lock();
    struct xhci_bulk_pipe *p = find_bulk_pipe_locked(slot_id, dci);
    if (p == NULL) { xhci_unlock(); return -ENODEV; }

    (void)xhci_run_cmd(0ULL, 0U,
                       TRB_TYPE(TRB_TYPE_RESET_EP) | ((uint32_t)slot_id << 24) | ((uint32_t)dci << 16),
                       NULL, NULL);

    struct usb_setup_packet clr;
    clr.bmRequestType = 0x02U;
    clr.bRequest = 1U;
    clr.wValue = 0U;
    clr.wIndex = p->ep_addr;
    clr.wLength = 0U;
    (void)xhci_control_xfer_locked(slot_id, &clr, NULL, 0U);

    uint64_t deq = p->ring_phys + (uint64_t)p->enq * sizeof(struct xhci_trb);
    (void)xhci_run_cmd(deq | (uint64_t)p->pcs, 0U,
                       TRB_TYPE(TRB_TYPE_SET_TR_DEQ) | ((uint32_t)slot_id << 24) | ((uint32_t)dci << 16),
                       NULL, NULL);

    xhci_unlock();
    return 0;
}

/* ---- Context Helpers (dynamically handles 32-byte and 64-byte contexts!) ---- */
static uint32_t *ctx_ptr(void *base, size_t index)
{
    return (uint32_t *)((uint8_t *)base + index * (size_t)g_xhci.info.context_size);
}

static uint16_t default_ep0_mps(uint8_t speed)
{
    if (speed == USB_SPEED_LOW)  { return 8U; }
    if (speed == USB_SPEED_FULL) { return 8U; }
    if (speed == USB_SPEED_HIGH) { return 64U; }
    return 512U; /* SuperSpeed / SuperSpeed+ */
}

/* ---- Descriptor Parsers ---- */
void usb_parse_config_descriptor(const uint8_t *buf, size_t len, struct usb_device_info *dev)
{
    if (buf == NULL || len < 9U || dev == NULL) { return; }
    dev->config_value = buf[5];
    dev->iface_count = 0U;
    dev->ep_count = 0U;

    uint8_t cur_iface = 0U;
    size_t pos = 0U;
    while (pos + 2U <= len) {
        uint8_t dlen = buf[pos];
        uint8_t dtype = buf[pos + 1U];
        if (dlen < 2U || pos + (size_t)dlen > len) { break; }

        if (dtype == USB_DESC_INTERFACE && dlen >= 9U) {
            cur_iface = buf[pos + 2U];
            if (dev->iface_count < USB_MAX_INTERFACES) {
                struct usb_interface_info *ifc = &dev->ifaces[dev->iface_count++];
                ifc->iface_num = buf[pos + 2U];
                ifc->alt_setting = buf[pos + 3U];
                ifc->num_endpoints = buf[pos + 4U];
                ifc->class_code = buf[pos + 5U];
                ifc->subclass = buf[pos + 6U];
                ifc->protocol = buf[pos + 7U];
            }
        } else if (dtype == USB_DESC_ENDPOINT && dlen >= 7U) {
            if (dev->ep_count < USB_MAX_ENDPOINTS) {
                struct usb_endpoint_info *ep = &dev->eps[dev->ep_count++];
                ep->address = buf[pos + 2U];
                ep->attributes = buf[pos + 3U];
                ep->max_packet = (uint16_t)buf[pos + 4U] | ((uint16_t)buf[pos + 5U] << 8);
                ep->interval = buf[pos + 6U];
                ep->iface_num = cur_iface;
            }
        }
        pos += (size_t)dlen;
    }
}

static void fetch_usb_string_locked(uint8_t slot_id, uint8_t str_idx, char *out, size_t cap)
{
    if (out == NULL || cap == 0U) { return; }
    out[0] = '\0';
    if (str_idx == 0U) { return; }

    struct usb_setup_packet req;
    req.bmRequestType = 0x80U;
    req.bRequest = 6U;
    req.wValue = (uint16_t)((USB_DESC_STRING << 8) | str_idx);
    req.wIndex = 0x0409U;
    req.wLength = 64U;

    uint8_t raw[64];
    memset(raw, 0, sizeof(raw));
    if (xhci_control_xfer_locked(slot_id, &req, raw, sizeof(raw)) < 2) { return; }
    uint8_t blen = raw[0];
    if (blen < 2U || raw[1] != USB_DESC_STRING) { return; }
    if (blen > sizeof(raw)) { blen = (uint8_t)sizeof(raw); }

    size_t o = 0U;
    for (size_t i = 2U; i + 1U < (size_t)blen && o + 1U < cap; i += 2U) {
        uint16_t ch = (uint16_t)raw[i] | ((uint16_t)raw[i + 1U] << 8);
        if (ch >= 0x20U && ch <= 0x7EU) {
            out[o++] = (char)ch;
        }
    }
    out[o] = '\0';
}

static void xhci_close_slot_pipes_locked(uint8_t slot_id)
{
    for (size_t i = 0U; i < XHCI_MAX_INT_PIPES; i++) {
        struct xhci_int_pipe *p = &g_xhci.int_pipes[i];
        if (p->active && p->slot_id == slot_id) {
            p->active = false;
            p->cb = NULL;
            if (p->ring != NULL) { (void)pmm_free_page(p->ring); p->ring = NULL; }
            if (p->buf != NULL)  { (void)pmm_free_page(p->buf);  p->buf  = NULL; }
        }
    }
    for (size_t i = 0U; i < XHCI_MAX_BULK_PIPES; i++) {
        struct xhci_bulk_pipe *p = &g_xhci.bulk_pipes[i];
        if (p->active && p->slot_id == slot_id) {
            p->active = false;
            if (p->ring != NULL) { (void)pmm_free_page(p->ring); p->ring = NULL; }
            if (p->buf != NULL)  { pmm_free_contiguous(p->buf, XHCI_BULK_DMA_PAGES); p->buf = NULL; }
        }
    }
}

void xhci_close_slot_pipes(uint8_t slot_id)
{
    if (!g_xhci.info.online || slot_id == 0U) { return; }
    xhci_lock();
    xhci_close_slot_pipes_locked(slot_id);
    xhci_unlock();
}

static void xhci_disable_slot_locked(uint8_t slot_id)
{
    if (slot_id == 0U || slot_id > g_xhci.info.max_slots) { return; }
    xhci_close_slot_pipes_locked(slot_id);

    struct xhci_slot_state *st = &g_xhci.slots[slot_id];
    if (st->active) {
        (void)xhci_run_cmd(0ULL, 0U,
                           TRB_TYPE(TRB_TYPE_DISABLE_SLOT) | ((uint32_t)slot_id << 24),
                           NULL, NULL);
        g_xhci.dcbaa[slot_id] = 0ULL;
        if (st->dev_ctx_virt != NULL) { (void)pmm_free_page(st->dev_ctx_virt); }
        if (st->ep0_ring != NULL)     { (void)pmm_free_page(st->ep0_ring); }
        memset(st, 0, sizeof(*st));
    }

    for (size_t i = 0U; i < g_xhci.device_count; i++) {
        if (g_xhci.devices[i].slot_id == slot_id) {
            for (size_t j = i; j + 1U < g_xhci.device_count; j++) {
                g_xhci.devices[j] = g_xhci.devices[j + 1U];
            }
            g_xhci.device_count--;
            memset(&g_xhci.devices[g_xhci.device_count], 0, sizeof(g_xhci.devices[0]));
            break;
        }
    }
}

void xhci_disable_slot(uint8_t slot_id)
{
    if (!g_xhci.info.online || slot_id == 0U) { return; }
    xhci_lock();
    xhci_disable_slot_locked(slot_id);
    xhci_unlock();
}

int xhci_configure_hub_slot(uint8_t slot_id, uint8_t num_ports, bool multi_tt)
{
    if (!g_xhci.info.online || slot_id == 0U || slot_id > g_xhci.info.max_slots) {
        return -EINVAL;
    }
    xhci_lock();
    struct xhci_slot_state *st = &g_xhci.slots[slot_id];
    if (!st->active) { xhci_unlock(); return -ENODEV; }

    memset(g_xhci.input_ctx_virt, 0, PMM_PAGE_SIZE);
    uint32_t *icc  = ctx_ptr(g_xhci.input_ctx_virt, 0U);
    uint32_t *sctx = ctx_ptr(g_xhci.input_ctx_virt, 1U);

    memcpy(sctx, st->dev_ctx_virt, g_xhci.info.context_size);
    icc[1] = (1U << 0);

    sctx[0] |= (1U << 26);
    if (multi_tt && st->speed == USB_SPEED_HIGH) {
        sctx[0] |= (1U << 25);
    }
    sctx[1] = (sctx[1] & 0x00FFFFFFU) | ((uint32_t)num_ports << 24);
    if (st->speed == USB_SPEED_HIGH) {
        sctx[2] = (sctx[2] & ~(3U << 16)) | (3U << 16);
    }

    __asm__ volatile ("sfence" ::: "memory");
    uint8_t cc = 0U;
    bool ok = xhci_run_cmd(g_xhci.input_ctx_phys, 0U,
                           TRB_TYPE(TRB_TYPE_CONFIG_EP) | ((uint32_t)slot_id << 24),
                           NULL, &cc);
    xhci_unlock();
    return ok ? 0 : -EIO;
}

static uint8_t xhci_enumerate_device_locked(uint8_t root_port, uint32_t route_string,
                                            uint8_t depth, uint8_t speed,
                                            uint8_t tt_hub_slot, uint8_t tt_port,
                                            uint8_t parent_hub_slot, uint8_t hub_port)
{
    if (g_xhci.device_count >= USB_MAX_DEVICES) { return 0U; }

    struct xhci_trb ev;
    uint8_t cc = 0U;
    if (!xhci_run_cmd(0ULL, 0U, TRB_TYPE(TRB_TYPE_ENABLE_SLOT), &ev, &cc)) {
        return 0U;
    }
    uint8_t slot_id = (uint8_t)((ev.control >> 24) & 0xFFU);
    if (slot_id == 0U || slot_id > g_xhci.info.max_slots) { return 0U; }

    void *dev_ctx = pmm_alloc_page();
    struct xhci_trb *ep0_ring = (struct xhci_trb *)pmm_alloc_page();
    if (dev_ctx == NULL || ep0_ring == NULL) {
        if (dev_ctx != NULL) { (void)pmm_free_page(dev_ctx); }
        if (ep0_ring != NULL) { (void)pmm_free_page(ep0_ring); }
        (void)xhci_run_cmd(0ULL, 0U, TRB_TYPE(TRB_TYPE_DISABLE_SLOT) | ((uint32_t)slot_id << 24), NULL, NULL);
        return 0U;
    }

    uint64_t dev_ctx_phys = pmm_virt_to_phys(dev_ctx);
    uint64_t ep0_phys = pmm_virt_to_phys(ep0_ring);
    g_xhci.dcbaa[slot_id] = dev_ctx_phys;

    struct xhci_slot_state *st = &g_xhci.slots[slot_id];
    memset(st, 0, sizeof(*st));
    st->active = true;
    st->slot_id = slot_id;
    st->port_id = root_port;
    st->speed = speed;
    st->dev_ctx_virt = dev_ctx;
    st->dev_ctx_phys = dev_ctx_phys;
    st->ep0_ring = ep0_ring;
    st->ep0_ring_phys = ep0_phys;
    st->ep0_enq = 0U;
    st->ep0_pcs = 1U;
    st->max_dci = 1U;

    memset(g_xhci.input_ctx_virt, 0, PMM_PAGE_SIZE);
    uint32_t *icc  = ctx_ptr(g_xhci.input_ctx_virt, 0U);
    uint32_t *sctx = ctx_ptr(g_xhci.input_ctx_virt, 1U);
    uint32_t *ep0  = ctx_ptr(g_xhci.input_ctx_virt, 2U);

    uint16_t mps0 = default_ep0_mps(speed);
    icc[1] = (1U << 0) | (1U << 1);
    sctx[0] = (1U << 27) | ((uint32_t)speed << 20) | (route_string & 0xFFFFFU);
    sctx[1] = (uint32_t)root_port << 16;
    if (tt_hub_slot != 0U && (speed == USB_SPEED_LOW || speed == USB_SPEED_FULL)) {
        sctx[2] = (uint32_t)tt_hub_slot | ((uint32_t)tt_port << 8);
    }
    ep0[1] = (3U << 1) | (4U << 3) | ((uint32_t)mps0 << 16);
    ep0[2] = (uint32_t)((ep0_phys & 0xFFFFFFFFULL) | 1ULL);
    ep0[3] = (uint32_t)(ep0_phys >> 32);
    ep0[4] = 8U;

    __asm__ volatile ("sfence" ::: "memory");
    if (!xhci_run_cmd(g_xhci.input_ctx_phys, 0U,
                      TRB_TYPE(TRB_TYPE_ADDRESS_DEV) | ((uint32_t)slot_id << 24),
                      &ev, &cc)) {
        xhci_disable_slot_locked(slot_id);
        return 0U;
    }

    xhci_delay_ms(5U);

    struct usb_setup_packet gdev;
    gdev.bmRequestType = 0x80U;
    gdev.bRequest = 6U;
    gdev.wValue = (uint16_t)(USB_DESC_DEVICE << 8);
    gdev.wIndex = 0U;
    gdev.wLength = 8U;

    uint8_t dev_desc[18];
    memset(dev_desc, 0, sizeof(dev_desc));
    if (xhci_control_xfer_locked(slot_id, &gdev, dev_desc, 8U) < 0) {
        xhci_disable_slot_locked(slot_id);
        return 0U;
    }

    uint16_t real_mps0 = (speed >= USB_SPEED_SUPER)
                             ? (uint16_t)(1U << (dev_desc[7] & 0x0FU))
                             : (uint16_t)dev_desc[7];
    if (real_mps0 >= 8U && real_mps0 <= 512U && real_mps0 != mps0) {
        memset(g_xhci.input_ctx_virt, 0, PMM_PAGE_SIZE);
        icc[1] = (1U << 1);
        ep0[1] = (3U << 1) | (4U << 3) | ((uint32_t)real_mps0 << 16);
        __asm__ volatile ("sfence" ::: "memory");
        (void)xhci_run_cmd(g_xhci.input_ctx_phys, 0U,
                           TRB_TYPE(TRB_TYPE_EVAL_CTX) | ((uint32_t)slot_id << 24),
                           NULL, NULL);
        mps0 = real_mps0;
    }

    gdev.wLength = 18U;
    if (xhci_control_xfer_locked(slot_id, &gdev, dev_desc, 18U) < 0) {
        xhci_disable_slot_locked(slot_id);
        return 0U;
    }

    uint8_t proto = g_xhci.port_proto[root_port];
    if (proto == 0U) { proto = (speed >= USB_SPEED_SUPER) ? 3U : 2U; }

    struct usb_device_info *d = &g_xhci.devices[g_xhci.device_count++];
    memset(d, 0, sizeof(*d));
    d->present         = true;
    d->slot_id         = slot_id;
    d->port_id         = root_port;
    d->parent_hub_slot = parent_hub_slot;
    d->hub_port        = hub_port;
    d->depth           = depth;
    d->route_string    = route_string;
    d->speed           = speed;
    d->proto_major     = proto;
    d->bcd_usb         = (uint16_t)dev_desc[2] | ((uint16_t)dev_desc[3] << 8);
    d->dev_class       = dev_desc[4];
    d->dev_subclass    = dev_desc[5];
    d->dev_protocol    = dev_desc[6];
    d->max_packet0     = (uint8_t)(mps0 > 255U ? 255U : mps0);
    d->vendor_id       = (uint16_t)dev_desc[8] | ((uint16_t)dev_desc[9] << 8);
    d->product_id      = (uint16_t)dev_desc[10] | ((uint16_t)dev_desc[11] << 8);

    struct usb_setup_packet gcfg;
    gcfg.bmRequestType = 0x80U;
    gcfg.bRequest = 6U;
    gcfg.wValue = (uint16_t)(USB_DESC_CONFIG << 8);
    gcfg.wIndex = 0U;
    gcfg.wLength = 9U;

    uint8_t cfg_buf[1024];
    memset(cfg_buf, 0, sizeof(cfg_buf));
    if (xhci_control_xfer_locked(slot_id, &gcfg, cfg_buf, 9U) >= 0) {
        uint16_t tot = (uint16_t)cfg_buf[2] | ((uint16_t)cfg_buf[3] << 8);
        if (tot > sizeof(cfg_buf)) { tot = (uint16_t)sizeof(cfg_buf); }
        if (tot >= 9U) {
            gcfg.wLength = tot;
            if (xhci_control_xfer_locked(slot_id, &gcfg, cfg_buf, tot) >= 0) {
                usb_parse_config_descriptor(cfg_buf, tot, d);
            }
        }
    }

    fetch_usb_string_locked(slot_id, dev_desc[14], d->manufacturer, sizeof(d->manufacturer));
    fetch_usb_string_locked(slot_id, dev_desc[15], d->product, sizeof(d->product));

    xhci_log("  [xhci] ");
    if (parent_hub_slot != 0U) {
        xhci_log("Hub"); xhci_log_u32(parent_hub_slot);
        xhci_log(".P"); xhci_log_u32(hub_port);
    } else {
        xhci_log("Port "); xhci_log_u32(root_port);
    }
    xhci_log(" ("); xhci_log(usb_speed_name(speed));
    xhci_log(") slot="); xhci_log_u32(slot_id);
    xhci_log(" VID:PID="); xhci_log_hex32(((uint32_t)d->vendor_id << 16) | d->product_id);
    if (d->product[0] != '\0') { xhci_log(" "); xhci_log(d->product); }
    xhci_log("\n");
    return slot_id;
}

static uint8_t xhci_enumerate_root_port_locked(uint8_t port_id)
{
    uint32_t port_off = XHCI_OP_PORTSC_BASE + (uint32_t)(port_id - 1U) * 0x10U;
    uint32_t sc = rd32(g_xhci.op, port_off);
    if ((sc & XHCI_PORTSC_CCS) == 0U) { return 0U; }

    uint8_t proto = g_xhci.port_proto[port_id];
    if (proto == 0U) { proto = 2U; }

    if (proto != 3U || (sc & XHCI_PORTSC_PED) == 0U) {
        wr32(g_xhci.op, port_off, (sc & XHCI_PORTSC_PRESERVE) | XHCI_PORTSC_PR);
        bool reset_done = false;
        for (uint32_t ms = 0U; ms < 150U; ms++) {
            sc = rd32(g_xhci.op, port_off);
            if ((sc & XHCI_PORTSC_PR) == 0U && (sc & XHCI_PORTSC_PRC) != 0U) {
                reset_done = true;
                break;
            }
            xhci_delay_ms(1U);
        }
        wr32(g_xhci.op, port_off, (sc & XHCI_PORTSC_PRESERVE) | XHCI_PORTSC_RW1C);
        if (!reset_done) { return 0U; }
        xhci_delay_ms(15U);
        sc = rd32(g_xhci.op, port_off);
    } else {
        wr32(g_xhci.op, port_off, (sc & XHCI_PORTSC_PRESERVE) | XHCI_PORTSC_RW1C);
        sc = rd32(g_xhci.op, port_off);
    }

    if ((sc & XHCI_PORTSC_PED) == 0U) { return 0U; }
    uint8_t speed = (uint8_t)((sc >> 10) & 0x0FU);
    if (speed == 0U) { return 0U; }

    return xhci_enumerate_device_locked(port_id, 0U, 0U, speed, 0U, 0U, 0U, 0U);
}

static bool xhci_enumerate_port(uint8_t port_id)
{
    return xhci_enumerate_root_port_locked(port_id) != 0U;
}

uint8_t xhci_enumerate_root_port(uint8_t port_id)
{
    if (!g_xhci.info.online || port_id == 0U || port_id > g_xhci.info.max_ports) { return 0U; }
    xhci_lock();
    uint8_t slot = xhci_enumerate_root_port_locked(port_id);
    xhci_unlock();
    return slot;
}

uint8_t xhci_enumerate_hub_child(uint8_t root_port, uint32_t route_string, uint8_t depth,
                                 uint8_t speed, uint8_t tt_hub_slot, uint8_t tt_port,
                                 uint8_t parent_hub_slot, uint8_t hub_port)
{
    if (!g_xhci.info.online || root_port == 0U || root_port > g_xhci.info.max_ports) { return 0U; }
    xhci_lock();
    uint8_t slot = xhci_enumerate_device_locked(
        root_port, route_string, depth, speed, tt_hub_slot, tt_port, parent_hub_slot, hub_port
    );
    xhci_unlock();
    return slot;
}

bool xhci_root_port_connected(uint8_t port_id, bool *csc_out)
{
    if (csc_out != NULL) { *csc_out = false; }
    if (!g_xhci.info.online || port_id == 0U || port_id > g_xhci.info.max_ports) { return false; }
    uint32_t port_off = XHCI_OP_PORTSC_BASE + (uint32_t)(port_id - 1U) * 0x10U;
    uint32_t sc = rd32(g_xhci.op, port_off);
    if (csc_out != NULL) { *csc_out = (sc & XHCI_PORTSC_CSC) != 0U; }
    return (sc & XHCI_PORTSC_CCS) != 0U;
}

void xhci_clear_root_port_csc(uint8_t port_id)
{
    if (!g_xhci.info.online || port_id == 0U || port_id > g_xhci.info.max_ports) { return; }
    uint32_t port_off = XHCI_OP_PORTSC_BASE + (uint32_t)(port_id - 1U) * 0x10U;
    uint32_t sc = rd32(g_xhci.op, port_off);
    wr32(g_xhci.op, port_off, (sc & XHCI_PORTSC_PRESERVE) | XHCI_PORTSC_RW1C);
}

uint64_t xhci_take_port_change_mask(void)
{
    return __atomic_exchange_n(&g_xhci.port_change_mask, 0ULL, __ATOMIC_ACQ_REL);
}

bool xhci_get_device_by_slot(uint8_t slot_id, struct usb_device_info *out)
{
    if (out == NULL || slot_id == 0U) { return false; }
    xhci_lock();
    for (size_t i = 0U; i < g_xhci.device_count; i++) {
        if (g_xhci.devices[i].present && g_xhci.devices[i].slot_id == slot_id) {
            *out = g_xhci.devices[i];
            xhci_unlock();
            return true;
        }
    }
    xhci_unlock();
    return false;
}

uint8_t xhci_find_root_port_slot(uint8_t root_port)
{
    if (root_port == 0U) { return 0U; }
    xhci_lock();
    for (size_t i = 0U; i < g_xhci.device_count; i++) {
        if (g_xhci.devices[i].present &&
            g_xhci.devices[i].parent_hub_slot == 0U &&
            g_xhci.devices[i].port_id == root_port) {
            uint8_t s = g_xhci.devices[i].slot_id;
            xhci_unlock();
            return s;
        }
    }
    xhci_unlock();
    return 0U;
}

static void xhci_walk_ext_caps(uint32_t xecp_off)
{
    uint32_t off = xecp_off;
    for (uint32_t hops = 0U; off != 0U && off + 16U <= XHCI_MMIO_MAP_SIZE && hops < 64U; hops++) {
        uint32_t val = rd32(g_xhci.mmio, off);
        if (val == 0xFFFFFFFFU) { break; }
        uint8_t cap_id = (uint8_t)(val & 0xFFU);
        uint32_t next_dw = (val >> 8) & 0xFFU;

        if (cap_id == 1U) { /* USBLEGSUP: BIOS -> OS ownership handoff */
            if ((val & (1U << 16)) != 0U) {
                xhci_log("  [xhci] Requesting BIOS->OS USBLEGSUP ownership handoff...\n");
                wr32(g_xhci.mmio, off, val | (1U << 24));
                for (uint32_t ms = 0U; ms < 1000U; ms++) {
                    if ((rd32(g_xhci.mmio, off) & (1U << 16)) == 0U) { break; }
                    xhci_delay_ms(1U);
                }
            }
            /* Disable all legacy BIOS SMIs in USBLEGCTLSTS */
            uint32_t ctl = rd32(g_xhci.mmio, off + 4U);
            ctl &= ~0x0000E01FU;
            ctl |= 0xE0000000U;
            wr32(g_xhci.mmio, off + 4U, ctl);
            g_xhci.info.bios_handoff_done = true;
        } else if (cap_id == 2U) { /* Supported Protocol Capability */
            uint8_t rev_major = (uint8_t)((val >> 24) & 0xFFU);
            uint32_t dw2 = rd32(g_xhci.mmio, off + 8U);
            uint8_t p_off = (uint8_t)(dw2 & 0xFFU);
            uint8_t p_cnt = (uint8_t)((dw2 >> 8) & 0xFFU);
            for (uint8_t k = 0U; k < p_cnt; k++) {
                uint8_t p = (uint8_t)(p_off + k);
                if (p >= 1U && p <= XHCI_MAX_PORTS) {
                    g_xhci.port_proto[p] = rev_major;
                }
            }
            if (rev_major == 2U) { g_xhci.info.usb2_ports = (uint8_t)(g_xhci.info.usb2_ports + p_cnt); }
            else if (rev_major == 3U) { g_xhci.info.usb3_ports = (uint8_t)(g_xhci.info.usb3_ports + p_cnt); }
        }

        if (next_dw == 0U) { break; }
        off += next_dw * 4U;
    }
}

bool xhci_init(bool verbose)
{
    xhci_verbose = verbose;
    memset(&g_xhci, 0, sizeof(g_xhci));

    const struct pci_device *pci = NULL;
    size_t total = pci_device_count();
    for (size_t i = 0U; i < total; i++) {
        const struct pci_device *d = pci_get_device(i);
        if (d != NULL && d->class_code == 0x0CU && d->subclass == 0x03U && d->prog_if == 0x30U) {
            pci = d;
            break;
        }
    }
    if (pci == NULL) { return false; }

    uint32_t bar0 = pci->bar[0];
    if ((bar0 & 1U) != 0U) { return false; }
    uint64_t phys = (uint64_t)(bar0 & ~0x0FU);
    if (((bar0 >> 1) & 0x03U) == 0x02U) {
        phys |= ((uint64_t)pci->bar[1] << 32);
    }
    if (phys == 0ULL) { return false; }

    pci_wake_d0(pci);
    pci_enable_bus_mastering(pci);

    volatile uint8_t *mmio = (volatile uint8_t *)vmm_map_mmio(phys, XHCI_MMIO_MAP_SIZE);
    if (mmio == NULL) { return false; }

    uint32_t cap0 = rd32(mmio, 0x00U);
    if (cap0 == 0xFFFFFFFFU || (cap0 & 0xFFU) < 0x20U) { return false; }

    uint8_t  cap_len  = (uint8_t)(cap0 & 0xFFU);
    uint16_t hci_ver  = (uint16_t)(cap0 >> 16);
    uint32_t hcs1     = rd32(mmio, 0x04U);
    uint32_t hcs2     = rd32(mmio, 0x08U);
    uint32_t hcc1     = rd32(mmio, 0x10U);
    uint32_t dboff    = rd32(mmio, 0x14U) & ~0x03U;
    uint32_t rtsoff   = rd32(mmio, 0x18U) & ~0x1FU;

    uint8_t max_slots = (uint8_t)(hcs1 & 0xFFU);
    uint8_t max_ports = (uint8_t)((hcs1 >> 24) & 0xFFU);
    if (max_slots > XHCI_MAX_SLOTS) { max_slots = XHCI_MAX_SLOTS; }
    if (max_ports > XHCI_MAX_PORTS) { max_ports = XHCI_MAX_PORTS; }
    uint16_t scratch_cnt = (uint16_t)((((hcs2 >> 21) & 0x1FU) << 5) | ((hcs2 >> 27) & 0x1FU));
    uint8_t ctx_size = ((hcc1 & (1U << 2)) != 0U) ? 64U : 32U;
    uint32_t xecp_off = ((hcc1 >> 16) & 0xFFFFU) * 4U;

    g_xhci.mmio = mmio;
    g_xhci.op   = mmio + cap_len;
    g_xhci.rt   = mmio + rtsoff;
    g_xhci.db   = (volatile uint32_t *)(mmio + dboff);

    g_xhci.info.pci_bus          = pci->bus;
    g_xhci.info.pci_slot         = pci->slot;
    g_xhci.info.pci_func         = pci->func;
    g_xhci.info.vendor_id        = pci->vendor_id;
    g_xhci.info.device_id        = pci->device_id;
    g_xhci.info.bar0_phys        = phys;
    g_xhci.info.hci_version      = hci_ver;
    g_xhci.info.max_slots        = max_slots;
    g_xhci.info.max_ports        = max_ports;
    g_xhci.info.context_size     = ctx_size;
    g_xhci.info.scratchpad_count = scratch_cnt;

    xhci_log("  [xhci] PCI "); xhci_log_hex32(((uint32_t)pci->vendor_id << 16) | pci->device_id);
    xhci_log(" ver="); xhci_log_hex32(hci_ver);
    xhci_log(" ports="); xhci_log_u32(max_ports);
    xhci_log(" ctx="); xhci_log_u32(ctx_size);
    xhci_log("B scratch="); xhci_log_u32(scratch_cnt);
    xhci_log("\n");

    /* 1. BIOS->OS handoff + Supported Protocol port classification */
    if (xecp_off != 0U) {
        xhci_walk_ext_caps(xecp_off);
    }

    /* 2. Halt & Reset controller */
    uint32_t cmd = rd32(g_xhci.op, XHCI_OP_USBCMD);
    cmd &= ~(XHCI_CMD_RS | XHCI_CMD_INTE);
    wr32(g_xhci.op, XHCI_OP_USBCMD, cmd);
    for (uint32_t ms = 0U; ms < 200U; ms++) {
        if ((rd32(g_xhci.op, XHCI_OP_USBSTS) & XHCI_STS_HCH) != 0U) { break; }
        xhci_delay_ms(1U);
    }

    wr32(g_xhci.op, XHCI_OP_USBCMD, XHCI_CMD_HCRST);
    bool reset_ok = false;
    for (uint32_t ms = 0U; ms < 500U; ms++) {
        uint32_t c = rd32(g_xhci.op, XHCI_OP_USBCMD);
        uint32_t s = rd32(g_xhci.op, XHCI_OP_USBSTS);
        if ((c & XHCI_CMD_HCRST) == 0U && (s & XHCI_STS_CNR) == 0U) {
            reset_ok = true;
            break;
        }
        xhci_delay_ms(1U);
    }
    if (!reset_ok) {
        xhci_log("  [xhci] HCRST timeout\n");
        return false;
    }

    /* 3. Allocate DCBAA, Scratchpad Buffers, Command/Event Rings, and DMA Scratch Page */
    g_xhci.dcbaa = (uint64_t *)pmm_alloc_page();
    g_xhci.cmd_ring = (struct xhci_trb *)pmm_alloc_page();
    g_xhci.ev_ring = (struct xhci_trb *)pmm_alloc_page();
    g_xhci.erst = (struct xhci_erst_entry *)pmm_alloc_page();
    g_xhci.input_ctx_virt = pmm_alloc_page();
    g_xhci.dma_buf_virt = (uint8_t *)pmm_alloc_page();
    if (!g_xhci.dcbaa || !g_xhci.cmd_ring || !g_xhci.ev_ring ||
        !g_xhci.erst || !g_xhci.input_ctx_virt || !g_xhci.dma_buf_virt) {
        return false;
    }

    g_xhci.dcbaa_phys     = pmm_virt_to_phys(g_xhci.dcbaa);
    g_xhci.cmd_ring_phys  = pmm_virt_to_phys(g_xhci.cmd_ring);
    g_xhci.ev_ring_phys   = pmm_virt_to_phys(g_xhci.ev_ring);
    g_xhci.erst_phys      = pmm_virt_to_phys(g_xhci.erst);
    g_xhci.input_ctx_phys = pmm_virt_to_phys(g_xhci.input_ctx_virt);
    g_xhci.dma_buf_phys   = pmm_virt_to_phys(g_xhci.dma_buf_virt);

    if (scratch_cnt > 0U) {
        uint16_t n_sc = (scratch_cnt > 512U) ? 512U : scratch_cnt;
        g_xhci.scratch_arr = (uint64_t *)pmm_alloc_page();
        if (g_xhci.scratch_arr == NULL) { return false; }
        g_xhci.scratch_arr_phys = pmm_virt_to_phys(g_xhci.scratch_arr);
        for (uint16_t i = 0U; i < n_sc; i++) {
            void *sp = pmm_alloc_page();
            if (sp == NULL) { return false; }
            g_xhci.scratch_arr[i] = pmm_virt_to_phys(sp);
        }
        g_xhci.dcbaa[0] = g_xhci.scratch_arr_phys;
    }

    /* Program Operational & Interrupter 0 registers */
    wr32(g_xhci.op, XHCI_OP_CONFIG, (uint32_t)max_slots);
    wr64(g_xhci.op, XHCI_OP_DCBAAP, g_xhci.dcbaa_phys);

    g_xhci.cmd_enq = 0U;
    g_xhci.cmd_pcs = 1U;
    wr64(g_xhci.op, XHCI_OP_CRCR, g_xhci.cmd_ring_phys | 1ULL);

    g_xhci.ev_deq = 0U;
    g_xhci.ev_ccs = 1U;
    g_xhci.erst[0].ring_base = g_xhci.ev_ring_phys;
    g_xhci.erst[0].ring_size = XHCI_EV_RING_TRBS;
    g_xhci.erst[0].reserved  = 0U;

    volatile uint8_t *ir0 = g_xhci.rt + 0x20U;
    wr32(ir0, XHCI_IR_IMAN, 0U);
    wr32(ir0, XHCI_IR_IMOD, 0U);
    wr32(ir0, XHCI_IR_ERSTSZ, 1U);
    wr64(ir0, XHCI_IR_ERDP, g_xhci.ev_ring_phys);
    wr64(ir0, XHCI_IR_ERSTBA, g_xhci.erst_phys);

    /* 4. Start xHCI Controller (R/S = 1) */
    wr32(g_xhci.op, XHCI_OP_USBCMD, XHCI_CMD_RS);
    bool running = false;
    for (uint32_t ms = 0U; ms < 200U; ms++) {
        if ((rd32(g_xhci.op, XHCI_OP_USBSTS) & XHCI_STS_HCH) == 0U) {
            running = true;
            break;
        }
        xhci_delay_ms(1U);
    }
    if (!running) {
        xhci_log("  [xhci] Failed to start controller\n");
        return false;
    }

    /* 5. Verify Command/Event Ring round-trip with a NOOP Command */
    uint8_t cc = 0U;
    if (!xhci_run_cmd(0ULL, 0U, TRB_TYPE(TRB_TYPE_NOOP_CMD), NULL, &cc)) {
        xhci_log("  [xhci] NOOP command failed cc="); xhci_log_u32(cc); xhci_log("\n");
        return false;
    }

    g_xhci.info.online = true;

    /* 6. Wait briefly for port power stabilization & enumerate connected Root Hub ports */
    xhci_delay_ms(50U);
    for (uint8_t p = 1U; p <= max_ports; p++) {
        (void)xhci_enumerate_port(p);
    }
    return true;
}

bool xhci_is_online(void) { return g_xhci.info.online; }

bool xhci_get_controller_info(struct xhci_controller_info *out)
{
    if (out == NULL) { return false; }
    *out = g_xhci.info;
    return g_xhci.info.online;
}

size_t xhci_device_count(void) { return g_xhci.device_count; }

bool xhci_get_device(size_t index, struct usb_device_info *out)
{
    if (out == NULL || index >= g_xhci.device_count) { return false; }
    *out = g_xhci.devices[index];
    return true;
}

const char *usb_speed_name(uint8_t speed)
{
    switch (speed) {
        case USB_SPEED_LOW:        return "1.5M LS";
        case USB_SPEED_FULL:       return "12M FS";
        case USB_SPEED_HIGH:       return "480M HS";
        case USB_SPEED_SUPER:      return "5G SS";
        case USB_SPEED_SUPER_PLUS: return "10G SSP";
        default:                   return "Unknown";
    }
}

const char *usb_class_name(uint8_t cls)
{
    switch (cls) {
        case USB_CLASS_AUDIO:     return "Audio";
        case USB_CLASS_CDC:       return "CDC";
        case USB_CLASS_HID:       return "HID";
        case USB_CLASS_IMAGE:     return "Imaging";
        case USB_CLASS_PRINTER:   return "Printer";
        case USB_CLASS_MSC:       return "MassStorage";
        case USB_CLASS_HUB:       return "Hub";
        case USB_CLASS_SMARTCARD: return "SmartCard";
        case USB_CLASS_VIDEO:     return "Video";
        case USB_CLASS_WIRELESS:  return "Wireless";
        case USB_CLASS_MISC:      return "Misc/IAD";
        case USB_CLASS_APP_SPEC:  return "AppSpecific";
        case USB_CLASS_VENDOR:    return "Vendor";
        default:                  return "Device";
    }
}
