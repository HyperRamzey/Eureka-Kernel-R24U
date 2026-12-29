/* drivers/misc/lowmemorykiller.c
 *
 * The lowmemorykiller driver lets user-space specify a set of memory thresholds
 * where processes with a range of oom_score_adj values will get killed. Specify
 * the minimum oom_score_adj values in
 * /sys/module/lowmemorykiller/parameters/adj and the number of free pages in
 * /sys/module/lowmemorykiller/parameters/minfree. Both files take a comma
 * separated list of numbers in ascending order.
 *
 * For example, write "0,8" to /sys/module/lowmemorykiller/parameters/adj and
 * "1024,4096" to /sys/module/lowmemorykiller/parameters/minfree to kill
 * processes with a oom_score_adj value of 8 or higher when the free memory
 * drops below 4096 pages and kill processes with a oom_score_adj value of 0 or
 * higher when the free memory drops below 1024 pages.
 *
 * The driver considers memory used for caches to be free, but if a large
 * percentage of the cached memory is locked this can be very inaccurate
 * and processes may not get killed until the normal oom killer is triggered.
 *
 * Copyright (C) 2007-2008 Google, Inc.
 *
 * This software is licensed under the terms of the GNU General Public
 * License version 2, as published by the Free Software Foundation, and
 * may be copied, distributed, and modified under those terms.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/init.h>
#include <linux/moduleparam.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/oom.h>
#include <linux/sched.h>
#include <linux/swap.h>
#include <linux/rcupdate.h>
#include <linux/profile.h>
#include <linux/notifier.h>
#include <linux/ratelimit.h>
#include <linux/circ_buf.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/poll.h>
#include <linux/jiffies.h>

#if defined(CONFIG_LMK_SKIP_KILL)
#include <linux/delay.h>
#endif

#define CREATE_TRACE_POINTS
#include "trace/lowmemorykiller.h"

static uint32_t lowmem_debug_level = 0;
static short lowmem_adj[6] = {
	0,
	1,
	6,
	12,
};
static int lowmem_adj_size = 4;
static int lowmem_minfree[6] = {
	3 * 512,	/* 6MB */
	2 * 1024,	/* 8MB */
	4 * 1024,	/* 16MB */
	16 * 1024,	/* 64MB */
};
static int lowmem_minfree_size = 4;
static uint32_t lowmem_lmkcount = 0;
static int lmkd_count;
static int lmkd_cricount;
/* lmk-bp: minimum spacing between consecutive kills.  Matches Android's
 * ro.lmk.kill_timeout_ms default (100 ms); the pacing only takes effect
 * together with the TASK_PFA_LMK_WAITING fix in lowmem_scan(). */
static unsigned int lowmem_kill_interval_ms = 100;

static DECLARE_WAIT_QUEUE_HEAD(event_wait);
static DEFINE_SPINLOCK(lmk_event_lock);
static struct circ_buf event_buffer;
#define MAX_BUFFERED_EVENTS 8
#define MAX_TASKNAME 128

struct lmk_event {
	char taskname[MAX_TASKNAME];
	pid_t pid;
	uid_t uid;
	pid_t group_leader_pid;
	unsigned long min_flt;
	unsigned long maj_flt;
	unsigned long rss_in_pages;
	short oom_score_adj;
	short min_score_adj;
	unsigned long long start_time;
	struct list_head list;
};

