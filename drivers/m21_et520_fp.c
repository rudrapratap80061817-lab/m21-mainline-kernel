// SPDX-License-Identifier: GPL-2.0
/*
 * Samsung Galaxy M21 (SM-M215F) EgisTec ET520 Fingerprint SPI Probe (v2)
 * Waits 2s for S2MPU09 LDO38 (VDD_BTP_3P3), then probes Mode 0 & Mode 3.
 */
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/gpio/consumer.h>
#include <linux/delay.h>
#include <linux/workqueue.h>

#define ET520_OP_REG_R 0x20

struct m21_et520 {
	struct device *dev;
	struct gpio_desc *ldo;
	struct gpio_desc *rst;
	struct gpio_desc *drdy;
	struct gpio_desc *clk;
	struct gpio_desc *mosi;
	struct gpio_desc *miso;
	struct gpio_desc *cs;
	struct delayed_work probe_work;
};

static u8 et520_xfer_byte(struct m21_et520 *fp, u8 tx, bool mode3)
{
	u8 rx = 0;
	int i;

	for (i = 7; i >= 0; i--) {
		if (mode3) {
			gpiod_set_value_cansleep(fp->clk, 0);
			gpiod_set_value_cansleep(fp->mosi, (tx >> i) & 1);
			udelay(5);
			gpiod_set_value_cansleep(fp->clk, 1);
			udelay(5);
			rx = (rx << 1) | (gpiod_get_value_cansleep(fp->miso) ? 1 : 0);
		} else {
			gpiod_set_value_cansleep(fp->mosi, (tx >> i) & 1);
			udelay(5);
			gpiod_set_value_cansleep(fp->clk, 1);
			udelay(5);
			rx = (rx << 1) | (gpiod_get_value_cansleep(fp->miso) ? 1 : 0);
			gpiod_set_value_cansleep(fp->clk, 0);
		}
	}
	return rx;
}

static u8 et520_read_reg(struct m21_et520 *fp, u8 addr, bool mode3)
{
	u8 r2;

	gpiod_set_value_cansleep(fp->clk, mode3 ? 1 : 0);
	udelay(5);
	gpiod_set_value_cansleep(fp->cs, 0);
	udelay(5);
	et520_xfer_byte(fp, ET520_OP_REG_R, mode3);
	et520_xfer_byte(fp, addr, mode3);
	r2 = et520_xfer_byte(fp, 0x00, mode3);
	udelay(5);
	gpiod_set_value_cansleep(fp->cs, 1);
	udelay(10);
	return r2;
}

static void m21_et520_probe_work(struct work_struct *work)
{
	struct m21_et520 *fp = container_of(work, struct m21_et520, probe_work.work);
	struct device *dev = fp->dev;
	u8 st0, fd0, fe0, ff0, st3, fd3, fe3, ff3;

	gpiod_set_value_cansleep(fp->ldo, 1);
	msleep(15);
	gpiod_set_value_cansleep(fp->rst, 0);
	msleep(10);
	gpiod_set_value_cansleep(fp->rst, 1);
	msleep(25);

	st0 = et520_read_reg(fp, 0x00, false);
	fd0 = et520_read_reg(fp, 0xFD, false);
	fe0 = et520_read_reg(fp, 0xFE, false);
	ff0 = et520_read_reg(fp, 0xFF, false);

	st3 = et520_read_reg(fp, 0x00, true);
	fd3 = et520_read_reg(fp, 0xFD, true);
	fe3 = et520_read_reg(fp, 0xFE, true);
	ff3 = et520_read_reg(fp, 0xFF, true);

	dev_info(dev, "m21_et520: drdy=%d MODE0[00=%02x ID=%02x %02x %02x] MODE3[00=%02x ID=%02x %02x %02x]\n",
		 gpiod_get_value_cansleep(fp->drdy),
		 st0, fd0, fe0, ff0, st3, fd3, fe3, ff3);

	if (st0 == 0xAA || st3 == 0xAA)
		dev_info(dev, "m21_et520: ET520 READY (0xAA) OVER DIRECT GPIO-SPI!\n");
}

static int m21_et520_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct m21_et520 *fp;

	fp = devm_kzalloc(dev, sizeof(*fp), GFP_KERNEL);
	if (!fp)
		return -ENOMEM;
	fp->dev = dev;

	fp->ldo  = devm_gpiod_get(dev, "ldo", GPIOD_OUT_LOW);
	fp->rst  = devm_gpiod_get(dev, "rst", GPIOD_OUT_LOW);
	fp->drdy = devm_gpiod_get(dev, "drdy", GPIOD_IN);
	fp->clk  = devm_gpiod_get(dev, "clk", GPIOD_OUT_LOW);
	fp->mosi = devm_gpiod_get(dev, "mosi", GPIOD_OUT_LOW);
	fp->miso = devm_gpiod_get(dev, "miso", GPIOD_IN);
	fp->cs   = devm_gpiod_get(dev, "cs", GPIOD_OUT_HIGH);

	if (IS_ERR(fp->ldo) || IS_ERR(fp->rst) || IS_ERR(fp->drdy) ||
	    IS_ERR(fp->clk) || IS_ERR(fp->mosi) || IS_ERR(fp->miso) ||
	    IS_ERR(fp->cs)) {
		dev_info(dev, "m21_et520: gpios unavailable, skipping probe\n");
		return 0;
	}

	INIT_DELAYED_WORK(&fp->probe_work, m21_et520_probe_work);
	schedule_delayed_work(&fp->probe_work, msecs_to_jiffies(2000));
	return 0;
}

static const struct of_device_id m21_et520_of_match[] = {
	{ .compatible = "samsung,m21-et520-fp" },
	{ }
};
MODULE_DEVICE_TABLE(of, m21_et520_of_match);

static struct platform_driver m21_et520_driver = {
	.probe = m21_et520_probe,
	.driver = {
		.name = "m21-et520-fp",
		.of_match_table = m21_et520_of_match,
	},
};
module_platform_driver(m21_et520_driver);
MODULE_DESCRIPTION("Samsung Galaxy M21 ET520 Fingerprint GPIO-SPI Probe v2");
MODULE_LICENSE("GPL");
