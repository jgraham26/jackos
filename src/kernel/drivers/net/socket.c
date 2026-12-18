#include "net/socket.h"
#include "cpu/idt.h"
#include "fs/vfs.h"
#include "mem/uaccess.h"
#include "net/net.h"
#include "mem/kheap.h"
#include "net/unix_sock.h"
#include "sched/process.h"
#include "sched/sched.h"
#include "net/tcp.h"
#include "cpu/syscall.h"
#include "stddef.h"
#include <stdint.h>
#include <string.h>
#include <errno.h>

#define MAX_SOCKETS 64
socket_t *g_sockets[MAX_SOCKETS];
spinlock_t g_sock_table_lock = SPINLOCK_INIT;
static uint16_t g_next_ephemeral_port = 49152;

void socket_init() {
    memset(g_sockets, 0, sizeof(g_sockets));
}

static vfs_file_t *get_file_from_fd(int fd) {
    if (!g_current_thread || !g_current_thread->process) return NULL;
    if (fd < 0 || fd >= MAX_FDS) return NULL;
    return g_current_thread->process->fd_table[fd];
}

static uint16_t alloc_ephemeral_port(void) {
    uint16_t port = g_next_ephemeral_port++;
    if (g_next_ephemeral_port < 49152) {
        g_next_ephemeral_port = 49152;
    }
    return htons(port);
}

static int parse_sockaddr(const void *addr, uint32_t addrlen, uint32_t *out_ip, uint16_t *out_port) {
    if (!addr || addrlen < sizeof(uint16_t)) return -EINVAL;
    uint16_t family = *(const uint16_t *)addr;

    if (family == AF_INET) {
        if (addrlen < sizeof(sockaddr_in_t)) return -EINVAL;
        const sockaddr_in_t *sin = (const sockaddr_in_t *)addr;
        *out_ip   = sin->sin_addr;
        *out_port = sin->sin_port;
        return 0;
    }

    if (family == AF_INET6) {
        if (addrlen < sizeof(sockaddr_in6_t)) return -EINVAL;
        const sockaddr_in6_t *sin6 = (const sockaddr_in6_t *)addr;
        static const uint8_t v4_mapped[12] = {0,0,0,0, 0,0,0,0, 0,0,0xff,0xff};
        static const uint8_t v6_any[16]    = {0};

        /* :: (in6addr_any) used by musl bind() before sending DNS queries */
        if (memcmp(sin6->sin6_addr, v6_any, 16) == 0) {
            *out_ip   = 0;
            *out_port = sin6->sin6_port;
            return 0;
        }
        /* ::ffff:a.b.c.d */
        if (memcmp(sin6->sin6_addr, v4_mapped, 12) == 0) {
            memcpy(out_ip, &sin6->sin6_addr[12], 4);
            *out_port = sin6->sin6_port;
            return 0;
        }
        return -ENETUNREACH;
    }

    return -EAFNOSUPPORT;
}

static void write_sockaddr(int domain, uint32_t ip, uint16_t port, void *addr, uint32_t *addrlen) {
    if (!addr || !addrlen) return;

    if (domain == AF_INET6 && *addrlen >= sizeof(sockaddr_in6_t)) {
        sockaddr_in6_t *sin6 = (sockaddr_in6_t *)addr;
        memset(sin6, 0, sizeof(sockaddr_in6_t));
        sin6->sin6_family   = AF_INET6;
        sin6->sin6_port     = port;
        sin6->sin6_addr[10] = 0xff;
        sin6->sin6_addr[11] = 0xff;
        memcpy(&sin6->sin6_addr[12], &ip, 4);
        *addrlen = sizeof(sockaddr_in6_t);
    } else if (*addrlen >= sizeof(sockaddr_in_t)) {
        sockaddr_in_t *sin = (sockaddr_in_t *)addr;
        memset(sin, 0, sizeof(sockaddr_in_t));
        sin->sin_family = AF_INET;
        sin->sin_port   = port;
        sin->sin_addr   = ip;
        *addrlen = sizeof(sockaddr_in_t);
    }
}

