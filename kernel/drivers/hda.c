/*
 * EagleOS v0.20.0-20.1 — Intel High Definition Audio (HDA) Driver
 * Supports PCI 04:03 controllers including Intel Sunrise Point-LP (8086:9D71)
 * with Realtek ALC3246 (0x10EC0256, Dell 1028:081A) and QEMU intel-hda / hda-duplex.
 *   - CORB/RIRB DMA command transport
 *   - Dynamic widget graph discovery (Speaker + Headphone Out, DAC routing, EAPD, Jack Sense)
 *   - 64 KiB cyclic 16-entry BDL output stream (48 kHz, 16-bit S16LE, Stereo)
 *   - Background anti-buzz ring-zeroing & live headphone jack detection thread
 */
#include <eagleos/hda.h>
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

#define HDA_MMIO_SIZE        0x4000U
#define HDA_STREAM_TAG       1U
#define HDA_PCM_FORMAT       0x0011U  /* 48 kHz, 16-bit signed LE, 2 channels */
#define HDA_RING_PAGES       16U
#define HDA_RING_BYTES       ((uint32_t)(HDA_RING_PAGES * PMM_PAGE_SIZE)) /* 65536 bytes (~341 ms) */
#define HDA_BDL_ENTRIES      16U
#define HDA_BDL_CHUNK        (HDA_RING_BYTES / HDA_BDL_ENTRIES) /* 4096 bytes */

/* HDA Global Register Offsets */
#define HDA_REG_GCAP         0x00U
#define HDA_REG_GCTL         0x08U
#define HDA_REG_WAKEEN       0x0CU
#define HDA_REG_STATESTS     0x0EU
#define HDA_REG_INTCTL       0x20U
#define HDA_REG_INTSTS       0x24U
#define HDA_REG_CORBLBASE    0x40U
#define HDA_REG_CORBUBASE    0x44U
#define HDA_REG_CORBWP       0x48U
#define HDA_REG_CORBRP       0x4AU
#define HDA_REG_CORBCTL      0x4CU
#define HDA_REG_CORBSTS      0x4DU
#define HDA_REG_CORBSIZE     0x4EU
#define HDA_REG_RIRBLBASE    0x50U
#define HDA_REG_RIRBUBASE    0x54U
#define HDA_REG_RIRBWP       0x58U
#define HDA_REG_RINTCNT      0x5AU
#define HDA_REG_RIRBCTL      0x5CU
#define HDA_REG_RIRBSTS      0x5DU
#define HDA_REG_RIRBSIZE     0x5EU
#define HDA_REG_DPLBASE      0x70U
#define HDA_REG_DPUBASE      0x74U

/* Stream Descriptor Offsets (relative to stream_base) */
#define HDA_SD_CTL           0x00U  /* 24-bit */
#define HDA_SD_STS           0x03U  /* 8-bit */
#define HDA_SD_LPIB          0x04U  /* 32-bit */
#define HDA_SD_CBL           0x08U  /* 32-bit */
#define HDA_SD_LVI           0x0CU  /* 16-bit */
#define HDA_SD_FMT           0x12U  /* 16-bit */
#define HDA_SD_BDLPL         0x18U  /* 32-bit */
#define HDA_SD_BDLPU         0x1CU  /* 32-bit */

/* HDA Verbs */
#define HDA_VERB_GET_PARAM   0xF00U
#define HDA_VERB_GET_CONN    0xF02U
#define HDA_VERB_GET_SENSE   0xF09U
#define HDA_VERB_GET_CFGDEF  0xF1CU
#define HDA_VERB_SET_CONN    0x701U
#define HDA_VERB_SET_POWER   0x705U
#define HDA_VERB_SET_STREAM  0x706U
#define HDA_VERB_SET_PINCTL  0x707U
#define HDA_VERB_SET_EAPD    0x70CU

#define HDA_PARAM_VENDOR_ID  0x00U
#define HDA_PARAM_NODE_CNT   0x04U
#define HDA_PARAM_FN_TYPE    0x05U
#define HDA_PARAM_WCAPS      0x09U
#define HDA_PARAM_PIN_CAPS   0x0CU
#define HDA_PARAM_CONN_LEN   0x0EU
#define HDA_PARAM_OUT_AMP    0x12U

struct hda_bdl_entry {
    uint64_t addr;
    uint32_t len;
    uint32_t ioc;
} __attribute__((packed));

_Static_assert(sizeof(struct hda_bdl_entry) == 16U, "HDA BDL entry must be 16 bytes");

struct hda_state {
    bool     online;
    bool     thread_started;
    volatile uint32_t lock;
    volatile uint8_t *mmio;
    volatile uint8_t *out_sd;

    uint8_t  pci_bus, pci_slot, pci_func;
    uint32_t pci_id;
    uint64_t bar0_phys;
    uint8_t  iss, oss;

    uint32_t *corb;
    uint64_t  corb_phys;
    uint32_t  corb_entries;
    uint16_t  corb_wp;

    uint64_t *rirb;
    uint64_t  rirb_phys;
    uint32_t  rirb_entries;
    uint16_t  rirb_rp;

    struct hda_bdl_entry *bdl;
    uint64_t  bdl_phys;
    uint8_t  *ring;
    uint64_t  ring_phys;

    uint32_t  write_pos;
    uint32_t  last_hw_pos;
    uint32_t  queued_bytes;
    uint64_t  bytes_written;

    /* Discovered Codec & Routing Topology */
    uint8_t  codec_addr;
    uint32_t codec_vendor;
    uint8_t  afg_nid;
    uint8_t  spk_pin;
    uint8_t  spk_dac;
    uint8_t  spk_mixer;
    uint8_t  hp_pin;
    uint8_t  hp_dac;
    uint8_t  hp_mixer;
    uint8_t  dac_nsteps;
    bool     dac_has_mute;
    bool     spk_pin_has_mute;
    bool     hp_pin_has_mute;
    bool     hp_plugged;

    uint8_t  volume;      /* 0..100 */
    uint8_t  muted;       /* 0 or 1 */
    uint8_t  route_mode;  /* EAGLEOS_AUDIO_ROUTE_* */
};

