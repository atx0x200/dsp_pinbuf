# Kernel APIs used by dsp_pinbuf

This is a guided tour of the kernel interfaces `dsp_pinbuf.c` uses to give a
DSP a block of memory, grouped by what they do. Read it alongside the source.

The prototypes are copied from the headers of the kernel the module was
developed on (`6.8.0-1093-qcom`, under
`/lib/modules/$(uname -r)/build/include/`). Other kernel versions can differ.
Always check your own kernel's headers. Where a "function" is really a
`static inline` or a macro, it says so, because that changes what you can
look up in `Module.symvers` or with a debugger.

## The big picture

```
   device tree                    platform bus                 DMA API + IOMMU
 ─────────────────────        ─────────────────────        ──────────────────────────
 find compute-cb@12   ──▶     create dsp_pinbuf.12  ──▶    probe():
 (of_* functions)             platform_device_add()          set 32-bit DMA mask
                                │                            dma_alloc_coherent() or
                                │ bus calls dma_configure:     dma_alloc_pages()
                                │ reads "iommus", attaches     → CPU pointer + IOVA
                                ▼ an SMMU domain             iommu_iova_to_phys()
                              our probe() runs               → report IOVA → phys runs
                                                                       │
                                                                       ▼
                                                  user space: sysfs files, mmap(/dev/dsp_pinbuf)
                                                  (misc device, dma_mmap_*)
```

The DSP's address for the buffer is `dsp_addr = (cb << 32) | iova`. The
upper bits select the SMMU context bank (the stream), the lower 32 bits are the
IOVA the DMA API handed back. That is why the DMA mask is 32 bits.

Groups:

