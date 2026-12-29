// SPDX-License-Identifier: GPL-2.0
/*
 * Samsung Galaxy M21 (SM-M215F / Exynos 9611)
 * - S2MPU09 PMIC USB LDO12/13/14 + BTP LDO38 via ACPM channel 2
 * - Exynos 9611 ACPM DVFS (channel 0, exact cmucal-vclk.h IDs):
 *   ID 0 = CPUCL0 (1742 MHz), ID 1 = CPUCL1 (2314 MHz),
 *   ID 2 = G3D GPU (1053 MHz), ID 5 = MIF RAM (2093 MHz)
 */
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/firmware/samsung/exynos-acpm-protocol.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>

#define S2MPU09_ACPM_CHAN       2
#define S2MPU09_PMIC_TYPE       0x01
#define S2MPU09_SPEEDY_CHAN     0

#define S2MPU09_REG_ID          0x00
#define S2MPU09_REG_LDO12CTRL   0x45
#define S2MPU09_REG_LDO13CTRL   0x46
#define S2MPU09_REG_LDO14CTRL   0x47
#define S2MPU09_REG_LDO38CTRL   0x5f
#define S2MPU09_LDO_EN_MASK     0xc0

#define EXYNOS9611_DVFS_CHAN    0
#define DVFS_ID_CPUCL0          0
#define DVFS_ID_CPUCL1          1
#define DVFS_ID_G3D             2
#define DVFS_ID_MIF             5

#define MAX_CPUCL0_HZ           1742000000UL
#define MAX_CPUCL1_HZ           2314000000UL
#define MAX_G3D_HZ              1053000000UL
#define MAX_MIF_HZ              2093000000UL

struct m21_pmic_dvfs_ctx {
	const struct acpm_handle *acpm;
	bool dvfs_ready;
};

static int m21_enable_ldo(struct device *dev, const struct acpm_handle *acpm,
			  u8 reg, const char *name)
{
	u8 val = 0, nval;
	int ret;

	ret = acpm->ops.pmic_ops.read_reg(acpm, S2MPU09_ACPM_CHAN,
					  S2MPU09_PMIC_TYPE, reg,
					  S2MPU09_SPEEDY_CHAN, &val);
	if (ret) {
		dev_err(dev, "m21_s2mpu09: read %s (0x%02x) failed (%d)\n",
			name, reg, ret);
		return ret;
	}

	if ((val & S2MPU09_LDO_EN_MASK) == S2MPU09_LDO_EN_MASK) {
		dev_info(dev, "m21_s2mpu09: %s (0x%02x) already ON (0x%02x)\n",
			 name, reg, val);
		return 0;
	}

	nval = val | S2MPU09_LDO_EN_MASK;
	ret = acpm->ops.pmic_ops.write_reg(acpm, S2MPU09_ACPM_CHAN,
					   S2MPU09_PMIC_TYPE, reg, nval,
					   S2MPU09_SPEEDY_CHAN);
	if (ret) {
		dev_err(dev, "m21_s2mpu09: write %s (0x%02x) failed (%d)\n",
			name, reg, ret);
		return ret;
	}

	dev_info(dev, "m21_s2mpu09: %s (0x%02x): 0x%02x -> 0x%02x\n",
		 name, reg, val, nval);
	return 0;
}

static ssize_t m21_dvfs_show(struct device *dev, unsigned int id, char *buf)
{
	struct m21_pmic_dvfs_ctx *ctx = dev_get_drvdata(dev);
	unsigned long hz;

	if (!ctx || !ctx->acpm || !ctx->dvfs_ready)
		return sysfs_emit(buf, "0\n");

	hz = ctx->acpm->ops.dvfs_ops.get_rate(ctx->acpm, EXYNOS9611_DVFS_CHAN, id);
	return sysfs_emit(buf, "%lu\n", hz / 1000UL);
}

static ssize_t m21_dvfs_store(struct device *dev, unsigned int id,
			      const char *buf, size_t count)
{
	struct m21_pmic_dvfs_ctx *ctx = dev_get_drvdata(dev);
	unsigned long khz;
	int ret;

	if (!ctx || !ctx->acpm || !ctx->dvfs_ready)
		return -EOPNOTSUPP;

	ret = kstrtoul(buf, 10, &khz);
	if (ret || khz < 100000UL || khz > 2500000UL)
		return -EINVAL;

	ret = ctx->acpm->ops.dvfs_ops.set_rate(ctx->acpm, EXYNOS9611_DVFS_CHAN,
					       id, khz * 1000UL);
	return ret ? ret : count;
}

#define M21_DVFS_ATTR(name, id) \
static ssize_t name##_show(struct device *dev, struct device_attribute *attr, char *buf) \
{ return m21_dvfs_show(dev, id, buf); } \
static ssize_t name##_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count) \
{ return m21_dvfs_store(dev, id, buf, count); } \
static DEVICE_ATTR_RW(name)

M21_DVFS_ATTR(cpucl0_khz, DVFS_ID_CPUCL0);
M21_DVFS_ATTR(cpucl1_khz, DVFS_ID_CPUCL1);
M21_DVFS_ATTR(gpu_khz, DVFS_ID_G3D);
M21_DVFS_ATTR(mif_khz, DVFS_ID_MIF);

static struct attribute *m21_dvfs_attrs[] = {
	&dev_attr_cpucl0_khz.attr,
	&dev_attr_cpucl1_khz.attr,
	&dev_attr_gpu_khz.attr,
	&dev_attr_mif_khz.attr,
	NULL,
};
ATTRIBUTE_GROUPS(m21_dvfs);

