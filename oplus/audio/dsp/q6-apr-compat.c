// SPDX-License-Identifier: GPL-2.0-only
/*
 * Adapt the donor's client handle/callback convention to the 5.15 APR bus.
 * Packet transport and APR service discovery remain owned by qcom_apr. This
 * file binds the service devices and multiplexes their callbacks by local port.
 */
#define Q6_APR_COMPAT_IMPLEMENTATION
#include <linux/device.h>
#include <linux/delay.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/workqueue.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/kref.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mod_devicetable.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <ipc/apr.h>
#include <ipc/apr_tal.h>
#include <dsp/q6-apr-compat.h>

extern bool q6core_is_adsp_ready(void);

/*
 * Canonical APR bus binding lives in q6-apr-bus.c, the ONLY TU that
 * includes <linux/soc/qcom/apr.h>. This TU keeps the legacy <ipc/apr.h>
 * client ABI and never includes the canonical header (the two define
 * colliding struct apr_hdr / APR_* macros). The bus TU forwards decoded
 * primitive fields to the non-indirect helpers below; all cross-DSO
 * indirect callbacks carry canonical types in the bus TU so their CFI
 * IDs match qcom_apr.ko.
 */
extern int q6_apr_bus_init(void);
extern void q6_apr_bus_exit(void);
extern int q6_apr_bus_send_pkt(struct device *dev, void *pkt);

struct q6_apr_handle {
	struct apr_svc svc;
	struct device *adev_dev;
	struct list_head node;
	struct kref ref;
	int port_key;
	bool port_specific;
	bool need_reset;
};

static DEFINE_MUTEX(q6_apr_lock);
static LIST_HEAD(q6_apr_handles);
static struct device *q6_apr_devices[APR_SVC_MAX];
static atomic_t q6_modem_state = ATOMIC_INIT(APR_SUBSYS_DOWN);

static void q6_apr_handle_release(struct kref *ref)
{
	struct q6_apr_handle *h = container_of(ref, struct q6_apr_handle, ref);

	if (h->adev_dev)
		put_device(h->adev_dev);
	kfree(h);
}

static int q6_apr_service_id(const char *name)
{
	static const struct {
		const char *name;
		int id;
	} services[] = {
		{ "CORE", APR_SVC_ADSP_CORE }, { "AFE", APR_SVC_AFE },
		{ "ADM", APR_SVC_ADM }, { "ASM", APR_SVC_ASM },
		{ "MVM", APR_SVC_ADSP_MVM }, { "CVS", APR_SVC_ADSP_CVS },
		{ "CVP", APR_SVC_ADSP_CVP }, { "USM", APR_SVC_USM },
		{ "LSM", APR_SVC_LSM },
	};
	int i;

	for (i = 0; i < ARRAY_SIZE(services); i++)
		if (!strcmp(name, services[i].name))
			return services[i].id;
	return -EINVAL;
}

static int q6_apr_port_key(uint32_t port)
{
	if (port == 0x0FFFFFFFF)
		return -1;
	return ((port >> 8) * 8) + (port & 0xff);
}

