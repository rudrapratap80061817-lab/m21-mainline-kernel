#!/bin/bash
set -e
sudo apt-get update -qq
sudo apt-get install -y -qq qemu-system-arm device-tree-compiler busybox-static cpio

echo "=== [DTB AUDIT] COMPILED M21 DTB SCSC & USB ==="
dtc -I dtb -O dts -o /tmp/m21_out.dts linux/arch/arm64/boot/dts/exynos/exynos9611-m21.dtb 2>/dev/null
grep -nE -A 14 "wlbt_rmem@|scsc_wifibt@|dr_mode" /tmp/m21_out.dts | head -n 65 || true

echo "=== [QEMU] BUILDING VIRTUAL DTB WITH SCSC_WIFIBT + WLBT_RMEM ==="
qemu-system-aarch64 -M virt,dumpdtb=/tmp/virt.dtb -cpu cortex-a53 -m 1024 -nographic
dtc -I dtb -O dts -o /tmp/virt.dts /tmp/virt.dtb 2>/dev/null

python3 - << 'PYEOF'
dts = open("/tmp/virt.dts").read()
inject = """
    reserved-memory {
        #address-cells = <0x02>;
        #size-cells = <0x02>;
        ranges;
        wlbt_rmem: wlbt_rmem@70000000 {
            compatible = "exynos,wifibt_if";
            reg = <0x00 0x70000000 0x00 0x1000000>;
            no-map;
        };
        scsc_mmio_rsv: scsc_mmio_rsv@71000000 {
            reg = <0x00 0x71000000 0x00 0x100000>;
            no-map;
        };
    };
    pmu_system_controller: syscon@71010000 { compatible = "syscon"; reg = <0x00 0x71010000 0x00 0x10000>; };
    baaw_p_wlbt: syscon@71020000 { compatible = "syscon"; reg = <0x00 0x71020000 0x00 0x10000>; };
    dbus_baaw: syscon@71030000 { compatible = "syscon"; reg = <0x00 0x71030000 0x00 0x10000>; };
    pbus_baaw: syscon@71040000 { compatible = "syscon"; reg = <0x00 0x71040000 0x00 0x10000>; };
    wlbt_remap: syscon@71050000 { compatible = "syscon"; reg = <0x00 0x71050000 0x00 0x10000>; };
    boot_cfg: syscon@71060000 { compatible = "syscon"; reg = <0x00 0x71060000 0x00 0x10000>; };
    scsc_wifibt@71000000 {
        compatible = "samsung,scsc_wifibt";
        reg = <0x00 0x71000000 0x00 0x10000>;
        interrupts = <0x00 0x28 0x04>, <0x00 0x29 0x04>, <0x00 0x2a 0x04>, <0x00 0x2b 0x04>, <0x00 0x2c 0x04>;
        memory-region = <&wlbt_rmem>;
        sharedmem-base = <0x70000000>;
        sharedmem-size = <0x1000000>;
        samsung,syscon-phandle = <&pmu_system_controller>;
        samsung,baaw_p_wlbt-syscon-phandle = <&baaw_p_wlbt>;
        samsung,dbus_baaw-syscon-phandle = <&dbus_baaw>;
        samsung,pbus_baaw-syscon-phandle = <&pbus_baaw>;
        samsung,wlbt_remap-syscon-phandle = <&wlbt_remap>;
        samsung,boot_cfg-syscon-phandle = <&boot_cfg>;
        status = "okay";
    };
"""
idx = dts.rfind("};")
open("/tmp/virt.dts", "w").write(dts[:idx] + inject + "\n};\n")
PYEOF
dtc -I dts -O dtb -o /tmp/virt-m21.dtb /tmp/virt.dts 2>/dev/null

rm -rf /tmp/initrd && mkdir -p /tmp/initrd/bin /tmp/initrd/proc /tmp/initrd/sys /tmp/initrd/dev
cp /bin/busybox /tmp/initrd/bin/busybox
for cmd in sh mount dmesg grep ip ls cat poweroff sleep tail; do
  ln -s busybox /tmp/initrd/bin/$cmd
done

cat << 'INITEOF' > /tmp/initrd/init
#!/bin/sh
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev 2>/dev/null || true
sleep 2
echo "=== [QEMU] KERNEL ==="
cat /proc/version
echo "=== [QEMU] SCSC / WLBT / SLSI / WLAN DMESG ==="
dmesg | grep -iE "scsc|wlbt|mif|mx140|slsi|wlan|wifibt|reserved|BUG|Oops|Call trace|panic|failed" | tail -n 120
echo "=== [QEMU] IP LINK ==="
ip link show
echo "=== [QEMU] SYSFS SCSC ==="
ls -la /sys/bus/platform/devices/ | grep -iE "scsc|wifibt" || true
ls -la /sys/class/net/ || true
echo "=== [QEMU] DONE ==="
poweroff -f
INITEOF
chmod +x /tmp/initrd/init
(cd /tmp/initrd && find . | cpio -H newc -o 2>/dev/null | gzip > /tmp/initrd.cpio.gz)

echo "=== [QEMU] BOOTING COMPILED 7.4 KERNEL ==="
timeout 45 qemu-system-aarch64 -M virt -cpu cortex-a53 -m 1024 -nographic -no-reboot \
  -kernel linux/arch/arm64/boot/Image \
  -dtb /tmp/virt-m21.dtb \
  -initrd /tmp/initrd.cpio.gz \
  -append "console=ttyAMA0 earlycon=pl011,0x09000000 rdinit=/init loglevel=7" || true
