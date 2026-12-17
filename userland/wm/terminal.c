/*
 * EagleOS v0.22.0 Terminal.app (/Applications/Terminal.app/terminal, /bin/terminal)
 * Full Unix98 PTY GUI Terminal Emulator:
 *   - Opens /dev/ptmx + /dev/pts/<N> so isatty(), tcgetattr/tcsetattr, kilo, dash,
 *     lua, and sh foreground job control (Ctrl+C SIGINT) work natively inside GUI
 *   - Sends TIOCSWINSZ (and triggers SIGWINCH) live on window resize & maximize
 *   - VT100/ANSI cursor addressing (H/f/A/B/C/D/G), erase (J/K), reverse video (7m/27m),
 *     background/foreground colors, cursor hide/show (?25l/?25h), and DSR (6n)
 */
#include <eagleos/syscall.h>
#include <eagleos/ui.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

#define TERM_MAX_ROWS   300
#define TERM_MAX_COLS   220
#define TERM_PAD_X      10
#define TERM_PAD_Y      8
#define TERM_SB_W       10
#define TERM_BG_DEFAULT 0x0E131DU

struct term_cell {
    char ch;
    uint32_t fg;
    uint32_t bg;
};

struct term_line {
    struct term_cell cells[TERM_MAX_COLS];
    int len;
};

enum ansi_state {
    ANSI_NORM = 0,
    ANSI_ESC,
    ANSI_CSI
};

struct terminal {
    struct term_line lines[TERM_MAX_ROWS];
    int total_lines;
    int cur_row;
    int cur_col;
    int vis_cols;
    int vis_rows;
    int last_ws_cols;
    int last_ws_rows;
    int scroll_back;

    bool sb_dragging;
    int sb_grab_y;

    uint32_t cur_fg;
    uint32_t cur_bg;
    bool bold;
    bool inverse;
    bool cursor_visible;
    enum ansi_state esc;
    bool csi_private;
    int csi_params[4];
    int csi_n;
    int csi_val;
    bool csi_has_digit;

    pid_t shell_pid;
    int pty_fd;
    int in_fd;
    int out_fd;
    bool using_pty;
};

static uint32_t ansi_color(int code, bool bright)
{
    static const uint32_t norm[8] = {
        0x1E293BU, 0xFF6B6BU, 0x4ADE80U, 0xFBBF24U,
        0x60A5FAU, 0xC084FCU, 0x22D3EEU, 0xE2E8F0U
    };
    static const uint32_t hi[8] = {
        0x64748BU, 0xFCA5A5U, 0x86EFACU, 0xFDE68AU,
        0x93C5FDU, 0xD8B4FEU, 0x67E8F9U, 0xF8FAFCU
    };
    if (code >= 30 && code <= 37) { return bright ? hi[code - 30] : norm[code - 30]; }
    if (code >= 90 && code <= 97) { return hi[code - 90]; }
    if (code >= 40 && code <= 47) { return norm[code - 40]; }
    if (code >= 100 && code <= 107) { return hi[code - 100]; }
    return UI_COL_TEXT;
}

static void term_clear_line(struct term_line *ln)
{
    for (int i = 0; i < TERM_MAX_COLS; i++) {
        ln->cells[i].ch = ' ';
        ln->cells[i].fg = UI_COL_TEXT;
        ln->cells[i].bg = TERM_BG_DEFAULT;
    }
    ln->len = 0;
}

static void term_reset_buffer(struct terminal *t)
{
    for (int i = 0; i < TERM_MAX_ROWS; i++) { term_clear_line(&t->lines[i]); }
    t->total_lines = 1;
    t->cur_row = 0;
    t->cur_col = 0;
    t->scroll_back = 0;
    t->cur_fg = UI_COL_TEXT;
    t->cur_bg = TERM_BG_DEFAULT;
    t->bold = false;
    t->inverse = false;
    t->cursor_visible = true;
    t->esc = ANSI_NORM;
    t->csi_private = false;
}

