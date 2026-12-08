/*
 * EagleOS v0.9.0 Declarative TOML Init & Service Supervisor (PID 1).
 *
 * Reads /etc/eagled.toml, manages [[service]] units with dependency ordering
 * and restart policies, reaps orphaned children, and serves live control
 * commands over AF_UNIX /run/eagled.sock (used by /bin/eaglectl).
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef __eagleos__
#include <eagleos/syscall.h>
#endif

#define EAGLED_MAX_SERVICES 16
#define EAGLED_MAX_ITEMS    16
#define EAGLED_STR_MAX      128
#define EAGLED_DEFAULT_CFG  "/etc/eagled.toml"
#define EAGLED_DEFAULT_SOCK "/run/eagled.sock"

enum restart_policy {
    RESTART_NO = 0,
    RESTART_ON_FAILURE,
    RESTART_ALWAYS
};

enum svc_state {
    SVC_STOPPED = 0,
    SVC_RUNNING,
    SVC_EXITED,
    SVC_FAILED
};

struct service_unit {
    char name[64];
    char exec_path[EAGLED_STR_MAX];
    char args[EAGLED_MAX_ITEMS][EAGLED_STR_MAX];
    size_t argc;
    char after[EAGLED_MAX_ITEMS][64];
    size_t after_count;
    char env[EAGLED_MAX_ITEMS][EAGLED_STR_MAX];
    size_t env_count;
    enum restart_policy restart;
    bool tty;
    bool autostart;
    bool user_stopped;

    enum svc_state state;
    pid_t pid;
    int last_exit;
    unsigned int starts;
};

static struct service_unit services[EAGLED_MAX_SERVICES];
static size_t service_count = 0;
static const char *cfg_path = EAGLED_DEFAULT_CFG;
static const char *sock_path = EAGLED_DEFAULT_SOCK;
static volatile sig_atomic_t daemon_shutdown = 0;

static void trigger_kernel_sysctl(uint32_t cmd)
{
#ifdef __eagleos__
    int64_t ret;
    asm volatile("syscall"
                 : "=a"(ret)
                 : "a"(SYS_SYSCTL), "D"((uint64_t)cmd)
                 : "rcx", "r11", "memory");
    (void)ret;
#else
    (void)cmd;
    daemon_shutdown = 1;
#endif
}

static char *trim_ws(char *s)
{
    while (*s != '\0' && isspace((unsigned char)*s)) { s++; }
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1])) { s[--n] = '\0'; }
    return s;
}

static void strip_comment(char *line)
{
    bool in_str = false;
    for (char *p = line; *p != '\0'; p++) {
        if (*p == '"' && (p == line || p[-1] != '\\')) {
            in_str = !in_str;
        } else if (*p == '#' && !in_str) {
            *p = '\0';
            break;
        }
    }
}

static bool parse_quoted_string(const char *src, char *out, size_t cap)
{
    const char *p = src;
    while (*p != '\0' && isspace((unsigned char)*p)) { p++; }
    if (*p != '"') { return false; }
    p++;
    size_t len = 0;
    while (*p != '\0' && *p != '"') {
        if (*p == '\\' && p[1] != '\0') { p++; }
        if (len + 1 < cap) { out[len++] = *p; }
        p++;
    }
    if (*p != '"') { return false; }
    out[len] = '\0';
    return true;
}

static size_t parse_string_array(const char *src, char out[][EAGLED_STR_MAX], size_t max_items)
{
    const char *p = strchr(src, '[');
    if (!p) { return 0; }
    p++;
    size_t count = 0;
    while (*p != '\0' && *p != ']' && count < max_items) {
        while (*p != '\0' && (isspace((unsigned char)*p) || *p == ',')) { p++; }
        if (*p == ']' || *p == '\0') { break; }
        if (*p != '"') { break; }
        p++;
        size_t len = 0;
        while (*p != '\0' && *p != '"') {
            if (*p == '\\' && p[1] != '\0') { p++; }
            if (len + 1 < EAGLED_STR_MAX) { out[count][len++] = *p; }
            p++;
        }
        out[count][len] = '\0';
        if (*p == '"') { p++; }
        count++;
    }
    return count;
}

static size_t parse_name_array(const char *src, char out[][64], size_t max_items)
{
    char tmp[EAGLED_MAX_ITEMS][EAGLED_STR_MAX];
    size_t n = parse_string_array(src, tmp, max_items < EAGLED_MAX_ITEMS ? max_items : EAGLED_MAX_ITEMS);
    for (size_t i = 0; i < n; i++) {
        snprintf(out[i], 64, "%.63s", tmp[i]);
    }
    return n;
}

static int find_service_index(const char *name)
{
    for (size_t i = 0; i < service_count; i++) {
        if (strcmp(services[i].name, name) == 0) {
            return (int)i;
        }
    }
    return -1;
}

static bool load_config_file(const char *path, bool preserve_running)
{
    FILE *fp = fopen(path, "r");
    if (!fp) { return false; }

    static struct service_unit parsed[EAGLED_MAX_SERVICES];
    memset(parsed, 0, sizeof(parsed));
    size_t count = 0;
    struct service_unit *cur = NULL;

    char line[512];
    while (fgets(line, sizeof(line), fp) != NULL) {
        strip_comment(line);
        char *t = trim_ws(line);
        if (*t == '\0') { continue; }

        if (strcmp(t, "[[service]]") == 0) {
            if (count >= EAGLED_MAX_SERVICES) { cur = NULL; continue; }
            cur = &parsed[count++];
            memset(cur, 0, sizeof(*cur));
            cur->restart = RESTART_NO;
            cur->autostart = true;
            cur->tty = false;
            cur->state = SVC_STOPPED;
            continue;
        }

        if (!cur) { continue; }

        char *eq = strchr(t, '=');
        if (!eq) { continue; }
        *eq = '\0';
        char *key = trim_ws(t);
        char *val = trim_ws(eq + 1);

        if (strcmp(key, "name") == 0) {
            (void)parse_quoted_string(val, cur->name, sizeof(cur->name));
        } else if (strcmp(key, "exec") == 0) {
            (void)parse_quoted_string(val, cur->exec_path, sizeof(cur->exec_path));
        } else if (strcmp(key, "args") == 0) {
            cur->argc = parse_string_array(val, cur->args, EAGLED_MAX_ITEMS);
        } else if (strcmp(key, "after") == 0) {
            cur->after_count = parse_name_array(val, cur->after, EAGLED_MAX_ITEMS);
        } else if (strcmp(key, "env") == 0) {
            cur->env_count = parse_string_array(val, cur->env, EAGLED_MAX_ITEMS);
        } else if (strcmp(key, "restart") == 0) {
            char pol[32] = {0};
            if (parse_quoted_string(val, pol, sizeof(pol))) {
                if (strcmp(pol, "always") == 0) { cur->restart = RESTART_ALWAYS; }
                else if (strcmp(pol, "on-failure") == 0) { cur->restart = RESTART_ON_FAILURE; }
                else { cur->restart = RESTART_NO; }
            }
        } else if (strcmp(key, "tty") == 0) {
            cur->tty = (strcmp(val, "true") == 0);
        } else if (strcmp(key, "autostart") == 0) {
            cur->autostart = (strcmp(val, "true") == 0);
        }
    }
    fclose(fp);

    /* Drop incomplete entries lacking name or exec. */
    size_t valid = 0;
    for (size_t i = 0; i < count; i++) {
        if (parsed[i].name[0] == '\0' || parsed[i].exec_path[0] == '\0') { continue; }
        if (preserve_running) {
            int old_idx = find_service_index(parsed[i].name);
            if (old_idx >= 0) {
                parsed[i].state = services[old_idx].state;
                parsed[i].pid = services[old_idx].pid;
                parsed[i].last_exit = services[old_idx].last_exit;
                parsed[i].starts = services[old_idx].starts;
                parsed[i].user_stopped = services[old_idx].user_stopped;
            }
        }
        if (valid != i) { parsed[valid] = parsed[i]; }
        valid++;
    }

    memcpy(services, parsed, valid * sizeof(struct service_unit));
    service_count = valid;
    return true;
}

