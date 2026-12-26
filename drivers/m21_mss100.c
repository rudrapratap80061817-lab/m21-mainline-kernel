// SPDX-License-Identifier: GPL-2.0
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>

#define MIP_R0_EVENT             0x02
#define MIP_R1_EVENT_PACKET_INFO 0x10
#define MIP_R1_EVENT_PACKET_DATA 0x11
#define MIP_R0_CTRL              0x06
#define MIP_R1_CTRL_POWER_STATE  0x01
#define MSS100_MAX_FINGERS       10
#define MSS100_EVENT_SIZE        12

struct m21_mss100 {
	struct i2c_client *client;
	struct input_dev *input;
	struct regulator *avdd;
	int log_cnt;
};

static int mms_i2c_read(struct i2c_client *client, u8 *wbuf, u16 wlen, u8 *rbuf, u16 rlen)
{
	struct i2c_msg msgs[2] = {
		{ .addr = client->addr, .flags = 0, .len = wlen, .buf = wbuf },
		{ .addr = client->addr, .flags = I2C_M_RD, .len = rlen, .buf = rbuf },
	};
	return i2c_transfer(client->adapter, msgs, 2) == 2 ? 0 : -EIO;
}

static int mms_i2c_write(struct i2c_client *client, u8 *wbuf, u16 wlen)
{
	return i2c_master_send(client, wbuf, wlen) == wlen ? 0 : -EIO;
}

static irqreturn_t m21_mss100_irq(int irq, void *dev_id)
{
	struct m21_mss100 *ts = dev_id;
	u8 wbuf[2] = { MIP_R0_EVENT, MIP_R1_EVENT_PACKET_INFO };
	u8 info = 0;
	u8 rbuf[MSS100_EVENT_SIZE * MSS100_MAX_FINGERS + 4];
	u8 category;
	unsigned int size, i;

	if (mms_i2c_read(ts->client, wbuf, 2, &info, 1))
		return IRQ_HANDLED;

	category = (info >> 7) & 0x1;
	size = info & 0x7F;
	if (size == 0 || size > sizeof(rbuf))
		return IRQ_HANDLED;

	wbuf[1] = MIP_R1_EVENT_PACKET_DATA;
	if (mms_i2c_read(ts->client, wbuf, 2, rbuf, size))
		return IRQ_HANDLED;

	if (category == 0) {
		for (i = 0; i + MSS100_EVENT_SIZE <= size; i += MSS100_EVENT_SIZE) {
			u8 *p = &rbuf[i];
			u8 type = (p[0] & 0xF0) >> 4;
			int id, x, y;
			bool touch;

			if (type != 1)
				continue;
			id = (p[0] & 0x0F) - 1;
			if (id < 0 || id >= MSS100_MAX_FINGERS)
				continue;
			touch = (p[1] & 0x01) != 0;
			x = ((p[2] & 0x0F) << 8) | p[3];
			y = (((p[2] >> 4) & 0x0F) << 8) | p[4];

			if (ts->log_cnt < 8) {
				ts->log_cnt++;
				dev_info(&ts->client->dev, "mss100_touch[%d]: id=%d t=%d x=%d y=%d\n",
					 ts->log_cnt, id, touch, x, y);
			}

			input_mt_slot(ts->input, id);
			input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, touch);
			if (touch) {
				input_report_abs(ts->input, ABS_MT_POSITION_X, x);
				input_report_abs(ts->input, ABS_MT_POSITION_Y, y);
				input_report_abs(ts->input, ABS_MT_TOUCH_MAJOR, p[10]);
				input_report_abs(ts->input, ABS_MT_TOUCH_MINOR, p[11]);
			}
		}
		input_mt_sync_frame(ts->input);
		input_sync(ts->input);
	}
	return IRQ_HANDLED;
}

static int m21_mss100_probe(struct i2c_client *client)
{
	struct m21_mss100 *ts;
	struct input_dev *input;
	u8 active_cmd[3] = { MIP_R0_CTRL, MIP_R1_CTRL_POWER_STATE, 0x00 };
	int ret;

	ts = devm_kzalloc(&client->dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;

	ts->client = client;
	i2c_set_clientdata(client, ts);

	ts->avdd = devm_regulator_get_optional(&client->dev, "avdd");
	if (!IS_ERR(ts->avdd)) {
		ret = regulator_enable(ts->avdd);
		if (ret)
			dev_warn(&client->dev, "avdd enable err=%d\n", ret);
	}
	msleep(50);

	mms_i2c_write(client, active_cmd, sizeof(active_cmd));

	input = devm_input_allocate_device(&client->dev);
	if (!input)
		return -ENOMEM;

	ts->input = input;
	input->name = "sec_touchscreen";
	input->id.bustype = BUS_I2C;
	input_set_abs_params(input, ABS_MT_POSITION_X, 0, 4095, 0, 0);
	input_set_abs_params(input, ABS_MT_POSITION_Y, 0, 4095, 0, 0);
	input_set_abs_params(input, ABS_MT_TOUCH_MAJOR, 0, 255, 0, 0);
	input_set_abs_params(input, ABS_MT_TOUCH_MINOR, 0, 255, 0, 0);

	ret = input_mt_init_slots(input, MSS100_MAX_FINGERS, INPUT_MT_DIRECT);
	if (ret)
		return ret;

	ret = input_register_device(input);
	if (ret)
		return ret;

	ret = devm_request_threaded_irq(&client->dev, client->irq, NULL,
					m21_mss100_irq,
					IRQF_TRIGGER_LOW | IRQF_ONESHOT,
					"m21_mss100", ts);
	if (ret) {
		dev_err(&client->dev, "irq %d request failed: %d\n", client->irq, ret);
		return ret;
	}

	dev_info(&client->dev, "m21_mss100 probed cleanly on irq=%d\n", client->irq);
	return 0;
}

static const struct of_device_id m21_mss100_of_match[] = {
	{ .compatible = "samsung,m21-mss100" },
	{ }
};
MODULE_DEVICE_TABLE(of, m21_mss100_of_match);

static struct i2c_driver m21_mss100_driver = {
	.driver = {
		.name = "m21-mss100",
		.of_match_table = m21_mss100_of_match,
	},
	.probe = m21_mss100_probe,
};
module_i2c_driver(m21_mss100_driver);

MODULE_DESCRIPTION("Samsung Galaxy M21 MSS100 Touchscreen Driver");
MODULE_LICENSE("GPL");