static void socket_enqueue_pkt(socket_t *sock, uint32_t src_ip, uint16_t src_port, const uint8_t *data, size_t len) {
    if (len > SOCK_MAX_PKT_SIZE) len = SOCK_MAX_PKT_SIZE;

    uint64_t flags = spinlock_irqsave(&sock->lock);
    if (sock->rx_count < SOCK_RX_QUEUE_LEN) {
        sock_pkt_t *slot = &sock->rx_queue[sock->rx_tail];
        slot->src_ip   = src_ip;
        slot->src_port = src_port;
        slot->len      = (uint16_t)len;
        memcpy(slot->data, data, len);

        sock->rx_tail = (sock->rx_tail + 1) % SOCK_RX_QUEUE_LEN;
        sock->rx_count++;
    }
    spinlock_irqrestore(&sock->lock, flags);
}

void net_handle_udp(uint32_t src_ip, const uint8_t *payload, size_t len) {
    if (len < sizeof(udp_hdr_t)) return;
    const udp_hdr_t *udp = (const udp_hdr_t *)payload;

    uint16_t udp_len = ntohs(udp->length);
    if (udp_len < sizeof(udp_hdr_t) || udp_len > len) return;

    const uint8_t *data = payload + sizeof(udp_hdr_t);
    size_t data_len = udp_len - sizeof(udp_hdr_t);

    uint64_t flags = spinlock_irqsave(&g_sock_table_lock);
    for (int i = 0; i < MAX_SOCKETS; i++) {
        socket_t *s = g_sockets[i];
        if (!s || s->type != SOCK_DGRAM) continue;
        if (s->local_port == udp->dst_port) {
            if (s->connected && (s->remote_ip != src_ip || s->remote_port != udp->src_port)) {
                continue;
            }
            socket_enqueue_pkt(s, src_ip, udp->src_port, data, data_len);
        }
    }
    spinlock_irqrestore(&g_sock_table_lock, flags);
}

void net_handle_raw_icmp(uint32_t src_ip, const uint8_t *payload, size_t len) {
    uint64_t flags = spinlock_irqsave(&g_sock_table_lock);
    for (int i = 0; i < MAX_SOCKETS; i++) {
        socket_t *s = g_sockets[i];
        if (s && s->type == SOCK_RAW && s->protocol == IP_PROTO_ICMP) {
            socket_enqueue_pkt(s, src_ip, 0, payload, len);
        }
    }
    spinlock_irqrestore(&g_sock_table_lock, flags);
}

static int64_t sys_sendto_internal(socket_t *sock, const void *buf, size_t len, int flags,
                                   const void *dest_addr, uint32_t addrlen) {
    (void)flags;
    if (!sock) return -ENOTSOCK;
    if (!buf && len > 0) return -EFAULT;

    if (sock->type == SOCK_STREAM) {
        return tcp_send(sock, buf, len);
    }

    uint32_t dst_ip   = sock->remote_ip;
    uint16_t dst_port = sock->remote_port;

    if (dest_addr) {
        int rc = parse_sockaddr(dest_addr, addrlen, &dst_ip, &dst_port);
        if (rc < 0) return rc;
    } else if (!sock->connected) {
        return -EDESTADDRREQ;
    }

    if (sock->type == SOCK_RAW) {
        if (net_send_ipv4(dst_ip, (uint8_t)sock->protocol, buf, len) < 0) return -EIO;
        return (int64_t)len;
    }

    if (sock->local_port == 0) {
        sock->local_port = alloc_ephemeral_port();
    }

    if (sizeof(udp_hdr_t) + len > 1480) return -EMSGSIZE;

    uint8_t udp_pkt[1480];
    udp_hdr_t *udp = (udp_hdr_t *)udp_pkt;
    udp->src_port = sock->local_port;
    udp->dst_port = dst_port;
    udp->length   = htons((uint16_t)(sizeof(udp_hdr_t) + len));
    udp->checksum = 0;

    memcpy(udp_pkt + sizeof(udp_hdr_t), buf, len);
    if (net_send_ipv4(dst_ip, IP_PROTO_UDP, udp_pkt, sizeof(udp_hdr_t) + len) < 0) {
        return -EIO;
    }
    return (int64_t)len;
}