static bool deps_satisfied(const struct service_unit *svc)
{
    for (size_t i = 0; i < svc->after_count; i++) {
        int dep_idx = find_service_index(svc->after[i]);
        if (dep_idx < 0) { continue; }
        const struct service_unit *dep = &services[dep_idx];
        if (dep->restart == RESTART_NO) {
            if (dep->state != SVC_EXITED) { return false; }
        } else {
            if (dep->state != SVC_RUNNING && dep->state != SVC_EXITED) { return false; }
        }
    }
    return true;
}

static int start_service(struct service_unit *svc)
{
    if (svc->state == SVC_RUNNING && svc->pid > 0) { return 0; }

    pid_t pid = fork();
    if (pid < 0) { return -1; }
    if (pid == 0) {
        signal(SIGINT, SIG_DFL);
        signal(SIGPIPE, SIG_DFL);

        if (!svc->tty) {
            int devnull = open("/dev/null", O_RDWR);
            if (devnull >= 0) {
                dup2(devnull, 0);
                dup2(devnull, 1);
                dup2(devnull, 2);
                if (devnull > 2) { close(devnull); }
            }
        }

        char *argv[EAGLED_MAX_ITEMS + 2];
        argv[0] = svc->exec_path;
        for (size_t i = 0; i < svc->argc && i < EAGLED_MAX_ITEMS; i++) {
            argv[1 + i] = svc->args[i];
        }
        argv[1 + svc->argc] = NULL;

        static char *default_env[] = {
            "PATH=/bin:/mnt/bin",
            "HOME=/home/user",
            "TERM=ansi",
            "OS=EagleOS",
            NULL
        };

        char *envp[EAGLED_MAX_ITEMS + 1];
        char **use_env = default_env;
        if (svc->env_count > 0) {
            for (size_t i = 0; i < svc->env_count && i < EAGLED_MAX_ITEMS; i++) {
                envp[i] = svc->env[i];
            }
            envp[svc->env_count] = NULL;
            use_env = envp;
        }

        execve(svc->exec_path, argv, use_env);
        _exit(127);
    }

    svc->pid = pid;
    svc->state = SVC_RUNNING;
    svc->user_stopped = false;
    svc->starts++;
    return 0;
}

