/* nv-linux.h -- in the place of NVIDIA's header of that name (and nv-time.h, nv-mm.h, nv-procfs.h): what UVM and
 * nv_uvm_interface.c take from it, over lx.h.  tools/nvidia/uvm.sh puts it before NVIDIA's own headers. */
#ifndef LX_NV_LINUX_H
#define LX_NV_LINUX_H
#include "lx.h"
#include "nvtypes.h"
#include "nvstatus.h"
#include "nvmisc.h"
#include "nvCpuUuid.h"
#include "nv.h"

/* what kind of kernel, as NVIDIA's conftest.sh would find it */
#define NV_FOR_EACH_SGTABLE_DMA_PAGE_PRESENT
#define NV_SG_DMA_PAGE_ITER_PRESENT
#define NV_PAGE_PGMAP_PRESENT
#define NV_VM_FAULT_T_IS_PRESENT
#define NV_LIST_IS_FIRST_PRESENT
#define NV_UVM_ENABLE 1

/* time */
#define nv_ktime_get_raw_ns() ktime_get_raw_ns()
#define nv_in_hardirq() in_interrupt()

/* memory */
#define NV_KMEM_CACHE_CREATE(name, type) kmem_cache_create(name, sizeof(type), 0, 0, NULL)
#define nv_kmem_cache_zalloc(c, f) kmem_cache_zalloc(c, f)
#define nv_kmem_cache_create(n, s, a) kmem_cache_create(n, s, a, 0, NULL)
#define NV_MAY_SLEEP() nv_may_sleep()
#define NV_INIT_MUTEX(m) sema_init(m, 1)
#define nv_numa_node_has_memory(n) ((n) == 0)
#define nv_vma_is_hugetlb(v) 0
#define NV_GET_DEV_PAGEMAP(p) NULL

/* a program's memory */
#define nv_mmap_read_lock(m) down_read(&(m)->mmap_lock)
#define nv_mmap_read_unlock(m) up_read(&(m)->mmap_lock)
#define nv_mmap_write_lock(m) down_write(&(m)->mmap_lock)
#define nv_mmap_write_unlock(m) up_write(&(m)->mmap_lock)
#define nv_mm_rwsem_is_locked(m) rwsem_is_locked(&(m)->mmap_lock)
#define nv_mmap_get_lock(m) (&(m)->mmap_lock)
#define nv_vm_flags_set(v, f) ((void)((v)->vm_flags |= (f)))
#define nv_vm_flags_clear(v, f) ((void)((v)->vm_flags &= ~(f)))
#define NV_PIN_USER_PAGES pin_user_pages
#define NV_GET_USER_PAGES get_user_pages
#define NV_PIN_USER_PAGES_REMOTE pin_user_pages_remote
#define NV_GET_USER_PAGES_REMOTE get_user_pages_remote
#define NV_UNPIN_USER_PAGE unpin_user_page

/* PCI */
#define NV_PCI_DOMAIN_NUMBER(d) 0
#define NV_PCI_BUS_NUMBER(d) ((d)->bus->number)
#define NV_PCI_DEVFN(d) ((d)->devfn)
#define NV_PCI_SLOT_NUMBER(d) PCI_SLOT((d)->devfn)
#define NV_GET_DOMAIN_BUS_AND_SLOT(d, b, f) pci_get_domain_bus_and_slot(d, b, f)
#define NV_PCI_RESOURCE_START(d, i) pci_resource_start(d, i)
#define NV_PCI_RESOURCE_SIZE(d, i) pci_resource_len(d, i)

#define nv_bar_index_to_os_bar_index(d, i) ((i) == NV_GPU_BAR_INDEX_REGS ? 0 : (i) == NV_GPU_BAR_INDEX_FB ? 1 : 3)

/* the core's stacks: ours lies in the call (nvdv_core.h) */
nvidia_stack_t *nv_stack(void);
#define nv_kmem_cache_alloc_stack(sp) ((*(sp) = nv_stack()) ? 0 : -ENOMEM)
#define nv_kmem_cache_free_stack(sp) ((void)(sp))

/* the card, for nv_uvm_interface.c (nvdv_uvm.c) */
struct pci_dev;
int nvidia_dev_get_uuid(const NvU8 *uuid, nvidia_stack_t *sp);
void nvidia_dev_put_uuid(const NvU8 *uuid, nvidia_stack_t *sp);
int nvidia_dev_get_pci_info(const NvU8 *uuid, struct pci_dev **d, NvU64 *from, NvU64 *to);
int nvidia_dev_block_gc6(const NvU8 *uuid, nvidia_stack_t *sp);
int nvidia_dev_unblock_gc6(const NvU8 *uuid, nvidia_stack_t *sp);
extern NvBool nv_ats_supported, nv_non_ats_device_present;
extern const NvU32 NVreg_EnableNUMA;
#define on_each_cpu(f, a, w) ((void)(f), nv_isr_wait()) /* there it waits for interrupts that are being handled */

/* /proc: nothing is made */
#define CONFIG_PROC_FS 1
#define NV_CREATE_PROC_DIR(n, p) ((struct proc_dir_entry *)8)
#define NV_CREATE_PROC_FILE(n, p, f, d) ((void)&lx_read_##f, (void)(d), (struct proc_dir_entry *)8)
#define NV_DEFINE_SINGLE_PROCFS_FILE_READ_ONLY(n, l) static int (*const lx_read_##n)(struct seq_file *, void *) __maybe_unused = nv_procfs_read_##n;
#define NV_DEFINE_SINGLE_PROCFS_FILE_READ_ONLY_WITHOUT_LOCK(n) NV_DEFINE_SINGLE_PROCFS_FILE_READ_ONLY(n, 0)
#define proc_remove(p) ((void)(p))
#define proc_symlink(n, p, t) ((struct proc_dir_entry *)8)
#endif
