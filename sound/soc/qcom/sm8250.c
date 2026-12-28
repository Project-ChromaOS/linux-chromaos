// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2020, Linaro Limited

#include <dt-bindings/sound/qcom,q6afe.h>
#include <linux/clk.h>
#include <linux/module.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <sound/soc.h>
#include <sound/soc-dapm.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <linux/soundwire/sdw.h>
#include <sound/jack.h>
#include <linux/input-event-codes.h>
#include "qdsp6/q6afe.h"
#include "common.h"
#include "usb_offload_utils.h"
#include "sdw.h"

#define MI2S_BCLK_RATE		1536000

struct sm8250_snd_data {
	bool stream_prepared[AFE_PORT_MAX];
	struct clk *tdm_bitclk;
	bool tdm_enabled;
	struct snd_soc_card *card;
	struct snd_soc_jack jack;
	struct snd_soc_jack usb_offload_jack;
	bool usb_offload_jack_setup;
	struct snd_soc_jack dp_jack;
	bool jack_setup;
};

static int sm8250_snd_init(struct snd_soc_pcm_runtime *rtd)
{
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);

	switch (cpu_dai->id) {
	case DISPLAY_PORT_RX:
		return qcom_snd_dp_jack_setup(rtd, &data->dp_jack, 0);
	case USB_RX:
		return qcom_snd_usb_offload_jack_setup(rtd, &data->usb_offload_jack,
						       &data->usb_offload_jack_setup);
	case RX_CODEC_DMA_RX_0:
		/*
		 * The RX macro digital gain goes up to +40 dB. Userspace that
		 * maps full volume to the top of the range (PipeWire, PulseAudio)
		 * would clip there, so stop the interpolator gains at 0 dB.
		 */
		snd_soc_limit_volume(rtd->card, "RX_RX0 Digital Volume", 84);
		snd_soc_limit_volume(rtd->card, "RX_RX1 Digital Volume", 84);
		snd_soc_limit_volume(rtd->card, "RX_RX2 Digital Volume", 84);
		fallthrough;
	default:
		return qcom_snd_wcd_jack_setup(rtd, &data->jack, &data->jack_setup);
	}
}

static void sm8250_snd_exit(struct snd_soc_pcm_runtime *rtd)
{
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);

	if (cpu_dai->id == USB_RX)
		qcom_snd_usb_offload_jack_remove(rtd,
						 &data->usb_offload_jack_setup);

}

static int sm8250_be_hw_params_fixup(struct snd_soc_pcm_runtime *rtd,
				     struct snd_pcm_hw_params *params)
{
	struct snd_interval *rate = hw_param_interval(params,
					SNDRV_PCM_HW_PARAM_RATE);
	struct snd_interval *channels = hw_param_interval(params,
					SNDRV_PCM_HW_PARAM_CHANNELS);
	struct snd_mask *fmt = hw_param_mask(params, SNDRV_PCM_HW_PARAM_FORMAT);

	rate->min = rate->max = 48000;
	channels->min = channels->max = 2;
	snd_mask_set_format(fmt, SNDRV_PCM_FORMAT_S16_LE);

	return 0;
}

static int sm8250_snd_startup(struct snd_pcm_substream *substream)
{
	unsigned int fmt = SND_SOC_DAIFMT_BP_FP;
	unsigned int codec_dai_fmt = SND_SOC_DAIFMT_BC_FC;
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct snd_soc_dai *codec_dai = snd_soc_rtd_to_codec(rtd, 0);

	switch (cpu_dai->id) {
	case PRIMARY_MI2S_RX:
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_I2S;
		snd_soc_dai_set_sysclk(cpu_dai,
			Q6AFE_LPASS_CLK_ID_PRI_MI2S_IBIT,
			MI2S_BCLK_RATE, SNDRV_PCM_STREAM_PLAYBACK);
		snd_soc_dai_set_fmt(cpu_dai, fmt);
		snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
		break;
	case SECONDARY_MI2S_RX:
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_I2S;
		snd_soc_dai_set_sysclk(cpu_dai,
			Q6AFE_LPASS_CLK_ID_SEC_MI2S_IBIT,
			MI2S_BCLK_RATE, SNDRV_PCM_STREAM_PLAYBACK);
		snd_soc_dai_set_fmt(cpu_dai, fmt);
		snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
		break;
	case TERTIARY_MI2S_RX:
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_I2S;
		snd_soc_dai_set_sysclk(cpu_dai,
			Q6AFE_LPASS_CLK_ID_TER_MI2S_IBIT,
			MI2S_BCLK_RATE, SNDRV_PCM_STREAM_PLAYBACK);
		snd_soc_dai_set_fmt(cpu_dai, fmt);
		snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
		break;
	case QUINARY_MI2S_RX:
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_I2S;
		snd_soc_dai_set_sysclk(cpu_dai,
			Q6AFE_LPASS_CLK_ID_QUI_MI2S_IBIT,
			MI2S_BCLK_RATE, SNDRV_PCM_STREAM_PLAYBACK);
		snd_soc_dai_set_fmt(cpu_dai, fmt);
		snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
		break;
	case SENARY_MI2S_RX:
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_I2S;
		snd_soc_dai_set_sysclk(cpu_dai,
			Q6AFE_LPASS_CLK_ID_SEN_MI2S_IBIT,
			MI2S_BCLK_RATE, SNDRV_PCM_STREAM_PLAYBACK);
		snd_soc_dai_set_fmt(cpu_dai, fmt);
		snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
		break;
	case LPI_MI2S_RX_0:
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_I2S;
		snd_soc_dai_set_sysclk(cpu_dai,
			Q6AFE_LPASS_CLK_ID_INT0_MI2S_IBIT,
			MI2S_BCLK_RATE, SNDRV_PCM_STREAM_PLAYBACK);
		snd_soc_dai_set_fmt(cpu_dai, fmt);
		snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
		break;
	case LPI_MI2S_TX_3:
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_I2S;
		snd_soc_dai_set_sysclk(cpu_dai,
			Q6AFE_LPASS_CLK_ID_INT3_MI2S_IBIT,
			MI2S_BCLK_RATE, SNDRV_PCM_STREAM_CAPTURE);
		snd_soc_dai_set_fmt(cpu_dai, fmt);
		snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
		break;
	default:
		break;
	}

	return qcom_snd_sdw_startup(substream);
}

