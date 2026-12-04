// SPDX-License-Identifier: GPL-2.0-only
/* Verify the task fields used by the module before publishing any interface.
 * Vendor task tails can grow without changing the inner ARM64 thread layout.
 * Read the running kernel's BTF; never select a tail by model name or release. */
#include <linux/types.h>
#include <uapi/linux/btf.h>
#include <linux/err.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/slab.h>
#include <linux/srcu.h>
#include <linux/bit_spinlock.h>
#include <linux/kthread.h>
#include <linux/wait_bit.h>
#include "nbdriver_cfi.h"
#include "nbdriver_ksym.h"
#include "nbdriver_log.h"
#include "nbdriver_task_layout.h"

unsigned long nbdriver_task_thread_offset = offsetof(struct task_struct, thread);
unsigned long nbdriver_signal_exec_update_offset =
	offsetof(struct signal_struct, exec_update_lock);

#ifdef CONFIG_ARM64_SME
static unsigned long sme_svcr_offset;
static bool sme_svcr_verified;
#endif

bool nbdriver_task_sme_state(u64 *svcr)
{
#ifdef CONFIG_ARM64_SME
	if (!sme_svcr_verified || !svcr)
		return false;
	*svcr = READ_ONCE(*(u64 *)((char *)nbdriver_task_thread(current) +
		sme_svcr_offset));
	return true;
#else
	return false;
#endif
}

struct btf;
static const struct btf *layout_btf;
static unsigned int delayed_work_size;
static unsigned long delayed_timer_offset;
static bool thread_work_backend;
static typeof(&kthread_create_on_node) work_kthread_create;
static typeof(&kthread_stop) work_kthread_stop;
static typeof(&kthread_should_stop) work_kthread_should_stop;
static typeof(&wake_up_process) work_wake_up_process;
static typeof(&out_of_line_wait_on_bit_timeout) work_wait_on_bit_timeout;
static typeof(&bit_wait_timeout) work_bit_wait_timeout;
static typeof(&wake_up_bit) work_wake_up_bit;
#define NBD_WORK_WAIT 0
#define NBD_WORK_LOCK 1
static s32 (*layout_find)(const struct btf *, const char *, u8);
static const struct btf_type *(*layout_type)(const struct btf *, u32);
static const char *(*layout_name)(const struct btf *, u32);

static noinline s32 NBDRIVER_NO_CFI find_type(const struct btf *btf, const char *name)
{
	return layout_find(btf, name, BTF_KIND_STRUCT);
}

static noinline const struct btf_type *NBDRIVER_NO_CFI
type_by_id(const struct btf *btf, u32 id)
{
	return layout_type(btf, id);
}

static noinline const char *NBDRIVER_NO_CFI
name_by_offset(const struct btf *btf, u32 offset)
{
	return layout_name(btf, offset);
}

static int member_offset(const struct btf *btf, const struct btf_type *type,
			 const char *name, unsigned long *offset)
{
	const struct btf_member *members;
	u32 count, i;
	bool found = false;

	if (!type || BTF_INFO_KIND(type->info) != BTF_KIND_STRUCT)
		return -EINVAL;
	count = BTF_INFO_VLEN(type->info);
	if (count > 4096 || type->size > 65536)
		return -E2BIG;
	members = (const struct btf_member *)(type + 1);
	for (i = 0; i < count; ++i) {
		const char *member = name_by_offset(btf, members[i].name_off);
		u32 bits = members[i].offset;
		if (!member || strcmp(member, name))
			continue;
		if (found || (BTF_INFO_KFLAG(type->info) && (bits >> 24)))
			return -EINVAL;
		if (BTF_INFO_KFLAG(type->info))
			bits &= 0xffffff;
		if ((bits & 7) || bits / 8 >= type->size)
			return -EINVAL;
		*offset = bits / 8;
		found = true;
	}
	return found ? 0 : -ENOENT;
}

struct layout_field { const char *name; unsigned long offset; };

