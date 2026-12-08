/*
 * EagleOS v0.12.3 Precision Touchpad Multi-Touch Gesture Engine
 * - Velocity-based fixed-point pointer acceleration (1.0x precision -> 2.25x fast flick)
 * - Touchdown anchor deadzone (prevents cursor drift on tap without feeling sticky)
 * - 1-finger tap-to-click (Left) & 2-finger tap (Right)
 * - Double-tap-and-drag (holds Left button on 2nd touchdown within 300 ms)
 * - Smooth 2-finger vertical scroll with post-scroll cooldown
 */
#include <eagleos/i2c_hid.h>
#include <eagleos/string.h>
#include <eagleos/syscall.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TP_MAX_TRACKED        8U
#define TP_MOVE_DEADZONE      16     /* ~1.3 mm anchor deadzone absorbs tap roll */
#define TP_DRAG_DEADZONE      6      /* crisp deadzone while dragging */
#define TP_TAP_MAX_MS         240ULL /* max duration of a single tap */
#define TP_TAP_MAX_DISP       34     /* ~2.8 mm max displacement from anchor */
#define TP_DOUBLE_TAP_MS      300ULL /* window after tap #1 to engage tap-and-drag */
#define TP_DOUBLE_TAP_RADIUS  130    /* max pad distance between tap #1 and tap #2 */
#define TP_SCROLL_COOLDOWN    80ULL
#define TP_SCROLL_STEP        14
#define TP_ACCEL_DEN          4
#define TP_MAX_STEP_JUMP      160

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
static uint8_t prev_eff_buttons = 0U;
static int32_t prev_active_count = 0;
static uint64_t scroll_cooldown_until = 0ULL;

static int32_t acc_dx = 0;
static int32_t acc_dy = 0;
static int32_t acc_scroll_y = 0;

static bool cursor_unlocked = false;
static int32_t anchor_x = 0;
static int32_t anchor_y = 0;
static int32_t last_single_x = 0;
static int32_t last_single_y = 0;

static bool tap_armed = false;
static int32_t tap_max_fingers = 0;
static uint64_t tap_start_ms = 0ULL;
static int32_t tap_max_disp = 0;

static bool tap_wait_drag = false;
static uint64_t last_tap_ms = 0ULL;
static int32_t last_tap_x = 0;
static int32_t last_tap_y = 0;
static bool tap_dragging = false;

static struct tp_frame_contact serial_buf[HID_MAX_SLOTS];
static uint8_t serial_expected = 0U;
static uint8_t serial_got = 0U;
static uint8_t serial_buttons = 0U;
static uint16_t serial_scan_time = 0U;
static struct eagleos_touchpad_cfg tp_cfg = {
    .speed_level = 1U,
    .tap_to_click = 1U,
    .double_tap_drag = 1U,
    .natural_scroll = 0U
};

void touchpad_get_config(struct eagleos_touchpad_cfg *out)
{
    if (out != NULL) { *out = tp_cfg; }
}

void touchpad_set_config(const struct eagleos_touchpad_cfg *cfg)
{
    if (cfg == NULL) { return; }
    tp_cfg.speed_level     = (cfg->speed_level <= 2U) ? cfg->speed_level : 1U;
    tp_cfg.tap_to_click    = (cfg->tap_to_click != 0U) ? 1U : 0U;
    tp_cfg.double_tap_drag = (cfg->double_tap_drag != 0U) ? 1U : 0U;
    tp_cfg.natural_scroll  = (cfg->natural_scroll != 0U) ? 1U : 0U;
}

void touchpad_init(const struct hid_touchpad_layout *layout, tp_emit_fn_t emit_cb)
{
    memset(&tp_layout, 0, sizeof(tp_layout));
    if (layout != NULL) { tp_layout = *layout; }
    tp_emit = emit_cb;
    memset(fingers, 0, sizeof(fingers));
    memset(serial_buf, 0, sizeof(serial_buf));
    prev_eff_buttons = 0U;
    prev_active_count = 0;
    scroll_cooldown_until = 0ULL;
    acc_dx = 0;
    acc_dy = 0;
    acc_scroll_y = 0;
    cursor_unlocked = false;
    anchor_x = 0;
    anchor_y = 0;
    last_single_x = 0;
    last_single_y = 0;
    tap_armed = false;
    tap_max_fingers = 0;
    tap_start_ms = 0ULL;
    tap_max_disp = 0;
    tap_wait_drag = false;
    last_tap_ms = 0ULL;
    last_tap_x = 0;
    last_tap_y = 0;
    tap_dragging = false;
    serial_expected = 0U;
    serial_got = 0U;
    serial_buttons = 0U;
    serial_scan_time = 0U;
}