void handle_lmk_event(struct task_struct *selected, short min_score_adj)
{
	int head;
	int tail;
	struct lmk_event *events;
	struct lmk_event *event;
	int res;
	long rss_in_pages = -1;
	char taskname[MAX_TASKNAME];
	struct mm_struct *mm;
	kuid_t kuid;
	pid_t pid;
	pid_t group_leader_pid;
	unsigned long min_flt;
	unsigned long maj_flt;
	short oom_score_adj;
	unsigned long long start_time;

	if (!event_buffer.buf)
		return;

	/*
	 * Snapshot everything we need from `selected` up front, under
	 * rcu_read_lock(), before anything below can sleep.
	 *
	 * lowmem_scan() has already dropped its own rcu_read_lock() before
	 * calling us, and get_cmdline() below blocks on mmap_sem and on page
	 * faults.  Either of those is an RCU quiescent state, so during that
	 * call `selected` can run do_exit() -> exit_creds(), which sets
	 * selected->cred = NULL (kernel/cred.c), and can then be reaped and
	 * RCU-freed.  Reading selected->cred afterwards compiles to
	 * `ldr wN, [xM, #4]` on cred->uid (via task_uid()) and dereferences
	 * NULL: that is the oops that wedged the device, at
	 * handle_lmk_event+0xd8.
	 *
	 * exit_state is written by exit_notify(), which runs before
	 * exit_creds() and long before release_task() kfree()s signal_struct,
	 * so exit_state == 0 guarantees both pointers below are live.  A
	 * victim that has already started exiting keeps the task_struct fields
	 * (safe: the caller holds a reference) and gets honest fallbacks for
	 * the rest rather than a NULL dereference.
	 */
	rcu_read_lock();
	pid = selected->pid;
	min_flt = selected->min_flt;
	maj_flt = selected->maj_flt;
	start_time = nsec_to_clock_t(selected->real_start_time);
	group_leader_pid = selected->group_leader ?
			selected->group_leader->pid : -1;
	if (!selected->exit_state) {
		const struct cred *cred = __task_cred(selected);

		kuid = cred ? cred->uid : INVALID_UID;
		oom_score_adj = selected->signal ?
				selected->signal->oom_score_adj : min_score_adj;
	} else {
		kuid = INVALID_UID;
		oom_score_adj = min_score_adj;
	}
	strlcpy(taskname, selected->comm, MAX_TASKNAME);
	rcu_read_unlock();

	mm = get_task_mm(selected);

	if (mm) {
		rss_in_pages = get_mm_rss(mm);
		mmput(mm);
	}

	res = get_cmdline(selected, taskname, MAX_TASKNAME - 1);

	/* No valid process name means this is definitely not associated with a
	 * userspace activity.
	 */

	if (res <= 0 || res >= MAX_TASKNAME)
		return;

	taskname[res] = '\0';

	spin_lock(&lmk_event_lock);

	if (!event_buffer.buf) {
		spin_unlock(&lmk_event_lock);
		return;
	}

	head = event_buffer.head;
	tail = READ_ONCE(event_buffer.tail);

	/* Do not continue to log if no space remains in the buffer. */
	if (CIRC_SPACE(head, tail, MAX_BUFFERED_EVENTS) < 1) {
		spin_unlock(&lmk_event_lock);
		return;
	}

	events = (struct lmk_event *) event_buffer.buf;
	event = &events[head];

	memcpy(event->taskname, taskname, res + 1);

	event->pid = pid;
	event->uid = from_kuid_munged(current_user_ns(), kuid);
	event->group_leader_pid = group_leader_pid;
	event->min_flt = min_flt;
	event->maj_flt = maj_flt;
	event->oom_score_adj = oom_score_adj;
	event->start_time = start_time;
	event->rss_in_pages = rss_in_pages;
	event->min_score_adj = min_score_adj;

	event_buffer.head = (head + 1) & (MAX_BUFFERED_EVENTS - 1);

	spin_unlock(&lmk_event_lock);

	wake_up_interruptible(&event_wait);
}

static int lmk_event_show(struct seq_file *s, void *unused)
{
	struct lmk_event *events = (struct lmk_event *) event_buffer.buf;
	int head;
	int tail;
	struct lmk_event *event;

	spin_lock(&lmk_event_lock);

	if (!event_buffer.buf) {
		spin_unlock(&lmk_event_lock);
		return -ENOMEM;
	}

	head = event_buffer.head;
	tail = event_buffer.tail;

	if (head == tail) {
		spin_unlock(&lmk_event_lock);
		return -EAGAIN;
	}

	event = &events[tail];

	seq_printf(s, "%lu %lu %lu %lu %lu %lu %hd %hd %llu\n%s\n",
		(unsigned long) event->pid, (unsigned long) event->uid,
		(unsigned long) event->group_leader_pid, event->min_flt,
		event->maj_flt, event->rss_in_pages, event->oom_score_adj,
		event->min_score_adj, event->start_time, event->taskname);

	event_buffer.tail = (tail + 1) & (MAX_BUFFERED_EVENTS - 1);

	spin_unlock(&lmk_event_lock);
	return 0;
}