static int verify_fields(const struct btf *btf, const struct btf_type *type,
			 const struct layout_field *fields, size_t count)
{
	size_t i;
	for (i = 0; i < count; ++i) {
		unsigned long actual = 0;
		int ret = member_offset(btf, type, fields[i].name, &actual);
		if (ret || actual != fields[i].offset) {
			nbd_err("stage=task_layout field=%s expected=%lu observed=%lu error=%d\n",
				fields[i].name, fields[i].offset, actual, ret);
			return -ELIBBAD;
		}
	}
	return 0;
}

/* signal_struct may have vendor fields before exec_update_lock. */
static int signal_layout_init(const struct btf *btf)
{
	const struct btf_type *signal, *lock;
	unsigned long offset = 0;
	s32 signal_id = find_type(btf, "signal_struct");
	s32 lock_id = find_type(btf, "rw_semaphore");
	int ret;

	if (signal_id <= 0 || lock_id <= 0)
		return -ELIBBAD;
	signal = type_by_id(btf, signal_id);
	lock = type_by_id(btf, lock_id);
	if (!signal || !lock || BTF_INFO_KIND(lock->info) != BTF_KIND_STRUCT ||
		!lock->size || lock->size > 65536)
		return -ELIBBAD;
	ret = member_offset(btf, signal, "exec_update_lock", &offset);
	if (ret || (offset & (__alignof__(struct rw_semaphore) - 1)) ||
		lock->size > signal->size - offset)
		return -ELIBBAD;
	nbdriver_signal_exec_update_offset = offset;
	nbd_info("stage=signal_layout source=kernel_btf status=verified exec_update_offset=%lu compiled_offset=%lu signal_size=%u lock_size=%u\n",
		offset, offsetof(struct signal_struct, exec_update_lock), signal->size, lock->size);
	return 0;
}

int nbdriver_task_layout_init(void)
{
	const struct btf **slot;
	const struct btf *btf;
	const struct btf_type *task_type, *thread_type;
	unsigned long offset = 0;
	s32 task_id, thread_id;
	const char *fallback_reason = NULL;
	int ret;
#define TASK_FIELD(name) { #name, offsetof(struct task_struct, name) }
	const struct layout_field task_fields[] = {
		TASK_FIELD(stack), TASK_FIELD(usage), TASK_FIELD(flags),
		TASK_FIELD(mm), TASK_FIELD(active_mm), TASK_FIELD(pid), TASK_FIELD(tgid),
		TASK_FIELD(group_leader), TASK_FIELD(start_time), TASK_FIELD(start_boottime),
		TASK_FIELD(real_cred), TASK_FIELD(cred), TASK_FIELD(comm),
		TASK_FIELD(files), TASK_FIELD(signal), TASK_FIELD(sighand),
		TASK_FIELD(blocked), TASK_FIELD(task_works), TASK_FIELD(alloc_lock),
	};
#undef TASK_FIELD
#define THREAD_FIELD(name) { #name, offsetof(struct thread_struct, name) }
	const struct layout_field thread_fields[] = {
		THREAD_FIELD(uw),
#ifdef CONFIG_ARM64_PTR_AUTH
		THREAD_FIELD(keys_user),
#endif
	};
#undef THREAD_FIELD

	slot = (const struct btf **)nbdriver_ksym_lookup_optional("btf_vmlinux");
	if (!slot) {
		fallback_reason = "btf_symbol_unavailable";
		goto fallback_no_btf;
	}
	btf = READ_ONCE(*slot);
	if (IS_ERR_OR_NULL(btf)) {
		fallback_reason = "btf_object_unavailable";
		goto fallback_no_btf;
	}
	layout_find = (void *)nbdriver_ksym_lookup_optional("btf_find_by_name_kind");
	layout_type = (void *)nbdriver_ksym_lookup_optional("btf_type_by_id");
	layout_name = (void *)nbdriver_ksym_lookup_optional("btf_name_by_offset");
	if (!layout_find || !layout_type || !layout_name) {
		fallback_reason = "btf_api_unavailable";
		goto fallback_no_btf;
	}
	task_id = find_type(btf, "task_struct");
	thread_id = find_type(btf, "thread_struct");
	if (task_id <= 0 || thread_id <= 0)
		return -ELIBBAD;
	task_type = type_by_id(btf, task_id);
	thread_type = type_by_id(btf, thread_id);
	if (!task_type || !thread_type || thread_type->size != sizeof(struct thread_struct))
		return -ELIBBAD;
	ret = verify_fields(btf, task_type, task_fields, ARRAY_SIZE(task_fields));
	if (!ret)
		ret = verify_fields(btf, thread_type, thread_fields, ARRAY_SIZE(thread_fields));
	if (!ret)
		ret = member_offset(btf, task_type, "thread", &offset);
	if (ret)
		return ret;
	if ((offset & (__alignof__(struct thread_struct) - 1)) ||
	    offset > task_type->size || sizeof(struct thread_struct) > task_type->size - offset)
		return -ELIBBAD;
	ret = signal_layout_init(btf);
	if (ret)
		return ret;
	nbdriver_task_thread_offset = offset;
	layout_btf = btf;
#ifdef CONFIG_ARM64_SME
	{
		unsigned long svcr_offset;
		if (!member_offset(btf, thread_type, "svcr", &svcr_offset) &&
			!(svcr_offset & (sizeof(u64) - 1)) &&
			svcr_offset <= thread_type->size &&
			sizeof(u64) <= thread_type->size - svcr_offset) {
			sme_svcr_offset = svcr_offset;
			sme_svcr_verified = true;
			nbd_info("stage=sme_layout status=verified svcr_offset=%lu\n", svcr_offset);
		}
	}
#endif
	nbd_info("stage=task_layout source=kernel_btf status=verified task_size=%u thread_offset=%lu compiled_offset=%lu\n",
		task_type->size, offset, offsetof(struct task_struct, thread));
	return 0;

fallback_no_btf:
	/* A missing BTF capability is the only normal fallback.  A present but
	 * inconsistent BTF object returns above and remains a hard failure: using
	 * build-time offsets for that kernel would turn a compatibility issue into
	 * memory corruption. */
	layout_btf = NULL;
	layout_find = NULL;
	layout_type = NULL;
	layout_name = NULL;
	nbdriver_task_thread_offset = offsetof(struct task_struct, thread);
	nbdriver_signal_exec_update_offset = offsetof(struct signal_struct, exec_update_lock);
#ifdef CONFIG_ARM64_SME
	sme_svcr_verified = false;
#endif
	nbd_warn("stage=task_layout normal=failed reason=%s fallback=no_btf\n", fallback_reason);
	return 0;
}

