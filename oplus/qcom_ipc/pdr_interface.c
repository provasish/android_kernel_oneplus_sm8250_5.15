// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2020 The Linux Foundation. All rights reserved.
 * Copyright (c) 2021,2023 Qualcomm Innovation Center, Inc. All rights reserved.
 */

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/workqueue.h>

#include "pdr_internal.h"
#include "qcom_common.h"

#define PDR_IND_NOTIF_TIMEOUT CONFIG_PDR_INDICATION_NOTIF_TIMEOUT

struct pdr_service {
	char service_name[SERVREG_NAME_LENGTH + 1];
	char service_path[SERVREG_NAME_LENGTH + 1];

	struct sockaddr_qrtr addr;

	unsigned int instance;
	unsigned int service;
	u8 service_data_valid;
	u32 service_data;
	int state;

	bool need_notifier_register;
	bool need_notifier_remove;
	bool need_locator_lookup;
	bool need_service_lookup;
	bool service_connected;
	unsigned int fx3_e5d9_peer_gen;

	struct list_head node;
};

struct pdr_handle {
	struct qmi_handle locator_hdl;
	struct qmi_handle notifier_hdl;

	struct sockaddr_qrtr locator_addr;

	struct list_head lookups;
	struct list_head indack_list;

	/* control access to pdr lookup/indack lists */
	struct mutex list_lock;

	/* serialize pd status invocation */
	struct mutex status_lock;

	/* control access to the locator state */
	struct mutex lock;

	bool locator_init_complete;
	bool stopping;

	struct work_struct locator_work;
	struct work_struct notifier_work;
	struct work_struct indack_work;

	struct workqueue_struct *notifier_wq;
	struct workqueue_struct *indack_wq;

	/* E5C7: delayed listener re-register for DOWN services. Timer
	 * callback only flags and queues work (mutex-safe); the work
	 * re-arms. Uses only already-imported timer/workqueue APIs. */
	struct timer_list retry_timer;
	int retry_count;
	bool retry_armed;
	bool retry_pending;

	void (*status)(int state, char *service_path, void *priv);
	void *priv;
};

struct pdr_list_node {
	enum servreg_service_state curr_state;
	u16 transaction_id;
	struct pdr_service *pds;
	struct list_head node;
	struct timer_list timer;
	struct sockaddr_qrtr peer;
	unsigned int arrival_gen;
};

static const char * const ind_notif_timeout_msg =
	"PDR: Indication notifier %s, state: 0x%x, trans-id: %d\n taking too long";

static int pdr_locator_new_server(struct qmi_handle *qmi,
				  struct qmi_service *svc)
{
	struct pdr_handle *pdr = container_of(qmi, struct pdr_handle,
					      locator_hdl);

	mutex_lock(&pdr->lock);
	if (pdr->stopping) {
		mutex_unlock(&pdr->lock);
		return 0;
	}
	/* Create a local client port for QMI communication */
	pdr->locator_addr.sq_family = AF_QIPCRTR;
	pdr->locator_addr.sq_node = svc->node;
	pdr->locator_addr.sq_port = svc->port;

	pdr->locator_init_complete = true;
	schedule_work(&pdr->locator_work);
	mutex_unlock(&pdr->lock);

	pr_debug("FX3E5BV pdr_locator_server node=%u port=%u\n",
		svc->node, svc->port);

	return 0;
}

static void pdr_locator_del_server(struct qmi_handle *qmi,
				   struct qmi_service *svc)
{
	struct pdr_handle *pdr = container_of(qmi, struct pdr_handle,
					      locator_hdl);

	mutex_lock(&pdr->lock);
	pdr->locator_init_complete = false;

	pdr->locator_addr.sq_node = 0;
	pdr->locator_addr.sq_port = 0;
	mutex_unlock(&pdr->lock);
}

static const struct qmi_ops pdr_locator_ops = {
	.new_server = pdr_locator_new_server,
	.del_server = pdr_locator_del_server,
};

#define FX3_E5D9_AUDIO_PD "msm/adsp/audio_pd"

extern unsigned int fx3_e5d9_get_gen(void);
extern void fx3_e5d9_audio_pd_up(const char *edge, unsigned int arrival_gen,
				const char *path, unsigned int state,
				const void *sender, bool defer_open);
extern bool fx3_e5d9_audio_pd_down(unsigned int arrival_gen, const void *sender);

struct fx3_e5d9_listener {
	struct qmi_txn txn;
	struct sockaddr_qrtr peer;
	struct servreg_register_listener_resp resp;
	bool received;
};

static bool fx3_e5d9_same_peer(const struct sockaddr_qrtr *a,
			      const struct sockaddr_qrtr *b)
{
	return a->sq_family == b->sq_family && a->sq_node == b->sq_node &&
	       a->sq_port == b->sq_port;
}