static int term_viewport_base(const struct terminal *t)
{
    return (t->total_lines > t->vis_rows) ? (t->total_lines - t->vis_rows) : 0;
}

static void term_newline(struct terminal *t)
{
    t->cur_col = 0;
    if (t->cur_row + 1 < TERM_MAX_ROWS) {
        t->cur_row++;
        if (t->cur_row + 1 > t->total_lines) {
            t->total_lines = t->cur_row + 1;
            term_clear_line(&t->lines[t->cur_row]);
        }
    } else {
        memmove(&t->lines[0], &t->lines[1], (size_t)(TERM_MAX_ROWS - 1) * sizeof(struct term_line));
        term_clear_line(&t->lines[TERM_MAX_ROWS - 1]);
        t->cur_row = TERM_MAX_ROWS - 1;
        t->total_lines = TERM_MAX_ROWS;
    }
    t->scroll_back = 0;
}

static void term_send_bytes(struct terminal *t, const char *data, size_t len)
{
    if (t->in_fd < 0 || !data || len == 0U) { return; }
    (void)write(t->in_fd, data, len);
}

static void term_apply_csi(struct terminal *t, char final_ch)
{
    if (t->csi_has_digit && t->csi_n < 4) {
        t->csi_params[t->csi_n++] = t->csi_val;
    }
    int p0 = (t->csi_n > 0) ? t->csi_params[0] : 0;
    int p1 = (t->csi_n > 1) ? t->csi_params[1] : 0;

    if (t->csi_private) {
        if (p0 == 25) {
            if (final_ch == 'l') { t->cursor_visible = false; }
            else if (final_ch == 'h') { t->cursor_visible = true; }
        }
        return;
    }

    if (final_ch == 'm') {
        if (t->csi_n == 0) {
            t->cur_fg = UI_COL_TEXT;
            t->cur_bg = TERM_BG_DEFAULT;
            t->bold = false;
            t->inverse = false;
        } else {
            for (int i = 0; i < t->csi_n; i++) {
                int p = t->csi_params[i];
                if (p == 0) {
                    t->cur_fg = UI_COL_TEXT;
                    t->cur_bg = TERM_BG_DEFAULT;
                    t->bold = false;
                    t->inverse = false;
                } else if (p == 1) { t->bold = true; }
                else if (p == 7)   { t->inverse = true; }
                else if (p == 22)  { t->bold = false; }
                else if (p == 27)  { t->inverse = false; }
                else if ((p >= 30 && p <= 37) || (p >= 90 && p <= 97)) {
                    t->cur_fg = ansi_color(p, t->bold);
                } else if (p == 39) { t->cur_fg = UI_COL_TEXT; }
                else if ((p >= 40 && p <= 47) || (p >= 100 && p <= 107)) {
                    t->cur_bg = ansi_color(p, false);
                } else if (p == 49) { t->cur_bg = TERM_BG_DEFAULT; }
            }
        }
    } else if (final_ch == 'K') {
        struct term_line *ln = &t->lines[t->cur_row];
        if (p0 == 0) {
            for (int c = t->cur_col; c < TERM_MAX_COLS; c++) {
                ln->cells[c].ch = ' ';
                ln->cells[c].fg = UI_COL_TEXT;
                ln->cells[c].bg = TERM_BG_DEFAULT;
            }
            if (ln->len > t->cur_col) { ln->len = t->cur_col; }
        } else if (p0 == 1) {
            int lim = (t->cur_col < TERM_MAX_COLS) ? t->cur_col : (TERM_MAX_COLS - 1);
            for (int c = 0; c <= lim; c++) {
                ln->cells[c].ch = ' ';
                ln->cells[c].fg = UI_COL_TEXT;
                ln->cells[c].bg = TERM_BG_DEFAULT;
            }
        } else if (p0 == 2) {
            term_clear_line(ln);
        }
    } else if (final_ch == 'J') {
        if (p0 == 2 || p0 == 3) {
            term_reset_buffer(t);
        } else if (p0 == 0) {
            struct term_line *ln = &t->lines[t->cur_row];
            for (int c = t->cur_col; c < TERM_MAX_COLS; c++) {
                ln->cells[c].ch = ' ';
                ln->cells[c].fg = UI_COL_TEXT;
                ln->cells[c].bg = TERM_BG_DEFAULT;
            }
            if (ln->len > t->cur_col) { ln->len = t->cur_col; }
            for (int r = t->cur_row + 1; r < t->total_lines; r++) {
                term_clear_line(&t->lines[r]);
            }
        }
    } else if (final_ch == 'H' || final_ch == 'f') {
        int row1 = (p0 > 0) ? p0 : 1;
        int col1 = (p1 > 0) ? p1 : 1;
        if (row1 > t->vis_rows) { row1 = t->vis_rows; }
        if (col1 > t->vis_cols) { col1 = t->vis_cols; }
        int base = term_viewport_base(t);
        int target_row = base + (row1 - 1);
        if (target_row >= TERM_MAX_ROWS) { target_row = TERM_MAX_ROWS - 1; }
        while (t->total_lines <= target_row) {
            term_clear_line(&t->lines[t->total_lines]);
            t->total_lines++;
        }
        t->cur_row = target_row;
        t->cur_col = col1 - 1;
        t->scroll_back = 0;
    } else if (final_ch == 'A') {
        int n = (p0 > 0) ? p0 : 1;
        int base = term_viewport_base(t);
        t->cur_row -= n;
        if (t->cur_row < base) { t->cur_row = base; }
    } else if (final_ch == 'B') {
        int n = (p0 > 0) ? p0 : 1;
        int base = term_viewport_base(t);
        int max_r = base + t->vis_rows - 1;
        if (max_r >= TERM_MAX_ROWS) { max_r = TERM_MAX_ROWS - 1; }
        t->cur_row += n;
        if (t->cur_row > max_r) { t->cur_row = max_r; }
        if (t->cur_row + 1 > t->total_lines) { t->total_lines = t->cur_row + 1; }
    } else if (final_ch == 'D') {
        int n = (p0 > 0) ? p0 : 1;
        t->cur_col -= n;
        if (t->cur_col < 0) { t->cur_col = 0; }
    } else if (final_ch == 'C') {
        int n = (p0 > 0) ? p0 : 1;
        t->cur_col += n;
        int lim = (t->vis_cols > 1) ? (t->vis_cols - 1) : 1;
        if (t->cur_col > lim) { t->cur_col = lim; }
    } else if (final_ch == 'G') {
        int col1 = (p0 > 0) ? p0 : 1;
        if (col1 > t->vis_cols) { col1 = t->vis_cols; }
        t->cur_col = col1 - 1;
    } else if (final_ch == 'n' && p0 == 6) {
        int base = term_viewport_base(t);
        int vr = (t->cur_row - base) + 1;
        int vc = t->cur_col + 1;
        if (vr < 1) { vr = 1; }
        if (vc < 1) { vc = 1; }
        char reply[32];
        int rlen = snprintf(reply, sizeof(reply), "\x1b[%d;%dR", vr, vc);
        if (rlen > 0) { term_send_bytes(t, reply, (size_t)rlen); }
    }
}

