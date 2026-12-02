/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 */

#include <linux/device.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mm.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/types.h>
#include <linux/uio_driver.h>

#include "lpai_shmem.h"

static int lpai_shmem_probe(struct platform_device *pdev)
{
	struct uio_info *info;
	struct device *dev = &pdev->dev;
	struct resource *res;
	int ret;
	
	info = devm_kzalloc(dev, sizeof(struct uio_info), GFP_KERNEL);
	if (!info)
		return -ENOMEM;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res) {
		dev_err(dev, "Failed to get memory resource\n");
		return -ENODEV;
	}
	
	/* Consider passing the name via devicetree in the future. */
	info->name = LPAI_SHMEM_NAME;
	info->version = LPAI_SHMEM_VERSION;
	info->irq = UIO_IRQ_NONE;
	
	/*
	 * In the future consider supporting multiple mappings specified
	 * as child nodes in the devicetree.
	 */
	info->mem[0].name = "main";
	info->mem[0].addr = res->start;
	info->mem[0].size = resource_size(res);
	info->mem[0].memtype = UIO_MEM_PHYS;

	dev_info(dev, "Shared memory region: phys=0x%llx size=0x%llx\n",
		 (unsigned long long)info->mem[0].addr,
		 (unsigned long long)info->mem[0].size);

	ret = uio_register_device(dev, info);
	if (ret) {
		dev_err(dev, "Failed to register device: %d\n", ret);
		return -ENODEV;
	}
	
	/* Store private data */
	platform_set_drvdata(pdev, info);
	
	dev_info(dev, "Probe successful\n");
	return 0;
}

static void lpai_shmem_remove(struct platform_device *pdev)
{
	struct uio_info *info = platform_get_drvdata(pdev);
	platform_set_drvdata(pdev, NULL);
	uio_unregister_device(info);

	dev_info(&pdev->dev, "Removed\n");
}

static const struct of_device_id lpai_shmem_of_match[] = {
	{ .compatible = "meta,lpai-shmem" },
	{ }
};
MODULE_DEVICE_TABLE(of, lpai_shmem_of_match);

static struct platform_driver lpai_shmem_driver = {
	.probe = lpai_shmem_probe,
	.remove = lpai_shmem_remove,
	.driver = {
		.name = LPAI_SHMEM_NAME,
		.of_match_table = lpai_shmem_of_match,
	},
};
module_platform_driver(lpai_shmem_driver);

MODULE_DESCRIPTION("LPAI Shared Memory Driver");
MODULE_LICENSE("GPL v2");
MODULE_AUTHOR("Mikhail Skobov");
