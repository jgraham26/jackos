cmd_networking/libiproute/ll_types.o := x86_64-jackos-gcc -Wp,-MD,networking/libiproute/.ll_types.o.d  -std=gnu99 -Iinclude -Ilibbb  -include include/autoconf.h -D_GNU_SOURCE -DNDEBUG  -DBB_VER='"1.36.1"' -malign-data=abi -Wall -Wshadow -Wwrite-strings -Wundef -Wstrict-prototypes -Wunused -Wunused-parameter -Wunused-function -Wunused-value -Wmissing-prototypes -Wmissing-declarations -Wno-format-security -Wdeclaration-after-statement -Wold-style-definition -finline-limit=0 -fno-builtin-strlen -fomit-frame-pointer -ffunction-sections -fdata-sections -fno-guess-branch-probability -funsigned-char -static-libgcc -falign-functions=1 -falign-jumps=1 -falign-labels=1 -falign-loops=1 -fno-unwind-tables -fno-asynchronous-unwind-tables -fno-builtin-printf -Oz --sysroot="/home/jack/programming/jackos-v10/src/prog/root"    -DKBUILD_BASENAME='"ll_types"'  -DKBUILD_MODNAME='"ll_types"' -c -o networking/libiproute/ll_types.o networking/libiproute/ll_types.c

