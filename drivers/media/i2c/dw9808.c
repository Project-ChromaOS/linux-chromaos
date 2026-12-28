// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung IMX355 module with a Dongwoon DW9808 voice coil actuator.
 * Only the two lens calibration words are needed from the module EEPROM.
 */

#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>
#include <linux/unaligned.h>

#include <media/v4l2-cci.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>

#define DW9808_INFO		CCI_REG8(0x00)
#define DW9808_ID		0xe1
#define DW9808_CONTROL		CCI_REG8(0x02)
#define DW9808_POWER_DOWN	BIT(0)
#define DW9808_RING_ENABLE	BIT(1)
#define DW9808_POSITION		CCI_REG16(0x03)
#define DW9808_STATUS		CCI_REG8(0x05)
#define DW9808_MODE		CCI_REG8(0x06)
#define DW9808_TIMING		CCI_REG8(0x07)
#define DW9808_INITIAL		397
#define DW9808_PARK_STEP	32
#define DW9808_CAL_FAR		0x0100
#define DW9808_CAL_NEAR		0x010c

struct dw9808 {
	struct v4l2_subdev sd;
	struct v4l2_ctrl_handler ctrls;
	struct v4l2_ctrl *focus;
	struct regulator *vdd;
	struct regulator *vio;
	struct regmap *map;
	u16 far;
	u16 near;
	u16 position;
};

static inline struct dw9808 *to_dw9808(struct v4l2_subdev *sd)
{
	return container_of(sd, struct dw9808, sd);
}

static int dw9808_enable(struct dw9808 *lens)
{
	int ret;

	ret = regulator_enable(lens->vdd);
	if (ret)
		return ret;

	fsleep(1000);
	ret = regulator_enable(lens->vio);
	if (ret) {
		regulator_disable(lens->vdd);
		return ret;
	}

	fsleep(1000);
	return 0;
}

static void dw9808_disable(struct dw9808 *lens)
{
	regulator_disable(lens->vio);
	fsleep(1000);
	regulator_disable(lens->vdd);
}

static int dw9808_check_id(struct dw9808 *lens)
{
	u64 id;
	int ret;

	ret = cci_read(lens->map, DW9808_INFO, &id, NULL);
	if (ret)
		return ret;

	return id == DW9808_ID ? 0 : -ENODEV;
}

static int dw9808_read_cal(struct i2c_client *ee, u16 offset, u16 *value)
{
	u8 addr[2], buf[2];
	struct i2c_msg msgs[] = {
		{ .addr = ee->addr, .len = sizeof(addr), .buf = addr },
		{ .addr = ee->addr, .len = sizeof(buf), .buf = buf,
		  .flags = I2C_M_RD },
	};
	int ret;

	put_unaligned_be16(offset, addr);
	ret = i2c_transfer(ee->adapter, msgs, ARRAY_SIZE(msgs));
	if (ret < 0)
		return ret;
	if (ret != ARRAY_SIZE(msgs))
		return -EIO;

	*value = get_unaligned_le16(buf);
	return 0;
}

static int dw9808_calibrate(struct dw9808 *lens, struct i2c_client *ee)
{
	u16 far, near;
	int ret;

	ret = dw9808_check_id(lens);
	if (ret)
		return ret;

	ret = dw9808_read_cal(ee, DW9808_CAL_FAR, &far);
	if (ret)
		return ret;

	ret = dw9808_read_cal(ee, DW9808_CAL_NEAR, &near);
	if (ret)
		return ret;

	if (!far || near <= far || near > 1023)
		return -ERANGE;

	ret = dw9808_read_cal(ee, DW9808_CAL_FAR, &lens->far);
	if (ret)
		return ret;

	ret = dw9808_read_cal(ee, DW9808_CAL_NEAR, &lens->near);
	if (ret)
		return ret;

	return far == lens->far && near == lens->near ? 0 : -EIO;
}

static int dw9808_ready(struct dw9808 *lens)
{
	u64 status;
	int ret, err;

	ret = read_poll_timeout(cci_read, err, err || !status, 1000, 30000,
				false, lens->map, DW9808_STATUS, &status, NULL);
	return ret ?: err;
}