static int sm8250_snd_prepare(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);

	return qcom_snd_sdw_prepare(substream, &data->stream_prepared[cpu_dai->id]);
}

static int sm8250_snd_hw_free(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);

	return qcom_snd_sdw_hw_free(substream, &data->stream_prepared[cpu_dai->id]);
}

static const struct snd_soc_ops sm8250_be_ops = {
	.startup = sm8250_snd_startup,
	.shutdown = qcom_snd_sdw_shutdown,
	.hw_free = sm8250_snd_hw_free,
	.prepare = sm8250_snd_prepare,
};

static int sm8250_tdm_hw_params(struct snd_pcm_substream *substream,
				struct snd_pcm_hw_params *params)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_dai *cpu = snd_soc_rtd_to_cpu(rtd, 0);
	struct qcom_snd_tdm_slot_cfg *codecs __free(kfree) =
		kcalloc(rtd->dai_link->num_codecs, sizeof(*codecs), GFP_KERNEL);
	unsigned int offsets[AFE_PORT_MAX_AUDIO_CHAN_CNT];
	struct qcom_snd_tdm_slot_cfg cfg;
	unsigned int slot, count = 0;
	int ret, rate;

	if (!codecs)
		return -ENOMEM;

	ret = qcom_snd_get_dai_tdm_slots(rtd, &cfg, codecs);
	if (ret)
		return ret;

	if (!cfg.slots || params_width(params) > cfg.slot_width ||
	    hweight32(cfg.rx_mask) != params_channels(params) ||
	    params_channels(params) > ARRAY_SIZE(offsets))
		return -EINVAL;

	ret = qcom_snd_apply_dai_tdm_slots_cfg(rtd, &cfg, codecs);
	if (ret)
		return ret;

	/* Q6AFE takes byte offsets within the frame, including unused slots. */
	for (slot = 0; slot < cfg.slots; slot++)
		if (cfg.rx_mask & BIT(slot))
			offsets[count++] = slot * cfg.slot_width / 8;

	ret = snd_soc_dai_set_channel_map(cpu, 0, NULL, count, offsets);
	if (ret)
		return ret;

	rate = snd_soc_tdm_params_to_bclk(params, cfg.slot_width, cfg.slots, 1);
	if (rate <= 0)
		return -EINVAL;

	ret = clk_set_rate(data->tdm_bitclk, rate);
	if (ret || data->tdm_enabled)
		return ret;

	ret = clk_prepare_enable(data->tdm_bitclk);
	if (!ret)
		data->tdm_enabled = true;

	return ret;
}

static int sm8250_tdm_hw_free(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);

	if (data->tdm_enabled) {
		clk_disable_unprepare(data->tdm_bitclk);
		data->tdm_enabled = false;
	}

	return 0;
}

static const struct snd_soc_ops sm8250_tdm_ops = {
	.hw_params = sm8250_tdm_hw_params,
	.hw_free = sm8250_tdm_hw_free,
};

static int gts7fewifi_fe_startup(struct snd_pcm_substream *substream)
{
	if (substream->stream != SNDRV_PCM_STREAM_PLAYBACK)
		return 0;

	/*
	 * The Samsung ADSP rejects CRAS's maximum 130560-frame playback
	 * buffer at map time. Keep periods at 10 or 20 ms at 48 kHz, as
	 * on the capture path. Q6ASM already requires steps of 480 frames.
	 */
	return snd_pcm_hw_constraint_minmax(substream->runtime,
					    SNDRV_PCM_HW_PARAM_PERIOD_SIZE, 480, 960);
}

