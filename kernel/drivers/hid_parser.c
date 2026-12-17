/*
 * EagleOS v0.12.0 Binary HID Report Descriptor Parser
 */
#include <eagleos/i2c_hid.h>
#include <eagleos/string.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define HID_MAX_USAGES  32U
#define HID_MAX_REPORTS 32U
#define HID_MAX_DEPTH   8U

struct rep_bit_cursor {
    uint8_t kind;
    uint8_t id;
    uint16_t bits;
};

struct hid_global {
    uint16_t usage_page;
    int32_t logical_min;
    int32_t logical_max;
    int32_t physical_min;
    int32_t physical_max;
    int8_t  unit_exp;
    uint32_t unit;
    uint16_t report_size;
    uint16_t report_count;
    uint8_t report_id;
};

static uint32_t read_le_u(const uint8_t *p, uint8_t sz)
{
    uint32_t v = 0U;
    for (uint8_t i = 0U; i < sz; i++) { v |= ((uint32_t)p[i] << (i * 8U)); }
    return v;
}

static int32_t read_le_s(const uint8_t *p, uint8_t sz)
{
    uint32_t u = read_le_u(p, sz);
    if (sz == 1U && (u & 0x80U) != 0U) { return (int32_t)(u | 0xFFFFFF00U); }
    if (sz == 2U && (u & 0x8000U) != 0U) { return (int32_t)(u | 0xFFFF0000U); }
    return (int32_t)u;
}

static uint16_t get_or_advance_bits(struct rep_bit_cursor *cursors, size_t *cursor_count,
                                    uint8_t kind, uint8_t id, uint16_t add_bits)
{
    for (size_t i = 0U; i < *cursor_count; i++) {
        if (cursors[i].kind == kind && cursors[i].id == id) {
            uint16_t start = cursors[i].bits;
            cursors[i].bits = (uint16_t)(cursors[i].bits + add_bits);
            return start;
        }
    }
    if (*cursor_count < HID_MAX_REPORTS) {
        size_t idx = (*cursor_count)++;
        cursors[idx].kind = kind;
        cursors[idx].id = id;
        cursors[idx].bits = add_bits;
    }
    return 0U;
}

static uint16_t lookup_total_bytes(const struct rep_bit_cursor *cursors, size_t cursor_count,
                                   uint8_t kind, uint8_t id)
{
    for (size_t i = 0U; i < cursor_count; i++) {
        if (cursors[i].kind == kind && cursors[i].id == id) {
            return (uint16_t)((cursors[i].bits + 7U) / 8U);
        }
    }
    return 0U;
}

static void set_bf(struct hid_bitfield *f, uint16_t bit_off, uint8_t bit_sz,
                   const struct hid_global *g)
{
    if (f->present) { return; }
    f->present = true;
    f->bit_offset = bit_off;
    f->bit_size = bit_sz;
    f->is_signed = (g->logical_min < 0);
    f->logical_min = g->logical_min;
    f->logical_max = g->logical_max;
    f->physical_min = g->physical_min;
    f->physical_max = g->physical_max;
    f->unit_exp = g->unit_exp;
    f->unit = g->unit;
}

