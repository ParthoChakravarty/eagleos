#include <eagleos_user.h>

void putc_fd(int fd, char c) { (void)sys_write(fd, &c, 1U); }

void write_str_fd(int fd, const char *s)
{
    if (s == NULL) { return; }
    size_t len = strlen(s);
    if (len > 0) { (void)sys_write(fd, s, len); }
}

void print(const char *s) { write_str_fd(1, s); }
void println(const char *s) { write_str_fd(1, s); putc_fd(1, '\n'); }

void print_u64(uint64_t value)
{
    char digits[24];
    size_t used = 0;
    if (value == 0) { putc_fd(1, '0'); return; }
    while (value != 0 && used < sizeof(digits)) {
        digits[used++] = (char)('0' + (value % 10ULL));
        value /= 10ULL;
    }
    char out[24];
    for (size_t i = 0; i < used; i++) { out[i] = digits[used - 1U - i]; }
    (void)sys_write(1, out, used);
}

void print_i64(int64_t value)
{
    if (value < 0) {
        putc_fd(1, '-');
        print_u64((uint64_t)(-(value + 1)) + 1ULL);
    } else {
        print_u64((uint64_t)value);
    }
}

void print_octal_mode(uint32_t mode)
{
    char buf[4];
    buf[0] = '0';
    buf[1] = (char)('0' + ((mode >> 6) & 7U));
    buf[2] = (char)('0' + ((mode >> 3) & 7U));
    buf[3] = (char)('0' + (mode & 7U));
    (void)sys_write(1, buf, 4U);
}

const char *strerror_code(int err)
{
    int code = (err < 0) ? -err : err;
    switch (code) {
        case ENOENT:       return "No such file or directory";
        case EEXIST:       return "File exists";
        case EISDIR:       return "Is a directory";
        case ENOTDIR:      return "Not a directory";
        case ENOTEMPTY:    return "Directory not empty";
        case EBADF:        return "Bad file descriptor";
        case EBUSY:        return "Device or resource busy";
        case EINVAL:       return "Invalid argument";
        case ENOMEM:       return "Out of memory";
        case EACCES:       return "Permission denied";
        case EFAULT:       return "Bad address";
        case ENOEXEC:      return "Exec format error";
        case EFBIG:        return "File too large";
        case ENAMETOOLONG: return "Filename too long";
        case EMFILE:       return "Too many open files";
        case EXDEV:        return "Invalid cross-device link";
        case EPERM:        return "Operation not permitted";
        case ENOSPC:       return "No space left on device";
        case ENOSYS:       return "Function not implemented";
        default:           return "Operation failed";
    }
}

void print_err(const char *prog, const char *target, int rc)
{
    write_str_fd(2, prog);
    write_str_fd(2, ": ");
    if (target != NULL && target[0] != '\0') {
        write_str_fd(2, target);
        write_str_fd(2, ": ");
    }
    write_str_fd(2, strerror_code(rc));
    putc_fd(2, '\n');
}

uint64_t parse_u64_str(const char *s, bool *ok_out)
{
    if (s == NULL || *s == '\0') {
        if (ok_out != NULL) { *ok_out = false; }
        return 0;
    }
    uint64_t value = 0;
    while (*s >= '0' && *s <= '9') {
        uint64_t digit = (uint64_t)(*s - '0');
        if (value > (UINT64_MAX - digit) / 10ULL) {
            if (ok_out != NULL) { *ok_out = false; }
            return 0;
        }
        value = value * 10ULL + digit;
        s++;
    }
    if (ok_out != NULL) { *ok_out = (*s == '\0'); }
    return value;
}