static int stop_service(struct service_unit *svc)
{
    svc->user_stopped = true;
    if (svc->state != SVC_RUNNING || svc->pid <= 0) {
        svc->state = SVC_STOPPED;
        svc->pid = 0;
        return 0;
    }

    (void)kill(svc->pid, SIGTERM);
    for (int i = 0; i < 20; i++) {
        int st = 0;
        pid_t r = waitpid(svc->pid, &st, WNOHANG);
        if (r == svc->pid || r < 0) {
            svc->pid = 0;
            svc->state = SVC_STOPPED;
            return 0;
        }
        usleep(10000);
    }

    (void)kill(svc->pid, SIGKILL);
    (void)waitpid(svc->pid, NULL, 0);
    svc->pid = 0;
    svc->state = SVC_STOPPED;
    return 0;
}

static void reconcile_services(void)
{
    for (size_t i = 0; i < service_count; i++) {
        struct service_unit *svc = &services[i];
        if (!svc->autostart || svc->user_stopped) { continue; }
        if (svc->state != SVC_STOPPED) { continue; }
        if (!deps_satisfied(svc)) { continue; }

        if (start_service(svc) == 0 && svc->restart == RESTART_NO && svc->tty) {
            /* Wait synchronously for boot oneshot TTY units (e.g. motd) before shell prompt. */
            int st = 0;
            if (waitpid(svc->pid, &st, 0) == svc->pid) {
                svc->pid = 0;
                svc->last_exit = WIFEXITED(st) ? WEXITSTATUS(st) : 1;
                svc->state = (svc->last_exit == 0) ? SVC_EXITED : SVC_FAILED;
            }
        }
    }
}

