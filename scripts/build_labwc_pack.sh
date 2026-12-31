#!/usr/bin/env bash
set -euo pipefail
sudo apt-get update -qq
sudo apt-get install -y -qq qemu-user-static binfmt-support libarchive-tools
sudo mkdir -p /tmp/alarm
curl -fsSL http://os.archlinuxarm.org/os/ArchLinuxARM-aarch64-latest.tar.gz | sudo bsdtar -xpf - -C /tmp/alarm
sudo cp /usr/bin/qemu-aarch64-static /tmp/alarm/usr/bin/
sudo rm -f /tmp/alarm/etc/resolv.conf
printf "nameserver 1.1.1.1\nnameserver 8.8.8.8\n" | sudo tee /tmp/alarm/etc/resolv.conf
sudo mount --bind /dev /tmp/alarm/dev
sudo mount -t proc proc /tmp/alarm/proc
sudo mount -t sysfs sys /tmp/alarm/sys

cat << 'CHROOT' | sudo tee /tmp/alarm/tmp/make_pack.sh > /dev/null
#!/bin/bash
set -euo pipefail
sed -i 's/^CheckSpace/#CheckSpace/' /etc/pacman.conf
sed -i '/^\[options\]/a DisableSandbox' /etc/pacman.conf
pacman-key --init
pacman-key --populate archlinuxarm
find /usr /etc -mindepth 1 \( -type f -o -type l \) | sed 's|^/||' | sort > /tmp/before.txt
pacman -Sy --noconfirm --overwrite '*' labwc foot waybar swaybg wlr-randr wofi seatd ttf-dejavu xorg-xwayland

mkdir -p /root/.config/labwc /root/.config/waybar /etc/systemd/system/multi-user.target.wants

cat > /root/.config/labwc/autostart << 'EOF'
OUT=$(wlr-randr 2>/dev/null | awk '/^[^ ]/{print $1; exit}')
[ -n "$OUT" ] && wlr-randr --output "$OUT" --transform 270 --scale 1.5
[ -f /usr/share/m21-wallpaper.png ] && swaybg -i /usr/share/m21-wallpaper.png -m fill >/dev/null 2>&1 &
waybar >/dev/null 2>&1 &
EOF
chmod +x /root/.config/labwc/autostart

cat > /root/.config/labwc/rc.xml << 'EOF'
<?xml version="1.0"?>
<labwc_config>
  <desktops number="4" />
  <theme>
    <cornerRadius>10</cornerRadius>
    <font name="DejaVu Sans" size="12" />
  </theme>
  <windowSwitcher show="yes" preview="yes" />
</labwc_config>
EOF

cat > /root/.config/waybar/config.jsonc << 'EOF'
{
  "layer": "top",
  "position": "bottom",
  "height": 44,
  "modules-left": ["custom/apps", "custom/chrome", "custom/files", "custom/term", "custom/notes"],
  "modules-center": ["wlr/taskbar"],
  "modules-right": ["cpu", "memory", "clock", "custom/power"],
  "custom/apps": { "format": " APPS ", "on-click": "wofi --show drun" },
  "custom/chrome": { "format": " CHROME ", "on-click": "chromium --ozone-platform=wayland --no-sandbox --force-device-scale-factor=1.5 &" },
  "custom/files": { "format": " FILES ", "on-click": "thunar &" },
  "custom/term": { "format": " TERM ", "on-click": "foot &" },
  "custom/notes": { "format": " NOTES ", "on-click": "mousepad &" },
  "wlr/taskbar": { "format": "{title:.14}", "on-click": "activate", "on-click-middle": "close" },
  "cpu": { "format": "CPU {usage}%" },
  "memory": { "format": "RAM {percentage}%" },
  "clock": { "format": "{:%H:%M}" },
  "custom/power": { "format": " PWR ", "on-click": "systemctl poweroff" }
}
EOF

cat > /root/.config/waybar/style.css << 'EOF'
* { font-family: "DejaVu Sans"; font-size: 14px; font-weight: bold; border: none; }
window#waybar { background: rgba(12, 16, 24, 0.88); color: #eef4ff; }
#custom-apps, #custom-chrome, #custom-files, #custom-term, #custom-notes, #custom-power {
  padding: 4px 12px; margin: 4px 3px; border-radius: 10px; background: rgba(255,255,255,0.12); color: #ffffff;
}
#custom-power { background: rgba(220,50,50,0.75); }
#taskbar button { padding: 4px 10px; margin: 4px 2px; border-radius: 8px; background: rgba(255,255,255,0.08); color: #dde6f5; }
#taskbar button.active { background: rgba(70,150,255,0.55); color: #ffffff; }
#cpu, #memory, #clock { padding: 0 10px; color: #b8d0ff; }
EOF

cat > /etc/systemd/system/m21-labwc.service << 'EOF'
[Unit]
Description=M21 Labwc Max-Speed Wayland Desktop
After=systemd-user-sessions.service seatd.service
Wants=seatd.service

[Service]
Type=simple
User=root
WorkingDirectory=/root
TTYPath=/dev/tty1
StandardInput=tty
StandardOutput=journal
StandardError=journal
TTYReset=yes
TTYVHangup=yes
Nice=-10
IOSchedulingClass=best-effort
IOSchedulingPriority=0
Environment=HOME=/root
Environment=XDG_RUNTIME_DIR=/tmp/xdg-root
Environment=WLR_DRM_DEVICES=/dev/dri/card0
Environment=WLR_RENDERER=gles2
Environment=WLR_NO_HARDWARE_CURSORS=1
Environment=LIBSEAT_BACKEND=seatd
ExecStartPre=-/bin/sh -c "mkdir -p /tmp/xdg-root && chmod 700 /tmp/xdg-root && for g in /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor; do echo performance > $g 2>/dev/null; done"
ExecStart=/usr/bin/labwc
Restart=always
RestartSec=1

[Install]
WantedBy=multi-user.target
EOF

ln -sf /usr/lib/systemd/system/seatd.service /etc/systemd/system/multi-user.target.wants/seatd.service
ln -sf /etc/systemd/system/m21-labwc.service /etc/systemd/system/multi-user.target.wants/m21-labwc.service

find /usr /etc /root/.config -mindepth 1 \( -type f -o -type l \) | sed 's|^/||' | sort > /tmp/after.txt
comm -13 /tmp/before.txt /tmp/after.txt > /tmp/new_files.txt
tar -czf /m21-labwc-pack.tar.gz -C / --no-recursion -T /tmp/new_files.txt
ls -lh /m21-labwc-pack.tar.gz
CHROOT

sudo chmod +x /tmp/alarm/tmp/make_pack.sh
sudo chroot /tmp/alarm /tmp/make_pack.sh
sudo cp /tmp/alarm/m21-labwc-pack.tar.gz ./m21-labwc-pack.tar.gz
