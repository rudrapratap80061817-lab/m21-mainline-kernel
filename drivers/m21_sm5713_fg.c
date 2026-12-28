// SPDX-License-Identifier: GPL-2.0
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/power_supply.h>
#include <linux/property.h>
#include <linux/workqueue.h>

#define SM5713_FG_REG_SOC          0x05
#define SM5713_FG_REG_VOLTAGE_VBAT 0x07
#define SM5713_FG_REG_CURRENT      0x08

#define SM5713_CHG_I2C_ADDR        0x49
#define SM5713_CHG_REG_STATUS1     0x0D
#define SM5713_CHG_REG_STATUS2     0x0E
#define SM5713_CHG_REG_CNTL2       0x14
#define SM5713_CHG_REG_BSTCNTL1	0x23
#define SM5713_CHG_OPMODE_CHG_ON   0x05
#define SM5713_CHG_OPMODE_USB_OTG  0x07

#define SM5713_MUIC_I2C_ADDR       0x25
#define SM5713_MUIC_REG_DEVID      0x00
#define SM5713_MUIC_REG_CNTL       0x05
#define SM5713_MUIC_CNTL_NSW_OPEN  (1 << 5)
#define SM5713_MUIC_REG_MANUAL_SW  0x06
#define SM5713_MUIC_REG_CFG1       0x68
#define SM5713_MUIC_MANUAL_SW_BIT  (1 << 2)
#define SM5713_MUIC_MANSW_USB      0x09

struct m21_sm5713_fg {
	struct i2c_client *client;
	struct i2c_client *chg_client;
	struct i2c_client *muic_client;
	struct power_supply *bat_psy;
	struct power_supply *usb_psy;
	struct delayed_work poll_work;
	int last_online;
	int last_status;
	int last_soc;
	bool otg_enabled;
};


static noinline void sm5713_unlock_wdt_and_charge(struct i2c_client *chg) {
    /* Clear expired WDT lock & disable WDT (0x22: 0x40 then 0x00) */
    i2c_smbus_write_byte_data(chg, 0x22, 0x40);
    i2c_smbus_write_byte_data(chg, 0x22, 0x00);
    /* VBUS input limit 1500mA (0x38), CHG current 1800mA (0x22) */
    i2c_smbus_write_byte_data(chg, 0x15, 0x38);
    i2c_smbus_write_byte_data(chg, 0x18, 0x22);
    /* Enable ENQ4FET (CNTL1 0x13 bit 3 = 0x08) */
    i2c_smbus_write_byte_data(chg, 0x13, i2c_smbus_read_byte_data(chg, 0x13) | 0x08);
}

static int m21_sm5713_get_soc(struct i2c_client *client)
{
	s32 raw = i2c_smbus_read_word_data(client, SM5713_FG_REG_SOC);
	int soc;

	if (raw < 0)
		return raw;
	if (raw & 0x8000)
		return 0;
	soc = (raw & 0x7f00) >> 8;
	return soc > 100 ? 100 : soc;
}

static int m21_sm5713_get_vbat_uv(struct i2c_client *client)
{
	s32 raw = i2c_smbus_read_word_data(client, SM5713_FG_REG_VOLTAGE_VBAT);
	int mv;

	if (raw < 0)
		return raw;
	mv = ((raw & 0x3fff) * 1000) >> 11;
	return mv * 1000;
}

static int m21_sm5713_get_usb_online(struct m21_sm5713_fg *fg)
{
	s32 st1;

	if (!fg->chg_client || fg->otg_enabled)
		return 0;
	st1 = i2c_smbus_read_byte_data(fg->chg_client, SM5713_CHG_REG_STATUS1);
	if (st1 < 0)
		return 0;
	return (st1 & 0x01) ? 1 : 0;
}

