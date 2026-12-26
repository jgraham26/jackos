#pragma once

#include <stdint.h>
#include <stddef.h>

#include "fs/stat.h"

#define SYS_READ         0
#define SYS_WRITE        1
#define SYS_OPEN         2
#define SYS_CLOSE       3
#define SYS_STAT        4
#define SYS_FSTAT       5
#define SYS_LSTAT       6
#define SYS_POLL   7
#define SYS_LSEEK  8
#define SYS_MMAP        9
#define SYS_MPROTECT    10
#define SYS_MUNMAP      11
#define SYS_BRK          12
#define SYS_RT_SIGACTION 13
#define SYS_RT_SIGPROCMASK 14
#define SYS_RT_SIGRETURN 15
#define SYS_IOCTL 16
#define SYS_READV  19
#define SYS_WRITEV 20
#define SYS_ACCESS 21
#define SYS_PIPE 22
#define SYS_SELECT 23
#define SYS_SCHED_YIELD  24
#define SYS_DUP   32
#define SYS_DUP2  33
#define SYS_NANOSLEEP    35
#define SYS_GETITIMER 36
#define SYS_SETITIMER 38
#define SYS_GETPID   39
#define SYS_SOCKET 41
#define SYS_CONNECT 42
#define SYS_ACCEPT 43
#define SYS_SENDTO 44
#define SYS_RECVFROM 45
#define SYS_SENDMSG 46
#define SYS_RECVMSG 47
#define SYS_SHUTDOWN 48
#define SYS_BIND 49
#define SYS_LISTEN 50
#define SYS_GETSOCKNAME 51
#define SYS_GETPEERNAME 52
#define SYS_SOCKETPAIR 53
#define SYS_SETSOCKOPT 54
#define SYS_GETSOCKOPT 55
#define SYS_CLONE 56
#define SYS_FORK 57
#define SYS_VFORK   58
#define SYS_EXECVE 59
#define SYS_EXIT         60
#define SYS_WAIT4 61
#define SYS_KILL         62
#define SYS_UNAME 63
#define SYS_FCNTL 72
#define SYS_TRUNCATE   76
#define SYS_FTRUNCATE  77
#define SYS_GETCWD 79
#define SYS_CHDIR  80
#define SYS_RENAME     82
#define SYS_MKDIR      83
#define SYS_RMDIR      84
#define SYS_LINK       86
#define SYS_UNLINK     87
#define SYS_SYMLINK    88
#define SYS_READLINK   89
#define SYS_CHMOD      90
#define SYS_FCHMOD     91
#define SYS_CHOWN      92
#define SYS_UMASK     95
#define SYS_GETTIMEOFDAY 96
#define SYS_GETRLIMIT 97
#define SYS_GETRUSAGE 98
#define SYS_SYSINFO 99
#define SYS_GETUID   102
#define SYS_SYSLOG 103
#define SYS_GETGID   104
#define SYS_SETUID 105
#define SYS_SETGID 106
#define SYS_GETEUID  107
#define SYS_GETEGID  108
#define SYS_SETPGID 109
#define SYS_GETPPID  110
#define SYS_GETPGRP 111
#define SYS_SETSID  112
#define SYS_SETRESUID 117
#define SYS_SETRESGID 119
#define SYS_GETPGID 121
#define SYS_GETSID 124
#define SYS_RT_SIGSUSPEND 130
#define SYS_MKNOD 133
#define SYS_SETPRIORITY 141
#define SYS_ARCH_PRCTL 158
#define SYS_SYNC 162
#define SYS_MOUNT   165
#define SYS_UMOUNT2 166
#define SYS_REBOOT 169
#define SYS_GETTID   186
#define SYS_TKILL 200
#define SYS_FUTEX 202
#define SYS_EPOLL_CREATE  213
#define SYS_GETDENTS64  217
#define SYS_SET_TID_ADDRESS 218
#define SYS_CLOCK_GETTIME   228
#define SYS_CLOCK_GETRES    229
#define SYS_EXIT_GROUP   231
#define SYS_EPOLL_WAIT    232
#define SYS_EPOLL_CTL     233
#define SYS_TGKILL  234
#define SYS_MKDIRAT    258
#define SYS_NEWFSTATAT  262
#define SYS_UNLINKAT   263
#define SYS_RENAMEAT   264
#define SYS_SYMLINKAT  266
#define SYS_READLINKAT  267
#define SYS_FACCESSAT 269
#define SYS_PPOLL  271
#define SYS_EPOLL_PWAIT   281
#define SYS_ACCEPT4 288
#define SYS_EPOLL_CREATE1 291
#define SYS_DUP3  292
#define SYS_PIPE2 293
#define SYS_PRLIMIT64 302
#define SYS_MEMBARRIER 324

#define AT_REMOVEDIR   0x200

#define ARCH_SET_GS 0x1001
#define ARCH_SET_FS 0x1002
#define ARCH_GET_FS 0x1003
#define ARCH_GET_GS 0x1004

#define CLOCK_REALTIME           0
#define CLOCK_MONOTONIC          1
#define CLOCK_PROCESS_CPUTIME_ID 2
#define CLOCK_THREAD_CPUTIME_ID  3
#define CLOCK_MONOTONIC_RAW      4
#define CLOCK_REALTIME_COARSE    5
#define CLOCK_MONOTONIC_COARSE   6
#define CLOCK_BOOTTIME           7


