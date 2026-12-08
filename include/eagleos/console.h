#ifndef EAGLEOS_CONSOLE_H
#define EAGLEOS_CONSOLE_H

#include <eagleos/syscall.h>
#include <eagleos/vfs.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

bool console_init(void);
void console_set_keyboard_available(bool available);
void console_force_unlock(void);
void console_set_graphics_mode(bool enabled, uint32_t owner_pid);
bool console_is_graphics_mode(void);
void console_on_process_exit(uint32_t pid);

void console_putc(char c);
void console_write(const char *text);
void console_write_n(const char *text, size_t len);
void console_clear(void);

bool console_try_getc(char *out);
int64_t console_read(char *buf, size_t count);
bool console_handle_sig_char(char c);
int console_ioctl(uint32_t req, void *arg);
void console_get_winsize(struct eagleos_winsize *out);
struct vfs_node *console_get_vnode(void);

#endif
