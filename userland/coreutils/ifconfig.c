#include <eagleos_user.h>

static bool parse_ipv4(const char *s, uint32_t *out)
{
    if (s == NULL || *s == '\0') { return false; }
    uint32_t parts[4] = { 0, 0, 0, 0 };
    for (int i = 0; i < 4; i++) {
        if (*s < '0' || *s > '9') { return false; }
        uint32_t val = 0;
        int digits = 0;
        while (*s >= '0' && *s <= '9') {
            val = val * 10U + (uint32_t)(*s - '0');
            if (val > 255U) { return false; }
            s++;
            digits++;
        }
        if (digits == 0) { return false; }
        parts[i] = val;
        if (i < 3) {
            if (*s != '.') { return false; }
            s++;
        }
    }
    if (*s != '\0') { return false; }
    *out = (parts[0] << 24) | (parts[1] << 16) | (parts[2] << 8) | parts[3];
    return true;
}

static void print_ipv4(uint32_t ip)
{
    print_u64((ip >> 24) & 0xFFU); putc_fd(1, '.');
    print_u64((ip >> 16) & 0xFFU); putc_fd(1, '.');
    print_u64((ip >> 8) & 0xFFU);  putc_fd(1, '.');
    print_u64(ip & 0xFFU);
}

static void print_mac(const uint8_t mac[6])
{
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < 6U; i++) {
        if (i > 0U) { putc_fd(1, ':'); }
        putc_fd(1, hex[(mac[i] >> 4) & 0x0FU]);
        putc_fd(1, hex[mac[i] & 0x0FU]);
    }
}

static void show_iface(const struct eagleos_net_info *info)
{
    print(info->name);
    print(": flags=<");
    bool up = (info->flags & EAGLEOS_NET_FLAG_UP) != 0U;
    bool link = (info->flags & EAGLEOS_NET_FLAG_LINK) != 0U;
    if (up) { print("UP"); } else { print("DOWN"); }
    if (link) { print(",LOWER_UP"); }
    if (up && link) { print(",RUNNING"); }
    print("> mtu ");
    print_u64(info->mtu);
    putc_fd(1, '\n');

    print("    inet ");
    print_ipv4(info->ip);
    print("  netmask ");
    print_ipv4(info->netmask);
    print("  gateway ");
    print_ipv4(info->gateway);
    putc_fd(1, '\n');

    print("    ether ");
    print_mac(info->mac);
    putc_fd(1, '\n');

    print("    RX packets ");
    print_u64(info->rx_packets);
    print("  bytes ");
    print_u64(info->rx_bytes);
    print("  errors ");
    print_u64(info->rx_errors);
    putc_fd(1, '\n');

    print("    TX packets ");
    print_u64(info->tx_packets);
    print("  bytes ");
    print_u64(info->tx_bytes);
    print("  errors ");
    print_u64(info->tx_errors);
    putc_fd(1, '\n');
}

static void usage(void)
{
    write_str_fd(2, "Usage: ifconfig [iface [up|down | <ip> [netmask] [gateway]]]\n");
}

int main(int argc, char **argv)
{
    if (argc == 1) {
        bool any = false;
        for (uint32_t i = 0; i < 4U; i++) {
            struct eagleos_net_info info;
            if (sys_net_info(i, &info) == 0) {
                show_iface(&info);
                any = true;
            }
        }
        if (!any) {
            println("ifconfig: no network interfaces found");
            return 1;
        }
        return 0;
    }

    if (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) {
        usage();
        return 0;
    }

    if (argc == 2) {
        for (uint32_t i = 0; i < 4U; i++) {
            struct eagleos_net_info info;
            if (sys_net_info(i, &info) == 0 && strcmp(info.name, argv[1]) == 0) {
                show_iface(&info);
                return 0;
            }
        }
        write_str_fd(2, "ifconfig: interface not found: ");
        write_str_fd(2, argv[1]);
        putc_fd(2, '\n');
        return 1;
    }

    struct eagleos_net_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    strlcpy(cfg.name, argv[1], sizeof(cfg.name));

    if (strcmp(argv[2], "up") == 0) {
        cfg.set_mask = EAGLEOS_NET_CFG_UP;
        cfg.up = 1U;
    } else if (strcmp(argv[2], "down") == 0) {
        cfg.set_mask = EAGLEOS_NET_CFG_UP;
        cfg.up = 0U;
    } else {
        uint32_t ip = 0;
        if (!parse_ipv4(argv[2], &ip)) {
            write_str_fd(2, "ifconfig: invalid IPv4 address: ");
            write_str_fd(2, argv[2]);
            putc_fd(2, '\n');
            return 1;
        }
        cfg.set_mask = EAGLEOS_NET_CFG_IP | EAGLEOS_NET_CFG_UP;
        cfg.ip = ip;
        cfg.up = 1U;

        if (argc >= 4) {
            uint32_t mask = 0;
            if (!parse_ipv4(argv[3], &mask)) {
                write_str_fd(2, "ifconfig: invalid netmask: ");
                write_str_fd(2, argv[3]);
                putc_fd(2, '\n');
                return 1;
            }
            cfg.set_mask |= EAGLEOS_NET_CFG_MASK;
            cfg.netmask = mask;
        }
        if (argc >= 5) {
            uint32_t gw = 0;
            if (!parse_ipv4(argv[4], &gw)) {
                write_str_fd(2, "ifconfig: invalid gateway: ");
                write_str_fd(2, argv[4]);
                putc_fd(2, '\n');
                return 1;
            }
            cfg.set_mask |= EAGLEOS_NET_CFG_GW;
            cfg.gateway = gw;
        }
    }

    int rc = sys_net_config(&cfg);
    if (rc < 0) {
        print_err("ifconfig", argv[1], rc);
        return 1;
    }

    for (uint32_t i = 0; i < 4U; i++) {
        struct eagleos_net_info info;
        if (sys_net_info(i, &info) == 0 && strcmp(info.name, argv[1]) == 0) {
            show_iface(&info);
            break;
        }
    }
    return 0;
}
