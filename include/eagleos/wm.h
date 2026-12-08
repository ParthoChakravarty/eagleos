#ifndef EAGLEOS_WM_H
#define EAGLEOS_WM_H

#include <stdint.h>

#define EAGLE_WM_SOCK_PATH "/run/eagle-wm.sock"
#define EAGLE_WM_MAGIC     0x45574D31U /* "EWM1" */

/* Client -> Compositor message types */
#define WM_MSG_CREATE      1U  /* a=w, b=h, c=x (-1 auto), d=y (-1 auto), text=title */
#define WM_MSG_DAMAGE      2U  /* win_id, a=x, b=y, c=w, d=h (0,0,0,0 = full) */
#define WM_MSG_SET_TITLE   3U  /* win_id, text=title */
#define WM_MSG_SET_MENU    4U  /* win_id, text="Item1|Item2|Item3" (Global Menu bar) */
#define WM_MSG_DESTROY     5U  /* win_id */
#define WM_MSG_SET_CONFIG  6U  /* a=wallpaper_theme (0..3, -1 keep), b=dock_intellihide (0/1, -1 keep) */

/* Compositor -> Client message types */
#define WM_MSG_CREATED     101U /* win_id, a=w, b=h, text=shm_path (/dev/shm/wm_N) */
#define WM_MSG_MOUSE       102U /* win_id, a=local_x, b=local_y, c=buttons, d=dz */
#define WM_MSG_KEY         103U /* win_id, a=scancode, b=state, c=modifiers, d=codepoint */
#define WM_MSG_FOCUS       104U /* win_id, a=focused (1/0) */
#define WM_MSG_CLOSE_REQ   105U /* win_id */
#define WM_MSG_MENU_ACT    106U /* win_id, a=menu_index */
#define WM_MSG_RESIZE      107U /* win_id, a=new_w, b=new_h, text=new_shm_path */
#define WM_MSG_ERROR       199U /* a=errno, text=reason */

/* Window style flags */
#define WM_STYLE_DEFAULT   0x0000U
#define WM_STYLE_FIXED     0x0001U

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

#endif