1. [Finding the hardware in the device tree](#1-finding-the-hardware-in-the-device-tree)
2. [Creating a device that owns the SMMU stream](#2-creating-a-device-that-owns-the-smmu-stream)
3. [DMA constraints and coherency](#3-dma-constraints-and-coherency)
4. [Allocating memory and mapping it for the device](#4-allocating-memory-and-mapping-it-for-the-device)
5. [Cache maintenance](#5-cache-maintenance)
6. [Inspecting the IOMMU mapping](#6-inspecting-the-iommu-mapping)
7. [Mapping the buffer into user space](#7-mapping-the-buffer-into-user-space)
8. [Exposing it to user space: misc device and sysfs](#8-exposing-it-to-user-space-misc-device-and-sysfs)
9. [Small helpers](#9-small-helpers)

---

## 1. Finding the hardware in the device tree

The cDSP's context banks are described as `compute-cb@N` child nodes of a
FastRPC node labelled `cdsp`. The node carries `reg` (the bank number),
`iommus` (the SMMU stream ID) and, optionally, `dma-coherent`. Used in
`find_cb_node()` and `pinbuf_init()`.

`<linux/of.h>`:

```c
extern struct device_node *of_find_compatible_node(struct device_node *from,
	const char *type, const char *compat);
```
Iterates over all nodes with a given `compatible` (`"qcom,fastrpc"`). Pass the
previous result as `from` to continue. It drops the reference on `from` and
takes one on the node it returns.

```c
extern int of_property_read_string(const struct device_node *np,
				   const char *propname,
				   const char **out_string);
```
Reads a string property: here `label`, to pick the `cdsp` FastRPC node out of
the ADSP, GPDSP and cDSP ones. Returns 0 on success.

```c
#define for_each_child_of_node(parent, child) \
	for (child = of_get_next_child(parent, NULL); child != NULL; \
	     child = of_get_next_child(parent, child))
```
A macro. Each step holds a reference on `child`. If you `break` or `return`
out of the loop with `child`, that reference is now yours: `find_cb_node()`
returns it on purpose and releases it in `pinbuf_exit()`.

```c
extern int of_device_is_compatible(const struct device_node *device,
				   const char *);
```
Checks one node's `compatible` (`"qcom,fastrpc-compute-cb"`). Returns a
positive match score, or 0.

```c
static inline int of_property_read_u32(const struct device_node *np,
				       const char *propname,
				       u32 *out_value)
```
`static inline` (a wrapper around `of_property_read_u32_array`). Reads `reg`,
the context-bank number. Returns 0 on success.

```c
extern struct device_node *of_node_get(struct device_node *node);
extern void of_node_put(struct device_node *node);
```
Reference counting on DT nodes. Every node pointer you keep needs a reference.
The module holds one in `cb_np`, and gives a second to the platform device,
which drops it in `platform_device_release()`.

```c
static inline int of_node_test_and_set_flag(struct device_node *n,
					    unsigned long flag)
static inline void of_node_clear_flag(struct device_node *n, unsigned long flag)

#define OF_POPULATED		3 /* device already created */
```
Atomic flag operations on a node. `of_platform_populate()`, which FastRPC
uses to create its `compute-cb` devices, skips any node already marked
`OF_POPULATED`. Setting it reserves the bank for this module. Clearing it on
unload gives the bank back. The test-and-set return value tells the module
whether FastRPC already had a device there.

```c
#define of_fwnode_handle(node)						\
	({								\
		typeof(node) __of_fwnode_handle_node = (node);		\
	...
```
A macro. Converts a `struct device_node *` into the generic
`struct fwnode_handle *` that `device_set_node()` takes.

## 2. Creating a device that owns the SMMU stream

This group is what makes the buffer independent of FastRPC. The DMA API needs a
`struct device` whose IOMMU (SMMU) setup is done. The kernel does that setup
for a platform device that has a DT node with `iommus`, during the bind to a
driver: `really_probe()` calls the bus's `dma_configure` hook
(`platform_dma_configure` → `of_dma_configure`) **before** the driver's
`probe()`. So, by the time `pinbuf_probe()` runs, the device is in an IOMMU
group with a translating DMA domain for stream `0x19cc` (on QCS8300, bank 12).
Used in `pinbuf_init()` and `pinbuf_exit()`.

`<linux/platform_device.h>`:

```c
struct platform_driver {
	int (*probe)(struct platform_device *);
	...
	int (*remove)(struct platform_device *);
	void (*remove_new)(struct platform_device *);
	...
	struct device_driver driver;
	...
};

#define platform_driver_register(drv) \
	__platform_driver_register(drv, THIS_MODULE)
extern int __platform_driver_register(struct platform_driver *,
					struct module *);
extern void platform_driver_unregister(struct platform_driver *);
```
`platform_driver_register` is a macro that passes `THIS_MODULE`. The driver has
no `of_match_table`: it binds only to the device it creates itself, by
driver override (below). On this kernel `.remove_new` is the `void` version of
`.remove`. Newer kernels dropped it and made `.remove` return `void`.

```c
extern struct platform_device *platform_device_alloc(const char *name, int id);
extern int platform_device_add(struct platform_device *pdev);
extern void platform_device_put(struct platform_device *pdev);
extern void platform_device_unregister(struct platform_device *);
```
Two-step creation: `platform_device_alloc` makes an unregistered device named
`<name>.<id>` (here `dsp_pinbuf.12`), so it can be configured before
`platform_device_add` registers it. Registering is what triggers the
match-and-probe, synchronously. `platform_device_put` frees a device that was
never added; `platform_device_unregister` removes an added one, which calls
the driver's remove callback.

`<linux/device.h>`:

```c
void device_set_node(struct device *dev, struct fwnode_handle *fwnode);
```
Attaches the `compute-cb@12` DT node to the new device. That is all it takes
for the bus to find the node's `iommus` and `dma-coherent` properties later.

```c
int __device_set_driver_override(struct device *dev, const char *s, size_t len);
static inline int device_set_driver_override(struct device *dev, const char *s)
```
Forces the device to bind only to the driver named `s`. Without it, the node's
`compatible` would also match FastRPC's own `qcom,fastrpc-compute-cb` driver,
whose probe expects a FastRPC parent device. The kernel this was developed on
has this function as a backport. Older kernels set
`pdev->driver_override` with `driver_set_override()` instead.

## 3. DMA constraints and coherency

`<linux/dma-mapping.h>`:

```c
static inline int dma_set_mask_and_coherent(struct device *dev, u64 mask)

#define DMA_BIT_MASK(n)	(((n) == 64) ? ~0ULL : ((1ULL<<(n))-1))
```
`static inline`. Tells the DMA API which bus addresses this device can use,
for both streaming and coherent mappings. Behind an IOMMU, the "bus address"
is the IOVA, so `DMA_BIT_MASK(32)` keeps every IOVA below 4 GB, where it fits
the low 32 bits of `dsp_addr`. Returns 0, or `-EIO` if the mask can't be
supported. Called at the start of `pinbuf_probe()`.

`<linux/dma-map-ops.h>`:

```c
static inline bool dev_is_dma_coherent(struct device *dev)
{
	return dev->dma_coherent;
}
```
`static inline`. True if the device's DMA snoops the CPU caches. It comes from
the DT `dma-coherent` property (bank 12 on QCS8300 has it). It decides whether
the CPU side needs cache maintenance (group 5). Shown in sysfs as `coherent`.

## 4. Allocating memory and mapping it for the device

Each of these calls does two jobs at once: it gets memory, and it maps that
memory into the device's IOMMU domain, returning the IOVA in `*dma_handle`.
After the call, the SMMU translates `iova → phys` for this stream. The module
uses one pair or the other, chosen by the `contig` parameter (in
`pinbuf_probe()` and `pinbuf_free()`).

`<linux/dma-mapping.h>`:

```c
static inline void *dma_alloc_coherent(struct device *dev, size_t size,
		dma_addr_t *dma_handle, gfp_t gfp)

static inline void dma_free_coherent(struct device *dev, size_t size,
		void *cpu_addr, dma_addr_t dma_handle)
```
`static inline` wrappers around `dma_alloc_attrs()` / `dma_free_attrs()`.
Returns a CPU virtual address, with the IOVA in `*dma_handle`. The CPU mapping
is set up so the CPU and the device see the same data without explicit cache
maintenance: cached on a coherent device, uncached on a non-coherent one.
Behind an IOMMU the memory **need not be physically contiguous**, because
only the IOVA range has to be. The IOMMU path can gather separate physical
blocks and make them look contiguous to the device.

```c
struct page *dma_alloc_pages(struct device *dev, size_t size,
		dma_addr_t *dma_handle, enum dma_data_direction dir, gfp_t gfp);
void dma_free_pages(struct device *dev, size_t size, struct page *page,
		dma_addr_t dma_handle, enum dma_data_direction dir);
```
Returns `struct page *` for one physically contiguous block, mapped for the
device, with the IOVA in `*dma_handle`. The CPU uses the normal **cached**
kernel mapping of those pages, so on a non-coherent device the caller owns
cache maintenance (group 5). `dir` says which way data will move.

`<linux/dma-direction.h>`:

```c
enum dma_data_direction {
	DMA_BIDIRECTIONAL = 0,
	DMA_TO_DEVICE = 1,
	DMA_FROM_DEVICE = 2,
	DMA_NONE = 3,
};
```
The DSP both reads and writes the buffer, so the module uses
`DMA_BIDIRECTIONAL`.

`<linux/mm.h>`:

```c
#define page_address(page) lowmem_page_address(page)
static __always_inline void *lowmem_page_address(const struct page *page)
```
A macro on this arm64 kernel. Turns the `struct page *` from
`dma_alloc_pages` into a kernel virtual address in the linear map.

### Choosing between them

| | `dma_alloc_coherent` (`contig=0`) | `dma_alloc_pages` (`contig=1`) |
|---|---|---|
| Returns | CPU pointer | `struct page *` (use `page_address`) |
| Physical layout | may be several runs | one contiguous block |
| CPU mapping, non-coherent device | uncached, no maintenance needed | cached, caller syncs |
| Large sizes | easier: needs only an IOVA range | needs one free contiguous block (CMA or a high-order page) |

Measured on QCS8300, bank 12 (coherent), from `/sys/class/misc/dsp_pinbuf/mappings`:

- `contig=1`, 1 MB: 1 run, at phys `0xeea00000`.
- `contig=0`, 512 MB: 5 runs behind one IOVA range starting at `0xe0000000`:

  ```
  # dsp_addr       iova         phys           len
  0xce0000000      0xe0000000   0xae1200000    0x200000
  0xce0200000      0xe0200000   0xae2800000    0x200000
  0xce0400000      0xe0400000   0xadf800000    0x200000
  0xce0600000      0xe0600000   0xb1a800000    0x400000
  0xce0a00000      0xe0a00000   0xb27000000    0x1f600000
  ```

  The DSP sees one contiguous 512 MB range at `0xce0000000`. The SMMU stitches
  it together from five separate places in DDR.

## 5. Cache maintenance

`<linux/dma-mapping.h>`:

```c
void dma_sync_single_for_device(struct device *dev, dma_addr_t addr,
		size_t size, enum dma_data_direction dir);
void dma_sync_single_for_cpu(struct device *dev, dma_addr_t addr, size_t size,
		enum dma_data_direction dir);
```
Hand ownership of a buffer between the CPU and the device. `for_device`
writes CPU cache lines back to memory before the device reads. `for_cpu`
discards stale lines before the CPU reads what the device wrote. On a coherent
device both do (almost) nothing. The module calls `for_device` once in
`pinbuf_probe()`, after zeroing a `contig=1` buffer, so the zeroes reach DDR on
a non-coherent bank. `for_cpu` isn't called by the module: it's what a
Linux-side user of a `contig=1` buffer on a non-coherent bank would need, after
the DSP writes.

## 6. Inspecting the IOMMU mapping

These don't change anything: the module uses them to check its device setup
and to report where the buffer really is (in `pinbuf_probe()` and
`build_mappings()`).

`<linux/iommu.h>`:

```c
extern struct iommu_domain *iommu_get_domain_for_dev(struct device *dev);
```
The IOMMU domain (one set of page tables) the device is attached to, or NULL
if there's no IOMMU. The module refuses to run unless there is a domain that
translates: a domain of type `IOMMU_DOMAIN_IDENTITY` (`(__IOMMU_DOMAIN_PT)`,
passthrough) would make the "IOVA" a raw physical address.

```c
extern phys_addr_t iommu_iova_to_phys(struct iommu_domain *domain, dma_addr_t iova);
```
Walks the domain's page tables: which physical address does this IOVA reach?
`build_mappings()` calls it once per page across the buffer and merges
consecutive pages into the runs shown in `mappings` and counted in
`phys_chunks`. The text is built once, at load.

## 7. Mapping the buffer into user space

So that Linux programs can fill or read the buffer, `/dev/dsp_pinbuf`
implements `mmap`. The DMA API provides helpers that map a DMA buffer into a
process with the right memory attributes (cached or not) for that buffer.
Used in `pinbuf_mmap()`.

`<linux/fs.h>`, in `struct file_operations`:

```c
	int (*mmap) (struct file *, struct vm_area_struct *);
```
The driver's hook for `mmap(2)`. The `vm_area_struct` describes the user
range: `vm_start`, `vm_end`, and `vm_pgoff`, the file offset in pages. The
module accepts only offset 0 and at most `size` bytes.

`<linux/dma-mapping.h>`:

```c
#define dma_mmap_coherent(d, v, c, h, s) dma_mmap_attrs(d, v, c, h, s, 0)

int dma_mmap_attrs(struct device *dev, struct vm_area_struct *vma,
		void *cpu_addr, dma_addr_t dma_addr, size_t size,
		unsigned long attrs);
```
`dma_mmap_coherent` is a macro. It maps a buffer from `dma_alloc_coherent`
into the process, using the same memory attributes as the kernel's own
mapping. It needs both the CPU address and the IOVA, because together they
identify the allocation. It also handles buffers that are not physically
contiguous.

```c
int dma_mmap_pages(struct device *dev, struct vm_area_struct *vma,
		size_t size, struct page *page);
```
The counterpart for `dma_alloc_pages`: maps `size` bytes of the contiguous
block starting at `page` into the process, with a normal cached mapping.

## 8. Exposing it to user space: misc device and sysfs

`<linux/miscdevice.h>`:

```c
struct miscdevice  {
	int minor;
	const char *name;
	const struct file_operations *fops;
	struct list_head list;
	struct device *parent;
	struct device *this_device;
	const struct attribute_group **groups;
	const char *nodename;
	umode_t mode;
};

extern int misc_register(struct miscdevice *misc);
extern void misc_deregister(struct miscdevice *misc);
```
The simplest way to get a character device. `misc_register` creates
`/dev/<name>` with `mode` and a class device at `/sys/class/misc/<name>/`.
Any attribute `groups` appear there, so the sysfs files exist from the moment
the device does. Used in `pinbuf_probe()` and `pinbuf_remove()`.

`<linux/sysfs.h>`:

```c
int sysfs_emit(char *buf, const char *fmt, ...);
```
The way to format a sysfs `show()` result: it knows the buffer is one page
and won't overrun it. Each `PINBUF_SHOW()` attribute in the source is one
`sysfs_emit` call, declared with `DEVICE_ATTR_RO()`. `mappings` can be longer
than a page, so it's a binary attribute (`BIN_ATTR_RO()`) served with:

`<linux/string.h>`:

```c
extern ssize_t memory_read_from_buffer(void *to, size_t count, loff_t *ppos,
				       const void *from, size_t available);
```
Copies the part of an in-kernel buffer that a `read()` at `*ppos` asked for,
and advances `*ppos`. It does the offset and length arithmetic every `read`
handler needs.

## 9. Small helpers

```c
/* <linux/slab.h> */
static inline __alloc_size(1) void *kvmalloc(size_t size, gfp_t flags)
extern void kvfree(const void *addr);
```
Kernel memory that tries `kmalloc` first and falls back to `vmalloc` for large
sizes. The `mappings` text needs a line per page in the worst case. Free it
with `kvfree`.

```c
/* <linux/sprintf.h> */
__printf(3, 4) int scnprintf(char *buf, size_t size, const char *fmt, ...);
```
Like `snprintf`, but returns the number of characters actually written, so
appending with `n += scnprintf(buf + n, cap - n, …)` can't run past the end.

```c
/* <linux/mm.h> */
#define PAGE_ALIGN(addr) ALIGN(addr, PAGE_SIZE)
```
Rounds the `size` parameter up to whole pages, the unit that both the IOMMU
and `mmap` work in.

## Further reading (kernel source tree)

- `Documentation/core-api/dma-api.rst` and
  `Documentation/core-api/dma-api-howto.rst`: the DMA API, including
  `dma_alloc_pages` and the sync rules.
- `drivers/iommu/dma-iommu.c`: how the DMA API allocates and maps through an
  IOMMU, and why a coherent allocation can be physically scattered.
- `drivers/misc/fastrpc.c`: the upstream FastRPC driver this module follows.
  Compare `fastrpc_buf_alloc` with `pinbuf_probe`.
- `drivers/of/platform.c`: `of_platform_populate` and the `OF_POPULATED` flag.
