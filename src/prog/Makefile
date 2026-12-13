CC      := x86_64-jackos-gcc
LD      := x86_64-jackos-ld
ASM     := nasm

SYSROOT := $(abspath root)
CFLAGS  := -O2 --sysroot=$(SYSROOT) -fno-pie
LDFLAGS := --sysroot=$(SYSROOT) -no-pie -Wl,--dynamic-linker,/lib/ld-musl-x86_64.so.1

.PHONY: all clean musl busybox init rootfs hello

all: rootfs

musl:
	mkdir -p $(SYSROOT)/bin $(SYSROOT)/dev $(SYSROOT)/etc $(SYSROOT)/lib $(SYSROOT)/usr/bin
	$(MAKE) -C musl DESTDIR="$(SYSROOT)" install -j$$(nproc)
	cp -r linux_headers/include $(SYSROOT)/usr

tcc: musl
	mkdir -p $(SYSROOT)/usr/lib/tcc/include
	cp tcc/tcc $(SYSROOT)/usr/bin/tcc
	cp tcc/libtcc.a $(SYSROOT)/usr/lib/tcc/libtcc1.a
		cp tcc/libtcc.a $(SYSROOT)/usr/lib/libtcc1.a
	cp tcc/include/*.h $(SYSROOT)/usr/lib/tcc/include

busybox: musl
	$(MAKE) -C busybox -j$$(nproc)

init: musl
	$(CC) -o $(SYSROOT)/bin/init init/main.c $(CFLAGS) $(LDFLAGS)

hello: musl 
	$(CC) -o $(SYSROOT)/bin/hello hello/hello.c $(CFLAGS) $(LDFLAGS)

rootfs: musl busybox init tcc
	cp busybox/busybox $(SYSROOT)/usr/bin/busybox
	printf "nameserver 8.8.8.8\nnameserver 1.1.1.1" > $(SYSROOT)/etc/resolv.conf
	echo "127.0.0.1 localhost" > $(SYSROOT)/etc/hosts

clean:
	rm -rf $(SYSROOT)
	$(MAKE) -C busybox clean