static int m21_sm5713_get_chg_status(struct m21_sm5713_fg *fg)
{
	s32 st1, st2;

	if (!fg->chg_client || fg->otg_enabled)
		return POWER_SUPPLY_STATUS_DISCHARGING;

	st1 = i2c_smbus_read_byte_data(fg->chg_client, SM5713_CHG_REG_STATUS1);
	st2 = i2c_smbus_read_byte_data(fg->chg_client, SM5713_CHG_REG_STATUS2);
	if (st1 < 0 || st2 < 0)
		return POWER_SUPPLY_STATUS_UNKNOWN;

	if (!(st1 & 0x01))
		return POWER_SUPPLY_STATUS_DISCHARGING;
	if (st2 & 0x20)
		return POWER_SUPPLY_STATUS_FULL;
	if (st2 & 0x08)
		return POWER_SUPPLY_STATUS_CHARGING;
	return POWER_SUPPLY_STATUS_NOT_CHARGING;
}

static void m21_sm5713_muic_set_otg_path(struct m21_sm5713_fg *fg, bool enable)
{
	s32 cfg1;
	u8 new_cfg1;

	if (!fg->muic_client)
		return;

	cfg1 = i2c_smbus_read_byte_data(fg->muic_client, SM5713_MUIC_REG_CFG1);
	if (cfg1 < 0) {
		dev_warn(&fg->client->dev, "m21_sm5713 muic read CFG1 failed: %d\n", cfg1);
		return;
	}

	if (enable) {
		i2c_smbus_write_byte_data(fg->muic_client, SM5713_MUIC_REG_MANUAL_SW,
					  SM5713_MUIC_MANSW_USB);
		new_cfg1 = (u8)cfg1 | SM5713_MUIC_MANUAL_SW_BIT;
		{
			s32 cntl = i2c_smbus_read_byte_data(fg->muic_client, SM5713_MUIC_REG_CNTL);
			if (cntl >= 0) {
				u8 new_cntl = (u8)cntl | SM5713_MUIC_CNTL_NSW_OPEN;
				i2c_smbus_write_byte_data(fg->muic_client, SM5713_MUIC_REG_CNTL, new_cntl);
				dev_info(&fg->client->dev, "m21_sm5713 muic CNTL: 0x%02x->0x%02x\n", cntl & 0xff, new_cntl);
			}
		}
	} else {
		new_cfg1 = (u8)cfg1 & ~SM5713_MUIC_MANUAL_SW_BIT;
	}
	i2c_smbus_write_byte_data(fg->muic_client, SM5713_MUIC_REG_CFG1, new_cfg1);
	dev_info(&fg->client->dev, "m21_sm5713 muic otg=%d CFG1: 0x%02x->0x%02x MANSW=0x%02x\n",
		 enable, cfg1 & 0xff, new_cfg1, enable ? SM5713_MUIC_MANSW_USB : 0);
}

static int m21_sm5713_set_otg(struct m21_sm5713_fg *fg, bool enable)
{
	s32 st1, cntl2;
	u8 val;

	if (!fg->chg_client)
		return -ENODEV;

	if (enable) {
		st1 = i2c_smbus_read_byte_data(fg->chg_client, SM5713_CHG_REG_STATUS1);
		if (st1 >= 0 && (st1 & 0x01) && !fg->otg_enabled) {
			dev_warn(&fg->client->dev, "otg_vbus: charger VBUS present, refusing OTG boost\n");
			return -EBUSY;
		}
	}

	cntl2 = i2c_smbus_read_byte_data(fg->chg_client, SM5713_CHG_REG_CNTL2);
	if (cntl2 < 0)
		return cntl2;

	if (enable) {
		s32 bst = i2c_smbus_read_byte_data(fg->chg_client, SM5713_CHG_REG_BSTCNTL1);
		if (bst >= 0)
			i2c_smbus_write_byte_data(fg->chg_client, SM5713_CHG_REG_BSTCNTL1, (bst & 0x30) | (0x2 << 6) | 0x7);
	}
	val = (cntl2 & 0xF0) | (enable ? SM5713_CHG_OPMODE_USB_OTG : SM5713_CHG_OPMODE_CHG_ON);
	sm5713_unlock_wdt_and_charge(fg->chg_client);
	if (i2c_smbus_write_byte_data(fg->chg_client, SM5713_CHG_REG_CNTL2, val) < 0)
		return -EIO;

	m21_sm5713_muic_set_otg_path(fg, enable);
	fg->otg_enabled = enable;
	dev_info(&fg->client->dev, "m21_sm5713 otg_vbus=%d (CNTL2=0x%02x)\n", enable, val);
	power_supply_changed(fg->bat_psy);
	power_supply_changed(fg->usb_psy);
	return 0;
}

