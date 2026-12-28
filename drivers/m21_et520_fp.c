// SPDX-License-Identifier: GPL-2.0
/*
 * Samsung Galaxy M21 (SM-M215F) EgisTec ET520 Fingerprint SPI Probe
 * Uses GPIO-SPI (gpp2-4/5/6/7) + LDO (gpg2-7) + RST (gpg3-0) + DRDY (gpa0-5)
 */
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/gpio/consumer.h>
#include <linux/delay.h>

#define ET520_OP_REG_R 0x20

struct m21_et520 {
	struct gpio_desc *ldo;
	struct gpio_desc *rst;
	struct gpio_desc *drdy;
	struct gpio_desc *clk;
	struct gpio_desc *mosi;
	struct gpio_desc *miso;
	struct gpio_desc *cs;
};

static u8 et520_spi_xfer_byte(struct m21_et520 *fp, u8 tx)
{
	u8 rx = 0;
	int i;

	for (i = 7; i >= 0; i--) {
		gpiod_set_value_cansleep(fp->mosi, (tx >> i) & 1);
		udelay(5);
		gpiod_set_value_cansleep(fp->clk, 1);
		udelay(5);
		rx = (rx << 1) | (gpiod_get_value_cansleep(fp->miso) ? 1 : 0);
		gpiod_set_value_cansleep(fp->clk, 0);
	}
	return rx;
}

static u8 et520_read_reg(struct m21_et520 *fp, u8 addr)
{
	u8 r0, r1, r2;

	gpiod_set_value_cansleep(fp->cs, 0);
	udelay(5);
	r0 = et520_spi_xfer_byte(fp, ET520_OP_REG_R);
	r1 = et520_spi_xfer_byte(fp, addr);
	r2 = et520_spi_xfer_byte(fp, 0x00);
	udelay(5);
	gpiod_set_value_cansleep(fp->cs, 1);
	udelay(10);
	(void)r0;
	(void)r1;
	return r2;
}

static int m21_et520_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct m21_et520 *fp;
	u8 buf[16];
	int i, nonzero = 0, not_ff = 0;

	fp = devm_kzalloc(dev, sizeof(*fp), GFP_KERNEL);
	if (!fp)
		return -ENOMEM;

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

	/* Power on ET520 LDO and release reset */
	gpiod_set_value_cansleep(fp->ldo, 1);
	msleep(10);
	gpiod_set_value_cansleep(fp->rst, 0);
	msleep(10);
	gpiod_set_value_cansleep(fp->rst, 1);
	msleep(20);

	for (i = 0; i < 16; i++) {
		buf[i] = et520_read_reg(fp, i);
		if (buf[i] != 0x00)
			nonzero++;
		if (buf[i] != 0xff)
			not_ff++;
	}

	dev_info(dev, "m21_et520: drdy=%d regs[00..0f]=%*ph\n",
		 gpiod_get_value_cansleep(fp->drdy), 16, buf);

	if (nonzero && not_ff)
		dev_info(dev, "m21_et520: SENSOR RESPONDED OVER DIRECT GPIO-SPI\n");
	else
		dev_info(dev, "m21_et520: bus stuck (all 0x00 or 0xff) - check power/TZ\n");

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
MODULE_DESCRIPTION("Samsung Galaxy M21 ET520 Fingerprint GPIO-SPI Probe");
MODULE_LICENSE("GPL");
