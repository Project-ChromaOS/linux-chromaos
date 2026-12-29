// SPDX-License-Identifier: GPL-2.0-only
/* SM5714 CC detector and USB PD PHY. The policy engine lives in TCPM. */
#include <linux/bitfield.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/power_supply.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/usb/tcpm.h>
#include <drm/bridge/aux-bridge.h>

#define SM_INT1             0x01
#define SM_MASK1            0x06
#define SM_STATUS1          0x0b
#define SM_VBUS_OK          BIT(0)
#define SM_ATTACH           BIT(3)
#define SM_DETACH           BIT(4)
#define SM_RP_CHANGE        BIT(4)
#define SM_VBUS_ZERO        BIT(5)
#define SM_VCONN_FAULT      (BIT(3) | BIT(5))
#define SM_RX_DONE          BIT(0)
#define SM_TX_DONE          BIT(1)
#define SM_TX_ERROR         BIT(2)
#define SM_HARD_RX          BIT(5)
#define SM_HARD_DONE        BIT(6)
#define SM_TX_DISCARD       BIT(7)
#define SM_CORR4            0x23
#define SM_CORR5            0x24
#define SM_CC_STATUS        0x28
#define SM_CC_TYPE          GENMASK(2, 0)
#define SM_CC_SOURCE        1
#define SM_CC_SINK          2
#define SM_CC_AUDIO         3
#define SM_CC_CURRENT       GENMASK(4, 3)
#define SM_CC_FLIP          BIT(5)
#define SM_CC_CABLE         GENMASK(7, 6)
#define SM_CC_CTRL1         0x29
#define SM_CC_DRP           0x41
#define SM_CC_SNK           0x45
#define SM_CC_SRC           0x49
#define SM_CC_CTRL3         0x2b
#define SM_CC_OPEN          0x88
#define SM_CC_AUTO          0x80
#define SM_CC_CTRL5         0x2d
#define SM_VCONN_OFF        0x18
#define SM_PD_CTRL1         0x38
#define SM_PD_ENABLE        BIT(3)
#define SM_PD_CTRL2         0x39
#define SM_PD_DFP           BIT(0)
#define SM_PD_SOURCE        BIT(1)
#define SM_PD_CTRL4         0x3b
#define SM_RESET_DONE       BIT(0)
#define SM_HARD_RESET       BIT(2)
#define SM_RX_SRC           0x41
#define SM_RX_HEADER        0x42
#define SM_RX_DATA          0x44
#define SM_RX_BUF           0x5e
#define SM_RX_ACK           BIT(7)
#define SM_TX_HEADER        0x60
#define SM_TX_DATA          0x62
#define SM_TX_REQ           0x7e
#define SM_TX_SOP           0x07
#define SM_PD_STATE3        0xd8

struct sm5714_typec {
	struct tcpc_dev tcpc;
	struct tcpm_port *port;
	struct regmap *map;
	struct regulator *vbus;
	struct power_supply *charger;
	struct power_supply *gauge;
	struct delayed_work limit_work;
	u32 negotiated_ma;
	u32 applied_ma;
	bool sourcing;
};

static inline struct sm5714_typec *to_sm(struct tcpc_dev *tcpc)
{
	return container_of(tcpc, struct sm5714_typec, tcpc);
}

static int sm_get_cc(struct tcpc_dev *tcpc, enum typec_cc_status *cc1,
		     enum typec_cc_status *cc2)
{
	struct regmap *map = to_sm(tcpc)->map;
	enum typec_cc_status active, other = TYPEC_CC_OPEN;
	unsigned int status, cc;
	int ret;

	*cc1 = *cc2 = TYPEC_CC_OPEN;
	ret = regmap_read(map, SM_STATUS1, &status);
	if (ret || !(status & SM_ATTACH))
		return ret;
	ret = regmap_read(map, SM_CC_STATUS, &cc);
	if (ret)
		return ret;

