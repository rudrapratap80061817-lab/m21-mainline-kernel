// SPDX-License-Identifier: GPL-2.0
/*
 * Samsung Galaxy M21 (SM-M215F) S2MPU09 PMIC Rail Activator via Exynos ACPM
 * Enables USB OTG PHY rails (LDO12/13/14) and ET520 Fingerprint rail (LDO38).
 */
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/firmware/samsung/exynos-acpm-protocol.h>

#define M21_ACPM_PMIC_CHAN	2
#define M21_S2MPU09_TYPE_PMIC	0x01
#define M21_SPEEDY_CHAN		0

#define S2MPU09_REG_CHIPID	0x00
#define S2MPU09_REG_L12CTRL	0x45
#define S2MPU09_REG_L13CTRL	0x46
#define S2MPU09_REG_L14CTRL	0x47
#define S2MPU09_REG_L38CTRL	0x5F
#define S2MPU09_LDO_ON_MASK	0xC0
#define S2MPU09_LDO_ON_VAL	0xC0

static void m21_enable_ldo(struct device *dev, const struct acpm_handle *acpm,
			   const char *name, u8 reg)
{
	u8 before = 0, after = 0;
	int ret;

	ret = acpm->ops.pmic_ops.read_reg(acpm, M21_ACPM_PMIC_CHAN,
					  M21_S2MPU09_TYPE_PMIC, reg,
					  M21_SPEEDY_CHAN, &before);
	if (ret) {
		dev_err(dev, "m21_s2mpu09: %s (0x%02x) read failed: %d\n",
			name, reg, ret);
		return;
	}

	ret = acpm->ops.pmic_ops.update_reg(acpm, M21_ACPM_PMIC_CHAN,
					    M21_S2MPU09_TYPE_PMIC, reg,
					    M21_SPEEDY_CHAN,
					    S2MPU09_LDO_ON_VAL,
					    S2MPU09_LDO_ON_MASK);
	if (ret) {
		dev_err(dev, "m21_s2mpu09: %s (0x%02x) update failed: %d\n",
			name, reg, ret);
		return;
	}

	acpm->ops.pmic_ops.read_reg(acpm, M21_ACPM_PMIC_CHAN,
				    M21_S2MPU09_TYPE_PMIC, reg,
				    M21_SPEEDY_CHAN, &after);

	dev_info(dev, "m21_s2mpu09: %s (0x%02x) BEFORE=0x%02x AFTER=0x%02x\n",
		 name, reg, before, after);
}

static int m21_s2mpu09_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	const struct acpm_handle *acpm;
	u8 chipid = 0;
	int ret;

	acpm = devm_acpm_get_by_phandle(dev);
	if (IS_ERR(acpm)) {
		if (PTR_ERR(acpm) == -EPROBE_DEFER)
			return -EPROBE_DEFER;
		dev_err(dev, "m21_s2mpu09: acpm handle failed: %ld\n",
			PTR_ERR(acpm));
		return PTR_ERR(acpm);
	}

	ret = acpm->ops.pmic_ops.read_reg(acpm, M21_ACPM_PMIC_CHAN,
					  M21_S2MPU09_TYPE_PMIC,
					  S2MPU09_REG_CHIPID,
					  M21_SPEEDY_CHAN, &chipid);
	dev_info(dev, "m21_s2mpu09: ACPM PMIC probe ret=%d CHIPID=0x%02x\n",
		 ret, chipid);
	if (ret)
		return 0;

	m21_enable_ldo(dev, acpm, "LDO12_USB0P85", S2MPU09_REG_L12CTRL);
	m21_enable_ldo(dev, acpm, "LDO13_USB1P8",  S2MPU09_REG_L13CTRL);
	m21_enable_ldo(dev, acpm, "LDO14_USB3P3",  S2MPU09_REG_L14CTRL);
	m21_enable_ldo(dev, acpm, "LDO38_BTP3P3",  S2MPU09_REG_L38CTRL);

	return 0;
}

static const struct of_device_id m21_s2mpu09_of_match[] = {
	{ .compatible = "samsung,m21-s2mpu09-usb" },
	{ }
};
MODULE_DEVICE_TABLE(of, m21_s2mpu09_of_match);

static struct platform_driver m21_s2mpu09_driver = {
	.probe = m21_s2mpu09_probe,
	.driver = {
		.name = "m21-s2mpu09-usb",
		.of_match_table = m21_s2mpu09_of_match,
	},
};
module_platform_driver(m21_s2mpu09_driver);
MODULE_DESCRIPTION("Samsung Galaxy M21 S2MPU09 USB+Fingerprint Rail Activator");
MODULE_LICENSE("GPL");
