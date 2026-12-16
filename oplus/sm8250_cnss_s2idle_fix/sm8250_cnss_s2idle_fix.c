// SPDX-License-Identifier: GPL-2.0-only
/*
 * SM8250 (Kona) QCA6390 s2idle stability helper module.
 *
 * Keeps QCA6390 (PCI 0x17cb:0x1101) PCIe RC0 in L0 (disable_pc=1), holds
 * MHI in M0 (force_wake), and clears cnss2's registered WLAN driver_ops
 * suspend/resume/noirq callbacks so s2idle skips redundant WMI PDEV and
 * CE IRQ suspend/resume handshakes without replacing shipped qca_cld3_wlan.ko.
 *
 * Symmetric cleanup on rmmod restores all callbacks and releases votes.
 */
#include <linux/module.h>
#include <linux/pci.h>

extern int cnss_wlan_pm_control(struct device *dev, bool vote);
extern int cnss_pci_force_wake_request(struct device *dev);
extern int cnss_pci_force_wake_release(struct device *dev);

static bool hold_m0 = true;
module_param(hold_m0, bool, 0444);
MODULE_PARM_DESC(hold_m0,
		 "Hold QCA6390 MHI force-wake (M0) during s2idle");

static bool skip_wlan_bus_pm = true;
module_param(skip_wlan_bus_pm, bool, 0444);
MODULE_PARM_DESC(skip_wlan_bus_pm,
		 "Clear cnss2 driver_ops suspend/resume/noirq when PCIe L0 + MHI M0 are held");

/*
 * Verified offsets in SM8250 Linux 5.15 shipped cnss2.ko:
 *   struct cnss_pci_data:   pci_dev @ +0, driver_ops @ +40
 *   struct cnss_wlan_driver: name @ +0, suspend @ +64, resume @ +72,
 *                            suspend_noirq @ +80, resume_noirq @ +88
 */
#define CNSS_PCI_DATA_PCIDEV_OFF	0
#define CNSS_PCI_DATA_DRVOPS_OFF	40
#define CNSS_DRVOPS_NAME_OFF		0
#define CNSS_DRVOPS_SUSPEND_OFF		64
#define CNSS_DRVOPS_RESUME_OFF		72
#define CNSS_DRVOPS_SUSPEND_NOIRQ_OFF	80
#define CNSS_DRVOPS_RESUME_NOIRQ_OFF	88

#define QCOM_PCI_VENDOR_ID	0x17cb
#define QCA6390_PCI_DEVICE_ID	0x1101

static struct pci_dev *g_pdev;
static bool g_fwake_held;
static u8 *g_drvops;
static void *g_saved_suspend;
static void *g_saved_resume;
static void *g_saved_suspend_noirq;
static void *g_saved_resume_noirq;

