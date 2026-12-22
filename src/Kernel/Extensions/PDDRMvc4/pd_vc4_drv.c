// pd_vc4_drv.c - clean-room VideoCore IV (vc4 uapi) drm driver for the BCM2837, stage 1: matching only
// Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MIT

#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/device.h>

// no register is touched: the V3D block is not powered yet and reading it then is not known to be safe
static int
pd_vc4_probe(struct platform_device *pdev)
{
	dev_info(&pdev->dev, "vc4: V3D found, not driven yet (docs/pi3b/VC4-PLAN.md, stage 2)\n");
	return (-ENODEV);
}

static const struct of_device_id pd_vc4_match[] = {
	{ .compatible = "brcm,vc4-v3d" },
	{ .compatible = "brcm,bcm2835-v3d" },
	{ }
};

static struct platform_driver pd_vc4_platform_driver = {
	.probe = pd_vc4_probe,
	.driver = { .name = "pd-vc4", .of_match_table = pd_vc4_match },
};

static int __init
pd_vc4_init(void)
{
	return (platform_driver_register(&pd_vc4_platform_driver));
}
module_init(pd_vc4_init);