/* The generic QMI transaction decoder checks the transaction ID but
 * discards the QRTR source. Use the response handler for the listener.
 */
static void fx3_e5d9_listener_response(struct qmi_handle *qmi,
				      struct sockaddr_qrtr *sq,
				      struct qmi_txn *txn, const void *data)
{
	struct fx3_e5d9_listener *listener =
		container_of(txn, struct fx3_e5d9_listener, txn);

	if (!fx3_e5d9_same_peer(sq, &listener->peer)) {
		pr_debug("FX3E5D9 audio_pd_peer_mismatch origin=listener-result txn=%u\n",
			txn->id);
		return;
	}
	if (listener->received)
		return;
	listener->resp = *(const struct servreg_register_listener_resp *)data;
	listener->received = true;
	txn->result = 0;
	complete(&txn->completion);
}

static void fx3_e5d9_up(struct pdr_service *pds, unsigned int gen,
			const char *origin)
{
	pr_debug("FX3E5D9 audio_pd_up path=%s state=%u gen=%u origin=%s\n",
		pds->service_path, SERVREG_SERVICE_STATE_UP, gen, origin);
	fx3_e5d9_audio_pd_up("lpass", gen, pds->service_path,
			     SERVREG_SERVICE_STATE_UP, pds, FX3_E5D9_UP_DELAY_MS != 0);
}

static int pdr_register_listener(struct pdr_handle *pdr,
				 struct pdr_service *pds,
				 bool enable)
{
	struct fx3_e5d9_listener listener = { .peer = pds->addr };
	unsigned int gen = pds->fx3_e5d9_peer_gen;
	struct servreg_register_listener_req req;
	int ret;

	ret = qmi_txn_init(&pdr->notifier_hdl, &listener.txn, NULL, NULL);
	if (ret < 0)
		return ret;

	req.enable = enable;
	strcpy(req.service_path, pds->service_path);

	pr_debug("FX3E5C9 pdr_listener_send path=%s node=%u port=%u txn=%u enable=%u msg=0x%x\n",
		pds->service_path, pds->addr.sq_node, pds->addr.sq_port,
		listener.txn.id, req.enable, SERVREG_REGISTER_LISTENER_REQ);
	ret = qmi_send_request(&pdr->notifier_hdl, &pds->addr,
			       &listener.txn, SERVREG_REGISTER_LISTENER_REQ,
			       SERVREG_REGISTER_LISTENER_REQ_LEN,
			       servreg_register_listener_req_ei,
			       &req);
	if (ret < 0) {
		pr_debug("FX3E5C9 pdr_listener_send_fail path=%s rc=%d origin=local_send\n",
			pds->service_path, ret);
		qmi_txn_cancel(&listener.txn);
		return ret;
	}

	/* Indications and server changes share the QMI receive work. */
	mutex_unlock(&pdr->list_lock);
	ret = qmi_txn_wait(&listener.txn, 5 * HZ);
	mutex_lock(&pdr->list_lock);
	if (pdr->stopping || !pds->service_connected ||
	    pds->need_notifier_register ||
	    !fx3_e5d9_same_peer(&listener.peer, &pds->addr) ||
	    gen != pds->fx3_e5d9_peer_gen)
		return -ESTALE;
	if (ret < 0) {
		pr_err("PDR: %s register listener txn wait failed: %d\n",
		       pds->service_path, ret);
		pr_debug("FX3E5C9 pdr_listener_wait path=%s txn=%u rc=%d origin=local_timeout state=DOWN(fallback)\n",
			pds->service_path, listener.txn.id, ret);
		return ret;
	}

	if (listener.resp.resp.result != QMI_RESULT_SUCCESS_V01) {
		pr_err("PDR: %s register listener failed: 0x%x\n",
		       pds->service_path, listener.resp.resp.error);
		pr_debug("FX3E5C9 pdr_listener_result path=%s result=%u error=%u state_valid=%u state=%d origin=remote\n",
			pds->service_path, listener.resp.resp.result, listener.resp.resp.error,
			listener.resp.curr_state_valid, listener.resp.curr_state);
		return -EREMOTEIO;
	}

	pr_debug("FX3E5C9 pdr_listener_result path=%s result=%u error=%u state_valid=%u state=%d origin=remote\n",
		pds->service_path, listener.resp.resp.result, listener.resp.resp.error,
		listener.resp.curr_state_valid, listener.resp.curr_state);
	pds->state = listener.resp.curr_state_valid ?
		     listener.resp.curr_state : SERVREG_SERVICE_STATE_DOWN;
	if (enable && pds->service_connected && listener.peer.sq_port &&
	    pds->state == SERVREG_SERVICE_STATE_UP &&
	    !strcmp(pds->service_path, FX3_E5D9_AUDIO_PD))
		fx3_e5d9_up(pds, gen, "listener-result");

	return 0;
}

