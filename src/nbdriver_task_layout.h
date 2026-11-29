/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef NBDRIVER_TASK_LAYOUT_H
#define NBDRIVER_TASK_LAYOUT_H

#include <linux/sched.h>
#include <linux/compat.h>
#include <linux/workqueue.h>
#include <asm/processor.h>

int nbdriver_task_layout_init(void);
int nbdriver_work_layout_init(void);
/* Kernel-owned work/timer offsets may include vendor tail fields. */
struct nbdriver_delayed_work { struct delayed_work *native; };
int nbdriver_delayed_work_init(struct nbdriver_delayed_work *work, work_func_t callback);
bool nbdriver_schedule_delayed_work(struct nbdriver_delayed_work *work, unsigned long delay);
void nbdriver_delayed_work_destroy(struct nbdriver_delayed_work *work);
extern unsigned long nbdriver_task_thread_offset;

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
