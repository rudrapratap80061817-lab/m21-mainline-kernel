#!/bin/bash
set -euo pipefail
sed -i 's/^CheckSpace/#CheckSpace/' /etc/pacman.conf
sed -i '/^\[options\]/a DisableSandbox' /etc/pacman.conf
pacman-key --init
pacman-key --populate archlinuxarm
pacman -Sy --noconfirm gcc linux-api-headers libdrm mesa libevdev wayland wayland-protocols wlr-protocols
cd /build
wayland-scanner client-header /usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml xdg-shell-client-protocol.h
wayland-scanner private-code /usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml xdg-shell-client-protocol.c
wayland-scanner client-header /usr/share/wlr-protocols/unstable/wlr-layer-shell-unstable-v1.xml wlr-layer-shell-unstable-v1-client-protocol.h
wayland-scanner private-code /usr/share/wlr-protocols/unstable/wlr-layer-shell-unstable-v1.xml wlr-layer-shell-unstable-v1-client-protocol.c
gcc -O2 -Wall -Wno-unused-parameter -I/build -I/usr/include/libdrm -I/usr/include/libevdev-1.0 \
  -o /build/m21-liquid-os-wl \
  /build/m21_liquid_os.c \
  /build/xdg-shell-client-protocol.c \
  /build/wlr-layer-shell-unstable-v1-client-protocol.c \
  -lwayland-client -ldrm -lgbm -lEGL -lGLESv2 -levdev -lm -lutil
/build/m21-liquid-os-wl --self-test
ls -lh /build/m21-liquid-os-wl
