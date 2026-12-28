// SPDX-License-Identifier: GPL-2.0
/*
 * Samsung Galaxy M21 (SM-M215F / Exynos 9611) ACPM PMIC (S2MPU09) + MAX TURBO DVFS
 * - S2MPU09 USB LDO12/13/14 + BTP LDO38 via ACPM channel 2
 * - Exynos 9611 ACPM DVFS (channel 5) FULL MAX PERFORMANCE:
 *   CPUCL0=1742MHz, CPUCL1=2314MHz, Mali-G72 G3D=1053MHz, LPDDR4X MIF=2093MHz
 */
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/firmware/samsung/exynos-acpm-protocol.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>

#define S2MPU09_ACPM_CHAN	2
#define S2MPU09_PMIC_TYPE	0x01
#define S2MPU09_SPEEDY_CHAN	0

#define S2MPU09_REG_ID		0x00
#define S2MPU09_REG_L12CTRL	0x45
#define S2MPU09_REG_L13CTRL	0x46
#define S2MPU09_REG_L14CTRL	0x47
#define S2MPU09_REG_L38CTRL	0x5F
#define S2MPU09_LDO_EN_MASK	0xC0

#define EXYNOS9611_DVFS_CHAN	5
#define DVFS_ID_MIF		0
#define DVFS_ID_CPUCL0		2
#define DVFS_ID_CPUCL1		3
#define DVFS_ID_G3D		4

struct m21_acpm_priv {
	struct device *dev;
	struct acpm_handle *acpm;
};

static int m21_dvfs_set_khz(struct m21_acpm_priv *priv, unsigned int id,
			    unsigned long khz, unsigned long min_k, unsigned long max_k)
{
	if (khz < min_k)
		khz = min_k;
	if (khz > max_k)
		khz = max_k;
	return priv->acpm->ops->dvfs.set_rate(priv->acpm, EXYNOS9611_DVFS_CHAN,
					      id, khz * 1000UL);
}

static unsigned long m21_dvfs_get_khz(struct m21_acpm_priv *priv, unsigned int id)
{
	return priv->acpm->ops->dvfs.get_rate(priv->acpm, EXYNOS9611_DVFS_CHAN, id) / 1000UL;
}

#define DEFINE_DVFS_ATTR(_name, _id, _min_k, _max_k) \
static ssize_t _name##_show(struct device *dev, struct device_attribute *attr, char *buf) \
{ \
	struct m21_acpm_priv *priv = dev_get_drvdata(dev); \
	return sysfs_emit(buf, "%lu\n", m21_dvfs_get_khz(priv, _id)); \
} \
static ssize_t _name##_store(struct device *dev, struct device_attribute *attr, \
			     const char *buf, size_t count) \
{ \
	struct m21_acpm_priv *priv = dev_get_drvdata(dev); \
	unsigned long khz; \
	int ret; \
	if (kstrtoul(buf, 10, &khz)) \
		return -EINVAL; \
	ret = m21_dvfs_set_khz(priv, _id, khz, _min_k, _max_k); \
	if (ret) \
		return ret; \
	return count; \
} \
static DEVICE_ATTR_RW(_name)

DEFINE_DVFS_ATTR(cpucl0_khz, DVFS_ID_CPUCL0, 403000, 1742000);
DEFINE_DVFS_ATTR(cpucl1_khz, DVFS_ID_CPUCL1, 936000, 2314000);
DEFINE_DVFS_ATTR(gpu_khz,    DVFS_ID_G3D,    260000, 1053000);
DEFINE_DVFS_ATTR(mif_khz,    DVFS_ID_MIF,    421000, 2093000);

static struct attribute *m21_dvfs_attrs[] = {
	&dev_attr_cpucl0_khz.attr,
	&dev_attr_cpucl1_khz.attr,
	&dev_attr_gpu_khz.attr,
	&dev_attr_mif_khz.attr,
	NULL,
};

static const struct attribute_group m21_dvfs_group = {
	.attrs = m21_dvfs_attrs,
};

static void m21_enable_ldo(struct device *dev, struct acpm_handle *acpm,
			   const char *name, u8 reg)
{
	u8 before = 0, after = 0;
	int ret;

	ret = acpm->ops->pmic.read_reg(acpm, S2MPU09_ACPM_CHAN,
				       S2MPU09_PMIC_TYPE, reg,
				       S2MPU09_SPEEDY_CHAN, &before);
	if (ret) {
		dev_warn(dev, "m21_s2mpu09: %s (0x%02x) read err=%d\n", name, reg, ret);
		return;
	}
	if ((before & S2MPU09_LDO_EN_MASK) != S2MPU09_LDO_EN_MASK) {
		ret = acpm->ops->pmic.update_reg(acpm, S2MPU09_ACPM_CHAN,
						 S2MPU09_PMIC_TYPE, reg,
						 S2MPU09_SPEEDY_CHAN,
						 S2MPU09_LDO_EN_MASK,
						 S2MPU09_LDO_EN_MASK);
		if (ret)
			dev_warn(dev, "m21_s2mpu09: %s (0x%02x) update err=%d\n", name, reg, ret);
		acpm->ops->pmic.read_reg(acpm, S2MPU09_ACPM_CHAN,
					 S2MPU09_PMIC_TYPE, reg,
					 S2MPU09_SPEEDY_CHAN, &after);
		dev_info(dev, "m21_s2mpu09: %s (0x%02x): 0x%02x -> 0x%02x\n",
			 name, reg, before, after);
	} else {
		dev_info(dev, "m21_s2mpu09: %s (0x%02x) already ON (0x%02x)\n",
			 name, reg, before);
	}
}

