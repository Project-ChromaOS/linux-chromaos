// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung Galaxy Tab Book Cover Keyboard (STM32, I2C).
 * Protocol and matrix based on Samsung's SM7325 stm32_pogo and board data.
 */
#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/input/matrix_keypad.h>
#include <linux/input/mt.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pm_wakeup.h>
#include <linux/regulator/consumer.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>

#define POGO_MCU	1
#define POGO_PAD	2
#define POGO_KEYS	3
#define POGO_HALL	4

#define POGO_CLOSED	1
#define POGO_OPEN	2
#define POGO_FOLDED	3

#define POGO_ROWS	8
#define POGO_COLS	24
#define POGO_SHIFT	5
#define POGO_FINGERS	3
#define POGO_MAX_FRAME	100

struct samsung_pogo {
	struct i2c_client *client;
	struct input_dev *switches;
	struct input_dev *keys;
	struct input_dev *pad;
	struct gpio_desc *detect;
	struct gpio_desc *reset;
	struct gpio_desc *lid;
	struct regulator *vdd;
	struct delayed_work scan;
	struct mutex lock;
	int detect_irq;
	int lid_irq;
	bool powered;
	bool listening;
	bool stopping;
	bool suspended;
	u8 cover;
	u8 failures;
	u16 width;
	u16 height;
	u16 keycodes[POGO_ROWS << POGO_SHIFT];
};

/* Every header and payload is a separate transfer with a STOP. */
static int pogo_xfer(struct samsung_pogo *pogo, bool read, u8 *data, size_t len)
{
	int ret;

	if (read)
		ret = i2c_master_recv(pogo->client, data, len);
	else
		ret = i2c_master_send(pogo->client, data, len);
	if (ret < 0)
		return ret;

	return ret == len ? 0 : -EIO;
}

static int pogo_command(struct samsung_pogo *pogo, u8 ep, u8 cmd, u8 *data, size_t size)
{
	u8 hdr[] = { 4, 0, ep };
	int ret;

	ret = pogo_xfer(pogo, false, hdr, sizeof(hdr));
	if (ret)
		return ret;
	ret = pogo_xfer(pogo, false, &cmd, 1);
	if (ret)
		return ret;
	ret = pogo_xfer(pogo, true, hdr, sizeof(hdr));
	if (ret)
		return ret;
	if (get_unaligned_le16(hdr) != size + sizeof(hdr))
		return -EPROTO;

	return pogo_xfer(pogo, true, data, size);
}

static void pogo_release(struct samsung_pogo *pogo)
{
	struct input_dev *keys = pogo->keys;
	struct input_dev *pad = pogo->pad;
	unsigned int key;

	if (keys) {
		for_each_set_bit(key, keys->key, KEY_CNT)
			input_report_key(keys, key, 0);
		input_sync(keys);
	}

	if (pad) {
		input_mt_sync_frame(pad);
		input_report_key(pad, BTN_LEFT, 0);
		input_sync(pad);
	}
}

static void pogo_switches(struct samsung_pogo *pogo)
{
	int lid = gpiod_get_value_cansleep(pogo->lid);
	bool folded = pogo->cover == POGO_FOLDED;
	bool closed = pogo->cover == POGO_CLOSED || (lid > 0 && !folded);

	if (closed || folded)
		pogo_release(pogo);
	/* The W9021 is a second source. Userspace exports one combined lid. */
	input_report_switch(pogo->switches, SW_MACHINE_COVER, closed);
	input_report_switch(pogo->switches, SW_TABLET_MODE, !pogo->keys || folded);
	input_sync(pogo->switches);
}