static unsigned int lmk_event_poll(struct file *file, poll_table *wait)
{
	int ret = 0;

	poll_wait(file, &event_wait, wait);
	spin_lock(&lmk_event_lock);
	if (event_buffer.head != event_buffer.tail)
		ret = POLLIN;
	spin_unlock(&lmk_event_lock);
	return ret;
}

static int lmk_event_open(struct inode *inode, struct file *file)
{
	return single_open(file, lmk_event_show, inode->i_private);
}

static const struct file_operations event_file_ops = {
	.open = lmk_event_open,
	.poll = lmk_event_poll,
	.read = seq_read
};

static void lmk_event_init(void)
{
	struct proc_dir_entry *entry;

	event_buffer.head = 0;
	event_buffer.tail = 0;
	event_buffer.buf = kmalloc(
		sizeof(struct lmk_event) * MAX_BUFFERED_EVENTS, GFP_KERNEL);
	if (!event_buffer.buf)
		return;
	entry = proc_create("lowmemorykiller", 0, NULL, &event_file_ops);
	if (!entry)
		pr_err("error creating kernel lmk event file\n");
}


static unsigned long lowmem_deathpending_timeout;

#define lowmem_print(level, x...)			\
	do {						\
		if (lowmem_debug_level >= (level))	\
			pr_info(x);			\
	} while (0)

static int test_task_flag(struct task_struct *p, int flag)
{
	struct task_struct *t = p;

	do {
		task_lock(t);
		if (test_tsk_thread_flag(t, flag)) {
			task_unlock(t);
			return 1;
		}
		task_unlock(t);
	} while_each_thread(p, t);

	return 0;
}

static void show_memory(void)
{
#define K(x) ((x) << (PAGE_SHIFT - 10))
	printk("Mem-Info:"
		" totalram_pages:%lukB"
		" free:%lukB"
		" active_anon:%lukB"
		" inactive_anon:%lukB"
		" active_file:%lukB"
		" inactive_file:%lukB"
		" unevictable:%lukB"
		" isolated(anon):%lukB"
		" isolated(file):%lukB"
		" dirty:%lukB"
		" writeback:%lukB"
		" mapped:%lukB"
		" shmem:%lukB"
		" slab_reclaimable:%lukB"
		" slab_unreclaimable:%lukB"
		" kernel_stack:%lukB"
		" pagetables:%lukB"
		" free_cma:%lukB"
		"\n",
		K(totalram_pages()),
		K(global_page_state(NR_FREE_PAGES)),
		K(global_page_state(NR_ACTIVE_ANON)),
		K(global_page_state(NR_INACTIVE_ANON)),
		K(global_page_state(NR_ACTIVE_FILE)),
		K(global_page_state(NR_INACTIVE_FILE)),
		K(global_page_state(NR_UNEVICTABLE)),
		K(global_page_state(NR_ISOLATED_ANON)),
		K(global_page_state(NR_ISOLATED_FILE)),
		K(global_page_state(NR_FILE_DIRTY)),
		K(global_page_state(NR_WRITEBACK)),
		K(global_page_state(NR_FILE_MAPPED)),
		K(global_page_state(NR_SHMEM)),
		K(global_page_state(NR_SLAB_RECLAIMABLE)),
		K(global_page_state(NR_SLAB_UNRECLAIMABLE)),
		K(global_page_state(NR_KERNEL_STACK)),
		K(global_page_state(NR_PAGETABLE)),
		K(global_page_state(NR_FREE_CMA_PAGES))
		);
#undef K
}

static unsigned long lowmem_count(struct shrinker *s,
				  struct shrink_control *sc)
{
	return global_page_state(NR_ACTIVE_ANON) +
		global_page_state(NR_ACTIVE_FILE) +
		global_page_state(NR_INACTIVE_ANON) +
		global_page_state(NR_INACTIVE_FILE);
}

#if defined(CONFIG_ZSWAP)
extern u64 zswap_pool_pages;
extern atomic_t zswap_stored_pages;
#endif

