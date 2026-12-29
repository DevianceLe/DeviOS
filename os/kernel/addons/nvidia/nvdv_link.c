// SPDX-License-Identifier: MIT
/* nvdv_link.c -- what the core's NVLink library asks for at every start, also for a card without NVLink; and the jumps
 * its compiler flags want (thunks: a plain jump, as in the rest of this kernel). */
#include "nvdv_core.h"

void *nvlink_malloc(NvU64 n) { void *p = 0; return os_alloc_mem(&p, n) == NV_OK ? p : 0; }
void nvlink_free(void *p) { os_free_mem(p); }
char *nvlink_strcpy(char *d, const char *s) { return os_string_copy(d, s); }
NvU64 nvlink_strlen(const char *s) { return strlen(s); }
int nvlink_strcmp(const char *a, const char *b) { return strcmp(a, b); }
void *nvlink_memcpy(void *d, const void *s, NvU64 n) { return memcpy(d, s, (size_t)n); }
void *nvlink_memset(void *d, int c, NvU64 n) { return memset(d, c, (size_t)n); }
void nvlink_assert(int ok) { if (!ok) NVLOG(KLOG_ERR, "a check in the NVLink part failed (%p)", __builtin_return_address(0)); }
void nvlink_sleep(unsigned ms) { os_delay(ms); }
NvU64 nvlink_get_platform_time(void) { return clock_ns(); }
void *nvlink_allocLock(void) { return os_alloc_semaphore(1); }
void nvlink_acquireLock(void *l) { os_acquire_semaphore(l); }
void nvlink_releaseLock(void *l) { os_release_semaphore(l); }
void nvlink_freeLock(void *l) { os_free_semaphore(l); }

#define THUNK(r) ".globl __x86_indirect_thunk_" #r "\n.type __x86_indirect_thunk_" #r ", @function\n__x86_indirect_thunk_" #r ": jmp *%" #r "\n"
__asm__ (".text\n" THUNK(rax) THUNK(rbx) THUNK(rcx) THUNK(rdx) THUNK(rsi) THUNK(rdi) THUNK(rbp) THUNK(r8) THUNK(r9) THUNK(r10)
         THUNK(r11) THUNK(r12) THUNK(r13) THUNK(r14) THUNK(r15));
