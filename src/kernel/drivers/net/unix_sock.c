#include "net/unix_sock.h"
#include "mem/kheap.h"
#include "sched/spinlock.h"
#include "sched/sched.h"
#include "cpu/signal.h"
#include <errno.h>
#include <string.h>

#define UNIX_BUF_SIZE      16384
#define UNIX_MAX_BACKLOG   16
#define UNIX_MAX_LISTENERS 32

typedef struct unix_ring {
    uint8_t  data[UNIX_BUF_SIZE];
    size_t   head;
    size_t   tail;
    size_t   count;
} unix_ring_t;

typedef struct unix_channel {
    spinlock_t  lock;
    unix_ring_t buf_a_to_b;
    unix_ring_t buf_b_to_a;
    bool        a_open;
    bool        b_open;
    int         refcount;
} unix_channel_t;

typedef enum {
    UNIX_STATE_UNBOUND = 0,
    UNIX_STATE_BOUND,
    UNIX_STATE_LISTENING,
    UNIX_STATE_CONNECTED,
    UNIX_STATE_CLOSED,
} unix_state_t;

typedef struct unix_sock {
    unix_state_t    state;
    bool            is_abstract;
    char            path[UNIX_PATH_MAX];
    size_t          path_len;

    /* For listening sockets */
    spinlock_t      accept_lock;
    struct unix_sock *pending[UNIX_MAX_BACKLOG];
    size_t          pending_head;
    size_t          pending_tail;
    size_t          pending_count;
    int             backlog;

    /* For connected stream sockets */
    unix_channel_t *chan;
    bool            is_side_a; /* true: writes a->b, reads b->a */
} unix_sock_t;

static unix_sock_t *s_listeners[UNIX_MAX_LISTENERS];
static spinlock_t   s_listener_table_lock = SPINLOCK_INIT;
static const vfs_ops_t s_unix_vfs_ops;

/* --- Address Parsing --- */

static int parse_unix_addr(const void *addr, uint64_t addrlen,
                           bool *out_abstract, char out_path[UNIX_PATH_MAX], size_t *out_len) {
    if (!addr || addrlen <= sizeof(uint16_t) || addrlen > sizeof(struct sockaddr_un)) {
        return -EINVAL;
    }

    const struct sockaddr_un *sun = (const struct sockaddr_un *)addr;
    if (sun->sun_family != AF_UNIX) {
        return -EAFNOSUPPORT;
    }

    size_t raw_len = (size_t)(addrlen - sizeof(uint16_t));
    memset(out_path, 0, UNIX_PATH_MAX);

    if (sun->sun_path[0] == '\0') {
        /* Linux abstract socket namespace */
        *out_abstract = true;
        *out_len = raw_len;
        memcpy(out_path, sun->sun_path, raw_len);
    } else {
        /* Filesystem path (may or may not include trailing NUL in addrlen) */
        *out_abstract = false;
        size_t len = 0;
        while (len < raw_len && sun->sun_path[len] != '\0') {
            len++;
        }
        if (len == 0) return -EINVAL;
        memcpy(out_path, sun->sun_path, len);
        out_path[len] = '\0';
        *out_len = len;
    }
    return 0;
}

static bool addr_matches(const unix_sock_t *s, bool is_abstract, const char *path, size_t len) {
    if (!s || s->is_abstract != is_abstract || s->path_len != len) {
        return false;
    }
    return memcmp(s->path, path, len) == 0;
}

/* --- Channel Helpers --- */

static unix_channel_t *channel_alloc(void) {
    unix_channel_t *ch = (unix_channel_t *)kmalloc(sizeof(unix_channel_t));
    if (!ch) return NULL;
    memset(ch, 0, sizeof(unix_channel_t));
    ch->lock     = (spinlock_t)SPINLOCK_INIT;
    ch->a_open   = true;
    ch->b_open   = true;
    ch->refcount = 2;
    return ch;
}

