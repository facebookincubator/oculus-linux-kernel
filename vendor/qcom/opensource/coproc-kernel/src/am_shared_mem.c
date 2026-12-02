/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
*/

#define pr_fmt(msg) "am_shared_mem: " msg
#include "am_shared_mem.h"

#define AM_CLIENT "am_shared_mem"

static struct cdev	am_cdev;
static struct class	*am_class;
struct device		*dev_ret;
static dev_t		am_dev;

static phys_addr_t am_reserved_mem_phys;
static size_t      am_reserved_mem_size;

static int ram_access_mmap(struct file *filp, struct vm_area_struct *vma)
{
	size_t map_size = vma->vm_end - vma->vm_start;

	if (!am_reserved_mem_phys || !am_reserved_mem_size) {
		pr_err("mmap rejected: reserved memory not initialized\n");
		return -ENODEV;
	}

	pr_debug("mmap request: start=0x%lx end=0x%lx size=0x%zx pgoff=0x%lx limit=0x%zx\n",
		 vma->vm_start, vma->vm_end, map_size, vma->vm_pgoff,
		 am_reserved_mem_size);

	if (map_size > am_reserved_mem_size) {
		pr_err("mmap rejected: requested size 0x%zx exceeds reserved size 0x%zx\n",
		       map_size, am_reserved_mem_size);
		return -EINVAL;
	}

	if (vma->vm_pgoff != 0) {
		pr_err("mmap rejected: non-zero page offset 0x%lx\n", vma->vm_pgoff);
		return -EINVAL;
	}

    /* Make the mapping uncached – every store goes straight to DDR. */
    vma->vm_page_prot = pgprot_noncached(vma->vm_page_prot);

    if (remap_pfn_range(vma,
                        vma->vm_start,
                        am_reserved_mem_phys >> PAGE_SHIFT,
                        map_size,
                        vma->vm_page_prot))
        return -EAGAIN;

	pr_debug("mmap accepted: phys=%pa size=0x%zx\n", &am_reserved_mem_phys,
		 map_size);

    return 0;
}

static int read_am_reserved_mem(void)
{
	struct device_node *np;
	struct device_node *mem_np;
	struct reserved_mem *rmem;

	/* 1. Find *our* device node */
	np = of_find_compatible_node(NULL, NULL, "qcom,am-shared-mem");
	if (!np) {
		pr_err("am_shared_mem DT node not found");
		return -ENODEV;
	}

	/* 2. Read the memory-region phandle */
	mem_np = of_parse_phandle(np, "memory-region", 0);
	of_node_put(np);

	if (!mem_np) {
		pr_err("memory-region phandle missing");
		return -EINVAL;
	}

	/* 3. Resolve to reserved_mem */
	rmem = of_reserved_mem_lookup(mem_np);
	of_node_put(mem_np);

	if (!rmem) {
		pr_err("reserved memory lookup failed");
		return -EINVAL;
	}

	am_reserved_mem_phys = rmem->base;
	am_reserved_mem_size = rmem->size;

	pr_info("am reserved mem base=%pa size=0x%zx\n", &am_reserved_mem_phys, am_reserved_mem_size);

	return 0;
}

static ssize_t phys_base_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "0x%llx\n", (unsigned long long)am_reserved_mem_phys);
}
static DEVICE_ATTR_RO(phys_base);

static ssize_t size_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "0x%zx\n", am_reserved_mem_size);
}
static DEVICE_ATTR_RO(size);

static long am_shared_mem_ioctl(struct file *filp, unsigned int cmd, unsigned long arg) {
	    return 0;
}


static const struct file_operations fops = {
	.owner			= THIS_MODULE,
	.release        = NULL,
	.mmap  			= ram_access_mmap,
	.unlocked_ioctl = am_shared_mem_ioctl,
};

static int __init init_am_client_driver(void)
{
	int ret = 0;

	ret = alloc_chrdev_region(&am_dev, 0, 1, AM_CLIENT);
	if (ret < 0) {
		pr_err("Device allocation failed: %d", ret);
		return ret;
	}

	cdev_init(&am_cdev, &fops);
	ret = cdev_add(&am_cdev, am_dev, 1);
	if (ret < 0) {
		pr_err("Device registration failed");
		goto unregister_chrdev;
	}

	am_class = class_create(AM_CLIENT);
	if (IS_ERR_OR_NULL(am_class)) {
		pr_err("Class creation failed");
		ret = PTR_ERR(am_class);
		goto del_cdev;
	}

	dev_ret = device_create(am_class, NULL, am_dev, NULL, AM_CLIENT);
	if (IS_ERR_OR_NULL(dev_ret)) {
		pr_err("Device create failed");
		ret = PTR_ERR(dev_ret);
		goto destroy_class;
	}

	/* Read reserved memory from DT */
	ret = read_am_reserved_mem();
	if (ret) {
		pr_err("Failed to read am reserved memory: %d", ret);
		goto destroy_device;
	}

	/* Create sysfs: phys_base */
	ret = device_create_file(dev_ret, &dev_attr_phys_base);
	if (ret) {
		pr_err("Failed to create phys_base sysfs file: %d", ret);
		goto destroy_device;
	}

	/* Create sysfs: size */
	ret = device_create_file(dev_ret, &dev_attr_size);
	if (ret) {
		pr_err("Failed to create size sysfs file: %d", ret);
		goto remove_phys_base;
	}

	return 0;

remove_phys_base:
	device_remove_file(dev_ret, &dev_attr_phys_base);
destroy_device:
	device_destroy(am_class, am_dev);
destroy_class:
	class_destroy(am_class);
del_cdev:
	cdev_del(&am_cdev);
unregister_chrdev:
	unregister_chrdev_region(am_dev, 1);
	return ret;
}

static void __exit exit_am_client_driver(void)
{
	device_remove_file(dev_ret, &dev_attr_phys_base);
	device_remove_file(dev_ret, &dev_attr_size);
	device_destroy(am_class, am_dev);
	class_destroy(am_class);
	cdev_del(&am_cdev);
	unregister_chrdev_region(am_dev, 1);
}
module_init(init_am_client_driver);
module_exit(exit_am_client_driver);
MODULE_LICENSE("GPL v2");