	switch (FIELD_GET(SM_CC_TYPE, cc)) {
	case SM_CC_SOURCE:
		switch (FIELD_GET(SM_CC_CURRENT, cc)) {
		case 0:
			active = TYPEC_CC_RP_DEF;
			break;
		case 1:
			active = TYPEC_CC_RP_1_5;
			break;
		default:
			active = TYPEC_CC_RP_3_0;
			break;
		}
		break;
	case SM_CC_SINK:
		active = TYPEC_CC_RD;
		if (cc & SM_CC_CABLE)
			other = TYPEC_CC_RA;
		break;
	case SM_CC_AUDIO:
		active = other = TYPEC_CC_RA;
		break;
	default:
		return 0;
	}
	*cc1 = cc & SM_CC_FLIP ? other : active;
	*cc2 = cc & SM_CC_FLIP ? active : other;
	return 0;
}

static int sm_set_cc(struct tcpc_dev *tcpc, enum typec_cc_status cc)
{
	struct regmap *map = to_sm(tcpc)->map;
	unsigned int val;

	switch (cc) {
	case TYPEC_CC_OPEN:
		return regmap_write(map, SM_CC_CTRL3, SM_CC_OPEN);
	case TYPEC_CC_RD:
		val = SM_CC_SNK;
		break;
	case TYPEC_CC_RP_DEF:
		val = SM_CC_SRC;
		break;
	case TYPEC_CC_RP_1_5:
		val = SM_CC_SRC | BIT(4);
		break;
	case TYPEC_CC_RP_3_0:
		val = SM_CC_SRC | BIT(5);
		break;
	default:
		return -EINVAL;
	}
	return regmap_write(map, SM_CC_CTRL1, val);
}

static int sm_toggle(struct tcpc_dev *tcpc, enum typec_port_type type,
		     enum typec_cc_status cc)
{
	struct sm5714_typec *sm = to_sm(tcpc);
	struct tcpm_port *port;
	int ret;

	if (type == TYPEC_PORT_DRP)
		ret = regmap_write(sm->map, SM_CC_CTRL1, SM_CC_DRP);
	else
		ret = sm_set_cc(tcpc, cc);
	if (ret)
		return ret;
	ret = regmap_write(sm->map, SM_CC_CTRL3, SM_CC_AUTO);
	/* A cable plugged in before probe may have no new attach edge. */
	port = READ_ONCE(sm->port);
	if (!ret && port)
		tcpm_cc_change(port);
	return ret;
}

static int sm_get_vbus(struct tcpc_dev *tcpc)
{
	unsigned int status;
	int ret = regmap_read(to_sm(tcpc)->map, SM_STATUS1, &status);

	return ret ?: !!(status & SM_VBUS_OK);
}

static int sm_set_vbus(struct tcpc_dev *tcpc, bool on, bool charge)
{
	struct sm5714_typec *sm = to_sm(tcpc);
	int ret;

	if (sm->sourcing == on)
		return 0;
	ret = on ? regulator_enable(sm->vbus) : regulator_disable(sm->vbus);
	if (!ret)
		sm->sourcing = on;
	return ret;
}

static int sm_set_vconn(struct tcpc_dev *tcpc, bool on)
{
	struct regmap *map = to_sm(tcpc)->map;
	unsigned int cc, val = SM_VCONN_OFF;
	int ret;

	if (on) {
		ret = regmap_read(map, SM_CC_STATUS, &cc);
		if (ret)
			return ret;
		val |= cc & SM_CC_FLIP ? 2 : 1;
	}
	return regmap_write(map, SM_CC_CTRL5, val);
}

static int sm_polarity(struct tcpc_dev *tcpc, enum typec_cc_polarity polarity)
{
	/* The PHY follows the hardware CC detector. TCPM drives the SS switch. */
	return 0;
}

static int sm_set_roles(struct tcpc_dev *tcpc, bool attached,
			enum typec_role power, enum typec_data_role data)
{
	unsigned int roles = (power == TYPEC_SOURCE ? SM_PD_SOURCE : 0) |
			     (data == TYPEC_HOST ? SM_PD_DFP : 0);

	return regmap_update_bits(to_sm(tcpc)->map, SM_PD_CTRL2,
				  SM_PD_SOURCE | SM_PD_DFP, attached ? roles : 0);
}