static ssize_t otg_vbus_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct m21_sm5713_fg *fg = dev_get_drvdata(dev);
	return sysfs_emit(buf, "%d\n", fg->otg_enabled ? 1 : 0);
}

static ssize_t otg_vbus_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct m21_sm5713_fg *fg = dev_get_drvdata(dev);
	bool val;
	int ret;

	ret = kstrtobool(buf, &val);
	if (ret)
		return ret;
	ret = m21_sm5713_set_otg(fg, val);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(otg_vbus);

static void m21_sm5713_poll_work(struct work_struct *work)
{
	struct m21_sm5713_fg *fg = container_of(to_delayed_work(work),
						struct m21_sm5713_fg, poll_work);
	int online = m21_sm5713_get_usb_online(fg);
	int status = m21_sm5713_get_chg_status(fg);
	int soc = m21_sm5713_get_soc(fg->client);

	if (online != fg->last_online || status != fg->last_status || soc != fg->last_soc) {
		fg->last_online = online;
		fg->last_status = status;
		fg->last_soc = soc;
		power_supply_changed(fg->usb_psy);
		power_supply_changed(fg->bat_psy);
	}
	schedule_delayed_work(&fg->poll_work, msecs_to_jiffies(2000));
}

static int m21_sm5713_bat_get_prop(struct power_supply *psy,
				   enum power_supply_property psp,
				   union power_supply_propval *val)
{
	struct m21_sm5713_fg *fg = power_supply_get_drvdata(psy);
	int ret;

	switch (psp) {
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = 1;
		return 0;
	case POWER_SUPPLY_PROP_HEALTH:
		val->intval = POWER_SUPPLY_HEALTH_GOOD;
		return 0;
	case POWER_SUPPLY_PROP_TECHNOLOGY:
		val->intval = POWER_SUPPLY_TECHNOLOGY_LION;
		return 0;
	case POWER_SUPPLY_PROP_CAPACITY:
		ret = m21_sm5713_get_soc(fg->client);
		if (ret < 0)
			return ret;
		val->intval = ret;
		return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		ret = m21_sm5713_get_vbat_uv(fg->client);
		if (ret < 0)
			return ret;
		val->intval = ret;
		return 0;
	case POWER_SUPPLY_PROP_STATUS:
		val->intval = m21_sm5713_get_chg_status(fg);
		return 0;
	default:
		return -EINVAL;
	}
}

static int m21_sm5713_usb_get_prop(struct power_supply *psy,
				   enum power_supply_property psp,
				   union power_supply_propval *val)
{
	struct m21_sm5713_fg *fg = power_supply_get_drvdata(psy);

	if (psp == POWER_SUPPLY_PROP_ONLINE) {
		val->intval = m21_sm5713_get_usb_online(fg);
		return 0;
	}
	return -EINVAL;
}

static enum power_supply_property m21_sm5713_bat_props[] = {
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
};

static enum power_supply_property m21_sm5713_usb_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
};

static const struct power_supply_desc m21_sm5713_bat_desc = {
	.name = "battery",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = m21_sm5713_bat_props,
	.num_properties = ARRAY_SIZE(m21_sm5713_bat_props),
	.get_property = m21_sm5713_bat_get_prop,
};

static const struct power_supply_desc m21_sm5713_usb_desc = {
	.name = "usb",
	.type = POWER_SUPPLY_TYPE_USB,
	.properties = m21_sm5713_usb_props,
	.num_properties = ARRAY_SIZE(m21_sm5713_usb_props),
	.get_property = m21_sm5713_usb_get_prop,
};