static void q6_apr_dispatch(struct device *adev_dev,
			    u16 hdr_field, u16 dest_svc, u16 src_port,
			    u16 dest_port, u32 token, u32 opcode,
			    void *payload, int payload_size, bool reset)
{
	struct q6_apr_handle *h, *snapshot[APR_MAX_PORTS];
	struct apr_client_data data = { 0 };
	int port_key = -1, n = 0, i;
	bool has_port_match = false;

	if (!reset) {
		port_key = q6_apr_port_key(dest_port);
		data.payload_size = payload_size;
		data.hdr_len = (hdr_field & 0x00f0) >> 2;
		data.msg_type = (hdr_field >> 8) & 0x3;
		data.src = APR_DEST_QDSP6;
		data.dest_svc = dest_svc;
		data.src_port = src_port;
		data.dest_port = dest_port;
		data.token = token;
		data.opcode = opcode;
		data.payload = payload;
	}

	mutex_lock(&q6_apr_lock);
	if (!reset && port_key >= 0) {
		/*
		 * Match stock 4.19 ipc/apr.c dispatch precedence: when an exact
		 * destination-port stream handle is registered on this service
		 * device, deliver only to matching port-specific handle(s) and
		 * skip the common 0x0FFFFFFFF service callback (eliminating
		 * duplicate q6asm_srvc_callback session-0 warnings).
		 * Port-0 MAP/control replies and SSR reset broadcasts stay intact.
		 */
		list_for_each_entry(h, &q6_apr_handles, node) {
			if (h->adev_dev != adev_dev || h->need_reset)
				continue;
			if (h->port_specific && port_key == h->port_key) {
				has_port_match = true;
				break;
			}
		}
	}
	list_for_each_entry(h, &q6_apr_handles, node) {
		if (h->adev_dev != adev_dev || h->need_reset)
			continue;
		if (!reset) {
			if (h->port_specific) {
				if (port_key != h->port_key)
					continue;
			} else if (has_port_match) {
				continue;
			}
		}
		if (n == ARRAY_SIZE(snapshot))
			break;
		if (reset)
			h->need_reset = true;
		kref_get(&h->ref);
		snapshot[n++] = h;
	}
	mutex_unlock(&q6_apr_lock);

	for (i = 0; i < n; i++) {
		apr_fn fn = snapshot[i]->port_specific ?
			snapshot[i]->svc.port_fn[snapshot[i]->port_key] :
			snapshot[i]->svc.fn;
		void *priv = snapshot[i]->port_specific ?
			snapshot[i]->svc.port_priv[snapshot[i]->port_key] :
			snapshot[i]->svc.priv;

		if (reset) {
			data.reset_event = (uint16_t)RESET_EVENTS;
			data.reset_proc = APR_DOMAIN_ADSP;
			/* Legacy clients key their SSR path off opcode. */
			data.opcode = RESET_EVENTS;
		}
		if (fn)
			fn(&data, priv);
		kref_put(&snapshot[i]->ref, q6_apr_handle_release);
	}
}

/*
 * Non-indirect helpers called from q6-apr-bus.c with decoded primitive
 * fields. They are direct intra-module calls (no CFI check) and preserve
 * the exact legacy behavior of the former shadow-typed probe/remove/
 * callback, including locking and logging.
 */
int q6_apr_compat_handle_probe(struct device *dev, u16 svc_id, u16 domain_id)
{
	if (svc_id >= APR_SVC_MAX) {
		dev_info(dev, "FX3E5D9 child_bind svc_id=%u domain_id=%u rc=%d\n",
			 svc_id, domain_id, -EINVAL);
		return -EINVAL;
	}
	dev_info(dev, "q6_apr_probe svc_id=%u domain_id=%u\n",
		 svc_id, domain_id);
	mutex_lock(&q6_apr_lock);
	q6_apr_devices[svc_id] = dev;
	mutex_unlock(&q6_apr_lock);
	dev_info(dev, "FX3E5D9 child_bind svc_id=%u domain_id=%u rc=0\n",
		 svc_id, domain_id);
	return 0;
}

int q6_apr_compat_handle_remove(struct device *dev, u16 svc_id)
{
	struct q6_apr_handle *h;

	q6_apr_dispatch(dev, 0, 0, 0, 0, 0, 0, NULL, 0, true);
	mutex_lock(&q6_apr_lock);
	if (svc_id < APR_SVC_MAX && q6_apr_devices[svc_id] == dev)
		q6_apr_devices[svc_id] = NULL;
	list_for_each_entry(h, &q6_apr_handles, node) {
		if (h->adev_dev == dev) {
			h->adev_dev = NULL;
			put_device(dev);
		}
	}
	mutex_unlock(&q6_apr_lock);
	return 0;
}

void q6_apr_compat_handle_callback(struct device *dev, u16 hdr_field,
				   u16 dest_svc, u16 src_port, u16 dest_port,
				   u32 token, u32 opcode, void *payload,
				   int payload_size)
{
	q6_apr_dispatch(dev, hdr_field, dest_svc, src_port, dest_port,
			token, opcode, payload, payload_size, false);
}