static int pogo_register_pad(struct samsung_pogo *pogo)
{
	struct input_dev *pad;
	int ret;
	u8 res[4];

	ret = pogo_command(pogo, POGO_PAD, 0x1a, res, sizeof(res));
	if (ret)
		return ret;
	pogo->height = get_unaligned_le16(res);
	pogo->width = get_unaligned_le16(res + 2);
	if (pogo->height < 100 || pogo->width < 100 ||
	    pogo->height > 8192 || pogo->width > 8192)
		return -EPROTO;

	pad = input_allocate_device();
	if (!pad)
		return -ENOMEM;
	pad->name = "Samsung Book Cover Touchpad";
	pad->dev.parent = &pogo->client->dev;
	pad->id.bustype = BUS_I2C;
	pad->id.vendor = 0x04e8;
	pad->id.product = 0xa035;
	input_set_capability(pad, EV_KEY, BTN_LEFT);
	__set_bit(INPUT_PROP_BUTTONPAD, pad->propbit);
	input_set_abs_params(pad, ABS_MT_POSITION_X, 0, pogo->height - 1, 0, 0);
	input_set_abs_params(pad, ABS_MT_POSITION_Y, 0, pogo->width - 1, 0, 0);
	ret = input_mt_init_slots(pad, POGO_FINGERS, INPUT_MT_POINTER | INPUT_MT_DROP_UNUSED);
	if (ret)
		goto fail;

	ret = input_register_device(pad);
	if (ret)
		goto fail;
	pogo->pad = pad;
	return 0;

fail:
	input_free_device(pad);
	return ret;
}

static int pogo_identify(struct samsung_pogo *pogo)
{
	struct device *dev = &pogo->client->dev;
	struct input_dev *keys;
	u8 ver[4], mode, crc[4], version[6];
	bool slim;
	int ret;

	ret = pogo_command(pogo, POGO_MCU, 2, ver, sizeof(ver));
	if (ret)
		return ret;
	usleep_range(10000, 12000);
	ret = pogo_command(pogo, POGO_MCU, 1, &mode, 1);
	if (ret)
		return ret;
	dev_info(dev, "cover model %u rev %u firmware %u.%u mode %u\n",
		 ver[1], ver[0], ver[3], ver[2], mode);
	if (mode != 1 || ver[1] > 2)
		return -ENODEV;
	if (pogo->keys)
		return 0;

	/* Allow the MCU to enter its normal polling loop before querying the pad. */
	msleep(200);
	ret = pogo_command(pogo, POGO_MCU, 3, crc, sizeof(crc));
	if (ret)
		return ret;
	ret = pogo_command(pogo, POGO_PAD, 0x18, version, sizeof(version));
	if (ret)
		return ret;

	slim = ver[1] == 1;
	keys = input_allocate_device();
	if (!keys)
		return -ENOMEM;
	keys->dev.parent = dev;
	keys->id.bustype = BUS_I2C;
	keys->id.vendor = 0x04e8;
	keys->id.product = 0xa035;
	keys->id.version = get_unaligned_le16(ver + 2);
	keys->name = slim ? "Samsung Book Cover Keyboard Slim (EF-DT730)" :
			    "Samsung Book Cover Keyboard (EF-DT970)";
	input_set_capability(keys, EV_MSC, MSC_SCAN);
	input_set_capability(keys, EV_LED, LED_CAPSL);
	__set_bit(EV_REP, keys->evbit);
	memset(pogo->keycodes, 0, sizeof(pogo->keycodes));
	ret = matrix_keypad_build_keymap(NULL, NULL, POGO_ROWS, POGO_COLS,
					 pogo->keycodes, keys);
	if (ret)
		goto fail;

	/* The Slim cover replaces both trackpad commands with sharing. */
	if (slim) {
		pogo->keycodes[MATRIX_SCAN_CODE(7, 17, POGO_SHIFT)] = KEY_BLUETOOTH;
		pogo->keycodes[MATRIX_SCAN_CODE(7, 18, POGO_SHIFT)] = KEY_RESERVED;
		__clear_bit(KEY_TOUCHPAD_ON, keys->keybit);
		__clear_bit(KEY_TOUCHPAD_OFF, keys->keybit);
		__set_bit(KEY_BLUETOOTH, keys->keybit);
	}
	ret = input_register_device(keys);
	if (ret)
		goto fail;
	pogo->keys = keys;
	if (!slim) {
		ret = pogo_register_pad(pogo);
		if (ret)
			dev_warn(dev, "touchpad unavailable: %d\n", ret);
	}
	pogo_switches(pogo);
	return 0;
fail:
	input_free_device(keys);
	return ret;
}

