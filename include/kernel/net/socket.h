#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "cpu/syscall.h"
#include "fs/vfs.h"
#include "sched/spinlock.h"

#define AF_INET         2
#define AF_INET6        10
#define SOCK_STREAM     1
#define SOCK_DGRAM      2
#define SOCK_RAW        3

#define SOCK_NONBLOCK   00004000 /* 0x800 */
#define SOCK_CLOEXEC    02000000 /* 0x80000 */

#define MSG_DONTWAIT    0x40

typedef struct {
    uint16_t sin_family;   /* AF_INET (2) */
    uint16_t sin_port;     /* Port in network byte order */
    uint32_t sin_addr;     /* IPv4 address in network byte order */
    uint8_t  sin_zero[8];
} __attribute__((packed)) sockaddr_in_t;

typedef struct __attribute__((packed)) {
    uint16_t sin6_family;   /* AF_INET6 (10) */
    uint16_t sin6_port;     /* Port in network byte order */
    uint32_t sin6_flowinfo;
    uint8_t  sin6_addr[16]; /* ::ffff:a.b.c.d has [10..11]=0xff, [12..15]=IPv4 */
    uint32_t sin6_scope_id;
} sockaddr_in6_t;

struct k_msghdr {
    void           *msg_name;
    uint32_t        msg_namelen;
    uint32_t        _pad0;
    iovec_t *msg_iov;
    size_t          msg_iovlen;
    void           *msg_control;
    size_t          msg_controllen;
    int             msg_flags;
    int             _pad1;
};

typedef struct {
    uint16_t src_port;
    uint16_t dst_port;
    uint16_t length;
    uint16_t checksum;
} __attribute__((packed)) udp_hdr_t;

#define SOCK_RX_QUEUE_LEN 16
#define SOCK_MAX_PKT_SIZE 1472

typedef struct {
    uint32_t src_ip;
    uint16_t src_port;
    uint16_t len;
    uint8_t  data[SOCK_MAX_PKT_SIZE];
} sock_pkt_t;

struct tcp_pcb;

typedef struct socket {
    int        domain;
    int        type;
    int        protocol;
    bool       nonblock;

    uint32_t   local_ip;
    uint16_t   local_port;   /* Network byte order */
    uint32_t   remote_ip;
    uint16_t   remote_port;  /* Network byte order */
    bool       connected;

    /* Ring buffer for incoming datagrams / raw packets */
    spinlock_t lock;
    sock_pkt_t rx_queue[SOCK_RX_QUEUE_LEN];
    size_t     rx_head;
    size_t     rx_tail;
    size_t     rx_count;

    struct tcp_pcb *tcp;
} socket_t;

void    socket_init(void);
void    net_handle_udp(uint32_t src_ip, const uint8_t *payload, size_t len);
void    net_handle_raw_icmp(uint32_t src_ip, const uint8_t *payload, size_t len);

int64_t sys_socket(int domain, int type, int protocol);
int64_t sys_connect(int fd, const void *addr, uint32_t addrlen);
int64_t sys_bind(int fd, const void *addr, uint32_t addrlen);
int64_t sys_sendto(int fd, const void *buf, size_t len, int flags, const void *dest_addr, uint32_t addrlen);
int64_t sys_recvfrom(int fd, void *buf, size_t len, int flags, void *src_addr, uint32_t *addrlen);
int64_t sys_setsockopt(int fd, int level, int optname, const void *optval, uint32_t optlen);
int64_t sys_getsockname(int fd, void *addr, uint32_t *addrlen);
int64_t sys_getpeername(int fd, void *addr, uint32_t *addrlen);
int64_t sys_sendmsg(int fd, const void *msg_user, int flags);
int64_t sys_recvmsg(int fd, void *msg_user, int flags);
int64_t sys_listen(int fd, int backlog);
int64_t sys_accept(int fd, void *addr, uint32_t *addrlen);
int64_t sys_accept4(int fd, void *addr, uint32_t *addrlen, int flags);
int64_t sys_shutdown(int fd, int how);
int64_t sys_socketpair(int domain, int type, int protocol, int *sv);