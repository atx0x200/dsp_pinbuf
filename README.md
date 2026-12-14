# dsp_pinbuf

A Linux kernel module that gives custom Qualcomm cDSP firmware a block of DDR
to work in. It allocates a buffer, maps it through one of the cDSP's SMMU
context banks, and reports the address the DSP uses to reach it. The buffer
stays mapped for as long as the module is loaded, whatever firmware the cDSP
is running, including firmware that never talks to FastRPC.

Linux can mmap the same buffer through `/dev/dsp_pinbuf`, so it doubles as a
shared-memory window between the application processor and the DSP.

## Why

The usual way to give the cDSP memory is FastRPC: a FastRPC session allocates
buffers and maps them into a context bank for the DSP. That only works while
the stock firmware is running and has opened FastRPC's glink channel. The
context-bank devices FastRPC creates (`compute-cb@N`) are destroyed when the
cDSP stops, and their SMMU mappings go with them.

Custom firmware (bare-metal code, experimental runtimes) usually doesn't speak
FastRPC, so with it there are no context-bank devices at all, and nowhere for
the firmware to put its data. `dsp_pinbuf` fills that gap: it owns a context
bank itself, independently of FastRPC and of the cDSP's state.

## How it works

The cDSP reaches DDR through the apps SMMU. The "physical" address in a DSP
TLB entry is really an SMMU I/O virtual address (IOVA) in one context bank,
with the bank's number in bits 32 and up:

```
dsp_addr = (cb << 32) | iova
```

This is the same address form the upstream FastRPC driver builds
(`drivers/misc/fastrpc.c`, `fastrpc_buf_alloc`: `buf->phys += (u64)sid << 32`).

At load time the module:

1. finds the `compute-cb@<cb>` node under the device-tree FastRPC node
   labelled `cdsp`;
2. creates its own platform device, `dsp_pinbuf.<cb>`, on that node. The
   platform bus then configures the node's `iommus` stream, which gives the
   device its own IOMMU group and DMA domain. It forces its own driver to bind
   to the device (driver override): otherwise FastRPC's context-bank driver
   would match the node's compatible string, and its probe expects a FastRPC
   parent;
3. marks the node as populated, so that if FastRPC comes up later it skips
   this bank. If FastRPC already has a device on the bank, the two share one
   IOMMU group (same stream ID), and so one domain;
4. allocates the buffer with `dma_alloc_coherent()`, or with
   `dma_alloc_pages()` when `contig=1` for one physically contiguous block,
   and limits it to 32-bit IOVAs;
5. exposes the addresses in sysfs and the buffer through `/dev/dsp_pinbuf`.

Nothing in remoteproc or FastRPC holds a reference to this device or domain,
so stopping, starting or swapping cDSP firmware leaves the buffer and its
mapping in place.

[KERNEL-API.md](KERNEL-API.md) walks through every kernel interface the
module uses, grouped by what it does, with prototypes.

## Build

Build it against the running kernel's headers:

```sh
make                      # KDIR defaults to /lib/modules/$(uname -r)/build
```

## Use

```sh
sudo insmod dsp_pinbuf.ko [cb=12] [size=0x100000] [contig=1]
cat /sys/class/misc/dsp_pinbuf/dsp_addr     # give this to the firmware
sudo rmmod dsp_pinbuf                       # frees the buffer
```

`make in` / `make out` load the module with `contig=1` and remove it.

| Parameter | Default | Meaning |
|---|---|---|
| `cb` | `12` | Context bank: the `reg` of a `compute-cb@N` node under the `cdsp` FastRPC node (0–15) |
| `size` | `0x100000` | Buffer size in bytes, rounded up to a page |
| `contig` | `0` | `1`: one physically contiguous block (`dma_alloc_pages`). `0`: `dma_alloc_coherent` |

All files in `/sys/class/misc/dsp_pinbuf/` are read-only:

| File | Contents |
|---|---|
| `dsp_addr` | `(cb << 32) \| iova`, the address for the DSP |
| `iova` | IOVA in the context bank |
| `phys` | DDR physical address of the first page |
| `size` | Buffer size in bytes |
| `cb` | Context bank |
| `phys_chunks` | Number of physically contiguous runs behind the IOVA range |
| `coherent` | `1` if the bank is IO-coherent (`dma-coherent` in the DT) |
| `contig` | `1` if allocated with `contig=1` |
| `mappings` | One line per contiguous run: `dsp_addr iova phys len`. Built once, at load time |

`/dev/dsp_pinbuf` (root only) can be mmap'd at offset 0, up to `size` bytes.
With `contig=1` on a non-coherent bank, the CPU mapping is cached: Linux-side
code must do the cache maintenance around DSP accesses itself.

### Example

On a QCS8300 board, with custom firmware running on the cDSP:

```
$ sudo insmod dsp_pinbuf.ko contig=1
dsp_pinbuf dsp_pinbuf.12: Adding to iommu group 16
dsp_pinbuf dsp_pinbuf.12: dma_alloc_pages 1048576 bytes, cb 12, iova 0xfff00000, dsp_addr 0xcfff00000, phys 0xeea00000 (1 contiguous run), coherent
$ cat /sys/class/misc/dsp_pinbuf/mappings
# dsp_addr       iova         phys           len
0xcfff00000      0xfff00000   0xeea00000     0x100000
```