struct apr_svc *q6_apr_register(char *dest, char *svc_name, apr_fn svc_fn,
				uint32_t src_port, void *priv)
{
	struct q6_apr_handle *h;
	struct device *adev_dev;
	int id, key;

	if (!dest || strcmp(dest, "ADSP") || !svc_name || !svc_fn)
		return NULL;
	id = q6_apr_service_id(svc_name);
	if (id < 0)
		return NULL;
	key = q6_apr_port_key(src_port);
	if (key >= APR_MAX_PORTS)
		return NULL;

	mutex_lock(&q6_apr_lock);
	adev_dev = q6_apr_devices[id];
	if (!adev_dev) {
		mutex_unlock(&q6_apr_lock);
		return NULL;
	}
	h = kzalloc(sizeof(*h), GFP_KERNEL);
	if (!h) {
		mutex_unlock(&q6_apr_lock);
		return NULL;
	}
	get_device(adev_dev);
	h->adev_dev = adev_dev;
	h->svc.id = id;
	h->svc.dest_id = APR_DEST_QDSP6;
	h->svc.dest_domain = APR_DOMAIN_ADSP;
	h->port_specific = key >= 0;
	h->port_key = key;
	if (key >= 0) {
		h->svc.port_cnt = 1;
		h->svc.svc_cnt = 1;
		h->svc.port_fn[key] = svc_fn;
		h->svc.port_priv[key] = priv;
	} else {
		h->svc.fn = svc_fn;
		h->svc.priv = priv;
		h->svc.svc_cnt = 1;
	}
	INIT_LIST_HEAD(&h->node);
	kref_init(&h->ref);
	list_add_tail(&h->node, &q6_apr_handles);
	mutex_unlock(&q6_apr_lock);
	return &h->svc;
}
EXPORT_SYMBOL_GPL(q6_apr_register);

int q6_apr_deregister(void *handle)
{
	struct q6_apr_handle *h;
	struct apr_svc *svc = handle;

	if (!svc)
		return -EINVAL;
	h = container_of(svc, struct q6_apr_handle, svc);
	mutex_lock(&q6_apr_lock);
	list_del_init(&h->node);
	mutex_unlock(&q6_apr_lock);
	kref_put(&h->ref, q6_apr_handle_release);
	return 0;
}
EXPORT_SYMBOL_GPL(q6_apr_deregister);

void q6_apr_reset(void *handle)
{
	q6_apr_deregister(handle);
}
EXPORT_SYMBOL_GPL(q6_apr_reset);