static void term_feed_char(struct terminal *t, char ch)
{
    if (t->esc == ANSI_ESC) {
        if (ch == '[') {
            t->esc = ANSI_CSI;
            t->csi_private = false;
            t->csi_n = 0;
            t->csi_val = 0;
            t->csi_has_digit = false;
        } else {
            t->esc = ANSI_NORM;
        }
        return;
    }
    if (t->esc == ANSI_CSI) {
        if (ch == '?' && t->csi_n == 0 && !t->csi_has_digit) {
            t->csi_private = true;
            return;
        }
        if (ch >= '0' && ch <= '9') {
            t->csi_val = t->csi_val * 10 + (ch - '0');
            t->csi_has_digit = true;
            return;
        }
        if (ch == ';') {
            if (t->csi_n < 4) { t->csi_params[t->csi_n++] = t->csi_has_digit ? t->csi_val : 0; }
            t->csi_val = 0;
            t->csi_has_digit = false;
            return;
        }
        term_apply_csi(t, ch);
        t->esc = ANSI_NORM;
        t->csi_private = false;
        return;
    }

    if (ch == 0x1B) { t->esc = ANSI_ESC; return; }
    if (ch == '\r') { t->cur_col = 0; return; }
    if (ch == '\n') { term_newline(t); return; }
    if (ch == '\b') {
        if (t->cur_col > 0) { t->cur_col--; }
        return;
    }
    if (ch == '\t') {
        int lim = (t->vis_cols > 0) ? t->vis_cols : 48;
        int next_tab = (t->cur_col + 4) & ~3;
        while (t->cur_col < next_tab && t->cur_col < lim) {
            term_feed_char(t, ' ');
        }
        return;
    }
    if ((uint8_t)ch < 0x20U || (uint8_t)ch == 0x7FU) { return; }

    int max_c = (t->vis_cols > 0 && t->vis_cols <= TERM_MAX_COLS) ? t->vis_cols : 48;
    if (t->cur_col >= max_c) { term_newline(t); }
    struct term_line *ln = &t->lines[t->cur_row];
    uint32_t fg = t->inverse ? t->cur_bg : t->cur_fg;
    uint32_t bg = t->inverse ? t->cur_fg : t->cur_bg;
    ln->cells[t->cur_col].ch = ch;
    ln->cells[t->cur_col].fg = fg;
    ln->cells[t->cur_col].bg = bg;
    t->cur_col++;
    if (t->cur_col > ln->len) { ln->len = t->cur_col; }
    t->scroll_back = 0;
}