static void pogo_keyboard(struct samsung_pogo *pogo, const u8 *data, size_t len)
{
	if (!pogo->keys || len % 2)
		return;

	while (len) {
		u16 value = get_unaligned_le16(data);
		u8 col = FIELD_GET(GENMASK(5, 1), value);
		u8 row = FIELD_GET(GENMASK(8, 6), value);
		unsigned int scan = MATRIX_SCAN_CODE(row, col, POGO_SHIFT);
		unsigned int key = pogo->keycodes[scan];

		if (col < POGO_COLS && key) {
			input_event(pogo->keys, EV_MSC, MSC_SCAN, scan);
			input_report_key(pogo->keys, key, value & 1);
			input_sync(pogo->keys);
		}
		data += 2;
		len -= 2;
	}
}

static void pogo_touchpad(struct samsung_pogo *pogo, const u8 *data, size_t len)
{
	struct input_dev *pad = pogo->pad;
	int i;
	u16 status;

	if (!pad || len != 4 + 6 * POGO_FINGERS)
		return;
	status = get_unaligned_le16(data);
	if (status & BIT(15))
		input_report_key(pad, BTN_LEFT, data[3] & 1);

	for (i = 0; i < POGO_FINGERS && (status & BIT(11)); i++) {
		const u8 *slot = data + 4 + i * 6;
		u16 x = get_unaligned_le16(slot);
		u16 y = get_unaligned_le16(slot + 2);

		if (!(slot[5] & 1) || x >= pogo->width || y >= pogo->height)
			continue;
		input_mt_slot(pad, i);
		input_mt_report_slot_state(pad, MT_TOOL_FINGER, true);
		input_report_abs(pad, ABS_MT_POSITION_X, pogo->height - 1 - y);
		input_report_abs(pad, ABS_MT_POSITION_Y, x);
	}
	input_mt_sync_frame(pad);
	input_sync(pad);
}

static int pogo_event(struct samsung_pogo *pogo)
{
	u8 data[POGO_MAX_FRAME];
	u8 hdr[] = { 3, 0, 1 };
	int len, ret;

	if (pogo->keys && test_bit(LED_CAPSL, pogo->keys->led))
		hdr[2] = 2;
	ret = pogo_xfer(pogo, false, hdr, sizeof(hdr));
	if (ret)
		return ret;
	ret = pogo_xfer(pogo, true, hdr, sizeof(hdr));
	if (ret)
		return ret;

	len = get_unaligned_le16(hdr) - 3;
	/* The initial attention has no payload. */
	if (len <= 0 || len > POGO_MAX_FRAME)
		return pogo_identify(pogo);

	ret = pogo_xfer(pogo, true, data, len);
	if (ret)
		return ret;
	if (hdr[2] == POGO_HALL && len == 1 &&
	    data[0] >= POGO_CLOSED && data[0] <= POGO_FOLDED) {
		pogo->cover = data[0];
		pogo_switches(pogo);
		return 0;
	}
	if (pogo->cover == POGO_OPEN) {
		if (hdr[2] == POGO_KEYS)
			pogo_keyboard(pogo, data, len);
		else if (hdr[2] == POGO_PAD)
			pogo_touchpad(pogo, data, len);
	}
	return 0;
}

static void pogo_listen(struct samsung_pogo *pogo, bool on)
{
	if (pogo->listening == on)
		return;

	pogo->listening = on;
	if (on)
		enable_irq(pogo->client->irq);
	else
		disable_irq_nosync(pogo->client->irq);
}

static void pogo_disconnect(struct samsung_pogo *pogo)
{
	pogo_listen(pogo, false);
	pogo_release(pogo);
	if (pogo->pad) {
		input_unregister_device(pogo->pad);
		pogo->pad = NULL;
	}
	if (pogo->keys) {
		input_unregister_device(pogo->keys);
		pogo->keys = NULL;
	}
	if (pogo->powered) {
		dev_info(&pogo->client->dev, "cover detached\n");
		/* The bridge must remain out of reset for attachment detection. */
		regulator_disable(pogo->vdd);
		pogo->powered = false;
	}
	pogo->cover = POGO_OPEN;
	pogo->failures = 0;
	pogo_switches(pogo);
}

