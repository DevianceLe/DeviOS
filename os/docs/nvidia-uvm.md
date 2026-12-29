# NVIDIA's memory module (nvidia-uvm.ko)

CUDA needs two kernel modules: NVIDIA's core, which DeviOS runs as `nvidia.ko` ([nvidia.md](nvidia.md)), and UVM, the module for unified memory, which DeviOS
runs as `nvidia-uvm.ko`. This document is for developers who want to know how a Linux module that calls Linux directly runs inside DeviOS's kernel, and what
of it works.

**What works:** what ordinary CUDA programs ask of UVM: registering the card, address spaces and channels, external allocations, the semaphore pool, two or more
programs at once. **What does not:** managed memory (`cudaMallocManaged`): no migration between the card and the computer's memory, no page faults of the CPU.

## Using it

The start job loads `nvidia-uvm.ko` after the card has reached step 11; by hand it is `modload /usr/share/devios/nvidia/nvidia-uvm.ko`. It loads only while
NVIDIA's core is awake (step 7 or more), and the core does not stop while it is loaded. It makes `/dev/nvidia-uvm`.

`cat /proc/driver/nvidia/devios-uvm` shows the open files, blocks, pages and mappings, and the deepest stack a call has used. A program that asks for
managed memory is refused with a log line that names it and the call: `refused to NAME (pid N): UVM_MIGRATE ...`.

Build it after `nvidia.ko`, with the same settings: `bash tools/nvidia/uvm.sh` makes `build/nvidia/nvidia-uvm.ko` ([nvidia.md](nvidia.md), "Building the
add-ons").

## What CUDA programs ask of it

Watched under Linux, a CUDA program's calls to UVM are: `INITIALIZE`, `MM_INITIALIZE`, `PAGEABLE_MEM_ACCESS` (and `_ON_GPU`), `REGISTER_GPU`,
`REGISTER_GPU_VASPACE`, `REGISTER_CHANNEL`, `CREATE_EXTERNAL_RANGE` and `MAP_EXTERNAL_ALLOCATION` (dozens each), `ALLOC_SEMAPHORE_POOL` with one `mmap` of
2 MB, `VALIDATE_VA_RANGE`, `MAP_DYNAMIC_PARALLELISM_REGION`, `FREE`. No managed memory, no migration, no CPU page fault: under Linux that is UVM with
`uvm_disable_hmm=1` and `uvm_enable_va_space_mm=0`, so neither HMM nor MMU notifiers are needed, and DeviOS's build has neither. That list is what is
supported. A mapping that is not a semaphore pool is refused.

## How it is built

UVM is 118 files and about 136,000 lines of NVIDIA's C. Unlike the core it is not portable: it calls Linux's kernel functions directly. So it gets a small
Linux of DeviOS's own, and NVIDIA's files stay as they are. `tools/nvidia/uvm.sh` builds 86 of them with three parts of DeviOS's in
`kernel/addons/nvidia/uvm/`:

| File | What is in it |
|---|---|
| [`lx_plain.h`](../kernel/addons/nvidia/uvm/lx_plain.h), [`lx_plain.c`](../kernel/addons/nvidia/uvm/lx_plain.c) | types, bits, lists, trees, sorting: plain C that runs anywhere |
| [`lx.h`](../kernel/addons/nvidia/uvm/lx.h), [`nv-linux.h`](../kernel/addons/nvidia/uvm/nv-linux.h), [`nv-kthread-q-os.h`](../kernel/addons/nvidia/uvm/nv-kthread-q-os.h), [`lx.c`](../kernel/addons/nvidia/uvm/lx.c) | the small Linux: memory, pages, mappings, files, tasks; it knows nothing of DeviOS |
| [`uvmdv.h`](../kernel/addons/nvidia/uvm/uvmdv.h), [`uvmdv.c`](../kernel/addons/nvidia/uvm/uvmdv.c) | what that needs from DeviOS: the device `/dev/nvidia-uvm`, the work queues, the add-on itself |

NVIDIA's own bridge between UVM and the core (`nv_uvm_interface.c`, the `nvUvmInterface*` functions) goes into `nvidia.ko` with the same headers; what it asks
for is in [`nvdv_uvm.c`](../kernel/addons/nvidia/nvdv_uvm.c). UVM itself gets one patch, `tools/nvidia/uvm/rows.patch`: the pages of one request come in a row,
since DeviOS's kernel has no `vmap` that makes scattered pages look like one piece.

Left out: UVM's test files, HMM, ATS, dma-buf, peer cards, the tools' device.

Every way into UVM goes through the same guard as the core's (a time limit, and waits that give the CPU away). A crash or an endless loop in UVM ends that call
and puts the whole driver down, never the computer.

## The small Linux

About 60 Linux headers, most of them a few lines over what the core's layer has:

| Headers | In DeviOS |
|---|---|
| mutex, rwsem, semaphore, spinlock, wait, completion | the layer's locks; a wait gives the CPU away. The only new kind is the read/write lock with `downgrade_write` |
| atomic, bitops, bitmap, list, rbtree, radix-tree, sort, jhash, log2 | plain C, written anew |
| slab, vmalloc, gfp | the layer's `os_alloc_mem`; a `kmem_cache` is a size and a counter |
| kthread, workqueue, nv-kthread-q | DeviOS's queues; a queue is a task that ends when idle |
| nodemask, topology, cpumask, numa | one node, no choice of CPUs |
| dma-mapping, scatterlist | the DMA address is the physical address (x86 is coherent; no IOMMU may be translating, [nvidia.md](nvidia.md)) |
| fs, cdev, poll, uaccess | DeviOS's device-file operations and its copies to and from programs |
| mmu_notifier, hmm, migrate, memremap, iommu, memcontrol | empty: types only, and functions that answer an error |

**`struct page`** is the page itself: `struct page { char b[4096]; }`, its address the page's physical address (DeviOS maps memory 1:1). `page + 1`,
`page_to_pfn`, `page_address` and `virt_to_page` are then arithmetic without a table, and `get_page`/`put_page` are the kernel's page references. UVM reads only
two fields of its own from a page, both for HMM, which is out. `alloc_pages` with an order takes pages in a row; it may fail, and UVM then goes to smaller ones.

**`struct vm_area_struct`** is a small record made at an `mmap` of `/dev/nvidia-uvm`, in the list of its file, with the fields UVM reads (`vm_start`,
`vm_end`, `vm_pgoff`, `vm_flags`, `vm_file`, `vm_mm`, `vm_ops`, `vm_private_data`, `vm_page_prot`). It is not DeviOS's own mapping record. UVM demands that a
mapping's offset is its address, so the driver knows the address without being told.

**`struct mm_struct`** is the id of a program's memory and one read/write lock. `current->mm` is the caller's in an ioctl and an mmap, and 0 in a queue. The id
is looked up again at each use, so a program that is gone is never a stale pointer.

**`struct file`** has `private_data`, `f_mapping` and `f_op`, one for each open.

## How pages come and go

- **In:** `vm_insert_page` during an mmap only notes the page; the list goes back to the kernel as the answer to the mmap, and the Linux layer maps the pages
  with a reference on each.
- **Out:** `unmap_mapping_range` looks at each mapping of that file in the range, takes the program's own memory lock (its other threads may change its memory
  on another CPU), clears only the entries that still name UVM's pages, then shoots the TLBs down. A mapping that is empty after that becomes `PROT_NONE`: the
  addresses stay taken, and a program that still touches them gets `SIGSEGV` (Linux gives `SIGBUS`).