static int sm_get_limit(struct tcpc_dev *tcpc)
{
	return 500;
}

static int sm_apply_limit(struct sm5714_typec *sm)
{
	union power_supply_propval temp, limit;
	u32 ma = sm->negotiated_ma;
	int ret;

	/* Fail low if the battery monitor is unavailable or out of range. */
	if (ma > 100) {
		ret = power_supply_get_property(sm->gauge, POWER_SUPPLY_PROP_TEMP, &temp);
		if (ret || temp.intval < 50 || temp.intval >= 450)
			ma = 100;
		else if (temp.intval < 100 || temp.intval >= 400)
			ma = min(ma, 500U);
		queue_delayed_work(system_freezable_wq, &sm->limit_work, 4 * HZ);
	}
	if (ma == sm->applied_ma)
		return 0;
	limit.intval = ma * 1000;
	ret = power_supply_set_property(sm->charger, POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT,
					&limit);
	if (!ret)
		sm->applied_ma = ma;
	return ret;
}

static void sm_limit_work(struct work_struct *work)
{
	struct sm5714_typec *sm = container_of(to_delayed_work(work),
					      struct sm5714_typec, limit_work);

	if (sm_apply_limit(sm))
		dev_err_ratelimited(regmap_get_device(sm->map), "cannot set input limit\n");
}

static int sm_set_limit(struct tcpc_dev *tcpc, u32 ma, u32 mv)
{
	struct sm5714_typec *sm = to_sm(tcpc);

	/* This is the buck input only. Never send the charge pump's IBUS
	 * request straight to the SM5714. Round down to a 25 mA step.
	 */
	if (!mv || !ma)
		ma = 100;
	else
		ma = min3(ma, 2000U, 15000000U / mv);
	cancel_delayed_work_sync(&sm->limit_work);
	sm->negotiated_ma = rounddown(max(ma, 100U), 25);
	sm->applied_ma = 0;
	return sm_apply_limit(sm);
}

static int sm_pd_rx(struct tcpc_dev *tcpc, bool on)
{
	struct regmap *map = to_sm(tcpc)->map;
	unsigned int state;
	int ret;

	if (on) {
		ret = regmap_read(map, SM_PD_STATE3, &state);
		if (ret)
			return ret;
		if (state & GENMASK(2, 1)) {
			ret = regmap_write(map, SM_PD_CTRL4, SM_RESET_DONE);
			if (ret)
				return ret;
		}
	}
	return regmap_write(map, SM_PD_CTRL1, on ? SM_PD_ENABLE : 0);
}

static int sm_transmit(struct tcpc_dev *tcpc, enum tcpm_transmit_type type,
		       const struct pd_message *msg, unsigned int rev)
{
	struct regmap *map = to_sm(tcpc)->map;
	unsigned int count;
	int ret;

	if (type == TCPC_TX_HARD_RESET)
		return regmap_write(map, SM_PD_CTRL4, SM_HARD_RESET);
	if (type != TCPC_TX_SOP || !msg)
		return -EOPNOTSUPP;
	count = pd_header_cnt_le(msg->header);
	ret = regmap_bulk_write(map, SM_TX_HEADER, &msg->header, sizeof(msg->header));
	if (ret)
		return ret;
	if (count) {
		ret = regmap_bulk_write(map, SM_TX_DATA, msg->payload, count * sizeof(__le32));
		if (ret)
			return ret;
	}
	return regmap_write(map, SM_TX_REQ, SM_TX_SOP);
}

static int sm_receive(struct sm5714_typec *sm)
{
	struct pd_message msg = {};
	unsigned int src, count;
	int ret, ack;

	ret = regmap_read(sm->map, SM_RX_SRC, &src);
	if (ret || (src & 0xf))
		goto release;
	ret = regmap_bulk_read(sm->map, SM_RX_HEADER, &msg.header, sizeof(msg.header));
	if (ret)
		goto release;
	count = pd_header_cnt_le(msg.header);
	if (count)
		ret = regmap_bulk_read(sm->map, SM_RX_DATA, msg.payload, count * sizeof(__le32));
release:
	ack = regmap_write(sm->map, SM_RX_BUF, SM_RX_ACK);
	if (!ret && !ack && !(src & 0xf))
		tcpm_pd_receive(sm->port, &msg, TCPC_TX_SOP);
	return ret ?: ack;
}