static int64_t sys_recvfrom_internal(socket_t *sock, void *buf, size_t len, int flags,
                                     void *src_addr, uint32_t *addrlen) {
    if (!sock) return -ENOTSOCK;
    if (!buf && len > 0) return -EFAULT;

    bool nonblock = sock->nonblock || (flags & MSG_DONTWAIT);

    if (sock->type == SOCK_STREAM) {
        int64_t n = tcp_recv(sock, buf, len, nonblock);
        if (n >= 0) {
            write_sockaddr(sock->domain, sock->remote_ip, sock->remote_port, src_addr, addrlen);
        }
        return n;
    }

    for (;;) {
        uint64_t irq_flags = spinlock_irqsave(&sock->lock);
        if (sock->rx_count > 0) {
            sock_pkt_t *slot = &sock->rx_queue[sock->rx_head];
            size_t to_copy = (len < slot->len) ? len : slot->len;
            memcpy(buf, slot->data, to_copy);

            write_sockaddr(sock->domain, slot->src_ip, slot->src_port, src_addr, addrlen);

            sock->rx_head = (sock->rx_head + 1) % SOCK_RX_QUEUE_LEN;
            sock->rx_count--;
            spinlock_irqrestore(&sock->lock, irq_flags);
            return (int64_t)to_copy;
        }
        spinlock_irqrestore(&sock->lock, irq_flags);

        if (nonblock) {
            return -EAGAIN;
        }

        if (g_current_thread && g_current_thread->process) {
            process_t *p = g_current_thread->process;
            if (p->sig_pending & ~p->sig_blocked) {
                return -EINTR;
            }
        }

        sti();
        sched_yield();
    }
}

static int64_t sock_vfs_read(vfs_file_t *file, void *buf, size_t count) {
    return sys_recvfrom_internal((socket_t *)file->node->priv, buf, count,
                                 (file->flags & O_NONBLOCK) ? MSG_DONTWAIT : 0, NULL, NULL);
}

static int64_t sock_vfs_write(vfs_file_t *file, const void *buf, size_t count) {
    return sys_sendto_internal((socket_t *)file->node->priv, buf, count, 0, NULL, 0);
}

static void sock_vfs_close(vfs_node_t *node) {
    socket_t *sock = (socket_t *)node->priv;
    if (!sock) return;

    uint64_t flags = spinlock_irqsave(&g_sock_table_lock);
    for (int i = 0; i < MAX_SOCKETS; i++) {
        if (g_sockets[i] == sock) {
            g_sockets[i] = NULL;
            break;
        }
    }
    spinlock_irqrestore(&g_sock_table_lock, flags);

    if (sock->type == SOCK_STREAM && sock->tcp) {
        tcp_close(sock);
    }

    kfree(sock);
    kfree(node);
}

vfs_ops_t g_socket_vfs_ops = {
    .read  = sock_vfs_read,
    .write = sock_vfs_write,
    .close = sock_vfs_close,
};

static socket_t *get_socket_from_fd(int fd, vfs_file_t **out_file) {
    if (!g_current_thread || !g_current_thread->process) return NULL;
    process_t *proc = g_current_thread->process;
    if (fd < 0 || fd >= MAX_FDS) return NULL;

    vfs_file_t *f = proc->fd_table[fd];
    if (!f || !f->node || f->node->ops != &g_socket_vfs_ops) return NULL;

    if (out_file) *out_file = f;
    return (socket_t *)f->node->priv;
}

