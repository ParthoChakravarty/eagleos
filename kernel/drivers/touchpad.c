/*
 * EagleOS v0.22.0 Precision Touchpad Gesture Engine (libinput Tap & Drag FSM)
 * - Exact physical 0.1 mm coordinates from HID Physical Max + Unit (100x50 mm on Alps 044E:120A)
 * - Follows libinput evdev-mt-touchpad-tap.c architecture:
 *     * 1.6 mm tap movement threshold (crisp micro-aiming + zero tap drift)
 *     * Timed TP_TAPPED state (180 ms via kernel timer):
 *         - Tap #1 lift emits LEFT=1 immediately (0 ms click latency)
 *         - If 180 ms elapses -> emits LEFT=0 (clean single click)
 *         - If Tap #2 lands within 180 ms -> TP_DRAG_OR_DBL with LEFT=1 held continuously
 *         - If Tap #2 slides > 0.8 mm -> TP_DRAGGING (smooth drag, LEFT=0 on lift)
 *         - If Tap #2 lifts quickly without moving -> LEFT=0, LEFT=1, re-arms TP_TAPPED (double-click)
 *     * Smooth 2-finger scrolling with 60 ms dropout grace
 * - Honors Dell AttrMscTimestamp=watch quirk (uses monotonic kernel wall_ms)
 */
#include <eagleos/i2c_hid.h>
#include <eagleos/string.h>
#include <eagleos/syscall.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TP_MAX_TRACKED         8U
#define TP_FALLBACK_WIDTH_DMM  1000   /* 100.0 mm */
#define TP_FALLBACK_HEIGHT_DMM 500    /*  50.0 mm */
#define TP_SETTLE_FRAMES       1U     /* 1-frame initial skin-contact settle (~6 ms) */
#define TP_TAP_MOVE_DMM        16     /* 1.6 mm Euclidean radius (matches libinput 1.3 mm) */
#define TP_TAP_MAX_MS          220ULL /* max touch-down duration for a tap */
#define TP_TAPPED_TIMEOUT_MS   160ULL /* snappy single-click release window (160 ms) */
#define TP_DRAG_START_DMM      8      /* 0.8 mm slide on 2nd touch engages TP_DRAGGING */
#define TP_DOUBLE_TAP_DMM      45     /* 4.5 mm radius so moving away never triggers drag */
#define TP_SCROLL_START_DMM    14     /* 1.4 mm 2-finger slide starts scrolling */
#define TP_SCROLL_STEP_DMM     10     /* 1.0 mm per scroll tick */
#define TP_SCROLL_GRACE_MS     60ULL  /* tolerate brief 2->1 finger flicker mid-scroll */
#define TP_SCROLL_POST_COOL_MS 90ULL  /* suppress cursor move right after 2-finger scroll */
#define TP_HYST_DMM            3      /* 0.3 mm micro-jitter hysteresis */
#define TP_MAX_STEP_DMM        180    /* 18 mm single-frame sanity clamp */
#define TP_ACCEL_DEN           8

enum tp_state {
    TP_IDLE = 0,
    TP_TOUCH_1,           /* 1 finger down, deciding tap vs move */
    TP_MOVE,              /* 1 finger moving pointer */
    TP_TAPPED,            /* Tap #1 lifted: LEFT=1 sent, waiting 180 ms for Tap #2 or timeout */
    TP_DRAG_OR_DBL,       /* Tap #2 landed within 180 ms: LEFT=1 stays held */
    TP_DRAGGING,          /* Tap #2 sliding with LEFT=1 held; lift releases LEFT=0 -> TP_IDLE */
    TP_TOUCH_2,           /* 2 fingers down, deciding right-tap vs scroll */
    TP_SCROLL             /* 2-finger vertical scrolling */
};

