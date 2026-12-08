#include <eagleos/net.h>
#include <eagleos/errno.h>
#include <eagleos/heap.h>
#include <eagleos/sched.h>
#include <eagleos/spinlock.h>
#include <eagleos/string.h>
#include <eagleos/timer.h>

#include <stddef.h>
#include <stdint.h>

#define TCP_MAX_SOCKETS     32U
#define TCP_ACCEPT_Q_CAP    8U
#define TCP_RX_CAP          32768U
#define TCP_TX_CAP          16384U
#define TCP_DEFAULT_MSS     1460U
#define TCP_MIN_MSS         536U
#define TCP_EPHEMERAL_MIN   49152U
#define TCP_EPHEMERAL_MAX   65535U

#define TCP_FLAG_FIN        0x01U
#define TCP_FLAG_SYN        0x02U
#define TCP_FLAG_RST        0x04U
#define TCP_FLAG_PSH        0x08U
#define TCP_FLAG_ACK        0x10U
#define TCP_FLAG_URG        0x20U

#define TCP_RTO_INIT_TICKS  30ULL   /* 300 ms at 100 Hz */
#define TCP_RTO_MAX_TICKS   300ULL  /* 3 s */
#define TCP_MAX_RETRANSMITS 6U
#define TCP_TIMEWAIT_TICKS  200ULL  /* 2 s */
#define TCP_ORPHAN_TICKS    500ULL  /* 5 s */

#define TCP_OPT_NODELAY     1

enum tcp_state {
    TCP_CLOSED = 0,
    TCP_LISTEN,
    TCP_SYN_SENT,
    TCP_SYN_RCVD,
    TCP_ESTABLISHED,
    TCP_FIN_WAIT_1,
    TCP_FIN_WAIT_2,
    TCP_CLOSE_WAIT,
    TCP_CLOSING,
    TCP_LAST_ACK,
    TCP_TIME_WAIT
};

struct tcp_hdr {
    uint16_t src_port;
    uint16_t dst_port;
    uint32_t seq;
    uint32_t ack;
    uint8_t data_off;   /* High 4 bits: header length in 32-bit words */
    uint8_t flags;
    uint16_t window;
    uint16_t checksum;
    uint16_t urgent;
} __attribute__((packed));

struct tcp_tx_desc {
    bool valid;
    uint32_t src_ip;
    uint32_t dst_ip;
    uint16_t src_port;
    uint16_t dst_port;
    uint32_t seq;
    uint32_t ack;
    uint8_t flags;
    uint16_t window;
    bool include_mss;
    uint8_t *payload;      /* Heap-allocated if payload_len > 0, freed after TX */
    size_t payload_len;
};

struct tcp_socket {
    spinlock_t lock;
    bool active;
    bool user_closed;
    bool in_accept_q;
    bool nonblock;
    bool bound;
    bool shut_rd;
    bool shut_wr;
    bool peer_fin;
    bool fin_sent;
    bool fin_acked;
    bool so_reuseaddr;
    bool tcp_nodelay;

    enum tcp_state state;
    int last_error;

    uint32_t rcv_timeout_ms;
    uint32_t snd_timeout_ms;

    uint32_t local_ip;     /* Host byte order */
    uint16_t local_port;   /* Host byte order */
    uint32_t peer_ip;      /* Host byte order */
    uint16_t peer_port;    /* Host byte order */

    uint32_t snd_una;
    uint32_t snd_nxt;
    uint32_t fin_seq;
    uint32_t peer_wnd;
    uint16_t peer_mss;

    uint32_t rcv_nxt;

    uint8_t *rx_buf;
    size_t rx_head;
    size_t rx_tail;
    size_t rx_count;

    uint8_t *tx_buf;
    size_t tx_head;
    size_t tx_tail;
    size_t tx_count;

    uint64_t rto_deadline;
    uint64_t rto_ticks;
    uint32_t retransmits;
    uint64_t time_wait_deadline;
    uint64_t orphan_deadline;

    /* LISTEN backlog */
    struct tcp_socket *accept_q[TCP_ACCEPT_Q_CAP];
    size_t accept_count;
    size_t max_backlog;
};

static struct tcp_socket *tcp_registry[TCP_MAX_SOCKETS];
static spinlock_t tcp_reg_lock;
static uint16_t tcp_next_ephemeral = TCP_EPHEMERAL_MIN;
static volatile uint32_t tcp_isn_counter = 0x10203040U;
static volatile uint64_t tcp_last_timer_tick = 0ULL;

static inline bool seq_lt(uint32_t a, uint32_t b) { return (int32_t)(a - b) < 0; }
static inline bool seq_le(uint32_t a, uint32_t b) { return (int32_t)(a - b) <= 0; }
static inline bool seq_gt(uint32_t a, uint32_t b) { return (int32_t)(a - b) > 0; }
static inline bool seq_ge(uint32_t a, uint32_t b) { return (int32_t)(a - b) >= 0; }

static uint32_t tcp_generate_isn(uint16_t lport, uint16_t rport)
{
    uint32_t seq = __atomic_add_fetch(&tcp_isn_counter, 64000U, __ATOMIC_RELAXED);
    seq ^= (uint32_t)(timer_get_ticks() * 131071ULL);
    seq ^= ((uint32_t)lport << 16) | (uint32_t)rport;
    return seq;
}