static struct hda_state g_hda;
static bool hda_verbose = false;

static void hda_log(const char *s)
{
    if (hda_verbose) { console_write(s); }
    else { serial_write(s); }
}

static void hda_log_hex32(uint32_t v)
{
    static const char hex[] = "0123456789abcdef";
    char buf[11];
    buf[0] = '0'; buf[1] = 'x';
    for (int i = 0; i < 8; i++) { buf[2 + i] = hex[(v >> (28 - i * 4)) & 0xFU]; }
    buf[10] = '\0';
    hda_log(buf);
}

static void hda_delay_us(uint32_t us)
{
    for (uint32_t i = 0U; i < us; i++) {
        uint8_t dummy;
        __asm__ volatile ("inb $0x80, %0" : "=a"(dummy) : : "memory");
    }
}

static void hda_delay_ms(uint32_t ms)
{
    for (uint32_t m = 0U; m < ms; m++) { hda_delay_us(1000U); }
}

static void hda_acquire(void)
{
    while (__atomic_exchange_n(&g_hda.lock, 1U, __ATOMIC_ACQUIRE) != 0U) {
        if (sched_is_initialized()) { sched_yield(); }
        else { __asm__ volatile ("pause" ::: "memory"); }
    }
}

static void hda_release(void)
{
    __atomic_store_n(&g_hda.lock, 0U, __ATOMIC_RELEASE);
}

static inline uint8_t  rd8(volatile const uint8_t *b, uint32_t o)  { return *(volatile const uint8_t *)(b + o); }
static inline uint16_t rd16(volatile const uint8_t *b, uint32_t o) { return *(volatile const uint16_t *)(b + o); }
static inline uint32_t rd32(volatile const uint8_t *b, uint32_t o) { return *(volatile const uint32_t *)(b + o); }
static inline void     wr8(volatile uint8_t *b, uint32_t o, uint8_t v)   { *(volatile uint8_t *)(b + o) = v; }
static inline void     wr16(volatile uint8_t *b, uint32_t o, uint16_t v) { *(volatile uint16_t *)(b + o) = v; }
static inline void     wr32(volatile uint8_t *b, uint32_t o, uint32_t v) { *(volatile uint32_t *)(b + o) = v; }

uint8_t hda_volume_to_amp_step(uint8_t volume_pct, uint8_t nsteps)
{
    if (volume_pct > 100U) { volume_pct = 100U; }
    if (nsteps == 0U || volume_pct == 0U) { return 0U; }
    uint32_t s = ((uint32_t)volume_pct * (uint32_t)nsteps + 50U) / 100U;
    return (s > nsteps) ? nsteps : (uint8_t)s;
}

static void pci_wake_d0(const struct pci_device *dev)
{
    uint16_t status = pci_read_config16(dev->bus, dev->slot, dev->func, 0x06U);
    if ((status & (1U << 4)) == 0U) { return; }
    uint8_t cap = (uint8_t)(pci_read_config16(dev->bus, dev->slot, dev->func, 0x34U) & 0xFCU);
    for (uint32_t hops = 0U; cap != 0U && hops < 48U; hops++) {
        uint16_t hdr = pci_read_config16(dev->bus, dev->slot, dev->func, cap);
        uint8_t id = (uint8_t)(hdr & 0xFFU);
        uint8_t next = (uint8_t)((hdr >> 8) & 0xFCU);
        if (id == 0x01U) {
            uint16_t pmcsr = pci_read_config16(dev->bus, dev->slot, dev->func, (uint8_t)(cap + 4U));
            if ((pmcsr & 3U) != 0U) {
                pci_write_config16(dev->bus, dev->slot, dev->func, (uint8_t)(cap + 4U),
                                   (uint16_t)(pmcsr & ~3U));
                hda_delay_ms(10U);
            }
            return;
        }
        if (next == cap) { break; }
        cap = next;
    }
}

/* ---- CORB / RIRB Command Execution ---- */
static bool hda_send_raw_locked(uint8_t codec, uint8_t nid, uint32_t verb20, uint32_t *resp_out)
{
    uint32_t cmd = (((uint32_t)codec & 0x0FU) << 28) |
                   (((uint32_t)nid & 0xFFU) << 20) |
                   (verb20 & 0xFFFFFU);

    uint16_t next_wp = (uint16_t)((g_hda.corb_wp + 1U) % g_hda.corb_entries);
    g_hda.corb[next_wp] = cmd;
    __asm__ volatile ("sfence" ::: "memory");
    wr8(g_hda.mmio, HDA_REG_RIRBSTS, 0x05U);
    g_hda.corb_wp = next_wp;
    wr16(g_hda.mmio, HDA_REG_CORBWP, next_wp);

    for (uint32_t tries = 0U; tries < 2000U; tries++) {
        uint16_t rirb_wp = rd16(g_hda.mmio, HDA_REG_RIRBWP) & 0xFFU;
        if (rirb_wp != g_hda.rirb_rp) {
            uint64_t entry = 0ULL;
            while (g_hda.rirb_rp != rirb_wp) {
                g_hda.rirb_rp = (uint16_t)((g_hda.rirb_rp + 1U) % g_hda.rirb_entries);
                __asm__ volatile ("lfence" ::: "memory");
                entry = g_hda.rirb[g_hda.rirb_rp];
                /* Skip unsolicited responses (bit 4 of upper dword) */
                if (((entry >> 32) & 0x10ULL) == 0ULL) {
                    if (resp_out != NULL) { *resp_out = (uint32_t)(entry & 0xFFFFFFFFULL); }
                    wr8(g_hda.mmio, HDA_REG_RIRBSTS, 0x05U);
                    return true;
                }
            }
        }
        hda_delay_us(25U);
    }
    if (resp_out != NULL) { *resp_out = 0U; }
    return false;
}

static uint32_t hda_verb12(uint8_t codec, uint8_t nid, uint16_t verb, uint8_t param)
{
    uint32_t r = 0U;
    (void)hda_send_raw_locked(codec, nid, ((uint32_t)(verb & 0xFFFU) << 8) | (uint32_t)param, &r);
    return r;
}

