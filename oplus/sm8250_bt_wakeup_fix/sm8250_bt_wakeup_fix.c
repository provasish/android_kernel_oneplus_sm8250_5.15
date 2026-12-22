// SPDX-License-Identifier: GPL-2.0-only
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/pm.h>

static bool clear_pending = true;
module_param(clear_pending, bool, 0644);
MODULE_PARM_DESC(clear_pending,
	"Clear stale IRQCHIP_STATE_PENDING on BT HS-UART wakeup IRQ in suspend_late (default=1)");

static bool disable_wake = true;
module_param(disable_wake, bool, 0644);
MODULE_PARM_DESC(disable_wake,
	"Suppress BT HS-UART IRQ wake before suspend_device_irqs() and restore in resume_early (default=1)");

static int bt_irq = -1;
module_param(bt_irq, int, 0444);
MODULE_PARM_DESC(bt_irq, "Auto-detected BT HS-UART wakeup IRQ number");

static unsigned long suspend_cnt;
module_param(suspend_cnt, ulong, 0444);
MODULE_PARM_DESC(suspend_cnt, "Number of suspend_late invocations");

static unsigned long wake_suppressed_cnt;
module_param(wake_suppressed_cnt, ulong, 0444);
MODULE_PARM_DESC(wake_suppressed_cnt, "Number of times irq_set_irq_wake(bt_irq, 0) succeeded");

static unsigned long wake_skipped_cnt;
module_param(wake_skipped_cnt, ulong, 0444);
MODULE_PARM_DESC(wake_skipped_cnt, "Number of times suspend_late skipped wake disable (IRQ wake not armed)");

static bool wake_suppressed;
static struct platform_device *g_pdev;

static int sm8250_bt_wakeup_suspend_late(struct device *dev)
{
	if (bt_irq <= 0)
		return 0;

	suspend_cnt++;

	if (clear_pending)
		irq_set_irqchip_state(bt_irq, IRQCHIP_STATE_PENDING, false);

	if (disable_wake && !wake_suppressed) {
		struct irq_data *d = irq_get_irq_data(bt_irq);

		if (d && irqd_is_wakeup_set(d)) {
			int ret = irq_set_irq_wake(bt_irq, 0);

			if (ret == 0) {
				wake_suppressed = true;
				wake_suppressed_cnt++;
			}
		} else {
			wake_skipped_cnt++;
		}
	}

	return 0;
}

static int sm8250_bt_wakeup_resume_early(struct device *dev)
{
	if (bt_irq <= 0)
		return 0;

	if (wake_suppressed) {
		irq_set_irq_wake(bt_irq, 1);
		wake_suppressed = false;
	}

	return 0;
}

static const struct dev_pm_ops sm8250_bt_wakeup_pm_ops = {
	.suspend_late = sm8250_bt_wakeup_suspend_late,
	.resume_early = sm8250_bt_wakeup_resume_early,
};

static struct platform_driver sm8250_bt_wakeup_driver = {
	.driver = {
		.name = "sm8250_bt_wakeup_fix",
		.pm = &sm8250_bt_wakeup_pm_ops,
	},
};

static int find_bt_uart_wakeup_irq(void)
{
	struct device_node *np = NULL;
	int irq = -ENODEV;

	while ((np = of_find_compatible_node(np, NULL, "qcom,msm-geni-serial-hs")) != NULL) {
		int candidate;

		if (!of_device_is_available(np))
			continue;

		candidate = of_irq_get(np, 1);
		if (candidate > 0) {
			pr_info("sm8250_bt_wakeup_fix: matched DT node %pOF -> wakeup_irq=%d\n",
				np, candidate);
			irq = candidate;
			of_node_put(np);
			break;
		}
	}

	return irq;
}

static int __init sm8250_bt_wakeup_fix_init(void)
{
	int ret;

	bt_irq = find_bt_uart_wakeup_irq();
	if (bt_irq <= 0) {
		pr_err("sm8250_bt_wakeup_fix: failed to find BT HS-UART wakeup IRQ (%d)\n", bt_irq);
		return bt_irq < 0 ? bt_irq : -ENODEV;
	}

	ret = platform_driver_register(&sm8250_bt_wakeup_driver);
	if (ret)
		return ret;

	g_pdev = platform_device_register_simple("sm8250_bt_wakeup_fix", -1, NULL, 0);
	if (IS_ERR(g_pdev)) {
		ret = PTR_ERR(g_pdev);
		g_pdev = NULL;
		platform_driver_unregister(&sm8250_bt_wakeup_driver);
		return ret;
	}

	pr_info("sm8250_bt_wakeup_fix: active on IRQ %d (suspend_late, clear_pending=%d, disable_wake=%d)\n",
		bt_irq, clear_pending, disable_wake);
	return 0;
}

static void __exit sm8250_bt_wakeup_fix_exit(void)
{
	if (wake_suppressed && bt_irq > 0) {
		irq_set_irq_wake(bt_irq, 1);
		wake_suppressed = false;
	}
	if (g_pdev) {
		platform_device_unregister(g_pdev);
		g_pdev = NULL;
	}
	platform_driver_unregister(&sm8250_bt_wakeup_driver);
	pr_info("sm8250_bt_wakeup_fix: unloaded (suspend_cnt=%lu, wake_suppressed_cnt=%lu, wake_skipped_cnt=%lu)\n",
		suspend_cnt, wake_suppressed_cnt, wake_skipped_cnt);
}

module_init(sm8250_bt_wakeup_fix_init);
module_exit(sm8250_bt_wakeup_fix_exit);
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("SM8250 universal BT HS-UART hs_uart_wakeup s2idle storm fix");
