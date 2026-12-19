/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Qualcomm audio compatibility definitions for the 5.15 cohort.
 *
 * Provenance:
 * - P1b canonical shared base: dt-bindings/sound/audio-codec-port-types.h
 *   and include/sound/wcd-dsp-mgr.h are staged in audio-kernel/include/.
 * - P2 SH-01: downstream swr_device_id ABI is restored in
 *   audio-kernel/include/soc/soundwire.h; SH-02 and SH-03 remove dead 4.19
 *   includes from swr-mstr-ctrl.h and msm_audio_ion.h.
 * - P3/P4: shared stock hwdep/compress ABI constants are consolidated below.
 *   The stateful PCM kcontrol helpers remain in their tested translation
 *   units because the P4 proposal did not provide complete implementations.
 * - P5: codec port binding values and MBHC jack bits are copied from the
 *   read-only Find X3 4.19 include headers. The 5.15 Type-C mode source is the
 *   SMB5 IIO channel; the removed 4.19 power_supply property is not recreated.
 */
#ifndef _AUDIO_QCOM_5_15_COMPAT_H
#define _AUDIO_QCOM_5_15_COMPAT_H

#include <linux/bitops.h>
#include <linux/qti_power_supply.h>
#include <sound/asound.h>

/* Legacy Qualcomm spelling; value matches the 5.15 QTI enum. */
#ifndef POWER_SUPPLY_TYPEC_NONE
#define POWER_SUPPLY_TYPEC_NONE QTI_POWER_SUPPLY_TYPEC_NONE
#endif
#ifndef POWER_SUPPLY_TYPEC_SINK_AUDIO_ADAPTER
#define POWER_SUPPLY_TYPEC_SINK_AUDIO_ADAPTER \
	QTI_POWER_SUPPLY_TYPEC_SINK_AUDIO_ADAPTER
#endif

/* SMB5 IIO channel exported for the Type-C mode enum. */
#define AUDIO_QCOM_TYPEC_MODE_CHANNEL "usb_typec_mode"

/* Values from the read-only 4.19 include/sound/jack.h. */
#ifndef SND_JACK_OC_HPHL
#define SND_JACK_OC_HPHL		0x0040
#endif
#ifndef SND_JACK_OC_HPHR
#define SND_JACK_OC_HPHR		0x0080
#endif
#ifndef SND_JACK_UNSUPPORTED
#define SND_JACK_UNSUPPORTED		0x0100
#endif
#ifndef SND_JACK_MICROPHONE2
#define SND_JACK_MICROPHONE2		0x0200
#endif
#ifndef SND_JACK_ANC_HEADPHONE
#define SND_JACK_ANC_HEADPHONE		(SND_JACK_HEADPHONE | \
					 SND_JACK_MICROPHONE | \
					 SND_JACK_MICROPHONE2)
#endif

/* P3/P4 Qualcomm hwdep ABI: values immediately after SNDRV_HWDEP_IFACE_LAST. */
#ifndef SNDRV_HWDEP_IFACE_AUDIO_BE
#define SNDRV_HWDEP_IFACE_AUDIO_BE	(SNDRV_HWDEP_IFACE_LAST + 1)
#endif
#ifndef SNDRV_HWDEP_IFACE_AUDIO_CODEC
#define SNDRV_HWDEP_IFACE_AUDIO_CODEC	(SNDRV_HWDEP_IFACE_LAST + 2)
#endif

/* P3/P4 legacy compress identifiers and metadata ABI values. */
#ifndef SND_AUDIOCODEC_AC3
#define SND_AUDIOCODEC_AC3		((__u32)0x00000015)
#endif
#ifndef SND_AUDIOCODEC_AC3_PASS_THROUGH
#define SND_AUDIOCODEC_AC3_PASS_THROUGH	((__u32)0x00000016)
#endif
#ifndef SND_AUDIOCODEC_DTS
#define SND_AUDIOCODEC_DTS		((__u32)0x00000018)
#endif
#ifndef SND_AUDIOCODEC_EAC3
#define SND_AUDIOCODEC_EAC3		((__u32)0x00000019)
#endif
#ifndef SND_AUDIOCODEC_DSD
#define SND_AUDIOCODEC_DSD		((__u32)0x00000022)
#endif
#ifndef SND_AUDIOCODEC_TRUEHD
#define SND_AUDIOCODEC_TRUEHD		((__u32)0x00000024)
#endif
#ifndef COMPRESSED_TIMESTAMP_FLAG
#define COMPRESSED_TIMESTAMP_FLAG	0x0001
#endif
#ifndef SNDRV_COMPRESS_RENDER_MODE_AUDIO_MASTER
#define SNDRV_COMPRESS_RENDER_MODE_AUDIO_MASTER	0
#define SNDRV_COMPRESS_RENDER_MODE_STC_MASTER	1
#define SNDRV_COMPRESS_RENDER_MODE_TTP		2
#endif
#ifndef SNDRV_COMPRESS_RENDER_MODE
#define SNDRV_COMPRESS_RENDER_MODE	6
#define SNDRV_COMPRESS_RENDER_WINDOW	8
#define SNDRV_COMPRESS_START_DELAY	9
#define SNDRV_COMPRESS_LATENCY_MODE	12
#endif
#ifndef SNDRV_COMPRESS_LEGACY_LATENCY_MODE
#define SNDRV_COMPRESS_LEGACY_LATENCY_MODE	0
#define SNDRV_COMPRESS_LOW_LATENCY_MODE	1
#endif

#endif /* _AUDIO_QCOM_5_15_COMPAT_H */
