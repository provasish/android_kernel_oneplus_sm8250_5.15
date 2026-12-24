/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 */

#include <linux/module.h>

extern int linkpower_netlink_init(void);
extern void linkpower_netlink_fini(void);
extern int sk_pid_hook_init(void);
extern void sk_pid_hook_fini(void);
extern int data_wakeup_hook_init(void);
extern void data_wakeup_hook_fini(void);

#if defined QCOM_PLATFORM
extern int hba_proxy_qcom_init(void);
extern void hba_proxy_qcom_fini(void);
extern int qrtr_hook_init(void);
extern void qrtr_hook_fini(void);
#endif

/**
 * @brief      Initialize linkpower module.
 *
 * @return     0 if successful, negative otherwise.
 */
static int __init linkpower_main_init(void)
{
	int ret = 0;

	ret = linkpower_netlink_init();
	if (ret < 0) {
		pr_err("[linkpower_main] module failed to init netlink (%d).\n", ret);
		return ret;
	}

	ret = sk_pid_hook_init();
	if (ret < 0) {
		pr_err("[linkpower_main] module failed to init sk_pid_hook (%d).\n", ret);
		goto err_sk_pid;
	}

	ret = data_wakeup_hook_init();
	if (ret < 0) {
		pr_err("[linkpower_main] module failed to init data_wakeup_hook (%d).\n", ret);
		goto err_data_wakeup;
	}

	pr_info("[linkpower_main] generic module init successfully!\n");

#if defined QCOM_PLATFORM
	ret = hba_proxy_qcom_init();
	if (ret < 0) {
		pr_err("[linkpower_main] module failed to init hba_proxy_qcom (%d).\n", ret);
		goto err_hba_qcom;
	}

	ret = qrtr_hook_init();
	if (ret < 0) {
		pr_err("[linkpower_main] module failed to init qrtr_hook (%d).\n", ret);
		goto err_qrtr;
	}

	pr_info("[linkpower_main] qcom module init successfully!\n");
#endif

	pr_info("[linkpower_main] all module init successfully!\n");
	return 0;

#if defined QCOM_PLATFORM
err_qrtr:
	hba_proxy_qcom_fini();
err_hba_qcom:
#endif
	data_wakeup_hook_fini();
err_data_wakeup:
	sk_pid_hook_fini();
err_sk_pid:
	linkpower_netlink_fini();
	return ret;
}

/**
 * @brief      Uninstall linkpower module.
 */
static void __exit linkpower_main_fini(void)
{
#if defined QCOM_PLATFORM
	qrtr_hook_fini();
	hba_proxy_qcom_fini();
	pr_info("[linkpower_main] qcom module fini successfully!\n");
#endif
	data_wakeup_hook_fini();
	sk_pid_hook_fini();
	linkpower_netlink_fini();
	pr_info("[linkpower_main] all module fini successfully!\n");
}

module_init(linkpower_main_init);
module_exit(linkpower_main_fini);

MODULE_LICENSE("GPL v2");
MODULE_AUTHOR("Aska");
MODULE_VERSION("1:1.0");
MODULE_DESCRIPTION("OPLUS linkpower module");