/* Read back the DAC, which is an electrical command, not a position sensor. */
static int dw9808_move(struct dw9808 *lens, u16 position)
{
	u64 applied;
	int ret;

	ret = dw9808_ready(lens);
	if (ret)
		return ret;

	ret = cci_write(lens->map, DW9808_POSITION, position, NULL);
	if (ret)
		return ret;

	lens->position = position;
	ret = cci_read(lens->map, DW9808_POSITION, &applied, NULL);
	if (ret)
		return ret;

	return applied == position ? 0 : -EIO;
}

static int dw9808_resume(struct device *dev)
{
	struct dw9808 *lens = to_dw9808(dev_get_drvdata(dev));
	int initial, ret;

	ret = dw9808_enable(lens);
	if (ret)
		return ret;

	ret = dw9808_check_id(lens);
	if (ret)
		goto disable;

	/* Samsung dw9808_imx355 module timing and ringing compensation. */
	cci_write(lens->map, DW9808_CONTROL, DW9808_POWER_DOWN, &ret);
	cci_write(lens->map, DW9808_CONTROL, 0, &ret);
	fsleep(5000);
	cci_write(lens->map, DW9808_MODE, 0x61, &ret);
	cci_write(lens->map, DW9808_TIMING, 0x36, &ret);
	cci_write(lens->map, DW9808_CONTROL, DW9808_RING_ENABLE, &ret);
	if (ret)
		goto power_down;

	fsleep(1000);
	initial = clamp_t(int, DW9808_INITIAL, lens->far, lens->near);
	ret = dw9808_move(lens, initial);
	if (ret)
		goto power_down;

	fsleep(20000);
	if (initial != lens->focus->cur.val) {
		ret = dw9808_move(lens, lens->focus->cur.val);
		if (ret)
			goto power_down;
	}

	return 0;

power_down:
	cci_write(lens->map, DW9808_CONTROL, DW9808_POWER_DOWN, NULL);
disable:
	dw9808_disable(lens);
	return ret;
}

static int dw9808_suspend(struct device *dev)
{
	struct dw9808 *lens = to_dw9808(dev_get_drvdata(dev));
	int ret = 0;

	/* Gradually release the coil before dropping the shared supplies. */
	while (lens->position) {
		ret = dw9808_move(lens, max(0, lens->position - DW9808_PARK_STEP));
		if (ret)
			break;
		fsleep(1000);
	}

	if (!ret)
		ret = dw9808_ready(lens);
	if (ret)
		dev_warn_ratelimited(dev, "Lens parking failed: %d\n", ret);

	cci_write(lens->map, DW9808_CONTROL, DW9808_POWER_DOWN, NULL);
	dw9808_disable(lens);
	return 0;
}

static int dw9808_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct dw9808 *lens = container_of(ctrl->handler, struct dw9808, ctrls);
	int ret;

	if (ctrl->id != V4L2_CID_FOCUS_ABSOLUTE)
		return -EINVAL;
	if (ctrl->val < lens->far || ctrl->val > lens->near)
		return -ERANGE;

	ret = pm_runtime_get_if_in_use(lens->sd.dev);
	if (ret <= 0)
		return ret;

	ret = dw9808_move(lens, ctrl->val);
	pm_runtime_put(lens->sd.dev);
	return ret;
}

static int dw9808_open(struct v4l2_subdev *sd, struct v4l2_subdev_fh *fh)
{
	return pm_runtime_resume_and_get(sd->dev);
}

static int dw9808_close(struct v4l2_subdev *sd, struct v4l2_subdev_fh *fh)
{
	pm_runtime_put(sd->dev);
	return 0;
}

static const struct v4l2_ctrl_ops dw9808_ctrl_ops = {
	.s_ctrl = dw9808_set_ctrl,
};

static const struct v4l2_subdev_internal_ops dw9808_internal_ops = {
	.open = dw9808_open,
	.close = dw9808_close,
};

static const struct v4l2_subdev_ops dw9808_ops = { };