static void pogo_retry(struct samsung_pogo *pogo, int error)
{
	pogo_listen(pogo, false);
	pogo_release(pogo);
	dev_warn_ratelimited(&pogo->client->dev, "cover transfer failed: %d\n", error);
	if (++pogo->failures < 6)
		mod_delayed_work(system_freezable_wq, &pogo->scan, msecs_to_jiffies(250));
	else
		pogo_disconnect(pogo);
}

static void pogo_scan(struct work_struct *work)
{
	struct samsung_pogo *pogo = container_of(to_delayed_work(work),
						 struct samsung_pogo, scan);
	int ret;

	guard(mutex)(&pogo->lock);
	if (pogo->stopping || pogo->suspended)
		return;

	if (gpiod_get_value_cansleep(pogo->detect) <= 0) {
		pogo_disconnect(pogo);
		return;
	}
	pogo_switches(pogo);
	if (!pogo->powered) {
		ret = regulator_enable(pogo->vdd);
		if (ret)
			goto fail;
		pogo->powered = true;
		msleep(50);
	} else if (!pogo->keys && pogo->cover == POGO_OPEN) {
		ret = pogo_identify(pogo);
		if (ret)
			goto fail;
	}
	pogo_listen(pogo, true);
	if (!pogo->keys && pogo->cover == POGO_OPEN)
		mod_delayed_work(system_freezable_wq, &pogo->scan, msecs_to_jiffies(600));
	return;
fail:
	pogo_retry(pogo, ret);
}

static irqreturn_t pogo_interrupt(int irq, void *data)
{
	struct samsung_pogo *pogo = data;
	int ret;

	if (irq != pogo->client->irq)
		pm_wakeup_event(&pogo->client->dev, 500);
	guard(mutex)(&pogo->lock);
	if (pogo->stopping || pogo->suspended)
		return IRQ_HANDLED;
	if (irq != pogo->client->irq) {
		bool attached = gpiod_get_value_cansleep(pogo->detect) > 0;

		dev_dbg(&pogo->client->dev, "switch irq %d attached %d\n", irq, attached);
		mod_delayed_work(system_freezable_wq, &pogo->scan,
				 msecs_to_jiffies(attached ? 10 : 250));
		return IRQ_HANDLED;
	}
	if (!pogo->listening)
		return IRQ_HANDLED;
	if (gpiod_get_value_cansleep(pogo->detect) <= 0) {
		pogo_listen(pogo, false);
		mod_delayed_work(system_freezable_wq, &pogo->scan, msecs_to_jiffies(50));
		return IRQ_HANDLED;
	}
	ret = pogo_event(pogo);
	if (ret) {
		pogo_retry(pogo, ret);
	} else {
		pogo->failures = 0;
		if (!pogo->keys && pogo->cover == POGO_OPEN)
			mod_delayed_work(system_freezable_wq, &pogo->scan, msecs_to_jiffies(100));
	}
	return IRQ_HANDLED;
}

