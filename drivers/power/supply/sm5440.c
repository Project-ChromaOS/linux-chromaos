// SPDX-License-Identifier: GPL-2.0-only
/* SM5440 direct charger. Do not disturb firmware protection settings. */
#include <linux/i2c.h>
#include <linux/module.h>

#define SM5440_CTRL5	0x10
#define SM5440_VBAT	0x14
#define SM5440_IBUS	0x16
#define SM5440_ID	0x2b

static ssize_t charge_mode_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	static const char * const modes[] = { "off", "direct", "bypass", "reverse" };
	int val = i2c_smbus_read_byte_data(to_i2c_client(dev), SM5440_CTRL5);

	if (val < 0)
		return val;
	return sysfs_emit(buf, "%s\n", modes[(val >> 2) & 3]);
}
static DEVICE_ATTR_RO(charge_mode);

static ssize_t ibus_limit_ua_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	int val = i2c_smbus_read_byte_data(to_i2c_client(dev), SM5440_IBUS);

	if (val < 0)
		return val;
	return sysfs_emit(buf, "%d\n", (val & 0x7f) * 50000);
}
static DEVICE_ATTR_RO(ibus_limit_ua);

static ssize_t vbat_limit_uv_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	int val = i2c_smbus_read_byte_data(to_i2c_client(dev), SM5440_VBAT);

	if (val < 0)
		return val;
	return sysfs_emit(buf, "%d\n", 3800000 + (val & 0x3f) * 12500);
}
static DEVICE_ATTR_RO(vbat_limit_uv);

static struct attribute *sm5440_attrs[] = {
	&dev_attr_charge_mode.attr,
	&dev_attr_ibus_limit_ua.attr,
	&dev_attr_vbat_limit_uv.attr,
	NULL
};
ATTRIBUTE_GROUPS(sm5440);

static int sm5440_probe(struct i2c_client *client)
{
	int id = i2c_smbus_read_byte_data(client, SM5440_ID);

	if (id < 0)
		return dev_err_probe(&client->dev, id, "cannot read chip ID\n");
	if ((id & 0xf) != 1)
		return -ENODEV;
	return 0;
}

static const struct of_device_id sm5440_of_match[] = {
	{ .compatible = "siliconmitus,sm5440" },
	{}
};
MODULE_DEVICE_TABLE(of, sm5440_of_match);

static struct i2c_driver sm5440_driver = {
	.driver = {
		.name = "sm5440",
		.of_match_table = sm5440_of_match,
		.dev_groups = sm5440_groups,
	},
	.probe = sm5440_probe,
};
module_i2c_driver(sm5440_driver);

MODULE_DESCRIPTION("Silicon Mitus SM5440 charge pump monitor");
MODULE_LICENSE("GPL");
