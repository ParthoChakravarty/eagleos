#ifndef EAGLEOS_NET_H
#define EAGLEOS_NET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <eagleos/syscall.h>
#include <eagleos/vfs.h>

#define NET_MAX_DEVS      4U
#define NET_ETH_MTU       1500U
#define NET_ETH_HDR_LEN   14U
#define NET_ETH_MIN_FRAME 60U
#define NET_ETH_MAX_FRAME 1518U

#define ETHERTYPE_IPV4    0x0800U
#define ETHERTYPE_ARP     0x0806U

#define IP_PROTO_ICMP     1U
#define IP_PROTO_TCP      6U
#define IP_PROTO_UDP      17U

#define IPV4_ADDR(a, b, c, d)     (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(c) << 8) | (uint32_t)(d))

static inline uint16_t net_htons(uint16_t v)
{
    return (uint16_t)((v >> 8) | (v << 8));
}

static inline uint16_t net_ntohs(uint16_t v)
{
    return net_htons(v);
}

static inline uint32_t net_htonl(uint32_t v)
{
    return ((v & 0x000000FFU) << 24) |
           ((v & 0x0000FF00U) << 8)  |
           ((v & 0x00FF0000U) >> 8)  |
           ((v & 0xFF000000U) >> 24);
}

static inline uint32_t net_ntohl(uint32_t v)
{
    return net_htonl(v);
}

struct netdev;

struct netdev_ops {
    int (*send_frame)(struct netdev *dev, const void *frame, size_t len);
    size_t (*poll_rx)(struct netdev *dev);
};

struct netdev {
    char name[16];
    uint8_t mac[6];
    uint16_t mtu;
    bool up;
    bool link_up;
    uint32_t ip_addr;    /* Host byte order */
    uint32_t netmask;    /* Host byte order */
    uint32_t gateway;    /* Host byte order */
    uint64_t tx_packets;
    uint64_t rx_packets;
    uint64_t tx_bytes;
    uint64_t rx_bytes;
    uint64_t tx_errors;
    uint64_t rx_errors;
    const struct netdev_ops *ops;
    void *driver_data;
};

struct arp_entry_info {
    uint32_t ip;
    uint8_t mac[6];
    uint16_t pad;
    uint64_t age_ticks;
};

/* Core netdev & RX lifecycle */
void net_init(void);
bool netdev_register(struct netdev *dev);
size_t netdev_count(void);
struct netdev *netdev_get(size_t index);
struct netdev *netdev_find(const char *name);
struct netdev *netdev_default(void);
void net_poll(void);
void net_start_rx_thread(void);
void net_rx_frame(struct netdev *dev, const uint8_t *frame, size_t len);

/* Syscall helpers */
int net_get_info(uint32_t index, struct eagleos_net_info *out);
int net_apply_config(const struct eagleos_net_config *cfg);

/* Layer 2: Ethernet */
int eth_send(struct netdev *dev, const uint8_t dst_mac[6], uint16_t ethertype,
             const void *payload, size_t payload_len);
void eth_input(struct netdev *dev, const uint8_t *frame, size_t len);

/* Layer 2.5: ARP */
void arp_init(void);
void arp_input(struct netdev *dev, const uint8_t *payload, size_t len);
int arp_send_request(struct netdev *dev, uint32_t target_ip);
int arp_resolve(struct netdev *dev, uint32_t target_ip, uint8_t mac_out[6], uint32_t timeout_ms);
size_t arp_snapshot(struct arp_entry_info *out, size_t max_entries);

/* Layer 3: IPv4 */
uint16_t net_checksum_be(const void *data, size_t len);
int ipv4_send(struct netdev *dev, uint32_t dst_ip, uint8_t proto,
              const void *payload, size_t payload_len);
void ipv4_input(struct netdev *dev, const uint8_t *packet, size_t len);

/* Layer 3.5: ICMP */
void icmp_init(void);
void icmp_input(struct netdev *dev, uint32_t src_ip, uint32_t dst_ip, uint8_t ttl,
                const uint8_t *payload, size_t len);
int icmp_ping(struct eagleos_ping_req *req);

/* Layer 4: UDP */
void udp_init(void);
void udp_input(struct netdev *dev, uint32_t src_ip, uint32_t dst_ip,
               const uint8_t *payload, size_t len);