static void hda_verb4(uint8_t codec, uint8_t nid, uint8_t verb, uint16_t payload)
{
    (void)hda_send_raw_locked(codec, nid, ((uint32_t)(verb & 0x0FU) << 16) | (uint32_t)payload, NULL);
}

static void hda_set_amp_out(uint8_t codec, uint8_t nid, bool mute, uint8_t gain)
{
    /* Verb 0x3: bit15=SetOut, bit13=Left, bit12=Right, bit7=Mute, bits6:0=Gain */
    uint16_t payload = 0xB000U | (mute ? 0x0080U : 0x0000U) | (uint16_t)(gain & 0x7FU);
    hda_verb4(codec, nid, 0x3U, payload);
}

static void hda_set_amp_in(uint8_t codec, uint8_t nid, uint8_t idx, bool mute, uint8_t gain)
{
    /* Verb 0x3: bit14=SetIn, bit13=Left, bit12=Right, bits11:8=Index */
    uint16_t payload = 0x7000U | (((uint16_t)(idx & 0x0FU)) << 8) |
                       (mute ? 0x0080U : 0x0000U) | (uint16_t)(gain & 0x7FU);
    hda_verb4(codec, nid, 0x3U, payload);
}

/* ---- Connection List Helper ---- */
static size_t hda_get_connections(uint8_t codec, uint8_t nid, uint8_t out[16])
{
    uint32_t clen = hda_verb12(codec, nid, HDA_VERB_GET_PARAM, HDA_PARAM_CONN_LEN);
    bool long_form = (clen & 0x80U) != 0U;
    size_t n = clen & 0x7FU;
    if (n > 16U) { n = 16U; }

    size_t got = 0U;
    if (!long_form) {
        for (size_t i = 0U; i < n; i += 4U) {
            uint32_t w = hda_verb12(codec, nid, HDA_VERB_GET_CONN, (uint8_t)i);
            for (size_t b = 0U; b < 4U && got < n; b++) {
                out[got++] = (uint8_t)((w >> (b * 8U)) & 0xFFU);
            }
        }
    } else {
        for (size_t i = 0U; i < n; i += 2U) {
            uint32_t w = hda_verb12(codec, nid, HDA_VERB_GET_CONN, (uint8_t)i);
            for (size_t b = 0U; b < 2U && got < n; b++) {
                out[got++] = (uint8_t)((w >> (b * 16U)) & 0xFFU);
            }
        }
    }
    return got;
}

static uint8_t hda_widget_type(uint8_t codec, uint8_t nid)
{
    uint32_t wc = hda_verb12(codec, nid, HDA_VERB_GET_PARAM, HDA_PARAM_WCAPS);
    return (uint8_t)((wc >> 20) & 0x0FU);
}

static bool hda_find_dac_for_pin(uint8_t codec, uint8_t pin_nid, uint8_t avoid_dac,
                                 uint8_t *dac_out, uint8_t *mixer_out, uint8_t *pin_sel_out)
{
    uint8_t conns[16];
    size_t nc = hda_get_connections(codec, pin_nid, conns);
    if (nc == 0U) { return false; }

    /* Pass 1: Look for direct Audio Output DAC (preferring one != avoid_dac) */
    uint8_t fallback_dac = 0U;
    uint8_t fallback_sel = 0U;
    for (size_t i = 0U; i < nc; i++) {
        uint8_t c = conns[i];
        uint32_t wc = hda_verb12(codec, c, HDA_VERB_GET_PARAM, HDA_PARAM_WCAPS);
        if (((wc >> 20) & 0x0FU) == 0U && (wc & (1U << 9)) == 0U) {
            if (c != avoid_dac) {
                *dac_out = c; *mixer_out = 0U; *pin_sel_out = (uint8_t)i;
                return true;
            }
            if (fallback_dac == 0U) { fallback_dac = c; fallback_sel = (uint8_t)i; }
        }
    }
    if (fallback_dac != 0U) {
        *dac_out = fallback_dac; *mixer_out = 0U; *pin_sel_out = fallback_sel;
        return true;
    }

    /* Pass 2: Look 1 hop upstream through Audio Mixer (type 2) or Selector (type 3) */
    for (size_t i = 0U; i < nc; i++) {
        uint8_t mid = conns[i];
        uint8_t mt = hda_widget_type(codec, mid);
        if (mt != 2U && mt != 3U) { continue; }
        uint8_t mconns[16];
        size_t mnc = hda_get_connections(codec, mid, mconns);
        for (size_t j = 0U; j < mnc; j++) {
            uint8_t c = mconns[j];
            uint32_t wc = hda_verb12(codec, c, HDA_VERB_GET_PARAM, HDA_PARAM_WCAPS);
            if (((wc >> 20) & 0x0FU) == 0U && (wc & (1U << 9)) == 0U) {
                *dac_out = c; *mixer_out = mid; *pin_sel_out = (uint8_t)i;
                return true;
            }
        }
    }
    return false;
}