static void channel_release(unix_channel_t *ch, bool is_side_a) {
    if (!ch) return;
    uint64_t flags = spinlock_irqsave(&ch->lock);
    if (is_side_a) ch->a_open = false;
    else           ch->b_open = false;
    ch->refcount--;
    bool free_now = (ch->refcount <= 0);
    spinlock_irqrestore(&ch->lock, flags);

    if (free_now) {
        kfree(ch);
    }
}

/* --- VFS Integration --- */

static unix_sock_t *get_unix_sock(const vfs_file_t *file) {
    if (!file || !file->node || file->node->ops != &s_unix_vfs_ops) {
        return NULL;
    }
    return (unix_sock_t *)file->node->priv;
}

bool unix_is_socket_file(const vfs_file_t *file) {
    return get_unix_sock(file) != NULL;
}

bool unix_socket_has_rx_data(const vfs_file_t *file) {
    unix_sock_t *sock = get_unix_sock(file);
    if (!sock) return false;

    if (sock->state == UNIX_STATE_LISTENING) {
        uint64_t flags = spinlock_irqsave(&sock->accept_lock);
        bool has = (sock->pending_count > 0);
        spinlock_irqrestore(&sock->accept_lock, flags);
        return has;
    }

    if (sock->state == UNIX_STATE_CONNECTED && sock->chan) {
        unix_channel_t *ch = sock->chan;
        uint64_t flags = spinlock_irqsave(&ch->lock);
        unix_ring_t *rx = sock->is_side_a ? &ch->buf_b_to_a : &ch->buf_a_to_b;
        bool peer_open  = sock->is_side_a ? ch->b_open : ch->a_open;
        /* Ready for read() if data is queued OR peer closed (EOF) */
        bool ready = (rx->count > 0) || !peer_open;
        spinlock_irqrestore(&ch->lock, flags);
        return ready;
    }

    return false;
}

bool unix_socket_can_write(const vfs_file_t *file) {
    unix_sock_t *sock = get_unix_sock(file);
    if (!sock || sock->state != UNIX_STATE_CONNECTED || !sock->chan) return false;

    unix_channel_t *ch = sock->chan;
    uint64_t flags = spinlock_irqsave(&ch->lock);
    unix_ring_t *tx = sock->is_side_a ? &ch->buf_a_to_b : &ch->buf_b_to_a;
    bool peer_open  = sock->is_side_a ? ch->b_open : ch->a_open;
    bool ready = (tx->count < UNIX_BUF_SIZE) || !peer_open;
    spinlock_irqrestore(&ch->lock, flags);
    return ready;
}

static vfs_file_t *wrap_unix_sock_as_file(unix_sock_t *sock, uint32_t file_flags) {
    vfs_node_t *node = (vfs_node_t *)kmalloc(sizeof(vfs_node_t));
    if (!node) return NULL;
    memset(node, 0, sizeof(vfs_node_t));
    strcpy(node->name, "unix_sock");
    node->flags = VFS_CHARDEVICE; /* Or VFS_SOCKET if defined in your vfs.h */
    node->ops   = (vfs_ops_t *)&s_unix_vfs_ops;
    node->priv  = sock;

    vfs_file_t *file = (vfs_file_t *)kmalloc(sizeof(vfs_file_t));
    if (!file) {
        kfree(node);
        return NULL;
    }
    memset(file, 0, sizeof(vfs_file_t));
    file->node  = node;
    file->flags = file_flags;
    file->refcount = 1;
    return file;
}

static int unix_vfs_open(vfs_node_t *node, uint32_t flags) {
    (void)node; (void)flags;
    return 0;
}

