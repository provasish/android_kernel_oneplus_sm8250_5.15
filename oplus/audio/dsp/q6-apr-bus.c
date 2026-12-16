// SPDX-License-Identifier: GPL-2.0-only
/*
 * Canonical 5.15 APR bus binding for the q6_dlkm audio cohort.
 *
 * This is the ONLY translation unit in q6_dlkm.ko that includes
 * <linux/soc/qcom/apr.h>. It owns the cross-DSO apr_driver: probe/remove
 * have type int (*)(struct apr_device *), callback has type
 * int (*)(struct apr_device *, struct apr_resp_pkt *), so Clang CFI
 * assigns the caller-expected type IDs (0xa6ff7d7aa39faa30 for
 * probe/remove, 0xd0150f4c9621c42a for callback) and the indirect calls
 * from qcom_apr.ko (apr_device_probe / apr_device_remove /
 * apr_do_rx_callback) pass __cfi_check.
 *
 * It never includes <ipc/apr.h> (struct apr_hdr / APR_* collision).
 * All legacy client state lives in q6-apr-compat.c; this TU forwards
 * decoded primitive fields to internal non-indirect helpers there and
 * performs the real apr_send_pkt() with canonical types.
 */
#include <linux/device.h>
#include <linux/module.h>
#include <linux/soc/qcom/apr.h>

/* Intra-module helpers owned by q6-apr-compat.c (primitives only). */
extern int q6_apr_compat_handle_probe(struct device *dev, u16 svc_id,
				       u16 domain_id);
extern int q6_apr_compat_handle_remove(struct device *dev, u16 svc_id);
extern void q6_apr_compat_handle_callback(struct device *dev, u16 hdr_field,
					   u16 dest_svc, u16 src_port,
					   u16 dest_port, u32 token, u32 opcode,
					   void *payload, int payload_size);

static int q6_apr_probe(struct apr_device *adev)
{
	return q6_apr_compat_handle_probe(&adev->dev, adev->svc_id,
					  adev->domain_id);
}

static int q6_apr_remove(struct apr_device *adev)
{
	return q6_apr_compat_handle_remove(&adev->dev, adev->svc_id);
}

static int q6_apr_callback(struct apr_device *adev,
			   struct apr_resp_pkt *resp)
{
	q6_apr_compat_handle_callback(&adev->dev, resp->hdr.hdr_field,
				      resp->hdr.dest_svc, resp->hdr.src_port,
				      resp->hdr.dest_port, resp->hdr.token,
				      resp->hdr.opcode, resp->payload,
				      resp->payload_size);
	return 0;
}

static const struct apr_device_id q6_apr_ids[] = {
	{ .domain_id = APR_DOMAIN_ADSP, .svc_id = APR_SVC_ADSP_CORE },
	{ .domain_id = APR_DOMAIN_ADSP, .svc_id = APR_SVC_AFE },
	{ .domain_id = APR_DOMAIN_ADSP, .svc_id = APR_SVC_ASM },
	{ .domain_id = APR_DOMAIN_ADSP, .svc_id = APR_SVC_ADM },
	{ .domain_id = APR_DOMAIN_ADSP, .svc_id = APR_SVC_ADSP_MVM },
	{ .domain_id = APR_DOMAIN_ADSP, .svc_id = APR_SVC_ADSP_CVS },
	{ .domain_id = APR_DOMAIN_ADSP, .svc_id = APR_SVC_ADSP_CVP },
	{ .domain_id = APR_DOMAIN_ADSP, .svc_id = APR_SVC_USM },
	{ .domain_id = APR_DOMAIN_ADSP, .svc_id = APR_SVC_LSM },
	{ }
};

static struct apr_driver q6_apr_driver = {
	.probe = q6_apr_probe,
	.remove = q6_apr_remove,
	.callback = q6_apr_callback,
	.driver = { .name = "q6-apr-client-compat" },
	.id_table = q6_apr_ids,
};

int q6_apr_bus_send_pkt(struct device *dev, void *pkt)
{
	struct apr_device *adev = container_of(dev, struct apr_device, dev);

	return apr_send_pkt(adev, (struct apr_pkt *)pkt);
}

int q6_apr_bus_init(void)
{
	return apr_driver_register(&q6_apr_driver);
}

void q6_apr_bus_exit(void)
{
	apr_driver_unregister(&q6_apr_driver);
}