int64_t sys_sendmsg(int fd, const void *msg_user, int flags) {
    vfs_file_t *f = get_file_from_fd(fd);
    if (!f) return -EBADF;
    if (unix_is_socket_file(f)) {
        struct k_msghdr msg;
        if (!msg_user || copy_from_user(&msg, msg_user, sizeof(msg)) != 0) return -EFAULT;
        if (msg.msg_iovlen > 16) return -EMSGSIZE;
        int64_t total_sent = 0;
        for (size_t i = 0; i < msg.msg_iovlen; i++) {
            iovec_t iov;
            if (copy_from_user(&iov, &msg.msg_iov[i], sizeof(iov)) != 0) return -EFAULT;
            if (iov.iov_len == 0) continue;
            int64_t n = unix_socket_sendto(f, iov.iov_base, iov.iov_len, flags, NULL, 0);
            if (n < 0) return total_sent > 0 ? total_sent : n;
            total_sent += n;
            if ((size_t)n < iov.iov_len) break;
        }
        return total_sent;
    }

    vfs_file_t *file = NULL;
    socket_t *sock = get_socket_from_fd(fd, &file);
    if (!sock) return -ENOTSOCK;
    if (!msg_user) return -EFAULT;

    struct k_msghdr msg;
    if (copy_from_user(&msg, msg_user, sizeof(msg)) != 0) return -EFAULT;
    if (msg.msg_iovlen > 16) return -EMSGSIZE;

    uint8_t linear_buf[1472];
    size_t total = 0;

    for (size_t i = 0; i < msg.msg_iovlen; i++) {
        iovec_t iov;
        if (copy_from_user(&iov, &msg.msg_iov[i], sizeof(iov)) != 0) return -EFAULT;
        if (total + iov.iov_len > sizeof(linear_buf)) return -EMSGSIZE;
        if (iov.iov_len > 0) {
            if (copy_from_user(linear_buf + total, iov.iov_base, iov.iov_len) != 0) return -EFAULT;
            total += iov.iov_len;
        }
    }

    uint8_t addr_buf[sizeof(sockaddr_in6_t)];
    const void *k_name = NULL;
    if (msg.msg_name && msg.msg_namelen > 0) {
        if (msg.msg_namelen > sizeof(addr_buf)) return -EINVAL;
        if (copy_from_user(addr_buf, msg.msg_name, msg.msg_namelen) != 0) return -EFAULT;
        k_name = addr_buf;
    }

    if (file->flags & O_NONBLOCK) flags |= MSG_DONTWAIT;
    return sys_sendto_internal(sock, linear_buf, total, flags, k_name, msg.msg_namelen);
}