/* ---- Live Volume, Mute, & Speaker/Headphone Pin Switching ---- */
static void hda_apply_output_controls_locked(void)
{
    if (!g_hda.online) { return; }

    bool spk_on = false;
    bool hp_on  = false;
    if (g_hda.muted == 0U && g_hda.volume > 0U) {
        if (g_hda.spk_pin != 0U && g_hda.hp_pin != 0U) {
            if (g_hda.route_mode == EAGLEOS_AUDIO_ROUTE_SPEAKER) {
                spk_on = true;
            } else if (g_hda.route_mode == EAGLEOS_AUDIO_ROUTE_HP) {
                hp_on = true;
            } else if (g_hda.route_mode == EAGLEOS_AUDIO_ROUTE_BOTH) {
                spk_on = true; hp_on = true;
            } else { /* AUTO: follow HP jack presence */
                hp_on  = g_hda.hp_plugged;
                spk_on = !g_hda.hp_plugged;
            }
        } else {
            spk_on = (g_hda.spk_pin != 0U);
            hp_on  = (g_hda.hp_pin != 0U);
        }
    }

    uint8_t step = hda_volume_to_amp_step(g_hda.volume, g_hda.dac_nsteps);

    if (g_hda.spk_dac != 0U) {
        bool dac_mute = (!spk_on && g_hda.spk_dac != g_hda.hp_dac) && g_hda.dac_has_mute;
        hda_set_amp_out(g_hda.codec_addr, g_hda.spk_dac, dac_mute, step);
    }
    if (g_hda.hp_dac != 0U && g_hda.hp_dac != g_hda.spk_dac) {
        bool dac_mute = !hp_on && g_hda.dac_has_mute;
        hda_set_amp_out(g_hda.codec_addr, g_hda.hp_dac, dac_mute, step);
    }

    if (g_hda.spk_pin != 0U) {
        if (g_hda.spk_pin_has_mute) {
            hda_set_amp_out(g_hda.codec_addr, g_hda.spk_pin, !spk_on, 0U);
        }
        hda_verb12(g_hda.codec_addr, g_hda.spk_pin, HDA_VERB_SET_PINCTL, spk_on ? 0x40U : 0x00U);
    }
    if (g_hda.hp_pin != 0U) {
        if (g_hda.hp_pin_has_mute) {
            hda_set_amp_out(g_hda.codec_addr, g_hda.hp_pin, !hp_on, 0U);
        }
        hda_verb12(g_hda.codec_addr, g_hda.hp_pin, HDA_VERB_SET_PINCTL, hp_on ? 0xC0U : 0x00U);
    }
}

static bool hda_poll_hp_jack_locked(void)
{
    if (g_hda.hp_pin == 0U || g_hda.spk_pin == 0U) { return false; }
    uint32_t sense = hda_verb12(g_hda.codec_addr, g_hda.hp_pin, HDA_VERB_GET_SENSE, 0U);
    bool plugged = (sense & (1U << 31)) != 0U;
    if (plugged != g_hda.hp_plugged) {
        g_hda.hp_plugged = plugged;
        if (g_hda.route_mode == EAGLEOS_AUDIO_ROUTE_AUTO) {
            hda_apply_output_controls_locked();
        }
        return true;
    }
    return false;
}

