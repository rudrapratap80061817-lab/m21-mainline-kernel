// SPDX-License-Identifier: GPL-2.0
/*
 * Samsung Galaxy M21 (SM-M215F / Exynos 9611) — r96 Final Max Performance + TMU Guard
 * - S2MPU09 PMIC USB LDO12/13/14 + BTP LDO38 + Safe Bucks (BIG=1200mV, LIT=1100mV, G3D=1050mV) via ACPM ch2
 * - CPUCL0 = 1742 MHz, G3D Mali-G72 = 1053 MHz (via clk-exynos9610), CPUCL1 = 2314 MHz (direct PLL_CPUCL1)
 * - Direct MMIO 0x10070000 TMU live BIG/LITTLE/G3D degC + safe 80C/90C hysteresis throttle guard
 */
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/firmware/samsung/exynos-acpm-protocol.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/workqueue.h>

#define S2MPU09_ACPM_CHAN       2
#define S2MPU09_PMIC_TYPE       0x01
#define S2MPU09_SPEEDY_CHAN     0
#define S2MPU09_REG_ID          0x00
#define S2MPU09_REG_B1OUT       0x19
#define S2MPU09_REG_B2OUT       0x1b
#define S2MPU09_REG_B3OUT       0x1d
#define S2MPU09_REG_B5OUT       0x21
#define S2MPU09_REG_L12CTRL     0x45
#define S2MPU09_REG_L13CTRL     0x46
#define S2MPU09_REG_L14CTRL     0x47
#define S2MPU09_REG_L38CTRL     0x5f
#define S2MPU09_LDO_EN_MASK     0xc0

#define S2MPU09_BUCK_UV(r)      (300000U + ((unsigned int)(r) * 6250U))
#define S2MPU09_BUCK_REG(mv)    ((u8)(((mv) * 1000U - 300000U) / 6250U))

#define EXYNOS9611_TMU_PHYS     0x10070000UL
#define EXYNOS9611_TMU_SIZE     0x700UL
#define TMU_REG_TRIMINFO(p)     ((p) * 4U)
#define TMU_REG_CONTROL         0x20U
#define TMU_REG_TEMP1_0         0x40U
#define TMU_REG_TEMP4_2         0x44U

#define CMU_CPUCL1_PHYS         0x10800000UL
#define CMU_CPUCL1_SIZE         0x1000UL
#define PLL_LOCKTIME_CPUCL1     0x0000U
#define PLL_CON0_CPUCL1         0x0120U

#define TARGET_CPUCL0_HZ        1742000000UL
#define SAFE_CPUCL0_HZ          1326000000UL
#define TARGET_G3D_HZ           1053000000UL
#define WARM_G3D_HZ              845000000UL
#define HOT_G3D_HZ               546000000UL

struct m21_acpm_priv {
	struct device *dev;
	struct acpm_handle *acpm;
	void __iomem *tmu_base;
	void __iomem *cpucl1_base;
	u32 trim_err[3];
	struct clk *clk_cpucl0;
	struct clk *clk_g3d;
	struct delayed_work thermal_work;
	int thermal_state;
};

static int m21_pmic_read(struct m21_acpm_priv *p, u8 reg, u8 *val)
{
	return p->acpm->ops->pmic.read_reg(p->acpm, S2MPU09_ACPM_CHAN,
					   S2MPU09_PMIC_TYPE, reg,
					   S2MPU09_SPEEDY_CHAN, val);
}

static int m21_pmic_write(struct m21_acpm_priv *p, u8 reg, u8 val)
{
	return p->acpm->ops->pmic.write_reg(p->acpm, S2MPU09_ACPM_CHAN,
					    S2MPU09_PMIC_TYPE, reg,
					    S2MPU09_SPEEDY_CHAN, val);
}

static int m21_pmic_update(struct m21_acpm_priv *p, u8 reg, u8 val, u8 mask)
{
	return p->acpm->ops->pmic.update_reg(p->acpm, S2MPU09_ACPM_CHAN,
					     S2MPU09_PMIC_TYPE, reg,
					     S2MPU09_SPEEDY_CHAN, val, mask);
}

static unsigned long m21_cpucl1_get_mhz(struct m21_acpm_priv *p)
{
	u32 con0, pdiv, mdiv, sdiv;

	if (!p->cpucl1_base)
		return 0;
	con0 = readl(p->cpucl1_base + PLL_CON0_CPUCL1);
	if (!con0 || !(con0 & BIT(31)))
		return 0;
	pdiv = (con0 >> 8) & 0x3fU;
	mdiv = (con0 >> 16) & 0x3ffU;
	sdiv = con0 & 0x7U;
	if (!pdiv)
		return 0;
	return (26UL * mdiv) / (pdiv << sdiv);
}

