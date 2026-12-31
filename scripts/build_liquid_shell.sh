#!/bin/bash
set -euo pipefail
mkdir -p build_wl
wayland-scanner client-header /usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml build_wl/xdg-shell-client-protocol.h
wayland-scanner private-code /usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml build_wl/xdg-shell-client-protocol.c
wayland-scanner client-header /usr/share/wlr-protocols/unstable/wlr-layer-shell-unstable-v1.xml build_wl/wlr-layer-shell-unstable-v1-client-protocol.h
wayland-scanner private-code /usr/share/wlr-protocols/unstable/wlr-layer-shell-unstable-v1.xml build_wl/wlr-layer-shell-unstable-v1-client-protocol.c
wayland-scanner client-header /usr/share/wlr-protocols/unstable/wlr-foreign-toplevel-management-unstable-v1.xml build_wl/wlr-foreign-toplevel-management-unstable-v1-client-protocol.h
wayland-scanner private-code /usr/share/wlr-protocols/unstable/wlr-foreign-toplevel-management-unstable-v1.xml build_wl/wlr-foreign-toplevel-management-unstable-v1-client-protocol.c
VK_XML="/usr/share/wlr-protocols/unstable/virtual-keyboard-unstable-v1.xml"
[ -f "$VK_XML" ] || VK_XML="liquid_shell/virtual-keyboard-unstable-v1.xml"
wayland-scanner client-header "$VK_XML" build_wl/virtual-keyboard-unstable-v1-client-protocol.h
wayland-scanner private-code "$VK_XML" build_wl/virtual-keyboard-unstable-v1-client-protocol.c
gcc -O3 -march=armv8-a -Ibuild_wl \
  liquid_os/m21_liquid_os.c \
  build_wl/xdg-shell-client-protocol.c \
  build_wl/wlr-layer-shell-unstable-v1-client-protocol.c \
  build_wl/wlr-foreign-toplevel-management-unstable-v1-client-protocol.c \
  build_wl/virtual-keyboard-unstable-v1-client-protocol.c \
  -o build_wl/m21-liquid-os-wl \
  -lwayland-client -ldrm -lgbm -lEGL -lGLESv2 -levdev -lm -lpthread
./build_wl/m21-liquid-os-wl --self-test
pacman --noconfirm -S --needed galculator lxtask
tar -czf build_wl/m21-apps-extra.tar.gz -C / \
  usr/bin/galculator usr/bin/lxtask \
  usr/share/galculator usr/share/applications/galculator.desktop \
  usr/share/applications/lxtask.desktop 2>/dev/null || \
tar -czf build_wl/m21-apps-extra.tar.gz -C / usr/bin/galculator usr/bin/lxtask
ls -lh build_wl/m21-liquid-os-wl build_wl/m21-apps-extra.tar.gz