static int __init sm8250_cnss_s2idle_fix_init(void)
{
	int ret;

	g_pdev = pci_get_device(QCOM_PCI_VENDOR_ID, QCA6390_PCI_DEVICE_ID, NULL);
	if (!g_pdev) {
		pr_err("sm8250_cnss_s2idle_fix: QCA6390 PCI device %04x:%04x not found\n",
		       QCOM_PCI_VENDOR_ID, QCA6390_PCI_DEVICE_ID);
		return -ENODEV;
	}

	ret = cnss_wlan_pm_control(&g_pdev->dev, true);
	pr_info("sm8250_cnss_s2idle_fix: cnss_wlan_pm_control(%s, true) ret=%d\n",
		pci_name(g_pdev), ret);
	if (ret) {
		pci_dev_put(g_pdev);
		g_pdev = NULL;
		return ret;
	}

	if (hold_m0) {
		ret = cnss_pci_force_wake_request(&g_pdev->dev);
		pr_info("sm8250_cnss_s2idle_fix: cnss_pci_force_wake_request(%s) ret=%d\n",
			pci_name(g_pdev), ret);
		if (!ret)
			g_fwake_held = true;
	}

	if (skip_wlan_bus_pm) {
		u8 *pci_priv = pci_get_drvdata(g_pdev);

		if (pci_priv &&
		    *(struct pci_dev **)(pci_priv + CNSS_PCI_DATA_PCIDEV_OFF) == g_pdev) {
			u8 *ops = *(u8 **)(pci_priv + CNSS_PCI_DATA_DRVOPS_OFF);

			if (ops) {
				const char *name = *(const char **)(ops + CNSS_DRVOPS_NAME_OFF);
				void *s_fn = *(void **)(ops + CNSS_DRVOPS_SUSPEND_OFF);
				void *r_fn = *(void **)(ops + CNSS_DRVOPS_RESUME_OFF);

				if (s_fn && r_fn) {
					g_saved_suspend = s_fn;
					g_saved_resume = r_fn;
					g_saved_suspend_noirq = *(void **)(ops + CNSS_DRVOPS_SUSPEND_NOIRQ_OFF);
					g_saved_resume_noirq = *(void **)(ops + CNSS_DRVOPS_RESUME_NOIRQ_OFF);

					*(void **)(ops + CNSS_DRVOPS_SUSPEND_OFF) = NULL;
					*(void **)(ops + CNSS_DRVOPS_RESUME_OFF) = NULL;
					*(void **)(ops + CNSS_DRVOPS_SUSPEND_NOIRQ_OFF) = NULL;
					*(void **)(ops + CNSS_DRVOPS_RESUME_NOIRQ_OFF) = NULL;
					g_drvops = ops;

					pr_info("sm8250_cnss_s2idle_fix: cleared driver_ops (%s) suspend/resume/noirq (%pS/%pS)\n",
						name ? name : "?", g_saved_suspend, g_saved_resume);
				} else {
					pr_warn("sm8250_cnss_s2idle_fix: driver_ops (%s) suspend/resume already NULL\n",
						name ? name : "?");
				}
			} else {
				pr_warn("sm8250_cnss_s2idle_fix: pci_priv->driver_ops is NULL (wlan not registered yet)\n");
			}
		} else {
			pr_warn("sm8250_cnss_s2idle_fix: pci_priv mismatch (%p)\n", pci_priv);
		}
	}

	return 0;
}

static void __exit sm8250_cnss_s2idle_fix_exit(void)
{
	if (g_drvops) {
		*(void **)(g_drvops + CNSS_DRVOPS_SUSPEND_OFF) = g_saved_suspend;
		*(void **)(g_drvops + CNSS_DRVOPS_RESUME_OFF) = g_saved_resume;
		*(void **)(g_drvops + CNSS_DRVOPS_SUSPEND_NOIRQ_OFF) = g_saved_suspend_noirq;
		*(void **)(g_drvops + CNSS_DRVOPS_RESUME_NOIRQ_OFF) = g_saved_resume_noirq;
		pr_info("sm8250_cnss_s2idle_fix: restored driver_ops suspend/resume/noirq\n");
		g_drvops = NULL;
	}

	if (g_pdev) {
		int ret;

		if (g_fwake_held) {
			ret = cnss_pci_force_wake_release(&g_pdev->dev);
			pr_info("sm8250_cnss_s2idle_fix: cnss_pci_force_wake_release(%s) ret=%d\n",
				pci_name(g_pdev), ret);
			g_fwake_held = false;
		}
		ret = cnss_wlan_pm_control(&g_pdev->dev, false);
		pr_info("sm8250_cnss_s2idle_fix: cnss_wlan_pm_control(%s, false) ret=%d\n",
			pci_name(g_pdev), ret);
		pci_dev_put(g_pdev);
		g_pdev = NULL;
	}
}

module_init(sm8250_cnss_s2idle_fix_init);
module_exit(sm8250_cnss_s2idle_fix_exit);
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("SM8250 QCA6390 s2idle fix: disable PCIe power collapse, hold MHI M0, and skip WLAN bus PM");
