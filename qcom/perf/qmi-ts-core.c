// SPDX-License-Identifier: GPL-2.0-only
/*
 * Temperature sensors that the modem reports over QMI.
 *
 * Based on qmi_sensors.c of the 4.19 kernel,
 * Copyright (c) 2018-2021, The Linux Foundation. All rights reserved.
 *
 * This one only reads: the zones that use these sensors have no cooling
 * device, so no threshold is set in the modem. Only sensors the modem
 * lists get registered; the others stay without a reading.
 */

#define pr_fmt(fmt) "qmi-ts-sensors: " fmt

#include <linux/err.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/net.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/soc/qcom/qmi.h>
#include <linux/suspend.h>
#include <linux/thermal.h>
#include <linux/workqueue.h>

#include "thermal_sensor_service_v01.h"

#define QMI_TS_RESP_TOUT	msecs_to_jiffies(100)
/* Leave the modem alone for this long after a resume */
#define QMI_TS_RESUME_QUIET	(2 * HZ)

/* The order is the sensor number in the device tree, less the instance id */
static const char * const sensor_names[] = {
	"pa", "pa_1", "pa_2", "qfe_pa0", "qfe_wtr0", "modem_tsens",
	"qfe_mmw0", "qfe_mmw1", "qfe_mmw2", "qfe_mmw3", "xo_therm",
	"qfe_pa_mdm", "qfe_pa_wtr", "qfe_mmw_streamer0", "qfe_mmw0_mod",
	"qfe_mmw1_mod", "qfe_mmw2_mod", "qfe_mmw3_mod", "qfe_ret_pa0",
	"qfe_wtr_pa0", "qfe_wtr_pa1", "qfe_wtr_pa2", "qfe_wtr_pa3",
	"sys_therm1", "sys_therm2", "modem_tsens1", "BEAMER_W_THERM",
	"BEAMER_N_THERM", "BEAMER_E_THERM",
};

struct qmi_ts_instance;

struct qmi_ts_sensor {
	struct qmi_ts_instance *ts;
	const char *name;
	struct thermal_zone_device *tz;
	int temp;
	bool valid;
	bool active;
};

struct qmi_ts_instance {
	struct device *dev;
	struct qmi_handle handle;
	struct mutex lock;
	struct work_struct arrive_work;
	u32 id;
	struct qmi_ts_sensor sensor[ARRAY_SIZE(sensor_names)];
};

static bool in_suspend;
static unsigned long quiet_until = INITIAL_JIFFIES;

static int qmi_ts_pm_notify(struct notifier_block *nb, unsigned long mode,
			    void *unused)
{
	switch (mode) {
	case PM_HIBERNATION_PREPARE:
	case PM_RESTORE_PREPARE:
	case PM_SUSPEND_PREPARE:
		WRITE_ONCE(in_suspend, true);
		break;
	case PM_POST_HIBERNATION:
	case PM_POST_RESTORE:
	case PM_POST_SUSPEND:
		WRITE_ONCE(quiet_until, jiffies + QMI_TS_RESUME_QUIET);
		WRITE_ONCE(in_suspend, false);
		break;
	}
	return NOTIFY_DONE;
}

/* Before the thermal core, which reads all zones again after a resume */
static struct notifier_block qmi_ts_pm_nb = {
	.notifier_call = qmi_ts_pm_notify,
	.priority = 1,
};

/* The modem sends degrees as an IEEE 754 single */
static bool qmi_ts_decode(u32 raw, int *mdeg)
{
	u32 exp = (raw >> 23) & 0xff;
	u64 val = (u64)((raw & 0x7fffff) | 0x800000) * 1000;

	if (!exp) {
		*mdeg = 0;
		return true;
	}
	/* 1024 degrees and up, infinity, not a number */
	if (exp >= 127 + 10)
		return false;
	val = (150 - exp) < 64 ? val >> (150 - exp) : 0;
	*mdeg = (raw & BIT(31)) ? -(int)val : (int)val;
	return true;
}

static void qmi_ts_ind_cb(struct qmi_handle *qmi, struct sockaddr_qrtr *sq,
			  struct qmi_txn *txn, const void *decoded)
{
	const struct ts_temp_report_ind_msg_v01 *ind = decoded;
	struct qmi_ts_instance *ts = container_of(qmi, struct qmi_ts_instance,
						  handle);
	int i, temp;

	if (!ind->temp_valid || !qmi_ts_decode((u32)ind->temp, &temp))
		return;

	for (i = 0; i < ARRAY_SIZE(sensor_names); i++) {
		struct qmi_ts_sensor *s = &ts->sensor[i];

		if (!s->name || strncasecmp(s->name, ind->sensor_id.sensor_id,
					    QMI_TS_SENSOR_ID_LENGTH_MAX_V01))
			continue;
		WRITE_ONCE(s->temp, temp);
		smp_store_release(&s->valid, true);
		return;
	}
}