static void pdr_retry_timeout(struct timer_list *t)
{
	struct pdr_handle *pdr = from_timer(pdr, t, retry_timer);

	pdr->retry_armed = false;
	pdr->retry_pending = true;
	queue_work(pdr->notifier_wq, &pdr->notifier_work);
	pr_debug("FX3E5C7 pdr_retry fire n=%d\n", pdr->retry_count);
}

static void pdr_notifier_work(struct work_struct *work)
{
	struct pdr_handle *pdr = container_of(work, struct pdr_handle,
					      notifier_work);
	struct pdr_service *pds;
	int ret;

	mutex_lock(&pdr->list_lock);
	if (pdr->stopping)
		goto unlock;
	if (pdr->retry_pending) {
		pdr->retry_pending = false;
		list_for_each_entry(pds, &pdr->lookups, node) {
			pr_debug("FX3E5C7 pdr_retry state path=%s state=%d instance=%u node=%u port=%u connected=%d\n",
				pds->service_path, pds->state, pds->instance,
				pds->addr.sq_node, pds->addr.sq_port,
				pds->service_connected);
			if (pds->service_connected &&
			    pds->state == SERVREG_SERVICE_STATE_DOWN)
				pds->need_notifier_register = true;
		}
		pr_debug("FX3E5C7 pdr_retry pass n=%d\n", pdr->retry_count);
	}
	list_for_each_entry(pds, &pdr->lookups, node) {
		if (pds->service_connected) {
			if (!pds->need_notifier_register)
				continue;

			pds->need_notifier_register = false;
			ret = pdr_register_listener(pdr, pds, true);
			if (pdr->stopping)
				goto unlock;
			if (ret == -ESTALE)
				continue;
			pr_debug("FX3E5BV pdr_listener path=%s node=%u port=%u state=%#x rc=%d\n",
				pds->service_path, pds->addr.sq_node,
				pds->addr.sq_port, pds->state, ret);
			if (ret < 0 && !pdr->retry_armed && pdr->retry_count < 2) {
				pdr->retry_armed = true;
				pdr->retry_count++;
				mod_timer(&pdr->retry_timer,
					  jiffies + (pdr->retry_count == 1 ? 15 : 20) * HZ);
				pr_debug("FX3E5C7 pdr_retry armed n=%d delay=%us path=%s\n",
					pdr->retry_count,
					pdr->retry_count == 1 ? 15 : 20,
					pds->service_path);
			}
			if (ret < 0)
				pds->state = SERVREG_SERVICE_STATE_DOWN;
		} else {
			if (!pds->need_notifier_remove)
				continue;

			pds->need_notifier_remove = false;
			pds->state = SERVREG_SERVICE_STATE_DOWN;
		}

		mutex_lock(&pdr->status_lock);
		pdr->status(pds->state, pds->service_path, pdr->priv);
		mutex_unlock(&pdr->status_lock);
	}
unlock:
	mutex_unlock(&pdr->list_lock);
}

static int pdr_notifier_new_server(struct qmi_handle *qmi,
				   struct qmi_service *svc)
{
	struct pdr_handle *pdr = container_of(qmi, struct pdr_handle,
					      notifier_hdl);
	struct pdr_service *pds;

	mutex_lock(&pdr->list_lock);
	if (pdr->stopping) {
		mutex_unlock(&pdr->list_lock);
		return 0;
	}
	list_for_each_entry(pds, &pdr->lookups, node) {
		pr_debug("FX3E5C9 pdr_notifier_match svc=%u inst=%u node=%u port=%u path=%s lookup_svc=%u lookup_inst=%u match=%u\n",
			svc->service, svc->instance, svc->node, svc->port,
			pds->service_path, pds->service, pds->instance,
			(pds->service == svc->service &&
			 pds->instance == svc->instance));
		if (pds->service == svc->service &&
		    pds->instance == svc->instance) {
			pds->service_connected = true;
			pds->need_notifier_register = true;
			pds->addr.sq_family = AF_QIPCRTR;
			pds->addr.sq_node = svc->node;
			pds->addr.sq_port = svc->port;
			pds->fx3_e5d9_peer_gen = fx3_e5d9_get_gen();
			if (!strcmp(pds->service_path, FX3_E5D9_AUDIO_PD))
				pr_debug("FX3E5D9 notifier_arrival path=%s gen=%u node=%u port=%u\n",
					pds->service_path, pds->fx3_e5d9_peer_gen,
					svc->node, svc->port);
			queue_work(pdr->notifier_wq, &pdr->notifier_work);
		}
	}
	mutex_unlock(&pdr->list_lock);

	return 0;
}

static void pdr_notifier_del_server(struct qmi_handle *qmi,
				    struct qmi_service *svc)
{
	struct pdr_handle *pdr = container_of(qmi, struct pdr_handle,
					      notifier_hdl);
	struct pdr_service *pds;