static int pogo_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct samsung_pogo *pogo;
	struct input_dev *sw;
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -EOPNOTSUPP;

	pogo = devm_kzalloc(dev, sizeof(*pogo), GFP_KERNEL);
	if (!pogo)
		return -ENOMEM;
	pogo->client = client;
	pogo->cover = POGO_OPEN;
	pogo->stopping = true;
	mutex_init(&pogo->lock);
	INIT_DELAYED_WORK(&pogo->scan, pogo_scan);
	i2c_set_clientdata(client, pogo);

	pogo->detect = devm_gpiod_get(dev, "detect", GPIOD_IN);
	if (IS_ERR(pogo->detect))
		return dev_err_probe(dev, PTR_ERR(pogo->detect), "detect GPIO\n");
	pogo->lid = devm_gpiod_get(dev, "lid", GPIOD_IN);
	if (IS_ERR(pogo->lid))
		return dev_err_probe(dev, PTR_ERR(pogo->lid), "lid GPIO\n");
	pogo->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(pogo->reset))
		return dev_err_probe(dev, PTR_ERR(pogo->reset), "reset GPIO\n");
	pogo->vdd = devm_regulator_get(dev, "vdd");
	if (IS_ERR(pogo->vdd))
		return dev_err_probe(dev, PTR_ERR(pogo->vdd), "cover supply\n");

	pogo->detect_irq = gpiod_to_irq(pogo->detect);
	if (pogo->detect_irq < 0)
		return pogo->detect_irq;
	pogo->lid_irq = gpiod_to_irq(pogo->lid);
	if (pogo->lid_irq < 0)
		return pogo->lid_irq;

	sw = devm_input_allocate_device(dev);
	if (!sw)
		return -ENOMEM;
	sw->name = "Samsung Book Cover Switches";
	sw->id.bustype = BUS_HOST;
	input_set_capability(sw, EV_SW, SW_MACHINE_COVER);
	input_set_capability(sw, EV_SW, SW_TABLET_MODE);
	pogo->switches = sw;
	pogo_switches(pogo);
	ret = input_register_device(sw);
	if (ret)
		return ret;

	ret = devm_request_threaded_irq(dev, client->irq, NULL, pogo_interrupt,
					IRQF_ONESHOT | IRQF_NO_AUTOEN, "pogo-data", pogo);
	if (ret)
		return dev_err_probe(dev, ret, "keyboard interrupt\n");

	ret = devm_request_threaded_irq(dev, pogo->detect_irq, NULL, pogo_interrupt,
					IRQF_ONESHOT | IRQF_TRIGGER_RISING | IRQF_TRIGGER_FALLING,
					"pogo-detect", pogo);
	if (ret)
		return dev_err_probe(dev, ret, "attachment interrupt\n");

	ret = devm_request_threaded_irq(dev, pogo->lid_irq, NULL, pogo_interrupt,
					IRQF_ONESHOT | IRQF_TRIGGER_RISING | IRQF_TRIGGER_FALLING,
					"pogo-lid", pogo);
	if (ret)
		return dev_err_probe(dev, ret, "lid interrupt\n");

	device_init_wakeup(dev, device_property_read_bool(dev, "wakeup-source"));
	guard(mutex)(&pogo->lock);
	pogo->stopping = false;
	mod_delayed_work(system_freezable_wq, &pogo->scan, msecs_to_jiffies(50));
	return 0;
}

static void pogo_stop(struct i2c_client *client)
{
	struct samsung_pogo *pogo = i2c_get_clientdata(client);

	scoped_guard(mutex, &pogo->lock) {
		pogo->stopping = true;
		pogo_disconnect(pogo);
	}
	cancel_delayed_work_sync(&pogo->scan);
	device_init_wakeup(&client->dev, false);
}

static int pogo_suspend(struct device *dev)
{
	struct samsung_pogo *pogo = dev_get_drvdata(dev);

	guard(mutex)(&pogo->lock);
	pogo->suspended = true;
	pogo_listen(pogo, false);
	pogo_release(pogo);
	if (device_may_wakeup(dev)) {
		enable_irq_wake(pogo->detect_irq);
		enable_irq_wake(pogo->lid_irq);
	}
	return 0;
}

static int pogo_resume(struct device *dev)
{
	struct samsung_pogo *pogo = dev_get_drvdata(dev);

	guard(mutex)(&pogo->lock);
	if (device_may_wakeup(dev)) {
		disable_irq_wake(pogo->lid_irq);
		disable_irq_wake(pogo->detect_irq);
	}
	pogo->suspended = false;
	mod_delayed_work(system_freezable_wq, &pogo->scan, 0);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(pogo_pm, pogo_suspend, pogo_resume);

static const struct of_device_id pogo_of_match[] = {
	{ .compatible = "samsung,stm32-pogo" },
	{ }
};
MODULE_DEVICE_TABLE(of, pogo_of_match);

static struct i2c_driver pogo_driver = {
	.driver = {
		.name = "samsung-pogo",
		.of_match_table = pogo_of_match,
		.pm = pm_sleep_ptr(&pogo_pm),
	},
	.probe = pogo_probe,
	.remove = pogo_stop,
	.shutdown = pogo_stop,
};
module_i2c_driver(pogo_driver);

MODULE_DESCRIPTION("Samsung Book Cover Keyboard, touchpad and lid");
MODULE_LICENSE("GPL");