static unsigned long lowmem_scan(struct shrinker *s, struct shrink_control *sc)
{
	struct task_struct *tsk;
	struct task_struct *selected = NULL;
	unsigned long rem = 0;
	int tasksize;
	int i;
	short min_score_adj = OOM_SCORE_ADJ_MAX + 1;
	int minfree = 0;
	int selected_tasksize = 0;
	short selected_oom_score_adj;
	int array_size = ARRAY_SIZE(lowmem_adj);
	int other_free = global_page_state(NR_FREE_PAGES) - totalreserve_pages;
	int other_file = global_page_state(NR_FILE_PAGES) -
						global_page_state(NR_SHMEM) -
						global_page_state(NR_UNEVICTABLE) -
						total_swapcache_pages();
	unsigned long nr_cma_free = global_page_state(NR_FREE_CMA_PAGES);
	static DEFINE_RATELIMIT_STATE(lmk_rs, DEFAULT_RATELIMIT_INTERVAL, 1);
#if defined(CONFIG_ZSWAP)
	int zswap_stored_pages_temp;
	int swap_rss;
	int selected_swap_rss;
#endif

	if (!(sc->gfp_mask & __GFP_CMA))
		other_free -= nr_cma_free;

	if (lowmem_adj_size < array_size)
		array_size = lowmem_adj_size;
	if (lowmem_minfree_size < array_size)
		array_size = lowmem_minfree_size;
	for (i = 0; i < array_size; i++) {
		minfree = lowmem_minfree[i];
		if (other_free < minfree && other_file < minfree) {
			min_score_adj = lowmem_adj[i];
			break;
		}
	}

	lowmem_print(3, "lowmem_scan %lu, %x, ofree %d %d, ma %hd\n",
			sc->nr_to_scan, sc->gfp_mask, other_free,
			other_file, min_score_adj);

	if (min_score_adj == OOM_SCORE_ADJ_MAX + 1) {
		lowmem_print(5, "lowmem_scan %lu, %x, return 0\n",
			     sc->nr_to_scan, sc->gfp_mask);
		return SHRINK_STOP;
	}

	selected_oom_score_adj = min_score_adj;

	rcu_read_lock();
	for_each_process(tsk) {
		struct task_struct *p;
		short oom_score_adj;

		if (tsk->flags & PF_KTHREAD)
			continue;

#if defined(CONFIG_ARM) || defined(CONFIG_ARM64)
		if (test_task_flag(tsk, TIF_MEMALLOC))
			continue;
#endif
		p = find_lock_task_mm(tsk);
		if (!p)
			continue;

		/* lmk-bp: the death-pending gate above only ever matched OOM
		 * victims (TIF_MEMDIE comes from mark_oom_victim() alone) while
		 * this driver's own victims only carry TASK_PFA_LMK_WAITING -
		 * so the pacing never fired and kills burst: ~20 in 1.6 s during
		 * the camera-launch cascade.  Recognise our own victims too. */
		if (test_tsk_thread_flag(p, TIF_MEMDIE) || task_lmk_waiting(p)) {
			task_unlock(p);

		    if (time_before_eq(jiffies, lowmem_deathpending_timeout)) {
				rcu_read_unlock();
				return SHRINK_STOP;
			}

			continue;
		}
		if (p->state & TASK_UNINTERRUPTIBLE) {
			task_unlock(p);
			continue;
		}
		oom_score_adj = p->signal->oom_score_adj;
		if (oom_score_adj < min_score_adj) {
			task_unlock(p);
			continue;
		}

#if defined(CONFIG_LMK_SKIP_KILL)
		if (oom_score_adj == 200 &&
		    (!strncmp(p->group_leader->comm, ".android.chrome", 15) ||
			 !strncmp(p->group_leader->comm, "id.app.sbrowser", 15))) {
			task_unlock(p);
			continue;
		}
#endif

		tasksize = get_mm_rss(p->mm);
#if defined(CONFIG_ZSWAP)
		zswap_stored_pages_temp = atomic_read(&zswap_stored_pages);
		if (zswap_stored_pages_temp) {
			lowmem_print(3, "shown tasksize : %d\n", tasksize);
			swap_rss = (int)zswap_pool_pages
					* get_mm_counter(p->mm, MM_SWAPENTS)
					/ zswap_stored_pages_temp;
			tasksize += swap_rss;
			lowmem_print(3, "real tasksize : %d\n", tasksize);
		} else {
			swap_rss = 0;
		}
#endif
		task_unlock(p);
		if (tasksize <= 0)
			continue;
		if (same_thread_group(p, current))
			continue;
		if (selected) {
			if (oom_score_adj < selected_oom_score_adj)
				continue;
			if (oom_score_adj == selected_oom_score_adj &&
			    tasksize <= selected_tasksize)
				continue;
		}
		selected = p;
		selected_tasksize = tasksize;
#if defined(CONFIG_ZSWAP)
		selected_swap_rss = swap_rss;
#endif
		selected_oom_score_adj = oom_score_adj;
		lowmem_print(2, "select '%s' (%d), adj %hd, size %d, to kill\n",
			     p->comm, p->pid, oom_score_adj, tasksize);
	}
	if (selected) {
#if defined(CONFIG_ZSWAP)
		int orig_tasksize = selected_tasksize - selected_swap_rss;
#endif
		long cache_size = other_file * (long)(PAGE_SIZE / 1024);
		long cache_limit = minfree * (long)(PAGE_SIZE / 1024);
		long free = other_free * (long)(PAGE_SIZE / 1024);

		task_lock(selected);
		send_sig(SIGKILL, selected, 0);
		if (selected->mm)
			task_set_lmk_waiting(selected);
		task_unlock(selected);
		trace_lowmemory_kill(selected, cache_size, cache_limit, free);
		lowmem_print(1, "Killing '%s' (%d) (tgid %d), adj %hd,\n"
#if defined(CONFIG_ZSWAP)
					"   to free %ldkB (%ldKB %ldKB) on behalf of '%s' (%d) because\n"
#else
			        "   to free %ldkB on behalf of '%s' (%d) because\n"
#endif
			        "   cache %ldkB is below limit %ldkB for oom_score_adj %hd\n"
			        "   Free memory is %ldkB above reserved\n"
					"   GFP mask is %#x(%pGg)\n",
			     selected->comm, selected->pid, selected->tgid,
			     selected_oom_score_adj,
#if defined(CONFIG_ZSWAP)
			     selected_tasksize * (long)(PAGE_SIZE / 1024),
			     orig_tasksize * (long)(PAGE_SIZE / 1024),
			     selected_swap_rss * (long)(PAGE_SIZE / 1024),
#else
			     selected_tasksize * (long)(PAGE_SIZE / 1024),
#endif
			     current->comm, current->pid,
			     cache_size, cache_limit,
			     min_score_adj,
			     free,
			     sc->gfp_mask, &sc->gfp_mask);
		show_mem_extra_call_notifiers();
		show_memory();
		lowmem_deathpending_timeout =
			jiffies + msecs_to_jiffies(lowmem_kill_interval_ms);
		rem += selected_tasksize;
		lowmem_lmkcount++;
		if ((selected_oom_score_adj <= 100) && (__ratelimit(&lmk_rs)))
			dump_tasks(NULL, NULL);
	}

	lowmem_print(4, "lowmem_scan %lu, %x, return %lu\n",
		     sc->nr_to_scan, sc->gfp_mask, rem);

	/*
	 * Take a reference on the victim BEFORE dropping rcu_read_lock().
	 * handle_lmk_event() can sleep (get_cmdline() blocks on mmap_sem and
	 * on page faults), so it runs with no RCU protection of its own; with
	 * this reference `selected` cannot be reaped and RCU-freed out from
	 * under it.  The reference also keeps task_struct itself valid, which
	 * is what makes the RCU-protected snapshot in handle_lmk_event()
	 * meaningful.  cred, signal and group_leader are NOT covered by it -
	 * exit_creds() nulls cred and release_task() frees signal_struct
	 * independently - so handle_lmk_event() must still read those itself.
	 */
	if (selected)
		get_task_struct(selected);
	rcu_read_unlock();

	if (selected) {
		handle_lmk_event(selected, min_score_adj);
		put_task_struct(selected);
	}

	if (!rem)
		rem = SHRINK_STOP;
#if defined(CONFIG_LMK_SKIP_KILL)
	else {
		/* give the system time to free up the memory */
		msleep_interruptible(20);
	}
#endif

	return rem;
}