static void unix_vfs_close(vfs_node_t *node) {
    if (!node || !node->priv) return;
    unix_sock_t *sock = (unix_sock_t *)node->priv;

    if (sock->state == UNIX_STATE_LISTENING || sock->state == UNIX_STATE_BOUND) {
        uint64_t flags = spinlock_irqsave(&s_listener_table_lock);
        for (int i = 0; i < UNIX_MAX_LISTENERS; i++) {
            if (s_listeners[i] == sock) {
                s_listeners[i] = NULL;
                break;
            }
        }
        spinlock_irqrestore(&s_listener_table_lock, flags);
    }

    if (sock->chan) {
        channel_release(sock->chan, sock->is_side_a);
        sock->chan = NULL;
    }

    sock->state = UNIX_STATE_CLOSED;
    kfree(sock);
    kfree(node);
}

static int64_t unix_vfs_read(vfs_file_t *file, void *buf, size_t count) {
    return unix_socket_recvfrom(file, buf, count, 0, NULL, NULL);
}

static int64_t unix_vfs_write(vfs_file_t *file, const void *buf, size_t count) {
    return unix_socket_sendto(file, buf, count, 0, NULL, 0);
}

static const vfs_ops_t s_unix_vfs_ops = {
    .open  = unix_vfs_open,
    .close = unix_vfs_close,
    .read  = unix_vfs_read,
    .write = unix_vfs_write,
};

/* --- Socket Syscall Implementations --- */

int64_t unix_socket_create(int type, int protocol, vfs_file_t **out_file) {
    (void)protocol;
    int base_type = type & 0xFF; /* Strip SOCK_NONBLOCK / SOCK_CLOEXEC */
    if (base_type != 1 /* SOCK_STREAM */) {
        return -EPROTONOSUPPORT;
    }

    unix_sock_t *sock = (unix_sock_t *)kmalloc(sizeof(unix_sock_t));
    if (!sock) return -ENOMEM;
    memset(sock, 0, sizeof(unix_sock_t));
    sock->state = UNIX_STATE_UNBOUND;
    sock->accept_lock = (spinlock_t)SPINLOCK_INIT;

    uint32_t fflags = O_RDWR;
    if (type & 04000 /* SOCK_NONBLOCK */) fflags |= O_NONBLOCK;

    vfs_file_t *file = wrap_unix_sock_as_file(sock, fflags);
    if (!file) {
        kfree(sock);
        return -ENOMEM;
    }

    *out_file = file;
    return 0;
}

int64_t unix_socket_bind(vfs_file_t *file, const void *addr, uint64_t addrlen) {
    unix_sock_t *sock = get_unix_sock(file);
    if (!sock) return -ENOTSOCK;
    if (sock->state != UNIX_STATE_UNBOUND) return -EINVAL;

    bool is_abstract = false;
    char path[UNIX_PATH_MAX];
    size_t path_len = 0;
    int err = parse_unix_addr(addr, addrlen, &is_abstract, path, &path_len);
    if (err < 0) return err;

    uint64_t flags = spinlock_irqsave(&s_listener_table_lock);
    int free_slot = -1;
    for (int i = 0; i < UNIX_MAX_LISTENERS; i++) {
        if (s_listeners[i] && addr_matches(s_listeners[i], is_abstract, path, path_len)) {
            spinlock_irqrestore(&s_listener_table_lock, flags);
            return -EADDRINUSE;
        }
        if (!s_listeners[i] && free_slot == -1) {
            free_slot = i;
        }
    }

    if (free_slot == -1) {
        spinlock_irqrestore(&s_listener_table_lock, flags);
        return -ENOMEM;
    }

    sock->is_abstract = is_abstract;
    memcpy(sock->path, path, UNIX_PATH_MAX);
    sock->path_len = path_len;
    sock->state = UNIX_STATE_BOUND;
    s_listeners[free_slot] = sock;

    spinlock_irqrestore(&s_listener_table_lock, flags);
    return 0;
}

