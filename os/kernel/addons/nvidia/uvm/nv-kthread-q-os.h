/* nv-kthread-q-os.h -- NVIDIA's work queue over our tasks (lx.c): one task a queue, which starts when there is work and
 * ends after a while without, since an add-on with a task of its own cannot be unloaded. */
#ifndef __NV_KTHREAD_QUEUE_OS_H__
#define __NV_KTHREAD_QUEUE_OS_H__
struct nv_kthread_q_item { struct nv_kthread_q_item *next; int queued; nv_q_func_t function_to_run; void *function_args; };
struct nv_kthread_q { struct nv_kthread_q_item *head, *tail; int running, busy, stop; char name[24]; unsigned long long done; void *q_kthread; };
#define NV_KTHREAD_NO_NODE (-1)
#endif