static int work_thread(void *argument);

static noinline struct task_struct *NBDRIVER_NO_CFI
work_create_thread(struct nbdriver_delayed_work *work)
{
	return work_kthread_create(work_thread, work, NUMA_NO_NODE, "nbdriver_work");
}

static noinline int NBDRIVER_NO_CFI work_stop_thread(struct task_struct *thread)
{
	return work_kthread_stop(thread);
}

static noinline bool NBDRIVER_NO_CFI work_should_stop(void)
{
	return work_kthread_should_stop();
}

static noinline void NBDRIVER_NO_CFI work_wake_thread(struct task_struct *thread)
{
	work_wake_up_process(thread);
}

static noinline int NBDRIVER_NO_CFI
work_wait_timeout(struct wait_bit_key *key, int mode)
{
	return work_bit_wait_timeout(key, mode);
}

/* The kernel prepares the task state before this callback. A concurrent stop
 * either passes this check or wakes that prepared state; it cannot be lost. */
static int work_wait_action(struct wait_bit_key *key, int mode)
{
	return work_should_stop() ? -EINTR : work_wait_timeout(key, mode);
}

static noinline void NBDRIVER_NO_CFI
work_wait_bit(struct nbdriver_delayed_work *work, unsigned long timeout)
{
	work_wait_on_bit_timeout(&work->state, NBD_WORK_WAIT,
		work_wait_action, TASK_UNINTERRUPTIBLE, timeout);
}

static noinline void NBDRIVER_NO_CFI
work_wake_bit(struct nbdriver_delayed_work *work)
{
	/* wake_up_bit uses waitqueue_active and requires a full barrier. */
	smp_mb();
	work_wake_up_bit(&work->state, NBD_WORK_WAIT);
}

