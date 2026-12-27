import os, re, sys
p = "drivers/mailbox/exynos-mailbox.c"
if not os.path.exists(p): sys.exit(0)
s = open(p).read()
if "samsung,exynos9610-mbox" in s: sys.exit(0)
m = re.search(r"static\s+const\s+struct\s+of_device_id\s+exynos_mbox_match\[\]\s*=\s*\{", s)
assert m, "exynos_mbox_match not found"
db = "static const struct exynos_mbox_driver_data exynos9610_mbox_data = {\n\t.intgr = 0x1c,\n\t.intgr_shift = 0,\n\t.intmr = 0x10,\n\t.intmr_mask = EXYNOS_MBOX_INTMR0_MASK,\n\t.num_chans = EXYNOS_MBOX_CHAN_COUNT,\n};\n\n"
s = s[:m.start()] + db + m.group(0) + '\n\t{ .compatible = "samsung,exynos9610-mbox", .data = &exynos9610_mbox_data },' + s[m.end():]
open(p, "w").write(s)
print("MBOX_EXYNOS9610_LINUX74_OK")
