#!/bin/bash
set -euo pipefail
sed -i 's/^CheckSpace/#CheckSpace/' /etc/pacman.conf
sed -i '/^\[options\]/a DisableSandbox' /etc/pacman.conf
pacman-key --init
pacman-key --populate archlinuxarm
pacman -Sy --noconfirm gcc linux-api-headers wayland wayland-protocols wlr-protocols libxkbcommon
cd /build
wayland-scanner client-header /usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml xdg-shell-client-protocol.h
wayland-scanner private-code /usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml xdg-shell-client-protocol.c
wayland-scanner client-header /usr/share/wlr-protocols/unstable/wlr-layer-shell-unstable-v1.xml wlr-layer-shell-unstable-v1-client-protocol.h
wayland-scanner private-code /usr/share/wlr-protocols/unstable/wlr-layer-shell-unstable-v1.xml wlr-layer-shell-unstable-v1-client-protocol.c
wayland-scanner client-header /build/virtual-keyboard-unstable-v1.xml virtual-keyboard-unstable-v1-client-protocol.h
wayland-scanner private-code /build/virtual-keyboard-unstable-v1.xml virtual-keyboard-unstable-v1-client-protocol.c
gcc -O2 -Wall -Wextra -Wno-unused-parameter \
  -o /build/m21-liquid-shell \
  /build/m21_liquid_shell.c \
  /build/xdg-shell-client-protocol.c \
  /build/wlr-layer-shell-unstable-v1-client-protocol.c \
  /build/virtual-keyboard-unstable-v1-client-protocol.c \
  -lwayland-client -lxkbcommon -lm
ls -lh /build/m21-liquid-shell
