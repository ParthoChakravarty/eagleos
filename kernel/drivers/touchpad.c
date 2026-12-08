/*
 * EagleOS v0.12.1 Precision Touchpad Multi-Touch Gesture Engine
 * Fixes touchdown/lift-off capacitive jump with 2-frame settle + post-scroll
 * cooldown, validates serial-mode Scan Time pairing, and provides smooth
 * 1-finger cursor, 2-finger vertical scroll, tap-to-click, and physical buttons.
 */
#include <eagleos/i2c_hid.h>
#include <eagleos/string.h>
#include <eagleos/syscall.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TP_MAX_TRACKED      8U
#define TP_TAP_MAX_MS       200ULL
#define TP_TAP_MAX_MOVE     18
#define TP_SCROLL_COOLDOWN  80ULL
#define TP_SCROLL_STEP      14
#define TP_CURSOR_NUM       5
#define TP_CURSOR_DEN       4
#define TP_MAX_STEP_JUMP    140

struct tp_finger {
    bool active;
    bool prev_active;
    uint8_t cid;
    int32_t x;
    int32_t y;
    int32_t prev_x;
    int32_t prev_y;
};

struct tp_frame_contact {
    bool valid;
    bool tip;
    bool confidence;
    uint8_t cid;
    int32_t x;
    int32_t y;
};

static struct hid_touchpad_layout tp_layout;
static tp_emit_fn_t tp_emit = NULL;

static struct tp_finger fingers[TP_MAX_TRACKED];
static uint8_t prev_buttons = 0U;
static int32_t prev_active_count = 0;
static int32_t settle_frames = 0;
static uint64_t scroll_cooldown_until = 0ULL;

static int32_t acc_dx = 0;
static int32_t acc_dy = 0;
static int32_t acc_scroll_y = 0;

static bool tap_armed = false;
static int32_t tap_max_fingers = 0;
static uint64_t tap_start_ms = 0ULL;
static int32_t tap_total_move = 0;

static struct tp_frame_contact serial_buf[HID_MAX_SLOTS];
static uint8_t serial_expected = 0U;
static uint8_t serial_got = 0U;
static uint8_t serial_buttons = 0U;
static uint16_t serial_scan_time = 0U;

void touchpad_init(const struct hid_touchpad_layout *layout, tp_emit_fn_t emit_cb)
{
    memset(&tp_layout, 0, sizeof(tp_layout));
    if (layout != NULL) { tp_layout = *layout; }
    tp_emit = emit_cb;
    memset(fingers, 0, sizeof(fingers));
    memset(serial_buf, 0, sizeof(serial_buf));
    prev_buttons = 0U;
    prev_active_count = 0;
    settle_frames = 0;
    scroll_cooldown_until = 0ULL;
    acc_dx = 0;
    acc_dy = 0;
    acc_scroll_y = 0;
    tap_armed = false;
    tap_max_fingers = 0;
    tap_start_ms = 0ULL;
    tap_total_move = 0;
    serial_expected = 0U;
    serial_got = 0U;
    serial_buttons = 0U;
    serial_scan_time = 0U;
}

static int32_t iabs32(int32_t v) { return (v < 0) ? -v : v; }

static struct tp_finger *find_or_alloc_finger(uint8_t cid)
{
    int free_idx = -1;
    for (size_t i = 0U; i < TP_MAX_TRACKED; i++) {
        if (fingers[i].active && fingers[i].cid == cid) { return &fingers[i]; }
        if (!fingers[i].active && free_idx < 0) { free_idx = (int)i; }
    }
    if (free_idx >= 0) {
        memset(&fingers[free_idx], 0, sizeof(fingers[free_idx]));
        fingers[free_idx].cid = cid;
        return &fingers[free_idx];
    }
    return NULL;
}