static uint16_t tcp_checksum_be(uint32_t src_ip_host, uint32_t dst_ip_host,
                                const uint8_t *tcp_seg, size_t tcp_len)
{
    uint32_t sum = 0U;
    sum += (src_ip_host >> 16) & 0xFFFFU;
    sum += src_ip_host & 0xFFFFU;
    sum += (dst_ip_host >> 16) & 0xFFFFU;
    sum += dst_ip_host & 0xFFFFU;
    sum += (uint32_t)IP_PROTO_TCP;
    sum += (uint32_t)tcp_len;

    size_t rem = tcp_len;
    const uint8_t *p = tcp_seg;
    while (rem >= 2U) {
        sum += (uint32_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
        p += 2;
        rem -= 2U;
    }
    if (rem == 1U) {
        sum += (uint32_t)((uint16_t)p[0] << 8);
    }
    while ((sum >> 16) != 0U) {
        sum = (sum & 0xFFFFU) + (sum >> 16);
    }
    return (uint16_t)(~sum & 0xFFFFU);
}

static uint16_t tcp_rcv_window_locked(const struct tcp_socket *s)
{
    if (s->rx_buf == NULL) {
        return (uint16_t)TCP_RX_CAP;
    }
    size_t free_bytes = (s->rx_count < TCP_RX_CAP) ? (TCP_RX_CAP - s->rx_count) : 0U;
    if (free_bytes > 65535U) { free_bytes = 65535U; }
    return (uint16_t)free_bytes;
}

/*
 * Transmit a single TCP segment.
 * MUST be called WITHOUT holding tcp_reg_lock or s->lock (loopback calls tcp_input synchronously).
 */
static int tcp_tx_segment(const struct tcp_tx_desc *tx)
{
    if (tx == NULL || !tx->valid) { return 0; }

    size_t hdr_len = sizeof(struct tcp_hdr) + (tx->include_mss ? 4U : 0U);
    size_t total_len = hdr_len + tx->payload_len;

    uint8_t ctrl_buf[32];
    uint8_t *seg = ctrl_buf;
    bool heap_seg = false;
    if (total_len > sizeof(ctrl_buf)) {
        seg = (uint8_t *)kmalloc(total_len);
        if (seg == NULL) { return -ENOMEM; }
        heap_seg = true;
    }

    memset(seg, 0, hdr_len);
    struct tcp_hdr *th = (struct tcp_hdr *)seg;
    th->src_port = net_htons(tx->src_port);
    th->dst_port = net_htons(tx->dst_port);
    th->seq = net_htonl(tx->seq);
    th->ack = net_htonl(tx->ack);
    th->data_off = (uint8_t)((hdr_len / 4U) << 4);
    th->flags = tx->flags;
    th->window = net_htons(tx->window);
    th->checksum = 0U;
    th->urgent = 0U;

    if (tx->include_mss) {
        seg[20] = 2U; /* Kind: MSS */
        seg[21] = 4U; /* Length: 4 */
        seg[22] = (uint8_t)((TCP_DEFAULT_MSS >> 8) & 0xFFU);
        seg[23] = (uint8_t)(TCP_DEFAULT_MSS & 0xFFU);
    }

    if (tx->payload_len > 0U && tx->payload != NULL) {
        memcpy(seg + hdr_len, tx->payload, tx->payload_len);
    }

    struct netdev *dev = netdev_default();
    bool is_loopback = ((tx->dst_ip >> 24) == 127U) ||
                       (dev != NULL && dev->ip_addr != 0U && tx->dst_ip == dev->ip_addr);
    uint32_t src_ip = tx->src_ip;
    if (src_ip == 0U) {
        src_ip = is_loopback ? tx->dst_ip : ((dev != NULL) ? dev->ip_addr : 0U);
    }

    uint16_t csum = tcp_checksum_be(src_ip, tx->dst_ip, seg, total_len);
    th->checksum = net_htons(csum);

    int rc = ipv4_send(dev, tx->dst_ip, IP_PROTO_TCP, seg, total_len);
    if (heap_seg) { kfree(seg); }
    return rc;
}

static void tcp_tx_desc_free_payload(struct tcp_tx_desc *tx)
{
    if (tx->payload != NULL) {
        kfree(tx->payload);
        tx->payload = NULL;
    }
    tx->payload_len = 0U;
    tx->valid = false;
}

static bool tcp_ensure_buffers(struct tcp_socket *s)
{
    if (s->rx_buf == NULL) {
        s->rx_buf = (uint8_t *)kmalloc(TCP_RX_CAP);
        if (s->rx_buf == NULL) { return false; }
    }
    if (s->tx_buf == NULL) {
        s->tx_buf = (uint8_t *)kmalloc(TCP_TX_CAP);
        if (s->tx_buf == NULL) { return false; }
    }
    return true;
}

static void tcp_free_socket(struct tcp_socket *s)
{
    if (s == NULL) { return; }
    if (s->rx_buf != NULL) { kfree(s->rx_buf); s->rx_buf = NULL; }
    if (s->tx_buf != NULL) { kfree(s->tx_buf); s->tx_buf = NULL; }
    kfree(s);
}

static uint16_t parse_mss_option(const uint8_t *opts, size_t opt_len)
{
    size_t i = 0;
    while (i < opt_len) {
        uint8_t kind = opts[i];
        if (kind == 0U) { break; }
        if (kind == 1U) { i++; continue; }
        if (i + 1U >= opt_len) { break; }
        uint8_t olen = opts[i + 1U];
        if (olen < 2U || i + olen > opt_len) { break; }
        if (kind == 2U && olen == 4U) {
            uint16_t mss = (uint16_t)(((uint16_t)opts[i + 2U] << 8) | opts[i + 3U]);
            if (mss < TCP_MIN_MSS) { mss = TCP_MIN_MSS; }
            if (mss > TCP_DEFAULT_MSS) { mss = TCP_DEFAULT_MSS; }
            return mss;
        }
        i += olen;
    }
    return TCP_DEFAULT_MSS;
}

static bool tcp_port_in_use_locked(uint16_t port, uint32_t ip, const struct tcp_socket *skip, bool reuse)
{
    for (size_t i = 0; i < TCP_MAX_SOCKETS; i++) {
        struct tcp_socket *s = tcp_registry[i];
        if (s == NULL || s == skip || !s->bound || s->local_port != port) {
            continue;
        }
        if (s->state == TCP_CLOSED || s->state == TCP_TIME_WAIT) {
            continue;
        }
        /* Listening socket collides with another listening/unbound-peer bind on same IP/port. */
        if (s->peer_port != 0U && skip != NULL && skip->peer_port == 0U) {
            continue;
        }
        if (reuse && s->so_reuseaddr && s->state != TCP_LISTEN) {
            continue;
        }
        if (ip == 0U || s->local_ip == 0U || s->local_ip == ip) {
            return true;
        }
    }
    return false;
}

static uint16_t tcp_alloc_ephemeral_locked(uint32_t bind_ip)
{
    uint16_t span = (uint16_t)(TCP_EPHEMERAL_MAX - TCP_EPHEMERAL_MIN + 1U);
    for (uint16_t attempt = 0; attempt < span; attempt++) {
        uint16_t cand = tcp_next_ephemeral;
        tcp_next_ephemeral = (cand >= TCP_EPHEMERAL_MAX) ? TCP_EPHEMERAL_MIN : (uint16_t)(cand + 1U);
        if (!tcp_port_in_use_locked(cand, bind_ip, NULL, false)) {
            return cand;
        }
    }
    return 0U;
}

static bool tcp_register_locked(struct tcp_socket *s)
{
    for (size_t i = 0; i < TCP_MAX_SOCKETS; i++) {
        if (tcp_registry[i] == NULL) {
            tcp_registry[i] = s;
            return true;
        }
    }
    return false;
}

static void tcp_unregister_locked(struct tcp_socket *s)
{
    for (size_t i = 0; i < TCP_MAX_SOCKETS; i++) {
        if (tcp_registry[i] == s) {
            tcp_registry[i] = NULL;
            return;
        }
    }
}

static size_t tcp_tx_copy_from_ring_locked(const struct tcp_socket *s, uint8_t *dst, size_t max_len)
{
    size_t n = (s->tx_count < max_len) ? s->tx_count : max_len;
    for (size_t i = 0; i < n; i++) {
        dst[i] = s->tx_buf[(s->tx_tail + i) % TCP_TX_CAP];
    }
    return n;
}

static void tcp_arm_rto_locked(struct tcp_socket *s)
{
    if (s->rto_deadline == 0ULL) {
        s->rto_ticks = TCP_RTO_INIT_TICKS;
        s->retransmits = 0U;
        s->rto_deadline = timer_get_ticks() + s->rto_ticks;
    }
}

void tcp_init(void)
{
    spinlock_init(&tcp_reg_lock);
    memset(tcp_registry, 0, sizeof(tcp_registry));
    tcp_next_ephemeral = TCP_EPHEMERAL_MIN;
    tcp_last_timer_tick = 0ULL;
}

void tcp_timer_tick(void)
{
    uint64_t now = timer_get_ticks();
    uint64_t prev = __atomic_load_n(&tcp_last_timer_tick, __ATOMIC_RELAXED);
    if (now < prev + 5ULL) {
        return;
    }
    if (!__atomic_compare_exchange_n(&tcp_last_timer_tick, &prev, now, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        return;
    }

    struct tcp_tx_desc retries[4];
    memset(retries, 0, sizeof(retries));
    size_t retry_count = 0U;

    struct tcp_socket *to_free[TCP_MAX_SOCKETS];
    size_t free_count = 0U;

    uint64_t rirq = spinlock_irq_save(&tcp_reg_lock);
    for (size_t i = 0; i < TCP_MAX_SOCKETS; i++) {
        struct tcp_socket *s = tcp_registry[i];
        if (s == NULL) { continue; }

        uint64_t sirq = spinlock_irq_save(&s->lock);

        if (s->state == TCP_TIME_WAIT && s->time_wait_deadline != 0ULL && now >= s->time_wait_deadline) {
            s->state = TCP_CLOSED;
            s->rto_deadline = 0ULL;
        }

        if (s->user_closed && !s->in_accept_q &&
            (s->state == TCP_FIN_WAIT_1 || s->state == TCP_FIN_WAIT_2 ||
             s->state == TCP_LAST_ACK || s->state == TCP_CLOSING) &&
            s->orphan_deadline != 0ULL && now >= s->orphan_deadline) {
            s->state = TCP_CLOSED;
            s->rto_deadline = 0ULL;
        }

        if (s->state == TCP_CLOSED && s->user_closed && !s->in_accept_q) {
            s->active = false;
            tcp_registry[i] = NULL;
            spinlock_irq_restore(&s->lock, sirq);
            to_free[free_count++] = s;
            continue;
        }

        if (s->rto_deadline != 0ULL && now >= s->rto_deadline && retry_count < 4U) {
            if (s->retransmits >= TCP_MAX_RETRANSMITS) {
                s->last_error = ETIMEDOUT;
                s->state = TCP_CLOSED;
                s->rto_deadline = 0ULL;
            } else {
                s->retransmits++;
                s->rto_ticks = (s->rto_ticks * 2ULL);
                if (s->rto_ticks > TCP_RTO_MAX_TICKS) { s->rto_ticks = TCP_RTO_MAX_TICKS; }
                s->rto_deadline = now + s->rto_ticks;

                struct tcp_tx_desc *tx = &retries[retry_count];
                memset(tx, 0, sizeof(*tx));
                tx->src_ip = s->local_ip;
                tx->dst_ip = s->peer_ip;
                tx->src_port = s->local_port;
                tx->dst_port = s->peer_port;
                tx->window = tcp_rcv_window_locked(s);

                if (s->state == TCP_SYN_SENT) {
                    tx->valid = true;
                    tx->flags = TCP_FLAG_SYN;
                    tx->seq = s->snd_una;
                    tx->ack = 0U;
                    tx->include_mss = true;
                    retry_count++;
                } else if (s->state == TCP_SYN_RCVD) {
                    tx->valid = true;
                    tx->flags = (uint8_t)(TCP_FLAG_SYN | TCP_FLAG_ACK);
                    tx->seq = s->snd_una;
                    tx->ack = s->rcv_nxt;
                    tx->include_mss = true;
                    retry_count++;
                } else if (s->tx_count > 0U && s->tx_buf != NULL) {
                    size_t seg_len = s->tx_count;
                    if (seg_len > s->peer_mss) { seg_len = s->peer_mss; }
                    uint8_t *copy = (uint8_t *)kmalloc(seg_len);
                    if (copy != NULL) {
                        (void)tcp_tx_copy_from_ring_locked(s, copy, seg_len);
                        tx->valid = true;
                        tx->flags = (uint8_t)(TCP_FLAG_ACK | TCP_FLAG_PSH);
                        tx->seq = s->snd_una;
                        tx->ack = s->rcv_nxt;
                        tx->payload = copy;
                        tx->payload_len = seg_len;
                        retry_count++;
                    }
                } else if (s->fin_sent && !s->fin_acked) {
                    tx->valid = true;
                    tx->flags = (uint8_t)(TCP_FLAG_FIN | TCP_FLAG_ACK);
                    tx->seq = s->fin_seq;
                    tx->ack = s->rcv_nxt;
                    retry_count++;
                } else {
                    s->rto_deadline = 0ULL;
                }
            }
        }

        spinlock_irq_restore(&s->lock, sirq);
    }
    spinlock_irq_restore(&tcp_reg_lock, rirq);

    for (size_t i = 0; i < free_count; i++) {
        tcp_free_socket(to_free[i]);
    }
    for (size_t i = 0; i < retry_count; i++) {
        (void)tcp_tx_segment(&retries[i]);
        tcp_tx_desc_free_payload(&retries[i]);
    }
}

void tcp_input(struct netdev *dev, uint32_t src_ip, uint32_t dst_ip,
               const uint8_t *payload, size_t len)
{
    if (payload == NULL || len < sizeof(struct tcp_hdr)) {
        return;
    }

    struct tcp_hdr th;
    memcpy(&th, payload, sizeof(th));
    size_t hdr_len = (size_t)(th.data_off >> 4) * 4U;
    if (hdr_len < sizeof(struct tcp_hdr) || hdr_len > len) {
        return;
    }

    if (tcp_checksum_be(src_ip, dst_ip, payload, len) != 0U) {
        if (dev != NULL) { dev->rx_errors++; }
        return;
    }

    uint16_t src_port = net_ntohs(th.src_port);
    uint16_t dst_port = net_ntohs(th.dst_port);
    uint32_t seg_seq = net_ntohl(th.seq);
    uint32_t seg_ack = net_ntohl(th.ack);
    uint8_t flags = th.flags;
    uint16_t seg_wnd = net_ntohs(th.window);
    const uint8_t *data = payload + hdr_len;
    size_t data_len = len - hdr_len;
    uint16_t opt_mss = (hdr_len > sizeof(struct tcp_hdr))
                       ? parse_mss_option(payload + sizeof(struct tcp_hdr), hdr_len - sizeof(struct tcp_hdr))
                       : TCP_DEFAULT_MSS;

    struct tcp_tx_desc reply;
    memset(&reply, 0, sizeof(reply));

    uint64_t rirq = spinlock_irq_save(&tcp_reg_lock);

    /* 1. Exact 4-tuple match (connected / handshaking / closing sockets). */
    struct tcp_socket *s = NULL;
    struct tcp_socket *listener = NULL;
    for (size_t i = 0; i < TCP_MAX_SOCKETS; i++) {
        struct tcp_socket *cand = tcp_registry[i];
        if (cand == NULL || !cand->active || !cand->bound) { continue; }
        if (cand->local_port != dst_port) { continue; }
        if (cand->local_ip != 0U && cand->local_ip != dst_ip) { continue; }

        if (cand->state == TCP_LISTEN) {
            if (listener == NULL) { listener = cand; }
            continue;
        }
        if (cand->state != TCP_CLOSED &&
            cand->peer_ip == src_ip && cand->peer_port == src_port) {
            s = cand;
            break;
        }
    }

    /* 2. Incoming SYN on a LISTEN socket -> spawn child socket in accept_q. */
    if (s == NULL && listener != NULL) {
        if ((flags & TCP_FLAG_RST) != 0U) {
            spinlock_irq_restore(&tcp_reg_lock, rirq);
            return;
        }
        if ((flags & TCP_FLAG_SYN) != 0U && (flags & TCP_FLAG_ACK) == 0U) {
            uint64_t lirq = spinlock_irq_save(&listener->lock);
            bool has_room = (listener->accept_count < listener->max_backlog) &&
                            (listener->accept_count < TCP_ACCEPT_Q_CAP);
            if (has_room) {
                struct tcp_socket *child = (struct tcp_socket *)kcalloc(1U, sizeof(struct tcp_socket));
                if (child != NULL && tcp_ensure_buffers(child)) {
                    spinlock_init(&child->lock);
                    child->active = true;
                    child->bound = true;
                    child->in_accept_q = true;
                    child->state = TCP_SYN_RCVD;
                    child->local_ip = dst_ip;
                    child->local_port = dst_port;
                    child->peer_ip = src_ip;
                    child->peer_port = src_port;
                    child->peer_mss = opt_mss;
                    child->peer_wnd = (seg_wnd > 0U) ? seg_wnd : TCP_DEFAULT_MSS;
                    child->rcv_nxt = seg_seq + 1U;
                    uint32_t iss = tcp_generate_isn(dst_port, src_port);
                    child->snd_una = iss;
                    child->snd_nxt = iss + 1U;
                    child->rto_ticks = TCP_RTO_INIT_TICKS;
                    child->rto_deadline = timer_get_ticks() + child->rto_ticks;

                    if (tcp_register_locked(child)) {
                        listener->accept_q[listener->accept_count++] = child;
                        reply.valid = true;
                        reply.src_ip = dst_ip;
                        reply.dst_ip = src_ip;
                        reply.src_port = dst_port;
                        reply.dst_port = src_port;
                        reply.seq = iss;
                        reply.ack = child->rcv_nxt;
                        reply.flags = (uint8_t)(TCP_FLAG_SYN | TCP_FLAG_ACK);
                        reply.window = tcp_rcv_window_locked(child);
                        reply.include_mss = true;
                    } else {
                        tcp_free_socket(child);
                    }
                } else if (child != NULL) {
                    tcp_free_socket(child);
                }
            }
            spinlock_irq_restore(&listener->lock, lirq);
        }
        spinlock_irq_restore(&tcp_reg_lock, rirq);
        if (reply.valid) { (void)tcp_tx_segment(&reply); }
        return;
    }

    /* 3. No matching socket -> send RST (unless incoming is already RST). */
    if (s == NULL) {
        spinlock_irq_restore(&tcp_reg_lock, rirq);
        if ((flags & TCP_FLAG_RST) == 0U) {
            reply.valid = true;
            reply.src_ip = dst_ip;
            reply.dst_ip = src_ip;
            reply.src_port = dst_port;
            reply.dst_port = src_port;
            if ((flags & TCP_FLAG_ACK) != 0U) {
                reply.seq = seg_ack;
                reply.ack = 0U;
                reply.flags = TCP_FLAG_RST;
            } else {
                uint32_t advance = (uint32_t)data_len +
                                   (((flags & TCP_FLAG_SYN) != 0U) ? 1U : 0U) +
                                   (((flags & TCP_FLAG_FIN) != 0U) ? 1U : 0U);
                reply.seq = 0U;
                reply.ack = seg_seq + advance;
                reply.flags = (uint8_t)(TCP_FLAG_RST | TCP_FLAG_ACK);
            }
            reply.window = 0U;
            (void)tcp_tx_segment(&reply);
        }
        return;
    }

    /* 4. Matched socket state machine */
    uint64_t sirq = spinlock_irq_save(&s->lock);

    /* Handle RST */
    if ((flags & TCP_FLAG_RST) != 0U) {
        if (s->state == TCP_SYN_SENT) {
            if ((flags & TCP_FLAG_ACK) == 0U || seg_ack == s->snd_nxt) {
                s->last_error = ECONNREFUSED;
                s->state = TCP_CLOSED;
                s->rto_deadline = 0ULL;
            }
        } else {
            s->last_error = ECONNRESET;
            s->state = TCP_CLOSED;
            s->rto_deadline = 0ULL;
        }
        spinlock_irq_restore(&s->lock, sirq);
        spinlock_irq_restore(&tcp_reg_lock, rirq);
        return;
    }

    bool need_ack = false;

    if (s->state == TCP_SYN_SENT) {
        if ((flags & (TCP_FLAG_SYN | TCP_FLAG_ACK)) == (TCP_FLAG_SYN | TCP_FLAG_ACK) &&
            seg_ack == s->snd_nxt) {
            s->snd_una = seg_ack;
            s->rcv_nxt = seg_seq + 1U;
            s->peer_mss = opt_mss;
            s->peer_wnd = (seg_wnd > 0U) ? seg_wnd : TCP_DEFAULT_MSS;
            s->state = TCP_ESTABLISHED;
            s->rto_deadline = 0ULL;
            s->retransmits = 0U;
            need_ack = true;
        }
    } else {
        /* Process ACK for SYN_RCVD / ESTABLISHED / closing states */
        if ((flags & TCP_FLAG_ACK) != 0U) {
            s->peer_wnd = seg_wnd;

            if (s->state == TCP_SYN_RCVD) {
                if (seg_ack == s->snd_nxt) {
                    s->snd_una = seg_ack;
                    s->state = TCP_ESTABLISHED;
                    s->rto_deadline = 0ULL;
                    s->retransmits = 0U;
                }
            } else {
                if (seq_gt(seg_ack, s->snd_una) && seq_le(seg_ack, s->snd_nxt)) {
                    uint32_t delta = seg_ack - s->snd_una;
                    size_t data_acked = (delta < s->tx_count) ? (size_t)delta : s->tx_count;
                    if (data_acked > 0U) {
                        s->tx_tail = (s->tx_tail + data_acked) % TCP_TX_CAP;
                        s->tx_count -= data_acked;
                    }
                    s->snd_una = seg_ack;

                    if (s->fin_sent && !s->fin_acked && seq_ge(seg_ack, s->fin_seq + 1U)) {
                        s->fin_acked = true;
                    }

                    s->retransmits = 0U;
                    s->rto_ticks = TCP_RTO_INIT_TICKS;
                    if (s->tx_count > 0U || (s->fin_sent && !s->fin_acked)) {
                        s->rto_deadline = timer_get_ticks() + s->rto_ticks;
                    } else {
                        s->rto_deadline = 0ULL;
                    }

                    if (s->state == TCP_FIN_WAIT_1 && s->fin_acked) {
                        s->state = TCP_FIN_WAIT_2;
                    } else if (s->state == TCP_CLOSING && s->fin_acked) {
                        s->state = TCP_TIME_WAIT;
                        s->time_wait_deadline = timer_get_ticks() + TCP_TIMEWAIT_TICKS;
                    } else if (s->state == TCP_LAST_ACK && s->fin_acked) {
                        s->state = TCP_CLOSED;
                        s->rto_deadline = 0ULL;
                    }
                }
            }
        }

        /* Process incoming payload bytes */
        if (data_len > 0U &&
            (s->state == TCP_ESTABLISHED || s->state == TCP_FIN_WAIT_1 || s->state == TCP_FIN_WAIT_2)) {
            uint32_t seg_end = seg_seq + (uint32_t)data_len;
            if (seq_le(seg_seq, s->rcv_nxt) && seq_gt(seg_end, s->rcv_nxt)) {
                uint32_t skip = s->rcv_nxt - seg_seq;
                size_t avail = data_len - (size_t)skip;
                size_t rx_free = (s->rx_buf != NULL && s->rx_count < TCP_RX_CAP)
                                 ? (TCP_RX_CAP - s->rx_count) : 0U;
                size_t take = (avail < rx_free) ? avail : rx_free;
                const uint8_t *src_p = data + skip;
                for (size_t i = 0; i < take; i++) {
                    s->rx_buf[s->rx_head] = src_p[i];
                    s->rx_head = (s->rx_head + 1U) % TCP_RX_CAP;
                }
                s->rx_count += take;
                s->rcv_nxt += (uint32_t)take;
                need_ack = true;
            } else {
                /* Out-of-order or duplicate segment -> advertise current rcv_nxt */
                need_ack = true;
            }
        }

        /* Process incoming FIN only once all preceding bytes have arrived in order */
        if ((flags & TCP_FLAG_FIN) != 0U) {
            uint32_t fin_pos = seg_seq + (uint32_t)data_len;
            if (fin_pos == s->rcv_nxt) {
                s->rcv_nxt++;
                s->peer_fin = true;
                need_ack = true;
                if (s->state == TCP_ESTABLISHED || s->state == TCP_SYN_RCVD) {
                    s->state = TCP_CLOSE_WAIT;
                } else if (s->state == TCP_FIN_WAIT_1) {
                    if (s->fin_acked) {
                        s->state = TCP_TIME_WAIT;
                        s->time_wait_deadline = timer_get_ticks() + TCP_TIMEWAIT_TICKS;
                    } else {
                        s->state = TCP_CLOSING;
                    }
                } else if (s->state == TCP_FIN_WAIT_2) {
                    s->state = TCP_TIME_WAIT;
                    s->time_wait_deadline = timer_get_ticks() + TCP_TIMEWAIT_TICKS;
                }
            } else {
                need_ack = true;
            }
        }

        /* Refresh TIME_WAIT timer on duplicate FIN */
        if (s->state == TCP_TIME_WAIT && (flags & TCP_FLAG_FIN) != 0U) {
            s->time_wait_deadline = timer_get_ticks() + TCP_TIMEWAIT_TICKS;
            need_ack = true;
        }
    }

    if (need_ack && s->state != TCP_CLOSED) {
        reply.valid = true;
        reply.src_ip = s->local_ip;
        reply.dst_ip = s->peer_ip;
        reply.src_port = s->local_port;
        reply.dst_port = s->peer_port;
        reply.seq = s->snd_nxt;
        reply.ack = s->rcv_nxt;
        reply.flags = TCP_FLAG_ACK;
        reply.window = tcp_rcv_window_locked(s);
    }

    spinlock_irq_restore(&s->lock, sirq);
    spinlock_irq_restore(&tcp_reg_lock, rirq);

    if (reply.valid) {
        (void)tcp_tx_segment(&reply);
    }
}

static int64_t tcp_send_internal(struct tcp_socket *s, const void *buf, size_t len, uint32_t flags)
{
    if (s == NULL || (len > 0U && buf == NULL)) { return -EINVAL; }
    if (len == 0U) { return 0; }

    const uint8_t *src = (const uint8_t *)buf;
    size_t total_sent = 0U;
    uint32_t fast_polls = 0U;

    while (total_sent < len) {
        net_poll();

        struct tcp_tx_desc tx;
        memset(&tx, 0, sizeof(tx));
        bool wait_space = false;
        bool nonblock = false;
        int err = 0;

        uint64_t sirq = spinlock_irq_save(&s->lock);
        nonblock = s->nonblock || ((flags & EAGLEOS_MSG_DONTWAIT) != 0U);

        if (s->shut_wr) {
            err = -EPIPE;
        } else if (s->state == TCP_CLOSED) {
            err = (s->last_error != 0) ? -s->last_error : -EPIPE;
        } else if (s->state != TCP_ESTABLISHED && s->state != TCP_CLOSE_WAIT) {
            err = -ENOTCONN;
        } else {
            size_t tx_free = (s->tx_buf != NULL && s->tx_count < TCP_TX_CAP)
                             ? (TCP_TX_CAP - s->tx_count) : 0U;
            size_t wnd_rem = (s->peer_wnd > s->tx_count) ? (s->peer_wnd - s->tx_count) : 0U;
            size_t max_chunk = tx_free;
            if (wnd_rem < max_chunk) { max_chunk = wnd_rem; }
            if (s->peer_mss < max_chunk) { max_chunk = s->peer_mss; }
            if (len - total_sent < max_chunk) { max_chunk = len - total_sent; }

            if (max_chunk == 0U) {
                wait_space = true;
            } else {
                uint8_t *seg_payload = (uint8_t *)kmalloc(max_chunk);
                if (seg_payload == NULL) {
                    err = -ENOMEM;
                } else {
                    memcpy(seg_payload, src + total_sent, max_chunk);
                    for (size_t i = 0; i < max_chunk; i++) {
                        s->tx_buf[s->tx_head] = seg_payload[i];
                        s->tx_head = (s->tx_head + 1U) % TCP_TX_CAP;
                    }
                    s->tx_count += max_chunk;

                    tx.valid = true;
                    tx.src_ip = s->local_ip;
                    tx.dst_ip = s->peer_ip;
                    tx.src_port = s->local_port;
                    tx.dst_port = s->peer_port;
                    tx.seq = s->snd_nxt;
                    tx.ack = s->rcv_nxt;
                    tx.flags = (uint8_t)(TCP_FLAG_ACK | TCP_FLAG_PSH);
                    tx.window = tcp_rcv_window_locked(s);
                    tx.payload = seg_payload;
                    tx.payload_len = max_chunk;

                    s->snd_nxt += (uint32_t)max_chunk;
                    tcp_arm_rto_locked(s);
                }
            }
        }
        spinlock_irq_restore(&s->lock, sirq);

        if (err < 0) {
            if (err == -EPIPE) {
                (void)sched_send_signal((int)sched_current_pid(), SIGPIPE);
            }
            return (total_sent > 0U) ? (int64_t)total_sent : err;
        }

        if (tx.valid) {
            size_t sent_now = tx.payload_len;
            int tx_rc = tcp_tx_segment(&tx);
            tcp_tx_desc_free_payload(&tx);
            if (tx_rc < 0 && total_sent == 0U) {
                return tx_rc;
            }
            total_sent += sent_now;
            fast_polls = 0U;
            if (nonblock) { break; }
            continue;
        }

        if (wait_space) {
            if (nonblock) {
                return (total_sent > 0U) ? (int64_t)total_sent : -EAGAIN;
            }
            if (sched_has_pending_fatal_signal()) {
                return (total_sent > 0U) ? (int64_t)total_sent : -EINTR;
            }
            if (fast_polls < 16U) {
                fast_polls++;
                sched_yield();
            } else {
                sched_sleep_ms(10ULL);
            }
        }
    }

    return (int64_t)total_sent;
}

static int64_t tcp_recv_internal(struct tcp_socket *s, void *buf, size_t len, uint32_t flags)
{
    if (s == NULL || (len > 0U && buf == NULL)) { return -EINVAL; }
    if (len == 0U) { return 0; }

    uint64_t sirq = spinlock_irq_save(&s->lock);
    bool nonblock = s->nonblock || ((flags & EAGLEOS_MSG_DONTWAIT) != 0U);
    bool peek = (flags & EAGLEOS_MSG_PEEK) != 0U;
    uint32_t timeout_ms = s->rcv_timeout_ms;
    spinlock_irq_restore(&s->lock, sirq);

    uint64_t deadline = 0ULL;
    if (!nonblock && timeout_ms > 0U) {
        uint64_t ticks = ((uint64_t)timeout_ms * TIMER_HZ + 999ULL) / 1000ULL;
        if (ticks == 0ULL) { ticks = 1ULL; }
        deadline = timer_get_ticks() + ticks;
    }

    uint8_t *dst = (uint8_t *)buf;
    uint32_t fast_polls = 0U;

    for (;;) {
        net_poll();

        struct tcp_tx_desc wnd_ack;
        memset(&wnd_ack, 0, sizeof(wnd_ack));

        sirq = spinlock_irq_save(&s->lock);
        if (s->rx_count > 0U && s->rx_buf != NULL) {
            size_t old_free = TCP_RX_CAP - s->rx_count;
            size_t n = (s->rx_count < len) ? s->rx_count : len;
            for (size_t i = 0; i < n; i++) {
                dst[i] = s->rx_buf[(s->rx_tail + i) % TCP_RX_CAP];
            }
            if (!peek) {
                s->rx_tail = (s->rx_tail + n) % TCP_RX_CAP;
                s->rx_count -= n;
                size_t new_free = TCP_RX_CAP - s->rx_count;
                /* Send explicit window-update ACK when RX buffer reopens */
                if (old_free < (size_t)TCP_DEFAULT_MSS * 2U &&
                    new_free >= (size_t)TCP_DEFAULT_MSS * 2U &&
                    (s->state == TCP_ESTABLISHED || s->state == TCP_FIN_WAIT_1 || s->state == TCP_FIN_WAIT_2)) {
                    wnd_ack.valid = true;
                    wnd_ack.src_ip = s->local_ip;
                    wnd_ack.dst_ip = s->peer_ip;
                    wnd_ack.src_port = s->local_port;
                    wnd_ack.dst_port = s->peer_port;
                    wnd_ack.seq = s->snd_nxt;
                    wnd_ack.ack = s->rcv_nxt;
                    wnd_ack.flags = TCP_FLAG_ACK;
                    wnd_ack.window = tcp_rcv_window_locked(s);
                }
            }
            spinlock_irq_restore(&s->lock, sirq);
            if (wnd_ack.valid) { (void)tcp_tx_segment(&wnd_ack); }
            return (int64_t)n;
        }

        bool eof = s->peer_fin || s->shut_rd ||
                   s->state == TCP_CLOSE_WAIT || s->state == TCP_LAST_ACK || s->state == TCP_TIME_WAIT;
        enum tcp_state st = s->state;
        int err = s->last_error;
        spinlock_irq_restore(&s->lock, sirq);

        if (eof) { return 0; }
        if (st == TCP_CLOSED) { return (err != 0) ? -err : 0; }
        if (st == TCP_LISTEN) { return -ENOTCONN; }
        if (nonblock) { return -EAGAIN; }
        if (deadline != 0ULL && timer_get_ticks() >= deadline) { return -EAGAIN; }
        if (sched_has_pending_fatal_signal()) { return -EINTR; }

        if (fast_polls < 16U) {
            fast_polls++;
            sched_yield();
        } else {
            sched_sleep_ms(10ULL);
        }
    }
}

static int64_t tcp_vfs_read(struct vfs_node *node, uint64_t offset, void *out, size_t count)
{
    (void)offset;
    struct tcp_socket *s = (struct tcp_socket *)node->fs_data;
    return tcp_recv_internal(s, out, count, 0U);
}

static int64_t tcp_vfs_write(struct vfs_node *node, uint64_t offset, const void *in, size_t count)
{
    (void)offset;
    struct tcp_socket *s = (struct tcp_socket *)node->fs_data;
    return tcp_send_internal(s, in, count, 0U);
}

static int tcp_vfs_poll(struct vfs_node *node, uint32_t events)
{
    struct tcp_socket *s = (struct tcp_socket *)node->fs_data;
    if (s == NULL) { return EAGLEOS_POLLERR; }

    int rev = 0;
    uint64_t sirq = spinlock_irq_save(&s->lock);

    if (s->state == TCP_LISTEN) {
        if ((events & EAGLEOS_POLLIN) != 0U) {
            for (size_t i = 0; i < s->accept_count; i++) {
                struct tcp_socket *c = s->accept_q[i];
                if (c != NULL && (c->state == TCP_ESTABLISHED || c->state == TCP_CLOSE_WAIT)) {
                    rev |= EAGLEOS_POLLIN;
                    break;
                }
            }
        }
        spinlock_irq_restore(&s->lock, sirq);
        return rev;
    }

    if (s->state == TCP_SYN_SENT) {
        spinlock_irq_restore(&s->lock, sirq);
        return 0;
    }

    if ((events & EAGLEOS_POLLIN) != 0U) {
        if (s->rx_count > 0U || s->peer_fin || s->state == TCP_CLOSE_WAIT || s->state == TCP_CLOSED) {
            rev |= EAGLEOS_POLLIN;
        }
    }
    if ((events & EAGLEOS_POLLOUT) != 0U) {
        if ((s->state == TCP_ESTABLISHED || s->state == TCP_CLOSE_WAIT) &&
            !s->shut_wr && s->tx_count < TCP_TX_CAP) {
            rev |= EAGLEOS_POLLOUT;
        } else if (s->state == TCP_CLOSED) {
            rev |= EAGLEOS_POLLOUT;
        }
    }
    if (s->last_error != 0) {
        rev |= EAGLEOS_POLLERR;
    }
    if (s->state == TCP_CLOSED || (s->peer_fin && s->shut_wr)) {
        rev |= EAGLEOS_POLLHUP;
    }

    spinlock_irq_restore(&s->lock, sirq);
    return rev;
}

static void tcp_vfs_release(struct vfs_node *node)
{
    if (node == NULL) { return; }
    struct tcp_socket *s = (struct tcp_socket *)node->fs_data;
    kfree(node);
    if (s == NULL) { return; }

    struct tcp_tx_desc fin_tx;
    memset(&fin_tx, 0, sizeof(fin_tx));
    struct tcp_socket *aborted[TCP_ACCEPT_Q_CAP];
    size_t aborted_count = 0U;
    bool free_now = false;

    uint64_t rirq = spinlock_irq_save(&tcp_reg_lock);
    uint64_t sirq = spinlock_irq_save(&s->lock);

    s->user_closed = true;
    s->shut_rd = true;
    s->shut_wr = true;

    if (s->state == TCP_LISTEN) {
        for (size_t i = 0; i < s->accept_count; i++) {
            struct tcp_socket *c = s->accept_q[i];
            if (c != NULL) {
                tcp_unregister_locked(c);
                c->in_accept_q = false;
                c->user_closed = true;
                c->state = TCP_CLOSED;
                aborted[aborted_count++] = c;
            }
            s->accept_q[i] = NULL;
        }
        s->accept_count = 0U;
        s->state = TCP_CLOSED;
    } else if (s->state == TCP_ESTABLISHED || s->state == TCP_CLOSE_WAIT) {
        if (!s->fin_sent) {
            s->fin_sent = true;
            s->fin_seq = s->snd_nxt;
            s->snd_nxt++;
            s->state = (s->state == TCP_ESTABLISHED) ? TCP_FIN_WAIT_1 : TCP_LAST_ACK;
            tcp_arm_rto_locked(s);

            fin_tx.valid = true;
            fin_tx.src_ip = s->local_ip;
            fin_tx.dst_ip = s->peer_ip;
            fin_tx.src_port = s->local_port;
            fin_tx.dst_port = s->peer_port;
            fin_tx.seq = s->fin_seq;
            fin_tx.ack = s->rcv_nxt;
            fin_tx.flags = (uint8_t)(TCP_FLAG_FIN | TCP_FLAG_ACK);
            fin_tx.window = 0U;
        }
        s->orphan_deadline = timer_get_ticks() + TCP_ORPHAN_TICKS;
    } else if (s->state == TCP_SYN_SENT || s->state == TCP_SYN_RCVD) {
        s->state = TCP_CLOSED;
        s->rto_deadline = 0ULL;
    } else if (s->state != TCP_CLOSED) {
        s->orphan_deadline = timer_get_ticks() + TCP_ORPHAN_TICKS;
    }

    if (s->state == TCP_CLOSED) {
        s->active = false;
        tcp_unregister_locked(s);
        free_now = true;
    }

    spinlock_irq_restore(&s->lock, sirq);
    spinlock_irq_restore(&tcp_reg_lock, rirq);

    for (size_t i = 0; i < aborted_count; i++) {
        tcp_free_socket(aborted[i]);
    }
    if (fin_tx.valid) {
        (void)tcp_tx_segment(&fin_tx);
    }
    if (free_now) {
        tcp_free_socket(s);
    }
}

static const struct vfs_ops tcp_sock_ops = {
    .read = tcp_vfs_read,
    .write = tcp_vfs_write,
    .poll = tcp_vfs_poll,
    .release = tcp_vfs_release
};

bool tcp_socket_is_vnode(const struct vfs_node *node)
{
    return node != NULL && node->type == VFS_TYPE_SOCKET && node->ops == &tcp_sock_ops;
}

static struct vfs_node *wrap_tcp_vnode(struct tcp_socket *s)
{
    struct vfs_node *node = (struct vfs_node *)kcalloc(1U, sizeof(struct vfs_node));
    if (node == NULL) { return NULL; }
    node->ino = 0xFFFFFFFAULL;
    node->type = VFS_TYPE_SOCKET;
    node->mode = 0777U;
    node->nlink = 1U;
    node->refcount = 1U;
    node->ops = &tcp_sock_ops;
    node->fs_data = s;
    return node;
}

static int get_tcp_from_fd(struct vfs_fd_table *table, int fd,
                           struct vfs_file **file_out, struct tcp_socket **sock_out)
{
    struct vfs_file *f = vfs_fd_get_file(table, fd);
    if (f == NULL) { return -EBADF; }
    if (!tcp_socket_is_vnode(f->node) || f->node->fs_data == NULL) {
        vfs_file_put(f);
        return -ENOTSOCK;
    }
    *file_out = f;
    *sock_out = (struct tcp_socket *)f->node->fs_data;
    return 0;
}

int tcp_socket_create(struct vfs_fd_table *table, int type, int protocol)
{
    if (protocol != 0 && protocol != EAGLEOS_IPPROTO_TCP) {
        return -EPROTONOSUPPORT;
    }

    bool nonblock = ((uint32_t)type & EAGLEOS_SOCK_NONBLOCK) != 0U;
    uint32_t fd_flags = VFS_O_RDWR |
                        (nonblock ? VFS_O_NONBLOCK : 0U) |
                        ((((uint32_t)type & EAGLEOS_SOCK_CLOEXEC) != 0U) ? VFS_O_CLOEXEC : 0U);

    struct tcp_socket *s = (struct tcp_socket *)kcalloc(1U, sizeof(struct tcp_socket));
    if (s == NULL) { return -ENOMEM; }

    spinlock_init(&s->lock);
    s->active = true;
    s->nonblock = nonblock;
    s->state = TCP_CLOSED;
    s->peer_mss = TCP_DEFAULT_MSS;
    s->peer_wnd = TCP_DEFAULT_MSS;

    struct vfs_node *node = wrap_tcp_vnode(s);
    if (node == NULL) {
        kfree(s);
        return -ENOMEM;
    }

    uint64_t rirq = spinlock_irq_save(&tcp_reg_lock);
    bool registered = tcp_register_locked(s);
    spinlock_irq_restore(&tcp_reg_lock, rirq);

    if (!registered) {
        kfree(node);
        kfree(s);
        return -ENFILE;
    }

    int fd = vfs_install_vnode_fd(table, node, fd_flags);
    vfs_node_unref(node);
    return fd;
}

int tcp_socket_bind(struct vfs_fd_table *table, int fd, const struct eagleos_sockaddr_in *addr)
{
    if (addr == NULL) { return -EINVAL; }
    if (addr->sin_family != EAGLEOS_AF_INET) { return -EAFNOSUPPORT; }

    struct vfs_file *f = NULL;
    struct tcp_socket *s = NULL;
    int rc = get_tcp_from_fd(table, fd, &f, &s);
    if (rc < 0) { return rc; }

    uint32_t want_ip = net_ntohl(addr->sin_addr);
    uint16_t want_port = net_ntohs(addr->sin_port);

    uint64_t rirq = spinlock_irq_save(&tcp_reg_lock);
    uint64_t sirq = spinlock_irq_save(&s->lock);

    if (s->state != TCP_CLOSED) {
        rc = -EINVAL;
    } else if (want_port == 0U) {
        want_port = tcp_alloc_ephemeral_locked(want_ip);
        if (want_port == 0U) {
            rc = -EADDRNOTAVAIL;
        } else {
            s->local_ip = want_ip;
            s->local_port = want_port;
            s->bound = true;
            rc = 0;
        }
    } else if (tcp_port_in_use_locked(want_port, want_ip, s, s->so_reuseaddr)) {
        rc = -EADDRINUSE;
    } else {
        s->local_ip = want_ip;
        s->local_port = want_port;
        s->bound = true;
        rc = 0;
    }

    spinlock_irq_restore(&s->lock, sirq);
    spinlock_irq_restore(&tcp_reg_lock, rirq);
    vfs_file_put(f);
    return rc;
}

int tcp_socket_listen(struct vfs_fd_table *table, int fd, int backlog)
{
    struct vfs_file *f = NULL;
    struct tcp_socket *s = NULL;
    int rc = get_tcp_from_fd(table, fd, &f, &s);
    if (rc < 0) { return rc; }

    if (backlog <= 0) { backlog = 4; }
    if ((size_t)backlog > TCP_ACCEPT_Q_CAP) { backlog = (int)TCP_ACCEPT_Q_CAP; }

    uint64_t rirq = spinlock_irq_save(&tcp_reg_lock);
    uint64_t sirq = spinlock_irq_save(&s->lock);

    if (!s->bound) {
        uint16_t port = tcp_alloc_ephemeral_locked(0U);
        if (port == 0U) {
            spinlock_irq_restore(&s->lock, sirq);
            spinlock_irq_restore(&tcp_reg_lock, rirq);
            vfs_file_put(f);
            return -EADDRNOTAVAIL;
        }
        s->local_ip = 0U;
        s->local_port = port;
        s->bound = true;
    }

    if (s->state != TCP_CLOSED && s->state != TCP_LISTEN) {
        rc = -EINVAL;
    } else {
        s->state = TCP_LISTEN;
        s->max_backlog = (size_t)backlog;
        rc = 0;
    }

    spinlock_irq_restore(&s->lock, sirq);
    spinlock_irq_restore(&tcp_reg_lock, rirq);
    vfs_file_put(f);
    return rc;
}

int tcp_socket_accept(struct vfs_fd_table *table, int fd, struct eagleos_sockaddr_in *peer_out,
                      uint32_t flags)
{
    struct vfs_file *f = NULL;
    struct tcp_socket *listener = NULL;
    int rc = get_tcp_from_fd(table, fd, &f, &listener);
    if (rc < 0) { return rc; }

    uint32_t fast_polls = 0U;
    for (;;) {
        net_poll();

        struct tcp_socket *ready_child = NULL;
        struct tcp_socket *dead_child = NULL;
        bool nonblock = false;

        uint64_t rirq = spinlock_irq_save(&tcp_reg_lock);
        uint64_t lirq = spinlock_irq_save(&listener->lock);

        if (listener->state != TCP_LISTEN) {
            spinlock_irq_restore(&listener->lock, lirq);
            spinlock_irq_restore(&tcp_reg_lock, rirq);
            vfs_file_put(f);
            return -EINVAL;
        }
        nonblock = listener->nonblock;

        for (size_t i = 0; i < listener->accept_count; i++) {
            struct tcp_socket *c = listener->accept_q[i];
            if (c == NULL) { continue; }
            if (c->state == TCP_ESTABLISHED || c->state == TCP_CLOSE_WAIT) {
                ready_child = c;
                ready_child->in_accept_q = false;
                for (size_t j = i; j + 1U < listener->accept_count; j++) {
                    listener->accept_q[j] = listener->accept_q[j + 1U];
                }
                listener->accept_q[--listener->accept_count] = NULL;
                break;
            }
            if (c->state == TCP_CLOSED) {
                dead_child = c;
                dead_child->in_accept_q = false;
                tcp_unregister_locked(dead_child);
                for (size_t j = i; j + 1U < listener->accept_count; j++) {
                    listener->accept_q[j] = listener->accept_q[j + 1U];
                }
                listener->accept_q[--listener->accept_count] = NULL;
                break;
            }
        }

        spinlock_irq_restore(&listener->lock, lirq);
        spinlock_irq_restore(&tcp_reg_lock, rirq);

        if (dead_child != NULL) {
            tcp_free_socket(dead_child);
            continue;
        }

        if (ready_child != NULL) {
            bool child_nb = (flags & EAGLEOS_SOCK_NONBLOCK) != 0U;
            ready_child->nonblock = child_nb;
            uint32_t fd_flags = VFS_O_RDWR |
                                (child_nb ? VFS_O_NONBLOCK : 0U) |
                                (((flags & EAGLEOS_SOCK_CLOEXEC) != 0U) ? VFS_O_CLOEXEC : 0U);
            struct vfs_node *cnode = wrap_tcp_vnode(ready_child);
            if (cnode == NULL) {
                uint64_t r2 = spinlock_irq_save(&tcp_reg_lock);
                tcp_unregister_locked(ready_child);
                spinlock_irq_restore(&tcp_reg_lock, r2);
                tcp_free_socket(ready_child);
                vfs_file_put(f);
                return -ENOMEM;
            }
            if (peer_out != NULL) {
                memset(peer_out, 0, sizeof(*peer_out));
                peer_out->sin_family = EAGLEOS_AF_INET;
                peer_out->sin_port = net_htons(ready_child->peer_port);
                peer_out->sin_addr = net_htonl(ready_child->peer_ip);
            }
            int newfd = vfs_install_vnode_fd(table, cnode, fd_flags);
            vfs_node_unref(cnode);
            vfs_file_put(f);
            return newfd;
        }

        if (nonblock) {
            vfs_file_put(f);
            return -EAGAIN;
        }
        if (sched_has_pending_fatal_signal()) {
            vfs_file_put(f);
            return -EINTR;
        }

        if (fast_polls < 16U) {
            fast_polls++;
            sched_yield();
        } else {
            sched_sleep_ms(10ULL);
        }
    }
}

int tcp_socket_connect(struct vfs_fd_table *table, int fd, const struct eagleos_sockaddr_in *addr)
{
    if (addr == NULL) { return -EINVAL; }
    if (addr->sin_family != EAGLEOS_AF_INET) { return -EAFNOSUPPORT; }

    uint32_t dst_ip = net_ntohl(addr->sin_addr);
    uint16_t dst_port = net_ntohs(addr->sin_port);
    if (dst_ip == 0U || dst_port == 0U || dst_ip == 0xFFFFFFFFU) {
        return -EINVAL;
    }

    struct vfs_file *f = NULL;
    struct tcp_socket *s = NULL;
    int rc = get_tcp_from_fd(table, fd, &f, &s);
    if (rc < 0) { return rc; }

    struct netdev *dev = netdev_default();
    bool is_loopback = ((dst_ip >> 24) == 127U) ||
                       (dev != NULL && dev->ip_addr != 0U && dst_ip == dev->ip_addr);
    if (!is_loopback) {
        if (dev == NULL) { vfs_file_put(f); return -ENODEV; }
        if (!dev->up) { vfs_file_put(f); return -ENETDOWN; }
        if (dev->ip_addr == 0U) { vfs_file_put(f); return -ENETUNREACH; }
    }

    uint32_t src_ip = is_loopback ? dst_ip : dev->ip_addr;

    if (!tcp_ensure_buffers(s)) {
        vfs_file_put(f);
        return -ENOMEM;
    }

    struct tcp_tx_desc syn_tx;
    memset(&syn_tx, 0, sizeof(syn_tx));
    bool nonblock = false;

    uint64_t rirq = spinlock_irq_save(&tcp_reg_lock);
    uint64_t sirq = spinlock_irq_save(&s->lock);

    if (s->state == TCP_ESTABLISHED) {
        spinlock_irq_restore(&s->lock, sirq);
        spinlock_irq_restore(&tcp_reg_lock, rirq);
        vfs_file_put(f);
        return -EISCONN;
    }
    if (s->state != TCP_CLOSED) {
        spinlock_irq_restore(&s->lock, sirq);
        spinlock_irq_restore(&tcp_reg_lock, rirq);
        vfs_file_put(f);
        return -EALREADY;
    }

    if (!s->bound) {
        uint16_t port = tcp_alloc_ephemeral_locked(src_ip);
        if (port == 0U) {
            spinlock_irq_restore(&s->lock, sirq);
            spinlock_irq_restore(&tcp_reg_lock, rirq);
            vfs_file_put(f);
            return -EADDRNOTAVAIL;
        }
        s->local_ip = src_ip;
        s->local_port = port;
        s->bound = true;
    } else if (s->local_ip == 0U) {
        s->local_ip = src_ip;
    }

    s->peer_ip = dst_ip;
    s->peer_port = dst_port;
    s->last_error = 0;
    s->peer_fin = false;
    s->fin_sent = false;
    s->fin_acked = false;
    s->shut_rd = false;
    s->shut_wr = false;
    s->rx_head = s->rx_tail = s->rx_count = 0U;
    s->tx_head = s->tx_tail = s->tx_count = 0U;

    uint32_t iss = tcp_generate_isn(s->local_port, dst_port);
    s->snd_una = iss;
    s->snd_nxt = iss + 1U;
    s->state = TCP_SYN_SENT;
    s->rto_ticks = TCP_RTO_INIT_TICKS;
    s->retransmits = 0U;
    s->rto_deadline = timer_get_ticks() + s->rto_ticks;
    nonblock = s->nonblock;

    syn_tx.valid = true;
    syn_tx.src_ip = s->local_ip;
    syn_tx.dst_ip = dst_ip;
    syn_tx.src_port = s->local_port;
    syn_tx.dst_port = dst_port;
    syn_tx.seq = iss;
    syn_tx.ack = 0U;
    syn_tx.flags = TCP_FLAG_SYN;
    syn_tx.window = tcp_rcv_window_locked(s);
    syn_tx.include_mss = true;

    spinlock_irq_restore(&s->lock, sirq);
    spinlock_irq_restore(&tcp_reg_lock, rirq);

    int tx_rc = tcp_tx_segment(&syn_tx);
    if (tx_rc < 0) {
        sirq = spinlock_irq_save(&s->lock);
        s->state = TCP_CLOSED;
        s->rto_deadline = 0ULL;
        spinlock_irq_restore(&s->lock, sirq);
        vfs_file_put(f);
        return tx_rc;
    }

    if (nonblock) {
        vfs_file_put(f);
        return -EINPROGRESS;
    }

    uint32_t fast_polls = 0U;
    for (;;) {
        net_poll();

        sirq = spinlock_irq_save(&s->lock);
        enum tcp_state st = s->state;
        int err = s->last_error;
        spinlock_irq_restore(&s->lock, sirq);

        if (st == TCP_ESTABLISHED || st == TCP_CLOSE_WAIT) {
            vfs_file_put(f);
            return 0;
        }
        if (st == TCP_CLOSED) {
            vfs_file_put(f);
            return (err != 0) ? -err : -ECONNREFUSED;
        }
        if (sched_has_pending_fatal_signal()) {
            vfs_file_put(f);
            return -EINTR;
        }

        if (fast_polls < 16U) {
            fast_polls++;
            sched_yield();
        } else {
            sched_sleep_ms(10ULL);
        }
    }
}

int tcp_socket_shutdown(struct vfs_fd_table *table, int fd, int how)
{
    if (how != EAGLEOS_SHUT_RD && how != EAGLEOS_SHUT_WR && how != EAGLEOS_SHUT_RDWR) {
        return -EINVAL;
    }

    struct vfs_file *f = NULL;
    struct tcp_socket *s = NULL;
    int rc = get_tcp_from_fd(table, fd, &f, &s);
    if (rc < 0) { return rc; }

    struct tcp_tx_desc fin_tx;
    memset(&fin_tx, 0, sizeof(fin_tx));

    uint64_t sirq = spinlock_irq_save(&s->lock);
    if (how == EAGLEOS_SHUT_RD || how == EAGLEOS_SHUT_RDWR) {
        s->shut_rd = true;
    }
    if (how == EAGLEOS_SHUT_WR || how == EAGLEOS_SHUT_RDWR) {
        s->shut_wr = true;
        if (!s->fin_sent && (s->state == TCP_ESTABLISHED || s->state == TCP_CLOSE_WAIT)) {
            s->fin_sent = true;
            s->fin_seq = s->snd_nxt;
            s->snd_nxt++;
            s->state = (s->state == TCP_ESTABLISHED) ? TCP_FIN_WAIT_1 : TCP_LAST_ACK;
            tcp_arm_rto_locked(s);

            fin_tx.valid = true;
            fin_tx.src_ip = s->local_ip;
            fin_tx.dst_ip = s->peer_ip;
            fin_tx.src_port = s->local_port;
            fin_tx.dst_port = s->peer_port;
            fin_tx.seq = s->fin_seq;
            fin_tx.ack = s->rcv_nxt;
            fin_tx.flags = (uint8_t)(TCP_FLAG_FIN | TCP_FLAG_ACK);
            fin_tx.window = tcp_rcv_window_locked(s);
        }
    }
    spinlock_irq_restore(&s->lock, sirq);

    if (fin_tx.valid) {
        (void)tcp_tx_segment(&fin_tx);
    }

    vfs_file_put(f);
    return 0;
}

int64_t tcp_socket_sendto(struct vfs_fd_table *table, int fd, const void *buf, size_t len,
                          uint32_t flags)
{
    struct vfs_file *f = NULL;
    struct tcp_socket *s = NULL;
    int rc = get_tcp_from_fd(table, fd, &f, &s);
    if (rc < 0) { return rc; }

    int64_t sent = tcp_send_internal(s, buf, len, flags);
    vfs_file_put(f);
    return sent;
}

int64_t tcp_socket_recvfrom(struct vfs_fd_table *table, int fd, void *buf, size_t len,
                            uint32_t flags)
{
    struct vfs_file *f = NULL;
    struct tcp_socket *s = NULL;
    int rc = get_tcp_from_fd(table, fd, &f, &s);
    if (rc < 0) { return rc; }

    int64_t got = tcp_recv_internal(s, buf, len, flags);
    vfs_file_put(f);
    return got;
}

int tcp_socket_getsockname(struct vfs_fd_table *table, int fd, struct eagleos_sockaddr_in *out)
{
    if (out == NULL) { return -EINVAL; }
    struct vfs_file *f = NULL;
    struct tcp_socket *s = NULL;
    int rc = get_tcp_from_fd(table, fd, &f, &s);
    if (rc < 0) { return rc; }

    memset(out, 0, sizeof(*out));
    out->sin_family = EAGLEOS_AF_INET;

    uint64_t sirq = spinlock_irq_save(&s->lock);
    out->sin_addr = net_htonl(s->local_ip);
    out->sin_port = net_htons(s->local_port);
    spinlock_irq_restore(&s->lock, sirq);

    vfs_file_put(f);
    return 0;
}

int tcp_socket_getpeername(struct vfs_fd_table *table, int fd, struct eagleos_sockaddr_in *out)
{
    if (out == NULL) { return -EINVAL; }
    struct vfs_file *f = NULL;
    struct tcp_socket *s = NULL;
    int rc = get_tcp_from_fd(table, fd, &f, &s);
    if (rc < 0) { return rc; }

    uint64_t sirq = spinlock_irq_save(&s->lock);
    if (s->peer_port == 0U || s->state == TCP_LISTEN || s->state == TCP_CLOSED) {
        spinlock_irq_restore(&s->lock, sirq);
        vfs_file_put(f);
        return -ENOTCONN;
    }
    memset(out, 0, sizeof(*out));
    out->sin_family = EAGLEOS_AF_INET;
    out->sin_addr = net_htonl(s->peer_ip);
    out->sin_port = net_htons(s->peer_port);
    spinlock_irq_restore(&s->lock, sirq);

    vfs_file_put(f);
    return 0;
}

int tcp_socket_setsockopt(struct vfs_fd_table *table, int fd, int level, int optname,
                          const void *optval, size_t optlen)
{
    if (optval == NULL) { return -EFAULT; }
    struct vfs_file *f = NULL;
    struct tcp_socket *s = NULL;
    int rc = get_tcp_from_fd(table, fd, &f, &s);
    if (rc < 0) { return rc; }

    uint64_t sirq = spinlock_irq_save(&s->lock);
    if (level == EAGLEOS_IPPROTO_TCP && optname == TCP_OPT_NODELAY) {
        if (optlen < sizeof(int)) { rc = -EINVAL; }
        else { s->tcp_nodelay = (*(const int *)optval != 0); rc = 0; }
    } else if (level == EAGLEOS_SOL_SOCKET) {
        switch (optname) {
            case EAGLEOS_SO_REUSEADDR:
                if (optlen < sizeof(int)) { rc = -EINVAL; break; }
                s->so_reuseaddr = (*(const int *)optval != 0);
                rc = 0;
                break;
            case EAGLEOS_SO_RCVTIMEO:
                if (optlen < sizeof(struct eagleos_timeval)) { rc = -EINVAL; break; }
                {
                    struct eagleos_timeval tv;
                    memcpy(&tv, optval, sizeof(tv));
                    if (tv.tv_sec < 0 || tv.tv_usec < 0) { rc = -EINVAL; break; }
                    uint64_t ms = (uint64_t)tv.tv_sec * 1000ULL + (uint64_t)tv.tv_usec / 1000ULL;
                    if (ms == 0ULL && tv.tv_usec > 0) { ms = 1ULL; }
                    if (ms > 60000ULL) { ms = 60000ULL; }
                    s->rcv_timeout_ms = (uint32_t)ms;
                    rc = 0;
                }
                break;
            case EAGLEOS_SO_SNDTIMEO:
                if (optlen < sizeof(struct eagleos_timeval)) { rc = -EINVAL; break; }
                {
                    struct eagleos_timeval tv;
                    memcpy(&tv, optval, sizeof(tv));
                    if (tv.tv_sec < 0 || tv.tv_usec < 0) { rc = -EINVAL; break; }
                    uint64_t ms = (uint64_t)tv.tv_sec * 1000ULL + (uint64_t)tv.tv_usec / 1000ULL;
                    if (ms > 60000ULL) { ms = 60000ULL; }
                    s->snd_timeout_ms = (uint32_t)ms;
                    rc = 0;
                }
                break;
            default:
                rc = -ENOPROTOOPT;
                break;
        }
    } else {
        rc = -ENOPROTOOPT;
    }
    spinlock_irq_restore(&s->lock, sirq);
    vfs_file_put(f);
    return rc;
}

int tcp_socket_getsockopt(struct vfs_fd_table *table, int fd, int level, int optname,
                          void *optval, size_t *optlen_inout)
{
    if (optval == NULL || optlen_inout == NULL) { return -EFAULT; }
    struct vfs_file *f = NULL;
    struct tcp_socket *s = NULL;
    int rc = get_tcp_from_fd(table, fd, &f, &s);
    if (rc < 0) { return rc; }

    uint64_t sirq = spinlock_irq_save(&s->lock);
    if (level == EAGLEOS_IPPROTO_TCP && optname == TCP_OPT_NODELAY) {
        if (*optlen_inout < sizeof(int)) { rc = -EINVAL; }
        else { *(int *)optval = s->tcp_nodelay ? 1 : 0; *optlen_inout = sizeof(int); rc = 0; }
    } else if (level == EAGLEOS_SOL_SOCKET) {
        switch (optname) {
            case EAGLEOS_SO_REUSEADDR:
                if (*optlen_inout < sizeof(int)) { rc = -EINVAL; break; }
                *(int *)optval = s->so_reuseaddr ? 1 : 0;
                *optlen_inout = sizeof(int);
                rc = 0;
                break;
            case EAGLEOS_SO_ERROR:
                if (*optlen_inout < sizeof(int)) { rc = -EINVAL; break; }
                *(int *)optval = s->last_error;
                s->last_error = 0;
                *optlen_inout = sizeof(int);
                rc = 0;
                break;
            case EAGLEOS_SO_RCVTIMEO:
                if (*optlen_inout < sizeof(struct eagleos_timeval)) { rc = -EINVAL; break; }
                {
                    struct eagleos_timeval tv;
                    tv.tv_sec = (int64_t)(s->rcv_timeout_ms / 1000U);
                    tv.tv_usec = (int64_t)((s->rcv_timeout_ms % 1000U) * 1000U);
                    memcpy(optval, &tv, sizeof(tv));
                    *optlen_inout = sizeof(tv);
                    rc = 0;
                }
                break;
            default:
                rc = -ENOPROTOOPT;
                break;
        }
    } else {
        rc = -ENOPROTOOPT;
    }
    spinlock_irq_restore(&s->lock, sirq);
    vfs_file_put(f);
    return rc;
}
