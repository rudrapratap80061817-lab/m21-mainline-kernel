// SPDX-License-Identifier: GPL-2.0
/*
 * Samsung Galaxy M21 (SM-M215F / Exynos 9611)
 * - S2MPU09 PMIC USB LDO12/13/14 + BTP LDO38 via ACPM channel 2
 * - Exynos 9611 ACPM DVFS (channel 0, exact cmucal-vclk.h IDs):
 *   0=CPUCL0 (1742 MHz), 1=CPUCL1 (2314 MHz), 2=G3D (1053 MHz), 5=MIF (2093 MHz)
 * - Exynos 9611 ACPM TMU Thermal (channel 7, zones 0=BIG, 1=LITTLE, 2=G3D)
 *   with safe hysteresis thermal throttle guard
 */
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/firmware/samsung/exynos-acpm-protocol.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/workqueue.h>

#define S2MPU09_ACPM_CHAN       2
#define S2MPU09_PMIC_TYPE       0x01
#define S2MPU09_SPEEDY_CHAN     0
#define S2MPU09_REG_ID          0x00
#define S2MPU09_REG_L12CTRL     0x45
#define S2MPU09_REG_L13CTRL     0x46
#define S2MPU09_REG_L14CTRL     0x47
#define S2MPU09_REG_L38CTRL     0x5f
#define S2MPU09_LDO_EN_MASK     0xc0

#define EXYNOS9611_DVFS_CHAN    0
#define DVFS_ID_CPUCL0          0
#define DVFS_ID_CPUCL1          1
#define DVFS_ID_G3D             2
#define DVFS_ID_MIF             5

#define EXYNOS9611_TMU_CHAN     7
#define TMU_TZ_BIG              0
#define TMU_TZ_LITTLE           1
#define TMU_TZ_G3D              2

#define MAX_CPUCL0_KHZ          1742000UL
#define MAX_CPUCL1_KHZ          2314000UL
#define MAX_G3D_KHZ             1053000UL
#define MAX_MIF_KHZ             2093000UL

struct m21_acpm_priv {
	struct device *dev;
	struct acpm_handle *acpm;
	struct delayed_work thermal_work;
	bool dvfs_ready;
	bool tmu_ready;
	int thermal_state; /* 0=MAX_TURBO, 1=WARM, 2=HOT */
};

static int m21_dvfs_set_khz(struct m21_acpm_priv *priv, unsigned int id,
			    unsigned long khz, unsigned long min_k, unsigned long max_k)
{
	if (!priv || !priv->acpm || !priv->dvfs_ready)
		return -EOPNOTSUPP;
	if (khz < min_k)
		khz = min_k;
	if (khz > max_k)
		khz = max_k;
	return priv->acpm->ops->dvfs.set_rate(priv->acpm, EXYNOS9611_DVFS_CHAN,
					      id, khz * 1000UL);
}

static unsigned long m21_dvfs_get_khz(struct m21_acpm_priv *priv, unsigned int id)
{
	if (!priv || !priv->acpm)
		return 0;
	return priv->acpm->ops->dvfs.get_rate(priv->acpm, EXYNOS9611_DVFS_CHAN, id) / 1000UL;
}

static int m21_tmu_read_c(struct m21_acpm_priv *priv, u8 tz)
{
	int raw = 0, ret;

	if (!priv || !priv->acpm || !priv->acpm->ops->tmu.read_temp)
		return -1;
	ret = priv->acpm->ops->tmu.read_temp(priv->acpm, EXYNOS9611_TMU_CHAN, tz, &raw);
	if (ret)
		return -1;
	if (raw > 1000)
		raw /= 1000;
	return raw;
}