static int m21_s2mpu09_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *acpm_np;
	struct acpm_handle *acpm;
	struct m21_acpm_priv *priv;
	u8 chipid = 0;
	int ret, r0, r1, rg, rm;

	acpm_np = of_parse_phandle(dev->of_node, "samsung,acpm-ipc", 0);
	if (!acpm_np)
		return -ENODEV;

	acpm = devm_acpm_get_by_node(dev, acpm_np);
	of_node_put(acpm_np);
	if (IS_ERR(acpm))
		return dev_err_probe(dev, PTR_ERR(acpm), "m21_s2mpu09: acpm not ready\n");

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;
	priv->dev = dev;
	priv->acpm = acpm;
	platform_set_drvdata(pdev, priv);

	ret = acpm->ops->pmic.read_reg(acpm, S2MPU09_ACPM_CHAN,
				       S2MPU09_PMIC_TYPE, S2MPU09_REG_ID,
				       S2MPU09_SPEEDY_CHAN, &chipid);
	dev_info(dev, "m21_s2mpu09: ACPM PMIC probe ret=%d CHIPID=0x%02x\n", ret, chipid);
	if (!ret) {
		m21_enable_ldo(dev, acpm, "LDO12_USB0P85", S2MPU09_REG_L12CTRL);
		m21_enable_ldo(dev, acpm, "LDO13_USB1P8",  S2MPU09_REG_L13CTRL);
		m21_enable_ldo(dev, acpm, "LDO14_USB3P3",  S2MPU09_REG_L14CTRL);
		m21_enable_ldo(dev, acpm, "LDO38_BTP3P3",  S2MPU09_REG_L38CTRL);
	}

	/* Exynos 9611 FULL MAX TURBO DVFS */
	dev_info(dev, "m21_dvfs BEFORE: CL0=%lu kHz CL1=%lu kHz G3D=%lu kHz MIF=%lu kHz\n",
		 m21_dvfs_get_khz(priv, DVFS_ID_CPUCL0),
		 m21_dvfs_get_khz(priv, DVFS_ID_CPUCL1),
		 m21_dvfs_get_khz(priv, DVFS_ID_G3D),
		 m21_dvfs_get_khz(priv, DVFS_ID_MIF));

	rm = m21_dvfs_set_khz(priv, DVFS_ID_MIF,    2093000, 421000, 2093000);
	r0 = m21_dvfs_set_khz(priv, DVFS_ID_CPUCL0, 1742000, 403000, 1742000);
	r1 = m21_dvfs_set_khz(priv, DVFS_ID_CPUCL1, 2314000, 936000, 2314000);
	rg = m21_dvfs_set_khz(priv, DVFS_ID_G3D,    1053000, 260000, 1053000);
	usleep_range(5000, 8000);

	dev_info(dev, "m21_dvfs MAX_TURBO (ret=%d/%d/%d/%d): CL0=%lu kHz CL1=%lu kHz G3D=%lu kHz MIF=%lu kHz\n",
		 r0, r1, rg, rm,
		 m21_dvfs_get_khz(priv, DVFS_ID_CPUCL0),
		 m21_dvfs_get_khz(priv, DVFS_ID_CPUCL1),
		 m21_dvfs_get_khz(priv, DVFS_ID_G3D),
		 m21_dvfs_get_khz(priv, DVFS_ID_MIF));

	ret = devm_device_add_group(dev, &m21_dvfs_group);
	if (ret)
		dev_warn(dev, "m21_dvfs: sysfs group err=%d\n", ret);

	return 0;
}

static const struct of_device_id m21_s2mpu09_of_match[] = {
	{ .compatible = "samsung,m21-s2mpu09-usb" },
	{ }
};
MODULE_DEVICE_TABLE(of, m21_s2mpu09_of_match);

static struct platform_driver m21_s2mpu09_driver = {
	.driver = {
		.name = "m21-s2mpu09-usb",
		.of_match_table = m21_s2mpu09_of_match,
	},
	.probe = m21_s2mpu09_probe,
};
module_platform_driver(m21_s2mpu09_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Galaxy M21 ACPM S2MPU09 PMIC + MAX TURBO CPU/GPU/MIF DVFS");
