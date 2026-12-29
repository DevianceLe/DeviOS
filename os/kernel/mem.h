/* mem.h -- physical memory: the E820 map, the kernel's identity-mapped page
 * tables, and the RAM arenas.
 *
 * Layout (see the table in linker.ld):
 *   low arena   __free_ram_start .. end of that E820 usable region (< 4 GiB):
 *               kalloc, 16-byte aligned (no ring-3 program
 *               uses it any more; loader.c's mark/release is gone).
 *   high arena  RAM from 4 GiB to the top (when there is any): kalloc_big,
 *               4 KiB aligned, kernel only, never freed. */
#ifndef MEM_H
#define MEM_H
#include <stdint.h>

/* The block stage 2 (anim.asm) leaves below 1 MiB: uint32 count, uint32
 * magic, then `count` 24-byte BIOS entries (uint64 base, uint64 length,
 * uint32 type, uint32 ACPI 3.0 attributes). */
#define E820_BLOCK   0xA000
#define E820_MAGIC   0x30323845      /* "E820" */
#define E820_MAX     128

/* E820 entry types */
#define E820_USABLE  1
#define E820_ACPI    3
#define E820_NVS     4

/* Read the E820 map, build and load the final page tables, set up the
 * arenas.  The boot CPU calls it first thing in kern_main. */
void mem_init(void);

/* Per-CPU memory setup (the PAT MSR, which makes the framebuffer
 * write-combining).  mem_init does the boot CPU; ap_main calls it on
 * every other CPU. */
void mem_cpu_init(void);

/* Low arena: size bytes, 16-byte aligned, below 4 GiB; 0 when the arena is
 * exhausted.  Never given back. */
void *kalloc(uint32_t size);

/* Kernel-only memory, 4 KiB aligned, from RAM above 4 GiB when there is any
 * (else from the top of the low arena).
 * Never freed.  Contents are undefined.  0 when there is not enough. */
void *kalloc_big(uint64_t size);

/* kalloc_big with a power-of-two alignment (the gap is wasted);
 * kalloc_big and this may run on any CPU (a spinlock).  0 when short. */
void *kalloc_big_aligned(uint64_t size, uint64_t align);
/* bytes the arenas can still hand out (low + high), and the end of
 * the identity map. */
uint64_t mem_arena_free(void);
/* sweep3: [base, base + len) comes back from vm.c's frame pool (whole free chunks) for kalloc_big; 0 taken, -1 not
 * (no room to note it).  vm_heap_room (vm.c): the heap's grow found the arenas short: the pool gives back a run of
 * free chunks of at least bytes if it can spare one; 1 when it did */
int mem_give_back(uint64_t base, uint64_t len);
int vm_heap_room(uint64_t bytes);
uint64_t mem_top(void);
uint64_t mem_fb_high(void);     /* image-root (fbinfo.h): the picture's memory above 4 GiB, mapped for the kernel; 0: none */

/* Usable RAM per E820, in MB. */
uint32_t mem_total_mb(void);

#endif