static int work_thread(void *argument)
{
	struct nbdriver_delayed_work *work = argument;
	unsigned long timeout, now;

	while (!work_should_stop()) {
		bit_spin_lock(NBD_WORK_LOCK, &work->state);
		now = jiffies;
		if (!work->stopping && work->pending &&
		    time_after_eq(now, work->expires)) {
			work->pending = false;
			bit_spin_unlock(NBD_WORK_LOCK, &work->state);
			work->callback(NULL);
			continue;
		}
		timeout = !work->stopping && work->pending ?
			work->expires - now : MAX_JIFFY_OFFSET;
		/* Set under the same private lock used by queue/stop. The native
		 * wait-bit helper rechecks this bit after installing its waiter. */
		set_bit(NBD_WORK_WAIT, &work->state);
		bit_spin_unlock(NBD_WORK_LOCK, &work->state);
		work_wait_bit(work, timeout);
	}
	return 0;
}

static int work_thread_backend_init(void)
{
#define WORK_SYMBOL(field, name) do { \
	field = (void *)nbdriver_ksym_lookup_optional(name); \
	if (!field) { \
		nbd_err("stage=work_layout backend=kernel_thread missing=%s\n", name); \
		return -ENOENT; \
	} \
} while (0)
	WORK_SYMBOL(work_kthread_create, "kthread_create_on_node");
	WORK_SYMBOL(work_kthread_stop, "kthread_stop");
	WORK_SYMBOL(work_kthread_should_stop, "kthread_should_stop");
	WORK_SYMBOL(work_wake_up_process, "wake_up_process");
	WORK_SYMBOL(work_wait_on_bit_timeout, "out_of_line_wait_on_bit_timeout");
	WORK_SYMBOL(work_bit_wait_timeout, "bit_wait_timeout");
	WORK_SYMBOL(work_wake_up_bit, "wake_up_bit");
#undef WORK_SYMBOL
	thread_work_backend = true;
	nbd_info("stage=work_layout status=ready backend=kernel_thread reason=kernel_btf_unavailable native_objects=kernel_owned\n");
	return 0;
}

int nbdriver_work_layout_init(void)
{
	const struct btf_type *work, *timer, *delayed;
	unsigned long work_offset, timer_offset;
	s32 work_id, timer_id, delayed_id;
	int ret;
#define WORK_FIELD(name) { #name, offsetof(struct work_struct, name) }
	const struct layout_field work_fields[] = {
		WORK_FIELD(data), WORK_FIELD(entry), WORK_FIELD(func),
#ifdef CONFIG_LOCKDEP
		WORK_FIELD(lockdep_map),
#endif
	};
#undef WORK_FIELD
#define TIMER_FIELD(name) { #name, offsetof(struct timer_list, name) }
	const struct layout_field timer_fields[] = {
		TIMER_FIELD(entry), TIMER_FIELD(expires), TIMER_FIELD(function), TIMER_FIELD(flags),
#ifdef CONFIG_LOCKDEP
		TIMER_FIELD(lockdep_map),
#endif
	};
#undef TIMER_FIELD
	/* Missing BTF selects an object-layout-independent backend. Actual BTF
	 * mismatches still fail before touch/filter registration. */
	if (!layout_btf)
		return work_thread_backend_init();
	work_id = find_type(layout_btf, "work_struct");
	timer_id = find_type(layout_btf, "timer_list");
	delayed_id = find_type(layout_btf, "delayed_work");
	if (work_id <= 0 || timer_id <= 0 || delayed_id <= 0)
		return -ELIBBAD;
	work = type_by_id(layout_btf, work_id);
	timer = type_by_id(layout_btf, timer_id);
	delayed = type_by_id(layout_btf, delayed_id);
	if (!work || !timer || !delayed || work->size < sizeof(struct work_struct) ||
	    timer->size != sizeof(struct timer_list) || delayed->size > 4096)
		return -ELIBBAD;
	ret = verify_fields(layout_btf, work, work_fields, ARRAY_SIZE(work_fields));
	if (!ret)
		ret = verify_fields(layout_btf, timer, timer_fields, ARRAY_SIZE(timer_fields));
	if (!ret)
		ret = member_offset(layout_btf, delayed, "work", &work_offset);
	if (!ret)
		ret = member_offset(layout_btf, delayed, "timer", &timer_offset);
	if (ret)
		return ret;
	if (work_offset || timer_offset < work->size ||
	    (timer_offset & (__alignof__(struct timer_list) - 1)) ||
	    timer_offset > delayed->size || timer->size > delayed->size - timer_offset)
		return -ELIBBAD;
	delayed_work_size = delayed->size;
	delayed_timer_offset = timer_offset;
	nbd_info("stage=work_layout status=verified backend=kernel_btf work_size=%u delayed_size=%u timer_offset=%lu compiled_timer_offset=%lu\n",
		 work->size, delayed_work_size, delayed_timer_offset,
		 offsetof(struct delayed_work, timer));
	return 0;
}

