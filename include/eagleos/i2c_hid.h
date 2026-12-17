#ifndef EAGLEOS_I2C_HID_H
#define EAGLEOS_I2C_HID_H

#include <eagleos/syscall.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define HID_MAX_SLOTS 5U

struct hid_bitfield {
    bool present;
    uint16_t bit_offset;
    uint8_t bit_size;
    bool is_signed;
    int32_t logical_min;
    int32_t logical_max;
    int32_t physical_min;
    int32_t physical_max;
    int8_t  unit_exp;
    uint32_t unit;
};

struct hid_contact_layout {
    struct hid_bitfield confidence;
    struct hid_bitfield tip_switch;
    struct hid_bitfield contact_id;
    struct hid_bitfield x;
    struct hid_bitfield y;
};

struct hid_touchpad_layout {
    bool has_mouse;
    uint8_t mouse_report_id;
    struct hid_bitfield mouse_btn[3];
    struct hid_bitfield mouse_x;
    struct hid_bitfield mouse_y;
    struct hid_bitfield mouse_wheel;

    bool has_ptp;
    uint8_t ptp_report_id;
    uint16_t ptp_payload_bytes;
    uint8_t slot_count;
    struct hid_contact_layout slots[HID_MAX_SLOTS];
    struct hid_bitfield scan_time;
    struct hid_bitfield contact_count;
    struct hid_bitfield btn_left;
    struct hid_bitfield btn_right;
    struct hid_bitfield btn_middle;

    bool has_input_mode;
    uint8_t input_mode_report_id;
    uint16_t input_mode_bytes;

    bool has_selective_rep;
    uint8_t selective_rep_report_id;
    uint16_t selective_rep_bytes;
};

struct i2c_hid_status {
    bool online;
    uint8_t bus_idx;
    uint8_t addr7;
    uint16_t hid_desc_reg;
    uint16_t vendor_id;
    uint16_t product_id;
    uint16_t report_desc_len;
    uint16_t max_input_len;
    uint16_t w_input_reg;
    uint16_t w_cmd_reg;
    uint16_t w_data_reg;
    uint32_t irq_gsi;
    bool irq_active_low;
    bool irq_level_trig;
    bool ptp_mode_active;
    uint8_t last_rid;
    uint8_t ring_pkts[4][14];
    uint8_t ring_lens[4];
    uint8_t ring_count;
    uint64_t irqs_rx;
    uint64_t reports_rx;
    uint64_t ptp_reports;
    uint64_t mouse_reports;
    uint64_t scroll_events;
    uint64_t events_emitted;
    uint64_t xfer_errors;
    int32_t last_err;
    uint32_t last_tx_abrt;
};

bool hid_parse_report_descriptor(const uint8_t *desc, size_t len, struct hid_touchpad_layout *out);
int32_t hid_extract_field(const uint8_t *payload, size_t payload_len, const struct hid_bitfield *f);

typedef void (*tp_emit_fn_t)(int16_t dx, int16_t dy, int8_t dz, uint8_t buttons);

void touchpad_init(const struct hid_touchpad_layout *layout, tp_emit_fn_t emit_cb);
void touchpad_process_report(const uint8_t *report, size_t len, uint64_t now_ms);
uint64_t touchpad_next_timeout_ms(void);
void touchpad_handle_timeout(uint64_t now_ms);
void touchpad_get_config(struct eagleos_touchpad_cfg *out);
void touchpad_set_config(const struct eagleos_touchpad_cfg *cfg);

struct touchpad_diag {
    uint32_t frames_rx;
    uint32_t taps_fired;
    uint32_t taps_rejected_move;
    uint32_t taps_rejected_time;
    uint32_t drags_started;
    uint32_t last_dur_ms;
    int32_t  last_max_dmm;
    uint8_t  last_outcome;
    int32_t  phys_w_dmm;
    int32_t  phys_h_dmm;
};
void touchpad_get_diag(struct touchpad_diag *out);

bool i2c_hid_init(bool verbose);
bool i2c_hid_start_thread(void);
void i2c_hid_handle_irq(void);
bool i2c_hid_get_status(struct i2c_hid_status *out);

#endif
