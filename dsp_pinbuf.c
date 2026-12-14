// SPDX-License-Identifier: GPL-2.0
/*
 * dsp_pinbuf - pin a buffer in a cDSP FastRPC SMMU context bank and report
 * the address the DSP uses for it.
 *
 * The cDSP reaches DDR through an SMMU. The address in a DSP TLB entry (its
 * "physical" address) is an SMMU I/O virtual address (IOVA) in one context
 * bank, with that bank's number in bits 32 and up, exactly as the FastRPC
 * driver builds it (drivers/misc/fastrpc.c, fastrpc_buf_alloc:
 * buf->phys += (u64)sid << 32, where sid is the bank's "reg").
 *
 * This module does what fastrpc_buf_alloc does, but outside any FastRPC
 * session: dma_alloc_coherent() on the compute-cb, so the pages are pinned
 * and the IOVA stays mapped until the module is removed.
 *
 * It does not use FastRPC's compute-cb device: that one exists only while
 * the cDSP firmware has the FastRPC channel open, and is destroyed (with its
 * SMMU domain) when the cDSP stops. Instead the module creates its own
 * platform device, "dsp_pinbuf.<cb>", on the same compute-cb@<cb> DT node,
 * so the node's "iommus" stream gets its own SMMU domain that lives as long
 * as the module. The buffer and dsp_addr then survive cDSP stop/start and
 * firmware swaps, including firmware that never opens FastRPC.
 *
 * If FastRPC has not created compute-cb@<cb> when the module loads, the node
 * is marked populated so FastRPC leaves that bank alone later. If it has, the
 * two devices share one IOMMU group (same stream ID), hence one domain.
 *
 * contig=1 uses dma_alloc_pages() instead: one physically contiguous block
 * (CMA or a high-order page), still mapped through the same context bank.
 * Its CPU mapping is the normal cached kernel mapping, so on a context bank
 * that is not IO-coherent (no "dma-coherent" in its DT node; sysfs shows
 * coherent=0) the CPU must use dma_sync_single_for_{device,cpu} around DSP
 * accesses. On QCS8300 every cDSP bank is marked dma-coherent.
 *
 *   insmod dsp_pinbuf.ko [cb=12] [size=0x100000] [contig=1]
 *   cat /sys/class/misc/dsp_pinbuf/dsp_addr    # for the DSP's TLB
 *   cat /sys/class/misc/dsp_pinbuf/mappings    # IOVA -> DDR, run by run
 *   rmmod dsp_pinbuf
 *
 * /sys/class/misc/dsp_pinbuf/ (all hex, read-only):
 *   dsp_addr     (cb << 32) | iova: the address for the DSP
 *   iova         SMMU I/O virtual address in the context bank
 *   phys         DDR physical address of the first page
 *   size         buffer size in bytes
 *   cb           context bank (compute-cb@N "reg")
 *   phys_chunks  number of physically contiguous runs behind the IOVA range
 *   coherent     1 if the context bank is IO-coherent (CPU mapping cached)
 *   contig       1 if allocated with dma_alloc_pages (contig=1)
 *   mappings     one line per contiguous run: dsp_addr iova phys len
 *
 * /dev/dsp_pinbuf can be mmap'd (up to size bytes) to read or fill the
 * buffer from Linux.
 *
 * Provenance: written by Claude (Anthropic's AI model) at a user's
 * direction, and tested on a Qualcomm QCS8300 board. It follows the
 * conventions of the upstream FastRPC driver, drivers/misc/fastrpc.c
 * (GPL-2.0): the compute-cb DT nodes, their "reg" as the context bank, and
 * the (sid << 32) | iova address form. No code was copied from it.
 */
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/dma-mapping.h>
#include <linux/dma-map-ops.h>	/* dev_is_dma_coherent */
#include <linux/iommu.h>
#include <linux/miscdevice.h>
#include <linux/sysfs.h>
#include <linux/slab.h>
#include <linux/fs.h>
#include <linux/mm.h>


static unsigned int cb = 12;
module_param(cb, uint, 0444);
MODULE_PARM_DESC(cb, "cDSP FastRPC context bank (compute-cb@N reg value)");