deps_networking/libiproute/ll_types.o := \
  networking/libiproute/ll_types.c \
    $(wildcard include/config/feature/ip/rare/protocols.h) \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/sys/socket.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/features.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/bits/alltypes.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/bits/socket.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/arpa/inet.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/netinet/in.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/inttypes.h \
  /usr/local/lib/gcc/x86_64-jackos/12.2.0/include/stdint.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/linux/if_arp.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/linux/netdevice.h \
    $(wildcard include/config/port/unknown.h) \
    $(wildcard include/config/port/10base2.h) \
    $(wildcard include/config/port/10baset.h) \
    $(wildcard include/config/port/aui.h) \
    $(wildcard include/config/port/100baset.h) \
    $(wildcard include/config/port/100basetx.h) \
    $(wildcard include/config/port/100basefx.h) \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/linux/if.h \
    $(wildcard include/config/get/iface.h) \
    $(wildcard include/config/get/proto.h) \
    $(wildcard include/config/iface/v35.h) \
    $(wildcard include/config/iface/v24.h) \
    $(wildcard include/config/iface/x21.h) \
    $(wildcard include/config/iface/t1.h) \
    $(wildcard include/config/iface/e1.h) \
    $(wildcard include/config/iface/sync/serial.h) \
    $(wildcard include/config/iface/x21d.h) \
    $(wildcard include/config/proto/hdlc.h) \
    $(wildcard include/config/proto/ppp.h) \
    $(wildcard include/config/proto/cisco.h) \
    $(wildcard include/config/proto/fr.h) \
    $(wildcard include/config/proto/fr/add/pvc.h) \
    $(wildcard include/config/proto/fr/del/pvc.h) \
    $(wildcard include/config/proto/x25.h) \
    $(wildcard include/config/proto/hdlc/eth.h) \
    $(wildcard include/config/proto/fr/add/eth/pvc.h) \
    $(wildcard include/config/proto/fr/del/eth/pvc.h) \
    $(wildcard include/config/proto/fr/pvc.h) \
    $(wildcard include/config/proto/fr/eth/pvc.h) \
    $(wildcard include/config/proto/raw.h) \
    $(wildcard include/config/oper/unknown.h) \
    $(wildcard include/config/oper/notpresent.h) \
    $(wildcard include/config/oper/down.h) \
    $(wildcard include/config/oper/lowerlayerdown.h) \
    $(wildcard include/config/oper/testing.h) \
    $(wildcard include/config/oper/dormant.h) \
    $(wildcard include/config/oper/up.h) \
    $(wildcard include/config/link/mode/default.h) \
    $(wildcard include/config/link/mode/dormant.h) \
    $(wildcard include/config/link/mode/testing.h) \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/linux/libc-compat.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/linux/types.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/asm/types.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/asm-generic/types.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/asm-generic/int-ll64.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/asm/bitsperlong.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/asm-generic/bitsperlong.h \
    $(wildcard include/config/64bit.h) \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/linux/posix_types.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/linux/stddef.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/asm/posix_types.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/asm/posix_types_64.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/asm-generic/posix_types.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/linux/socket.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/linux/hdlc/ioctl.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/linux/if_ether.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/linux/if_packet.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/asm/byteorder.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/linux/byteorder/little_endian.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/linux/swab.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/asm/swab.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/linux/if_link.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/linux/netlink.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/linux/const.h \
  include/libbb.h \
    $(wildcard include/config/feature/shadowpasswds.h) \
    $(wildcard include/config/use/bb/shadow.h) \
    $(wildcard include/config/selinux.h) \
    $(wildcard include/config/feature/utmp.h) \
    $(wildcard include/config/locale/support.h) \
    $(wildcard include/config/use/bb/pwd/grp.h) \
    $(wildcard include/config/lfs.h) \
    $(wildcard include/config/feature/buffers/go/on/stack.h) \
    $(wildcard include/config/feature/buffers/go/in/bss.h) \
    $(wildcard include/config/extra/cflags.h) \
    $(wildcard include/config/variable/arch/pagesize.h) \
    $(wildcard include/config/feature/verbose.h) \
    $(wildcard include/config/feature/etc/services.h) \
    $(wildcard include/config/feature/ipv6.h) \
    $(wildcard include/config/feature/seamless/xz.h) \
    $(wildcard include/config/feature/seamless/lzma.h) \
    $(wildcard include/config/feature/seamless/bz2.h) \
    $(wildcard include/config/feature/seamless/gz.h) \
    $(wildcard include/config/feature/seamless/z.h) \
    $(wildcard include/config/float/duration.h) \
    $(wildcard include/config/feature/check/names.h) \
    $(wildcard include/config/feature/prefer/applets.h) \
    $(wildcard include/config/long/opts.h) \
    $(wildcard include/config/feature/pidfile.h) \
    $(wildcard include/config/feature/syslog.h) \
    $(wildcard include/config/feature/syslog/info.h) \
    $(wildcard include/config/warn/simple/msg.h) \
    $(wildcard include/config/feature/individual.h) \
    $(wildcard include/config/shell/ash.h) \
    $(wildcard include/config/shell/hush.h) \
    $(wildcard include/config/echo.h) \
    $(wildcard include/config/sleep.h) \
    $(wildcard include/config/printf.h) \
    $(wildcard include/config/test.h) \
    $(wildcard include/config/test1.h) \
    $(wildcard include/config/test2.h) \
    $(wildcard include/config/kill.h) \
    $(wildcard include/config/killall.h) \
    $(wildcard include/config/killall5.h) \
    $(wildcard include/config/chown.h) \
    $(wildcard include/config/ls.h) \
    $(wildcard include/config/xxx.h) \
    $(wildcard include/config/route.h) \
    $(wildcard include/config/feature/hwib.h) \
    $(wildcard include/config/desktop.h) \
    $(wildcard include/config/feature/crond/d.h) \
    $(wildcard include/config/feature/setpriv/capabilities.h) \
    $(wildcard include/config/run/init.h) \
    $(wildcard include/config/feature/securetty.h) \
    $(wildcard include/config/pam.h) \
    $(wildcard include/config/use/bb/crypt.h) \
    $(wildcard include/config/feature/adduser/to/group.h) \
    $(wildcard include/config/feature/del/user/from/group.h) \
    $(wildcard include/config/ioctl/hex2str/error.h) \
    $(wildcard include/config/feature/editing.h) \
    $(wildcard include/config/feature/editing/history.h) \
    $(wildcard include/config/feature/tab/completion.h) \
    $(wildcard include/config/feature/username/completion.h) \
    $(wildcard include/config/feature/editing/fancy/prompt.h) \
    $(wildcard include/config/feature/editing/savehistory.h) \
    $(wildcard include/config/feature/editing/vi.h) \
    $(wildcard include/config/feature/editing/save/on/exit.h) \
    $(wildcard include/config/pmap.h) \
    $(wildcard include/config/feature/show/threads.h) \
    $(wildcard include/config/feature/ps/additional/columns.h) \
    $(wildcard include/config/feature/topmem.h) \
    $(wildcard include/config/feature/top/smp/process.h) \
    $(wildcard include/config/pgrep.h) \
    $(wildcard include/config/pkill.h) \
    $(wildcard include/config/pidof.h) \
    $(wildcard include/config/sestatus.h) \
    $(wildcard include/config/unicode/support.h) \
    $(wildcard include/config/feature/mtab/support.h) \
    $(wildcard include/config/feature/clean/up.h) \
    $(wildcard include/config/feature/devfs.h) \
  include/platform.h \
    $(wildcard include/config/werror.h) \
    $(wildcard include/config/big/endian.h) \
    $(wildcard include/config/little/endian.h) \
    $(wildcard include/config/nommu.h) \
  /usr/local/lib/gcc/x86_64-jackos/12.2.0/include-fixed/limits.h \
  /usr/local/lib/gcc/x86_64-jackos/12.2.0/include-fixed/syslimits.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/limits.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/bits/limits.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/byteswap.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/endian.h \
  /usr/local/lib/gcc/x86_64-jackos/12.2.0/include/stdbool.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/unistd.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/ctype.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/dirent.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/bits/dirent.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/errno.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/bits/errno.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/fcntl.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/bits/fcntl.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/netdb.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/setjmp.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/bits/setjmp.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/signal.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/bits/signal.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/paths.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/stdio.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/stdlib.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/alloca.h \
  /usr/local/lib/gcc/x86_64-jackos/12.2.0/include/stdarg.h \
  /usr/local/lib/gcc/x86_64-jackos/12.2.0/include/stddef.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/string.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/strings.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/libgen.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/poll.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/bits/poll.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/sys/ioctl.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/bits/ioctl.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/bits/ioctl_fix.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/sys/mman.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/bits/mman.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/sys/resource.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/sys/time.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/sys/select.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/bits/resource.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/sys/stat.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/bits/stat.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/sys/types.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/sys/sysmacros.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/sys/wait.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/termios.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/bits/termios.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/time.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/sys/param.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/pwd.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/grp.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/mntent.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/sys/statfs.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/sys/statvfs.h \
  /home/jack/programming/jackos-v10/src/prog/root/usr/include/bits/statfs.h \
  include/xatonum.h \
  networking/libiproute/rt_names.h \

networking/libiproute/ll_types.o: $(deps_networking/libiproute/ll_types.o)

$(deps_networking/libiproute/ll_types.o):