int64_t sys_recvmsg(int fd, void *msg_user, int flags) {
    vfs_file_t *f = get_file_from_fd(fd);
    if (!f) return -EBADF;
    if (unix_is_socket_file(f)) {
        struct k_msghdr msg;
        if (!msg_user || copy_from_user(&msg, msg_user, sizeof(msg)) != 0) return -EFAULT;
        if (msg.msg_iovlen > 16) return -EMSGSIZE;
        int64_t total_read = 0;
        for (size_t i = 0; i < msg.msg_iovlen; i++) {
            iovec_t iov;
            if (copy_from_user(&iov, &msg.msg_iov[i], sizeof(iov)) != 0) return -EFAULT;
            if (iov.iov_len == 0) continue;
            int64_t n = unix_socket_recvfrom(f, iov.iov_base, iov.iov_len, flags, NULL, NULL);
            if (n < 0) return total_read > 0 ? total_read : n;
            total_read += n;
            if ((size_t)n < iov.iov_len) break;
        }
        msg.msg_flags = 0;
        msg.msg_namelen = 0;
        if (copy_to_user(msg_user, &msg, sizeof(msg)) != 0) return -EFAULT;
        return total_read;
    }

    vfs_file_t *file = NULL;
    socket_t *sock = get_socket_from_fd(fd, &file);
    if (!sock) return -ENOTSOCK;
    if (!msg_user) return -EFAULT;

    struct k_msghdr msg;
    if (copy_from_user(&msg, msg_user, sizeof(msg)) != 0) return -EFAULT;
    if (msg.msg_iovlen > 16) return -EMSGSIZE;

    if (file->flags & O_NONBLOCK) flags |= MSG_DONTWAIT;

    uint8_t linear_buf[SOCK_MAX_PKT_SIZE];
    size_t max_read = 0;
    for (size_t i = 0; i < msg.msg_iovlen; i++) {
        iovec_t iov;
        if (copy_from_user(&iov, &msg.msg_iov[i], sizeof(iov)) != 0) return -EFAULT;
        if (iov.iov_len > sizeof(linear_buf) - max_read) {
            max_read = sizeof(linear_buf);
            break;
        }
        max_read += iov.iov_len;
    }

    uint8_t addr_buf[sizeof(sockaddr_in6_t)];
    uint32_t namelen = (msg.msg_namelen < sizeof(addr_buf)) ? msg.msg_namelen : sizeof(addr_buf);

    int64_t n = sys_recvfrom_internal(sock, linear_buf, max_read, flags,
                                      msg.msg_name ? addr_buf : NULL, &namelen);
    if (n < 0) return n;

    size_t remaining = (size_t)n;
    size_t offset = 0;
    for (size_t i = 0; i < msg.msg_iovlen && remaining > 0; i++) {
        iovec_t iov;
        if (copy_from_user(&iov, &msg.msg_iov[i], sizeof(iov)) != 0) return -EFAULT;
        if (iov.iov_len == 0) continue;

        size_t chunk = (remaining < iov.iov_len) ? remaining : iov.iov_len;
        if (copy_to_user(iov.iov_base, linear_buf + offset, chunk) != 0) return -EFAULT;
        offset += chunk;
        remaining -= chunk;
    }

    msg.msg_flags = 0;
    if (msg.msg_name) {
        if (copy_to_user(msg.msg_name, addr_buf, namelen) != 0) return -EFAULT;
        msg.msg_namelen = namelen;
    }
    if (copy_to_user(msg_user, &msg, sizeof(msg)) != 0) return -EFAULT;

    return n;
}

static int alloc_fd_for_current_proc(vfs_file_t *f, uint8_t fd_flags) {
    if (!g_current_thread || !g_current_thread->process || !f) {
        return -ESRCH;
    } 

    process_t *proc = g_current_thread->process;

    for (int i = 0; i < MAX_FDS; i++) {
        if (!proc->fd_table[i]) {
            proc->fd_table[i] = f;
            proc->fd_flags[i] = fd_flags;
            return i;
        }
    }
    return -EMFILE;
}