static void m21_cpucl1_set_pms(struct m21_acpm_priv *p, u32 mdiv, u32 pdiv, u32 sdiv)
{
	u32 con0;
	int loops = 5000;

	if (!p->cpucl1_base)
		return;
	con0 = readl(p->cpucl1_base + PLL_CON0_CPUCL1);
	if (!con0 || !(con0 & BIT(31)))
		return;

	/* Bypass PLL to OSCCLK (bit 4 = 0) before reprogramming PMS */
	con0 &= ~BIT(4);
	writel(con0, p->cpucl1_base + PLL_CON0_CPUCL1);
	udelay(50);

	writel(pdiv * 150U, p->cpucl1_base + PLL_LOCKTIME_CPUCL1);
	con0 &= ~((0x3ffU << 16) | (0x3fU << 8) | 0x7U | BIT(4));
	con0 |= BIT(31) | ((mdiv & 0x3ffU) << 16) | ((pdiv & 0x3fU) << 8) | (sdiv & 0x7U);
	writel(con0, p->cpucl1_base + PLL_CON0_CPUCL1);

	while (loops-- > 0) {
		if (readl(p->cpucl1_base + PLL_CON0_CPUCL1) & BIT(29))
			break;
		udelay(1);
	}
	/* Switch MUX_SEL (bit 4 = 1) back to locked PLL */
	con0 = readl(p->cpucl1_base + PLL_CON0_CPUCL1) | BIT(4);
	writel(con0, p->cpucl1_base + PLL_CON0_CPUCL1);
	dev_info(p->dev, "m21_perf: CPUCL1 -> %lu MHz (loops=%d)\n",
		 m21_cpucl1_get_mhz(p), loops);
}

static int m21_tmu_read_zone(struct m21_acpm_priv *p, int idx)
{
	u32 raw, code;
	int temp;

	if (!p->tmu_base)
		return -1;
	if (idx == 0) {
		raw = readl(p->tmu_base + TMU_REG_TEMP1_0);
		code = raw & 0x1ffU;
	} else if (idx == 1) {
		raw = readl(p->tmu_base + TMU_REG_TEMP1_0);
		code = (raw >> 9) & 0x1ffU;
	} else {
		raw = readl(p->tmu_base + TMU_REG_TEMP4_2);
		code = raw & 0x1ffU;
	}
	if (!code || code == 0x1ffU)
		return -1;
	temp = (int)code - (int)p->trim_err[idx] + 25;
	if (temp < 0 || temp > 125)
		return -1;
	return temp;
}

static void m21_set_clocks(struct m21_acpm_priv *p, unsigned long cpu0_hz,
			   unsigned long g3d_hz)
{
	int ret;

	if (p->clk_cpucl0 && cpu0_hz) {
		ret = clk_set_rate(p->clk_cpucl0, cpu0_hz);
		dev_info(p->dev, "m21_perf: CPUCL0 -> %lu MHz (ret=%d, now=%lu MHz)\n",
			 cpu0_hz / 1000000UL, ret,
			 clk_get_rate(p->clk_cpucl0) / 1000000UL);
	}
	if (p->clk_g3d && g3d_hz) {
		ret = clk_set_rate(p->clk_g3d, g3d_hz);
		if (ret && g3d_hz > WARM_G3D_HZ)
			ret = clk_set_rate(p->clk_g3d, WARM_G3D_HZ);
		if (ret && g3d_hz > HOT_G3D_HZ)
			ret = clk_set_rate(p->clk_g3d, HOT_G3D_HZ);
		dev_info(p->dev, "m21_perf: G3D -> %lu MHz (ret=%d, now=%lu MHz)\n",
			 g3d_hz / 1000000UL, ret,
			 clk_get_rate(p->clk_g3d) / 1000000UL);
	}
}

static void m21_thermal_work_fn(struct work_struct *work)
{
	struct m21_acpm_priv *p = container_of(to_delayed_work(work),
					       struct m21_acpm_priv, thermal_work);
	int tg, tl, tb, tmax;

	tg = m21_tmu_read_zone(p, 0);
	tl = m21_tmu_read_zone(p, 1);
	tb = m21_tmu_read_zone(p, 2);
	tmax = max(tb, max(tl, tg));

	if (tmax >= 10 && tmax <= 120) {
		if (tmax >= 90 && p->thermal_state != 2) {
			m21_cpucl1_set_pms(p, 204, 2, 1); /* 1326 MHz */
			m21_set_clocks(p, SAFE_CPUCL0_HZ, HOT_G3D_HZ);
			p->thermal_state = 2;
			dev_warn(p->dev, "m21_tmu: HOT %dC (B=%d L=%d G=%d)\n",
				 tmax, tb, tl, tg);
		} else if (tmax >= 80 && p->thermal_state == 0) {
			m21_cpucl1_set_pms(p, 268, 2, 1); /* 1742 MHz */
			m21_set_clocks(p, 0, WARM_G3D_HZ);
			p->thermal_state = 1;
			dev_info(p->dev, "m21_tmu: WARM %dC (B=%d L=%d G=%d)\n",
				 tmax, tb, tl, tg);
		} else if (tmax <= 72 && p->thermal_state != 0) {
			m21_cpucl1_set_pms(p, 178, 2, 0); /* 2314 MHz */
			m21_set_clocks(p, TARGET_CPUCL0_HZ, TARGET_G3D_HZ);
			p->thermal_state = 0;
			dev_info(p->dev, "m21_tmu: COOL %dC -> MAX TURBO\n", tmax);
		}
	}
	schedule_delayed_work(&p->thermal_work, msecs_to_jiffies(3000));
}