static int32_t iabs32(int32_t v) { return (v < 0) ? -v : v; }

/* Smooth velocity-based fixed-point gain (numerator over TP_ACCEL_DEN=4):
 *   mag <= 4  -> 4/4 (1.00x fine pixel precision)
 *   mag <= 12 -> 5/4 (1.25x normal tracking)
 *   mag <= 24 -> 7/4 (1.75x brisk sweep)
 *   mag >  24 -> 9/4 (2.25x full-screen flick) */
static int32_t pointer_accel_num(int32_t raw_dx, int32_t raw_dy)
{
    int32_t mag = iabs32(raw_dx) + iabs32(raw_dy);
    int32_t base;
    if (mag <= 4)       { base = 4; }
    else if (mag <= 12) { base = 5; }
    else if (mag <= 24) { base = 7; }
    else                { base = 9; }

    if (tp_cfg.speed_level == 0U) { return (base > 3) ? (base - 2) : 2; }
    if (tp_cfg.speed_level == 2U) { return base + 3; }
    return base;
}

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

static struct tp_finger *first_active_finger(void)
{
    for (size_t i = 0U; i < TP_MAX_TRACKED; i++) {
        if (fingers[i].active) { return &fingers[i]; }
    }
    return NULL;
}

static void process_complete_frame(const struct tp_frame_contact *contacts, size_t n_contacts,
                                   uint8_t phys_buttons, uint64_t now_ms)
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

    if (prev_active_count == 0 && active_now > 0) {
        struct tp_finger *f0 = first_active_finger();
        if (f0 != NULL) {
            anchor_x = f0->x;
            anchor_y = f0->y;
            last_single_x = f0->x;
            last_single_y = f0->y;
        }
        cursor_unlocked = false;
        acc_dx = 0;
        acc_dy = 0;
        acc_scroll_y = 0;

        if (tp_cfg.tap_to_click && tp_cfg.double_tap_drag &&
            active_now == 1 && phys_buttons == 0U && tap_wait_drag && f0 != NULL &&
            now_ms >= last_tap_ms && (now_ms - last_tap_ms) <= TP_DOUBLE_TAP_MS &&
            iabs32(f0->x - last_tap_x) <= TP_DOUBLE_TAP_RADIUS &&
            iabs32(f0->y - last_tap_y) <= TP_DOUBLE_TAP_RADIUS) {
            tap_dragging = true;
            tap_wait_drag = false;
            tap_armed = false;
        } else {
            tap_wait_drag = false;
            tap_dragging = false;
            if (phys_buttons == 0U) {
                tap_armed = true;
                tap_max_fingers = active_now;
                tap_start_ms = now_ms;
                tap_max_disp = 0;
            } else {
                tap_armed = false;
            }
        }
    } else if (active_now != prev_active_count) {
        if (prev_active_count >= 2 && active_now < 2) {
            scroll_cooldown_until = now_ms + TP_SCROLL_COOLDOWN;
        }
        if (active_now >= 2) {
            tap_dragging = false;
            tap_wait_drag = false;
            if (active_now > tap_max_fingers) { tap_max_fingers = active_now; }
        } else if (active_now == 0) {
            tap_dragging = false;
        }
        struct tp_finger *f0 = first_active_finger();
        if (f0 != NULL) {
            anchor_x = f0->x;
            anchor_y = f0->y;
            f0->prev_x = f0->x;
            f0->prev_y = f0->y;
        }
        cursor_unlocked = false;
        acc_dx = 0;
        acc_dy = 0;
        acc_scroll_y = 0;
    }

    if (phys_buttons != 0U) {
        tap_armed = false;
        tap_wait_drag = false;
        tap_dragging = false;
    }

    uint8_t eff_buttons = phys_buttons | (tap_dragging ? EAGLEOS_MOUSE_BTN_LEFT : 0U);
    int16_t emit_dx = 0;
    int16_t emit_dy = 0;
    int8_t  emit_dz = 0;

    if (active_now == 1 && prev_active_count == 1) {
        struct tp_finger *f = first_active_finger();
        if (f != NULL && f->prev_active && now_ms >= scroll_cooldown_until) {
            last_single_x = f->x;
            last_single_y = f->y;

            int32_t disp = iabs32(f->x - anchor_x) + iabs32(f->y - anchor_y);
            if (disp > tap_max_disp) { tap_max_disp = disp; }

            int32_t dz_thresh = (tap_dragging || phys_buttons != 0U)
                                    ? TP_DRAG_DEADZONE : TP_MOVE_DEADZONE;
            if (!cursor_unlocked) {
                if (disp >= dz_thresh ||
                    (now_ms >= tap_start_ms && (now_ms - tap_start_ms) >= 150ULL)) {
                    cursor_unlocked = true;
                    f->prev_x = f->x;
                    f->prev_y = f->y;
                }
            }

            if (cursor_unlocked) {
                int32_t raw_dx = f->x - f->prev_x;
                int32_t raw_dy = f->y - f->prev_y;
                if (iabs32(raw_dx) <= TP_MAX_STEP_JUMP && iabs32(raw_dy) <= TP_MAX_STEP_JUMP) {
                    int32_t gain = pointer_accel_num(raw_dx, raw_dy);
                    acc_dx += raw_dx * gain;
                    acc_dy += raw_dy * gain;
                    emit_dx = (int16_t)(acc_dx / TP_ACCEL_DEN);
                    emit_dy = (int16_t)(acc_dy / TP_ACCEL_DEN);
                    acc_dx -= (int32_t)emit_dx * TP_ACCEL_DEN;
                    acc_dy -= (int32_t)emit_dy * TP_ACCEL_DEN;
                }
            }
        }
    } else if (active_now == 2 && prev_active_count == 2) {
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
            tap_max_disp += iabs32(avg_dx) + iabs32(avg_dy);
            if (iabs32(avg_dy) * 2 >= iabs32(avg_dx)) {
                acc_scroll_y += avg_dy;
                int32_t ticks = acc_scroll_y / TP_SCROLL_STEP;
                if (ticks != 0) {
                    acc_scroll_y -= ticks * TP_SCROLL_STEP;
                    int32_t dz32 = tp_cfg.natural_scroll ? ticks : -ticks;
                    if (dz32 > 8)  { dz32 = 8; }
                    if (dz32 < -8) { dz32 = -8; }
                    emit_dz = (int8_t)dz32;
                }
            }
        }
    }

    if (tp_emit != NULL &&
        (emit_dx != 0 || emit_dy != 0 || emit_dz != 0 || eff_buttons != prev_eff_buttons)) {
        tp_emit(emit_dx, emit_dy, emit_dz, eff_buttons);
    }

    if (prev_active_count > 0 && active_now == 0) {
        if (tp_cfg.tap_to_click && tap_armed && eff_buttons == 0U && prev_eff_buttons == 0U &&
            now_ms >= tap_start_ms && (now_ms - tap_start_ms) <= TP_TAP_MAX_MS &&
            tap_max_disp <= TP_TAP_MAX_DISP && tp_emit != NULL) {
            if (tap_max_fingers >= 2) {
                tp_emit(0, 0, 0, EAGLEOS_MOUSE_BTN_RIGHT);
                tp_emit(0, 0, 0, 0U);
            } else {
                tp_emit(0, 0, 0, EAGLEOS_MOUSE_BTN_LEFT);
                tp_emit(0, 0, 0, 0U);
                tap_wait_drag = true;
                last_tap_ms = now_ms;
                last_tap_x = last_single_x;
                last_tap_y = last_single_y;
            }
        }
        tap_armed = false;
        tap_max_fingers = 0;
        tap_max_disp = 0;
    }

    prev_eff_buttons = eff_buttons;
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
        if (dx != 0 || dy != 0 || dz != 0 || btns != prev_eff_buttons) {
            prev_eff_buttons = btns;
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
            process_complete_frame(&c, 1U, btns, now_ms);
            return;
        } else if (tp_layout.scan_time.present && stime != serial_scan_time) {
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
