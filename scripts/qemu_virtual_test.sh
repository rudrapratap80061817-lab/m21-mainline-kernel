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
        interrupts = <0x00 0x28 0x04>, <0x00 0x29 0x04>, <0x00 0x2a 0x04>, <0x00 0x2b 0x04>;
        interrupt-names = "MBOX", "ALIVE", "WDOG", "CFG_REQ";
        memory-region = <&wlbt_rmem>;
        sharedmem-base = <0x70000000>;
        sharedmem-size = <0x1000000>;
        samsung,syscon-phandle = <&pmu_system_controller>;
        samsung,baaw_p_wlbt-syscon-phandle = <&baaw_p_wlbt>;
        samsung,dbus_baaw-syscon-phandle = <&dbus_baaw>;
        samsung,pbus_baaw-syscon-phandle = <&pbus_baaw>;
        samsung,wlbt_remap-syscon-phandle = <&wlbt_remap>;
        samsung,boot_cfg-syscon-phandle = <&boot_cfg>;
		qos_table = <0x664b8 0x186a0 0x62638 0xe4840 0xf78f0 0x82208 0xde2b0 0x196400 0x1fefc8 0xa2d78 0x1a94b0 0x234f10>;
		smapper_num_banks = <0xb>;
		smapper_reg = <0x71070000 0x10000>;
		smapper_bank_table {
			smapper_bank_0  { bank_num = <0x0>; fw_window_start = <0x82000000>; fw_window_size = <0x100000>; num_entries = <0xa0>; is_large = <0x1>; };
			smapper_bank_1  { bank_num = <0x1>; fw_window_start = <0x82100000>; fw_window_size = <0x100000>; num_entries = <0xa0>; is_large = <0x1>; };
			smapper_bank_2  { bank_num = <0x2>; fw_window_start = <0x82200000>; fw_window_size = <0x100000>; num_entries = <0xa0>; is_large = <0x1>; };
			smapper_bank_3  { bank_num = <0x3>; fw_window_start = <0x82300000>; fw_window_size = <0x100000>; num_entries = <0xa0>; is_large = <0x1>; };
			smapper_bank_4  { bank_num = <0x4>; fw_window_start = <0x83000000>; fw_window_size = <0x100000>; num_entries = <0x40>; is_large = <0x0>; };
			smapper_bank_5  { bank_num = <0x5>; fw_window_start = <0x83100000>; fw_window_size = <0x100000>; num_entries = <0x40>; is_large = <0x0>; };
			smapper_bank_6  { bank_num = <0x6>; fw_window_start = <0x83200000>; fw_window_size = <0x100000>; num_entries = <0x40>; is_large = <0x0>; };
			smapper_bank_7  { bank_num = <0x7>; fw_window_start = <0x83300000>; fw_window_size = <0x100000>; num_entries = <0x40>; is_large = <0x0>; };
			smapper_bank_8  { bank_num = <0x8>; fw_window_start = <0x83400000>; fw_window_size = <0x100000>; num_entries = <0x40>; is_large = <0x0>; };
			smapper_bank_9  { bank_num = <0x9>; fw_window_start = <0x83500000>; fw_window_size = <0x100000>; num_entries = <0x40>; is_large = <0x0>; };
			smapper_bank_10 { bank_num = <0xa>; fw_window_start = <0x83600000>; fw_window_size = <0x100000>; num_entries = <0x40>; is_large = <0x0>; };
		};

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
