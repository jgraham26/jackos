#include "net/net.h"
#include "drivers/net/e1000.h"
#include "drivers/klog.h"
#include "net/socket.h"
#include "net/tcp.h"
#include "stdbool.h"
#include <string.h>

uint32_t g_local_ip          = 0;
static uint32_t g_netmask    = 0;
static uint32_t g_gateway_ip = 0;
static uint8_t  g_local_mac[6];

#define ARP_CACHE_SIZE 16
typedef struct {
    uint32_t ip;
    uint8_t  mac[6];
    bool     valid;
} arp_entry_t;

static arp_entry_t g_arp_cache[ARP_CACHE_SIZE];
static uint16_t g_ip_id = 1;

static struct {
    bool     pending;
    uint32_t next_hop;
    uint32_t dst_ip;
    uint8_t  protocol;
    uint8_t  payload[1480];
    size_t   payload_len;
} g_arp_pending = {0};

#define ARP_PENDING_MAX 8

typedef struct {
    bool     used;
    uint32_t next_hop;
    uint32_t dst_ip;
    uint8_t  protocol;
    uint8_t  payload[1480];
    size_t   payload_len;
} arp_pending_entry_t;

static arp_pending_entry_t g_arp_pending_queue[ARP_PENDING_MAX] = {0};

static uint16_t net_checksum(const void *data, size_t len) {
    const uint16_t *ptr = (const uint16_t *)data;
    uint32_t sum = 0;

    while (len > 1) {
        sum += *ptr++;
        len -= 2;
    }
    if (len == 1) {
        sum += *(const uint8_t *)ptr;
    }
    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    return (uint16_t)(~sum);
}

static void arp_cache_update(uint32_t ip, const uint8_t mac[6]) {
    for (int i = 0; i < ARP_CACHE_SIZE; i++) {
        if (g_arp_cache[i].valid && g_arp_cache[i].ip == ip) {
            memcpy(g_arp_cache[i].mac, mac, 6);
            return;
        }
    }
    for (int i = 0; i < ARP_CACHE_SIZE; i++) {
        if (!g_arp_cache[i].valid) {
            g_arp_cache[i].ip = ip;
            memcpy(g_arp_cache[i].mac, mac, 6);
            g_arp_cache[i].valid = true;
            return;
        }
    }
    /* Evict slot 0 if full */
    g_arp_cache[0].ip = ip;
    memcpy(g_arp_cache[0].mac, mac, 6);
    g_arp_cache[0].valid = true;
}

static bool arp_cache_lookup(uint32_t ip, uint8_t out_mac[6]) {
    for (int i = 0; i < ARP_CACHE_SIZE; i++) {
        if (g_arp_cache[i].valid && g_arp_cache[i].ip == ip) {
            memcpy(out_mac, g_arp_cache[i].mac, 6);
            return true;
        }
    }
    return false;
}

static int net_send_eth(const uint8_t dst_mac[6], uint16_t ethertype, const void *payload, size_t payload_len) {
    if (sizeof(eth_hdr_t) + payload_len > 1514) return -1;

    uint8_t frame[1514];
    eth_hdr_t *eth = (eth_hdr_t *)frame;
    memcpy(eth->dst_mac, dst_mac, 6);
    memcpy(eth->src_mac, g_local_mac, 6);
    eth->ethertype = htons(ethertype);

    memcpy(frame + sizeof(eth_hdr_t), payload, payload_len);
    return e1000_send_packet(frame, sizeof(eth_hdr_t) + payload_len);
}

void net_send_arp_request(uint32_t target_ip) {
    uint8_t bcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    arp_pkt_t arp = {
        .htype = htons(1),
        .ptype = htons(ETH_TYPE_IPV4),
        .hlen  = 6,
        .plen  = 4,
        .oper  = htons(ARP_OP_REQUEST),
        .spa   = g_local_ip,
        .tpa   = target_ip
    };
    memcpy(arp.sha, g_local_mac, 6);
    memset(arp.tha, 0, 6);

    net_send_eth(bcast, ETH_TYPE_ARP, &arp, sizeof(arp));
}

