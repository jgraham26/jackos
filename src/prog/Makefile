CC      := x86_64-jackos-gcc
LD      := x86_64-jackos-ld
ASM     := nasm

SYSROOT := $(abspath root)
CFLAGS  := -O2 --sysroot=$(SYSROOT) -fno-pie
LDFLAGS := --sysroot=$(SYSROOT) -no-pie -Wl,--dynamic-linker,/lib/ld-musl-x86_64.so.1

XORG_SYSROOT := /home/jack/src/jackos_cross/root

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
	@printf "%s\n" "/usr/bin/busybox --install -s /usr/bin" > $(SYSROOT)/etc/profile

init: musl
	$(CC) -o $(SYSROOT)/bin/init init/main.c $(CFLAGS) $(LDFLAGS)

hello: musl 
	$(CC) -o $(SYSROOT)/bin/hello hello/hello.c $(CFLAGS) $(LDFLAGS)

rootfs: musl busybox init tcc xorg
	cp busybox/busybox $(SYSROOT)/usr/bin/busybox
	printf "nameserver 8.8.8.8\nnameserver 1.1.1.1" > $(SYSROOT)/etc/resolv.conf
	echo "127.0.0.1 localhost" > $(SYSROOT)/etc/hosts

clean:
	rm -rf $(SYSROOT)
	$(MAKE) -C busybox 
	
xorg:
	@mkdir -pv $(SYSROOT)/usr/bin $(SYSROOT)/usr/lib/xorg/modules $(SYSROOT)/etc/X11
	@mkdir -pv $(SYSROOT)/tmp/.X11-unix $(SYSROOT)/var/{log,lib/xkb} $(SYSROOT)/usr/share/X11
	@cp $(XORG_SYSROOT)/usr/bin/Xorg $(SYSROOT)/usr/bin/ -v
	@cp -av $(XORG_SYSROOT)/usr/lib/xorg/modules/. $(SYSROOT)/usr/lib/xorg/modules
	@cp -av $(XORG_SYSROOT)/usr/lib/libxcvt.so* $(SYSROOT)/usr/lib
	@cp -avL /usr/share/X11/xkb $(SYSROOT)/usr/share/X11
	@cp -v $(XORG_SYSROOT)/usr/bin/xkbcomp $(SYSROOT)/usr/bin
	@cp -v $(XORG_SYSROOT)/usr/lib/xorg/modules/input/mouse_drv.so $(SYSROOT)/usr/lib/xorg/modules/input/
	@cp -v $(XORG_SYSROOT)/usr/lib/xorg/modules/input/kbd_drv.so   $(SYSROOT)/usr/lib/xorg/modules/input/
	@cp -v $(XORG_SYSROOT)/usr/bin/xeyes  $(SYSROOT)/usr/bin/
	@cp -v $(XORG_SYSROOT)/usr/bin/xclock $(SYSROOT)/usr/bin/
	@cp -av $(XORG_SYSROOT)/usr/lib/libXext.so*    $(SYSROOT)/usr/lib/
	@cp -av $(XORG_SYSROOT)/usr/lib/libXi.so*      $(SYSROOT)/usr/lib/
	@cp -av $(XORG_SYSROOT)/usr/lib/libXfixes.so*  $(SYSROOT)/usr/lib/
	@cp -av $(XORG_SYSROOT)/usr/lib/libICE.so*     $(SYSROOT)/usr/lib/
	@cp -av $(XORG_SYSROOT)/usr/lib/libSM.so*      $(SYSROOT)/usr/lib/
	@cp -av $(XORG_SYSROOT)/usr/lib/libXt.so*      $(SYSROOT)/usr/lib/
	@cp -av $(XORG_SYSROOT)/usr/lib/libXmu.so*     $(SYSROOT)/usr/lib/
	@cp -av $(XORG_SYSROOT)/usr/lib/libXrender.so* $(SYSROOT)/usr/lib/
	@cp -av $(XORG_SYSROOT)/usr/lib/libXpm.so*     $(SYSROOT)/usr/lib/
	@cp -av $(XORG_SYSROOT)/usr/lib/libXaw7.so*    $(SYSROOT)/usr/lib/
	@cp -v $(XORG_SYSROOT)/usr/bin/xinit $(SYSROOT)/usr/bin/
	@cp -v $(XORG_SYSROOT)/usr/bin/startx $(SYSROOT)/usr/bin/
	@cp -av $(XORG_SYSROOT)/usr/lib/libXaw.so.7* $(SYSROOT)/usr/lib/
	@cp -v $(XORG_SYSROOT)/usr/bin/xterm $(SYSROOT)/usr/bin/
	@cp -av $(XORG_SYSROOT)/usr/lib/libncursesw.so* $(SYSROOT)/usr/lib
	@cp -v $(XORG_SYSROOT)/usr/bin/dwm $(SYSROOT)/usr/bin
	@mkdir -p $(SYSROOT)/etc/X11/xinit
	@printf '%s\n' \
		'Section "ServerFlags"' \
		'    Option "AutoAddDevices" "false"' \
		'    Option "AutoEnableDevices" "false"' \
		'    Option "AllowEmptyInput" "true"' \
		'EndSection' \
		'' \
		'Section "Device"' \
		'    Identifier "FBDev"' \
		'    Driver "fbdev"' \
		'    Option "fbdev" "/dev/fb0"' \
		'EndSection' \
		'' \
		'Section "Screen"' \
		'    Identifier "Screen0"' \
		'    Device "FBDev"' \
		'EndSection' \
		'' \
		'Section "ServerLayout"' \
		'    Identifier  "DefaultLayout"' \
		'    Screen      "Screen0"' \
		'    InputDevice "Mouse0"    "CorePointer"' \
		'    InputDevice "Keyboard0" "CoreKeyboard"' \
		'EndSection' \
		'' \
		'Section "InputDevice"' \
		'    Identifier   "Mouse0"' \
		'    Driver       "mouse"' \
		'    Option       "Protocol" "PS/2"' \
		'    Option       "Device"   "/dev/input/mice"' \
		'    Option       "ZAxisMapping" "4 5"' \
		'EndSection' \
		'' \
		'Section "InputDevice"' \
		'    Identifier   "Keyboard0"' \
		'    Driver       "kbd"' \
		'    Option       "Device" "/dev/tty1"' \
		'EndSection' > $(SYSROOT)/etc/X11/xorg.conf > xorg.conf > $(SYSROOT)/etc/X11/xorg.conf