static ssize_t perf_status_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct m21_acpm_priv *p = dev_get_drvdata(dev);
	int tg = m21_tmu_read_zone(p, 0);
	int tl = m21_tmu_read_zone(p, 1);
	int tb = m21_tmu_read_zone(p, 2);
	unsigned long c0 = p->clk_cpucl0 ? clk_get_rate(p->clk_cpucl0) / 1000000UL : 0;
	unsigned long c1 = m21_cpucl1_get_mhz(p);
	unsigned long g3 = p->clk_g3d ? clk_get_rate(p->clk_g3d) / 1000000UL : 0;

	return sysfs_emit(buf, "CPUCL0=%luMHz CPUCL1=%luMHz G3D=%luMHz TEMP_BIG=%dC TEMP_LIT=%dC TEMP_G3D=%dC STATE=%d\n",
			  c0, c1, g3, tb, tl, tg, p->thermal_state);
}
static DEVICE_ATTR_RO(perf_status);

static struct clk *m21_find_pll_clk(struct clk *c, const char *target_name)
{
	int depth;

	for (depth = 0; c && depth < 6; depth++) {
		const char *n = __clk_get_name(c);

		if (n && strstr(n, target_name))
			return c;
		c = clk_get_parent(c);
	}
	return NULL;
}