static bool hda_probe_codec(uint8_t codec)
{
    uint32_t vid = hda_verb12(codec, 0U, HDA_VERB_GET_PARAM, HDA_PARAM_VENDOR_ID);
    if (vid == 0U || vid == 0xFFFFFFFFU) { return false; }

    uint32_t root_cnt = hda_verb12(codec, 0U, HDA_VERB_GET_PARAM, HDA_PARAM_NODE_CNT);
    uint8_t fg_start = (uint8_t)((root_cnt >> 16) & 0xFFU);
    uint8_t fg_num   = (uint8_t)(root_cnt & 0xFFU);

    uint8_t afg = 0U;
    for (uint8_t i = 0U; i < fg_num; i++) {
        uint8_t nid = (uint8_t)(fg_start + i);
        uint32_t ftype = hda_verb12(codec, nid, HDA_VERB_GET_PARAM, HDA_PARAM_FN_TYPE);
        if ((ftype & 0xFFU) == 0x01U) { afg = nid; break; }
    }
    if (afg == 0U) { return false; }

    /* Power AFG to D0 */
    (void)hda_verb12(codec, afg, HDA_VERB_SET_POWER, 0x00U);
    hda_delay_ms(10U);

    uint32_t afg_amp = hda_verb12(codec, afg, HDA_VERB_GET_PARAM, HDA_PARAM_OUT_AMP);
    uint32_t sub = hda_verb12(codec, afg, HDA_VERB_GET_PARAM, HDA_PARAM_NODE_CNT);
    uint8_t start_nid = (uint8_t)((sub >> 16) & 0xFFU);
    uint8_t num_nodes = (uint8_t)(sub & 0xFFU);

    uint8_t spk_pin = 0U;
    uint8_t line_pin = 0U;
    uint8_t hp_pin = 0U;

    for (uint8_t i = 0U; i < num_nodes; i++) {
        uint8_t nid = (uint8_t)(start_nid + i);
        uint32_t wc = hda_verb12(codec, nid, HDA_VERB_GET_PARAM, HDA_PARAM_WCAPS);
        if (((wc >> 20) & 0x0FU) != 4U) { continue; } /* Pin Complex only */
        if ((wc & (1U << 9)) != 0U) { continue; }     /* Skip digital/HDMI pins */

        uint32_t pcap = hda_verb12(codec, nid, HDA_VERB_GET_PARAM, HDA_PARAM_PIN_CAPS);
        if ((pcap & (1U << 4)) == 0U) { continue; }   /* Must support Output */

        uint32_t cfg = hda_verb12(codec, nid, HDA_VERB_GET_CFGDEF, 0U);
        uint8_t port_conn = (uint8_t)((cfg >> 30) & 0x03U);
        if (port_conn == 1U) { continue; }            /* No physical connection */

        uint8_t def_dev = (uint8_t)((cfg >> 20) & 0x0FU);
        if (def_dev == 0x01U && spk_pin == 0U) { spk_pin = nid; }
        else if (def_dev == 0x00U && line_pin == 0U) { line_pin = nid; }
        else if (def_dev == 0x02U && hp_pin == 0U) { hp_pin = nid; }
    }

    if (spk_pin == 0U) { spk_pin = line_pin; }
    if (spk_pin == 0U && hp_pin == 0U) { return false; }

    uint8_t spk_dac = 0U, spk_mix = 0U, spk_sel = 0U;
    uint8_t hp_dac  = 0U, hp_mix  = 0U, hp_sel  = 0U;
    if (spk_pin != 0U) {
        if (!hda_find_dac_for_pin(codec, spk_pin, 0U, &spk_dac, &spk_mix, &spk_sel)) {
            spk_pin = 0U;
        }
    }
    if (hp_pin != 0U) {
        if (!hda_find_dac_for_pin(codec, hp_pin, spk_dac, &hp_dac, &hp_mix, &hp_sel)) {
            hp_pin = 0U;
        }
    }
    if (spk_dac == 0U && hp_dac == 0U) { return false; }

    /* Configure discovered DACs, optional Mixers, and Output Pins */
    uint8_t dacs[2] = { spk_dac, (hp_dac != spk_dac) ? hp_dac : 0U };
    uint8_t nsteps = 0U;
    bool dac_mute = false;
    for (int i = 0; i < 2; i++) {
        uint8_t dn = dacs[i];
        if (dn == 0U) { continue; }
        (void)hda_verb12(codec, dn, HDA_VERB_SET_POWER, 0x00U);
        hda_verb4(codec, dn, 0x2U, HDA_PCM_FORMAT);
        (void)hda_verb12(codec, dn, HDA_VERB_SET_STREAM, (uint8_t)(HDA_STREAM_TAG << 4));

        uint32_t wc = hda_verb12(codec, dn, HDA_VERB_GET_PARAM, HDA_PARAM_WCAPS);
        uint32_t amp = 0U;
        if ((wc & (1U << 3)) != 0U || (wc & (1U << 2)) != 0U) {
            amp = hda_verb12(codec, dn, HDA_VERB_GET_PARAM, HDA_PARAM_OUT_AMP);
        }
        if (amp == 0U) { amp = afg_amp; }
        uint8_t ns = (uint8_t)((amp >> 8) & 0x7FU);
        if (ns > nsteps) { nsteps = ns; }
        if ((amp & (1U << 31)) != 0U) { dac_mute = true; }
    }

    uint8_t mixes[2] = { spk_mix, (hp_mix != spk_mix) ? hp_mix : 0U };
    for (int i = 0; i < 2; i++) {
        uint8_t mn = mixes[i];
        if (mn == 0U) { continue; }
        (void)hda_verb12(codec, mn, HDA_VERB_SET_POWER, 0x00U);
        hda_set_amp_out(codec, mn, false, 0U);
        for (uint8_t ci = 0U; ci < 4U; ci++) { hda_set_amp_in(codec, mn, ci, false, 0U); }
    }

    if (spk_pin != 0U) {
        (void)hda_verb12(codec, spk_pin, HDA_VERB_SET_POWER, 0x00U);
        (void)hda_verb12(codec, spk_pin, HDA_VERB_SET_CONN, spk_sel);
        uint32_t pcap = hda_verb12(codec, spk_pin, HDA_VERB_GET_PARAM, HDA_PARAM_PIN_CAPS);
        if ((pcap & (1U << 16)) != 0U) {
            (void)hda_verb12(codec, spk_pin, HDA_VERB_SET_EAPD, 0x02U);
        }
        uint32_t swc = hda_verb12(codec, spk_pin, HDA_VERB_GET_PARAM, HDA_PARAM_WCAPS);
        g_hda.spk_pin_has_mute = ((swc & (1U << 2)) != 0U);
    }
    if (hp_pin != 0U) {
        (void)hda_verb12(codec, hp_pin, HDA_VERB_SET_POWER, 0x00U);
        (void)hda_verb12(codec, hp_pin, HDA_VERB_SET_CONN, hp_sel);
        uint32_t pcap = hda_verb12(codec, hp_pin, HDA_VERB_GET_PARAM, HDA_PARAM_PIN_CAPS);
        if ((pcap & (1U << 16)) != 0U) {
            (void)hda_verb12(codec, hp_pin, HDA_VERB_SET_EAPD, 0x02U);
        }
        uint32_t hwc = hda_verb12(codec, hp_pin, HDA_VERB_GET_PARAM, HDA_PARAM_WCAPS);
        g_hda.hp_pin_has_mute = ((hwc & (1U << 2)) != 0U);
    }

    g_hda.codec_addr   = codec;
    g_hda.codec_vendor = vid;
    g_hda.afg_nid      = afg;
    g_hda.spk_pin      = spk_pin;
    g_hda.spk_dac      = spk_dac;
    g_hda.spk_mixer    = spk_mix;
    g_hda.hp_pin       = hp_pin;
    g_hda.hp_dac       = hp_dac;
    g_hda.hp_mixer     = hp_mix;
    g_hda.dac_nsteps   = nsteps;
    g_hda.dac_has_mute = dac_mute;
    g_hda.volume       = 75U;
    g_hda.muted        = 0U;
    g_hda.route_mode   = EAGLEOS_AUDIO_ROUTE_AUTO;

    if (hp_pin != 0U && spk_pin != 0U) {
        uint32_t sense = hda_verb12(codec, hp_pin, HDA_VERB_GET_SENSE, 0U);
        g_hda.hp_plugged = (sense & (1U << 31)) != 0U;
    }

    hda_log("  [hda] Codec "); hda_log_hex32(vid);
    hda_log(" spk_pin="); hda_log_hex32(spk_pin);
    hda_log(" spk_dac="); hda_log_hex32(spk_dac);
    hda_log(" hp_pin=");  hda_log_hex32(hp_pin);
    hda_log(" hp_dac=");  hda_log_hex32(hp_dac);
    hda_log("\n");
    return true;
}

/* ---- Ring Position & Anti-Buzz Zeroing ---- */
static void hda_advance_hw_locked(void)
{
    uint32_t hw = rd32(g_hda.out_sd, HDA_SD_LPIB) % HDA_RING_BYTES;
    uint32_t consumed = (hw >= g_hda.last_hw_pos)
                            ? (hw - g_hda.last_hw_pos)
                            : (HDA_RING_BYTES - g_hda.last_hw_pos + hw);

    if (consumed > 0U) {
        /* Silence already-played region so the cyclic ring never buzzes on underrun */
        uint32_t zpos = g_hda.last_hw_pos;
        uint32_t zrem = consumed;
        while (zrem > 0U) {
            uint32_t chunk = HDA_RING_BYTES - zpos;
            if (chunk > zrem) { chunk = zrem; }
            memset(g_hda.ring + zpos, 0, chunk);
            zpos = (zpos + chunk) % HDA_RING_BYTES;
            zrem -= chunk;
        }
        g_hda.last_hw_pos = hw;

        if (consumed >= g_hda.queued_bytes) {
            g_hda.queued_bytes = 0U;
            g_hda.write_pos = (hw + 4096U) % HDA_RING_BYTES;
        } else {
            g_hda.queued_bytes -= consumed;
        }
    }
}