static const struct qmi_msg_handler qmi_ts_handlers[] = {
	{
		.type = QMI_INDICATION,
		.msg_id = QMI_TS_TEMP_REPORT_IND_V01,
		.ei = ts_temp_report_ind_msg_v01_ei,
		.decoded_size = sizeof(struct ts_temp_report_ind_msg_v01),
		.fn = qmi_ts_ind_cb,
	},
	{}
};

/* Ask the modem to report one sensor now; the value comes as an indication */
static int qmi_ts_request(struct qmi_ts_sensor *s)
{
	struct ts_register_notification_temp_resp_msg_v01 resp = {};
	struct ts_register_notification_temp_req_msg_v01 req = {};
	struct qmi_ts_instance *ts = s->ts;
	struct qmi_txn txn;
	int ret;

	strscpy(req.sensor_id.sensor_id, s->name,
		sizeof(req.sensor_id.sensor_id));
	req.send_current_temp_report = 1;
	req.seq_num_valid = 1;

	mutex_lock(&ts->lock);
	ret = qmi_txn_init(&ts->handle, &txn,
			   ts_register_notification_temp_resp_msg_v01_ei,
			   &resp);
	if (ret < 0)
		goto unlock;

	ret = qmi_send_request(&ts->handle, NULL, &txn,
			QMI_TS_REGISTER_NOTIFICATION_TEMP_REQ_V01,
			TS_REGISTER_NOTIFICATION_TEMP_REQ_MSG_V01_MAX_MSG_LEN,
			ts_register_notification_temp_req_msg_v01_ei, &req);
	if (ret < 0) {
		qmi_txn_cancel(&txn);
		goto unlock;
	}

	ret = qmi_txn_wait(&txn, QMI_TS_RESP_TOUT);
	if (ret >= 0)
		ret = resp.resp.result == QMI_RESULT_SUCCESS_V01 ? 0 : -EIO;
unlock:
	mutex_unlock(&ts->lock);
	if (ret)
		pr_err_ratelimited("%s: request failed: %d\n", s->name, ret);
	return ret;
}

static int qmi_ts_get_temp(void *data, int *temp)
{
	struct qmi_ts_sensor *s = data;

	if (READ_ONCE(s->active) && !READ_ONCE(in_suspend) &&
	    time_after_eq(jiffies, READ_ONCE(quiet_until)))
		qmi_ts_request(s);

	if (!smp_load_acquire(&s->valid))
		return -EAGAIN;
	*temp = READ_ONCE(s->temp);
	return 0;
}

static const struct thermal_zone_of_device_ops qmi_ts_ops = {
	.get_temp = qmi_ts_get_temp,
};

static void qmi_ts_activate(struct qmi_ts_instance *ts, const char *name)
{
	struct qmi_ts_sensor *s;
	int i;

	for (i = 0; i < ARRAY_SIZE(sensor_names); i++) {
		s = &ts->sensor[i];
		if (s->name && !strncasecmp(s->name, name,
					    QMI_TS_SENSOR_ID_LENGTH_MAX_V01))
			break;
	}
	if (i == ARRAY_SIZE(sensor_names))
		return;

	WRITE_ONCE(s->active, true);
	/* The first report arrives a moment after the first request */
	qmi_ts_request(s);
	if (s->tz)
		return;

	s->tz = thermal_zone_of_sensor_register(ts->dev, ts->id + i, s,
						&qmi_ts_ops);
	if (IS_ERR(s->tz)) {
		if (PTR_ERR(s->tz) != -ENODEV)
			dev_err(ts->dev, "%s: no zone: %ld\n", s->name,
				PTR_ERR(s->tz));
		s->tz = NULL;
	}
}

static void qmi_ts_arrive(struct work_struct *work)
{
	struct qmi_ts_instance *ts = container_of(work, struct qmi_ts_instance,
						  arrive_work);
	struct ts_get_sensor_list_resp_msg_v01 *resp;
	struct ts_get_sensor_list_req_msg_v01 req = {};
	struct qmi_txn txn;
	int i, ret;

	resp = kzalloc(sizeof(*resp), GFP_KERNEL);
	if (!resp)
		return;

	mutex_lock(&ts->lock);
	ret = qmi_txn_init(&ts->handle, &txn,
			   ts_get_sensor_list_resp_msg_v01_ei, resp);
	if (ret < 0)
		goto unlock;

	ret = qmi_send_request(&ts->handle, NULL, &txn,
			       QMI_TS_GET_SENSOR_LIST_REQ_V01,
			       TS_GET_SENSOR_LIST_REQ_MSG_V01_MAX_MSG_LEN,
			       ts_get_sensor_list_req_msg_v01_ei, &req);
	if (ret < 0) {
		qmi_txn_cancel(&txn);
		goto unlock;
	}

	ret = qmi_txn_wait(&txn, QMI_TS_RESP_TOUT);
	if (ret >= 0)
		ret = resp->resp.result == QMI_RESULT_SUCCESS_V01 ? 0 : -EIO;
unlock:
	mutex_unlock(&ts->lock);
	if (ret) {
		dev_err(ts->dev, "no sensor list: %d\n", ret);
		goto free;
	}

	dev_info(ts->dev, "modem lists %u sensors\n", resp->sensor_list_len);
	for (i = 0; i < resp->sensor_list_len &&
		    i < ARRAY_SIZE(resp->sensor_list); i++)
		qmi_ts_activate(ts, resp->sensor_list[i].sensor_id);
free:
	kfree(resp);
}