struct tp_finger {
    bool active;
    bool prev_active;
    uint8_t cid;
    uint8_t age_frames;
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

static int32_t raw_x_min = 0, raw_x_span = 1200, phys_x_dmm = TP_FALLBACK_WIDTH_DMM;
static int32_t raw_y_min = 0, raw_y_span = 600,  phys_y_dmm = TP_FALLBACK_HEIGHT_DMM;

static enum tp_state state = TP_IDLE;
static struct tp_finger fingers[TP_MAX_TRACKED];
static uint8_t  prev_eff_buttons = 0U;

static int32_t  anchor_x = 0, anchor_y = 0;
static int32_t  hyst_x = 0, hyst_y = 0;
static int32_t  last_tap_x = 0, last_tap_y = 0;
static int32_t  touch_max_dmm = 0;
static uint64_t state_start_ms = 0ULL;
static uint64_t tapped_deadline_ms = 0ULL;
static uint64_t scroll_grace_until = 0ULL;
static uint64_t scroll_cool_until = 0ULL;

static int32_t  acc_dx = 0, acc_dy = 0, acc_scroll_y = 0;
static bool     two_finger_seen = false;

static struct tp_frame_contact serial_buf[HID_MAX_SLOTS];
static uint8_t  serial_expected = 0U;
static uint8_t  serial_got = 0U;
static uint8_t  serial_buttons = 0U;

static struct touchpad_diag tp_diag;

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

void touchpad_get_diag(struct touchpad_diag *out)
{
    if (out != NULL) { *out = tp_diag; }
}

static int32_t iabs32(int32_t v) { return (v < 0) ? -v : v; }

static int32_t axis_phys_dmm(const struct hid_bitfield *f, int32_t fallback_dmm)
{
    if (f == NULL || !f->present || f->physical_max <= f->physical_min) {
        return fallback_dmm;
    }
    int64_t span = (int64_t)f->physical_max - (int64_t)f->physical_min;
    uint32_t sys = f->unit & 0x0FU;
    int32_t dmm = fallback_dmm;

    if (sys == 1U) {
        int64_t v = span * 100LL;
        int8_t e = f->unit_exp;
        while (e > 0) { v *= 10LL; e--; }
        while (e < 0) { v /= 10LL; e++; }
        dmm = (int32_t)v;
    } else if (sys == 3U) {
        int64_t v = span * 254LL;
        int8_t e = f->unit_exp;
        while (e > 0) { v *= 10LL; e--; }
        while (e < 0) { v /= 10LL; e++; }
        dmm = (int32_t)v;
    }
    if (dmm < 300 || dmm > 2000) { return fallback_dmm; }
    return dmm;
}

static int32_t to_dmm_x(int32_t raw_x)
{
    int64_t num = (int64_t)(raw_x - raw_x_min) * (int64_t)phys_x_dmm;
    return (int32_t)(num / (int64_t)raw_x_span);
}

static int32_t to_dmm_y(int32_t raw_y)
{
    int64_t num = (int64_t)(raw_y - raw_y_min) * (int64_t)phys_y_dmm;
    return (int32_t)(num / (int64_t)raw_y_span);
}

void touchpad_init(const struct hid_touchpad_layout *layout, tp_emit_fn_t emit_cb)
{
    memset(&tp_layout, 0, sizeof(tp_layout));
    if (layout != NULL) { tp_layout = *layout; }
    tp_emit = emit_cb;

    raw_x_min = 0; raw_x_span = 1200; phys_x_dmm = TP_FALLBACK_WIDTH_DMM;
    raw_y_min = 0; raw_y_span = 600;  phys_y_dmm = TP_FALLBACK_HEIGHT_DMM;
    if (tp_layout.slot_count > 0U) {
        const struct hid_bitfield *fx = &tp_layout.slots[0].x;
        const struct hid_bitfield *fy = &tp_layout.slots[0].y;
        if (fx->present && fx->logical_max > fx->logical_min) {
            raw_x_min = fx->logical_min;
            raw_x_span = fx->logical_max - fx->logical_min;
            phys_x_dmm = axis_phys_dmm(fx, TP_FALLBACK_WIDTH_DMM);
        }
        if (fy->present && fy->logical_max > fy->logical_min) {
            raw_y_min = fy->logical_min;
            raw_y_span = fy->logical_max - fy->logical_min;
            phys_y_dmm = axis_phys_dmm(fy, TP_FALLBACK_HEIGHT_DMM);
        }
    }

    state = TP_IDLE;
    memset(fingers, 0, sizeof(fingers));
    memset(serial_buf, 0, sizeof(serial_buf));
    memset(&tp_diag, 0, sizeof(tp_diag));
    tp_diag.phys_w_dmm = phys_x_dmm;
    tp_diag.phys_h_dmm = phys_y_dmm;

    prev_eff_buttons = 0U;
    anchor_x = anchor_y = 0;
    hyst_x = hyst_y = 0;
    last_tap_x = last_tap_y = 0;
    touch_max_dmm = 0;
    state_start_ms = 0ULL;
    tapped_deadline_ms = 0ULL;
    scroll_grace_until = 0ULL;
    scroll_cool_until = 0ULL;
    acc_dx = acc_dy = acc_scroll_y = 0;
    two_finger_seen = false;
    serial_expected = 0U;
    serial_got = 0U;
    serial_buttons = 0U;
}

uint64_t touchpad_next_timeout_ms(void)
{
    if (state == TP_TAPPED) {
        return tapped_deadline_ms;
    }
    return 0ULL;
}

void touchpad_handle_timeout(uint64_t now_ms)
{
    if (state == TP_TAPPED && now_ms >= tapped_deadline_ms) {
        state = TP_IDLE;
        tapped_deadline_ms = 0ULL;
        if (prev_eff_buttons != 0U && tp_emit != NULL) {
            prev_eff_buttons = 0U;
            tp_emit(0, 0, 0, 0U);
        }
    }
}

static int32_t pointer_accel_num(int32_t dx, int32_t dy)
{
    int32_t mag = iabs32(dx) + iabs32(dy);
    int32_t base;
    if (mag <= 4)       { base = 5; }
    else if (mag <= 12) { base = 8; }
    else if (mag <= 26) { base = 12; }
    else                { base = 17; }

    if (tp_cfg.speed_level == 0U) { return (base > 4) ? (base - 3) : 3; }
    if (tp_cfg.speed_level == 2U) { return base + 4; }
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

static int32_t apply_hyst(int32_t cur, int32_t center, int32_t margin)
{
    if (cur - center > margin)  { return cur - margin; }
    if (center - cur > margin)  { return cur + margin; }
    return center;
}

static void emit_pointer_delta(int32_t raw_dx, int32_t raw_dy, int16_t *out_dx, int16_t *out_dy)
{
    if (iabs32(raw_dx) > TP_MAX_STEP_DMM || iabs32(raw_dy) > TP_MAX_STEP_DMM) {
        return;
    }
    int32_t gain = pointer_accel_num(raw_dx, raw_dy);
    acc_dx += raw_dx * gain;
    acc_dy += raw_dy * gain;
    int16_t dx = (int16_t)(acc_dx / TP_ACCEL_DEN);
    int16_t dy = (int16_t)(acc_dy / TP_ACCEL_DEN);
    acc_dx -= (int32_t)dx * TP_ACCEL_DEN;
    acc_dy -= (int32_t)dy * TP_ACCEL_DEN;
    *out_dx = dx;
    *out_dy = dy;
}

static bool dist_exceeds(int32_t x1, int32_t y1, int32_t x2, int32_t y2, int32_t thresh)
{
    int64_t dx = (int64_t)x1 - (int64_t)x2;
    int64_t dy = (int64_t)y1 - (int64_t)y2;
    int64_t t  = (int64_t)thresh;
    return (dx * dx + dy * dy) >= (t * t);
}

static void process_complete_frame(const struct tp_frame_contact *contacts, size_t n_contacts,
                                   uint8_t phys_buttons, uint64_t now_ms)
{
    tp_diag.frames_rx++;

    if (state == TP_TAPPED && now_ms >= tapped_deadline_ms) {
        touchpad_handle_timeout(now_ms);
    }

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
            int32_t nx = to_dmm_x(contacts[i].x);
            int32_t ny = to_dmm_y(contacts[i].y);
            struct tp_finger *f = find_or_alloc_finger(contacts[i].cid);
            if (f != NULL) {
                size_t idx = (size_t)(f - fingers);
                if (!f->prev_active) {
                    f->prev_x = nx;
                    f->prev_y = ny;
                    f->age_frames = 0U;
                } else if (f->age_frames < 255U) {
                    f->age_frames++;
                }
                f->active = true;
                f->x = nx;
                f->y = ny;
                seen[idx] = true;
                active_now++;
            }
        }
    }