static irqreturn_t sm_irq(int irq, void *data)
{
	struct sm5714_typec *sm = data;
	u8 events[5];
	int ret;

	ret = regmap_bulk_read(sm->map, SM_INT1, events, sizeof(events));
	if (ret)
		goto out;
	if (events[2] & SM_VCONN_FAULT) {
		sm_set_vconn(&sm->tcpc, false);
		tcpm_port_error_recovery(sm->port);
	}
	if (events[0] & (SM_ATTACH | SM_DETACH) || events[1] & SM_RP_CHANGE)
		tcpm_cc_change(sm->port);
	if (events[0] & (SM_VBUS_OK | SM_ATTACH | SM_DETACH) || events[1] & SM_VBUS_ZERO)
		tcpm_vbus_change(sm->port);
	if (events[3] & SM_TX_ERROR)
		tcpm_pd_transmit_complete(sm->port, TCPC_TX_FAILED);
	else if (events[3] & SM_TX_DISCARD)
		tcpm_pd_transmit_complete(sm->port, TCPC_TX_DISCARDED);
	else if (events[3] & (SM_TX_DONE | SM_HARD_DONE))
		tcpm_pd_transmit_complete(sm->port, TCPC_TX_SUCCESS);

	if (events[3] & SM_HARD_RX)
		tcpm_pd_hard_reset(sm->port);
	else if (events[3] & SM_RX_DONE)
		ret = sm_receive(sm);
out:
	if (ret)
		dev_err_ratelimited(regmap_get_device(sm->map), "PD interrupt: %d\n", ret);
	return IRQ_HANDLED;
}

static int sm_init(struct tcpc_dev *tcpc)
{
	struct regmap *map = to_sm(tcpc)->map;
	static const struct reg_sequence init[] = {
		{ SM_CC_CTRL1, SM_CC_DRP },
		{ SM_CORR5, 0 },
		{ SM_CORR4, 0 },
		{ SM_PD_CTRL1, 0 },
		{ SM_PD_CTRL2, 0x04 },
	};

	return regmap_multi_reg_write(map, init, ARRAY_SIZE(init));
}

static const struct regmap_config sm_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = 0xff,
};

static const struct tcpc_dev sm_ops = {
	.init = sm_init,
	.get_vbus = sm_get_vbus,
	.set_vbus = sm_set_vbus,
	.set_vconn = sm_set_vconn,
	.get_cc = sm_get_cc,
	.set_cc = sm_set_cc,
	.start_toggling = sm_toggle,
	.set_polarity = sm_polarity,
	.set_roles = sm_set_roles,
	.get_current_limit = sm_get_limit,
	.set_current_limit = sm_set_limit,
	.set_pd_rx = sm_pd_rx,
	.pd_transmit = sm_transmit,
};

static void sm_put_connector(void *data)
{
	fwnode_handle_put(data);
}

static void sm_unregister(struct sm5714_typec *sm)
{
	tcpm_unregister_port(sm->port);
	cancel_delayed_work_sync(&sm->limit_work);
	sm_pd_rx(&sm->tcpc, false);
	sm_set_vbus(&sm->tcpc, false, false);
	sm_set_vconn(&sm->tcpc, false);
	regmap_write(sm->map, SM_CC_CTRL1, SM_CC_DRP);
}