static int qmi_ts_new_server(struct qmi_handle *qmi, struct qmi_service *svc)
{
	struct qmi_ts_instance *ts = container_of(qmi, struct qmi_ts_instance,
						  handle);
	struct sockaddr_qrtr sq = { AF_QIPCRTR, svc->node, svc->port };
	int ret;

	mutex_lock(&ts->lock);
	ret = kernel_connect(qmi->sock, (struct sockaddr *)&sq, sizeof(sq), 0);
	mutex_unlock(&ts->lock);
	if (ret < 0)
		return ret;
	schedule_work(&ts->arrive_work);
	return 0;
}

static void qmi_ts_del_server(struct qmi_handle *qmi, struct qmi_service *svc)
{
	struct qmi_ts_instance *ts = container_of(qmi, struct qmi_ts_instance,
						  handle);
	int i;

	for (i = 0; i < ARRAY_SIZE(sensor_names); i++)
		WRITE_ONCE(ts->sensor[i].active, false);
}

static const struct qmi_ops qmi_ts_event_ops = {
	.new_server = qmi_ts_new_server,
	.del_server = qmi_ts_del_server,
};

static int qmi_ts_init_instance(struct device *dev, struct device_node *np,
				struct qmi_ts_instance *ts)
{
	int i, n, count, ret;
	const char *name;

	ret = of_property_read_u32(np, "qcom,instance-id", &ts->id);
	if (ret)
		return ret;

	count = of_property_count_strings(np, "qcom,qmi-sensor-names");
	if (count <= 0)
		return -EINVAL;

	ts->dev = dev;
	mutex_init(&ts->lock);
	INIT_WORK(&ts->arrive_work, qmi_ts_arrive);

	for (n = 0; n < count; n++) {
		ret = of_property_read_string_index(np, "qcom,qmi-sensor-names",
						    n, &name);
		if (ret)
			return ret;
		i = match_string(sensor_names, ARRAY_SIZE(sensor_names), name);
		if (i < 0) {
			dev_warn(dev, "unknown sensor %s\n", name);
			continue;
		}
		ts->sensor[i].ts = ts;
		ts->sensor[i].name = sensor_names[i];
	}

	ret = qmi_handle_init(&ts->handle,
			      TS_GET_SENSOR_LIST_RESP_MSG_V01_MAX_MSG_LEN,
			      &qmi_ts_event_ops, qmi_ts_handlers);
	if (ret < 0)
		return ret;

	ret = qmi_add_lookup(&ts->handle, TS_SERVICE_ID_V01,
			     TS_SERVICE_VERS_V01, ts->id);
	if (ret < 0) {
		qmi_handle_release(&ts->handle);
		return ret;
	}
	return 0;
}

static int qmi_ts_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct qmi_ts_instance *ts;
	struct device_node *np;
	int ret, count = 0;

	for_each_available_child_of_node(dev->of_node, np) {
		/* Not devm: once it has started, an instance stays for good */
		ts = kzalloc(sizeof(*ts), GFP_KERNEL);
		if (!ts) {
			of_node_put(np);
			break;
		}
		ret = qmi_ts_init_instance(dev, np, ts);
		if (ret) {
			dev_err(dev, "%pOFn: failed: %d\n", np, ret);
			kfree(ts);
			continue;
		}
		count++;
	}
	return count ? 0 : -ENODEV;
}

static const struct of_device_id qmi_ts_match[] = {
	{ .compatible = "qcom,qmi-sensors" },
	{}
};
MODULE_DEVICE_TABLE(of, qmi_ts_match);

static struct platform_driver qmi_ts_driver = {
	.probe = qmi_ts_probe,
	.driver = {
		.name = "qmi-therm-sensors",
		.suppress_bind_attrs = true,
		.of_match_table = qmi_ts_match,
	},
};

/* There is no exit: the zones and the QMI handle stay until power-off */
static int __init qmi_ts_init(void)
{
	int ret;

	ret = register_pm_notifier(&qmi_ts_pm_nb);
	if (ret)
		return ret;
	ret = platform_driver_register(&qmi_ts_driver);
	if (ret)
		unregister_pm_notifier(&qmi_ts_pm_nb);
	return ret;
}
module_init(qmi_ts_init);

MODULE_DESCRIPTION("Modem temperature sensors over QMI");
MODULE_LICENSE("GPL v2");