static struct shrinker lowmem_shrinker = {
	.scan_objects = lowmem_scan,
	.count_objects = lowmem_count,
	.seeks = DEFAULT_SEEKS * 16
};

static int __init lowmem_init(void)
{
	lmk_event_init();
	register_shrinker(&lowmem_shrinker);
	return 0;
}
device_initcall(lowmem_init);

#ifdef CONFIG_ANDROID_LOW_MEMORY_KILLER_AUTODETECT_OOM_ADJ_VALUES
static short lowmem_oom_adj_to_oom_score_adj(short oom_adj)
{
	if (oom_adj == OOM_ADJUST_MAX)
		return OOM_SCORE_ADJ_MAX;
	else
		return (oom_adj * OOM_SCORE_ADJ_MAX) / -OOM_DISABLE;
}

static void lowmem_autodetect_oom_adj_values(void)
{
	int i;
	short oom_adj;
	short oom_score_adj;
	int array_size = ARRAY_SIZE(lowmem_adj);

	if (lowmem_adj_size < array_size)
		array_size = lowmem_adj_size;

	if (array_size <= 0)
		return;

	oom_adj = lowmem_adj[array_size - 1];
	if (oom_adj > OOM_ADJUST_MAX)
		return;

	oom_score_adj = lowmem_oom_adj_to_oom_score_adj(oom_adj);
	if (oom_score_adj <= OOM_ADJUST_MAX)
		return;

	lowmem_print(1, "lowmem_shrink: convert oom_adj to oom_score_adj:\n");
	for (i = 0; i < array_size; i++) {
		oom_adj = lowmem_adj[i];
		oom_score_adj = lowmem_oom_adj_to_oom_score_adj(oom_adj);
		lowmem_adj[i] = oom_score_adj;
		lowmem_print(1, "oom_adj %d => oom_score_adj %d\n",
			     oom_adj, oom_score_adj);
	}
}