	mutex_lock(&pdr->list_lock);
	if (pdr->stopping) {
		mutex_unlock(&pdr->list_lock);
		return;
	}
	list_for_each_entry(pds, &pdr->lookups, node) {
		if (pds->service == svc->service &&
		    pds->instance == svc->instance &&
		    pds->addr.sq_node == svc->node && pds->addr.sq_port == svc->port) {
			if (!strcmp(pds->service_path, FX3_E5D9_AUDIO_PD))
				fx3_e5d9_audio_pd_down(pds->fx3_e5d9_peer_gen, pds);
			pds->service_connected = false;
			pds->need_notifier_remove = true;
			pds->addr.sq_node = 0;
			pds->addr.sq_port = 0;
			queue_work(pdr->notifier_wq, &pdr->notifier_work);
		}
	}
	mutex_unlock(&pdr->list_lock);
}

static const struct qmi_ops pdr_notifier_ops = {
	.new_server = pdr_notifier_new_server,
	.del_server = pdr_notifier_del_server,
};

static int pdr_send_indack_msg(struct pdr_handle *pdr, struct pdr_service *pds,
			       struct sockaddr_qrtr *peer, u16 tid)
{
	struct servreg_set_ack_resp resp;
	struct servreg_set_ack_req req;
	struct qmi_txn txn;
	int ret;

	ret = qmi_txn_init(&pdr->notifier_hdl, &txn, servreg_set_ack_resp_ei,
			   &resp);
	if (ret < 0)
		return ret;

	req.transaction_id = tid;
	strcpy(req.service_path, pds->service_path);

	ret = qmi_send_request(&pdr->notifier_hdl, peer,
			       &txn, SERVREG_SET_ACK_REQ,
			       SERVREG_SET_ACK_REQ_LEN,
			       servreg_set_ack_req_ei,
			       &req);

	/* Skip waiting for response */
	qmi_txn_cancel(&txn);
	return ret;
}

static void ind_notif_timeout_handler(struct timer_list *t)
{
	struct pdr_list_node *ind = from_timer(ind, t, timer);
	struct pdr_service *pds = ind->pds;

	if (IS_ENABLED(CONFIG_QCOM_PANIC_ON_PDR_NOTIF_TIMEOUT) &&
	    system_state != SYSTEM_RESTART &&
	    system_state != SYSTEM_POWER_OFF &&
	    system_state != SYSTEM_HALT &&
	    !qcom_device_shutdown_in_progress)
		panic(ind_notif_timeout_msg, pds->service_path, pds->state, ind->transaction_id);
	else
		WARN(1, ind_notif_timeout_msg, pds->service_path, pds->state, ind->transaction_id);
}

static void pdr_indack_work(struct work_struct *work)
{
	struct pdr_handle *pdr = container_of(work, struct pdr_handle,
					      indack_work);
	struct pdr_list_node *ind;
	struct pdr_service *pds;
	unsigned long timeout;

	for (;;) {
		mutex_lock(&pdr->list_lock);
		ind = list_first_entry_or_null(&pdr->indack_list, struct pdr_list_node, node);
		if (!ind) {
			mutex_unlock(&pdr->list_lock);
			break;
		}
		list_del(&ind->node);
		pds = ind->pds;
		if (!strcmp(pds->service_path, FX3_E5D9_AUDIO_PD)) {
			if (!pds->service_connected ||
			    !fx3_e5d9_same_peer(&ind->peer, &pds->addr) ||
			    ind->arrival_gen != pds->fx3_e5d9_peer_gen ||
			    ind->arrival_gen != fx3_e5d9_get_gen()) {
				pr_debug("FX3E5D9 audio_pd_up_dropped origin=indication tid=%u reason=stale\n",
					ind->transaction_id);
				mutex_unlock(&pdr->list_lock);
				kfree(ind);
				continue;
			}
			if (ind->curr_state == SERVREG_SERVICE_STATE_UP)
				fx3_e5d9_up(pds, ind->arrival_gen, "indication");
			else if (ind->curr_state == SERVREG_SERVICE_STATE_DOWN &&
				 fx3_e5d9_audio_pd_down(ind->arrival_gen, pds))
				pds->fx3_e5d9_peer_gen = ind->arrival_gen + 1;
		}
		mutex_unlock(&pdr->list_lock);

		mutex_lock(&pdr->status_lock);
		pds->state = ind->curr_state;
		timeout = jiffies + msecs_to_jiffies(PDR_IND_NOTIF_TIMEOUT);
		mod_timer(&ind->timer, timeout);
		pdr->status(pds->state, pds->service_path, pdr->priv);
		del_timer_sync(&ind->timer);
		mutex_unlock(&pdr->status_lock);

		/* Ack the indication after clients release the PD resources */
		pdr_send_indack_msg(pdr, pds, &ind->peer, ind->transaction_id);

		pr_info("PDR: Indication ack sent to %s, state: 0x%x, trans-id: %d\n",
			pds->service_path, pds->state, ind->transaction_id);

		kfree(ind);
	}
}

