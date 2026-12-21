#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "net/socket.h"

#define IP_PROTO_TCP 6

#define TCP_FIN  0x01
#define TCP_SYN  0x02
#define TCP_RST  0x04
#define TCP_PSH  0x08
#define TCP_ACK  0x10
#define TCP_URG  0x20

typedef enum {
    TCP_CLOSED = 0,
    TCP_SYN_SENT,
    TCP_ESTABLISHED,
    TCP_FIN_WAIT_1,
    TCP_FIN_WAIT_2,
    TCP_CLOSE_WAIT,
    TCP_LAST_ACK,
    TCP_TIME_WAIT
} tcp_state_t;

typedef struct {
    uint16_t src_port;
    uint16_t dst_port;
    uint32_t seq_num;
    uint32_t ack_num;
    uint8_t  data_offset; /* Upper 4 bits = header length in 32-bit words */
    uint8_t  flags;
    uint16_t window;
    uint16_t checksum;
    uint16_t urgent_ptr;
} __attribute__((packed)) tcp_hdr_t;

/* Must be powers of 2 for bitmask wrapping */
#define TCP_RX_BUF_SIZE 65536
#define TCP_TX_BUF_SIZE 65536

typedef struct tcp_pcb {
    tcp_state_t state;
    uint32_t    snd_una;      /* Oldest unacknowledged sequence number */
    uint32_t    snd_nxt;      /* Next sequence number to send */
    uint32_t    rcv_nxt;      /* Next expected incoming sequence number */
    uint16_t    snd_wnd;      /* Remote window size */

    /* Stream RX ring buffer */
    uint8_t     rx_buf[TCP_RX_BUF_SIZE];
    size_t      rx_head;
    size_t      rx_tail;
    size_t      rx_count;

    /* Stream TX ring buffer (unacknowledged bytes in flight) */
    uint8_t     tx_buf[TCP_TX_BUF_SIZE];
    size_t      tx_head;
    size_t      tx_tail;
    size_t      tx_count;

    bool        peer_closed;  /* Received FIN from peer */
    bool        reset;        /* Received RST from peer */

    /* Retransmit tracking for unacked SYN / data / FIN */
    uint64_t    retransmit_deadline_ns;
    uint8_t     retransmit_buf[1460];
    size_t      retransmit_len;
    uint8_t     retransmit_flags;
    uint32_t    retransmit_seq;
    int         retransmit_retries;
} tcp_pcb_t;

void    net_handle_tcp(uint32_t src_ip, uint32_t dst_ip, const uint8_t *payload, size_t len);
void    tcp_timer_tick(void);

int64_t tcp_connect(socket_t *sock, uint32_t dst_ip, uint16_t dst_port);
int64_t tcp_send(socket_t *sock, const void *buf, size_t len);
int64_t tcp_recv(socket_t *sock, void *buf, size_t len, bool nonblock);
void    tcp_close(socket_t *sock);