static int sm5714_typec_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct auxiliary_device *bridge;
	struct sm5714_typec *sm;
	struct tcpm_port *port;
	u8 events[5];
	const u8 masks[] = {
		0xff & ~(SM_VBUS_OK | SM_ATTACH | SM_DETACH),
		0xff & ~(SM_RP_CHANGE | SM_VBUS_ZERO),
		0xff & ~SM_VCONN_FAULT,
		0xff & ~(SM_RX_DONE | SM_TX_DONE | SM_TX_ERROR | SM_HARD_RX |
			 SM_HARD_DONE | SM_TX_DISCARD),
		0xff,
	};
	int ret;

	sm = devm_kzalloc(dev, sizeof(*sm), GFP_KERNEL);
	if (!sm)
		return -ENOMEM;
	sm->map = devm_regmap_init_i2c(client, &sm_config);
	if (IS_ERR(sm->map))
		return PTR_ERR(sm->map);
	sm->vbus = devm_regulator_get(dev, "vbus");
	if (IS_ERR(sm->vbus))
		return dev_err_probe(dev, PTR_ERR(sm->vbus), "VBUS regulator\n");
	sm->charger = devm_power_supply_get_by_reference(dev, "power-supplies");
	if (IS_ERR_OR_NULL(sm->charger))
		return dev_err_probe(dev, sm->charger ? PTR_ERR(sm->charger) : -EPROBE_DEFER,
				     "buck charger\n");
	sm->gauge = devm_power_supply_get_by_reference(dev, "monitored-battery");
	if (IS_ERR_OR_NULL(sm->gauge))
		return dev_err_probe(dev, sm->gauge ? PTR_ERR(sm->gauge) : -EPROBE_DEFER,
				     "battery gauge\n");
	INIT_DELAYED_WORK(&sm->limit_work, sm_limit_work);
	sm->tcpc = sm_ops;
	sm->tcpc.fwnode = device_get_named_child_node(dev, "connector");
	if (!sm->tcpc.fwnode)
		return -ENODEV;
	ret = devm_add_action_or_reset(dev, sm_put_connector, sm->tcpc.fwnode);
	if (ret)
		return ret;
	bridge = devm_drm_dp_hpd_bridge_alloc(dev, to_of_node(sm->tcpc.fwnode));
	if (IS_ERR(bridge))
		return PTR_ERR(bridge);

	/* TCPM doesn't propagate init errors. Check the bus before publishing. */
	ret = regmap_bulk_read(sm->map, SM_INT1, events, sizeof(events));
	if (ret)
		return ret;
	ret = regmap_bulk_write(sm->map, SM_MASK1, masks, sizeof(masks));
	if (ret)
		return ret;
	port = tcpm_register_port(dev, &sm->tcpc);
	if (IS_ERR(port))
		return dev_err_probe(dev, PTR_ERR(port), "register TCPM port\n");
	WRITE_ONCE(sm->port, port);
	i2c_set_clientdata(client, sm);
	ret = devm_request_threaded_irq(dev, client->irq, NULL, sm_irq,
					IRQF_ONESHOT, dev_name(dev), sm);
	if (ret)
		goto unregister;
	ret = devm_drm_dp_hpd_bridge_add(dev, bridge);
	if (ret) {
		devm_free_irq(dev, client->irq, sm);
		goto unregister;
	}
	tcpm_cc_change(port);
	tcpm_vbus_change(port);
	/* The I2C core handles wakeup-source and the wake IRQ. */
	return 0;

unregister:
	sm_unregister(sm);
	return ret;
}

static void sm5714_typec_remove(struct i2c_client *client)
{
	struct sm5714_typec *sm = i2c_get_clientdata(client);

	/* TCPM frees managed PD capabilities before I2C releases devres. */
	devm_free_irq(&client->dev, client->irq, sm);
	sm_unregister(sm);
}

static const struct of_device_id sm5714_typec_of_match[] = {
	{ .compatible = "siliconmitus,sm5714-typec" },
	{}
};
MODULE_DEVICE_TABLE(of, sm5714_typec_of_match);

static struct i2c_driver sm5714_typec_driver = {
	.driver = {
		.name = "sm5714-typec",
		.of_match_table = sm5714_typec_of_match,
	},
	.probe = sm5714_typec_probe,
	.remove = sm5714_typec_remove,
};
module_i2c_driver(sm5714_typec_driver);

MODULE_DESCRIPTION("Silicon Mitus SM5714 Type-C and USB PD controller");
MODULE_LICENSE("GPL");