int nbdriver_delayed_work_init(struct nbdriver_delayed_work *work, work_func_t callback)
{
	void *storage;
	struct timer_list *timer;
	struct task_struct *thread;
	if (!work || !callback || work->native || work->thread)
		return -EINVAL;
	work->state = 0;
	work->pending = false;
	work->stopping = false;
	work->callback = callback;
	if (thread_work_backend) {
		thread = work_create_thread(work);
		if (IS_ERR(thread))
			return PTR_ERR(thread);
		work->thread = thread;
		work_wake_thread(thread);
		return 0;
	}
	if (!delayed_work_size)
		return -EINVAL;
	storage = kzalloc(delayed_work_size, GFP_KERNEL);
	if (!storage)
		return -ENOMEM;
	/* Only the validated prefix is initialized inline. The kernel's timer
	 * callback and queue/cancel functions use their own native enclosing offsets. */
	INIT_WORK((struct work_struct *)storage, callback);
	timer = (struct timer_list *)((char *)storage + delayed_timer_offset);
	timer_setup(timer, delayed_work_timer_fn, TIMER_IRQSAFE);
	work->native = storage;
	return 0;
}

bool nbdriver_schedule_delayed_work(struct nbdriver_delayed_work *work, unsigned long delay)
{
	bool queued = false, wake = false;
	bit_spin_lock(NBD_WORK_LOCK, &work->state);
	if (!work->stopping) {
		if (work->native) {
			queued = schedule_delayed_work(work->native, delay);
		} else if (work->thread && !work->pending) {
			work->expires = jiffies + min(delay, (unsigned long)MAX_JIFFY_OFFSET);
			work->pending = true;
			clear_bit(NBD_WORK_WAIT, &work->state);
			queued = wake = true;
		}
	}
	bit_spin_unlock(NBD_WORK_LOCK, &work->state);
	if (wake)
		work_wake_bit(work);
	return queued;
}

void nbdriver_delayed_work_destroy(struct nbdriver_delayed_work *work)
{
	bit_spin_lock(NBD_WORK_LOCK, &work->state);
	work->stopping = true;
	work->pending = false;
	clear_bit(NBD_WORK_WAIT, &work->state);
	bit_spin_unlock(NBD_WORK_LOCK, &work->state);
	if (work->thread) {
		work_wake_bit(work);
		work_stop_thread(work->thread);
		work->thread = NULL;
	}
	if (work->native) {
		cancel_delayed_work_sync(work->native);
		kfree(work->native);
		work->native = NULL;
	}
}

/* Keep SRCU storage runtime-sized when BTF is available. No-BTF leaves this
 * optional backend disabled rather than guessing the kernel object size. */
int nbdriver_srcu_init(struct srcu_struct **result)
{
	const struct btf_type *type;
	struct srcu_struct *srcu;
	s32 id;
	int ret;

	if (!result || *result || !layout_btf)
		return -EOPNOTSUPP;
	id = find_type(layout_btf, "srcu_struct");
	if (id <= 0)
		return -ELIBBAD;
	type = type_by_id(layout_btf, id);
	if (!type || BTF_INFO_KIND(type->info) != BTF_KIND_STRUCT ||
		type->size < sizeof(void *) || type->size > 65536)
		return -ELIBBAD;
	srcu = kzalloc(type->size, GFP_KERNEL);
	if (!srcu)
		return -ENOMEM;
	ret = init_srcu_struct(srcu);
	if (ret) {
		kfree(srcu);
		return ret;
	}
	*result = srcu;
	nbd_info("stage=srcu_layout status=ready source=kernel_btf native_size=%u compiled_size=%zu\n",
		type->size, sizeof(struct srcu_struct));
	return 0;
}