static void term_feed_str(struct terminal *t, const char *s)
{
    while (*s != '\0') { term_feed_char(t, *s++); }
}

static void term_sync_winsize(struct terminal *t)
{
    if (!t->using_pty || t->pty_fd < 0) { return; }
    if (t->vis_cols == t->last_ws_cols && t->vis_rows == t->last_ws_rows) { return; }
    struct eagleos_winsize ws;
    ws.ws_row = (uint16_t)t->vis_rows;
    ws.ws_col = (uint16_t)t->vis_cols;
    ws.ws_xpixel = 0U;
    ws.ws_ypixel = 0U;
    (void)ioctl(t->pty_fd, EAGLEOS_TIOCSWINSZ, &ws);
    t->last_ws_cols = t->vis_cols;
    t->last_ws_rows = t->vis_rows;
}

static void term_stop_shell(struct terminal *t)
{
    if (t->using_pty) {
        if (t->pty_fd >= 0) { close(t->pty_fd); }
        t->pty_fd = -1; t->in_fd = -1; t->out_fd = -1; t->using_pty = false;
    } else {
        if (t->in_fd >= 0)  { close(t->in_fd);  t->in_fd = -1; }
        if (t->out_fd >= 0) { close(t->out_fd); t->out_fd = -1; }
    }
    if (t->shell_pid > 0) {
        (void)kill(t->shell_pid, SIGTERM);
        (void)waitpid(t->shell_pid, NULL, WNOHANG);
        t->shell_pid = -1;
    }
}