static void pdr_indication_cb(struct qmi_handle *qmi,
			      struct sockaddr_qrtr *sq,
			      struct qmi_txn *txn, const void *data)
{
	struct pdr_handle *pdr = container_of(qmi, struct pdr_handle,
					      notifier_hdl);
	const struct servreg_state_updated_ind *ind_msg = data;
	struct pdr_list_node *ind;
	struct pdr_service *pds;
	unsigned int gen = fx3_e5d9_get_gen();
	bool found = false;

	if (!ind_msg || !ind_msg->service_path[0] ||
	    strlen(ind_msg->service_path) > SERVREG_NAME_LENGTH)
		return;

	ind = kzalloc(sizeof(*ind), GFP_KERNEL);
	if (!ind)
		return;

	mutex_lock(&pdr->list_lock);
	if (pdr->stopping)
		goto drop;
	list_for_each_entry(pds, &pdr->lookups, node) {
		if (strcmp(pds->service_path, ind_msg->service_path))
			continue;

		found = true;
		break;
	}
	if (!found)
		goto drop;
	if (!strcmp(pds->service_path, FX3_E5D9_AUDIO_PD) &&
	    (!pds->service_connected || !pds->addr.sq_port ||
	     !fx3_e5d9_same_peer(sq, &pds->addr))) {
		pr_debug("FX3E5D9 audio_pd_peer_mismatch origin=indication tid=%u\n",
			ind_msg->transaction_id);
		goto drop;
	}

	pr_info("PDR: Indication received from %s, state: 0x%x, trans-id: %d\n",
		ind_msg->service_path, ind_msg->curr_state,
		ind_msg->transaction_id);
	pr_debug("FX3E5C9 pdr_indication path=%s state=%#x tid=%u origin=remote_indication\n",
		ind_msg->service_path, ind_msg->curr_state,
		ind_msg->transaction_id);

	ind->peer = pds->addr;
	ind->arrival_gen = gen;
	ind->transaction_id = ind_msg->transaction_id;
	ind->curr_state = ind_msg->curr_state;
	ind->pds = pds;

	timer_setup(&ind->timer, ind_notif_timeout_handler, 0);
	list_add_tail(&ind->node, &pdr->indack_list);
	queue_work(pdr->indack_wq, &pdr->indack_work);
	mutex_unlock(&pdr->list_lock);
	return;

drop:
	mutex_unlock(&pdr->list_lock);
	kfree(ind);
}

static const struct qmi_msg_handler qmi_indication_handler[] = {
	{
		.type = QMI_INDICATION,
		.msg_id = SERVREG_STATE_UPDATED_IND_ID,
		.ei = servreg_state_updated_ind_ei,
		.decoded_size = sizeof(struct servreg_state_updated_ind),
		.fn = pdr_indication_cb,
	},
	{
		.type = QMI_RESPONSE,
		.msg_id = SERVREG_REGISTER_LISTENER_REQ,
		.ei = servreg_register_listener_resp_ei,
		.decoded_size = sizeof(struct servreg_register_listener_resp),
		.fn = fx3_e5d9_listener_response,
	},
	{}
};

static int pdr_get_domain_list(struct servreg_get_domain_list_req *req,
			       struct servreg_get_domain_list_resp *resp,
			       struct pdr_handle *pdr)
{
	struct qmi_txn txn;
	int ret;

	ret = qmi_txn_init(&pdr->locator_hdl, &txn,
			   servreg_get_domain_list_resp_ei, resp);
	if (ret < 0)
		return ret;

	mutex_lock(&pdr->lock);
	ret = qmi_send_request(&pdr->locator_hdl,
			       &pdr->locator_addr,
			       &txn, SERVREG_GET_DOMAIN_LIST_REQ,
			       SERVREG_GET_DOMAIN_LIST_REQ_MAX_LEN,
			       servreg_get_domain_list_req_ei,
			       req);
	mutex_unlock(&pdr->lock);
	if (ret < 0) {
		qmi_txn_cancel(&txn);
		return ret;
	}

	ret = qmi_txn_wait(&txn, 5 * HZ);
	if (ret < 0) {
		pr_err("PDR: %s get domain list txn wait failed: %d\n",
		       req->service_name, ret);
		return ret;
	}

	if (resp->resp.result != QMI_RESULT_SUCCESS_V01) {
		pr_err("PDR: %s get domain list failed: 0x%x\n",
		       req->service_name, resp->resp.error);
		return -EREMOTEIO;
	}

	return 0;
}

