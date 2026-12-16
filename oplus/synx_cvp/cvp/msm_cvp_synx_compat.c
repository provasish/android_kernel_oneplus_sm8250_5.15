// SPDX-License-Identifier: GPL-2.0-only
#include <linux/errno.h>
#include <linux/mutex.h>
#include <linux/types.h>
#include "../../synx-impl/synx_api.h"

static DEFINE_MUTEX(cvp_synx_lock);
static struct synx_session cvp_synx_session;
static int cvp_synx_refcnt;

static bool cvp_synx_get_session(struct synx_session *out)
{
	bool valid = false;

	mutex_lock(&cvp_synx_lock);
	if (cvp_synx_refcnt > 0 && cvp_synx_session.client_id) {
		*out = cvp_synx_session;
		valid = true;
	}
	mutex_unlock(&cvp_synx_lock);
	return valid;
}

int cvp_synx_initialize(void *params)
{
	int rc = 0;

	mutex_lock(&cvp_synx_lock);
	if (cvp_synx_refcnt == 0) {
		struct synx_initialization_params init_params = {
			.name = "msm-cvp",
		};

		rc = synx_initialize(&cvp_synx_session, &init_params);
		if (rc) {
			cvp_synx_session.client_id = 0;
			goto unlock;
		}
	}
	cvp_synx_refcnt++;
unlock:
	mutex_unlock(&cvp_synx_lock);
	return rc;
}

int cvp_synx_uninitialize(void)
{
	int rc = 0;

	mutex_lock(&cvp_synx_lock);
	if (cvp_synx_refcnt > 0) {
		cvp_synx_refcnt--;
		if (cvp_synx_refcnt == 0 && cvp_synx_session.client_id) {
			rc = synx_uninitialize(cvp_synx_session);
			cvp_synx_session.client_id = 0;
		}
	}
	mutex_unlock(&cvp_synx_lock);
	return rc;
}

int cvp_synx_import(s32 h_synx, u32 secure_key, s32 *new_h_synx)
{
	struct synx_session sess;
	struct synx_import_params params = {
		.h_synx = h_synx,
		.secure_key = secure_key,
		.new_h_synx = new_h_synx,
	};

	if (new_h_synx)
		*new_h_synx = 0;
	if (!cvp_synx_get_session(&sess))
		return -ENODEV;
	return synx_import(sess, &params);
}

int cvp_synx_wait(s32 h_synx, u64 timeout_ms)
{
	struct synx_session sess;

	if (!cvp_synx_get_session(&sess))
		return -ENODEV;
	return synx_wait(sess, h_synx, timeout_ms);
}

int cvp_synx_signal(s32 h_synx, u32 status)
{
	struct synx_session sess;

	if (!cvp_synx_get_session(&sess))
		return -ENODEV;
	return synx_signal(sess, h_synx, status);
}

int cvp_synx_release(s32 h_synx)
{
	struct synx_session sess;

	if (!cvp_synx_get_session(&sess))
		return 0;
	return synx_release(sess, h_synx);
}
