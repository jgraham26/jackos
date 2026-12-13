#include "net/tcp.h"
#include "net/net.h"
#include "mem/kheap.h"
#include "cpu/tsc.h"
#include "sched/sched.h"
#include "sched/process.h"
#include <string.h>
#include <errno.h>

extern socket_t *g_sockets[];
extern spinlock_t g_sock_table_lock;
extern uint32_t g_local_ip; /* Your kernel's IPv4 address in network byte order (10.0.2.15) */

static uint16_t tcp_checksum(uint32_t src_ip, uint32_t dst_ip, const uint8_t *tcp_seg, size_t tcp_len) {
    uint32_t sum = 0;

    sum += (src_ip >> 16) & 0xFFFF;
    sum += src_ip & 0xFFFF;
    sum += (dst_ip >> 16) & 0xFFFF;
    sum += dst_ip & 0xFFFF;
    sum += htons(IP_PROTO_TCP);
    sum += htons((uint16_t)tcp_len);

    const uint16_t *ptr = (const uint16_t *)tcp_seg;
    size_t remaining = tcp_len;
    while (remaining > 1) {
        sum += *ptr++;
        remaining -= 2;
    }
    if (remaining == 1) {
        sum += *(const uint8_t *)ptr;
    }

    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    return (uint16_t)~sum;
}

static int tcp_send_segment(socket_t *sock, uint32_t seq, uint32_t ack, uint8_t flags,
                            const void *data, size_t data_len) {
    if (sizeof(tcp_hdr_t) + data_len > 1480) return -EMSGSIZE;

    uint8_t pkt[1480];
    tcp_hdr_t *hdr = (tcp_hdr_t *)pkt;
    memset(hdr, 0, sizeof(tcp_hdr_t));

    tcp_pcb_t *pcb = sock->tcp;
    size_t free_wnd = TCP_RX_BUF_SIZE - pcb->rx_count;
    if (free_wnd > 65535) free_wnd = 65535;

    hdr->src_port    = sock->local_port;
    hdr->dst_port    = sock->remote_port;
    hdr->seq_num     = htonl(seq);
    hdr->ack_num     = htonl(ack);
    hdr->data_offset = (sizeof(tcp_hdr_t) / 4) << 4;
    hdr->flags       = flags;
    hdr->window      = htons((uint16_t)free_wnd);
    hdr->checksum    = 0;

    if (data && data_len > 0) {
        memcpy(pkt + sizeof(tcp_hdr_t), data, data_len);
    }

    size_t total_len = sizeof(tcp_hdr_t) + data_len;
    hdr->checksum = tcp_checksum(g_local_ip, sock->remote_ip, pkt, total_len);

    return net_send_ipv4(sock->remote_ip, IP_PROTO_TCP, pkt, total_len);
}

static void tcp_arm_retransmit(tcp_pcb_t *pcb, uint32_t seq, uint8_t flags, const void *data, size_t len) {
    pcb->retransmit_seq     = seq;
    pcb->retransmit_flags   = flags;
    pcb->retransmit_len     = (len <= sizeof(pcb->retransmit_buf)) ? len : sizeof(pcb->retransmit_buf);
    if (data && pcb->retransmit_len > 0) {
        memcpy(pcb->retransmit_buf, data, pcb->retransmit_len);
    }
    pcb->retransmit_deadline_ns = tsc_get_monotonic_ns() + 500000000ULL; /* 500 ms */
}