static void process_complete_frame(const struct tp_frame_contact *contacts, size_t n_contacts,
                                   uint8_t buttons, uint64_t now_ms)
{
    bool seen[TP_MAX_TRACKED];
    memset(seen, 0, sizeof(seen));
    for (size_t i = 0U; i < TP_MAX_TRACKED; i++) {
        fingers[i].prev_active = fingers[i].active;
        fingers[i].prev_x = fingers[i].x;
        fingers[i].prev_y = fingers[i].y;
    }

    int32_t active_now = 0;
    for (size_t i = 0U; i < n_contacts; i++) {
        if (!contacts[i].valid) { continue; }
        /* Ignore bogus (0,0) touchdown/release glitch coordinates */
        if (contacts[i].tip && contacts[i].confidence &&
            !(contacts[i].x == 0 && contacts[i].y == 0)) {
            struct tp_finger *f = find_or_alloc_finger(contacts[i].cid);
            if (f != NULL) {
                size_t idx = (size_t)(f - fingers);
                if (!f->prev_active) {
                    f->prev_x = contacts[i].x;
                    f->prev_y = contacts[i].y;
                }
                f->active = true;
                f->x = contacts[i].x;
                f->y = contacts[i].y;
                seen[idx] = true;
                active_now++;
            }
        }
    }

    for (size_t i = 0U; i < TP_MAX_TRACKED; i++) {
        if (!seen[i]) { fingers[i].active = false; }
    }

    if (prev_active_count == 0 && active_now > 0 && buttons == 0U) {
        tap_armed = true;
        tap_max_fingers = active_now;
        tap_start_ms = now_ms;
        tap_total_move = 0;
    } else if (active_now > 0) {
        if (active_now > tap_max_fingers) { tap_max_fingers = active_now; }
        if (buttons != 0U) { tap_armed = false; }
    }

    int16_t emit_dx = 0;
    int16_t emit_dy = 0;
    int8_t  emit_dz = 0;

    if (active_now != prev_active_count) {
        /* Finger count changed: settle 2 frames on touchdown/transition so tapping
         * or landing a 2nd finger NEVER causes the cursor to jump down-then-up! */
        if (prev_active_count >= 2 && active_now < 2) {
            scroll_cooldown_until = now_ms + TP_SCROLL_COOLDOWN;
        }
        settle_frames = (active_now > 0) ? 2 : 0;
        acc_dx = 0;
        acc_dy = 0;
        acc_scroll_y = 0;
    } else if (settle_frames > 0) {
        settle_frames--;
        /* Keep tap motion tally honest even while settling */
        for (size_t i = 0U; i < TP_MAX_TRACKED; i++) {
            if (fingers[i].active && fingers[i].prev_active) {
                int32_t d = iabs32(fingers[i].x - fingers[i].prev_x) +
                            iabs32(fingers[i].y - fingers[i].prev_y);
                if (d < TP_MAX_STEP_JUMP) { tap_total_move += d; }
            }
        }
    } else if (active_now == 1) {
        if (now_ms >= scroll_cooldown_until) {
            for (size_t i = 0U; i < TP_MAX_TRACKED; i++) {
                if (fingers[i].active && fingers[i].prev_active) {
                    int32_t raw_dx = fingers[i].x - fingers[i].prev_x;
                    int32_t raw_dy = fingers[i].y - fingers[i].prev_y;
                    if (iabs32(raw_dx) <= TP_MAX_STEP_JUMP && iabs32(raw_dy) <= TP_MAX_STEP_JUMP) {
                        tap_total_move += iabs32(raw_dx) + iabs32(raw_dy);
                        acc_dx += raw_dx * TP_CURSOR_NUM;
                        acc_dy += raw_dy * TP_CURSOR_NUM;
                        emit_dx = (int16_t)(acc_dx / TP_CURSOR_DEN);
                        emit_dy = (int16_t)(acc_dy / TP_CURSOR_DEN);
                        acc_dx -= (int32_t)emit_dx * TP_CURSOR_DEN;
                        acc_dy -= (int32_t)emit_dy * TP_CURSOR_DEN;
                    }
                    break;
                }
            }
        }
    } else if (active_now == 2) {
        int32_t sum_dy = 0, sum_dx = 0, moved = 0;
        for (size_t i = 0U; i < TP_MAX_TRACKED; i++) {
            if (fingers[i].active && fingers[i].prev_active) {
                int32_t ddx = fingers[i].x - fingers[i].prev_x;
                int32_t ddy = fingers[i].y - fingers[i].prev_y;
                if (iabs32(ddx) <= TP_MAX_STEP_JUMP && iabs32(ddy) <= TP_MAX_STEP_JUMP) {
                    sum_dx += ddx;
                    sum_dy += ddy;
                    moved++;
                }
            }
        }
        if (moved > 0) {
            int32_t avg_dx = sum_dx / moved;
            int32_t avg_dy = sum_dy / moved;
            tap_total_move += iabs32(avg_dx) + iabs32(avg_dy);
            /* Only scroll when vertical intent dominates or matches horizontal jitter */
            if (iabs32(avg_dy) * 2 >= iabs32(avg_dx)) {
                acc_scroll_y += avg_dy;
                int32_t ticks = acc_scroll_y / TP_SCROLL_STEP;
                if (ticks != 0) {
                    acc_scroll_y -= ticks * TP_SCROLL_STEP;
                    int32_t dz32 = -ticks;
                    if (dz32 > 8)  { dz32 = 8; }
                    if (dz32 < -8) { dz32 = -8; }
                    emit_dz = (int8_t)dz32;
                }
            }
        }
    }

    if (tp_emit != NULL &&
        (emit_dx != 0 || emit_dy != 0 || emit_dz != 0 || buttons != prev_buttons)) {
        tp_emit(emit_dx, emit_dy, emit_dz, buttons);
    }

    if (prev_active_count > 0 && active_now == 0) {
        if (tap_armed && buttons == 0U && prev_buttons == 0U &&
            now_ms >= tap_start_ms && (now_ms - tap_start_ms) <= TP_TAP_MAX_MS &&
            tap_total_move <= TP_TAP_MAX_MOVE && tp_emit != NULL) {
            uint8_t tap_btn = (tap_max_fingers >= 2)
                                  ? EAGLEOS_MOUSE_BTN_RIGHT
                                  : EAGLEOS_MOUSE_BTN_LEFT;
            tp_emit(0, 0, 0, tap_btn);
            tp_emit(0, 0, 0, 0U);
        }
        tap_armed = false;
        tap_max_fingers = 0;
        tap_total_move = 0;
    }

    prev_buttons = buttons;
    prev_active_count = active_now;
}