int64_t unix_socket_listen(vfs_file_t *file, int backlog) {
    unix_sock_t *sock = get_unix_sock(file);
    if (!sock) return -ENOTSOCK;
    if (sock->state != UNIX_STATE_BOUND && sock->state != UNIX_STATE_LISTENING) {
        return -EINVAL;
    }
    if (backlog <= 0 || backlog > UNIX_MAX_BACKLOG) {
        backlog = UNIX_MAX_BACKLOG;
    }
    sock->backlog = backlog;
    sock->state = UNIX_STATE_LISTENING;
    return 0;
}

int64_t unix_socket_connect(vfs_file_t *file, const void *addr, uint64_t addrlen) {
    unix_sock_t *client = get_unix_sock(file);
    if (!client) return -ENOTSOCK;
    if (client->state == UNIX_STATE_CONNECTED) return -EISCONN;

    bool is_abstract = false;
    char path[UNIX_PATH_MAX];
    size_t path_len = 0;
    int err = parse_unix_addr(addr, addrlen, &is_abstract, path, &path_len);
    if (err < 0) return err;

    uint64_t flags = spinlock_irqsave(&s_listener_table_lock);
    unix_sock_t *listener = NULL;
    for (int i = 0; i < UNIX_MAX_LISTENERS; i++) {
        if (s_listeners[i] && s_listeners[i]->state == UNIX_STATE_LISTENING &&
            addr_matches(s_listeners[i], is_abstract, path, path_len)) {
            listener = s_listeners[i];
            break;
        }
    }

    if (!listener) {
        spinlock_irqrestore(&s_listener_table_lock, flags);
        return -ECONNREFUSED;
    }

    unix_channel_t *chan = channel_alloc();
    unix_sock_t *server_peer = (unix_sock_t *)kmalloc(sizeof(unix_sock_t));
    if (!chan || !server_peer) {
        spinlock_irqrestore(&s_listener_table_lock, flags);
        if (chan) kfree(chan);
        if (server_peer) kfree(server_peer);
        return -ENOMEM;
    }

    memset(server_peer, 0, sizeof(unix_sock_t));
    server_peer->state     = UNIX_STATE_CONNECTED;
    server_peer->chan      = chan;
    server_peer->is_side_a = false;

    uint64_t aflags = spinlock_irqsave(&listener->accept_lock);
    if (listener->pending_count >= (size_t)listener->backlog) {
        spinlock_irqrestore(&listener->accept_lock, aflags);
        spinlock_irqrestore(&s_listener_table_lock, flags);
        kfree(chan);
        kfree(server_peer);
        return -EAGAIN;
    }

    listener->pending[listener->pending_tail] = server_peer;
    listener->pending_tail = (listener->pending_tail + 1) % UNIX_MAX_BACKLOG;
    listener->pending_count++;
    spinlock_irqrestore(&listener->accept_lock, aflags);
    spinlock_irqrestore(&s_listener_table_lock, flags);

    client->state     = UNIX_STATE_CONNECTED;
    client->chan      = chan;
    client->is_side_a = true;
    return 0;
}

int64_t unix_socket_accept(vfs_file_t *file, void *addr, uint64_t *addrlen,
                           int flags, vfs_file_t **out_file) {
    unix_sock_t *listener = get_unix_sock(file);
    if (!listener) return -ENOTSOCK;
    if (listener->state != UNIX_STATE_LISTENING) return -EINVAL;

    while (1) {
        uint64_t aflags = spinlock_irqsave(&listener->accept_lock);
        if (listener->pending_count > 0) {
            unix_sock_t *peer = listener->pending[listener->pending_head];
            listener->pending[listener->pending_head] = NULL;
            listener->pending_head = (listener->pending_head + 1) % UNIX_MAX_BACKLOG;
            listener->pending_count--;
            spinlock_irqrestore(&listener->accept_lock, aflags);

            uint32_t fflags = O_RDWR;
            if (flags & 04000 /* SOCK_NONBLOCK */) fflags |= O_NONBLOCK;

            vfs_file_t *accepted_file = wrap_unix_sock_as_file(peer, fflags);
            if (!accepted_file) {
                channel_release(peer->chan, peer->is_side_a);
                kfree(peer);
                return -ENOMEM;
            }

            if (addr && addrlen && *addrlen >= sizeof(uint16_t)) {
                struct sockaddr_un sun = { .sun_family = AF_UNIX };
                uint64_t copy_len = (*addrlen < sizeof(sun)) ? *addrlen : sizeof(sun);
                memcpy(addr, &sun, copy_len);
                *addrlen = sizeof(uint16_t);
            }

            *out_file = accepted_file;
            return 0;
        }
        spinlock_irqrestore(&listener->accept_lock, aflags);

        if (file->flags & O_NONBLOCK) {
            return -EAGAIN;
        }
        if (g_current_thread && g_current_thread->process &&
            (g_current_thread->process->sig_pending & ~g_current_thread->process->sig_blocked)) {
            return -EINTR;
        }
        sched_yield();
    }
}