static int m21_s2mpu09_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *acpm_np, *np;
	struct m21_acpm_priv *p;
	u8 id = 0, v1 = 0, v2 = 0, v3 = 0, v5 = 0;
	int ret, i;

	p = devm_kzalloc(dev, sizeof(*p), GFP_KERNEL);
	if (!p)
		return -ENOMEM;
	p->dev = dev;
	platform_set_drvdata(pdev, p);

	acpm_np = of_parse_phandle(dev->of_node, "samsung,acpm-ipc", 0);
	if (!acpm_np)
		return dev_err_probe(dev, -ENODEV, "missing samsung,acpm-ipc phandle\n");

	p->acpm = (struct acpm_handle *)devm_acpm_get_by_node(dev, acpm_np);
	of_node_put(acpm_np);
	if (IS_ERR(p->acpm))
		return dev_err_probe(dev, PTR_ERR(p->acpm), "deferring ACPM handle\n");

	ret = m21_pmic_read(p, S2MPU09_REG_ID, &id);
	dev_info(dev, "m21_s2mpu09: ACPM ch2 ready ret=%d CHIPID=0x%02x\n", ret, id);

	/* 1. Keep USB LDO12/13/14 + BTP LDO38 enabled */
	m21_pmic_update(p, S2MPU09_REG_L12CTRL, 0xc0, S2MPU09_LDO_EN_MASK);
	m21_pmic_update(p, S2MPU09_REG_L13CTRL, 0xc0, S2MPU09_LDO_EN_MASK);
	m21_pmic_update(p, S2MPU09_REG_L14CTRL, 0xc0, S2MPU09_LDO_EN_MASK);
	m21_pmic_update(p, S2MPU09_REG_L38CTRL, 0xc0, S2MPU09_LDO_EN_MASK);

	/* 2. Safe S2MPU09 Bucks BEFORE turbo: BIG=1200mV, LIT=1100mV, G3D=1050mV */
	m21_pmic_read(p, S2MPU09_REG_B1OUT, &v1);
	m21_pmic_read(p, S2MPU09_REG_B2OUT, &v2);
	m21_pmic_read(p, S2MPU09_REG_B3OUT, &v3);
	m21_pmic_read(p, S2MPU09_REG_B5OUT, &v5);
	dev_info(dev, "m21_perf: boot bucks MIF=%umV BIG=%umV LIT=%umV G3D=%umV\n",
		 S2MPU09_BUCK_UV(v1) / 1000U, S2MPU09_BUCK_UV(v2) / 1000U,
		 S2MPU09_BUCK_UV(v3) / 1000U, S2MPU09_BUCK_UV(v5) / 1000U);

	if (S2MPU09_BUCK_UV(v2) < 1200000U)
		m21_pmic_write(p, S2MPU09_REG_B2OUT, S2MPU09_BUCK_REG(1200));
	if (S2MPU09_BUCK_UV(v3) < 1100000U)
		m21_pmic_write(p, S2MPU09_REG_B3OUT, S2MPU09_BUCK_REG(1100));
	if (S2MPU09_BUCK_UV(v5) < 1050000U)
		m21_pmic_write(p, S2MPU09_REG_B5OUT, S2MPU09_BUCK_REG(1050));
	usleep_range(5000, 10000);

	m21_pmic_read(p, S2MPU09_REG_B2OUT, &v2);
	m21_pmic_read(p, S2MPU09_REG_B3OUT, &v3);
	m21_pmic_read(p, S2MPU09_REG_B5OUT, &v5);
	dev_info(dev, "m21_perf: turbo bucks BIG=%umV LIT=%umV G3D=%umV\n",
		 S2MPU09_BUCK_UV(v2) / 1000U, S2MPU09_BUCK_UV(v3) / 1000U,
		 S2MPU09_BUCK_UV(v5) / 1000U);

	/* 3. CPUCL0 (1742 MHz) + G3D (1053 MHz) + CPUCL1 (2314 MHz) */
	np = of_find_compatible_node(NULL, NULL, "samsung,exynos9610-cmu-cpucl0");
	if (np) {
		struct of_phandle_args clkspec = { .np = np, .args_count = 1, .args = { 1 } };
		struct clk *c = of_clk_get_from_provider(&clkspec);

		of_node_put(np);
		if (!IS_ERR(c))
			p->clk_cpucl0 = c;
	}
	np = of_find_compatible_node(NULL, NULL, "arm,mali-bifrost");
	if (np) {
		struct clk *c = of_clk_get_by_name(np, "core");

		of_node_put(np);
		if (!IS_ERR(c)) {
			struct clk *pll = m21_find_pll_clk(c, "fout_g3d_pll");

			p->clk_g3d = pll ? pll : c;
		}
	}
	m21_set_clocks(p, TARGET_CPUCL0_HZ, TARGET_G3D_HZ);

	p->cpucl1_base = devm_ioremap(dev, CMU_CPUCL1_PHYS, CMU_CPUCL1_SIZE);
	if (p->cpucl1_base) {
		dev_info(dev, "m21_perf: boot CPUCL1=%lu MHz\n", m21_cpucl1_get_mhz(p));
		m21_cpucl1_set_pms(p, 178, 2, 0); /* 2314 MHz */
	}

	/* 4. Direct MMIO 0x10070000 TMU live degC (9-bit TEM1051X trim) + auto-throttle */
	p->tmu_base = devm_ioremap(dev, EXYNOS9611_TMU_PHYS, EXYNOS9611_TMU_SIZE);
	if (p->tmu_base) {
		u32 ctrl = readl(p->tmu_base + TMU_REG_CONTROL);
		if (!(ctrl & 0x1U)) {
			writel(ctrl | 0x1U, p->tmu_base + TMU_REG_CONTROL);
			usleep_range(2000, 4000);
		}
		for (i = 0; i < 3; i++) {
			u32 tr = readl(p->tmu_base + TMU_REG_TRIMINFO(i)) & 0x1ffU;

			p->trim_err[i] = (tr >= 20 && tr <= 500) ? tr : 285;
		}
		dev_info(dev, "m21_tmu: trim=(%u,%u,%u) C=(B=%d L=%d G=%d)\n",
			 p->trim_err[2], p->trim_err[1], p->trim_err[0],
			 m21_tmu_read_zone(p, 2), m21_tmu_read_zone(p, 1),
			 m21_tmu_read_zone(p, 0));
		INIT_DELAYED_WORK(&p->thermal_work, m21_thermal_work_fn);
		schedule_delayed_work(&p->thermal_work, msecs_to_jiffies(3000));
	}

	device_create_file(dev, &dev_attr_perf_status);
	return 0;
}

static void m21_s2mpu09_remove(struct platform_device *pdev)
{
	struct m21_acpm_priv *p = platform_get_drvdata(pdev);

	if (p->tmu_base)
		cancel_delayed_work_sync(&p->thermal_work);
	device_remove_file(&pdev->dev, &dev_attr_perf_status);
}

static const struct of_device_id m21_s2mpu09_of_match[] = {
	{ .compatible = "samsung,m21-s2mpu09-usb" },
	{ }
};
MODULE_DEVICE_TABLE(of, m21_s2mpu09_of_match);

static struct platform_driver m21_s2mpu09_driver = {
	.probe  = m21_s2mpu09_probe,
	.remove = m21_s2mpu09_remove,
	.driver = {
		.name = "m21-s2mpu09-usb",
		.of_match_table = m21_s2mpu09_of_match,
	},
};
module_platform_driver(m21_s2mpu09_driver);
MODULE_LICENSE("GPL");
