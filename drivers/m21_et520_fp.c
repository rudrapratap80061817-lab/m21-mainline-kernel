// SPDX-License-Identifier: GPL-2.0
/*
 * Samsung Galaxy M21 (SM-M215F) EgisTec ET520 Fingerprint Driver (v3)
 * Direct GPIO-SPI probe, /dev/esfp0 misc node, DRDY touch IRQ, and sysfs.
 */
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/sysfs.h>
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
	struct miscdevice miscdev;
	struct delayed_work probe_work;
	struct mutex lock;
	int irq;
	atomic_t irq_count;
	u8 st0, fd0, fe0, ff0;
	u8 st3, fd3, fe3, ff3;
	bool ready;
	bool probed;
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

static void et520_hw_reset_and_probe(struct m21_et520 *fp)
{
	mutex_lock(&fp->lock);
	gpiod_set_value_cansleep(fp->ldo, 1);
	msleep(15);
	gpiod_set_value_cansleep(fp->rst, 0);
	msleep(10);
	gpiod_set_value_cansleep(fp->rst, 1);
	msleep(25);

	fp->st0 = et520_read_reg(fp, 0x00, false);
	fp->fd0 = et520_read_reg(fp, 0xFD, false);
	fp->fe0 = et520_read_reg(fp, 0xFE, false);
	fp->ff0 = et520_read_reg(fp, 0xFF, false);

	fp->st3 = et520_read_reg(fp, 0x00, true);
	fp->fd3 = et520_read_reg(fp, 0xFD, true);
	fp->fe3 = et520_read_reg(fp, 0xFE, true);
	fp->ff3 = et520_read_reg(fp, 0xFF, true);

	fp->ready = (fp->st0 == 0xAA || fp->st3 == 0xAA);
	fp->probed = true;
	mutex_unlock(&fp->lock);

	dev_info(fp->dev, "m21_et520: drdy=%d MODE0[00=%02x ID=%02x %02x %02x] MODE3[00=%02x ID=%02x %02x %02x] ready=%d\n",
		 gpiod_get_value_cansleep(fp->drdy),
		 fp->st0, fp->fd0, fp->fe0, fp->ff0,
		 fp->st3, fp->fd3, fp->fe3, fp->ff3,
		 fp->ready ? 1 : 0);
}

static irqreturn_t et520_drdy_irq(int irq, void *data)
{
	struct m21_et520 *fp = data;

	atomic_inc(&fp->irq_count);
	return IRQ_HANDLED;
}

static ssize_t status_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct m21_et520 *fp = dev_get_drvdata(dev);

	return sysfs_emit(buf, "probed=%d ready=%d drdy=%d irq_count=%d node=/dev/esfp0\n",
			  fp->probed ? 1 : 0, fp->ready ? 1 : 0,
			  gpiod_get_value_cansleep(fp->drdy),
			  atomic_read(&fp->irq_count));
}
static DEVICE_ATTR_RO(status);

static ssize_t reg_dump_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct m21_et520 *fp = dev_get_drvdata(dev);

	return sysfs_emit(buf, "MODE0 00=%02x ID=%02x %02x %02x | MODE3 00=%02x ID=%02x %02x %02x\n",
			  fp->st0, fp->fd0, fp->fe0, fp->ff0,
			  fp->st3, fp->fd3, fp->fe3, fp->ff3);
}
static DEVICE_ATTR_RO(reg_dump);

static ssize_t irq_count_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct m21_et520 *fp = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", atomic_read(&fp->irq_count));
}
static DEVICE_ATTR_RO(irq_count);

static ssize_t reset_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct m21_et520 *fp = dev_get_drvdata(dev);

	et520_hw_reset_and_probe(fp);
	return count;
}
static DEVICE_ATTR_WO(reset);

static const struct file_operations et520_fops = {
	.owner = THIS_MODULE,
};

static void m21_et520_probe_work(struct work_struct *work)
{
	struct m21_et520 *fp = container_of(work, struct m21_et520, probe_work.work);

	et520_hw_reset_and_probe(fp);
}

static int m21_et520_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct m21_et520 *fp;
	int ret;

	fp = devm_kzalloc(dev, sizeof(*fp), GFP_KERNEL);
	if (!fp)
		return -ENOMEM;
	fp->dev = dev;
	mutex_init(&fp->lock);
	atomic_set(&fp->irq_count, 0);
	platform_set_drvdata(pdev, fp);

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

	fp->miscdev.minor = MISC_DYNAMIC_MINOR;
	fp->miscdev.name = "esfp0";
	fp->miscdev.fops = &et520_fops;
	fp->miscdev.mode = 0660;
	ret = misc_register(&fp->miscdev);
	if (ret)
		dev_warn(dev, "m21_et520: misc_register /dev/esfp0 failed: %d\n", ret);

	fp->irq = gpiod_to_irq(fp->drdy);
	if (fp->irq >= 0) {
		ret = devm_request_threaded_irq(dev, fp->irq, NULL, et520_drdy_irq,
						IRQF_TRIGGER_RISING | IRQF_ONESHOT,
						"m21-et520-drdy", fp);
		if (ret)
			dev_warn(dev, "m21_et520: irq request failed: %d\n", ret);
	}

	device_create_file(dev, &dev_attr_status);
	device_create_file(dev, &dev_attr_reg_dump);
	device_create_file(dev, &dev_attr_irq_count);
	device_create_file(dev, &dev_attr_reset);

	INIT_DELAYED_WORK(&fp->probe_work, m21_et520_probe_work);
	schedule_delayed_work(&fp->probe_work, msecs_to_jiffies(2000));
	return 0;
}

static void m21_et520_remove(struct platform_device *pdev)
{
	struct m21_et520 *fp = platform_get_drvdata(pdev);

	cancel_delayed_work_sync(&fp->probe_work);
	device_remove_file(&pdev->dev, &dev_attr_reset);
	device_remove_file(&pdev->dev, &dev_attr_irq_count);
	device_remove_file(&pdev->dev, &dev_attr_reg_dump);
	device_remove_file(&pdev->dev, &dev_attr_status);
	misc_deregister(&fp->miscdev);
}

static const struct of_device_id m21_et520_of_match[] = {
	{ .compatible = "samsung,m21-et520-fp" },
	{ }
};
MODULE_DEVICE_TABLE(of, m21_et520_of_match);

static struct platform_driver m21_et520_driver = {
	.probe = m21_et520_probe,
	.remove = m21_et520_remove,
	.driver = {
		.name = "m21-et520-fp",
		.of_match_table = m21_et520_of_match,
	},
};
module_platform_driver(m21_et520_driver);
MODULE_DESCRIPTION("Samsung Galaxy M21 ET520 Fingerprint Driver v3");
MODULE_LICENSE("GPL");