static bool term_start_shell(struct terminal *t, int wm_sock_fd, int wm_shm_fd)
{
    term_stop_shell(t);

    int mfd = open("/dev/ptmx", O_RDWR);
    if (mfd >= 0) {
        int unlock = 0;
        uint32_t ptn = 0U;
        if (ioctl(mfd, EAGLEOS_TIOCSPTLCK, &unlock) == 0 &&
            ioctl(mfd, EAGLEOS_TIOCGPTN, &ptn) == 0) {
            struct eagleos_winsize ws = {
                (uint16_t)t->vis_rows, (uint16_t)t->vis_cols, 0U, 0U
            };
            (void)ioctl(mfd, EAGLEOS_TIOCSWINSZ, &ws);

            char slave_path[32];
            snprintf(slave_path, sizeof(slave_path), "/dev/pts/%u", (unsigned)ptn);

            pid_t pid = fork();
            if (pid == 0) {
                close(mfd);
                if (wm_sock_fd > 2) { close(wm_sock_fd); }
                if (wm_shm_fd > 2)  { close(wm_shm_fd); }

                int sfd = open(slave_path, O_RDWR);
                if (sfd < 0) { _exit(126); }
                (void)dup2(sfd, 0);
                (void)dup2(sfd, 1);
                (void)dup2(sfd, 2);
                if (sfd > 2) { close(sfd); }
                (void)setpgid(0, 0);
                (void)ioctl(0, EAGLEOS_TIOCSCTTY, 0);

                (void)setenv("TERM", "xterm-256color", 1);
                char *argv[2] = { (char *)"/bin/sh", NULL };
                execv("/bin/sh", argv);
                _exit(127);
            }
            if (pid > 0) {
                int fl = fcntl(mfd, F_GETFL, 0);
                if (fl >= 0) { (void)fcntl(mfd, F_SETFL, fl | O_NONBLOCK); }
                t->shell_pid = pid;
                t->pty_fd = mfd;
                t->in_fd = mfd;
                t->out_fd = mfd;
                t->using_pty = true;
                t->last_ws_cols = t->vis_cols;
                t->last_ws_rows = t->vis_rows;
                return true;
            }
        }
        close(mfd);
    }

    int in_p[2] = { -1, -1 };
    int out_p[2] = { -1, -1 };
    if (pipe(in_p) != 0) { return false; }
    if (pipe(out_p) != 0) { close(in_p[0]); close(in_p[1]); return false; }

    pid_t pid = fork();
    if (pid < 0) {
        close(in_p[0]); close(in_p[1]); close(out_p[0]); close(out_p[1]);
        return false;
    }
    if (pid == 0) {
        (void)dup2(in_p[0], 0); (void)dup2(out_p[1], 1); (void)dup2(out_p[1], 2);
        close(in_p[0]); close(in_p[1]); close(out_p[0]); close(out_p[1]);
        if (wm_sock_fd > 2) { close(wm_sock_fd); }
        if (wm_shm_fd > 2)  { close(wm_shm_fd); }
        char *argv[2] = { (char *)"/bin/sh", NULL };
        execv("/bin/sh", argv);
        _exit(127);
    }

    close(in_p[0]);
    close(out_p[1]);
    int fl = fcntl(out_p[0], F_GETFL, 0);
    if (fl >= 0) { (void)fcntl(out_p[0], F_SETFL, fl | O_NONBLOCK); }
    t->shell_pid = pid;
    t->pty_fd = -1; t->in_fd = in_p[1]; t->out_fd = out_p[0]; t->using_pty = false;
    return true;
}

static bool term_pty_is_raw(const struct terminal *t)
{
    if (!t->using_pty || t->pty_fd < 0) { return false; }
    struct eagleos_termios ti;
    if (ioctl(t->pty_fd, EAGLEOS_TCGETS, &ti) != 0) { return false; }
    return (ti.c_lflag & (EAGLEOS_ICANON | EAGLEOS_ECHO)) == 0U;
}