static int lowmem_adj_array_set(const char *val, const struct kernel_param *kp)
{
	int ret;

	ret = param_array_ops.set(val, kp);

	/* HACK: Autodetect oom_adj values in lowmem_adj array */
	lowmem_autodetect_oom_adj_values();

	return ret;
}

static int lowmem_adj_array_get(char *buffer, const struct kernel_param *kp)
{
	return param_array_ops.get(buffer, kp);
}

static void lowmem_adj_array_free(void *arg)
{
	param_array_ops.free(arg);
}

static struct kernel_param_ops lowmem_adj_array_ops = {
	.set = lowmem_adj_array_set,
	.get = lowmem_adj_array_get,
	.free = lowmem_adj_array_free,
};

static const struct kparam_array __param_arr_adj = {
	.max = ARRAY_SIZE(lowmem_adj),
	.num = &lowmem_adj_size,
	.ops = &param_ops_short,
	.elemsize = sizeof(lowmem_adj[0]),
	.elem = lowmem_adj,
};
#endif

/*
 * not really modular, but the easiest way to keep compat with existing
 * bootargs behaviour is to continue using module_param here.
 */
module_param_named(cost, lowmem_shrinker.seeks, int, S_IRUGO | S_IWUSR);
#ifdef CONFIG_ANDROID_LOW_MEMORY_KILLER_AUTODETECT_OOM_ADJ_VALUES
module_param_cb(adj, &lowmem_adj_array_ops,
		.arr = &__param_arr_adj,
		S_IRUGO | S_IWUSR);
__MODULE_PARM_TYPE(adj, "array of short");
#else
module_param_array_named(adj, lowmem_adj, short, &lowmem_adj_size,
			 S_IRUGO | S_IWUSR);
#endif
module_param_array_named(minfree, lowmem_minfree, uint, &lowmem_minfree_size,
			 S_IRUGO | S_IWUSR);
module_param_named(debug_level, lowmem_debug_level, uint, S_IRUGO | S_IWUSR);
module_param_named(lmkcount, lowmem_lmkcount, uint, S_IRUGO);
module_param_named(kill_interval_ms, lowmem_kill_interval_ms, uint, 0644);
module_param_named(lmkd_count, lmkd_count, int, 0644);
module_param_named(lmkd_cricount, lmkd_cricount, int, 0644);
