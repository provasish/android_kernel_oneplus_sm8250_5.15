# SPDX-License-Identifier: GPL-2.0-only
# Shared ABI macro set for Oplus scheduling & memory modules (Phase 3-6).
# Every module accessing struct oplus_task_struct MUST include this file so
# all field offsets match identically across modules.

OPLUS_SCHED_CCFLAGS := \
	-I$(srctree) \
	-I$(srctree)/kernel/sched \
	-I$(srctree)/fs/proc \
	-I$(srctree)/qcom/include \
	-I$(srctree)/qcom/perf \
	-DCONFIG_OPLUS_SYSTEM_KERNEL_QCOM=1 \
	-DCONFIG_SCHED_WALT_MODULE=1 \
	-DCONFIG_OPLUS_CPU_AUDIO_PERF=1 \
	-DCONFIG_OPLUS_FEATURE_SCHED_ASSIST_MODULE=1 \
	-DCONFIG_OPLUS_FEATURE_FRAME_BOOST_MODULE=1 \
	-DCONFIG_OPLUS_FEATURE_CPU_JANKINFO_MODULE=1 \
	-DCONFIG_OPLUS_FEATURE_QOS_SCHED_MODULE=1 \
	-DCONFIG_OPLUS_LOCKING_STRATEGY_MODULE=1 \
	-DCONFIG_OPLUS_BINDER_STRATEGY_MODULE=1 \
	-DCONFIG_OPLUS_FEATURE_TASK_SCHED_MODULE=1 \
	-DCONFIG_OPLUS_FEATURE_TASK_LOAD_MODULE=1 \
	-DCONFIG_OPLUS_FEATURE_ABNORMAL_FLAG_MODULE=1