void net_handle_tcp(uint32_t src_ip, uint32_t dst_ip, const uint8_t *payload, size_t len) {
    (void)dst_ip;
    if (len < sizeof(tcp_hdr_t)) return;

    const tcp_hdr_t *hdr = (const tcp_hdr_t *)payload;
    size_t hdr_len = ((hdr->data_offset >> 4) & 0x0F) * 4;
    if (hdr_len < sizeof(tcp_hdr_t) || hdr_len > len) return;

    const uint8_t *data = payload + hdr_len;
    size_t data_len = len - hdr_len;
    uint32_t seg_seq = ntohl(hdr->seq_num);
    uint32_t seg_ack = ntohl(hdr->ack_num);

    uint64_t irq_flags = spinlock_irqsave(&g_sock_table_lock);
    socket_t *sock = NULL;
    for (int i = 0; i < 64; i++) {
        socket_t *s = g_sockets[i];
        if (s && s->type == SOCK_STREAM && s->tcp &&
            s->local_port == hdr->dst_port &&
            s->remote_ip == src_ip &&
            s->remote_port == hdr->src_port) {
            sock = s;
            break;
        }
    }
    if (!sock) {
        spinlock_irqrestore(&g_sock_table_lock, irq_flags);
        return;
    }

    uint64_t sock_flags = spinlock_irqsave(&sock->lock);
    spinlock_irqrestore(&g_sock_table_lock, irq_flags);

    tcp_pcb_t *pcb = sock->tcp;
    pcb->snd_wnd = ntohs(hdr->window);

    if (hdr->flags & TCP_RST) {
        pcb->reset = true;
        pcb->state = TCP_CLOSED;
        pcb->retransmit_deadline_ns = 0;
        spinlock_irqrestore(&sock->lock, sock_flags);
        return;
    }

    /* Update ACK tracking */
    if ((hdr->flags & TCP_ACK) && seg_ack > pcb->snd_una && seg_ack <= pcb->snd_nxt) {
        pcb->snd_una = seg_ack;
        if (pcb->snd_una == pcb->snd_nxt) {
            pcb->retransmit_deadline_ns = 0;
            pcb->retransmit_retries = 0;
        }
    }

    if (pcb->state == TCP_SYN_SENT) {
        if ((hdr->flags & (TCP_SYN | TCP_ACK)) == (TCP_SYN | TCP_ACK) && seg_ack == pcb->snd_nxt) {
            pcb->rcv_nxt = seg_seq + 1;
            pcb->state   = TCP_ESTABLISHED;
            pcb->retransmit_deadline_ns = 0;
            tcp_send_segment(sock, pcb->snd_nxt, pcb->rcv_nxt, TCP_ACK, NULL, 0);
        }
        spinlock_irqrestore(&sock->lock, sock_flags);
        return;
    }

    /* Handle incoming payload bytes in order */
    bool need_ack = false;
    if (data_len > 0 && seg_seq == pcb->rcv_nxt) {
        size_t space = TCP_RX_BUF_SIZE - pcb->rx_count;
        size_t to_copy = (data_len < space) ? data_len : space;
        for (size_t i = 0; i < to_copy; i++) {
            pcb->rx_buf[pcb->rx_tail] = data[i];
            pcb->rx_tail = (pcb->rx_tail + 1) % TCP_RX_BUF_SIZE;
        }
        pcb->rx_count += to_copy;
        pcb->rcv_nxt  += (uint32_t)to_copy;
        need_ack = true;
    } else if (data_len > 0) {
        /* Duplicate or out-of-order segment: re-ACK expected rcv_nxt */
        need_ack = true;
    }

    /* Handle peer FIN */
    if ((hdr->flags & TCP_FIN) && seg_seq + data_len == pcb->rcv_nxt) {
        pcb->rcv_nxt++;
        pcb->peer_closed = true;
        need_ack = true;

        if (pcb->state == TCP_ESTABLISHED) {
            pcb->state = TCP_CLOSE_WAIT;
        } else if (pcb->state == TCP_FIN_WAIT_1) {
            pcb->state = (pcb->snd_una == pcb->snd_nxt) ? TCP_TIME_WAIT : TCP_CLOSED;
        } else if (pcb->state == TCP_FIN_WAIT_2) {
            pcb->state = TCP_TIME_WAIT;
        }
    }

    if (need_ack) {
        tcp_send_segment(sock, pcb->snd_nxt, pcb->rcv_nxt, TCP_ACK, NULL, 0);
    }

    spinlock_irqrestore(&sock->lock, sock_flags);
}

/* Call from sched_schedule() timer tick to retransmit unacknowledged segments */
void tcp_timer_tick(void) {
    uint64_t now = tsc_get_monotonic_ns();
    for (int i = 0; i < 64; i++) {
        socket_t *s = g_sockets[i];
        if (!s || s->type != SOCK_STREAM || !s->tcp) continue;

        tcp_pcb_t *pcb = s->tcp;
        if (pcb->retransmit_deadline_ns != 0 && now >= pcb->retransmit_deadline_ns) {
            if (++pcb->retransmit_retries > 8) {
                pcb->state = TCP_CLOSED;
                pcb->reset = true;
                pcb->retransmit_deadline_ns = 0;
                continue;
            }
            tcp_send_segment(s, pcb->retransmit_seq, pcb->rcv_nxt,
                             pcb->retransmit_flags, pcb->retransmit_buf, pcb->retransmit_len);
            pcb->retransmit_deadline_ns = now + (500000000ULL << (pcb->retransmit_retries > 3 ? 3 : pcb->retransmit_retries));
        }
    }
}