static int pdr_locate_service(struct pdr_handle *pdr, struct pdr_service *pds)
{
	struct servreg_get_domain_list_resp *resp;
	struct servreg_get_domain_list_req req;
	struct servreg_location_entry *entry;
	int domains_read = 0;
	int ret, i;

	resp = kzalloc(sizeof(*resp), GFP_KERNEL);
	if (!resp)
		return -ENOMEM;

	/* Prepare req message */
	strcpy(req.service_name, pds->service_name);
	req.domain_offset_valid = true;
	req.domain_offset = 0;

	do {
		req.domain_offset = domains_read;
		ret = pdr_get_domain_list(&req, resp, pdr);
		if (ret < 0)
			goto out;

		for (i = 0; i < resp->domain_list_len; i++) {
			entry = &resp->domain_list[i];

			if (strnlen(entry->name, sizeof(entry->name)) == sizeof(entry->name))
				continue;

			if (!strcmp(entry->name, pds->service_path)) {
				pds->service_data_valid = entry->service_data_valid;
				pds->service_data = entry->service_data;
				pds->instance = entry->instance;
				/*
				 * Since, pdr client can also be interested in knowing
				 * the status of service instead of PD status itself,
				 * let's honour that and convert the relative service
				 * path to its absolute service path by concatenating
				 * it with service name.
				 */
				if (pds->need_service_lookup)
					scnprintf(pds->service_path, sizeof(pds->service_path),
					  "%s/%s", pds->service_path, pds->service_name);
				goto out;
			}
		}

		/* Update ret to indicate that the service is not yet found */
		ret = -ENXIO;

		/* Always read total_domains from the response msg */
		if (resp->domain_list_len > resp->total_domains)
			resp->domain_list_len = resp->total_domains;

		domains_read += resp->domain_list_len;
	} while (domains_read < resp->total_domains);
out:
	kfree(resp);
	return ret;
}

static void pdr_notify_lookup_failure(struct pdr_handle *pdr,
				      struct pdr_service *pds,
				      int err)
{
	pr_err("PDR: service lookup for %s:%s failed: %d\n",
		pds->service_path, pds->service_name, err);

	if (err == -ENXIO)
		return;

	list_del(&pds->node);
	pds->state = SERVREG_LOCATOR_ERR;
	mutex_lock(&pdr->status_lock);
	pdr->status(pds->state, pds->service_path, pdr->priv);
	mutex_unlock(&pdr->status_lock);
	kfree(pds);
}

static void pdr_locator_work(struct work_struct *work)
{
	struct pdr_handle *pdr = container_of(work, struct pdr_handle,
					      locator_work);
	struct pdr_service *pds, *tmp;
	int ret = 0;

	/* Bail out early if the SERVREG LOCATOR QMI service is not up */
	mutex_lock(&pdr->lock);
	if (!pdr->locator_init_complete) {
		mutex_unlock(&pdr->lock);
		pr_debug("PDR: SERVICE LOCATOR service not available\n");
		return;
	}
	mutex_unlock(&pdr->lock);

	mutex_lock(&pdr->list_lock);
	list_for_each_entry_safe(pds, tmp, &pdr->lookups, node) {
		if (!pds->need_locator_lookup)
			continue;

		ret = pdr_locate_service(pdr, pds);
		pr_debug("FX3E5BV pdr_locate service=%s path=%s instance=%u rc=%d\n",
			pds->service_name, pds->service_path, pds->instance, ret);
		if (ret < 0) {
			pdr_notify_lookup_failure(pdr, pds, ret);
			continue;
		}

		ret = qmi_add_lookup(&pdr->notifier_hdl, pds->service, 1,
				     pds->instance);
		pr_debug("FX3E5BV pdr_notifier_lookup path=%s service=%u instance=%u rc=%d\n",
			pds->service_path, pds->service, pds->instance, ret);
		if (ret < 0) {
			pdr_notify_lookup_failure(pdr, pds, ret);
			continue;
		}

		pds->need_locator_lookup = false;
	}
	mutex_unlock(&pdr->list_lock);
}

static struct pdr_service *pdr_lookup_common(struct pdr_handle *pdr,
				   const char *service_name,
				   const char *service_path)
{
	struct pdr_service *pds, *tmp;
	int ret;

	if (IS_ERR_OR_NULL(pdr))
		return ERR_PTR(-EINVAL);

	if (!service_name || strlen(service_name) > SERVREG_NAME_LENGTH ||
	    !service_path || strlen(service_path) > SERVREG_NAME_LENGTH)
		return ERR_PTR(-EINVAL);

	pds = kzalloc(sizeof(*pds), GFP_KERNEL);
	if (!pds)
		return ERR_PTR(-ENOMEM);

	pds->service = SERVREG_NOTIFIER_SERVICE;
	strcpy(pds->service_name, service_name);
	strcpy(pds->service_path, service_path);
	pds->need_locator_lookup = true;
	pds->need_service_lookup = false;

	mutex_lock(&pdr->list_lock);
	list_for_each_entry(tmp, &pdr->lookups, node) {
		if (strcmp(tmp->service_path, service_path))
			continue;

		mutex_unlock(&pdr->list_lock);
		ret = -EALREADY;
		goto err;
	}

	list_add(&pds->node, &pdr->lookups);
	mutex_unlock(&pdr->list_lock);

	return pds;
err:
	kfree(pds);
	return ERR_PTR(ret);
}