static void net_handle_arp(const uint8_t *payload, size_t len) {
    if (len < sizeof(arp_pkt_t)) return;
    const arp_pkt_t *arp = (const arp_pkt_t *)payload;

    if (ntohs(arp->htype) != 1 || ntohs(arp->ptype) != ETH_TYPE_IPV4) return;

    /* Learn sender MAC/IP mapping from any ARP traffic */
    arp_cache_update(arp->spa, arp->sha);

    for (int i = 0; i < ARP_PENDING_MAX; i++) {
        if (g_arp_pending_queue[i].used && g_arp_pending_queue[i].next_hop == arp->spa) {
            g_arp_pending_queue[i].used = false;
            net_send_ipv4(g_arp_pending_queue[i].dst_ip, g_arp_pending_queue[i].protocol,
                          g_arp_pending_queue[i].payload, g_arp_pending_queue[i].payload_len);
        }
    }

    if (g_arp_pending.pending && g_arp_pending.next_hop == arp->spa) {
        g_arp_pending.pending = false;
        net_send_ipv4(g_arp_pending.dst_ip, g_arp_pending.protocol,
                      g_arp_pending.payload, g_arp_pending.payload_len);
    }

    uint16_t op = ntohs(arp->oper);
    if (op == ARP_OP_REQUEST && arp->tpa == g_local_ip) {
        arp_pkt_t reply = {
            .htype = htons(1),
            .ptype = htons(ETH_TYPE_IPV4),
            .hlen  = 6,
            .plen  = 4,
            .oper  = htons(ARP_OP_REPLY),
            .spa   = g_local_ip,
            .tpa   = arp->spa
        };
        memcpy(reply.sha, g_local_mac, 6);
        memcpy(reply.tha, arp->sha, 6);
        net_send_eth(arp->sha, ETH_TYPE_ARP, &reply, sizeof(reply));
    } else if (op == ARP_OP_REPLY) {
        uint32_t ip = ntohl(arp->spa);
        klog_printf("[NET] ARP reply: %u.%u.%u.%u -> %02x:%02x:%02x:%02x:%02x:%02x\n",
                    (ip >> 24) & 0xFF, (ip >> 16) & 0xFF, (ip >> 8) & 0xFF, ip & 0xFF,
                    arp->sha[0], arp->sha[1], arp->sha[2],
                    arp->sha[3], arp->sha[4], arp->sha[5]);
    }
}

int net_send_ipv4(uint32_t dst_ip, uint8_t protocol, const void *payload, size_t payload_len) {
    if (sizeof(ipv4_hdr_t) + payload_len > 1500) return -1;

    /* Determine next-hop IP (direct if on local subnet, otherwise gateway) */
    uint32_t next_hop = ((dst_ip & g_netmask) == (g_local_ip & g_netmask)) ? dst_ip : g_gateway_ip;

    uint8_t dst_mac[6];
    if (!arp_cache_lookup(next_hop, dst_mac)) {
        if (payload_len > sizeof(g_arp_pending_queue[0].payload)) {
            return -1;
        }

        int free_slot = -1;
        bool already_waiting = false;
        for (int i = 0; i < ARP_PENDING_MAX; i++) {
            if (g_arp_pending_queue[i].used && g_arp_pending_queue[i].next_hop == next_hop) {
                already_waiting = true;
            }
            if (!g_arp_pending_queue[i].used && free_slot == -1) {
                free_slot = i;
            }
        }

        if (free_slot == -1) {
            free_slot = 0;
        }

        arp_pending_entry_t *slot = &g_arp_pending_queue[free_slot];
        slot->used        = true;
        slot->next_hop    = next_hop;
        slot->dst_ip      = dst_ip;
        slot->protocol    = protocol;
        slot->payload_len = payload_len;
        memcpy(slot->payload, payload, payload_len);

        if (!already_waiting) {
            net_send_arp_request(next_hop);
        }
        return 0;
    }

    uint8_t pkt[1500];
    ipv4_hdr_t *ip = (ipv4_hdr_t *)pkt;
    ip->ver_ihl   = 0x45;
    ip->tos       = 0;
    ip->total_len = htons((uint16_t)(sizeof(ipv4_hdr_t) + payload_len));
    ip->id        = htons(g_ip_id++);
    ip->frag_off  = 0;
    ip->ttl       = 64;
    ip->protocol  = protocol;
    ip->checksum  = 0;
    ip->src_ip    = g_local_ip;
    ip->dst_ip    = dst_ip;
    ip->checksum  = net_checksum(ip, sizeof(ipv4_hdr_t));

    memcpy(pkt + sizeof(ipv4_hdr_t), payload, payload_len);
    return net_send_eth(dst_mac, ETH_TYPE_IPV4, pkt, sizeof(ipv4_hdr_t) + payload_len);
}

