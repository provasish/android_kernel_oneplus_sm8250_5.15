// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2011-2014, 2017-2019 The Linux Foundation. All rights reserved.
 */

#include <linux/init.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/of_device.h>
#include <sound/core.h>
#include <sound/soc.h>
#include <sound/pcm.h>

#define DRV_NAME "msm-pcm-hostless"

/*
 * No data passes through these streams, but the PCM core still wants limits to
 * check the parameters against. The 4.19 core had them for every no-host link.
 */
static const struct snd_pcm_hardware msm_pcm_hostless_hardware = {
	.info			= SNDRV_PCM_INFO_MMAP |
				  SNDRV_PCM_INFO_MMAP_VALID |
				  SNDRV_PCM_INFO_INTERLEAVED |
				  SNDRV_PCM_INFO_PAUSE |
				  SNDRV_PCM_INFO_RESUME,
	.formats		= SNDRV_PCM_FMTBIT_S16_LE |
				  SNDRV_PCM_FMTBIT_S32_LE,
	.period_bytes_min	= PAGE_SIZE >> 2,
	.period_bytes_max	= PAGE_SIZE >> 1,
	.periods_min		= 2,
	.periods_max		= 4,
	.buffer_bytes_max	= PAGE_SIZE * 4,
};

static int msm_pcm_hostless_open(struct snd_soc_component *component,
				 struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = asoc_substream_to_rtd(substream);

	if (!rtd->dai_link->no_pcm)
		snd_soc_set_runtime_hwparams(substream,
					     &msm_pcm_hostless_hardware);
	return 0;
}

static int msm_pcm_hostless_new(struct snd_soc_component *component,
				struct snd_soc_pcm_runtime *rtd)
{
	return snd_pcm_set_managed_buffer_all(rtd->pcm,
					      SNDRV_DMA_TYPE_CONTINUOUS, NULL,
					      0, PAGE_SIZE * 4);
}

static int msm_pcm_hostless_prepare(struct snd_soc_component *component,
				      struct snd_pcm_substream *substream)
{
	if (!substream) {
		pr_err("%s: invalid params\n", __func__);
		return -EINVAL;
	}
	if (cpu_latency_qos_request_active(&substream->latency_pm_qos_req))
		cpu_latency_qos_remove_request(&substream->latency_pm_qos_req);

	/* Nobody writes to a playback stream, so let it start while empty */
	if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK)
		substream->runtime->stop_threshold =
			substream->runtime->boundary;
	return 0;
}

static struct snd_soc_component_driver msm_soc_hostless_component = {
	.name		= DRV_NAME,
	.open		= msm_pcm_hostless_open,
	.pcm_construct	= msm_pcm_hostless_new,
	.prepare	= msm_pcm_hostless_prepare,
};

static int msm_pcm_hostless_probe(struct platform_device *pdev)
{

	pr_debug("%s: dev name %s\n", __func__, dev_name(&pdev->dev));
	return snd_soc_register_component(&pdev->dev,
				&msm_soc_hostless_component,
				NULL, 0);
}

static int msm_pcm_hostless_remove(struct platform_device *pdev)
{
	snd_soc_unregister_component(&pdev->dev);
	return 0;
}

static const struct of_device_id msm_pcm_hostless_dt_match[] = {
	{.compatible = "qcom,msm-pcm-hostless"},
	{}
};

static struct platform_driver msm_pcm_hostless_driver = {
	.driver = {
		.name = "msm-pcm-hostless",
		.owner = THIS_MODULE,
		.of_match_table = msm_pcm_hostless_dt_match,
		.suppress_bind_attrs = true,
	},
	.probe = msm_pcm_hostless_probe,
	.remove = msm_pcm_hostless_remove,
};

int __init msm_pcm_hostless_init(void)
{
	return platform_driver_register(&msm_pcm_hostless_driver);
}

void msm_pcm_hostless_exit(void)
{
	platform_driver_unregister(&msm_pcm_hostless_driver);
}

MODULE_DESCRIPTION("Hostless platform driver");
MODULE_LICENSE("GPL v2");