bool udp_socket_is_vnode(const struct vfs_node *node);
int udp_socket_create(struct vfs_fd_table *table, int type, int protocol);
int udp_socket_bind(struct vfs_fd_table *table, int fd, const struct eagleos_sockaddr_in *addr);
int udp_socket_connect(struct vfs_fd_table *table, int fd, const struct eagleos_sockaddr_in *addr);
int64_t udp_socket_sendto(struct vfs_fd_table *table, int fd, const void *buf, size_t len,
                          uint32_t flags, const struct eagleos_sockaddr_in *dst_addr);
int64_t udp_socket_recvfrom(struct vfs_fd_table *table, int fd, void *buf, size_t len,
                            uint32_t flags, struct eagleos_sockaddr_in *src_addr_out);
int udp_socket_getsockname(struct vfs_fd_table *table, int fd, struct eagleos_sockaddr_in *out);
int udp_socket_getpeername(struct vfs_fd_table *table, int fd, struct eagleos_sockaddr_in *out);
int udp_socket_setsockopt(struct vfs_fd_table *table, int fd, int level, int optname,
                          const void *optval, size_t optlen);
int udp_socket_getsockopt(struct vfs_fd_table *table, int fd, int level, int optname,
                          void *optval, size_t *optlen_inout);


/* Layer 4: TCP */
void tcp_init(void);
void tcp_timer_tick(void);
void tcp_input(struct netdev *dev, uint32_t src_ip, uint32_t dst_ip,
               const uint8_t *payload, size_t len);
bool tcp_socket_is_vnode(const struct vfs_node *node);
int tcp_socket_create(struct vfs_fd_table *table, int type, int protocol);
int tcp_socket_bind(struct vfs_fd_table *table, int fd, const struct eagleos_sockaddr_in *addr);
int tcp_socket_listen(struct vfs_fd_table *table, int fd, int backlog);
int tcp_socket_accept(struct vfs_fd_table *table, int fd, struct eagleos_sockaddr_in *peer_out,
                      uint32_t flags);
int tcp_socket_connect(struct vfs_fd_table *table, int fd, const struct eagleos_sockaddr_in *addr);
int tcp_socket_shutdown(struct vfs_fd_table *table, int fd, int how);
int64_t tcp_socket_sendto(struct vfs_fd_table *table, int fd, const void *buf, size_t len,
                          uint32_t flags);
int64_t tcp_socket_recvfrom(struct vfs_fd_table *table, int fd, void *buf, size_t len,
                            uint32_t flags);
int tcp_socket_getsockname(struct vfs_fd_table *table, int fd, struct eagleos_sockaddr_in *out);
int tcp_socket_getpeername(struct vfs_fd_table *table, int fd, struct eagleos_sockaddr_in *out);
int tcp_socket_setsockopt(struct vfs_fd_table *table, int fd, int level, int optname,
                          const void *optval, size_t optlen);
int tcp_socket_getsockopt(struct vfs_fd_table *table, int fd, int level, int optname,
                          void *optval, size_t *optlen_inout);

/* Unified AF_UNIX + AF_INET socket dispatcher (kernel/net/socket.c) */
int net_sock_create(struct vfs_fd_table *table, int domain, int type, int protocol);
int net_sock_bind(struct vfs_fd_table *table, const char *cwd, int fd,
                  const void *addr, size_t addrlen);
int net_sock_listen(struct vfs_fd_table *table, int fd, int backlog);
int net_sock_accept(struct vfs_fd_table *table, int fd, void *addr_out,
                    uint32_t *addrlen_inout, uint32_t flags);
int net_sock_connect(struct vfs_fd_table *table, const char *cwd, int fd,
                     const void *addr, size_t addrlen);
int net_sock_shutdown(struct vfs_fd_table *table, int fd, int how);
int64_t net_sock_sendto(struct vfs_fd_table *table, int fd, const void *buf, size_t len,
                        uint32_t flags, const void *addr, size_t addrlen);
int64_t net_sock_recvfrom(struct vfs_fd_table *table, int fd, void *buf, size_t len,
                          uint32_t flags, void *addr_out, uint32_t *addrlen_inout);
int net_sock_getsockname(struct vfs_fd_table *table, int fd, void *addr_out,
                         uint32_t *addrlen_inout);
int net_sock_getpeername(struct vfs_fd_table *table, int fd, void *addr_out,
                         uint32_t *addrlen_inout);
int net_sock_setsockopt(struct vfs_fd_table *table, int fd, int level, int optname,
                        const void *optval, size_t optlen);
int net_sock_getsockopt(struct vfs_fd_table *table, int fd, int level, int optname,
                        void *optval, uint32_t *optlen_inout);

#endif