int64_t unix_socket_sendto(vfs_file_t *file, const void *buf, size_t len, int flags,
                           const void *dest_addr, uint64_t addrlen) {
    (void)flags; (void)dest_addr; (void)addrlen;
    unix_sock_t *sock = get_unix_sock(file);
    if (!sock) return -ENOTSOCK;
    if (sock->state != UNIX_STATE_CONNECTED || !sock->chan) return -ENOTCONN;
    if (!buf && len > 0) return -EFAULT;
    if (len == 0) return 0;

    unix_channel_t *ch = sock->chan;
    const uint8_t *src = (const uint8_t *)buf;
    size_t written = 0;

    while (written < len) {
        uint64_t cflags = spinlock_irqsave(&ch->lock);
        bool peer_open = sock->is_side_a ? ch->b_open : ch->a_open;
        if (!peer_open) {
            spinlock_irqrestore(&ch->lock, cflags);
            if (written > 0) return (int64_t)written;
            if (g_current_thread && g_current_thread->process) {
                kernel_send_signal(g_current_thread->process, SIGPIPE);
            }
            return -EPIPE;
        }

        unix_ring_t *tx = sock->is_side_a ? &ch->buf_a_to_b : &ch->buf_b_to_a;
        while (written < len && tx->count < UNIX_BUF_SIZE) {
            tx->data[tx->head] = src[written++];
            tx->head = (tx->head + 1) % UNIX_BUF_SIZE;
            tx->count++;
        }
        spinlock_irqrestore(&ch->lock, cflags);

        if (written > 0) {
            break; /* Stream semantics: return bytes written once progress is made */
        }
        if (file->flags & O_NONBLOCK) {
            return -EAGAIN;
        }
        if (g_current_thread && g_current_thread->process &&
            (g_current_thread->process->sig_pending & ~g_current_thread->process->sig_blocked)) {
            return -EINTR;
        }
        sched_yield();
    }

    return (int64_t)written;
}

int64_t unix_socket_recvfrom(vfs_file_t *file, void *buf, size_t len, int flags,
                             void *src_addr, uint64_t *addrlen) {
    (void)flags; (void)src_addr;
    if (addrlen) *addrlen = 0;

    unix_sock_t *sock = get_unix_sock(file);
    if (!sock) return -ENOTSOCK;
    if (sock->state != UNIX_STATE_CONNECTED || !sock->chan) return -ENOTCONN;
    if (!buf && len > 0) return -EFAULT;
    if (len == 0) return 0;

    unix_channel_t *ch = sock->chan;
    uint8_t *dst = (uint8_t *)buf;
    size_t total = 0;

    while (total < len) {
        uint64_t cflags = spinlock_irqsave(&ch->lock);
        unix_ring_t *rx = sock->is_side_a ? &ch->buf_b_to_a : &ch->buf_a_to_b;
        bool peer_open  = sock->is_side_a ? ch->b_open : ch->a_open;

        while (total < len && rx->count > 0) {
            dst[total++] = rx->data[rx->tail];
            rx->tail = (rx->tail + 1) % UNIX_BUF_SIZE;
            rx->count--;
        }
        spinlock_irqrestore(&ch->lock, cflags);

        if (total > 0) {
            break;
        }
        if (!peer_open) {
            return 0; /* EOF when peer closed and buffer drained */
        }
        if (file->flags & O_NONBLOCK) {
            return -EAGAIN;
        }
        if (g_current_thread && g_current_thread->process &&
            (g_current_thread->process->sig_pending & ~g_current_thread->process->sig_blocked)) {
            return -EINTR;
        }
        sched_yield();
    }

    return (int64_t)total;
}