/**
 * pdr_add_lookup() - register a tracking request for a PD
 * @pdr:		PDR client handle
 * @service_name:	service name of the tracking request
 * @service_path:	service path of the tracking request
 *
 * Registering a pdr lookup allows for tracking the life cycle of the PD.
 *
 * Return: pdr_service object on success, ERR_PTR on failure. -EALREADY is
 * returned if a lookup is already in progress for the given service path.
 */
struct pdr_service *pdr_add_lookup(struct pdr_handle *pdr,
				   const char *service_name,
				   const char *service_path)
{
	struct pdr_service *pds;

	pds = pdr_lookup_common(pdr, service_name, service_path);
	if (!IS_ERR_OR_NULL(pds))
		schedule_work(&pdr->locator_work);

	return pds;
}
EXPORT_SYMBOL(pdr_add_lookup);

/**
 * pdr_add_service_lookup() - register a tracking request for a service running
 *                            under pd.
 * @pdr:		PDR client handle
 * @service_name:	service name of the tracking request
 * @service_path:	service path of the tracking request
 *
 * Registering a pdr lookup for service allows for tracking the life cycle
 * service running under PD.
 *
 * Return: pdr_service object on success, ERR_PTR on failure. -EALREADY is
 * returned if a lookup is already in progress for the given service path.
 */
struct pdr_service *pdr_add_service_lookup(struct pdr_handle *pdr,
				   const char *service_name,
				   const char *service_path)
{
	struct pdr_service *pds;

	pds = pdr_lookup_common(pdr, service_name, service_path);
	if (!IS_ERR_OR_NULL(pds)) {
		pds->need_service_lookup = true;
		schedule_work(&pdr->locator_work);
	}

	return pds;
}
EXPORT_SYMBOL_GPL(pdr_add_service_lookup);

/**
 * pdr_restart_pd() - restart PD
 * @pdr:	PDR client handle
 * @pds:	PD service handle
 *
 * Restarts the PD tracked by the PDR client handle for a given service path.
 *
 * Return: 0 on success, negative errno on failure.
 */
int pdr_restart_pd(struct pdr_handle *pdr, struct pdr_service *pds)
{
	struct servreg_restart_pd_resp resp;
	struct servreg_restart_pd_req req = { 0 };
	struct sockaddr_qrtr addr;
	struct pdr_service *tmp;
	struct qmi_txn txn;
	int ret;

	if (IS_ERR_OR_NULL(pdr) || IS_ERR_OR_NULL(pds))
		return -EINVAL;

	/*
	 * Client does not do service restart instead it does
	 * PD restart request.
	 */
	if (pds->need_service_lookup)
		return -EINVAL;

	mutex_lock(&pdr->list_lock);
	list_for_each_entry(tmp, &pdr->lookups, node) {
		if (tmp != pds)
			continue;

		if (!pds->service_connected)
			break;

		/* Prepare req message */
		strcpy(req.service_path, pds->service_path);
		addr = pds->addr;
		break;
	}
	mutex_unlock(&pdr->list_lock);

	if (!req.service_path[0])
		return -EINVAL;

	ret = qmi_txn_init(&pdr->notifier_hdl, &txn,
			   servreg_restart_pd_resp_ei,
			   &resp);
	if (ret < 0)
		return ret;

	ret = qmi_send_request(&pdr->notifier_hdl, &addr,
			       &txn, SERVREG_RESTART_PD_REQ,
			       SERVREG_RESTART_PD_REQ_MAX_LEN,
			       servreg_restart_pd_req_ei, &req);
	if (ret < 0) {
		qmi_txn_cancel(&txn);
		return ret;
	}

	ret = qmi_txn_wait(&txn, 5 * HZ);
	if (ret < 0) {
		pr_err("PDR: %s PD restart txn wait failed: %d\n",
		       req.service_path, ret);
		return ret;
	}

	/* Check response if PDR is disabled */
	if (resp.resp.result == QMI_RESULT_FAILURE_V01 &&
	    resp.resp.error == QMI_ERR_DISABLED_V01) {
		pr_err("PDR: %s PD restart is disabled: 0x%x\n",
		       req.service_path, resp.resp.error);
		return -EOPNOTSUPP;
	}

	/* Check the response for other error case*/
	if (resp.resp.result != QMI_RESULT_SUCCESS_V01) {
		pr_err("PDR: %s request for PD restart failed: 0x%x\n",
		       req.service_path, resp.resp.error);
		return -EREMOTEIO;
	}

	return 0;
}
EXPORT_SYMBOL(pdr_restart_pd);