static int m21_sm5713_probe(struct i2c_client *client)
{
	struct m21_sm5713_fg *fg;
	struct power_supply_config cfg = {};
	s32 st1, st2;

	fg = devm_kzalloc(&client->dev, sizeof(*fg), GFP_KERNEL);
	if (!fg)
		return -ENOMEM;

	fg->client = client;
	i2c_set_clientdata(client, fg);

	fg->chg_client = i2c_new_dummy_device(client->adapter, SM5713_CHG_I2C_ADDR);
	if (IS_ERR(fg->chg_client)) {
		dev_warn(&client->dev, "failed to attach 0x49 charger dummy\n");
		fg->chg_client = NULL;
	}

	fg->muic_client = i2c_new_dummy_device(client->adapter, SM5713_MUIC_I2C_ADDR);
	if (IS_ERR(fg->muic_client)) {
		dev_warn(&client->dev, "failed to attach 0x25 muic dummy\n");
		fg->muic_client = NULL;
	} else {
		s32 mid = i2c_smbus_read_byte_data(fg->muic_client, SM5713_MUIC_REG_DEVID);
		dev_info(&client->dev, "m21_sm5713 muic 0x25 attached (devid=0x%02x)\n", mid & 0xff);
	}

	cfg.drv_data = fg;
	cfg.fwnode = dev_fwnode(&client->dev);

	fg->bat_psy = devm_power_supply_register(&client->dev, &m21_sm5713_bat_desc, &cfg);
	if (IS_ERR(fg->bat_psy)) {
		if (fg->chg_client)
			i2c_unregister_device(fg->chg_client);
		return PTR_ERR(fg->bat_psy);
	}

	cfg.fwnode = NULL;
	fg->usb_psy = devm_power_supply_register(&client->dev, &m21_sm5713_usb_desc, &cfg);
	if (IS_ERR(fg->usb_psy)) {
		if (fg->chg_client)
			i2c_unregister_device(fg->chg_client);
		return PTR_ERR(fg->usb_psy);
	}

	device_create_file(&client->dev, &dev_attr_otg_vbus);

	fg->last_online = m21_sm5713_get_usb_online(fg);
	fg->last_status = m21_sm5713_get_chg_status(fg);
	fg->last_soc = m21_sm5713_get_soc(client);

	if (fg->chg_client)
		sm5713_unlock_wdt_and_charge(fg->chg_client);
	st1 = fg->chg_client ? i2c_smbus_read_byte_data(fg->chg_client, SM5713_CHG_REG_STATUS1) : -1;
	st2 = fg->chg_client ? i2c_smbus_read_byte_data(fg->chg_client, SM5713_CHG_REG_STATUS2) : -1;
	dev_info(&client->dev, "m21_sm5713 probed: soc=%d%% vbat=%dmV usb=%d st1=0x%02x st2=0x%02x\n",
		 fg->last_soc, m21_sm5713_get_vbat_uv(client) / 1000,
		 fg->last_online, st1 & 0xff, st2 & 0xff);

	INIT_DELAYED_WORK(&fg->poll_work, m21_sm5713_poll_work);
	schedule_delayed_work(&fg->poll_work, msecs_to_jiffies(2000));
	return 0;
}

static void m21_sm5713_remove(struct i2c_client *client)
{
	struct m21_sm5713_fg *fg = i2c_get_clientdata(client);

	cancel_delayed_work_sync(&fg->poll_work);
	device_remove_file(&client->dev, &dev_attr_otg_vbus);
	if (fg->muic_client)
		i2c_unregister_device(fg->muic_client);
	if (fg->chg_client)
		i2c_unregister_device(fg->chg_client);
}

static const struct of_device_id m21_sm5713_of_match[] = {
	{ .compatible = "siliconmitus,sm5713-fg" },
	{ }
};
MODULE_DEVICE_TABLE(of, m21_sm5713_of_match);

static struct i2c_driver m21_sm5713_driver = {
	.driver = {
		.name = "m21-sm5713-fg",
		.of_match_table = m21_sm5713_of_match,
	},
	.probe = m21_sm5713_probe,
	.remove = m21_sm5713_remove,
};
module_i2c_driver(m21_sm5713_driver);

MODULE_DESCRIPTION("Samsung M21 SM5713 Charger, Fuel Gauge & 5V OTG VBUS Driver");
MODULE_LICENSE("GPL");
