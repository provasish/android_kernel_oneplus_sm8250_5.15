// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2016-2017, The Linux Foundation. All rights reserved.
 */

#include <linux/module.h>
#include <linux/slab.h>
#include <linux/soc/qcom/pdr.h>
#include "audio_pdr.h"

/*
 * 5.15 port: soc/qcom/service-locator.h and soc/qcom/service-notifier.h
 * do not exist on 5.15. The backend is implemented with the 5.15 PDR
 * helpers (linux/soc/qcom/pdr.h). The on-wire PDR state values are
 * unchanged, so the SERVREG_NOTIF_* opcodes consumed by
 * audio_notifier.c keep their meaning. Service name/path follow the
 * 5.15 convention ("avs/audio", "msm/adsp/audio_pd").
 */
enum audio_pdr_servreg_state {
	SERVREG_NOTIF_SERVICE_STATE_DOWN_V01 = 0x0FFFFFFF,
	SERVREG_NOTIF_SERVICE_STATE_UP_V01 = 0x1FFFFFFF,
	SERVREG_NOTIF_SERVICE_STATE_EARLY_DOWN_V01 = 0x2FFFFFFF,
	SERVREG_NOTIF_SERVICE_STATE_UNINIT_V01 = 0x7FFFFFFF,
};

#define AUDIO_PDR_ADSP_CLIENT_NAME	"audio_pdr_adsp"
#define AUDIO_PDR_ADSP_SERVICE_NAME	"avs/audio"
#define AUDIO_PDR_ADSP_SERVICE_PATH	"msm/adsp/audio_pd"

struct audio_pdr_domain_data {
	const char *client_name;
	const char *service_name;
	const char *service_path;
	struct pdr_handle *handle;
	struct pdr_service *service;
	int curr_state;
	struct srcu_notifier_head cb_list;
};

static struct audio_pdr_domain_data audio_pdr_domains[AUDIO_PDR_DOMAIN_MAX] = {
	{	/* AUDIO_PDR_DOMAIN_ADSP */
		.client_name = AUDIO_PDR_ADSP_CLIENT_NAME,
		.service_name = AUDIO_PDR_ADSP_SERVICE_NAME,
		.service_path = AUDIO_PDR_ADSP_SERVICE_PATH,
		.curr_state = SERVREG_NOTIF_SERVICE_STATE_UNINIT_V01,
	}
};

struct srcu_notifier_head audio_pdr_cb_list;

static void audio_pdr_status_cb(int state, char *service_path, void *priv)
{
	struct audio_pdr_domain_data *domain = priv;
	unsigned long framework_state;
	int svc_state;

	if (!domain)
		return;

	/*
	 * SERVREG_SERVICE_STATE_UNINIT (0x7fffffff) is the transient state
	 * reported when the remote listener is registered before the service
	 * is initialized. It is not a DOWN notification: preserve the current
	 * state and do not broadcast framework DOWN, which would latch
	 * NO_SERVICE and suppress a later genuine UP.
	 */
	if (state == SERVREG_SERVICE_STATE_UNINIT) {
		pr_info("sm8250_audio: pdr_uninit_ignored service=%s state=0x%x\n",
			domain->service_name, state);
		return;
	}

	pr_debug("%s: service %s state 0x%x\n", __func__,
		 domain->service_name, state);

	if (state == SERVREG_SERVICE_STATE_UP) {
		framework_state = AUDIO_PDR_FRAMEWORK_UP;
		svc_state = SERVREG_NOTIF_SERVICE_STATE_UP_V01;
	} else {
		framework_state = AUDIO_PDR_FRAMEWORK_DOWN;
		svc_state = SERVREG_NOTIF_SERVICE_STATE_DOWN_V01;
	}

	domain->curr_state = svc_state;
	srcu_notifier_call_chain(&audio_pdr_cb_list, framework_state, NULL);
	srcu_notifier_call_chain(&domain->cb_list, svc_state, NULL);
}

/**
 * audio_pdr_register -
 *        register to PDR framework
 *
 * @nb: notifier block
 *
 * Returns 0 on success or error on failure
 */