static unsigned long size = 0x100000;
module_param(size, ulong, 0444);
MODULE_PARM_DESC(size, "buffer size in bytes (rounded up to a page)");

static bool contig;
module_param(contig, bool, 0444);
MODULE_PARM_DESC(contig, "1: dma_alloc_pages (physically contiguous); 0: dma_alloc_coherent");

#define DRV_NAME "dsp_pinbuf"

static struct device_node *cb_np;	/* compute-cb@<cb>, referenced */
static struct platform_device *cb_pdev;	/* our device on cb_np */
static bool we_populated;		/* we set OF_POPULATED on cb_np */
static int probe_err;
static struct device *cb_dev;		/* &cb_pdev->dev while bound */
static void *cpu_va;
static struct page *pages;	/* contig=1 only */
static dma_addr_t dma_handle;
static u64 dsp_addr;
static phys_addr_t phys0;
static unsigned int phys_chunks;
static char *maps_txt;		/* text of the "mappings" file */
static size_t maps_len;

/* The compute-cb@<cb> node under the FastRPC node labelled "cdsp", referenced. */
static struct device_node *find_cb_node(unsigned int want)
{
	struct device_node *rpc = NULL, *child;
	const char *label;
	u32 reg;

	while ((rpc = of_find_compatible_node(rpc, NULL, "qcom,fastrpc"))) {
		if (!of_property_read_string(rpc, "label", &label) &&
		    !strcmp(label, "cdsp"))
			break;
	}
	if (!rpc)
		return NULL;

	for_each_child_of_node(rpc, child) {
		if (!of_device_is_compatible(child, "qcom,fastrpc-compute-cb"))
			continue;
		if (of_property_read_u32(child, "reg", &reg) || reg != want)
			continue;
		of_node_put(rpc);
		return child;	/* the iterator's reference is now ours */
	}
	of_node_put(rpc);
	return NULL;
}

/*
 * Walk the IOVA range page by page, merge physically contiguous pages into
 * runs, and write one line per run into maps_txt.
 */
#define MAPS_LINE 64
static int build_mappings(struct iommu_domain *dom)
{
	unsigned long npages = size >> PAGE_SHIFT, off, run_off = 0;
	phys_addr_t pa, run_pa = 0;
	size_t cap = (npages + 4) * MAPS_LINE, n;

	maps_txt = kvmalloc(cap, GFP_KERNEL);
	if (!maps_txt)
		return -ENOMEM;
	n = scnprintf(maps_txt, cap, "# %-14s %-12s %-14s %s\n",
		      "dsp_addr", "iova", "phys", "len");

	for (off = 0; off <= size; off += PAGE_SIZE) {
		pa = off < size ? iommu_iova_to_phys(dom, dma_handle + off) : 0;
		if (off == 0) {
			phys0 = run_pa = pa;
			continue;
		}
		if (off < size && pa == run_pa + (off - run_off))
			continue;		/* run continues */
		n += scnprintf(maps_txt + n, cap - n,
			       "0x%-14llx 0x%-10llx 0x%-12llx 0x%lx\n",
			       dsp_addr + run_off, (u64)dma_handle + run_off,
			       (u64)run_pa, off - run_off);
		phys_chunks++;
		run_off = off;
		run_pa = pa;
	}
	maps_len = n;
	return 0;
}

#define PINBUF_SHOW(name, fmt, val)					\
static ssize_t name##_show(struct device *d, struct device_attribute *a, \
			   char *buf)					\
{									\
	return sysfs_emit(buf, fmt "\n", val);				\
}									\
static DEVICE_ATTR_RO(name)

PINBUF_SHOW(dsp_addr, "0x%llx", dsp_addr);
PINBUF_SHOW(iova, "0x%llx", (u64)dma_handle);
PINBUF_SHOW(phys, "0x%llx", (u64)phys0);
PINBUF_SHOW(size, "0x%lx", size);
PINBUF_SHOW(cb, "%u", cb);
PINBUF_SHOW(phys_chunks, "%u", phys_chunks);
PINBUF_SHOW(coherent, "%d", dev_is_dma_coherent(cb_dev));
PINBUF_SHOW(contig, "%d", contig);