- **munmap by the program:** Linux tells the device, DeviOS does not, and UVM refuses to free a pool that is still mapped. So the driver looks before
  `UVM_FREE` and before a new mmap: as soon as one page is no longer UVM's, the mapping counts as closed. Under Linux too, UVM gives up the whole pool when a part
  of it is unmapped.
- **fork:** the child keeps its own references to the pages, which UVM does not know of. No page goes to somebody else too early, but such a child may still
  read an old pool (under Linux it has no such mapping).
- **The end of a program:** closing the file frees everything, as under Linux, whether the program's memory is torn down before or after.

## The card's faults and interrupts

UVM takes over the card's fault buffer at `REGISTER_GPU`. The first half of its interrupt work runs in the core's interrupt handler (one hook), the rest in its
queues. Without managed memory a fault of the card is a program's error, and UVM ends that program's channel. Its busy waits (`UVM_SPIN_LOOP`, `cond_resched`,
`cpu_relax`) give the CPU away.

## Managed memory, for later

A mapping of managed memory gets its pages at the first touch. DeviOS has a hook for that, used today by the Linux layer's file cache: a page that is not there
yet is answered "not yet", and the kernel then calls a fill function with no lock held, where UVM could bring the page back from the card. That hook would have
to ask the file whose page it is (a change in the add-on `linux`, not in the kernel's core). Pages would leave one by one, with a TLB shootdown each. A page
that is first read and later written (`page_mkwrite`) has no counterpart; it would be mapped writable at once.

## What NVIDIA's libraries look at

From the text inside `libcuda` 620.85.02 (that a name stands there does not mean that every program asks for it):

| | DeviOS has it | not there |
|---|---|---|
| the program | `/proc/self/` `exe`, `maps`, `stat`, `status`, `comm`, `task` | `/proc/self/` `cmdline`, `cgroup`, `fd`, `ns` |
| the computer | `/proc/cpuinfo`, `cmdline`, `modules`, `stat`; with the add-on `/proc/devices`, `/proc/sys/vm/mmap_min_addr` | `/proc/sys/kernel/modprobe`, `/proc/sys/kernel/yama/ptrace_scope` |
| devices | `/sys/bus/pci/devices` (`config`, `resourceN`, and with the add-on `numa_node`), node 0's CPUs, the size of memory blocks | `auto_online_blocks`, `/sys/class/iommu`, `/sys/kernel/iommu_groups`, `/sys/fs/cgroup` |
| the driver | `/proc/driver/nvidia/params` (and `version`), `/dev/nvidiactl`, `/dev/nvidia-uvm`, from step 11 `/dev/nvidia0`, `/sys/module/nvidia/initstate` | `/proc/driver/nvidia/gpus/`, `capabilities/`, `/dev/nvidia-caps`, `/dev/nvidia-uvm-tools`, `nvidia-modprobe`, `/etc/nvidia/` |

An add-on can offer any of the missing ones without a change of the kernel's core.

## Not known yet

- How long UVM holds a lock while it waits for the card's copy engine. Its locks are held across waits; DeviOS allows that, but a second program waits as long.
- How deep the stack goes with a card under load. Without a card the deepest call takes 7 KB (Linux gives 16 KB); the proc file shows it.
