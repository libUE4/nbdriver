/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef NBDRIVER_TASK_LAYOUT_H
#define NBDRIVER_TASK_LAYOUT_H

#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/compat.h>
#include <linux/workqueue.h>
#include <asm/processor.h>

int nbdriver_task_layout_init(void);
/* Only returns saved SME state after BTF proved its actual member offset. */
bool nbdriver_task_sme_state(u64 *svcr);
int nbdriver_work_layout_init(void);
/* Opaque native-sized SRCU; cleanup_srcu_struct() and kfree() after draining.
 * No-BTF callers must leave the dependent optional backend unavailable. */
struct srcu_struct;
int nbdriver_srcu_init(struct srcu_struct **result);
/* Callbacks must ignore their work argument: the no-BTF thread path passes NULL.
 * No native work, timer or waitqueue object is embedded in that path. */
struct nbdriver_delayed_work {
	struct delayed_work *native;
	struct task_struct *thread;
	work_func_t callback;
	unsigned long state, expires;
	bool pending, stopping;
};
int nbdriver_delayed_work_init(struct nbdriver_delayed_work *work, work_func_t callback);
bool nbdriver_schedule_delayed_work(struct nbdriver_delayed_work *work, unsigned long delay);
void nbdriver_delayed_work_destroy(struct nbdriver_delayed_work *work);
extern unsigned long nbdriver_task_thread_offset;
extern unsigned long nbdriver_signal_exec_update_offset;

/* Kernel rwsem helpers require the running kernel's enclosing-member offset. */
static inline struct rw_semaphore *nbdriver_task_exec_lock(struct task_struct *task)
{
	return (struct rw_semaphore *)((char *)READ_ONCE(task->signal) +
		nbdriver_signal_exec_update_offset);
}

static inline struct thread_struct *nbdriver_task_thread(struct task_struct *task)
{
	return (struct thread_struct *)((char *)task + nbdriver_task_thread_offset);
}

static inline unsigned long *nbdriver_task_user_tls(struct task_struct *task)
{
	/* Keep the architecture's native/compat TLS selection. Only the enclosing
	 * task's thread member may move; its inner layout is verified at startup. */
	return (unsigned long *)((char *)task_user_tls(task) +
		((long)nbdriver_task_thread_offset - (long)offsetof(struct task_struct, thread)));
}

#endif