int64_t tcp_connect(socket_t *sock, uint32_t dst_ip, uint16_t dst_port) {
    if (!sock->tcp) {
        sock->tcp = (tcp_pcb_t *)kmalloc(sizeof(tcp_pcb_t));
        if (!sock->tcp) return -ENOMEM;
        memset(sock->tcp, 0, sizeof(tcp_pcb_t));
    }

    tcp_pcb_t *pcb = sock->tcp;
    if (pcb->state == TCP_ESTABLISHED) return -EISCONN;

    uint32_t isn = (uint32_t)(tsc_get_monotonic_ns() ^ 0x5A3C9617ULL);
    pcb->snd_una = isn;
    pcb->snd_nxt = isn + 1;
    pcb->rcv_nxt = 0;
    pcb->state   = TCP_SYN_SENT;

    sock->remote_ip   = dst_ip;
    sock->remote_port = dst_port;
    sock->connected   = true;

    tcp_send_segment(sock, isn, 0, TCP_SYN, NULL, 0);
    tcp_arm_retransmit(pcb, isn, TCP_SYN, NULL, 0);

    if (sock->nonblock) return -EINPROGRESS;

    while (pcb->state == TCP_SYN_SENT) {
        if (pcb->reset) return -ECONNREFUSED;
        if (g_current_thread && g_current_thread->process) {
            process_t *p = g_current_thread->process;
            if (p->sig_pending & ~p->sig_blocked) return -EINTR;
        }
        __asm__ volatile("sti");
        sched_yield();
    }

    return (pcb->state == TCP_ESTABLISHED) ? 0 : -ECONNREFUSED;
}

int64_t tcp_send(socket_t *sock, const void *buf, size_t len) {
    tcp_pcb_t *pcb = sock->tcp;
    if (!pcb || pcb->state != TCP_ESTABLISHED) return -ENOTCONN;
    if (pcb->reset) return -ECONNRESET;
    if (len == 0) return 0;

    const uint8_t *src = (const uint8_t *)buf;
    size_t total_sent = 0;

    while (total_sent < len) {
        size_t chunk = len - total_sent;
        if (chunk > 1400) chunk = 1400; /* Stay well under 1500 MTU */

        uint64_t flags = spinlock_irqsave(&sock->lock);
        uint32_t seq = pcb->snd_nxt;
        pcb->snd_nxt += (uint32_t)chunk;
        tcp_send_segment(sock, seq, pcb->rcv_nxt, TCP_ACK | TCP_PSH, src + total_sent, chunk);
        tcp_arm_retransmit(pcb, seq, TCP_ACK | TCP_PSH, src + total_sent, chunk);
        spinlock_irqrestore(&sock->lock, flags);

        /* Wait for peer ACK before sending next chunk to keep flow control simple */
        while (pcb->snd_una < pcb->snd_nxt && !pcb->reset) {
            if (g_current_thread && g_current_thread->process) {
                process_t *p = g_current_thread->process;
                if (p->sig_pending & ~p->sig_blocked) return total_sent ? (int64_t)total_sent : -EINTR;
            }
            __asm__ volatile("sti");
            sched_yield();
        }
        if (pcb->reset) return -ECONNRESET;
        total_sent += chunk;
    }

    return (int64_t)total_sent;
}

int64_t tcp_recv(socket_t *sock, void *buf, size_t len, bool nonblock) {
    tcp_pcb_t *pcb = sock->tcp;
    if (!pcb) return -ENOTCONN;
    if (len == 0) return 0;

    for (;;) {
        uint64_t flags = spinlock_irqsave(&sock->lock);
        if (pcb->rx_count > 0) {
            size_t to_copy = (len < pcb->rx_count) ? len : pcb->rx_count;
            uint8_t *dst = (uint8_t *)buf;
            for (size_t i = 0; i < to_copy; i++) {
                dst[i] = pcb->rx_buf[pcb->rx_head];
                pcb->rx_head = (pcb->rx_head + 1) % TCP_RX_BUF_SIZE;
            }
            pcb->rx_count -= to_copy;
            spinlock_irqrestore(&sock->lock, flags);
            return (int64_t)to_copy;
        }

        if (pcb->peer_closed) {
            spinlock_irqrestore(&sock->lock, flags);
            return 0; /* EOF */
        }
        if (pcb->reset) {
            spinlock_irqrestore(&sock->lock, flags);
            return -ECONNRESET;
        }
        spinlock_irqrestore(&sock->lock, flags);

        if (nonblock) return -EAGAIN;

        if (g_current_thread && g_current_thread->process) {
            process_t *p = g_current_thread->process;
            if (p->sig_pending & ~p->sig_blocked) return -EINTR;
        }
        __asm__ volatile("sti");
        sched_yield();
    }
}

void tcp_close(socket_t *sock) {
    tcp_pcb_t *pcb = sock->tcp;
    if (!pcb) return;

    uint64_t flags = spinlock_irqsave(&sock->lock);
    if (pcb->state == TCP_ESTABLISHED || pcb->state == TCP_CLOSE_WAIT) {
        uint32_t seq = pcb->snd_nxt++;
        pcb->state = (pcb->state == TCP_ESTABLISHED) ? TCP_FIN_WAIT_1 : TCP_LAST_ACK;
        tcp_send_segment(sock, seq, pcb->rcv_nxt, TCP_FIN | TCP_ACK, NULL, 0);
    }
    spinlock_irqrestore(&sock->lock, flags);

    kfree(pcb);
    sock->tcp = NULL;
}