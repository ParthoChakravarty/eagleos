#include <eagleos_user.h>

static void print_2d(int64_t v)
{
    if (v < 10) { putc_fd(1, '0'); }
    print_i64(v);
}

static void civil_from_days(int64_t z, int64_t *y_out, int64_t *m_out, int64_t *d_out)
{
    z += 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    int64_t doe = z - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t y = yoe + era * 400;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    int64_t mp = (5 * doy + 2) / 153;
    int64_t d = doy - (153 * mp + 2) / 5 + 1;
    int64_t m = mp + (mp < 10 ? 3 : -9);
    y += (m <= 2) ? 1 : 0;
    *y_out = y;
    *m_out = m;
    *d_out = d;
}

int main(int argc, char **argv, char **envp)
{
    (void)argc; (void)argv; (void)envp;
    struct eagleos_timespec rt, mono;
    if (sys_clock_gettime(EAGLEOS_CLOCK_REALTIME, &rt) < 0 ||
        sys_clock_gettime(EAGLEOS_CLOCK_MONOTONIC, &mono) < 0) {
        write_str_fd(2, "date: clock_gettime failed\n");
        return 1;
    }

    int64_t days = rt.tv_sec / 86400;
    int64_t rem  = rt.tv_sec % 86400;
    if (rem < 0) { rem += 86400; days -= 1; }

    int64_t y = 0, m = 0, d = 0;
    civil_from_days(days, &y, &m, &d);

    int64_t hh = rem / 3600;
    int64_t mm = (rem % 3600) / 60;
    int64_t ss = rem % 60;

    print_i64(y); putc_fd(1, '-');
    print_2d(m);  putc_fd(1, '-');
    print_2d(d);  putc_fd(1, ' ');
    print_2d(hh); putc_fd(1, ':');
    print_2d(mm); putc_fd(1, ':');
    print_2d(ss);
    print(" UTC  (epoch="); print_i64(rt.tv_sec);
    print(", monotonic="); print_i64(mono.tv_sec);
    putc_fd(1, '.'); print_2d(mono.tv_nsec / 10000000);
    println("s)");
    return 0;
}