    for (size_t i = 0U; i < TP_MAX_TRACKED; i++) {
        if (!seen[i]) {
            fingers[i].active = false;
            fingers[i].age_frames = 0U;
        }
    }

    int16_t emit_dx = 0;
    int16_t emit_dy = 0;
    int8_t  emit_dz = 0;
    bool    pulse_left_instant = false;
    bool    pulse_right_instant = false;
    bool    pulse_dblclick_release_repress = false;

    if (phys_buttons != 0U) {
        if (state == TP_TAPPED) {
            tapped_deadline_ms = 0ULL;
            if (prev_eff_buttons != 0U && tp_emit != NULL) {
                prev_eff_buttons = 0U;
                tp_emit(0, 0, 0, 0U);
            }
            state = TP_IDLE;
        }
        if (state == TP_TOUCH_1 || state == TP_DRAG_OR_DBL || state == TP_DRAGGING) {
            struct tp_finger *f0 = first_active_finger();
            if (f0 != NULL) { hyst_x = f0->x; hyst_y = f0->y; }
            state = (active_now >= 1) ? TP_MOVE : TP_IDLE;
        }
    }

    switch (state) {
        case TP_IDLE: {
            if (active_now == 1) {
                struct tp_finger *f0 = first_active_finger();
                if (f0 != NULL) {
                    anchor_x = hyst_x = f0->x;
                    anchor_y = hyst_y = f0->y;
                }
                acc_dx = acc_dy = acc_scroll_y = 0;
                touch_max_dmm = 0;
                two_finger_seen = false;
                state_start_ms = now_ms;
                state = (phys_buttons != 0U) ? TP_MOVE : TP_TOUCH_1;
            } else if (active_now >= 2) {
                struct tp_finger *f0 = first_active_finger();
                if (f0 != NULL) { anchor_x = f0->x; anchor_y = f0->y; }
                acc_dx = acc_dy = acc_scroll_y = 0;
                touch_max_dmm = 0;
                two_finger_seen = true;
                state_start_ms = now_ms;
                state = TP_TOUCH_2;
            }
            break;
        }

        case TP_TAPPED: {
            if (active_now == 1) {
                struct tp_finger *f0 = first_active_finger();
                bool close_enough = (f0 != NULL) &&
                    !dist_exceeds(f0->x, f0->y, last_tap_x, last_tap_y, TP_DOUBLE_TAP_DMM);
                if (f0 != NULL) {
                    anchor_x = hyst_x = f0->x;
                    anchor_y = hyst_y = f0->y;
                }
                acc_dx = acc_dy = acc_scroll_y = 0;
                touch_max_dmm = 0;
                state_start_ms = now_ms;
                tapped_deadline_ms = 0ULL;

                if (close_enough && tp_cfg.tap_to_click && tp_cfg.double_tap_drag && phys_buttons == 0U) {
                    state = TP_DRAG_OR_DBL;
                } else {
                    if (prev_eff_buttons != 0U && tp_emit != NULL) {
                        prev_eff_buttons = 0U;
                        tp_emit(0, 0, 0, 0U);
                    }
                    two_finger_seen = false;
                    state = TP_TOUCH_1;
                }
            } else if (active_now >= 2) {
                tapped_deadline_ms = 0ULL;
                if (prev_eff_buttons != 0U && tp_emit != NULL) {
                    prev_eff_buttons = 0U;
                    tp_emit(0, 0, 0, 0U);
                }
                acc_dx = acc_dy = acc_scroll_y = 0;
                two_finger_seen = true;
                state_start_ms = now_ms;
                state = TP_TOUCH_2;
            }
            break;
        }

        case TP_TOUCH_1: {
            if (active_now == 0) {
                uint64_t dur = (now_ms >= state_start_ms) ? (now_ms - state_start_ms) : 0ULL;
                tp_diag.last_dur_ms = (uint32_t)dur;
                tp_diag.last_max_dmm = touch_max_dmm;
                if (tp_cfg.tap_to_click && phys_buttons == 0U && dur <= TP_TAP_MAX_MS) {
                    tp_diag.taps_fired++;
                    if (two_finger_seen) {
                        pulse_right_instant = true;
                        tp_diag.last_outcome = 2U;
                        state = TP_IDLE;
                    } else if (tp_cfg.double_tap_drag) {
                        last_tap_x = anchor_x;
                        last_tap_y = anchor_y;
                        tapped_deadline_ms = now_ms + TP_TAPPED_TIMEOUT_MS;
                        tp_diag.last_outcome = 1U;
                        state = TP_TAPPED;
                    } else {
                        pulse_left_instant = true;
                        tp_diag.last_outcome = 1U;
                        state = TP_IDLE;
                    }
                } else {
                    if (tp_cfg.tap_to_click && phys_buttons == 0U) {
                        tp_diag.taps_rejected_time++;
                        tp_diag.last_outcome = 4U;
                    }
                    state = TP_IDLE;
                }
            } else if (active_now >= 2) {
                two_finger_seen = true;
                acc_scroll_y = 0;
                state = TP_TOUCH_2;
            } else {
                struct tp_finger *f = first_active_finger();
                if (f != NULL && now_ms >= scroll_cool_until) {
                    if (f->age_frames <= TP_SETTLE_FRAMES) {
                        anchor_x = hyst_x = f->x;
                        anchor_y = hyst_y = f->y;
                    } else {
                        int32_t md = iabs32(f->x - anchor_x) + iabs32(f->y - anchor_y);
                        if (md > touch_max_dmm) { touch_max_dmm = md; }
                        bool moved = dist_exceeds(f->x, f->y, anchor_x, anchor_y, TP_TAP_MOVE_DMM);
                        bool timed_out = (now_ms >= state_start_ms &&
                                          (now_ms - state_start_ms) > TP_TAP_MAX_MS);
                        if (moved || timed_out) {
                            if (moved) { tp_diag.taps_rejected_move++; }
                            else       { tp_diag.taps_rejected_time++; }
                            hyst_x = f->x;
                            hyst_y = f->y;
                            acc_dx = acc_dy = 0;
                            state = TP_MOVE;
                        }
                    }
                }
            }
            break;
        }

        case TP_DRAG_OR_DBL: {
            if (active_now == 0) {
                uint64_t dur = (now_ms >= state_start_ms) ? (now_ms - state_start_ms) : 0ULL;
                tp_diag.last_dur_ms = (uint32_t)dur;
                tp_diag.last_max_dmm = touch_max_dmm;
                if (dur <= TP_TAP_MAX_MS) {
                    tp_diag.taps_fired++;
                    tp_diag.last_outcome = 1U;
                    pulse_dblclick_release_repress = true;
                    last_tap_x = anchor_x;
                    last_tap_y = anchor_y;
                    tapped_deadline_ms = now_ms + TP_TAPPED_TIMEOUT_MS;
                    state = TP_TAPPED;
                } else {
                    tp_diag.last_outcome = 5U;
                    state = TP_IDLE;
                }
            } else if (active_now >= 2) {
                acc_scroll_y = 0;
                state = TP_TOUCH_2;
            } else {
                struct tp_finger *f = first_active_finger();
                if (f != NULL) {
                    if (f->age_frames <= TP_SETTLE_FRAMES) {
                        anchor_x = hyst_x = f->x;
                        anchor_y = hyst_y = f->y;
                    } else if (dist_exceeds(f->x, f->y, anchor_x, anchor_y, TP_DRAG_START_DMM) ||
                               (now_ms >= state_start_ms && (now_ms - state_start_ms) > TP_TAP_MAX_MS)) {
                        tp_diag.drags_started++;
                        hyst_x = f->x;
                        hyst_y = f->y;
                        acc_dx = acc_dy = 0;
                        state = TP_DRAGGING;
                    }
                }
            }
            break;
        }

        case TP_DRAGGING: {
            if (active_now == 0) {
                tp_diag.last_outcome = 5U;
                state = TP_IDLE;
            } else if (active_now >= 2) {
                acc_scroll_y = 0;
                state = TP_TOUCH_2;
            } else {
                struct tp_finger *f = first_active_finger();
                if (f != NULL && f->prev_active) {
                    int32_t nx = apply_hyst(f->x, hyst_x, TP_HYST_DMM);
                    int32_t ny = apply_hyst(f->y, hyst_y, TP_HYST_DMM);
                    int32_t dx = nx - hyst_x;
                    int32_t dy = ny - hyst_y;
                    hyst_x = nx;
                    hyst_y = ny;
                    if (dx != 0 || dy != 0) {
                        emit_pointer_delta(dx, dy, &emit_dx, &emit_dy);
                    }
                }
            }
            break;
        }

        case TP_MOVE: {
            if (active_now == 0) {
                tp_diag.last_dur_ms = (uint32_t)((now_ms >= state_start_ms) ? (now_ms - state_start_ms) : 0ULL);
                tp_diag.last_max_dmm = touch_max_dmm;
                tp_diag.last_outcome = 3U;
                state = TP_IDLE;
            } else if (active_now >= 2) {
                acc_dx = acc_dy = acc_scroll_y = 0;
                two_finger_seen = true;
                state_start_ms = now_ms;
                state = TP_TOUCH_2;
            } else {
                struct tp_finger *f = first_active_finger();
                if (f != NULL && f->prev_active && now_ms >= scroll_cool_until) {
                    int32_t nx = apply_hyst(f->x, hyst_x, TP_HYST_DMM);
                    int32_t ny = apply_hyst(f->y, hyst_y, TP_HYST_DMM);
                    int32_t dx = nx - hyst_x;
                    int32_t dy = ny - hyst_y;
                    hyst_x = nx;
                    hyst_y = ny;
                    if (dx != 0 || dy != 0) {
                        emit_pointer_delta(dx, dy, &emit_dx, &emit_dy);
                    }
                } else if (f != NULL) {
                    hyst_x = f->x;
                    hyst_y = f->y;
                }
            }
            break;
        }

        case TP_TOUCH_2: {
            if (active_now == 0) {
                if (tp_cfg.tap_to_click && phys_buttons == 0U &&
                    now_ms >= state_start_ms && (now_ms - state_start_ms) <= TP_TAP_MAX_MS) {
                    pulse_right_instant = true;
                    tp_diag.taps_fired++;
                    tp_diag.last_outcome = 2U;
                }
                state = TP_IDLE;
            } else if (active_now == 1) {
                if (now_ms > state_start_ms + TP_TAP_MAX_MS) {
                    struct tp_finger *f = first_active_finger();
                    if (f != NULL) { hyst_x = f->x; hyst_y = f->y; }
                    state = TP_MOVE;
                }
            } else {
                int32_t sum_dy = 0, sum_dx = 0, moved = 0;
                for (size_t i = 0U; i < TP_MAX_TRACKED; i++) {
                    if (fingers[i].active && fingers[i].prev_active) {
                        int32_t ddx = fingers[i].x - fingers[i].prev_x;
                        int32_t ddy = fingers[i].y - fingers[i].prev_y;
                        if (iabs32(ddx) <= TP_MAX_STEP_DMM && iabs32(ddy) <= TP_MAX_STEP_DMM) {
                            sum_dx += ddx;
                            sum_dy += ddy;
                            moved++;
                        }
                    }
                }
                if (moved > 0) {
                    int32_t avg_dy = sum_dy / moved;
                    int32_t avg_dx = sum_dx / moved;
                    acc_scroll_y += avg_dy;
                    if (iabs32(acc_scroll_y) >= TP_SCROLL_START_DMM &&
                        iabs32(acc_scroll_y) >= iabs32(avg_dx)) {
                        state = TP_SCROLL;
                        scroll_grace_until = now_ms + TP_SCROLL_GRACE_MS;
                        int32_t ticks = acc_scroll_y / TP_SCROLL_STEP_DMM;
                        if (ticks != 0) {
                            acc_scroll_y -= ticks * TP_SCROLL_STEP_DMM;
                            int32_t dz32 = tp_cfg.natural_scroll ? ticks : -ticks;
                            if (dz32 > 12)  { dz32 = 12; }
                            if (dz32 < -12) { dz32 = -12; }
                            emit_dz = (int8_t)dz32;
                        }
                    }
                }
            }
            break;
        }

        case TP_SCROLL: {
            if (active_now == 0) {
                scroll_cool_until = now_ms + TP_SCROLL_POST_COOL_MS;
                acc_scroll_y = 0;
                tp_diag.last_outcome = 6U;
                state = TP_IDLE;
            } else if (active_now == 1) {
                if (now_ms > scroll_grace_until) {
                    struct tp_finger *f = first_active_finger();
                    if (f != NULL) { hyst_x = f->x; hyst_y = f->y; }
                    scroll_cool_until = now_ms + TP_SCROLL_POST_COOL_MS;
                    acc_scroll_y = 0;
                    state = TP_MOVE;
                }
            } else {
                scroll_grace_until = now_ms + TP_SCROLL_GRACE_MS;
                int32_t sum_dy = 0, moved = 0;
                for (size_t i = 0U; i < TP_MAX_TRACKED; i++) {
                    if (fingers[i].active && fingers[i].prev_active) {
                        int32_t ddy = fingers[i].y - fingers[i].prev_y;
                        if (iabs32(ddy) <= TP_MAX_STEP_DMM) {
                            sum_dy += ddy;
                            moved++;
                        }
                    }
                }
                if (moved > 0) {
                    acc_scroll_y += (sum_dy / moved);
                    int32_t ticks = acc_scroll_y / TP_SCROLL_STEP_DMM;
                    if (ticks != 0) {
                        acc_scroll_y -= ticks * TP_SCROLL_STEP_DMM;
                        int32_t dz32 = tp_cfg.natural_scroll ? ticks : -ticks;
                        if (dz32 > 12)  { dz32 = 12; }
                        if (dz32 < -12) { dz32 = -12; }
                        emit_dz = (int8_t)dz32;
                    }
                }
            }
            break;
        }
    }

