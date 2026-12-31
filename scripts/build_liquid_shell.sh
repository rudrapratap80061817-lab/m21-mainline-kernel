#!/bin/bash
set -euo pipefail
cd /build
sed -i 's/^CheckSpace/#CheckSpace/' /etc/pacman.conf
grep -q '^DisableSandbox' /etc/pacman.conf || sed -i '/^\[options\]/a DisableSandbox' /etc/pacman.conf
pacman-key --init
pacman-key --populate archlinuxarm
pacman -Sy --noconfirm --needed gcc pkgconf wayland wayland-protocols wlr-protocols libdrm mesa libevdev galculator lxtask

wayland-scanner client-header /usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml xdg-shell-client-protocol.h
wayland-scanner private-code /usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml xdg-shell-client-protocol.c
wayland-scanner client-header /usr/share/wlr-protocols/unstable/wlr-layer-shell-unstable-v1.xml wlr-layer-shell-unstable-v1-client-protocol.h
wayland-scanner private-code /usr/share/wlr-protocols/unstable/wlr-layer-shell-unstable-v1.xml wlr-layer-shell-unstable-v1-client-protocol.c
wayland-scanner client-header /usr/share/wlr-protocols/unstable/wlr-foreign-toplevel-management-unstable-v1.xml wlr-foreign-toplevel-management-unstable-v1-client-protocol.h
wayland-scanner private-code /usr/share/wlr-protocols/unstable/wlr-foreign-toplevel-management-unstable-v1.xml wlr-foreign-toplevel-management-unstable-v1-client-protocol.c

VK_XML="/usr/share/wlr-protocols/unstable/virtual-keyboard-unstable-v1.xml"
[ -f "$VK_XML" ] || VK_XML="/build/virtual-keyboard-unstable-v1.xml"
wayland-scanner client-header "$VK_XML" virtual-keyboard-unstable-v1-client-protocol.h
wayland-scanner private-code "$VK_XML" virtual-keyboard-unstable-v1-client-protocol.c

gcc -O3 -march=armv8-a -I/build $(pkg-config --cflags libdrm libevdev) \
  m21_liquid_os.c \
  xdg-shell-client-protocol.c \
  wlr-layer-shell-unstable-v1-client-protocol.c \
  wlr-foreign-toplevel-management-unstable-v1-client-protocol.c \
  virtual-keyboard-unstable-v1-client-protocol.c \
  -o /build/m21-liquid-os-wl \
  -lwayland-client -ldrm -lgbm -lEGL -lGLESv2 -levdev -lm -lpthread

/build/m21-liquid-os-wl --self-test

tar -czf /build/m21-apps-extra.tar.gz -C / \
  usr/bin/galculator usr/bin/lxtask \
  usr/share/galculator usr/share/applications/galculator.desktop \
  usr/share/applications/lxtask.desktop 2>/dev/null || \
tar -czf /build/m21-apps-extra.tar.gz -C / usr/bin/galculator usr/bin/lxtask
ls -lh /build/m21-liquid-os-wl /build/m21-apps-extra.tar.gz