static int dw9808_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct i2c_client *ee;
	struct dw9808 *lens;
	int ret;

	lens = devm_kzalloc_obj(dev, *lens);
	if (!lens)
		return -ENOMEM;

	lens->map = devm_cci_regmap_init_i2c(client, 8);
	if (IS_ERR(lens->map))
		return PTR_ERR(lens->map);

	lens->vdd = devm_regulator_get(dev, "vdd");
	if (IS_ERR(lens->vdd))
		return dev_err_probe(dev, PTR_ERR(lens->vdd), "No VDD supply\n");

	lens->vio = devm_regulator_get(dev, "vio");
	if (IS_ERR(lens->vio))
		return dev_err_probe(dev, PTR_ERR(lens->vio), "No VIO supply\n");

	v4l2_i2c_subdev_init(&lens->sd, client, &dw9808_ops);
	lens->sd.entity.function = MEDIA_ENT_F_LENS;
	ret = media_entity_pads_init(&lens->sd.entity, 0, NULL);
	if (ret)
		return ret;

	ret = dw9808_enable(lens);
	if (ret)
		goto cleanup;

	ee = i2c_new_ancillary_device(client, "calibration", 0x58);
	if (IS_ERR(ee)) {
		ret = PTR_ERR(ee);
	} else {
		ret = dw9808_calibrate(lens, ee);
		i2c_unregister_device(ee);
	}
	dw9808_disable(lens);

	if (ret) {
		/* Complete the sensor graph but never drive an unknown coil. */
		dev_warn(dev, "Invalid module or calibration (%d), fixed focus\n", ret);
		v4l2_i2c_subdev_set_name(&lens->sd, client, NULL, "-fixed");
	} else {
		v4l2_ctrl_handler_init(&lens->ctrls, 1);
		lens->focus = v4l2_ctrl_new_std(&lens->ctrls, &dw9808_ctrl_ops,
						V4L2_CID_FOCUS_ABSOLUTE,
						lens->far, lens->near, 1, lens->far);
		ret = lens->ctrls.error;
		if (ret)
			goto free_ctrls;

		lens->sd.ctrl_handler = &lens->ctrls;
		lens->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
		lens->sd.internal_ops = &dw9808_internal_ops;
		pm_runtime_enable(dev);
	}

	ret = v4l2_async_register_subdev(&lens->sd);
	if (!ret)
		return 0;

	if (!lens->focus)
		goto cleanup;
	pm_runtime_disable(dev);
free_ctrls:
	v4l2_ctrl_handler_free(&lens->ctrls);
cleanup:
	media_entity_cleanup(&lens->sd.entity);
	return ret;
}

static void dw9808_remove(struct i2c_client *client)
{
	struct dw9808 *lens = to_dw9808(i2c_get_clientdata(client));
	struct device *dev = &client->dev;

	v4l2_async_unregister_subdev(&lens->sd);
	if (lens->focus) {
		pm_runtime_disable(dev);
		if (!pm_runtime_status_suspended(dev))
			dw9808_suspend(dev);
		pm_runtime_set_suspended(dev);
		v4l2_ctrl_handler_free(&lens->ctrls);
	}
	media_entity_cleanup(&lens->sd.entity);
}

static const struct dev_pm_ops dw9808_pm_ops = {
	SYSTEM_SLEEP_PM_OPS(pm_runtime_force_suspend, pm_runtime_force_resume)
	RUNTIME_PM_OPS(dw9808_suspend, dw9808_resume, NULL)
};

static const struct of_device_id dw9808_of_match[] = {
	{ .compatible = "samsung,imx355-dw9808" },
	{ }
};
MODULE_DEVICE_TABLE(of, dw9808_of_match);

static struct i2c_driver dw9808_driver = {
	.driver = {
		.name = "dw9808",
		.of_match_table = dw9808_of_match,
		.pm = pm_ptr(&dw9808_pm_ops),
	},
	.probe = dw9808_probe,
	.remove = dw9808_remove,
};
module_i2c_driver(dw9808_driver);

MODULE_DESCRIPTION("Samsung IMX355 module DW9808 lens actuator");
MODULE_LICENSE("GPL");