static int m21_s2mpu09_usb_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *acpm_np;
	const struct acpm_handle *acpm;
	struct m21_pmic_dvfs_ctx *ctx;
	unsigned long cl0_b, cl1_b, g3d_b, mif_b;
	unsigned long cl0_a, cl1_a, g3d_a, mif_a;
	int r0, r1, r2, r5;
	u8 chip_id = 0;
	int ret;

	acpm_np = of_find_compatible_node(NULL, NULL, "google,gs101-acpm-ipc");
	if (!acpm_np)
		return -ENODEV;

	acpm = devm_acpm_get_by_node(dev, acpm_np);
	of_node_put(acpm_np);
	if (IS_ERR(acpm))
		return PTR_ERR(acpm);

	ctx = devm_kzalloc(dev, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	ctx->acpm = acpm;
	platform_set_drvdata(pdev, ctx);

	ret = acpm->ops.pmic_ops.read_reg(acpm, S2MPU09_ACPM_CHAN,
					  S2MPU09_PMIC_TYPE, S2MPU09_REG_ID,
					  S2MPU09_SPEEDY_CHAN, &chip_id);
	dev_info(dev, "m21_s2mpu09: ACPM PMIC probe ret=%d CHIPID=0x%02x\n",
		 ret, chip_id);
	if (ret)
		return ret;

	m21_enable_ldo(dev, acpm, S2MPU09_REG_LDO12CTRL, "LDO12_USB0P85");
	m21_enable_ldo(dev, acpm, S2MPU09_REG_LDO13CTRL, "LDO13_USB1P8");
	m21_enable_ldo(dev, acpm, S2MPU09_REG_LDO14CTRL, "LDO14_USB3P3");
	m21_enable_ldo(dev, acpm, S2MPU09_REG_LDO38CTRL, "LDO38_BTP3P3");

	cl0_b = acpm->ops.dvfs_ops.get_rate(acpm, EXYNOS9611_DVFS_CHAN, DVFS_ID_CPUCL0);
	cl1_b = acpm->ops.dvfs_ops.get_rate(acpm, EXYNOS9611_DVFS_CHAN, DVFS_ID_CPUCL1);
	g3d_b = acpm->ops.dvfs_ops.get_rate(acpm, EXYNOS9611_DVFS_CHAN, DVFS_ID_G3D);
	mif_b = acpm->ops.dvfs_ops.get_rate(acpm, EXYNOS9611_DVFS_CHAN, DVFS_ID_MIF);
	dev_info(dev, "m21_dvfs BEFORE (ch0): CL0=%lu kHz CL1=%lu kHz G3D=%lu kHz MIF=%lu kHz\n",
		 cl0_b / 1000UL, cl1_b / 1000UL, g3d_b / 1000UL, mif_b / 1000UL);

	if (cl0_b >= 100000000UL && cl0_b <= 2500000000UL &&
	    g3d_b >= 100000000UL && g3d_b <= 1500000000UL) {
		ctx->dvfs_ready = true;
		r5 = acpm->ops.dvfs_ops.set_rate(acpm, EXYNOS9611_DVFS_CHAN, DVFS_ID_MIF, MAX_MIF_HZ);
		r0 = acpm->ops.dvfs_ops.set_rate(acpm, EXYNOS9611_DVFS_CHAN, DVFS_ID_CPUCL0, MAX_CPUCL0_HZ);
		r1 = acpm->ops.dvfs_ops.set_rate(acpm, EXYNOS9611_DVFS_CHAN, DVFS_ID_CPUCL1, MAX_CPUCL1_HZ);
		r2 = acpm->ops.dvfs_ops.set_rate(acpm, EXYNOS9611_DVFS_CHAN, DVFS_ID_G3D, MAX_G3D_HZ);

		cl0_a = acpm->ops.dvfs_ops.get_rate(acpm, EXYNOS9611_DVFS_CHAN, DVFS_ID_CPUCL0);
		cl1_a = acpm->ops.dvfs_ops.get_rate(acpm, EXYNOS9611_DVFS_CHAN, DVFS_ID_CPUCL1);
		g3d_a = acpm->ops.dvfs_ops.get_rate(acpm, EXYNOS9611_DVFS_CHAN, DVFS_ID_G3D);
		mif_a = acpm->ops.dvfs_ops.get_rate(acpm, EXYNOS9611_DVFS_CHAN, DVFS_ID_MIF);
		dev_info(dev, "m21_dvfs MAX_TURBO (ret=%d/%d/%d/%d): CL0=%lu kHz CL1=%lu kHz G3D=%lu kHz MIF=%lu kHz\n",
			 r0, r1, r2, r5,
			 cl0_a / 1000UL, cl1_a / 1000UL, g3d_a / 1000UL, mif_a / 1000UL);
	} else {
		dev_warn(dev, "m21_dvfs: sanity gate skipped set_rate (boot clocks out of range)\n");
	}

	return 0;
}

static struct platform_driver m21_s2mpu09_usb_driver = {
	.probe = m21_s2mpu09_usb_probe,
	.driver = {
		.name = "m21-s2mpu09-usb",
		.dev_groups = m21_dvfs_groups,
	},
};

static struct platform_device *m21_s2mpu09_usb_pdev;

static int __init m21_s2mpu09_usb_init(void)
{
	int ret = platform_driver_register(&m21_s2mpu09_usb_driver);
	if (ret)
		return ret;
	m21_s2mpu09_usb_pdev = platform_device_register_simple("m21-s2mpu09-usb", -1, NULL, 0);
	if (IS_ERR(m21_s2mpu09_usb_pdev)) {
		platform_driver_unregister(&m21_s2mpu09_usb_driver);
		return PTR_ERR(m21_s2mpu09_usb_pdev);
	}
	return 0;
}
late_initcall(m21_s2mpu09_usb_init);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Galaxy M21 S2MPU09 PMIC + Exynos 9611 Exact ACPM DVFS Max Turbo");