    bool tap_btn_held = (state == TP_TAPPED || state == TP_DRAG_OR_DBL || state == TP_DRAGGING);
    uint8_t eff_buttons = phys_buttons | (tap_btn_held ? EAGLEOS_MOUSE_BTN_LEFT : 0U);

    if (pulse_dblclick_release_repress && tp_emit != NULL) {
        tp_emit(0, 0, 0, phys_buttons);
        tp_emit(0, 0, 0, eff_buttons);
    } else if (tp_emit != NULL &&
               (emit_dx != 0 || emit_dy != 0 || emit_dz != 0 || eff_buttons != prev_eff_buttons)) {
        tp_emit(emit_dx, emit_dy, emit_dz, eff_buttons);
    }

    if (tp_emit != NULL && eff_buttons == 0U && prev_eff_buttons == 0U) {
        if (pulse_right_instant) {
            tp_emit(0, 0, 0, EAGLEOS_MOUSE_BTN_RIGHT);
            tp_emit(0, 0, 0, 0U);
        } else if (pulse_left_instant) {
            tp_emit(0, 0, 0, EAGLEOS_MOUSE_BTN_LEFT);
            tp_emit(0, 0, 0, 0U);
        }
    }

    prev_eff_buttons = eff_buttons;
}

void touchpad_process_report(const uint8_t *report, size_t len, uint64_t wall_ms)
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

    uint64_t now_ms = wall_ms;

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
            serial_expected = (ccount > (int32_t)HID_MAX_SLOTS) ? (uint8_t)HID_MAX_SLOTS : (uint8_t)ccount;
            serial_got = 0U;
            serial_buttons = btns;
        } else if (serial_expected == 0U) {
            process_complete_frame(&c, 1U, btns, now_ms);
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