bool hid_parse_report_descriptor(const uint8_t *desc, size_t len, struct hid_touchpad_layout *out)
{
    if (desc == NULL || len < 8U || out == NULL) { return false; }
    memset(out, 0, sizeof(*out));

    struct hid_global g;
    memset(&g, 0, sizeof(g));
    struct hid_global g_stack[4];
    size_t g_sp = 0U;

    uint32_t usages[HID_MAX_USAGES];
    size_t n_usages = 0U;
    bool has_range = false;
    uint32_t u_min = 0U, u_max = 0U;

    uint32_t col_usage[HID_MAX_DEPTH];
    size_t col_depth = 0U;
    bool in_mouse_app = false;
    bool in_ptp_app = false;
    bool in_cfg_app = false;
    bool in_finger = false;
    int cur_slot = -1;

    struct hid_bitfield ptp_raw_btn[4];
    memset(ptp_raw_btn, 0, sizeof(ptp_raw_btn));

    struct rep_bit_cursor cursors[HID_MAX_REPORTS];
    size_t cursor_count = 0U;

    size_t i = 0U;
    while (i < len) {
        uint8_t b0 = desc[i++];
        if (b0 == 0xFEU) {
            if (i + 2U > len) { break; }
            uint8_t lsz = desc[i];
            i += 2U + (size_t)lsz;
            continue;
        }
        uint8_t sz_code = b0 & 0x03U;
        uint8_t sz = (sz_code == 3U) ? 4U : sz_code;
        uint8_t itype = (b0 >> 2) & 0x03U;
        uint8_t tag = (b0 >> 4) & 0x0FU;
        if (i + (size_t)sz > len) { break; }

        uint32_t u = read_le_u(desc + i, sz);
        int32_t s = (sz > 0U) ? read_le_s(desc + i, sz) : 0;
        i += (size_t)sz;

        if (itype == 1U) {
            switch (tag) {
                case 0U: g.usage_page = (uint16_t)u; break;
                case 1U: g.logical_min = s; break;
                case 2U: g.logical_max = (g.logical_min < 0) ? s : (int32_t)u; break;
                case 3U: g.physical_min = s; break;
                case 4U: g.physical_max = (g.physical_min < 0) ? s : (int32_t)u; break;
                case 5U: {
                    uint8_t n4 = (uint8_t)(u & 0x0FU);
                    g.unit_exp = (n4 >= 8U) ? (int8_t)(n4 - 16) : (int8_t)n4;
                    break;
                }
                case 6U: g.unit = u; break;
                case 7U: g.report_size = (uint16_t)u; break;
                case 8U: g.report_id = (uint8_t)u; break;
                case 9U: g.report_count = (uint16_t)u; break;
                case 10U: if (g_sp < 4U) { g_stack[g_sp++] = g; } break;
                case 11U: if (g_sp > 0U) { g = g_stack[--g_sp]; } break;
                default: break;
            }
        } else if (itype == 2U) {
            uint32_t full_u = (sz <= 2U) ? (((uint32_t)g.usage_page << 16) | (u & 0xFFFFU)) : u;
            if (tag == 0U) {
                if (n_usages < HID_MAX_USAGES) { usages[n_usages++] = full_u; }
            } else if (tag == 1U) {
                u_min = full_u;
                has_range = true;
            } else if (tag == 2U) {
                u_max = full_u;
                has_range = true;
            }
        } else if (itype == 0U) {
            if (tag == 10U) {
                uint32_t cu = (n_usages > 0U) ? usages[0] : 0U;
                if (col_depth < HID_MAX_DEPTH) { col_usage[col_depth++] = cu; }
                if (u == 1U) {
                    in_mouse_app = (cu == 0x00010002U);
                    in_ptp_app   = (cu == 0x000D0005U);
                    in_cfg_app   = (cu == 0x000D000EU);
                } else if (in_ptp_app && cu == 0x000D0022U) {
                    in_finger = true;
                    if (out->slot_count < HID_MAX_SLOTS) {
                        cur_slot = (int)out->slot_count;
                        out->slot_count++;
                    } else {
                        cur_slot = -1;
                    }
                }
            } else if (tag == 12U) {
                if (col_depth > 0U) {
                    uint32_t closed = col_usage[--col_depth];
                    if (closed == 0x000D0022U && in_ptp_app) {
                        in_finger = false;
                        cur_slot = -1;
                    }
                    if (col_depth == 0U) {
                        in_mouse_app = false;
                        in_ptp_app = false;
                        in_cfg_app = false;
                    }
                }
            } else if (tag == 8U || tag == 11U) {
                uint8_t kind = (uint8_t)((tag == 8U) ? 0U : 1U);
                uint16_t total_bits = (uint16_t)(g.report_size * g.report_count);
                uint16_t start_bit = get_or_advance_bits(cursors, &cursor_count, kind, g.report_id, total_bits);
                bool is_const = (u & 0x01U) != 0U;

                if (!is_const && g.report_size > 0U && g.report_size <= 32U) {
                    for (uint16_t k = 0U; k < g.report_count; k++) {
                        uint32_t fu = 0U;
                        if (has_range) {
                            uint32_t cand = u_min + (uint32_t)k;
                            fu = (cand <= u_max) ? cand : u_max;
                        } else if (n_usages > 0U) {
                            fu = (k < n_usages) ? usages[k] : usages[n_usages - 1U];
                        }
                        uint16_t b_off = (uint16_t)(start_bit + k * g.report_size);
                        uint8_t b_sz = (uint8_t)g.report_size;
                        uint16_t up = (uint16_t)(fu >> 16);
                        uint16_t ui = (uint16_t)(fu & 0xFFFFU);

                        if (kind == 0U && in_mouse_app) {
                            out->has_mouse = true;
                            out->mouse_report_id = g.report_id;
                            if (up == 0x09U && ui >= 1U && ui <= 3U) {
                                set_bf(&out->mouse_btn[ui - 1U], b_off, b_sz, &g);
                            } else if (up == 0x01U && ui == 0x30U) {
                                set_bf(&out->mouse_x, b_off, b_sz, &g);
                            } else if (up == 0x01U && ui == 0x31U) {
                                set_bf(&out->mouse_y, b_off, b_sz, &g);
                            } else if (up == 0x01U && ui == 0x38U) {
                                set_bf(&out->mouse_wheel, b_off, b_sz, &g);
                            }
                        } else if (kind == 0U && in_ptp_app) {
                            out->has_ptp = true;
                            out->ptp_report_id = g.report_id;
                            if (in_finger && cur_slot >= 0 && cur_slot < (int)HID_MAX_SLOTS) {
                                struct hid_contact_layout *sl = &out->slots[cur_slot];
                                if (up == 0x0DU && ui == 0x47U) {
                                    set_bf(&sl->confidence, b_off, b_sz, &g);
                                } else if (up == 0x0DU && ui == 0x42U) {
                                    set_bf(&sl->tip_switch, b_off, b_sz, &g);
                                } else if (up == 0x0DU && ui == 0x51U) {
                                    set_bf(&sl->contact_id, b_off, b_sz, &g);
                                } else if (up == 0x01U && ui == 0x30U) {
                                    set_bf(&sl->x, b_off, b_sz, &g);
                                } else if (up == 0x01U && ui == 0x31U) {
                                    set_bf(&sl->y, b_off, b_sz, &g);
                                }
                            } else {
                                if (up == 0x0DU && ui == 0x56U) {
                                    set_bf(&out->scan_time, b_off, b_sz, &g);
                                } else if (up == 0x0DU && ui == 0x54U) {
                                    set_bf(&out->contact_count, b_off, b_sz, &g);
                                } else if (up == 0x09U && ui >= 1U && ui <= 3U) {
                                    set_bf(&ptp_raw_btn[ui], b_off, b_sz, &g);
                                }
                            }
                        } else if (kind == 1U && in_cfg_app) {
                            if (up == 0x0DU && ui == 0x52U) {
                                out->has_input_mode = true;
                                out->input_mode_report_id = g.report_id;
                            } else if (up == 0x0DU && (ui == 0x57U || ui == 0x58U)) {
                                out->has_selective_rep = true;
                                out->selective_rep_report_id = g.report_id;
                            }
                        }
                    }
                }
            }

            n_usages = 0U;
            has_range = false;
            u_min = 0U;
            u_max = 0U;
        }
    }

    if (ptp_raw_btn[1].present) {
        out->btn_left   = ptp_raw_btn[1];
        out->btn_right  = ptp_raw_btn[2];
        out->btn_middle = ptp_raw_btn[3];
    } else {
        out->btn_left   = ptp_raw_btn[2];
        out->btn_right  = ptp_raw_btn[3];
    }

    if (out->has_ptp) {
        out->ptp_payload_bytes = lookup_total_bytes(cursors, cursor_count, 0U, out->ptp_report_id);
    }
    if (out->has_input_mode) {
        out->input_mode_bytes = lookup_total_bytes(cursors, cursor_count, 1U, out->input_mode_report_id);
    }
    if (out->has_selective_rep) {
        out->selective_rep_bytes = lookup_total_bytes(cursors, cursor_count, 1U, out->selective_rep_report_id);
    }

    return out->has_ptp || out->has_mouse;
}

int32_t hid_extract_field(const uint8_t *payload, size_t payload_len, const struct hid_bitfield *f)
{
    if (payload == NULL || f == NULL || !f->present || f->bit_size == 0U || f->bit_size > 32U) {
        return 0;
    }
    uint32_t val = 0U;
    for (uint8_t b = 0U; b < f->bit_size; b++) {
        uint32_t bit_pos = (uint32_t)f->bit_offset + (uint32_t)b;
        size_t byte_i = (size_t)(bit_pos / 8U);
        uint8_t bit_i = (uint8_t)(bit_pos % 8U);
        if (byte_i < payload_len && ((payload[byte_i] >> bit_i) & 1U) != 0U) {
            val |= (1U << b);
        }
    }
    if (f->is_signed && f->bit_size < 32U) {
        uint32_t sign_bit = 1U << (f->bit_size - 1U);
        if ((val & sign_bit) != 0U) {
            val |= ~(sign_bit - 1U);
        }
    }
    return (int32_t)val;
}
