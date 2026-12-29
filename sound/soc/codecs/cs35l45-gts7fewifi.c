// SPDX-License-Identifier: GPL-2.0-only
/* SM-T733 stereo speaker parameters from its Samsung DT and mixer profile. */
#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/module.h>

#include "cs35l45.h"

#define T733_CSPL		0xcd
#define T733_VIMON		0xf204
#define T733_EFFICIENCY		0xf205
#define T733_DEFAULT_RDC	8580

/* Apply the stock no-EFS fallback before starting the protection firmware.
 * These are nominal values. No factory VIMON calibration is available.
 */
static const struct {
	u32 algorithm;
	const char *name;
	u32 value;
} t733_defaults[] = {
	{ T733_CSPL, "CAL_STATUS", 1 },
	{ T733_CSPL, "CAL_R", T733_DEFAULT_RDC },
	{ T733_CSPL, "CAL_AMBIENT", 23 },
	{ T733_CSPL, "CAL_CHECKSUM", T733_DEFAULT_RDC + 1 },
	{ T733_VIMON, "VIMON_CAL_STATE", 1 }, /* invalid */
	{ T733_EFFICIENCY, "EFFICIENCY_ENABLE", 0 },
};

static int t733_check_protection(struct cs_dsp *dsp)
{
	static const struct {
		const char *name;
		u32 expected;
	} checks[] = {
		{ "CSPL_ENABLE", 1 },
		{ "CSPL_ERRORNO", 0 },
		{ "CSPL_STATE", 0 }, /* RUNNING in the Samsung Protection image */
		{ "CAL_R_SELECTED", T733_DEFAULT_RDC },
	};
	unsigned int i;

	guard(mutex)(&dsp->pwr_lock);
	if (!dsp->running)
		return -EIO;

	for (i = 0; i < ARRAY_SIZE(checks); i++) {
		struct cs_dsp_coeff_ctl *ctl;
		u32 data;
		int ret;

		ctl = cs_dsp_get_ctl(dsp, checks[i].name, WMFW_ADSP2_XM, T733_CSPL);
		if (!ctl || !ctl->enabled || ctl->len != sizeof(data) ||
		    ctl->subname_len != strlen(checks[i].name))
			return -EINVAL;
		/* Verify the DSP's live selection, independently of the ALSA cache. */
		ret = cs_dsp_read_data_word(dsp, WMFW_ADSP2_XM,
					    ctl->alg_region.base + ctl->offset, &data);
		if (ret)
			return ret;
		if (data != checks[i].expected)
			return -EAGAIN;
	}
	return 0;
}

static int t733_set_amp(struct cs35l45_private *cs35l45, bool enable)
{
	struct regmap *map = cs35l45->regmap;
	unsigned int route, block, gain;
	int ret, i;

	if (!enable)
		return regmap_clear_bits(map, CS35L45_BLOCK_ENABLES, CS35L45_AMP_EN_MASK);

	ret = regmap_read(map, CS35L45_DACPCM1_INPUT, &route);
	if (ret)
		return ret;
	ret = regmap_read(map, CS35L45_BLOCK_ENABLES2, &block);
	if (ret)
		return ret;
	ret = regmap_read(map, CS35L45_AMP_GAIN, &gain);
	if (ret)
		return ret;
	if ((route & CS35L45_PCM_SRC_MASK) != CS35L45_PCM_SRC_DSP_TX1 ||
	    !(block & CS35L45_BBPE_EN_MASK) || (gain & CS35L45_AMP_GAIN_PCM_MASK))
		return -EINVAL;

	/* The resistance selection can lag the mailbox resume acknowledgement. */
	for (i = 0; i < 10; i++) {
		ret = t733_check_protection(&cs35l45->dsp.cs_dsp);
		if (ret != -EAGAIN)
			break;
		usleep_range(2000, 2500);
	}
	if (ret) {
		dev_err_ratelimited(cs35l45->dev, "speaker protection not ready: %d\n", ret);
		return ret;
	}
	return regmap_set_bits(map, CS35L45_BLOCK_ENABLES, CS35L45_AMP_EN_MASK);
}

static int t733_pre_run(struct wm_adsp *adsp)
{
	struct cs_dsp *dsp = &adsp->cs_dsp;
	struct cs_dsp_coeff_ctl *ctl;
	unsigned int i, addr;
	u32 value;
	int ret;

	/* The control names and nominal values belong to the T733 v0.55.0 image. */
	if (dsp->fw_id != 0x4fa00 || dsp->fw_vendor_id != 2 ||
	    dsp->fw_id_version != 0x3700)
		return -EINVAL;

	for (i = 0; i < ARRAY_SIZE(t733_defaults); i++) {
		const char *name = t733_defaults[i].name;
		__be32 raw = cpu_to_be32(t733_defaults[i].value);

		ctl = cs_dsp_get_ctl(dsp, name, WMFW_ADSP2_XM, t733_defaults[i].algorithm);
		/* The firmware uses legacy flags == 0 for CAL_R, CAL_STATUS and
		 * CAL_CHECKSUM. cs_dsp treats those as read/write bytes.
		 */
		if (!ctl || !ctl->enabled || ctl->len != sizeof(raw) ||
		    ctl->type != WMFW_CTL_TYPE_BYTES || ctl->subname_len != strlen(name) ||
		    (ctl->flags && !(ctl->flags & WMFW_CTL_FLAG_WRITEABLE))) {
			dev_err(dsp->dev, "Missing or incompatible DSP control %s\n", name);
			return -EINVAL;
		}

		if (!(ctl->flags & WMFW_CTL_FLAG_VOLATILE)) {
			/* cs_dsp_run() syncs cached controls after this callback. */
			ret = cs_dsp_coeff_write_ctrl(ctl, 0, &raw, sizeof(raw));
			if (ret < 0)
				return ret;
			continue;
		}

		/* Volatile controls have no cache. The core is still stopped. */
		addr = ctl->alg_region.base + ctl->offset;
		ret = cs_dsp_write_data_word(dsp, WMFW_ADSP2_XM, addr, t733_defaults[i].value);
		if (ret)
			return ret;
		ret = cs_dsp_read_data_word(dsp, WMFW_ADSP2_XM, addr, &value);
		if (ret || value != t733_defaults[i].value)
			return ret ?: -EIO;
	}

	return 0;
}

