#include <linux/device.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/sysfs.h>

struct uefi_log {
	void *base;
	size_t size;
	struct bin_attribute bin_attr;
};

// read logs from uefi_log address
static ssize_t uefi_log_read(struct file *filp, struct kobject *kobj,
			     struct bin_attribute *bin_attr, char *buf,
			     loff_t offset, size_t count)
{
	struct device *dev = kobj_to_dev(kobj);
	struct uefi_log *data = dev_get_drvdata(dev);
	if (offset >= data->size)
		return 0;
	if (!data->base)
		return -ENODEV;
	if (offset + count > data->size)
		count = data->size - offset;

	// copy_to_user() => do memcpy as it's in kerenl space
	memcpy(buf, data->base + offset, count);

	// return the number of bytes copied
	return count;
}

// probe function
static int uefi_log_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct uefi_log *data;
	struct resource *res;
	int ret;

	data = devm_kzalloc(dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res) {
		pr_err("No memory resource found\n");
		return -ENODEV;
	}

	data->size = resource_size(res);
	data->base = memremap(res->start, data->size, MEMREMAP_WB);
	if (!data->base) {
		pr_err("Failed to map memory\n");
		return -ENOMEM;
	}

	sysfs_bin_attr_init(&data->bin_attr);
	data->bin_attr.attr.name = "uefi_log";
	data->bin_attr.attr.mode = 0444; // read-only To-do : check permission
	data->bin_attr.size = data->size;
	data->bin_attr.read = uefi_log_read;

	platform_set_drvdata(pdev, data);
	ret = device_create_bin_file(dev, &data->bin_attr);
	if (ret) {
		pr_err("Failed to create sysfs(Read-Only) file\n");
		memunmap(data->base);
		return ret;
	}

	pr_debug("uefi_log driver probed\n");
	pr_debug("uefi_log size: %zu\n", data->size);

	return 0;
}

// remove function

static void uefi_log_remove(struct platform_device *pdev)
{
	struct uefi_log *data = platform_get_drvdata(pdev);
	device_remove_bin_file(&pdev->dev, &data->bin_attr);
	memunmap(data->base);
}

// compatible string match
static const struct of_device_id uefi_log_of_match[] = {
	{ .compatible = "meta,uefi-log" },
	{}
};
// platform driver structure
static struct platform_driver uefi_log_driver = {
    .probe = uefi_log_probe,
    .remove = uefi_log_remove,
    .driver =
        {
            .name = "uefi_log",
            .of_match_table = uefi_log_of_match,
        },
};
MODULE_DEVICE_TABLE(of, uefi_log_of_match);
module_platform_driver(uefi_log_driver);
MODULE_DESCRIPTION("Meta uefi_log driver");
MODULE_LICENSE("GPL");