static const struct snd_soc_ops gts7fewifi_fe_ops = {
	.startup = gts7fewifi_fe_startup,
};

static void sm8250_add_be_ops(struct snd_soc_card *card)
{
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(card);
	struct snd_soc_dai_link *link;
	int i;

	for_each_card_prelinks(card, i, link) {
		if (data->tdm_bitclk && link->dynamic && !link->no_pcm) {
			link->ops = &gts7fewifi_fe_ops;
			continue;
		}

		if (data->tdm_bitclk && link->no_pcm && link->id == QUATERNARY_TDM_RX_0) {
			link->be_hw_params_fixup = qcom_snd_be_hw_params_fixup;
			link->ops = &sm8250_tdm_ops;
			continue;
		}

		if (link->no_pcm == 1) {
			link->init = sm8250_snd_init;
			link->exit = sm8250_snd_exit;
			link->be_hw_params_fixup = sm8250_be_hw_params_fixup;
			link->ops = &sm8250_be_ops;
		}
	}
}

static int gts7fewifi_get_tdm_clock(struct device *dev, struct sm8250_snd_data *data)
{
	struct platform_device *supplier;
	struct of_phandle_args args;
	struct device_link *link;
	int ret;

	ret = of_parse_phandle_with_args(dev->of_node, "clocks", "#clock-cells", 0, &args);
	if (ret)
		return ret;
	supplier = of_find_device_by_node(args.np);
	of_node_put(args.np);
	if (!supplier)
		return -EPROBE_DEFER;

	/*
	 * The clock provider is removed when ADSP restarts. Unbind the card
	 * before the provider goes away so a new probe gets a fresh clock.
	 */
	link = device_link_add(dev, &supplier->dev, DL_FLAG_AUTOREMOVE_CONSUMER);
	if (!link || !device_is_bound(&supplier->dev))
		ret = -EPROBE_DEFER;
	put_device(&supplier->dev);
	if (ret)
		return ret;

	data->tdm_bitclk = devm_clk_get(dev, "tdm-bit");
	return PTR_ERR_OR_ZERO(data->tdm_bitclk);
}

static int sm8250_platform_probe(struct platform_device *pdev)
{
	struct snd_soc_card *card;
	struct sm8250_snd_data *data;
	struct device *dev = &pdev->dev;
	int ret;

	card = devm_kzalloc_obj(dev, *card);
	if (!card)
		return -ENOMEM;

	card->owner = THIS_MODULE;
	/* Allocate the private data */
	data = devm_kzalloc_obj(dev, *data);
	if (!data)
		return -ENOMEM;

	card->dev = dev;
	if (of_device_is_compatible(dev->of_node, "samsung,gts7fewifi-sndcard")) {
		/* The tablet uses a non-inverted, uncoupled Q6AFE bit clock. */
		ret = gts7fewifi_get_tdm_clock(dev, data);
		if (ret)
			return dev_err_probe(dev, ret,
					     "Failed to get TDM clock\n");
	}
	dev_set_drvdata(dev, card);
	snd_soc_card_set_drvdata(card, data);
	ret = qcom_snd_parse_of(card);
	if (ret)
		return ret;

	card->driver_name = of_device_get_match_data(dev);
	sm8250_add_be_ops(card);
	return devm_snd_soc_register_card(dev, card);
}

static const struct of_device_id snd_sm8250_dt_match[] = {
	{ .compatible = "fairphone,fp4-sndcard", .data = "sm7225" },
	{ .compatible = "fairphone,fp5-sndcard", .data = "qcm6490" },
	{ .compatible = "motorola,dubai-sndcard", .data = "sm7325" },
	{ .compatible = "qcom,qrb2210-sndcard", .data = "qcm2290" },
	{ .compatible = "qcom,qrb4210-rb2-sndcard", .data = "sm4250" },
	{ .compatible = "qcom,qrb5165-rb5-sndcard", .data = "sm8250" },
	{ .compatible = "qcom,sdm660-sndcard", .data = "sdm660" },
	{ .compatible = "qcom,sm8250-sndcard", .data = "sm8250" },
	{ .compatible = "samsung,gts7fewifi-sndcard", .data = "sm7325" },
	{}
};

MODULE_DEVICE_TABLE(of, snd_sm8250_dt_match);

static struct platform_driver snd_sm8250_driver = {
	.probe  = sm8250_platform_probe,
	.driver = {
		.name = "snd-sm8250",
		.of_match_table = snd_sm8250_dt_match,
	},
};
module_platform_driver(snd_sm8250_driver);
MODULE_AUTHOR("Srinivas Kandagatla <srinivas.kandagatla@linaro.org");
MODULE_DESCRIPTION("SM8250 ASoC Machine Driver");
MODULE_LICENSE("GPL");