static void net_handle_icmp(uint32_t src_ip, const uint8_t *payload, size_t len) {
    if (len < sizeof(icmp_hdr_t)) return;
    const icmp_hdr_t *icmp = (const icmp_hdr_t *)payload;

    if (icmp->type == ICMP_ECHO_REQUEST && icmp->code == 0) {
        uint8_t reply_buf[1480];
        if (len > sizeof(reply_buf)) return;

        memcpy(reply_buf, payload, len);
        icmp_hdr_t *rep = (icmp_hdr_t *)reply_buf;
        rep->type     = ICMP_ECHO_REPLY;
        rep->code     = 0;
        rep->checksum = 0;
        rep->checksum = net_checksum(reply_buf, len);

        net_send_ipv4(src_ip, IP_PROTO_ICMP, reply_buf, len);
    } else if (icmp->type == ICMP_ECHO_REPLY) {
        uint32_t host_ip = ntohl(src_ip);
        net_handle_raw_icmp(src_ip, payload, len);
        klog_printf("[NET] ICMP Echo Reply from %u.%u.%u.%u seq=%u\n",
                    (host_ip >> 24) & 0xFF, (host_ip >> 16) & 0xFF,
                    (host_ip >> 8) & 0xFF, host_ip & 0xFF,
                    ntohs(icmp->seq));
    }
}

static void net_handle_ipv4(const uint8_t *payload, size_t len) {
    if (len < sizeof(ipv4_hdr_t)) return;
    const ipv4_hdr_t *ip = (const ipv4_hdr_t *)payload;

    uint8_t version = ip->ver_ihl >> 4;
    uint8_t ihl     = (ip->ver_ihl & 0x0F) * 4;
    if (version != 4 || ihl < 20 || len < ihl) return;

    uint16_t total_len = ntohs(ip->total_len);
    if (total_len > len || total_len < ihl) return;

    /* Ignore packets not addressed to us (or broadcast) */
    if (ip->dst_ip != g_local_ip && ip->dst_ip != 0xFFFFFFFFU) return;

    const uint8_t *l4_data = payload + ihl;
    size_t l4_len = total_len - ihl;

    switch (ip->protocol) {
        case IP_PROTO_ICMP:
            net_handle_icmp(ip->src_ip, l4_data, l4_len);
            break;
        case IP_PROTO_UDP:
            /* FIX: Pass L4 UDP payload & length, not the outer IPv4 header */
            net_handle_udp(ip->src_ip, l4_data, l4_len);
            break;
        case IP_PROTO_TCP:
            net_handle_tcp(ip->src_ip, ip->dst_ip, l4_data, l4_len);
            break;
        default:
            break;
    }
}

void net_rx_frame(const uint8_t *frame, size_t len) {
    if (!frame || len < sizeof(eth_hdr_t)) return;

    const eth_hdr_t *eth = (const eth_hdr_t *)frame;
    uint16_t ethertype   = ntohs(eth->ethertype);
    const uint8_t *payload = frame + sizeof(eth_hdr_t);
    size_t payload_len     = len - sizeof(eth_hdr_t);

    switch (ethertype) {
        case ETH_TYPE_ARP:
            net_handle_arp(payload, payload_len);
            break;
        case ETH_TYPE_IPV4:
            net_handle_ipv4(payload, payload_len);
            break;
        default:
            break;
    }
}

void net_send_ping(uint32_t dst_ip, uint16_t seq) {
    uint8_t pkt[sizeof(icmp_hdr_t) + 32];
    icmp_hdr_t *icmp = (icmp_hdr_t *)pkt;
    icmp->type     = ICMP_ECHO_REQUEST;
    icmp->code     = 0;
    icmp->checksum = 0;
    icmp->id       = htons(0x1337);
    icmp->seq      = htons(seq);

    for (int i = 0; i < 32; i++) {
        pkt[sizeof(icmp_hdr_t) + i] = (uint8_t)('A' + (i % 26));
    }
    icmp->checksum = net_checksum(pkt, sizeof(pkt));

    net_send_ipv4(dst_ip, IP_PROTO_ICMP, pkt, sizeof(pkt));
}

void net_init(void) {
    memset(g_arp_cache, 0, sizeof(g_arp_cache));
    e1000_get_mac(g_local_mac);

    g_local_ip   = ip4_make(10, 0, 2, 15);
    g_netmask    = ip4_make(255, 255, 255, 0);
    g_gateway_ip = ip4_make(10, 0, 2, 2);

    /* Prime ARP table with QEMU's gateway and DNS server right at boot */
    net_send_arp_request(g_gateway_ip);
    net_send_arp_request(ip4_make(10, 0, 2, 3));
}