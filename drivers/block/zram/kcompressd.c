// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2024 MediaTek Inc.
 */

#include <linux/bio.h>
#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/freezer.h>
#include <linux/kernel.h>
#include <linux/kfifo.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/swap.h>
#include <linux/vmstat.h>

#include "kcompressd.h"

#define INIT_QUEUE_SIZE		4096
#define DEFAULT_NR_KCOMPRESSD	1

static atomic_t enable_kcompressd;
static unsigned int nr_kcompressd;
static unsigned int queue_size_per_kcompressd;
static struct kcompress *kcompress;
static struct proc_dir_entry *kcompressd_proc_entry;

enum run_state {
	KCOMPRESSD_NOT_STARTED = 0,
	KCOMPRESSD_RUNNING,
	KCOMPRESSD_SLEEPING,
};

struct kcompressd_para {
	wait_queue_head_t *kcompressd_wait;
	struct kfifo *write_fifo;
	atomic_t *running;
};

static struct kcompressd_para *kcompressd_para;

struct write_work {
	void *mem;
	struct bio *bio;
	compress_callback cb;
};

enum vm_kcomp_event_item {
	KCOMP_WRITE_SUCCESS_COUNT,
	KCOMP_WRITE_FAIL_COUNT,
	KCOMP_WRITE_SKIP_SHMEM_COUNT,
	NR_VM_KCOMP_EVENT_ITEMS
};

static const char * const vm_kcomp_event_text[NR_VM_KCOMP_EVENT_ITEMS] = {
	"kcomp_write_success_count",
	"kcomp_write_fail_count",
	"kcomp_write_skip_shmem_count",
};

struct vm_kcomp_event_state {
	unsigned long event[NR_VM_KCOMP_EVENT_ITEMS];
};
static DEFINE_PER_CPU(struct vm_kcomp_event_state, vm_kcomp_event_states) = {{0}};

static inline void count_vm_kcomp_events(enum vm_kcomp_event_item item, long delta)
{
	this_cpu_add(vm_kcomp_event_states.event[item], delta);
}

static inline void count_vm_kcomp_event(enum vm_kcomp_event_item item)
{
	count_vm_kcomp_events(item, 1);
}

static void all_vm_kcomp_events(unsigned long *ret)
{
	int cpu;
	int i;

	memset(ret, 0, NR_VM_KCOMP_EVENT_ITEMS * sizeof(unsigned long));

	cpus_read_lock();
	for_each_online_cpu(cpu) {
		struct vm_kcomp_event_state *this = &per_cpu(vm_kcomp_event_states,
							   cpu);

		for (i = 0; i < NR_VM_KCOMP_EVENT_ITEMS; i++)
			ret[i] += this->event[i];
	}
	cpus_read_unlock();
}

static int kcompressd_proc_stat_show(struct seq_file *s, void *v)
{
	int i;
	unsigned long events[NR_VM_KCOMP_EVENT_ITEMS];

	all_vm_kcomp_events(events);

	seq_printf(s, "enable_kcompressd %d\n", kcompressd_enabled());

	for (i = 0; i < NR_VM_KCOMP_EVENT_ITEMS; i++)
		seq_printf(s, "%s %lu\n", vm_kcomp_event_text[i], events[i]);

	return 0;
}

int kcompressd_enabled(void)
{
	return likely(atomic_read(&enable_kcompressd));
}

static void kcompressd_try_to_sleep(struct kcompressd_para *p)
{
	DEFINE_WAIT(wait);

	if (!kfifo_is_empty(p->write_fifo))
		return;

	if (freezing(current) || kthread_should_stop())
		return;

	atomic_set(p->running, KCOMPRESSD_SLEEPING);
	prepare_to_wait(p->kcompressd_wait, &wait, TASK_INTERRUPTIBLE);

	/*
	 * After a short check, go to sleep until woken up if the FIFO is
	 * still empty and we are not stopping.
	 */
	if (!kthread_should_stop() && kfifo_is_empty(p->write_fifo))
		schedule();

	finish_wait(p->kcompressd_wait, &wait);
	atomic_set(p->running, KCOMPRESSD_RUNNING);
}