/**
 * pdr_handle_alloc() - initialize the PDR client handle
 * @status:	function to be called on PD state change
 * @priv:	handle for client's use
 *
 * Initializes the PDR client handle to allow for tracking/restart of PDs.
 *
 * Return: pdr_handle object on success, ERR_PTR on failure.
 */
struct pdr_handle *pdr_handle_alloc(void (*status)(int state,
						   char *service_path,
						   void *priv), void *priv)
{
	struct pdr_handle *pdr;
	int ret;

	if (!status)
		return ERR_PTR(-EINVAL);

	pdr = kzalloc(sizeof(*pdr), GFP_KERNEL);
	if (!pdr)
		return ERR_PTR(-ENOMEM);

	pdr->status = status;
	pdr->priv = priv;

	mutex_init(&pdr->status_lock);
	mutex_init(&pdr->list_lock);
	mutex_init(&pdr->lock);

	INIT_LIST_HEAD(&pdr->lookups);
	INIT_LIST_HEAD(&pdr->indack_list);

	INIT_WORK(&pdr->locator_work, pdr_locator_work);
	INIT_WORK(&pdr->notifier_work, pdr_notifier_work);
	INIT_WORK(&pdr->indack_work, pdr_indack_work);

	timer_setup(&pdr->retry_timer, pdr_retry_timeout, 0);
	pdr->retry_count = 0;
	pdr->retry_armed = false;
	pdr->retry_pending = false;

	pdr->notifier_wq = create_singlethread_workqueue("pdr_notifier_wq");
	if (!pdr->notifier_wq) {
		ret = -ENOMEM;
		goto free_pdr_handle;
	}

	pdr->indack_wq = alloc_ordered_workqueue("pdr_indack_wq", WQ_HIGHPRI);
	if (!pdr->indack_wq) {
		ret = -ENOMEM;
		goto destroy_notifier;
	}

	ret = qmi_handle_init(&pdr->locator_hdl,
			      SERVREG_GET_DOMAIN_LIST_RESP_MAX_LEN,
			      &pdr_locator_ops, NULL);
	if (ret < 0)
		goto destroy_indack;

	ret = qmi_add_lookup(&pdr->locator_hdl, SERVREG_LOCATOR_SERVICE, 1, 1);
	if (ret < 0)
		goto release_qmi_handle;

	ret = qmi_handle_init(&pdr->notifier_hdl,
			      SERVREG_STATE_UPDATED_IND_MAX_LEN,
			      &pdr_notifier_ops,
			      qmi_indication_handler);
	if (ret < 0)
		goto release_qmi_handle;

	return pdr;

release_qmi_handle:
	qmi_handle_release(&pdr->locator_hdl);
destroy_indack:
	destroy_workqueue(pdr->indack_wq);
destroy_notifier:
	destroy_workqueue(pdr->notifier_wq);
free_pdr_handle:
	kfree(pdr);

	return ERR_PTR(ret);
}
EXPORT_SYMBOL(pdr_handle_alloc);

/**
 * pdr_handle_release() - release the PDR client handle
 * @pdr:	PDR client handle
 *
 * Cleans up pending tracking requests and releases the underlying qmi handles.
 */
void pdr_handle_release(struct pdr_handle *pdr)
{
	struct pdr_service *pds, *tmp;
	struct pdr_list_node *ind, *next;

	if (IS_ERR_OR_NULL(pdr))
		return;

	mutex_lock(&pdr->list_lock);
	mutex_lock(&pdr->lock);
	pdr->stopping = true;
	mutex_unlock(&pdr->lock);
	mutex_unlock(&pdr->list_lock);

	del_timer_sync(&pdr->retry_timer);
	cancel_work_sync(&pdr->locator_work);
	cancel_work_sync(&pdr->notifier_work);
	cancel_work_sync(&pdr->indack_work);
	qmi_handle_release(&pdr->locator_hdl);
	qmi_handle_release(&pdr->notifier_hdl);
	destroy_workqueue(pdr->notifier_wq);
	destroy_workqueue(pdr->indack_wq);

	list_for_each_entry_safe(ind, next, &pdr->indack_list, node) {
		list_del(&ind->node);
		kfree(ind);
	}
	list_for_each_entry_safe(pds, tmp, &pdr->lookups, node) {
		if (pds->service_connected && !strcmp(pds->service_path, FX3_E5D9_AUDIO_PD))
			fx3_e5d9_audio_pd_down(pds->fx3_e5d9_peer_gen, pds);
		list_del(&pds->node);
		kfree(pds);
	}

	kfree(pdr);
}
EXPORT_SYMBOL(pdr_handle_release);

MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("Qualcomm Protection Domain Restart helpers");