static void reap_children(void)
{
    for (;;) {
        int st = 0;
        pid_t r = waitpid(-1, &st, WNOHANG);
        if (r <= 0) { break; }

        for (size_t i = 0; i < service_count; i++) {
            struct service_unit *svc = &services[i];
            if (svc->pid == r) {
                int code = WIFEXITED(st) ? WEXITSTATUS(st) : (128 + (WIFSIGNALED(st) ? WTERMSIG(st) : 0));
                svc->pid = 0;
                svc->last_exit = code;

                if (svc->user_stopped) {
                    svc->state = SVC_STOPPED;
                } else if (svc->restart == RESTART_ALWAYS ||
                           (svc->restart == RESTART_ON_FAILURE && code != 0)) {
                    svc->state = SVC_STOPPED;
                    (void)start_service(svc);
                } else {
                    svc->state = (code == 0) ? SVC_EXITED : SVC_FAILED;
                }
                break;
            }
        }
    }
}

static const char *state_label(enum svc_state st)
{
    switch (st) {
        case SVC_RUNNING: return "running";
        case SVC_EXITED:  return "exited";
        case SVC_FAILED:  return "failed";
        default:          return "stopped";
    }
}

static const char *restart_label(enum restart_policy p)
{
    switch (p) {
        case RESTART_ALWAYS:     return "always";
        case RESTART_ON_FAILURE: return "on-failure";
        default:                 return "no";
    }
}

static void handle_client(int cfd)
{
    char req[256];
    memset(req, 0, sizeof(req));
    ssize_t n = recv(cfd, req, sizeof(req) - 1, 0);
    if (n <= 0) { return; }

    char *cmd = trim_ws(req);
    char *arg = NULL;
    char *sp = strchr(cmd, ' ');
    if (sp) {
        *sp = '\0';
        arg = trim_ws(sp + 1);
    }

    char resp[2048];
    int len = 0;

    if (strcmp(cmd, "status") == 0) {
        len += snprintf(resp + len, sizeof(resp) - (size_t)len,
                        "SERVICE          STATE     PID    RESTART     STARTS  EXEC\n");
        for (size_t i = 0; i < service_count && (size_t)len + 128 < sizeof(resp); i++) {
            const struct service_unit *s = &services[i];
            len += snprintf(resp + len, sizeof(resp) - (size_t)len,
                            "%-16s %-9s %-6d %-11s %-7u %s\n",
                            s->name, state_label(s->state), (int)s->pid,
                            restart_label(s->restart), s->starts, s->exec_path);
        }
    } else if (strcmp(cmd, "start") == 0 && arg && *arg) {
        int idx = find_service_index(arg);
        if (idx < 0) {
            len = snprintf(resp, sizeof(resp), "ERR unknown service: %s\n", arg);
        } else if (start_service(&services[idx]) == 0) {
            len = snprintf(resp, sizeof(resp), "OK started %s (pid=%d)\n", arg, (int)services[idx].pid);
        } else {
            len = snprintf(resp, sizeof(resp), "ERR failed to start %s\n", arg);
        }
    } else if (strcmp(cmd, "stop") == 0 && arg && *arg) {
        int idx = find_service_index(arg);
        if (idx < 0) {
            len = snprintf(resp, sizeof(resp), "ERR unknown service: %s\n", arg);
        } else {
            (void)stop_service(&services[idx]);
            len = snprintf(resp, sizeof(resp), "OK stopped %s\n", arg);
        }
    } else if (strcmp(cmd, "restart") == 0 && arg && *arg) {
        int idx = find_service_index(arg);
        if (idx < 0) {
            len = snprintf(resp, sizeof(resp), "ERR unknown service: %s\n", arg);
        } else {
            (void)stop_service(&services[idx]);
            if (start_service(&services[idx]) == 0) {
                len = snprintf(resp, sizeof(resp), "OK restarted %s (pid=%d)\n", arg, (int)services[idx].pid);
            } else {
                len = snprintf(resp, sizeof(resp), "ERR failed to restart %s\n", arg);
            }
        }
    } else if (strcmp(cmd, "reload") == 0) {
        if (load_config_file(cfg_path, true)) {
            reconcile_services();
            len = snprintf(resp, sizeof(resp), "OK reloaded %s (%zu services)\n", cfg_path, service_count);
        } else {
            len = snprintf(resp, sizeof(resp), "ERR could not read %s\n", cfg_path);
        }
    } else if (strcmp(cmd, "reboot") == 0) {
        len = snprintf(resp, sizeof(resp), "OK stopping services & rebooting...\n");
        (void)send(cfd, resp, (size_t)len, 0);
        close(cfd);
        for (size_t i = 0; i < service_count; i++) {
            if (services[i].state == SVC_RUNNING && services[i].pid > 1) {
                (void)stop_service(&services[i]);
            }
        }
        trigger_kernel_sysctl(1U /* SYSCTL_REBOOT */);
        return;
    } else if (strcmp(cmd, "poweroff") == 0 || strcmp(cmd, "shutdown") == 0) {
        len = snprintf(resp, sizeof(resp), "OK stopping services & powering off...\n");
        (void)send(cfd, resp, (size_t)len, 0);
        close(cfd);
        for (size_t i = 0; i < service_count; i++) {
            if (services[i].state == SVC_RUNNING && services[i].pid > 1) {
                (void)stop_service(&services[i]);
            }
        }
        trigger_kernel_sysctl(14U /* SYSCTL_POWEROFF */);
        return;
    } else if (strcmp(cmd, "halt") == 0) {
        len = snprintf(resp, sizeof(resp), "OK halting...\n");
        (void)send(cfd, resp, (size_t)len, 0);
        close(cfd);
        trigger_kernel_sysctl(2U /* SYSCTL_HALT */);
        return;
    } else {
        len = snprintf(resp, sizeof(resp),
                       "ERR commands: status | start <svc> | stop <svc> | restart <svc> | reload | reboot | shutdown | poweroff | halt\n");
    }

    if (len > 0) {
        (void)send(cfd, resp, (size_t)len, 0);
    }
}