int audio_pdr_register(struct notifier_block *nb)
{
	if (nb == NULL) {
		pr_err("%s: Notifier block is NULL\n", __func__);
		return -EINVAL;
	}
	return srcu_notifier_chain_register(&audio_pdr_cb_list, nb);
}
EXPORT_SYMBOL(audio_pdr_register);

/**
 * audio_pdr_deregister -
 *        Deregister from PDR framework
 *
 * @nb: notifier block
 *
 * Returns 0 on success or error on failure
 */
int audio_pdr_deregister(struct notifier_block *nb)
{
	if (nb == NULL) {
		pr_err("%s: Notifier block is NULL\n", __func__);
		return -EINVAL;
	}
	return srcu_notifier_chain_unregister(&audio_pdr_cb_list, nb);
}
EXPORT_SYMBOL(audio_pdr_deregister);

void *audio_pdr_service_register(int domain_id,
				 struct notifier_block *nb, int *curr_state)
{
	struct audio_pdr_domain_data *domain;

	if ((domain_id < 0) ||
	    (domain_id >= AUDIO_PDR_DOMAIN_MAX)) {
		pr_err("%s: Invalid service ID %d\n", __func__, domain_id);
		return ERR_PTR(-EINVAL);
	}
	if (nb == NULL || curr_state == NULL) {
		pr_err("%s: Invalid params\n", __func__);
		return ERR_PTR(-EINVAL);
	}

	domain = &audio_pdr_domains[domain_id];
	srcu_notifier_chain_register(&domain->cb_list, nb);
	*curr_state = domain->curr_state;

	return domain;
}
EXPORT_SYMBOL(audio_pdr_service_register);

int audio_pdr_service_deregister(void *service_handle,
	struct notifier_block *nb)
{
	struct audio_pdr_domain_data *domain = service_handle;

	if (domain < &audio_pdr_domains[0] ||
	    domain >= &audio_pdr_domains[AUDIO_PDR_DOMAIN_MAX]) {
		pr_err("%s: service handle is invalid\n", __func__);
		return -EINVAL;
	}

	return srcu_notifier_chain_unregister(&domain->cb_list, nb);
}
EXPORT_SYMBOL(audio_pdr_service_deregister);

static int __init audio_pdr_subsys_init(void)
{
	int i;

	srcu_init_notifier_head(&audio_pdr_cb_list);
	for (i = 0; i < AUDIO_PDR_DOMAIN_MAX; i++)
		srcu_init_notifier_head(&audio_pdr_domains[i].cb_list);
	return 0;
}

static int __init audio_pdr_late_init(void)
{
	struct audio_pdr_domain_data *domain =
		&audio_pdr_domains[AUDIO_PDR_DOMAIN_ADSP];
	int ret = 0;

	audio_pdr_subsys_init();

	domain->handle = pdr_handle_alloc(audio_pdr_status_cb, domain);
	if (IS_ERR_OR_NULL(domain->handle)) {
		ret = domain->handle ? PTR_ERR(domain->handle) : -ENODEV;
		domain->handle = NULL;
		pr_err("%s: pdr_handle_alloc failed ret %d\n",
			__func__, ret);
		goto framework_down;
	}

	domain->service = pdr_add_lookup(domain->handle,
					 domain->service_name,
					 domain->service_path);
	if (IS_ERR(domain->service)) {
		ret = PTR_ERR(domain->service);
		domain->service = NULL;
		pr_err("%s: pdr_add_lookup failed ret %d\n",
			__func__, ret);
		goto release_handle;
	}

	return 0;

release_handle:
	pdr_handle_release(domain->handle);
	domain->handle = NULL;
framework_down:
	srcu_notifier_call_chain(&audio_pdr_cb_list,
				 AUDIO_PDR_FRAMEWORK_DOWN, NULL);
	return ret;
}
module_init(audio_pdr_late_init);

static void __exit audio_pdr_late_exit(void)
{
	struct audio_pdr_domain_data *domain =
		&audio_pdr_domains[AUDIO_PDR_DOMAIN_ADSP];

	if (domain->handle) {
		pdr_handle_release(domain->handle);
		domain->handle = NULL;
		domain->service = NULL;
	}
}
module_exit(audio_pdr_late_exit);

MODULE_DESCRIPTION("PDR framework driver");
MODULE_LICENSE("GPL v2");