int64_t sys_socket(int domain, int type, int protocol) {
    if (domain == AF_UNIX) {
        vfs_file_t *f = NULL;
        int64_t rc = unix_socket_create(type, protocol, &f);
        if (rc < 0) return rc;
        int fd = alloc_fd_for_current_proc(f, (type & 02000000) ? FD_CLOEXEC : 0);
        if (fd < 0) { vfs_close(f); return fd; }
        return fd;
    }

    if (domain != AF_INET && domain != AF_INET6) return -EAFNOSUPPORT;

    bool nonblock = (type & SOCK_NONBLOCK) != 0;
    int base_type = type & ~(SOCK_NONBLOCK | SOCK_CLOEXEC);

    if (base_type != SOCK_STREAM && base_type != SOCK_DGRAM && base_type != SOCK_RAW) {
        return -EPROTONOSUPPORT;
    }
    if (domain == AF_INET6 && base_type == SOCK_RAW) {
        return -EAFNOSUPPORT;
    }

    process_t *proc = g_current_thread->process;
    int fd = -1;
    for (int i = 0; i < MAX_FDS; i++) {
        if (!proc->fd_table[i]) {
            fd = i;
            break;
        }
    }
    if (fd == -1) return -EMFILE;

    socket_t *sock   = (socket_t *)kmalloc(sizeof(socket_t));
    vfs_node_t *node = (vfs_node_t *)kmalloc(sizeof(vfs_node_t));
    vfs_file_t *file = (vfs_file_t *)kmalloc(sizeof(vfs_file_t));
    if (!sock || !node || !file) {
        if (sock) kfree(sock);
        if (node) kfree(node);
        if (file) kfree(file);
        return -ENOMEM;
    }

    memset(sock, 0, sizeof(socket_t));
    memset(node, 0, sizeof(vfs_node_t));
    memset(file, 0, sizeof(vfs_file_t));

    sock->domain   = domain;
    sock->type     = base_type;
    sock->protocol = protocol ? protocol :
                     (base_type == SOCK_STREAM ? IP_PROTO_TCP :
                     (base_type == SOCK_DGRAM  ? IP_PROTO_UDP : IP_PROTO_ICMP));
    sock->nonblock = nonblock;
    sock->lock     = (spinlock_t)SPINLOCK_INIT;
    sock->tcp      = NULL;

    uint64_t flags = spinlock_irqsave(&g_sock_table_lock);
    bool registered = false;
    for (int i = 0; i < MAX_SOCKETS; i++) {
        if (!g_sockets[i]) {
            g_sockets[i] = sock;
            registered = true;
            break;
        }
    }
    spinlock_irqrestore(&g_sock_table_lock, flags);

    if (!registered) {
        kfree(sock);
        kfree(node);
        kfree(file);
        return -ENOBUFS;
    }

    node->flags    = VFS_SOCKET;
    node->ops      = &g_socket_vfs_ops;
    node->priv     = sock;
    node->refcount = 1;

    file->node     = node;
    file->flags    = O_RDWR | (nonblock ? O_NONBLOCK : 0);
    file->refcount = 1;

    proc->fd_table[fd] = file;
    return fd;
}

int64_t sys_bind(int fd, const void *addr, uint32_t addrlen) {
    vfs_file_t *f = get_file_from_fd(fd);
    if (!f) return -EBADF;
    if (unix_is_socket_file(f)) {
        return unix_socket_bind(f, addr, addrlen);
    }

    socket_t *sock = get_socket_from_fd(fd, NULL);
    if (!sock) return -ENOTSOCK;

    uint32_t ip   = 0;
    uint16_t port = 0;
    int rc = parse_sockaddr(addr, addrlen, &ip, &port);
    if (rc < 0) return rc;

    sock->local_ip   = ip;
    sock->local_port = port ? port : alloc_ephemeral_port();
    return 0;
}

int64_t sys_connect(int fd, const void *addr, uint32_t addrlen) {
    vfs_file_t *f = get_file_from_fd(fd);
    if (!f) return -EBADF;
    if (unix_is_socket_file(f)) {
        return unix_socket_connect(f, addr, addrlen);
    }

    socket_t *sock = get_socket_from_fd(fd, NULL);
    if (!sock) return -ENOTSOCK;

    uint32_t ip   = 0;
    uint16_t port = 0;
    int rc = parse_sockaddr(addr, addrlen, &ip, &port);
    if (rc < 0) return rc;

    if (sock->local_port == 0) {
        sock->local_port = alloc_ephemeral_port();
    }

    if (sock->type == SOCK_STREAM) {
        return tcp_connect(sock, ip, port);
    }

    sock->remote_ip   = ip;
    sock->remote_port = port;
    sock->connected   = true;
    return 0;
}

int64_t sys_socketpair(int domain, int type, int protocol, int *sv) {
    if (domain != AF_UNIX) return -EAFNOSUPPORT;
    if (!sv || !validate_user_buffer(sv, 2 * sizeof(int))) return -EFAULT;
    
    vfs_file_t *fa = NULL, *fb = NULL;
    int64_t rc = unix_socket_pair(type, protocol, &fa, &fb);
    if (rc < 0) return rc;

    uint8_t cloexec = (type & 02000000) ? FD_CLOEXEC : 0;
    int fd0 = alloc_fd_for_current_proc(fa, cloexec);
    int fd1 = (fd0 >= 0) ? alloc_fd_for_current_proc(fb, cloexec) : -EMFILE;
    if (fd0 < 0 || fd1 < 0) {
        if (fd0 >= 0) sys_close(fd0); else vfs_close(fa);
        vfs_close(fb);
        return -EMFILE;
    }
    sv[0] = fd0;
    sv[1] = fd1;
    return 0;
}