void touchpad_process_report(const uint8_t *report, size_t len, uint64_t now_ms)
{
    if (report == NULL || len < 2U || tp_emit == NULL) { return; }

    uint8_t rid = report[0];
    const uint8_t *payload = report + 1U;
    size_t plen = len - 1U;

    if (tp_layout.has_mouse && rid == tp_layout.mouse_report_id) {
        uint8_t btns = 0U;
        if (hid_extract_field(payload, plen, &tp_layout.mouse_btn[0]) != 0) { btns |= EAGLEOS_MOUSE_BTN_LEFT; }
        if (hid_extract_field(payload, plen, &tp_layout.mouse_btn[1]) != 0) { btns |= EAGLEOS_MOUSE_BTN_RIGHT; }
        if (hid_extract_field(payload, plen, &tp_layout.mouse_btn[2]) != 0) { btns |= EAGLEOS_MOUSE_BTN_MIDDLE; }
        int16_t dx = (int16_t)hid_extract_field(payload, plen, &tp_layout.mouse_x);
        int16_t dy = (int16_t)hid_extract_field(payload, plen, &tp_layout.mouse_y);
        int8_t  dz = (int8_t)hid_extract_field(payload, plen, &tp_layout.mouse_wheel);
        if (dx != 0 || dy != 0 || dz != 0 || btns != prev_buttons) {
            prev_buttons = btns;
            tp_emit(dx, dy, dz, btns);
        }
        return;
    }

    if (!tp_layout.has_ptp || rid != tp_layout.ptp_report_id || tp_layout.slot_count == 0U) {
        return;
    }

    uint8_t btns = 0U;
    if (hid_extract_field(payload, plen, &tp_layout.btn_left) != 0)   { btns |= EAGLEOS_MOUSE_BTN_LEFT; }
    if (hid_extract_field(payload, plen, &tp_layout.btn_right) != 0)  { btns |= EAGLEOS_MOUSE_BTN_RIGHT; }
    if (hid_extract_field(payload, plen, &tp_layout.btn_middle) != 0) { btns |= EAGLEOS_MOUSE_BTN_MIDDLE; }

    int32_t ccount = tp_layout.contact_count.present
                         ? hid_extract_field(payload, plen, &tp_layout.contact_count)
                         : (int32_t)tp_layout.slot_count;
    uint16_t stime = tp_layout.scan_time.present
                         ? (uint16_t)hid_extract_field(payload, plen, &tp_layout.scan_time)
                         : 0U;

    if (tp_layout.slot_count == 1U) {
        const struct hid_contact_layout *sl = &tp_layout.slots[0];
        struct tp_frame_contact c;
        memset(&c, 0, sizeof(c));
        c.valid = true;
        c.confidence = sl->confidence.present ? (hid_extract_field(payload, plen, &sl->confidence) != 0) : true;
        c.tip = sl->tip_switch.present ? (hid_extract_field(payload, plen, &sl->tip_switch) != 0) : false;
        c.cid = sl->contact_id.present ? (uint8_t)hid_extract_field(payload, plen, &sl->contact_id) : 0U;
        c.x = hid_extract_field(payload, plen, &sl->x);
        c.y = hid_extract_field(payload, plen, &sl->y);

        if (ccount > 0) {
            /* If a previous partial serial frame has the same scan_time and a different cid,
             * append to it (some ALPS firmwares repeat ccount on packet 2!). */
            bool same_frame = (serial_expected > 1U && serial_got > 0U &&
                               serial_got < serial_expected &&
                               tp_layout.scan_time.present && stime == serial_scan_time &&
                               serial_buf[0].cid != c.cid);
            if (!same_frame) {
                serial_expected = (ccount > (int32_t)HID_MAX_SLOTS) ? (uint8_t)HID_MAX_SLOTS : (uint8_t)ccount;
                serial_got = 0U;
                serial_buttons = btns;
                serial_scan_time = stime;
            }
        } else if (serial_expected == 0U) {
            /* Pure button/release packet with ccount == 0 */
            process_complete_frame(&c, 1U, btns, now_ms);
            return;
        } else if (tp_layout.scan_time.present && stime != serial_scan_time) {
            /* Orphaned continuation from a different scan_time: discard stale partial */
            serial_expected = 0U;
            serial_got = 0U;
            return;
        }

        if (serial_got < HID_MAX_SLOTS) { serial_buf[serial_got++] = c; }
        serial_buttons |= btns;

        if (serial_got >= serial_expected) {
            uint8_t n = serial_got;
            uint8_t fbtns = serial_buttons;
            serial_expected = 0U;
            serial_got = 0U;
            serial_buttons = 0U;
            process_complete_frame(serial_buf, n, fbtns, now_ms);
        }
    } else {
        struct tp_frame_contact frame[HID_MAX_SLOTS];
        memset(frame, 0, sizeof(frame));
        uint8_t n = tp_layout.slot_count;
        if (ccount > 0 && (uint8_t)ccount < n) { n = (uint8_t)ccount; }
        for (uint8_t s = 0U; s < n; s++) {
            const struct hid_contact_layout *sl = &tp_layout.slots[s];
            frame[s].valid = true;
            frame[s].confidence = sl->confidence.present ? (hid_extract_field(payload, plen, &sl->confidence) != 0) : true;
            frame[s].tip = sl->tip_switch.present ? (hid_extract_field(payload, plen, &sl->tip_switch) != 0) : false;
            frame[s].cid = sl->contact_id.present ? (uint8_t)hid_extract_field(payload, plen, &sl->contact_id) : s;
            frame[s].x = hid_extract_field(payload, plen, &sl->x);
            frame[s].y = hid_extract_field(payload, plen, &sl->y);
        }
        process_complete_frame(frame, n, btns, now_ms);
    }
}
