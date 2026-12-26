import os, re, sys

p = "drivers/mailbox/exynos-mailbox.c"
if not os.path.exists(p):
    sys.exit(0)

s = open(p).read()
if "samsung,exynos9610-mbox" in s:
    sys.exit(0)

if "#define EXYNOS_MBOX_INTMR0" not in s or '"google,gs101-mbox"' not in s:
    sys.exit(0)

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
s = re.sub(r"\bEXYNOS_MBOX_INTGR1\b", "exynos_mbox->data->intgr1_offset", s)
s = re.sub(r"\bEXYNOS_MBOX_INTMR0\b", "exynos_mbox->data->intmr0_offset", s)
s = s.replace('{ .compatible = "google,gs101-mbox" },', '{ .compatible = "google,gs101-mbox", .data = &gs101_mbox_data },\n\t{ .compatible = "samsung,exynos9610-mbox", .data = &exynos9610_mbox_data },', 1)
s = s.replace("if (!exynos_mbox)\n\t\treturn -ENOMEM;", "if (!exynos_mbox)\n\t\treturn -ENOMEM;\n\n\texynos_mbox->data = of_device_get_match_data(dev);", 1)
open(p, "w").write(s)
print("MBOX_EXYNOS9610_PATCHED_V2_OK")
