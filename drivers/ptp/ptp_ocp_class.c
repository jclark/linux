// SPDX-License-Identifier: GPL-2.0-only
/* One timecard class and ocpN namespace for PCI and platform devices. */
#include <linux/device.h>
#include <linux/idr.h>
#include <linux/module.h>

#include "ptp_ocp_class.h"

const struct class ptp_ocp_class = {
	.name = "timecard",
};
EXPORT_SYMBOL_GPL(ptp_ocp_class);

DEFINE_IDA(ptp_ocp_ids);
EXPORT_SYMBOL_GPL(ptp_ocp_ids);

static int __init ptp_ocp_class_init(void)
{
	return class_register(&ptp_ocp_class);
}
subsys_initcall(ptp_ocp_class_init);

static void __exit ptp_ocp_class_exit(void)
{
	class_unregister(&ptp_ocp_class);
	ida_destroy(&ptp_ocp_ids);
}
module_exit(ptp_ocp_class_exit);

MODULE_DESCRIPTION("OpenCompute Time Card class");
MODULE_LICENSE("GPL");
