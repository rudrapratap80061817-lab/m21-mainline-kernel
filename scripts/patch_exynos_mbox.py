import os, re, sys

p = "drivers/mailbox/exynos-mailbox.c"
if not os.path.exists(p):
    print("MBOX_FILE_MISSING")
    sys.exit(0)

s = open(p).read()
if "samsung,exynos9610-mbox" in s:
    print("MBOX_ALREADY_PATCHED")
    sys.exit(0)

if "#define EXYNOS_MBOX_INTMR0" not in s or '"google,gs101-mbox"' not in s:
    print("MBOX_UPSTREAM_LAYOUT_DIFFERENT_SKIP")
    sys.exit(0)

# Cleanly port 0014 doorbell offsets (Exynos9610: INTMR0=0x10, INTGR1=0x1c)
s = re.sub(
    r"#define EXYNOS_MBOX_INTMR0\s+0x28[^\n]*\n#define EXYNOS_MBOX_INTGR1\s+0x40[^\n]*\n",
    """struct exynos_mbox_drv_data {
\tu32 intmr0_offset;
\tu32 intgr1_offset;
};

static const struct exynos_mbox_drv_data gs101_mbox_data = {
\t.intmr0_offset = 0x28,
\t.intgr1_offset = 0x40,
};

static const struct exynos_mbox_drv_data exynos9610_mbox_data = {
\t.intmr0_offset = 0x10,
\t.intgr1_offset = 0x1c,
};
""",
    s,
    count=1,
)
s = s.replace("struct mbox_controller *mbox;\n};", "struct mbox_controller *mbox;\n\tconst struct exynos_mbox_drv_data *data;\n};", 1)
s = s.replace("exynos_mbox->regs + EXYNOS_MBOX_INTGR1", "exynos_mbox->regs + exynos_mbox->data->intgr1_offset")
s = s.replace("exynos_mbox->regs + EXYNOS_MBOX_INTMR0", "exynos_mbox->regs + exynos_mbox->data->intmr0_offset")
s = s.replace('{ .compatible = "google,gs101-mbox" },', '{ .compatible = "google,gs101-mbox", .data = &gs101_mbox_data },\n\t{ .compatible = "samsung,exynos9610-mbox", .data = &exynos9610_mbox_data },', 1)
s = s.replace("if (!exynos_mbox)\n\t\treturn -ENOMEM;", "if (!exynos_mbox)\n\t\treturn -ENOMEM;\n\n\texynos_mbox->data = of_device_get_match_data(dev);", 1)
open(p, "w").write(s)
print("MBOX_EXYNOS9610_PATCHED_OK")