static ssize_t mappings_read(struct file *f, struct kobject *kobj,
			     struct bin_attribute *attr, char *buf,
			     loff_t pos, size_t count)
{
	return memory_read_from_buffer(buf, count, &pos, maps_txt, maps_len);
}
static BIN_ATTR_RO(mappings, 0);	/* size set once the text is built */

static struct attribute *pinbuf_attrs[] = {
	&dev_attr_dsp_addr.attr,
	&dev_attr_iova.attr,
	&dev_attr_phys.attr,
	&dev_attr_size.attr,
	&dev_attr_cb.attr,
	&dev_attr_phys_chunks.attr,
	&dev_attr_coherent.attr,
	&dev_attr_contig.attr,
	NULL,
};

static struct bin_attribute *pinbuf_bin_attrs[] = {
	&bin_attr_mappings,
	NULL,
};

static const struct attribute_group pinbuf_group = {
	.attrs     = pinbuf_attrs,
	.bin_attrs = pinbuf_bin_attrs,
};

static const struct attribute_group *pinbuf_groups[] = {
	&pinbuf_group,
	NULL,
};

static int pinbuf_mmap(struct file *f, struct vm_area_struct *vma)
{
	unsigned long len = vma->vm_end - vma->vm_start;

	if (vma->vm_pgoff || len > size)
		return -EINVAL;
	if (contig)
		return dma_mmap_pages(cb_dev, vma, len, pages);
	return dma_mmap_coherent(cb_dev, vma, cpu_va, dma_handle, len);
}

static void pinbuf_free(void)
{
	if (contig)
		dma_free_pages(cb_dev, size, pages, dma_handle, DMA_BIDIRECTIONAL);
	else
		dma_free_coherent(cb_dev, size, cpu_va, dma_handle);
}

static const struct file_operations pinbuf_fops = {
	.owner = THIS_MODULE,
	.mmap  = pinbuf_mmap,
};

static struct miscdevice pinbuf_misc = {
	.minor  = MISC_DYNAMIC_MINOR,
	.name   = "dsp_pinbuf",
	.fops   = &pinbuf_fops,
	.mode   = 0600,
	.groups = pinbuf_groups,
};

/* Runs on our own device, after the platform bus has set up its IOMMU. */
static int pinbuf_probe(struct platform_device *pdev)
{
	struct iommu_domain *dom;
	int err;

	cb_dev = &pdev->dev;

	/* dsp_addr carries the IOVA in its low 32 bits. */
	err = dma_set_mask_and_coherent(cb_dev, DMA_BIT_MASK(32));
	if (err)
		goto fail;

	dom = iommu_get_domain_for_dev(cb_dev);
	if (!dom || dom->type == IOMMU_DOMAIN_IDENTITY) {
		dev_err(cb_dev, "no translating IOMMU domain; refusing\n");
		err = -ENODEV;
		goto fail;
	}

	if (contig) {
		pages = dma_alloc_pages(cb_dev, size, &dma_handle,
					DMA_BIDIRECTIONAL, GFP_KERNEL);
		cpu_va = pages ? page_address(pages) : NULL;
	} else {
		cpu_va = dma_alloc_coherent(cb_dev, size, &dma_handle, GFP_KERNEL);
	}
	if (!cpu_va) {
		err = -ENOMEM;
		goto fail;
	}
	memset(cpu_va, 0, size);
	if (contig)	/* push the zeroes out for a non-coherent bank */
		dma_sync_single_for_device(cb_dev, dma_handle, size,
					   DMA_BIDIRECTIONAL);
	dsp_addr = ((u64)cb << 32) | (u64)dma_handle;

	err = build_mappings(dom);
	if (err)
		goto free_buf;
	bin_attr_mappings.size = maps_len;

	err = misc_register(&pinbuf_misc);
	if (err)
		goto free_maps;

	dev_info(cb_dev,
		 "%s %lu bytes, cb %u, iova 0x%llx, dsp_addr 0x%llx, phys 0x%llx (%u contiguous run%s), %scoherent%s\n",
		 contig ? "dma_alloc_pages" : "dma_alloc_coherent",
		 size, cb, (u64)dma_handle, dsp_addr, (u64)phys0, phys_chunks,
		 phys_chunks == 1 ? "" : "s",
		 dev_is_dma_coherent(cb_dev) ? "" : "non-",
		 we_populated ? "" : ", sharing the bank with FastRPC");
	return 0;

free_maps:
	kvfree(maps_txt);
free_buf:
	pinbuf_free();
fail:
	probe_err = err;
	cb_dev = NULL;
	return err;
}