int q6_apr_send_pkt(void *handle, uint32_t *buf)
{
	struct q6_apr_handle *h;
	struct apr_svc *svc = handle;
	int ret;

	if (!svc || !buf)
		return -EINVAL;
	h = container_of(svc, struct q6_apr_handle, svc);
	mutex_lock(&q6_apr_lock);
	if (!h->adev_dev || h->need_reset) {
		mutex_unlock(&q6_apr_lock);
		return -ENETRESET;
	}
	ret = q6_apr_bus_send_pkt(h->adev_dev, buf);
	mutex_unlock(&q6_apr_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(q6_apr_send_pkt);

enum apr_subsys_state q6_apr_get_q6_state(void)
{
	return q6core_is_adsp_ready() ? APR_SUBSYS_UP : APR_SUBSYS_DOWN;
}
EXPORT_SYMBOL_GPL(q6_apr_get_q6_state);

enum apr_subsys_state q6_apr_get_modem_state(void)
{
	return atomic_read(&q6_modem_state);
}
EXPORT_SYMBOL_GPL(q6_apr_get_modem_state);

void q6_apr_set_modem_state(enum apr_subsys_state state)
{
	atomic_set(&q6_modem_state, state);
}
EXPORT_SYMBOL_GPL(q6_apr_set_modem_state);

enum apr_subsys_state q6_apr_get_subsys_state(void)
{
	return q6_apr_get_q6_state();
}
EXPORT_SYMBOL_GPL(q6_apr_get_subsys_state);

/*
 * Native 5.15 qcom_apr does not expose the 4.19 transport thread RT vote.
 * Keep the client contract as a validated no-op; packet transport remains
 * bound to the native APR service device. This preserves low-latency PCM
 * control flow but cannot reproduce the legacy scheduler prioritization.
 */
int q6_apr_start_rx_rt(void *handle)
{
	return handle ? 0 : -EINVAL;
}
EXPORT_SYMBOL_GPL(q6_apr_start_rx_rt);

int q6_apr_end_rx_rt(void *handle)
{
	return handle ? 0 : -EINVAL;
}
EXPORT_SYMBOL_GPL(q6_apr_end_rx_rt);

struct q6_audio_apr_populator {
	struct platform_device *pdev;
	struct delayed_work work;
	bool populated;
};

static void q6_audio_apr_populate_work(struct work_struct *work)
{
	struct q6_audio_apr_populator *pop = container_of(to_delayed_work(work),
			struct q6_audio_apr_populator, work);
	bool adsp_up;
	int rc;

	if (pop->populated)
		return;
	adsp_up = q6core_is_adsp_ready();
	if (!adsp_up) {
		schedule_delayed_work(&pop->work, msecs_to_jiffies(500));
		return;
	}
	dev_info(&pop->pdev->dev,
		 "FX3E5D9 populate_enter adsp_up=%u\n", adsp_up ? 1 : 0);
	pr_info("FX3E5D9 populate_of_entry node=%pOF\n", pop->pdev->dev.of_node);
	rc = of_platform_populate(pop->pdev->dev.of_node, NULL, NULL, &pop->pdev->dev);
	/* Record the real populate result immediately; the readiness query
	 * below can itself stall and must not delay/lose this line. */
	dev_info(&pop->pdev->dev,
		 "FX3E5D9 populate_return rc=%d\n", rc);
	adsp_up = q6core_is_adsp_ready();
	dev_info(&pop->pdev->dev,
		 "FX3E5D9 populate_adsp_up adsp_up=%u populated=%u\n",
		 adsp_up ? 1 : 0, rc ? 0 : 1);
	if (!rc)
		pop->populated = true;
}

static int q6_audio_apr_probe(struct platform_device *pdev)
{
	struct q6_audio_apr_populator *pop;

	pop = devm_kzalloc(&pdev->dev, sizeof(*pop), GFP_KERNEL);
	if (!pop)
		return -ENOMEM;
	pop->pdev = pdev;
	INIT_DELAYED_WORK(&pop->work, q6_audio_apr_populate_work);
	platform_set_drvdata(pdev, pop);
	dev_info(&pdev->dev,
		 "FX3_NATIVE_AUDIO qcom,msm-audio-apr populator probe; native async wait for ADSP\n");
	schedule_delayed_work(&pop->work, 0);
	return 0;
}

static int q6_audio_apr_remove(struct platform_device *pdev)
{
	struct q6_audio_apr_populator *pop = platform_get_drvdata(pdev);

	cancel_delayed_work_sync(&pop->work);
	if (pop->populated)
		of_platform_depopulate(&pdev->dev);
	return 0;
}

static const struct of_device_id q6_audio_apr_match[] = {
	{ .compatible = "qcom,msm-audio-apr" },
	{}
};

static struct platform_driver q6_audio_apr_driver = {
	.probe = q6_audio_apr_probe,
	.remove = q6_audio_apr_remove,
	.driver = {
		.name = "q6-audio-apr-populator",
		.of_match_table = q6_audio_apr_match,
	},
};

int q6_apr_compat_init(void)
{
	int rc;

	rc = platform_driver_register(&q6_audio_apr_driver);
	if (rc)
		return rc;
	rc = q6_apr_bus_init();
	if (rc)
		platform_driver_unregister(&q6_audio_apr_driver);
	return rc;
}

void q6_apr_compat_exit(void)
{
	q6_apr_bus_exit();
	platform_driver_unregister(&q6_audio_apr_driver);
}