static void m21_thermal_work_fn(struct work_struct *work)
{
	struct m21_acpm_priv *priv = container_of(to_delayed_work(work),
						  struct m21_acpm_priv, thermal_work);
	int tb, tl, tg, tmax;

	if (!priv->dvfs_ready || !priv->tmu_ready)
		return;

	tb = m21_tmu_read_c(priv, TMU_TZ_BIG);
	tl = m21_tmu_read_c(priv, TMU_TZ_LITTLE);
	tg = m21_tmu_read_c(priv, TMU_TZ_G3D);
	tmax = max(tb, max(tl, tg));

	if (tmax >= 10 && tmax <= 120) {
		if (tmax >= 90 && priv->thermal_state != 2) {
			m21_dvfs_set_khz(priv, DVFS_ID_CPUCL1, 1326000, 936000, MAX_CPUCL1_KHZ);
			m21_dvfs_set_khz(priv, DVFS_ID_CPUCL0, 1326000, 403000, MAX_CPUCL0_KHZ);
			m21_dvfs_set_khz(priv, DVFS_ID_G3D,     572000, 260000, MAX_G3D_KHZ);
			priv->thermal_state = 2;
			dev_warn(priv->dev, "m21_tmu: HOT %dC (B=%d L=%d G=%d) -> protect clocks\n",
				 tmax, tb, tl, tg);
		} else if (tmax >= 80 && priv->thermal_state == 0) {
			m21_dvfs_set_khz(priv, DVFS_ID_CPUCL1, 1742000, 936000, MAX_CPUCL1_KHZ);
			m21_dvfs_set_khz(priv, DVFS_ID_G3D,     845000, 260000, MAX_G3D_KHZ);
			priv->thermal_state = 1;
			dev_info(priv->dev, "m21_tmu: WARM %dC (B=%d L=%d G=%d) -> step-down\n",
				 tmax, tb, tl, tg);
		} else if (tmax <= 72 && priv->thermal_state != 0) {
			m21_dvfs_set_khz(priv, DVFS_ID_MIF,    MAX_MIF_KHZ,    421000, MAX_MIF_KHZ);
			m21_dvfs_set_khz(priv, DVFS_ID_CPUCL0, MAX_CPUCL0_KHZ, 403000, MAX_CPUCL0_KHZ);
			m21_dvfs_set_khz(priv, DVFS_ID_CPUCL1, MAX_CPUCL1_KHZ, 936000, MAX_CPUCL1_KHZ);
			m21_dvfs_set_khz(priv, DVFS_ID_G3D,    MAX_G3D_KHZ,    260000, MAX_G3D_KHZ);
			priv->thermal_state = 0;
			dev_info(priv->dev, "m21_tmu: COOL %dC -> restored MAX_TURBO\n", tmax);
		}
	}

	schedule_delayed_work(&priv->thermal_work, msecs_to_jiffies(2000));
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
	return ret ? ret : count; \
} \
static DEVICE_ATTR_RW(_name)

DEFINE_DVFS_ATTR(cpucl0_khz, DVFS_ID_CPUCL0, 403000, MAX_CPUCL0_KHZ);
DEFINE_DVFS_ATTR(cpucl1_khz, DVFS_ID_CPUCL1, 936000, MAX_CPUCL1_KHZ);
DEFINE_DVFS_ATTR(gpu_khz,    DVFS_ID_G3D,    260000, MAX_G3D_KHZ);
DEFINE_DVFS_ATTR(mif_khz,    DVFS_ID_MIF,    421000, MAX_MIF_KHZ);

#define DEFINE_TEMP_ATTR(_name, _tz) \
static ssize_t _name##_show(struct device *dev, struct device_attribute *attr, char *buf) \
{ \
	struct m21_acpm_priv *priv = dev_get_drvdata(dev); \
	return sysfs_emit(buf, "%d\n", m21_tmu_read_c(priv, _tz)); \
} \
static DEVICE_ATTR_RO(_name)

DEFINE_TEMP_ATTR(temp_big_c,    TMU_TZ_BIG);
DEFINE_TEMP_ATTR(temp_little_c, TMU_TZ_LITTLE);
DEFINE_TEMP_ATTR(temp_g3d_c,    TMU_TZ_G3D);

static ssize_t thermal_state_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct m21_acpm_priv *priv = dev_get_drvdata(dev);
	const char *s = priv->thermal_state == 2 ? "HOT_THROTTLE" :
			priv->thermal_state == 1 ? "WARM_THROTTLE" : "MAX_TURBO";
	return sysfs_emit(buf, "%s\n", s);
}
static DEVICE_ATTR_RO(thermal_state);