int64_t sys_listen(int fd, int backlog) {
    vfs_file_t *f = get_file_from_fd(fd);
    if (!f) return -EBADF;
    if (unix_is_socket_file(f)) {
        return unix_socket_listen(f, backlog);
    }
    return -EOPNOTSUPP;
}

int64_t sys_accept4(int fd, void *addr, uint32_t *addrlen, int flags) {
    vfs_file_t *f = get_file_from_fd(fd);
    if (!f) return -EBADF;
    if (!unix_is_socket_file(f)) return -EOPNOTSUPP;

    uint64_t k_addrlen = 0;
    uint8_t k_addr[sizeof(struct sockaddr_un)];
    if (addr && addrlen) {
        if (copy_from_user(&k_addrlen, addrlen, sizeof(uint32_t)) != 0) return -EFAULT;
        if (k_addrlen > sizeof(k_addr)) k_addrlen = sizeof(k_addr);
    }

    vfs_file_t *accepted = NULL;
    int64_t rc = unix_socket_accept(f, (addr && addrlen) ? k_addr : NULL,
                                    (addr && addrlen) ? &k_addrlen : NULL,
                                    flags, &accepted);
    if (rc < 0) return rc;

    uint8_t cloexec = (flags & 02000000 /* SOCK_CLOEXEC */) ? FD_CLOEXEC : 0;
    int new_fd = alloc_fd_for_current_proc(accepted, cloexec);
    if (new_fd < 0) {
        vfs_close(accepted);
        return new_fd;
    }

    if (addr && addrlen) {
        uint32_t out_len = (uint32_t)k_addrlen;
        if (copy_to_user(addr, k_addr, out_len) != 0) return -EFAULT;
        if (copy_to_user(addrlen, &out_len, sizeof(uint32_t)) != 0) return -EFAULT;
    }
    return new_fd;
}

int64_t sys_accept(int fd, void *addr, uint32_t *addrlen) {
    return sys_accept4(fd, addr, addrlen, 0);
}

int64_t sys_shutdown(int fd, int how) {
    vfs_file_t *f = get_file_from_fd(fd);
    if (!f) return -EBADF;
    if (unix_is_socket_file(f)) {
        return unix_socket_shutdown(f, how);
    }
    return -EOPNOTSUPP;
}

int64_t sys_sendto(int fd, const void *buf, size_t len, int flags, const void *dest_addr, uint32_t addrlen) {
    vfs_file_t *f = get_file_from_fd(fd);
    if (!f) return -EBADF;
    if (unix_is_socket_file(f)) {
        return unix_socket_sendto(f, buf, len, flags, dest_addr, addrlen);
    }

    vfs_file_t *file = NULL;
    socket_t *sock = get_socket_from_fd(fd, &file);
    if (!sock) return -ENOTSOCK;
    if (file->flags & O_NONBLOCK) flags |= MSG_DONTWAIT;
    return sys_sendto_internal(sock, buf, len, flags, dest_addr, addrlen);
}

