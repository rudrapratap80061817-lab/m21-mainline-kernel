#!/bin/bash
set -euo pipefail
cd /build
sed -i 's/^CheckSpace/#CheckSpace/' /etc/pacman.conf
grep -q '^DisableSandbox' /etc/pacman.conf || sed -i '/^\[options\]/a DisableSandbox' /etc/pacman.conf
pacman-key --init
pacman-key --populate archlinuxarm
pacman -Sy --noconfirm --needed gcc pkgconf wayland wayland-protocols wlr-protocols libdrm mesa libevdev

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

rm -rf /var/cache/pacman/pkg/*
pacman -Sw --noconfirm --needed   dolphin konsole kate gwenview okular ark spectacle vlc   systemsettings plasma-nm bluedevil plasma-pa plasma-systemmonitor   kinfocenter partitionmanager discover kwalletmanager   breeze-icons qt6-wayland qt5-wayland   networkmanager wpa_supplicant rfkill nm-connection-editor   bluez bluez-utils blueman   pipewire pipewire-pulse wireplumber pavucontrol   wdisplays grim slurp wofi
tar -czf /build/m21-kde-apps-pack.tar.gz -C /var/cache/pacman/pkg .
ls -lh /build/m21-kde-apps-pack.tar.gz
ls -lh /build/m21-liquid-os-wl