#define F_DUPFD            0
#define F_GETFD            1
#define F_SETFD            2
#define F_GETFL            3
#define F_SETFL            4
#define F_DUPFD_CLOEXEC    1030

#define F_OK 0
#define X_OK 1
#define W_OK 2
#define R_OK 4

#define AT_FDCWD            -100
#define AT_SYMLINK_NOFOLLOW 0x100
#define AT_EACCESS          0x200

#define FD_CLOEXEC         1

#define POLLIN     0x0001
#define POLLOUT    0x0004
#define POLLERR    0x0008
#define POLLHUP    0x0010
#define POLLNVAL   0x0020

#define SEEK_SET   0
#define SEEK_CUR   1
#define SEEK_END   2

#define SYSLOG_ACTION_CLOSE          0
#define SYSLOG_ACTION_OPEN           1
#define SYSLOG_ACTION_READ           2
#define SYSLOG_ACTION_READ_ALL       3
#define SYSLOG_ACTION_READ_CLEAR     4
#define SYSLOG_ACTION_CLEAR          5
#define SYSLOG_ACTION_CONSOLE_OFF    6
#define SYSLOG_ACTION_CONSOLE_ON     7
#define SYSLOG_ACTION_CONSOLE_LEVEL  8
#define SYSLOG_ACTION_SIZE_UNREAD    9
#define SYSLOG_ACTION_SIZE_BUFFER    10



void syscall_init();

extern uint64_t g_syscall_kernel_rsp;
extern uint64_t g_syscall_user_rsp;

typedef struct iovec {
    void  *iov_base;    /* Starting address */
    size_t iov_len;     /* Number of bytes to transfer */
} iovec_t;

struct linux_pollfd {
    int   fd;
    short events;
    short revents;
};

#define UIO_MAXIOV 1024

struct linux_utsname {
    char sysname[65];
    char nodename[65];
    char release[65];
    char version[65];
    char machine[65];
    char domainname[65];
};

struct linux_sysinfo {
    int64_t  uptime;
    uint64_t loads[3];
    uint64_t totalram;
    uint64_t freeram;
    uint64_t sharedram;
    uint64_t bufferram;
    uint64_t totalswap;
    uint64_t freeswap;
    uint16_t procs;
    uint16_t pad;
    uint64_t totalhigh;
    uint64_t freehigh;
    uint32_t mem_unit;
    char _f[20 - 2 * sizeof(uint64_t) - sizeof(uint32_t)];
};

typedef struct {
    struct linux_timeval ru_utime;
    struct linux_timeval ru_stime;
    int64_t ru_maxrss;
    int64_t ru_ixrss;
    int64_t ru_idrss;
    int64_t ru_isrss;
    int64_t ru_minflt;
    int64_t ru_majflt;
    int64_t ru_nswap;
    int64_t ru_inblock;
    int64_t ru_oublock;
    int64_t ru_msgsnd;
    int64_t ru_msgrcv;
    int64_t ru_nsignals;
    int64_t ru_nvcsw;
    int64_t ru_nivcsw;
} linux_rusage_t;

struct k_timeval {
    int64_t tv_sec;
    int64_t tv_usec;
};

struct k_itimerval {
    struct k_timeval it_interval; /* Next value (reload period) */
    struct k_timeval it_value;    /* Current value (time until next expiration) */
};

int copy_to_user(void *udst, const void *ksrc, size_t len);
int copy_from_user(void *kdst, const void *usrc, size_t len);
int64_t sys_close(int fd);

#define EPOLL_CTL_ADD 1
#define EPOLL_CTL_DEL 2
#define EPOLL_CTL_MOD 3

#define EPOLLIN   0x001
#define EPOLLPRI  0x002
#define EPOLLOUT  0x004
#define EPOLLERR  0x008
#define EPOLLHUP  0x010
#define EPOLLRDHUP 0x2000
#define EPOLLET   (1u << 31)
#define EPOLLONESHOT (1u << 30)

#define EPOLL_CLOEXEC   02000000
#define MAX_EPOLL_ITEMS 128

typedef union epoll_data {
    void    *ptr;
    int      fd;
    uint32_t u32;
    uint64_t u64;
} epoll_data_t;

struct epoll_event {
    uint32_t     events;
    epoll_data_t data;
} __attribute__((packed));

typedef struct {
    int in_use;
    int fd;
    struct epoll_event ev;
} epoll_item_t;

typedef struct {
    epoll_item_t items[MAX_EPOLL_ITEMS];
} epoll_instance_t;

#define FD_SETSIZE 1024
typedef struct {
    uint64_t fds_bits[FD_SETSIZE / 64];
} linux_fd_set_t;

#define CLONE_VM             0x00000100
#define CLONE_FS             0x00000200
#define CLONE_FILES          0x00000400
#define CLONE_SIGHAND        0x00000800
#define CLONE_THREAD         0x00010000
#define CLONE_SETTLS         0x00080000
#define CLONE_PARENT_SETTID  0x00100000
#define CLONE_CHILD_CLEARTID 0x00200000
#define CLONE_CHILD_SETTID   0x01000000

#define FUTEX_WAIT         0
#define FUTEX_WAKE         1
#define FUTEX_PRIVATE_FLAG 128