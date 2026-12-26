// SPDX-License-Identifier: GPL-2.0
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/power_supply.h>
#include <linux/property.h>

#define SM5713_FG_REG_SOC          0x05
#define SM5713_FG_REG_VOLTAGE_VBAT 0x07
#define SM5713_FG_REG_CURRENT      0x08

struct m21_sm5713_fg {
	struct i2c_client *client;
	struct power_supply *psy;
};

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

static int m21_sm5713_get_prop(struct power_supply *psy,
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
	case POWER_SUPPLY_PROP_STATUS: {
		int soc = m21_sm5713_get_soc(fg->client);
		s32 cur = i2c_smbus_read_word_data(fg->client, SM5713_FG_REG_CURRENT);

		if (soc >= 100)
			val->intval = POWER_SUPPLY_STATUS_FULL;
		else if (cur >= 0 && (cur & 0x8000))
			val->intval = POWER_SUPPLY_STATUS_DISCHARGING;
		else if (cur > 0)
			val->intval = POWER_SUPPLY_STATUS_CHARGING;
		else
			val->intval = POWER_SUPPLY_STATUS_UNKNOWN;
		return 0;
	}
	default:
		return -EINVAL;
	}
}

static enum power_supply_property m21_sm5713_props[] = {
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
};

static const struct power_supply_desc m21_sm5713_desc = {
	.name = "battery",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = m21_sm5713_props,
	.num_properties = ARRAY_SIZE(m21_sm5713_props),
	.get_property = m21_sm5713_get_prop,
};

static int m21_sm5713_probe(struct i2c_client *client)
{
	struct m21_sm5713_fg *fg;
	struct power_supply_config cfg = {};
	s32 soc_raw, vbat_raw;

	fg = devm_kzalloc(&client->dev, sizeof(*fg), GFP_KERNEL);
	if (!fg)
		return -ENOMEM;

	fg->client = client;
	cfg.drv_data = fg;
	cfg.fwnode = dev_fwnode(&client->dev);

	fg->psy = devm_power_supply_register(&client->dev, &m21_sm5713_desc, &cfg);
	if (IS_ERR(fg->psy))
		return PTR_ERR(fg->psy);

	soc_raw = i2c_smbus_read_word_data(client, SM5713_FG_REG_SOC);
	vbat_raw = i2c_smbus_read_word_data(client, SM5713_FG_REG_VOLTAGE_VBAT);
	dev_info(&client->dev, "m21_sm5713_fg probed: soc_raw=0x%04x (%d%%) vbat_raw=0x%04x (%dmV)\n",
		 soc_raw & 0xffff, m21_sm5713_get_soc(client),
		 vbat_raw & 0xffff, m21_sm5713_get_vbat_uv(client) / 1000);
	return 0;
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
};
module_i2c_driver(m21_sm5713_driver);

MODULE_DESCRIPTION("Samsung M21 SM5713 Fuel Gauge Driver");
MODULE_LICENSE("GPL");