static void term_render(struct ui_window *w, struct terminal *t, ui_font_t *mono)
{
    ui_win_begin_frame(w);
    struct ui_surface *s = &w->surf;
    ui_fill_rect(s, 0, 0, s->width, s->height, TERM_BG_DEFAULT);

    int cell_w = ui_text_width(mono, "M");
    if (cell_w < 6) { cell_w = 8; }
    int line_h = ui_font_line_height(mono);
    if (line_h < 14) { line_h = 16; }

    int vis_cols = (s->width - TERM_PAD_X * 2 - TERM_SB_W - 2) / cell_w;
    if (vis_cols < 16) { vis_cols = 16; }
    if (vis_cols > TERM_MAX_COLS) { vis_cols = TERM_MAX_COLS; }
    t->vis_cols = vis_cols;

    int vis_rows = (s->height - TERM_PAD_Y * 2) / line_h;
    if (vis_rows < 4) { vis_rows = 4; }
    if (vis_rows > TERM_MAX_ROWS) { vis_rows = TERM_MAX_ROWS; }
    t->vis_rows = vis_rows;

    term_sync_winsize(t);

    int max_scroll = (t->total_lines > vis_rows) ? (t->total_lines - vis_rows) : 0;
    int track_x = s->width - TERM_SB_W - 2;
    int track_y = 6;
    int track_h = s->height - 12;
    if (track_h < 16) { track_h = 16; }
    int thumb_h = (max_scroll > 0) ? ((track_h * vis_rows) / t->total_lines) : track_h;
    if (thumb_h < 22) { thumb_h = 22; }
    if (thumb_h > track_h) { thumb_h = track_h; }

    bool ldown = (w->input.buttons & EAGLEOS_MOUSE_BTN_LEFT) != 0U;
    bool lpress = ldown && ((w->input.prev_buttons & EAGLEOS_MOUSE_BTN_LEFT) == 0U);
    if (!ldown) { t->sb_dragging = false; }

    if (max_scroll > 0) {
        int range = track_h - thumb_h;
        int cur_pos = max_scroll - t->scroll_back;
        int cur_ty = track_y + ((range > 0) ? ((range * cur_pos) / max_scroll) : 0);
        bool on_bar = (w->input.mx >= track_x - 4 && w->input.mx < s->width &&
                       w->input.my >= track_y && w->input.my < track_y + track_h);
        if (lpress && on_bar) {
            if (w->input.my >= cur_ty && w->input.my < cur_ty + thumb_h) {
                t->sb_dragging = true;
                t->sb_grab_y = w->input.my - cur_ty;
            } else if (range > 0) {
                int new_ty = w->input.my - thumb_h / 2 - track_y;
                if (new_ty < 0) { new_ty = 0; }
                if (new_ty > range) { new_ty = range; }
                t->scroll_back = max_scroll - ((new_ty * max_scroll) / range);
                t->sb_dragging = true;
                t->sb_grab_y = thumb_h / 2;
            }
        } else if (t->sb_dragging && ldown && range > 0) {
            int new_ty = (w->input.my - t->sb_grab_y) - track_y;
            if (new_ty < 0) { new_ty = 0; }
            if (new_ty > range) { new_ty = range; }
            t->scroll_back = max_scroll - ((new_ty * max_scroll) / range);
        }
    }

    if (t->scroll_back < 0) { t->scroll_back = 0; }
    if (t->scroll_back > max_scroll) { t->scroll_back = max_scroll; }

    int top_row = (t->total_lines > vis_rows) ? (t->total_lines - vis_rows - t->scroll_back) : 0;
    if (top_row < 0) { top_row = 0; }

    char run_buf[TERM_MAX_COLS + 1];
    for (int vr = 0; vr < vis_rows; vr++) {
        int r = top_row + vr;
        if (r >= t->total_lines) { break; }
        int py = TERM_PAD_Y + vr * line_h;
        const struct term_line *ln = &t->lines[r];
        int row_lim = (ln->len < vis_cols) ? ln->len : vis_cols;

        int c = 0;
        while (c < row_lim) {
            if (ln->cells[c].bg == TERM_BG_DEFAULT) { c++; continue; }
            uint32_t bg = ln->cells[c].bg;
            int start_c = c;
            while (c < row_lim && ln->cells[c].bg == bg) { c++; }
            ui_fill_rect(s, TERM_PAD_X + start_c * cell_w, py,
                         (c - start_c) * cell_w, line_h, bg);
        }

        c = 0;
        while (c < row_lim) {
            if (ln->cells[c].ch == ' ') { c++; continue; }
            uint32_t fg = ln->cells[c].fg;
            int start_c = c;
            int n = 0;
            while (c < row_lim && ln->cells[c].fg == fg && n < TERM_MAX_COLS) {
                run_buf[n++] = ln->cells[c++].ch;
            }
            run_buf[n] = '\0';
            ui_draw_text(s, mono, TERM_PAD_X + start_c * cell_w, py, run_buf, fg);
        }

        if (t->cursor_visible && r == t->cur_row && t->scroll_back == 0 && t->cur_col < vis_cols) {
            int cx = TERM_PAD_X + t->cur_col * cell_w;
            if (w->input.focused) {
                ui_fill_rounded_rect(s, cx, py + 1, cell_w, line_h - 2, 2, UI_COL_ACCENT_LIGHT);
                if (t->cur_col < ln->len && ln->cells[t->cur_col].ch != ' ') {
                    char cstr[2] = { ln->cells[t->cur_col].ch, '\0' };
                    ui_draw_text(s, mono, cx, py, cstr, 0x0B1120U);
                }
            } else {
                ui_draw_outline(s, cx, py + 1, cell_w, line_h - 2, UI_COL_MUTED);
            }
        }
    }

    ui_fill_rounded_rect(s, track_x, track_y, 8, track_h, 4, 0x161D29U);
    if (max_scroll > 0) {
        int pos = max_scroll - t->scroll_back;
        int thumb_y = track_y + ((track_h - thumb_h) * pos) / max_scroll;
        bool hover = (w->input.mx >= track_x - 4 && w->input.mx < s->width);
        uint32_t col = t->sb_dragging ? UI_COL_ACCENT_LIGHT
                                      : (hover ? 0x7A8BA6U : 0x52617AU);
        ui_fill_rounded_rect(s, track_x + 1, thumb_y, 6, thumb_h, 3, col);
    }

    ui_win_end_frame(w);
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);

    struct ui_window w;
    if (!ui_win_create(&w, "Terminal", 520, 330, 20, 42)) {
        fprintf(stderr, "terminal: cannot connect to %s (start eagledm first)\n", EAGLE_WM_SOCK_PATH);
        return 1;
    }
    (void)ui_win_set_menu(&w, "Clear|Restart|Quit");
    (void)ui_win_set_cursor(&w, WM_CURSOR_IBEAM);

    ui_font_t *mono = ui_font_load(UI_FONT_MONO_PATH, 13);
    struct terminal *term = (struct terminal *)calloc(1U, sizeof(*term));
    if (!term) { ui_font_free(mono); ui_win_destroy(&w); return 1; }
    term->pty_fd = -1;
    term->in_fd = -1;
    term->out_fd = -1;
    term->shell_pid = -1;
    term->vis_cols = 60;
    term->vis_rows = 18;
    term_reset_buffer(term);

    if (!term_start_shell(term, w.sock_fd, w.shm_fd)) {
        term_feed_str(term, "\x1b[31mFailed to spawn /bin/sh\x1b[0m\n");
    }

    bool running = true;
    bool dirty = true;

    while (running) {
        if (dirty) {
            term_render(&w, term, mono);
            dirty = false;
        }

        struct pollfd pfds[2];
        nfds_t nfds = 0;
        pfds[nfds].fd = w.sock_fd; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0;
        nfds++;

        if (term->out_fd >= 0) {
            pfds[nfds].fd = term->out_fd; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0;
            nfds++;
        }

        int pr = poll(pfds, nfds, 100);
        if (pr < 0) {
            if (errno == EINTR) { continue; }
            break;
        }

        if (nfds == 2 && (pfds[1].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
            char buf[512];
            for (int burst = 0; burst < 16; burst++) {
                ssize_t n = read(term->out_fd, buf, sizeof(buf));
                if (n > 0) {
                    for (ssize_t i = 0; i < n; i++) { term_feed_char(term, buf[i]); }
                    dirty = true;
                } else if (n == 0) {
                    term_feed_str(term, "\n\x1b[90m[shell exited — click Restart in Top Panel]\x1b[0m\n");
                    term_stop_shell(term);
                    dirty = true;
                    break;
                } else {
                    break;
                }
            }
        }

        if ((pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
            struct eagle_wm_msg ev;
            int rc = ui_win_poll(&w, &ev, 0);
            if (rc < 0) { break; }
            if (rc > 0) {
                if (ev.type == WM_MSG_CLOSE_REQ) { running = false; }
                else if (ev.type == WM_MSG_FOCUS || ev.type == WM_MSG_RESIZE) { dirty = true; }
                else if (ev.type == WM_MSG_MENU_ACT) {
                    if (ev.a == 0) {
                        term_reset_buffer(term);
                        term_send_bytes(term, "\r", 1U);
                        dirty = true;
                    } else if (ev.a == 1) {
                        term_reset_buffer(term);
                        (void)term_start_shell(term, w.sock_fd, w.shm_fd);
                        dirty = true;
                    } else if (ev.a == 2) { running = false; }
                } else if (ev.type == WM_MSG_MOUSE) {
                    bool need_redraw = false;
                    if (w.input.wheel_dz != 0) {
                        term->scroll_back += (int)w.input.wheel_dz * 2;
                        need_redraw = true;
                    }
                    if (w.input.buttons != w.input.prev_buttons || term->sb_dragging ||
                        w.input.mx >= w.surf.width - 18) {
                        need_redraw = true;
                    }
                    if (need_redraw) { dirty = true; }
                } else if (ev.type == WM_MSG_KEY && w.input.key_pressed) {
                    uint16_t sc = w.input.key_scancode;
                    uint32_t cp = w.input.key_cp;
                    bool raw_tui = term_pty_is_raw(term);

                    if (sc == 0x149U) {
                        if (raw_tui) { term_send_bytes(term, "\x1b[5~", 4U); }
                        else { term->scroll_back += 8; }
                    } else if (sc == 0x151U) {
                        if (raw_tui) { term_send_bytes(term, "\x1b[6~", 4U); }
                        else { term->scroll_back -= 8; }
                    } else if (sc == 0x148U) { term_send_bytes(term, "\x1b[A", 3U); term->scroll_back = 0; }
                    else if (sc == 0x150U)   { term_send_bytes(term, "\x1b[B", 3U); term->scroll_back = 0; }
                    else if (sc == 0x14DU)   { term_send_bytes(term, "\x1b[C", 3U); term->scroll_back = 0; }
                    else if (sc == 0x14BU)   { term_send_bytes(term, "\x1b[D", 3U); term->scroll_back = 0; }
                    else if (sc == 0x147U)   { term_send_bytes(term, "\x1b[H", 3U); term->scroll_back = 0; }
                    else if (sc == 0x14FU)   { term_send_bytes(term, "\x1b[F", 3U); term->scroll_back = 0; }
                    else if (sc == 0x153U)   { term_send_bytes(term, "\x1b[3~", 4U); term->scroll_back = 0; }
                    else if (sc == 0x01U)    { char c = 0x1B; term_send_bytes(term, &c, 1U); term->scroll_back = 0; }
                    else if (cp == '\n' || cp == '\r') {
                        char c = '\r'; term_send_bytes(term, &c, 1U); term->scroll_back = 0;
                    } else if (cp == '\b' || cp == 0x7FU) {
                        char c = 0x7F; term_send_bytes(term, &c, 1U); term->scroll_back = 0;
                    } else if (cp > 0U && cp < 0x80U) {
                        char c = (char)cp; term_send_bytes(term, &c, 1U); term->scroll_back = 0;
                    }
                    dirty = true;
                }
            }
        }
    }

    term_stop_shell(term);
    free(term);
    ui_font_free(mono);
    ui_win_destroy(&w);
    return 0;
}