static int kcompressd(void *para)
{
	struct task_struct *tsk = current;
	struct kcompressd_para *p = (struct kcompressd_para *)para;

	tsk->flags |= PF_MEMALLOC | PF_KSWAPD;
	set_freezable();

	while (!kthread_should_stop()) {
		bool ret;

		kcompressd_try_to_sleep(p);
		ret = try_to_freeze();
		if (kthread_should_stop())
			break;

		if (ret)
			continue;

		while (!kfifo_is_empty(p->write_fifo)) {
			struct write_work entry;

			if (sizeof(struct write_work) == kfifo_out(p->write_fifo,
						&entry, sizeof(struct write_work))) {
				entry.cb(entry.mem, entry.bio);
				bio_put(entry.bio);
				count_vm_kcomp_event(KCOMP_WRITE_SUCCESS_COUNT);
			}
		}

		if (!kthread_should_stop())
			usleep_range(1000, 2000);
	}

	tsk->flags &= ~(PF_MEMALLOC | PF_KSWAPD);
	atomic_set(p->running, KCOMPRESSD_NOT_STARTED);
	return 0;
}

static int init_write_queue(void)
{
	int i;
	unsigned int queue_len = queue_size_per_kcompressd * sizeof(struct write_work);

	for (i = 0; i < nr_kcompressd; i++) {
		if (kfifo_alloc(&kcompress[i].write_fifo, queue_len, GFP_KERNEL)) {
			pr_err("Failed to alloc kfifo %d\n", i);
			while (--i >= 0)
				kfifo_free(&kcompress[i].write_fifo);
			return -ENOMEM;
		}
	}
	return 0;
}

static void clean_bio_queue(int idx)
{
	struct write_work entry;

	while (sizeof(struct write_work) == kfifo_out(&kcompress[idx].write_fifo,
				&entry, sizeof(struct write_work))) {
		entry.cb(entry.mem, entry.bio);
		bio_put(entry.bio);
	}
	kfifo_free(&kcompress[idx].write_fifo);
}

static int kcompress_update(void)
{
	int i;
	int ret;

	kcompress = kvcalloc(nr_kcompressd, sizeof(struct kcompress), GFP_KERNEL);
	if (!kcompress)
		return -ENOMEM;

	kcompressd_para = kvcalloc(nr_kcompressd, sizeof(struct kcompressd_para),
				   GFP_KERNEL);
	if (!kcompressd_para) {
		kvfree(kcompress);
		kcompress = NULL;
		return -ENOMEM;
	}

	ret = init_write_queue();
	if (ret) {
		kvfree(kcompressd_para);
		kvfree(kcompress);
		kcompressd_para = NULL;
		kcompress = NULL;
		pr_err("Initialization of kcompressd FIFOs failed!\n");
		return ret;
	}

	for (i = 0; i < nr_kcompressd; i++) {
		init_waitqueue_head(&kcompress[i].kcompressd_wait);
		spin_lock_init(&kcompress[i].write_fifo_lock);
		kcompressd_para[i].kcompressd_wait = &kcompress[i].kcompressd_wait;
		kcompressd_para[i].write_fifo = &kcompress[i].write_fifo;
		kcompressd_para[i].running = &kcompress[i].running;
	}

	return 0;
}

static void stop_all_kcompressd_thread(void)
{
	int i;

	for (i = 0; i < nr_kcompressd; i++) {
		if (kcompress[i].kcompressd) {
			kthread_stop(kcompress[i].kcompressd);
			kcompress[i].kcompressd = NULL;
		}
		clean_bio_queue(i);
	}
}

static const struct kernel_param_ops param_ops_change_nr_kcompressd = {
	.set = NULL,
	.get = &param_get_uint,
	.free = NULL,
};

module_param_cb(nr_kcompressd, &param_ops_change_nr_kcompressd,
		&nr_kcompressd, 0444);
MODULE_PARM_DESC(nr_kcompressd, "Number of pre-created daemon for page compression");

static const struct kernel_param_ops param_ops_change_queue_size_per_kcompressd = {
	.set = NULL,
	.get = &param_get_uint,
	.free = NULL,
};