int64_t unix_socket_shutdown(vfs_file_t *file, int how) {
    unix_sock_t *sock = get_unix_sock(file);
    if (!sock) return -ENOTSOCK;
    if (sock->chan) {
        uint64_t cflags = spinlock_irqsave(&sock->chan->lock);
        if (how == 1 /* SHUT_WR */ || how == 2 /* SHUT_RDWR */) {
            if (sock->is_side_a) sock->chan->a_open = false;
            else                 sock->chan->b_open = false;
        }
        spinlock_irqrestore(&sock->chan->lock, cflags);
    }
    return 0;
}

int64_t unix_socket_getsockname(vfs_file_t *file, void *addr, uint64_t *addrlen) {
    unix_sock_t *sock = get_unix_sock(file);
    if (!sock) return -ENOTSOCK;
    if (!addr || !addrlen) return -EFAULT;

    struct sockaddr_un sun = { .sun_family = AF_UNIX };
    size_t total = sizeof(uint16_t);
    if (sock->path_len > 0) {
        memcpy(sun.sun_path, sock->path, sock->path_len);
        total += sock->path_len + (sock->is_abstract ? 0 : 1);
    }
    uint64_t copy_len = (*addrlen < total) ? *addrlen : total;
    memcpy(addr, &sun, copy_len);
    *addrlen = total;
    return 0;
}

int64_t unix_socket_getpeername(vfs_file_t *file, void *addr, uint64_t *addrlen) {
    return unix_socket_getsockname(file, addr, addrlen);
}

int64_t unix_socket_pair(int type, int protocol, vfs_file_t **out_a, vfs_file_t **out_b) {
    (void)protocol;
    int base_type = type & 0xFF;
    if (base_type != 1 /* SOCK_STREAM */ && base_type != 5 /* SOCK_SEQPACKET */) {
        return -EPROTONOSUPPORT;
    }

    unix_channel_t *chan = channel_alloc();
    unix_sock_t *sa = (unix_sock_t *)kmalloc(sizeof(unix_sock_t));
    unix_sock_t *sb = (unix_sock_t *)kmalloc(sizeof(unix_sock_t));
    if (!chan || !sa || !sb) {
        if (chan) kfree(chan);
        if (sa) kfree(sa);
        if (sb) kfree(sb);
        return -ENOMEM;
    }

    memset(sa, 0, sizeof(unix_sock_t));
    memset(sb, 0, sizeof(unix_sock_t));
    sa->state = UNIX_STATE_CONNECTED; sa->chan = chan; sa->is_side_a = true;
    sb->state = UNIX_STATE_CONNECTED; sb->chan = chan; sb->is_side_a = false;

    uint32_t fflags = O_RDWR | ((type & 04000 /* SOCK_NONBLOCK */) ? O_NONBLOCK : 0);
    vfs_file_t *fa = wrap_unix_sock_as_file(sa, fflags);
    vfs_file_t *fb = wrap_unix_sock_as_file(sb, fflags);
    if (!fa || !fb) {
        if (fa) vfs_close(fa); else { channel_release(chan, true); kfree(sa); }
        if (fb) vfs_close(fb); else { channel_release(chan, false); kfree(sb); }
        return -ENOMEM;
    }

    *out_a = fa;
    *out_b = fb;
    return 0;
}