#ifndef EAGLEOS_WM_H
#define EAGLEOS_WM_H

#include <stdint.h>

#define EAGLE_WM_SOCK_PATH "/run/eagle-wm.sock"
#define EAGLE_WM_MAGIC     0x45574D31U /* "EWM1" */
#define EAGLE_SHM_MAGIC    0x4553484DU /* "ESHM" */

/* Client -> Compositor message types */
#define WM_MSG_CREATE      1U  /* a=w, b=h, c=x (-1 auto), d=y (-1 auto), text=title */
#define WM_MSG_DAMAGE      2U  /* win_id, a=x, b=y, c=w, d=h (0,0,0,0 = full) */
#define WM_MSG_SET_TITLE   3U  /* win_id, text=title */
#define WM_MSG_SET_MENU    4U  /* win_id, text="Item1|Item2|Item3" (Global Menu bar) */
#define WM_MSG_DESTROY     5U  /* win_id */
#define WM_MSG_SET_CONFIG  6U  /* a=wallpaper_theme (0..3, -1 keep), b=dock_intellihide (0/1, -1 keep) */
#define WM_MSG_SET_CURSOR  7U  /* win_id, a=WM_CURSOR_* (0=arrow, 1=ibeam) */

#define WM_CURSOR_ARROW    0U
#define WM_CURSOR_IBEAM    1U

/* Compositor -> Client message types */
#define WM_MSG_CREATED     101U /* win_id, a=w, b=h, flags=WM_FLAG_*, text=shm_path */
#define WM_MSG_MOUSE       102U /* win_id, a=local_x, b=local_y, c=buttons, d=dz */
#define WM_MSG_KEY         103U /* win_id, a=scancode, b=state, c=modifiers, d=codepoint */
#define WM_MSG_FOCUS       104U /* win_id, a=focused (1/0) */
#define WM_MSG_CLOSE_REQ   105U /* win_id */
#define WM_MSG_MENU_ACT    106U /* win_id, a=menu_index */
#define WM_MSG_RESIZE      107U /* win_id, a=new_w, b=new_h, flags=WM_FLAG_*, text=new_shm_path */
#define WM_MSG_ERROR       199U /* a=errno, text=reason */

/* Window / SHM flags (carried in eagle_wm_msg.flags) */
#define WM_STYLE_DEFAULT   0x0000U
#define WM_STYLE_FIXED     0x0001U
#define WM_FLAG_SHM_RING   0x0001U /* SHM begins with 4 KiB eagle_wm_shm_hdr + N pixel buffers */
#define WM_SHM_HDR_BYTES   4096U

/*
 * Lock-free multi-buffered SHM mailbox header at byte offset 0 of /dev/shm/wm_<id>_<gen>.
 * Pixel buffer i (0 <= i < num_bufs) lives at byte offset:
 *   WM_SHM_HDR_BYTES + i * frame_stride_bytes.
 *
 * With num_bufs == 3:
 *   - Client picks b not in {latest_buf, comp_buf}, draws off-screen, then stores latest_buf = b (RELEASE).
 *   - Compositor loops: b = latest_buf; comp_buf = b (SEQ_CST); if (latest_buf == b) break;
 *     blits buffer b, then stores comp_buf = -1 (RELEASE).
 * Wait-free & zero-tearing under full multi-core SMP execution.
 */
struct eagle_wm_shm_hdr {
    uint32_t magic;
    uint32_t num_bufs;
    uint32_t frame_stride_bytes;
    uint32_t width;
    uint32_t height;
    volatile uint32_t latest_buf;
    volatile int32_t  comp_buf;
    volatile uint32_t frame_seq;
};

/* Fixed-size 128-byte IPC frame over AF_UNIX SOCK_STREAM */
struct eagle_wm_msg {
    uint32_t magic;
    uint32_t type;
    uint32_t win_id;
    uint32_t flags;
    int32_t  a;
    int32_t  b;
    int32_t  c;
    int32_t  d;
    char     text[96];
};

_Static_assert(sizeof(struct eagle_wm_msg) == 128U, "eagle_wm_msg must be 128 bytes");
_Static_assert(sizeof(struct eagle_wm_shm_hdr) <= WM_SHM_HDR_BYTES, "SHM header must fit in 4 KiB");

#endif