/* Preserve fields that the original board description leaves unspecified. */
static const struct {
	unsigned int reg;
	unsigned int mask;
	unsigned int val;
} t733_settings[] = {
	{ CS35L45_BLOCK_ENABLES, CS35L45_AMP_EN_MASK, 0 },
	{ CS35L45_AMP_GAIN, CS35L45_AMP_GAIN_PCM_MASK, 0 }, /* 10 dBV */
	{ CS35L45_BST_BPE_INST_THLD, 0xffffffff, 0x5a46281e },
	{ CS35L45_BST_BPE_INST_ILIM, 0x7f7f7f7f, 0x3c140c04 },
	{ CS35L45_BST_BPE_INST_SS_ILIM, 0x7f7f7f7f, 0x1c080400 },
	{ CS35L45_BST_BPE_INST_ATK_RATE, 0x07070700, 0x06060300 },
	{ CS35L45_BST_BPE_INST_HOLD_TIME, 0x0f0f0f0f, 0x02020202 },
	{ CS35L45_BST_BPE_INST_RLS_RATE, 0x1f1f1f1f, 0x06060606 },
	{ CS35L45_BST_BPE_MISC_CONFIG, 0x0001b703, 0x00000600 },
	{ CS35L45_BST_BPE_IL_LIM_THLD, 0x1fffffff, 0x00000834 },
	{ CS35L45_BST_BPE_IL_LIM_DLY, 0x007fffff, 0x00000402 },
	{ CS35L45_HVLV_CONFIG, 0x00c0001c, 0x00000004 },
	{ CS35L45_CLASSH_CONFIG1, 0x00001fff, 0x00000504 },
	{ CS35L45_CLASSH_CONFIG2, 0x00ffffff, 0x008228fa },
	{ CS35L45_CLASSH_CONFIG3, 0x001f0fff, 0x0001002d },
	{ CS35L45_BLOCK_ENABLES2, CS35L45_BBPE_EN_MASK, CS35L45_BBPE_EN_MASK },
	{ CS35L45_DSP1RX1_INPUT, CS35L45_PCM_SRC_MASK, CS35L45_PCM_SRC_ASP_RX1 },
	{ CS35L45_DSP1RX2_INPUT, CS35L45_PCM_SRC_MASK, CS35L45_PCM_SRC_ASP_RX1 },
	{ CS35L45_DSP1RX3_INPUT, CS35L45_PCM_SRC_MASK, CS35L45_PCM_SRC_VMON },
	{ CS35L45_DSP1RX4_INPUT, CS35L45_PCM_SRC_MASK, CS35L45_PCM_SRC_IMON },
	{ CS35L45_DSP1RX5_INPUT, CS35L45_PCM_SRC_MASK, CS35L45_PCM_SRC_VDD_BATTMON },
	{ CS35L45_DSP1RX6_INPUT, CS35L45_PCM_SRC_MASK, CS35L45_PCM_SRC_VDD_BSTMON },
	{ CS35L45_DSP1RX7_INPUT, CS35L45_PCM_SRC_MASK, CS35L45_PCM_SRC_CLASSH_TGT },
	{ CS35L45_DACPCM1_INPUT, CS35L45_PCM_SRC_MASK, CS35L45_PCM_SRC_DSP_TX1 },
};

int cs35l45_gts7fewifi_configure(struct cs35l45_private *cs35l45)
{
	struct regmap *map = cs35l45->regmap;
	unsigned int i, slot;
	int ret;

	if (cs35l45->bus_type != CONTROL_BUS_I2C ||
	    (cs35l45->i2c_addr != 0x30 && cs35l45->i2c_addr != 0x31))
		return -EINVAL;

	for (i = 0; i < ARRAY_SIZE(t733_settings); i++) {
		ret = regmap_update_bits(map, t733_settings[i].reg,
					 t733_settings[i].mask, t733_settings[i].val);
		if (ret)
			return ret;
	}

	/* Each DSP takes its own channel from ASP_RX1. */
	slot = cs35l45->i2c_addr - 0x30;
	ret = regmap_update_bits(map, CS35L45_ASP_FRAME_CONTROL5, CS35L45_ASP_RX_ALL_SLOTS,
				 FIELD_PREP(CS35L45_ASP_RX1_SLOT_MASK, slot) |
				 FIELD_PREP(CS35L45_ASP_RX2_SLOT_MASK, slot ^ 1));
	if (ret)
		return ret;

	cs35l45->dsp.pre_run = t733_pre_run;
	cs35l45->set_protected_amp = t733_set_amp;
	return 0;
}

MODULE_IMPORT_NS("FW_CS_DSP");