int main(int argc, char **argv)
{
    for (int i = 1; i + 1 < argc; i++) {
        if (strcmp(argv[i], "--config") == 0) { cfg_path = argv[++i]; }
        else if (strcmp(argv[i], "--socket") == 0) { sock_path = argv[++i]; }
    }

    signal(SIGINT, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);

    printf("\x1b[32m[eagled]\x1b[0m EagleOS declarative TOML init started (PID %d)\n", (int)getpid());
    fflush(stdout);

    if (!load_config_file(cfg_path, false)) {
        printf("\x1b[33m[eagled]\x1b[0m %s missing; falling back to default /bin/sh service\n", cfg_path);
        service_count = 1;
        memset(&services[0], 0, sizeof(services[0]));
        strcpy(services[0].name, "shell");
        strcpy(services[0].exec_path, "/bin/sh");
        services[0].restart = RESTART_ALWAYS;
        services[0].tty = true;
        services[0].autostart = true;
    }

    /* Bind AF_UNIX control socket (/run/eagled.sock) for eaglectl. */
    (void)mkdir("/run", 0755);
    (void)unlink(sock_path);

    int srv_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (srv_fd >= 0) {
        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
        if (bind(srv_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
            listen(srv_fd, 8) != 0) {
            close(srv_fd);
            srv_fd = -1;
        }
    }

    reconcile_services();

    while (!daemon_shutdown) {
        if (srv_fd >= 0) {
            struct pollfd pfd = { .fd = srv_fd, .events = POLLIN, .revents = 0 };
            int pr = poll(&pfd, 1, 100);
            if (pr > 0 && (pfd.revents & POLLIN)) {
                int cfd = accept4(srv_fd, NULL, NULL, SOCK_CLOEXEC);
                if (cfd >= 0) {
                    handle_client(cfd);
                    close(cfd);
                }
            }
        } else {
            usleep(100000);
        }

        reap_children();
        reconcile_services();
    }

    if (srv_fd >= 0) {
        close(srv_fd);
        (void)unlink(sock_path);
    }
    return 0;
}