module_param_cb(queue_size_per_kcompressd, &param_ops_change_queue_size_per_kcompressd,
		&queue_size_per_kcompressd, 0444);
MODULE_PARM_DESC(queue_size_per_kcompressd,
		 "Size of queue for kcompressd");

int schedule_bio_write(void *mem, struct bio *bio, compress_callback cb)
{
	int i;
	long count;
	bool submit_success = false;
	size_t sz_work = sizeof(struct write_work);
	struct page *page;
	struct write_work entry = {
		.mem = mem,
		.bio = bio,
		.cb = cb,
	};

	if (unlikely(!atomic_read(&enable_kcompressd)))
		return -EBUSY;

	if (!nr_kcompressd || !current_is_kswapd() || !bio_has_data(bio))
		return -EBUSY;

	if (op_is_sync(bio->bi_opf))
		return -EBUSY;

	/*
	 * Exclude shmem pages whose swapcache deletion cleared page->mapping.
	 */
	page = bio->bi_io_vec->bv_page;
	if (!page->mapping) {
		count_vm_kcomp_event(KCOMP_WRITE_SKIP_SHMEM_COUNT);
		return -EBUSY;
	}

	bio_get(bio);
	count = bio_sectors(bio);
	count_vm_events(PGPGOUT, -count);

	for (i = 0; i < nr_kcompressd; i++) {
		submit_success =
			(kfifo_avail(&kcompress[i].write_fifo) >= sz_work) &&
			(sz_work == kfifo_in_spinlocked_noirqsave(&kcompress[i].write_fifo,
								  &entry, sz_work,
								  &kcompress[i].write_fifo_lock));

		if (submit_success) {
			switch (atomic_read(&kcompress[i].running)) {
			case KCOMPRESSD_NOT_STARTED:
				if (atomic_cmpxchg(&kcompress[i].running,
						   KCOMPRESSD_NOT_STARTED,
						   KCOMPRESSD_RUNNING) ==
				    KCOMPRESSD_NOT_STARTED) {
					kcompress[i].kcompressd = kthread_run(kcompressd,
							&kcompressd_para[i], "kcompressd:%d", i);
					if (IS_ERR(kcompress[i].kcompressd)) {
						atomic_set(&kcompress[i].running,
							   KCOMPRESSD_NOT_STARTED);
						kcompress[i].kcompressd = NULL;
						pr_warn("Failed to start kcompressd:%d\n", i);
						clean_bio_queue(i);
					}
				}
				break;
			case KCOMPRESSD_RUNNING:
				break;
			case KCOMPRESSD_SLEEPING:
				wake_up_interruptible(&kcompress[i].kcompressd_wait);
				break;
			default:
				break;
			}
			return 0;
		}
	}

	count_vm_events(PGPGOUT, count);
	bio_put(bio);
	count_vm_kcomp_event(KCOMP_WRITE_FAIL_COUNT);
	return -EBUSY;
}

bool should_fallback_to_submit_bio(struct page *page, unsigned int op)
{
	if (op_is_write(op)) {
		if (!page->mapping)
			return false;

		if (kcompressd_enabled() && current_is_kswapd())
			return true;
	}

	return false;
}

int kcompressd_init(void)
{
	int ret;

	nr_kcompressd = DEFAULT_NR_KCOMPRESSD;
	queue_size_per_kcompressd = INIT_QUEUE_SIZE;

	ret = kcompress_update();
	if (ret) {
		pr_err("Init kcompressd failed: %d\n", ret);
		return ret;
	}

	kcompressd_proc_entry = proc_create_single("kcompressd_debug", 0444,
						   NULL, kcompressd_proc_stat_show);

	atomic_set(&enable_kcompressd, 1);
	pr_info("kcompressd initialized\n");
	return 0;
}

void kcompressd_exit(void)
{
	if (!kcompressd_enabled())
		return;

	atomic_set(&enable_kcompressd, 0);
	proc_remove(kcompressd_proc_entry);
	kcompressd_proc_entry = NULL;

	stop_all_kcompressd_thread();

	kvfree(kcompress);
	kvfree(kcompressd_para);
	kcompress = NULL;
	kcompressd_para = NULL;
}
