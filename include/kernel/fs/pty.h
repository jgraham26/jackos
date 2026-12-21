#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "fs/vfs.h"
#include "fs/devfs.h"      /* For struct termios (move/include whichever header defines it) */
#include "sched/spinlock.h"

#define PTY_BUF_SIZE 4096
#define MAX_PTYS     16

typedef struct {
    uint8_t  data[PTY_BUF_SIZE];
    uint32_t head;
    uint32_t tail;
    uint32_t count;
} pty_ring_t;

typedef struct {
    uint32_t id;
    bool     in_use;
    bool     locked;          /* Starts true; cleared by TIOCSPTLCK(0) */
    int      master_open;
    int      slave_open;
    spinlock_t lock;

    pty_ring_t m2s;           /* Master writes, slave reads (keyboard input) */
    pty_ring_t s2m;           /* Slave writes, master reads (terminal output) */

    /* Termios + window size (TIOCGWINSZ / TIOCSWINSZ) */
    struct termios termios;
    uint16_t ws_row;
    uint16_t ws_col;
    uint16_t ws_xpixel;
    uint16_t ws_ypixel;

    vfs_node_t *master_node;
    vfs_node_t *slave_node;

    int32_t fg_pgid;
} pty_t;

void pty_init(void);
bool pty_is_master(vfs_file_t *f);
bool pty_is_slave(vfs_file_t *f);
bool pty_has_data(vfs_file_t *f);
vfs_node_t *pty_open_ptmx(void);
vfs_node_t *pty_lookup_pts(const char *name);
int pty_get_active_id(uint64_t index, uint32_t *out_id);