static struct attribute *m21_dvfs_attrs[] = {
	&dev_attr_cpucl0_khz.attr,
	&dev_attr_cpucl1_khz.attr,
	&dev_attr_gpu_khz.attr,
	&dev_attr_mif_khz.attr,
	&dev_attr_temp_big_c.attr,
	&dev_attr_temp_little_c.attr,
	&dev_attr_temp_g3d_c.attr,
	&dev_attr_thermal_state.attr,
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
	unsigned long cl0_b, cl1_b, g3d_b, mif_b;
	int ret, r0, r1, rg, rm, tb, tl, tg;
	u8 chipid = 0;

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
	INIT_DELAYED_WORK(&priv->thermal_work, m21_thermal_work_fn);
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

	/* Exynos 9611 ACPM DVFS (channel 0) */
	cl0_b = m21_dvfs_get_khz(priv, DVFS_ID_CPUCL0);
	cl1_b = m21_dvfs_get_khz(priv, DVFS_ID_CPUCL1);
	g3d_b = m21_dvfs_get_khz(priv, DVFS_ID_G3D);
	mif_b = m21_dvfs_get_khz(priv, DVFS_ID_MIF);
	dev_info(dev, "m21_dvfs BEFORE (ch0): CL0=%lu kHz CL1=%lu kHz G3D=%lu kHz MIF=%lu kHz\n",
		 cl0_b, cl1_b, g3d_b, mif_b);

	if (cl0_b >= 100000 && cl0_b <= 2500000 && g3d_b >= 100000 && g3d_b <= 1500000) {
		priv->dvfs_ready = true;
		rm = m21_dvfs_set_khz(priv, DVFS_ID_MIF,    MAX_MIF_KHZ,    421000, MAX_MIF_KHZ);
		r0 = m21_dvfs_set_khz(priv, DVFS_ID_CPUCL0, MAX_CPUCL0_KHZ, 403000, MAX_CPUCL0_KHZ);
		r1 = m21_dvfs_set_khz(priv, DVFS_ID_CPUCL1, MAX_CPUCL1_KHZ, 936000, MAX_CPUCL1_KHZ);
		rg = m21_dvfs_set_khz(priv, DVFS_ID_G3D,    MAX_G3D_KHZ,    260000, MAX_G3D_KHZ);
		usleep_range(5000, 8000);
		dev_info(dev, "m21_dvfs MAX_TURBO (ret=%d/%d/%d/%d): CL0=%lu kHz CL1=%lu kHz G3D=%lu kHz MIF=%lu kHz\n",
			 r0, r1, rg, rm,
			 m21_dvfs_get_khz(priv, DVFS_ID_CPUCL0),
			 m21_dvfs_get_khz(priv, DVFS_ID_CPUCL1),
			 m21_dvfs_get_khz(priv, DVFS_ID_G3D),
			 m21_dvfs_get_khz(priv, DVFS_ID_MIF));
	} else {
		dev_warn(dev, "m21_dvfs: sanity gate skipped set_rate (boot clocks out of range)\n");
	}

	/* Exynos 9611 ACPM TMU (channel 7) */
	tb = m21_tmu_read_c(priv, TMU_TZ_BIG);
	if (tb < 10 || tb > 120) {
		if (acpm->ops->tmu.init)
			acpm->ops->tmu.init(acpm, EXYNOS9611_TMU_CHAN);
		tb = m21_tmu_read_c(priv, TMU_TZ_BIG);
	}
	tl = m21_tmu_read_c(priv, TMU_TZ_LITTLE);
	tg = m21_tmu_read_c(priv, TMU_TZ_G3D);
	dev_info(dev, "m21_tmu (ch7): BIG=%dC LITTLE=%dC G3D=%dC\n", tb, tl, tg);
	if (tb >= 10 && tb <= 120) {
		priv->tmu_ready = true;
		if (priv->dvfs_ready)
			schedule_delayed_work(&priv->thermal_work, msecs_to_jiffies(2000));
	}

	ret = devm_device_add_group(dev, &m21_dvfs_group);
	if (ret)
		dev_warn(dev, "m21_dvfs: sysfs group err=%d\n", ret);

	return 0;
}

static void m21_s2mpu09_remove(struct platform_device *pdev)
{
	struct m21_acpm_priv *priv = platform_get_drvdata(pdev);

	if (priv)
		cancel_delayed_work_sync(&priv->thermal_work);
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
	.remove = m21_s2mpu09_remove,
};
module_platform_driver(m21_s2mpu09_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Galaxy M21 ACPM S2MPU09 PMIC + Exynos 9611 DVFS Max Turbo + TMU Thermal Guard");