bool hda_init(bool verbose)
{
    hda_verbose = verbose;
    memset(&g_hda, 0, sizeof(g_hda));

    const struct pci_device *pci = NULL;
    size_t total = pci_device_count();
    for (size_t i = 0U; i < total; i++) {
        const struct pci_device *d = pci_get_device(i);
        if (d != NULL && d->class_code == 0x04U && d->subclass == 0x03U) {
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

    /* Intel HDA TCSEL (PCI 0x44 bits 2:0 -> TC0) ensures coherent snooped DMA */
    if (pci->vendor_id == 0x8086U) {
        uint32_t tcsel = pci_read_config32(pci->bus, pci->slot, pci->func, 0x44U);
        pci_write_config32(pci->bus, pci->slot, pci->func, 0x44U, tcsel & ~0x07U);
    }

    volatile uint8_t *mmio = (volatile uint8_t *)vmm_map_mmio(phys, HDA_MMIO_SIZE);
    if (mmio == NULL) { return false; }

    g_hda.mmio      = mmio;
    g_hda.pci_bus   = pci->bus;
    g_hda.pci_slot  = pci->slot;
    g_hda.pci_func  = pci->func;
    g_hda.pci_id    = ((uint32_t)pci->vendor_id << 16) | pci->device_id;
    g_hda.bar0_phys = phys;
    hda_log("  [hda] PCI "); hda_log_hex32(g_hda.pci_id);
    hda_log(" BAR0="); hda_log_hex32((uint32_t)phys); hda_log("\n");

    /* 1. Reset HDA Controller */
    wr8(mmio, HDA_REG_CORBCTL, 0U);
    wr8(mmio, HDA_REG_RIRBCTL, 0U);
    wr32(mmio, HDA_REG_INTCTL, 0U);
    wr16(mmio, HDA_REG_WAKEEN, 0U);
    wr32(mmio, HDA_REG_DPLBASE, 0U);
    wr32(mmio, HDA_REG_DPUBASE, 0U);

    wr32(mmio, HDA_REG_GCTL, rd32(mmio, HDA_REG_GCTL) & ~1U);
    for (uint32_t ms = 0U; ms < 50U; ms++) {
        if ((rd32(mmio, HDA_REG_GCTL) & 1U) == 0U) { break; }
        hda_delay_ms(1U);
    }
    hda_delay_ms(2U);

    wr32(mmio, HDA_REG_GCTL, rd32(mmio, HDA_REG_GCTL) | 1U);
    bool crst_ok = false;
    for (uint32_t ms = 0U; ms < 100U; ms++) {
        if ((rd32(mmio, HDA_REG_GCTL) & 1U) != 0U) { crst_ok = true; break; }
        hda_delay_ms(1U);
    }
    if (!crst_ok) { return false; }
    hda_delay_ms(5U);

    uint16_t gcap = rd16(mmio, HDA_REG_GCAP);
    g_hda.iss = (uint8_t)((gcap >> 8) & 0x0FU);
    g_hda.oss = (uint8_t)((gcap >> 12) & 0x0FU);
    if (g_hda.oss == 0U) { return false; }
    g_hda.out_sd = mmio + 0x80U + (uint32_t)g_hda.iss * 0x20U;

    uint16_t statests = rd16(mmio, HDA_REG_STATESTS);
    hda_log("  [hda] GCAP="); hda_log_hex32(gcap);
    hda_log(" STATESTS="); hda_log_hex32(statests); hda_log("\n");
    if (statests == 0U) { return false; }

    /* 2. Allocate CORB/RIRB page, BDL page, and 64 KiB cyclic PCM ring (low 32-bit DMA) */
    uint8_t *cmd_page = (uint8_t *)pmm_alloc_contiguous_low32(1U);
    struct hda_bdl_entry *bdl = (struct hda_bdl_entry *)pmm_alloc_contiguous_low32(1U);
    uint8_t *ring = (uint8_t *)pmm_alloc_contiguous_low32(HDA_RING_PAGES);
    if (cmd_page == NULL || bdl == NULL || ring == NULL) {
        if (cmd_page != NULL) { pmm_free_contiguous(cmd_page, 1U); }
        if (bdl != NULL)      { pmm_free_contiguous(bdl, 1U); }
        if (ring != NULL)     { pmm_free_contiguous(ring, HDA_RING_PAGES); }
        return false;
    }

    g_hda.corb      = (uint32_t *)(void *)(cmd_page + 0U);
    g_hda.corb_phys = pmm_virt_to_phys(g_hda.corb);
    g_hda.rirb      = (uint64_t *)(void *)(cmd_page + 2048U);
    g_hda.rirb_phys = pmm_virt_to_phys(g_hda.rirb);
    g_hda.bdl       = bdl;
    g_hda.bdl_phys  = pmm_virt_to_phys(bdl);
    g_hda.ring      = ring;
    g_hda.ring_phys = pmm_virt_to_phys(ring);

    /* Configure CORB */
    uint8_t csz = rd8(mmio, HDA_REG_CORBSIZE);
    if ((csz & 0x40U) != 0U)      { g_hda.corb_entries = 256U; wr8(mmio, HDA_REG_CORBSIZE, 0x02U); }
    else if ((csz & 0x20U) != 0U) { g_hda.corb_entries = 16U;  wr8(mmio, HDA_REG_CORBSIZE, 0x01U); }
    else                          { g_hda.corb_entries = 2U;   wr8(mmio, HDA_REG_CORBSIZE, 0x00U); }
    wr32(mmio, HDA_REG_CORBLBASE, (uint32_t)(g_hda.corb_phys & 0xFFFFFFFFULL));
    wr32(mmio, HDA_REG_CORBUBASE, (uint32_t)(g_hda.corb_phys >> 32));
    wr16(mmio, HDA_REG_CORBRP, 0x8000U);
    for (uint32_t i = 0U; i < 1000U && (rd16(mmio, HDA_REG_CORBRP) & 0x8000U) == 0U; i++) { hda_delay_us(10U); }
    wr16(mmio, HDA_REG_CORBRP, 0x0000U);
    for (uint32_t i = 0U; i < 1000U && (rd16(mmio, HDA_REG_CORBRP) & 0x8000U) != 0U; i++) { hda_delay_us(10U); }
    g_hda.corb_wp = 0U;
    wr16(mmio, HDA_REG_CORBWP, 0U);
    wr8(mmio, HDA_REG_CORBCTL, 0x02U);

    /* Configure RIRB */
    uint8_t rsz = rd8(mmio, HDA_REG_RIRBSIZE);
    if ((rsz & 0x40U) != 0U)      { g_hda.rirb_entries = 256U; wr8(mmio, HDA_REG_RIRBSIZE, 0x02U); }
    else if ((rsz & 0x20U) != 0U) { g_hda.rirb_entries = 16U;  wr8(mmio, HDA_REG_RIRBSIZE, 0x01U); }
    else                          { g_hda.rirb_entries = 2U;   wr8(mmio, HDA_REG_RIRBSIZE, 0x00U); }
    wr32(mmio, HDA_REG_RIRBLBASE, (uint32_t)(g_hda.rirb_phys & 0xFFFFFFFFULL));
    wr32(mmio, HDA_REG_RIRBUBASE, (uint32_t)(g_hda.rirb_phys >> 32));
    wr16(mmio, HDA_REG_RIRBWP, 0x8000U);
    wr16(mmio, HDA_REG_RINTCNT, 1U);
    g_hda.rirb_rp = 0U;
    wr8(mmio, HDA_REG_RIRBSTS, 0x05U);
    wr8(mmio, HDA_REG_RIRBCTL, 0x03U); /* DMA_EN | RINTCTL (INTCTL=0 keeps IRQ masked) */
    hda_delay_ms(2U);

    /* 3. Probe present codecs for an analog Speaker/LineOut/HP output path */
    bool codec_ok = false;
    for (uint8_t c = 0U; c < 15U; c++) {
        if ((statests & (uint16_t)(1U << c)) != 0U) {
            if (hda_probe_codec(c)) {
                codec_ok = true;
                break;
            }
        }
    }
    if (!codec_ok) { return false; }

    /* 4. Configure Output Stream 0 cyclic BDL (16 x 4 KiB = 64 KiB silent ring) */
    for (uint32_t i = 0U; i < HDA_BDL_ENTRIES; i++) {
        g_hda.bdl[i].addr = g_hda.ring_phys + (uint64_t)i * HDA_BDL_CHUNK;
        g_hda.bdl[i].len  = HDA_BDL_CHUNK;
        g_hda.bdl[i].ioc  = 0U;
    }

    volatile uint8_t *sd = g_hda.out_sd;
    wr8(sd, HDA_SD_CTL, 0x00U);
    hda_delay_ms(1U);
    wr8(sd, HDA_SD_CTL, 0x01U); /* SRST = 1 */
    for (uint32_t ms = 0U; ms < 50U && (rd8(sd, HDA_SD_CTL) & 0x01U) == 0U; ms++) { hda_delay_ms(1U); }
    wr8(sd, HDA_SD_CTL, 0x00U); /* SRST = 0 */
    for (uint32_t ms = 0U; ms < 50U && (rd8(sd, HDA_SD_CTL) & 0x01U) != 0U; ms++) { hda_delay_ms(1U); }

    wr8(sd, HDA_SD_STS, 0x1CU); /* Clear status bits */
    wr32(sd, HDA_SD_CBL, HDA_RING_BYTES);
    wr16(sd, HDA_SD_LVI, (uint16_t)(HDA_BDL_ENTRIES - 1U));
    wr16(sd, HDA_SD_FMT, HDA_PCM_FORMAT);
    wr32(sd, HDA_SD_BDLPL, (uint32_t)(g_hda.bdl_phys & 0xFFFFFFFFULL));
    wr32(sd, HDA_SD_BDLPU, (uint32_t)(g_hda.bdl_phys >> 32));

    /* Set stream tag = 1 (bits 23:20) and RUN = 1 (bit 1) */
    wr32(sd, HDA_SD_CTL, ((uint32_t)HDA_STREAM_TAG << 20) | 0x02U);

    g_hda.online = true;
    g_hda.last_hw_pos = rd32(sd, HDA_SD_LPIB) % HDA_RING_BYTES;
    g_hda.write_pos = (g_hda.last_hw_pos + 4096U) % HDA_RING_BYTES;
    g_hda.queued_bytes = 0U;

    hda_apply_output_controls_locked();
    return true;
}

static void hda_service_thread(void *arg)
{
    (void)arg;
    uint32_t jack_ticks = 0U;
    for (;;) {
        hda_acquire();
        hda_advance_hw_locked();
        if (++jack_ticks >= 30U) { /* ~450 ms HP jack sense check */
            jack_ticks = 0U;
            (void)hda_poll_hp_jack_locked();
        }
        hda_release();
        sched_sleep_ms(15ULL);
    }
}

bool hda_start_thread(void)
{
    if (!g_hda.online || g_hda.thread_started) { return false; }
    int tid = kthread_create("hda-svc", hda_service_thread, NULL, false);
    if (tid > 0) {
        g_hda.thread_started = true;
        return true;
    }
    return false;
}

bool hda_is_online(void) { return g_hda.online; }

bool hda_get_info(struct eagleos_audio_info *out)
{
    if (out == NULL) { return false; }
    memset(out, 0, sizeof(*out));
    if (!g_hda.online) { return false; }
    hda_acquire();
    out->online          = 1U;
    out->volume          = g_hda.volume;
    out->muted           = g_hda.muted;
    out->route_mode      = g_hda.route_mode;
    out->hp_plugged      = g_hda.hp_plugged ? 1U : 0U;
    out->codec_addr      = g_hda.codec_addr;
    out->spk_pin         = g_hda.spk_pin;
    out->hp_pin          = g_hda.hp_pin;
    out->sample_rate     = 48000U;
    out->channels        = 2U;
    out->bits_per_sample = 16U;
    out->codec_vendor    = g_hda.codec_vendor;
    out->pci_id          = g_hda.pci_id;
    out->bytes_written   = g_hda.bytes_written;
    hda_release();
    return true;
}

bool hda_get_diag(struct hda_diag_info *out)
{
    if (out == NULL) { return false; }
    memset(out, 0, sizeof(*out));
    if (!hda_get_info(&out->pub)) { return false; }
    hda_acquire();
    hda_advance_hw_locked();
    out->pci_bus     = g_hda.pci_bus;
    out->pci_slot    = g_hda.pci_slot;
    out->pci_func    = g_hda.pci_func;
    out->bar0_phys   = g_hda.bar0_phys;
    out->iss         = g_hda.iss;
    out->oss         = g_hda.oss;
    out->afg_nid     = g_hda.afg_nid;
    out->spk_dac     = g_hda.spk_dac;
    out->hp_dac      = g_hda.hp_dac;
    out->dac_nsteps  = g_hda.dac_nsteps;
    out->lpib        = rd32(g_hda.out_sd, HDA_SD_LPIB);
    out->ring_queued = g_hda.queued_bytes;
    hda_release();
    return true;
}

int hda_set_volume(const struct eagleos_audio_vol *vol)
{
    if (!g_hda.online || vol == NULL) { return -ENODEV; }
    hda_acquire();
    g_hda.volume = (vol->volume > 100U) ? 100U : vol->volume;
    g_hda.muted  = (vol->muted != 0U) ? 1U : 0U;
    if (vol->route_mode <= EAGLEOS_AUDIO_ROUTE_BOTH) {
        g_hda.route_mode = vol->route_mode;
    }
    hda_apply_output_controls_locked();
    hda_release();
    return 0;
}

bool hda_can_write(void)
{
    if (!g_hda.online) { return false; }
    hda_acquire();
    hda_advance_hw_locked();
    bool ok = (g_hda.queued_bytes + 4096U < HDA_RING_BYTES);
    hda_release();
    return ok;
}

int64_t hda_write_pcm(const void *buf, size_t count, bool nonblock)
{
    if (!g_hda.online) { return -ENODEV; }
    if (buf == NULL)   { return -EINVAL; }
    count &= ~3U; /* Align to 4-byte Stereo S16LE frames */
    if (count == 0U) { return 0; }

    const uint8_t *src = (const uint8_t *)buf;
    size_t done = 0U;

    while (done < count) {
        hda_acquire();
        hda_advance_hw_locked();

        if (g_hda.queued_bytes == 0U) {
            g_hda.write_pos = (g_hda.last_hw_pos + 4096U) % HDA_RING_BYTES;
            g_hda.queued_bytes = 4096U;
        }
        uint32_t max_q = HDA_RING_BYTES - 4096U; /* Keep 4 KiB safety guard ahead of LPIB */
        uint32_t avail = (g_hda.queued_bytes < max_q) ? (max_q - g_hda.queued_bytes) : 0U;
        avail &= ~3U;

        if (avail == 0U) {
            hda_release();
            if (done > 0U) { return (int64_t)done; }
            if (nonblock)  { return -EAGAIN; }
            if (sched_has_pending_fatal_signal()) { return -EINTR; }
            sched_sleep_ms(10ULL);
            continue;
        }

        size_t take = count - done;
        if (take > (size_t)avail) { take = (size_t)avail; }

        /* Software volume scaling fallback when codec has no HW amp steps (or muted) */
        bool sw_scale = (g_hda.muted != 0U) || (g_hda.dac_nsteps == 0U);
        int32_t sw_gain = (g_hda.muted != 0U) ? 0 : ((int32_t)g_hda.volume * 256) / 100;

        size_t rem = take;
        while (rem > 0U) {
            uint32_t contiguous = HDA_RING_BYTES - g_hda.write_pos;
            size_t chunk = (rem < (size_t)contiguous) ? rem : (size_t)contiguous;
            if (!sw_scale) {
                memcpy(g_hda.ring + g_hda.write_pos, src + done, chunk);
            } else {
                const int16_t *in_s = (const int16_t *)(const void *)(src + done);
                int16_t *out_s = (int16_t *)(void *)(g_hda.ring + g_hda.write_pos);
                size_t samples = chunk / 2U;
                for (size_t i = 0U; i < samples; i++) {
                    out_s[i] = (int16_t)(((int32_t)in_s[i] * sw_gain) >> 8);
                }
            }
            g_hda.write_pos = (g_hda.write_pos + (uint32_t)chunk) % HDA_RING_BYTES;
            g_hda.queued_bytes += (uint32_t)chunk;
            g_hda.bytes_written += (uint64_t)chunk;
            done += chunk;
            rem -= chunk;
        }
        hda_release();
    }
    return (int64_t)done;
}

int hda_drain(void)
{
    if (!g_hda.online) { return -ENODEV; }
    for (uint32_t tries = 0U; tries < 80U; tries++) {
        hda_acquire();
        hda_advance_hw_locked();
        uint32_t q = g_hda.queued_bytes;
        hda_release();
        if (q == 0U) { return 0; }
        if (sched_has_pending_fatal_signal()) { return -EINTR; }
        sched_sleep_ms(10ULL);
    }
    return 0;
}

void hda_flush(void)
{
    if (!g_hda.online) { return; }
    hda_acquire();
    memset(g_hda.ring, 0, HDA_RING_BYTES);
    uint32_t hw = rd32(g_hda.out_sd, HDA_SD_LPIB) % HDA_RING_BYTES;
    g_hda.last_hw_pos = hw;
    g_hda.write_pos = (hw + 4096U) % HDA_RING_BYTES;
    g_hda.queued_bytes = 0U;
    hda_release();
}