The addresses can change from one boot or load to the next. Read `dsp_addr`
each time instead of hard-coding it.

## Choosing a context bank

The default, `cb=12`, is partly forced and partly a choice.

**Constraints:**

- The bank must have a `compute-cb@N` node under the `cdsp` FastRPC node,
  because the node's `iommus` property is what tells the SMMU which stream to
  translate. On QCS8300 those are banks 1–9, 11 and 12.
- The bank number travels in bits 32 and up of the DSP's address
  (`dsp_addr = (cb << 32) | iova`), so the module accepts only 0–15.

On QCS8300 the device tree gives each bank's stream ID as `0x19c0 | N`, so
the top nibble of the DSP's address appears to become the low nibble of the
SMMU stream ID. That's inferred from the DT pattern, and it's consistent with
firmware working through bank 12 at `0xc…` addresses.

**What sets bank 12 apart.** Each `iommus` entry is
`<smmu stream-id mask>`, where the mask lists stream-ID bits the SMMU ignores
when matching. From the live device tree on QCS8300 (`/sys/firmware/devicetree`):

| Banks | `iommus` | Streams matched |
|---|---|---|
| 1–4 | `<0x19cN 0x440>, <0x196N 0x400>` | up to 6 per bank, in two ID families |
| 5–9, 11 | `<0x19cN 0x400>` | 2: `0x19cN` and `0x15cN` |
| 12 | `<0x19cc 0x000>` | exactly 1: `0x19cc` |

Bank 12 is the only one with a zero mask. Only accesses carrying exactly
`0x19cc` reach a buffer mapped there: it's the most isolated bank. The flip
side: if firmware issues accesses with one of the masked bits set, bank 12
won't translate them. What those bits identify on the cDSP (other engines or
paths into memory) is unverified.

**What's a matter of taste:** banks 5–9 and 11 are described identically, and
any of them works the same way apart from the wider match. Avoid banks 1–4:
they have the most aliases, and the upstream FastRPC driver hands out the
first free bank, in probe order, so it uses them first.

To check another board, read the nodes from the live device tree:

```sh
sudo dtc -I dtb -O dts /sys/firmware/fdt 2>/dev/null | less   # search for compute-cb
```

## Workflow with custom firmware

1. Load `dsp_pinbuf`.
2. Start, or restart, the cDSP with your firmware. Find its remoteproc by
   name, because the `remoteprocN` numbers can change between boots:

   ```sh
   for r in /sys/class/remoteproc/remoteproc*; do
       [ "$(cat $r/name)" = 26300000.remoteproc ] && R=$r   # QCS8300 cDSP
   done
   echo stop  | sudo tee $R/state
   echo start | sudo tee $R/state
   ```

3. Give the firmware `dsp_addr`, and map it in the DSP's TLB.

The cDSP boots its firmware early, before you can load a module. If the
firmware touches the buffer at once, it will fault. Have it wait for a signal,
or restart the cDSP after `insmod`. Swap firmware as often as you like while
the module stays loaded. A reboot frees the buffer.

## Tested

On a Qualcomm QCS8300 board (cDSP `remoteproc@26300000`, Hexagon v75), with
Ubuntu kernel `6.8.0-1093-qcom`, context bank 12:

- loading the module while custom (non-FastRPC) firmware runs on the cDSP;
- a cDSP stop/start with the module loaded: the module and its device stayed
  in place, and the kernel logged no SMMU faults;
- custom firmware using the buffer.

Not tested yet:

- loading while the stock firmware has FastRPC running, where the module
  shares bank 12 with FastRPC's own device;
- other SoCs and kernels.

## Portability

- The driver override uses `device_set_driver_override()`. The kernel this was
  tested on carries it as a backport. On a kernel without it, set the
  override through `pdev->driver_override` instead (with
  `driver_set_override()`).
- The driver uses `.remove_new`. Newer kernels changed `.remove` to return
  `void` and then dropped `.remove_new`; on those, rename it to `.remove`.
- The DT layout (a FastRPC node with `label = "cdsp"`, and
  `qcom,fastrpc-compute-cb` children with `reg` and `iommus`) is the upstream
  binding, `Documentation/devicetree/bindings/misc/qcom,fastrpc.yaml`.

## Caveats

- While the module is loaded, the stock firmware's FastRPC can't use the
  chosen context bank. It uses the other banks.
- The secure world (TrustZone or the hypervisor) boots the cDSP. Whether it
  can disturb this stream's SMMU setup on some platforms hasn't been ruled
  out. Nothing like that has been seen on QCS8300.
- `/dev/dsp_pinbuf` gives raw access to memory the DSP can also write.
  Treat its contents as untrusted.

## Provenance

This module, and this README, were written by **Claude** (Anthropic's AI
model) at a user's direction, and tested on the board described above.

It is not derived from Qualcomm's proprietary SDK code. It follows the
conventions of the open-source Linux FastRPC driver, and uses only
standard kernel interfaces (platform devices, the DMA API, the IOMMU API):

- `drivers/misc/fastrpc.c` (GPL-2.0, upstream Linux): context-bank devices,
  the `(sid << 32) | iova` address form, and the allocation pattern in
  `fastrpc_buf_alloc`. No code was copied from it.
- `Documentation/devicetree/bindings/misc/qcom,fastrpc.yaml`: the DT nodes.

## License

GPL-2.0. See [LICENSE](LICENSE).
