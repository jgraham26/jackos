#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "fs/vfs.h"

#define AF_UNIX         1
#define AF_LOCAL        1
#define UNIX_PATH_MAX   108

struct sockaddr_un {
    uint16_t sun_family;
    char sun_path[UNIX_PATH_MAX];
};

int64_t unix_socket_create(int type, int protocol, vfs_file_t **out_file);
int64_t unix_socket_bind(vfs_file_t *file, const void *addr, uint64_t addrlen);
int64_t unix_socket_listen(vfs_file_t *file, int backlog);
int64_t unix_socket_accept(vfs_file_t *file, void *addr, uint64_t *addrlen, int flags, vfs_file_t **out_file);
int64_t unix_socket_connect(vfs_file_t *file, const void *addr, uint64_t addrlen);
int64_t unix_socket_sendto(vfs_file_t *file, const void *buf, size_t len, int flags, const void *dest_addr, uint64_t addrlen);
int64_t unix_socket_recvfrom(vfs_file_t *file, void *buf, size_t len, int flags, void *src_addr, uint64_t *addrlen);
int64_t unix_socket_shutdown(vfs_file_t *file, int how);
int64_t unix_socket_getsockname(vfs_file_t *file, void *addr, uint64_t *addrlen);
int64_t unix_socket_getpeername(vfs_file_t *file, void *addr, uint64_t *addrlen);
int64_t unix_socket_pair(int type, int protocol, vfs_file_t **out_a, vfs_file_t **out_b);

bool unix_is_socket_file(const vfs_file_t *file);
bool unix_socket_has_rx_data(const vfs_file_t *file);
bool unix_socket_can_write(const vfs_file_t *file);