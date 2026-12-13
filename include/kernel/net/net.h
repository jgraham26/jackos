#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define ETH_TYPE_IPV4   0x0800
#define ETH_TYPE_ARP    0x0806

#define IP_PROTO_ICMP   1
#define IP_PROTO_TCP    6
#define IP_PROTO_UDP    17

#define ARP_OP_REQUEST  1
#define ARP_OP_REPLY    2

#define ICMP_ECHO_REPLY   0
#define ICMP_ECHO_REQUEST 8

typedef struct {
    uint8_t  dst_mac[6];
    uint8_t  src_mac[6];
    uint16_t ethertype;
} __attribute__((packed)) eth_hdr_t;

typedef struct {
    uint16_t htype;      /* Hardware type: 1 = Ethernet */
    uint16_t ptype;      /* Protocol type: 0x0800 = IPv4 */
    uint8_t  hlen;       /* Hardware addr len: 6 */
    uint8_t  plen;       /* Protocol addr len: 4 */
    uint16_t oper;       /* 1 = Request, 2 = Reply */
    uint8_t  sha[6];     /* Sender MAC */
    uint32_t spa;        /* Sender IPv4 (network byte order) */
    uint8_t  tha[6];     /* Target MAC */
    uint32_t tpa;        /* Target IPv4 (network byte order) */
} __attribute__((packed)) arp_pkt_t;

typedef struct {
    uint8_t  ver_ihl;    /* Version (4) + IHL (5) = 0x45 */
    uint8_t  tos;
    uint16_t total_len;
    uint16_t id;
    uint16_t frag_off;
    uint8_t  ttl;
    uint8_t  protocol;
    uint16_t checksum;
    uint32_t src_ip;
    uint32_t dst_ip;
} __attribute__((packed)) ipv4_hdr_t;

typedef struct {
    uint8_t  type;
    uint8_t  code;
    uint16_t checksum;
    uint16_t id;
    uint16_t seq;
} __attribute__((packed)) icmp_hdr_t;

void net_init(void);
void net_rx_frame(const uint8_t *frame, size_t len);
int  net_send_ipv4(uint32_t dst_ip, uint8_t protocol, const void *payload, size_t payload_len);
void net_send_arp_request(uint32_t target_ip);
void net_send_ping(uint32_t dst_ip, uint16_t seq);

static inline uint16_t htons(uint16_t v) { return __builtin_bswap16(v); }
static inline uint16_t ntohs(uint16_t v) { return __builtin_bswap16(v); }
static inline uint32_t htonl(uint32_t v) { return __builtin_bswap32(v); }
static inline uint32_t ntohl(uint32_t v) { return __builtin_bswap32(v); }

static inline uint32_t ip4_make(uint8_t a, uint8_t b, uint8_t c, uint8_t d) {
    return htonl(((uint32_t)a << 24) | ((uint32_t)b << 16) | ((uint32_t)c << 8) | d);
}

extern uint32_t g_local_ip;