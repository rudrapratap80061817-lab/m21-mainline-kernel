import os, sys
p = "drivers/mailbox/exynos-mailbox.c"
if not os.path.exists(p): sys.exit(0)
s = open(p).read()
if "samsung,exynos9610-mbox" in s: sys.exit(0)
am = '{ .compatible = "google,gs101-mbox", .data = &exynos_gs101_mbox_data },'
ac = "static const struct of_device_id exynos_mbox_match[]"
assert am in s and ac in s
db = "static const struct exynos_mbox_driver_data exynos9610_mbox_data = {\n\t.intgr = 0x1c,\n\t.intgr_shift = 0,\n\t.intmr = 0x10,\n\t.intmr_mask = EXYNOS_MBOX_INTMR0_MASK,\n\t.num_chans = EXYNOS_MBOX_CHAN_COUNT,\n};\n\n"
s = s.replace(ac, db + ac, 1).replace(am, am + '\n\t{ .compatible = "samsung,exynos9610-mbox", .data = &exynos9610_mbox_data },', 1)
open(p, "w").write(s)
print("MBOX_EXYNOS9610_LINUX74_OK")