int64_t sys_recvfrom(int fd, void *buf, size_t len, int flags, void *src_addr, uint32_t *addrlen) {
    vfs_file_t *f = get_file_from_fd(fd);
    if (!f) return -EBADF;
    if (unix_is_socket_file(f)) {
        uint64_t k_len = 0;
        uint64_t *k_len_ptr = NULL;
        if (addrlen) {
            uint32_t u_len = 0;
            if (copy_from_user(&u_len, addrlen, sizeof(uint32_t)) != 0) return -EFAULT;
            k_len = u_len;
            k_len_ptr = &k_len;
        }
        int64_t rc = unix_socket_recvfrom(f, buf, len, flags, src_addr, k_len_ptr);
        if (rc >= 0 && addrlen) {
            uint32_t out_len = (uint32_t)k_len;
            if (copy_to_user(addrlen, &out_len, sizeof(uint32_t)) != 0) return -EFAULT;
        }
        return rc;
    }

    vfs_file_t *file = NULL;
    socket_t *sock = get_socket_from_fd(fd, &file);
    if (!sock) return -ENOTSOCK;
    if (file->flags & O_NONBLOCK) flags |= MSG_DONTWAIT;
    return sys_recvfrom_internal(sock, buf, len, flags, src_addr, addrlen);
}

int64_t sys_setsockopt(int fd, int level, int optname, const void *optval, uint32_t optlen) {
    (void)level; (void)optname; (void)optval; (void)optlen;
    vfs_file_t *f = get_file_from_fd(fd);
    if (!f) return -EBADF;
    if (unix_is_socket_file(f)) return 0;
    if (!get_socket_from_fd(fd, NULL)) return -ENOTSOCK;
    return 0;
}

int64_t sys_getsockname(int fd, void *addr, uint32_t *addrlen) {
    vfs_file_t *f = get_file_from_fd(fd);
    if (!f) return -EBADF;
    if (unix_is_socket_file(f)) {
        if (!addr || !addrlen) return -EINVAL;
        uint32_t u_len = 0;
        if (copy_from_user(&u_len, addrlen, sizeof(uint32_t)) != 0) return -EFAULT;
        uint64_t k_len = u_len;
        int64_t rc = unix_socket_getsockname(f, addr, &k_len);
        if (rc < 0) return rc;
        uint32_t out_len = (uint32_t)k_len;
        return copy_to_user(addrlen, &out_len, sizeof(uint32_t)) == 0 ? 0 : -EFAULT;
    }

    socket_t *sock = get_socket_from_fd(fd, NULL);
    if (!sock) return -ENOTSOCK;
    if (!addr || !addrlen) return -EINVAL;

    uint8_t k_addr[sizeof(sockaddr_in6_t)];
    uint32_t k_len = *addrlen;
    uint32_t ip = sock->local_ip ? sock->local_ip : g_local_ip;

    write_sockaddr(sock->domain, ip, sock->local_port, k_addr, &k_len);
    if (copy_to_user(addr, k_addr, k_len) != 0) return -EFAULT;
    *addrlen = k_len;
    return 0;
}

int64_t sys_getpeername(int fd, void *addr, uint32_t *addrlen) {
    vfs_file_t *f = get_file_from_fd(fd);
    if (!f) return -EBADF;
    if (unix_is_socket_file(f)) {
        if (!addr || !addrlen) return -EINVAL;
        uint32_t u_len = 0;
        if (copy_from_user(&u_len, addrlen, sizeof(uint32_t)) != 0) return -EFAULT;
        uint64_t k_len = u_len;
        int64_t rc = unix_socket_getpeername(f, addr, &k_len);
        if (rc < 0) return rc;
        uint32_t out_len = (uint32_t)k_len;
        return copy_to_user(addrlen, &out_len, sizeof(uint32_t)) == 0 ? 0 : -EFAULT;
    }

    socket_t *sock = get_socket_from_fd(fd, NULL);
    if (!sock) return -ENOTSOCK;
    if (!sock->connected) return -ENOTCONN;
    if (!addr || !addrlen) return -EINVAL;

    uint8_t k_addr[sizeof(sockaddr_in6_t)];
    uint32_t k_len = *addrlen;

    write_sockaddr(sock->domain, sock->remote_ip, sock->remote_port, k_addr, &k_len);
    if (copy_to_user(addr, k_addr, k_len) != 0) return -EFAULT;
    *addrlen = k_len;
    return 0;
}