static void pinbuf_remove(struct platform_device *pdev)
{
	misc_deregister(&pinbuf_misc);
	kvfree(maps_txt);
	pinbuf_free();
	cb_dev = NULL;
}

static struct platform_driver pinbuf_driver = {
	.probe      = pinbuf_probe,
	.remove_new = pinbuf_remove,
	.driver     = { .name = DRV_NAME },
};

static void pinbuf_unpopulate(void)
{
	if (we_populated)
		of_node_clear_flag(cb_np, OF_POPULATED);
	we_populated = false;
}

static int __init pinbuf_init(void)
{
	int err;

	if (cb > 15) {			/* QuRT's SID field is 4 bits */
		pr_err(DRV_NAME ": cb %u out of range\n", cb);
		return -EINVAL;
	}
	size = PAGE_ALIGN(size);
	if (!size)
		return -EINVAL;

	cb_np = find_cb_node(cb);
	if (!cb_np) {
		pr_err(DRV_NAME ": cdsp compute-cb@%u not in the device tree\n", cb);
		return -ENODEV;
	}

	err = platform_driver_register(&pinbuf_driver);
	if (err)
		goto put_node;

	cb_pdev = platform_device_alloc(DRV_NAME, cb);
	if (!cb_pdev) {
		err = -ENOMEM;
		goto unreg_drv;
	}
	/* platform_device_release() drops this reference. */
	device_set_node(&cb_pdev->dev, of_fwnode_handle(of_node_get(cb_np)));
	/*
	 * Without the override, the node's compatible would bind FastRPC's
	 * compute-cb driver to this device, and its probe expects a FastRPC
	 * parent.
	 */
#ifdef HAVE_DEVICE_SET_DRIVER_OVERRIDE
	err = device_set_driver_override(&cb_pdev->dev, DRV_NAME);
#else
	err = driver_set_override(&cb_pdev->dev, &cb_pdev->driver_override,
				  DRV_NAME, strlen(DRV_NAME));
#endif
	if (err)
		goto put_pdev;

	/* Keep FastRPC from creating its own device on this bank later. */
	we_populated = !of_node_test_and_set_flag(cb_np, OF_POPULATED);

	probe_err = -ENODEV;	/* stays if probe never runs (e.g. deferred) */
	err = platform_device_add(cb_pdev);
	if (err)
		goto unpopulate;
	if (!cb_dev) {
		err = probe_err;
		pr_err(DRV_NAME ": probe on compute-cb@%u failed: %d\n", cb, err);
		platform_device_unregister(cb_pdev);
		pinbuf_unpopulate();
		goto unreg_drv;
	}
	return 0;

unpopulate:
	pinbuf_unpopulate();
put_pdev:
	platform_device_put(cb_pdev);
unreg_drv:
	platform_driver_unregister(&pinbuf_driver);
put_node:
	of_node_put(cb_np);
	return err;
}

static void __exit pinbuf_exit(void)
{
	platform_device_unregister(cb_pdev);	/* runs pinbuf_remove */
	pinbuf_unpopulate();
	platform_driver_unregister(&pinbuf_driver);
	of_node_put(cb_np);
	pr_info(DRV_NAME ": freed\n");
}

module_init(pinbuf_init);
module_exit(pinbuf_exit);
MODULE_LICENSE("GPL");
MODULE_AUTHOR("Claude (Anthropic)");
MODULE_DESCRIPTION("Pin a buffer in a cDSP SMMU context bank and report its DSP address");
