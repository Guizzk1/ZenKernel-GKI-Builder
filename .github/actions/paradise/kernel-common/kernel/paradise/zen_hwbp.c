// SPDX-License-Identifier: GPL-2.0-only
/*
 * zen_hwbp.c - per-thread hardware breakpoints through the perf breakpoint
 * PMU (register_user_hw_breakpoint).
 *
 * One perf event is registered for each matching target thread and point.
 * Records are kept in a dense array per point (256 slots).  A hit looks up
 * the current PC in [0, records_cnt) and either updates that record or
 * appends a new one until the array is full; new PCs are ignored after that.
 * Each record accumulates hit_count and its mask controls which registers
 * are captured (READ) or written back (WRITE) on each hit.
 */
#include <linux/kernel.h>
#include <linux/errno.h>
#include <linux/err.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/pid.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/rcupdate.h>
#include <linux/thread_info.h>
#include <linux/string.h>
#include <linux/hw_breakpoint.h>
#include <linux/perf_event.h>
#include <asm/ptrace.h>
#include <uapi/linux/paradise_uapi.h>
#include "zen_common.h"

#ifdef CONFIG_ARM64
#include <asm/hw_breakpoint.h>
#include <asm/fpsimd.h>
#include <asm/cpufeature.h>
#include <asm/processor.h>
#endif

struct zen_hwbp_point {
	bool configured;
	struct paradise_bp_point_config cfg;
	struct perf_event **events;
	u32 n_events;
	struct paradise_bp_record *rec;
	u32 count;		/* valid records [0, count), dense */
};

static struct zen_hwbp_point g_hwbp[PARADISE_BP_MAX_POINTS];
static u32 g_hwbp_count;
static s32 g_hwbp_tgid;
static DEFINE_MUTEX(g_hwbp_lock);
static DEFINE_SPINLOCK(g_hwbp_data_lock);

static s32 zen_tgid_of_pid(pid_t pid)
{
	struct task_struct *t;
	s32 tgid;

	if (pid <= 0)
		return (s32)pid;
	t = zen_get_task(pid);
	if (!t)
		return (s32)pid;
	tgid = task_tgid_vnr(t);
	put_task_struct(t);
	return tgid;
}

static bool zen_hwbp_fp_supported(void)
{
#ifdef CONFIG_ARM64
	return system_supports_fpsimd() && !system_supports_sve();
#else
	return false;
#endif
}

static void zen_hwbp_default_mask(struct paradise_bp_record *r)
{
	int reg;

	/* The original module marks all 71 registers as READ (incl. index 1). */
	for (reg = 0; reg < PARADISE_REG_COUNT; reg++)
		PARADISE_BP_SET_MASK(r, reg, PARADISE_BP_OP_READ);
}

static void zen_hwbp_apply_mask(struct paradise_bp_record *r,
				struct pt_regs *regs)
{
	bool fp_ok = false;
	bool fp_write = false;
	int reg;

	/*
	 * The record may request FP registers.  Only touch FPSIMD state when
	 * the system has FPSIMD and no SVE (where the low 128 bits live in
	 * sve_state instead of fpsimd_state).
	 */
	if (zen_hwbp_fp_supported() && user_mode(regs)) {
		bool fp_requested = false;

		for (reg = PARADISE_REG_FPSR; reg <= PARADISE_REG_Q31; reg++) {
			if (PARADISE_BP_GET_MASK(r, reg)) {
				fp_requested = true;
				break;
			}
		}
		if (fp_requested) {
			/*
			 * Foreign state means the task's saved FP context
			 * already matches userspace; use it without taking
			 * the FPSIMD context.
			 */
			if (!test_thread_flag(TIF_FOREIGN_FPSTATE))
				fpsimd_preserve_current_state();
			fp_ok = true;
		}
	}

	for (reg = 0; reg < PARADISE_REG_COUNT; reg++) {
		u32 op = PARADISE_BP_GET_MASK(r, reg);

		if (!op || reg == PARADISE_REG_HIT_COUNT)
			continue;
		if (op != PARADISE_BP_OP_READ && op != PARADISE_BP_OP_WRITE)
			continue;

		if (reg == PARADISE_REG_PC) {
			if (op == PARADISE_BP_OP_READ)
				r->pc = regs->pc;
			else
				regs->pc = r->pc;
		} else if (reg == PARADISE_REG_LR) {
			if (op == PARADISE_BP_OP_READ)
				r->lr = regs->regs[30];
			else
				regs->regs[30] = r->lr;
		} else if (reg == PARADISE_REG_SP) {
			if (op == PARADISE_BP_OP_READ)
				r->sp = regs->sp;
			else
				regs->sp = r->sp;
		} else if (reg == PARADISE_REG_ORIG_X0) {
			if (op == PARADISE_BP_OP_READ)
				r->orig_x0 = regs->orig_x0;
			else
				regs->orig_x0 = r->orig_x0;
		} else if (reg == PARADISE_REG_SYSCALLNO) {
			if (op == PARADISE_BP_OP_READ) {
				r->syscallno = (s32)regs->syscallno;
				r->syscallno_padding = 0;
			} else {
				regs->syscallno = r->syscallno;
			}
		} else if (reg == PARADISE_REG_PSTATE) {
			if (op == PARADISE_BP_OP_READ)
				r->pstate = regs->pstate;
			else
				regs->pstate = r->pstate;
		} else if (reg >= PARADISE_REG_X0 && reg <= PARADISE_REG_X29) {
			u32 n = reg - PARADISE_REG_X0;

			if (op == PARADISE_BP_OP_READ)
				(&r->x0)[n] = regs->regs[n];
			else
				regs->regs[n] = (&r->x0)[n];
		} else if (reg == PARADISE_REG_FPSR) {
			if (fp_ok) {
#ifdef CONFIG_ARM64
				struct user_fpsimd_state *fp =
					&current->thread.uw.fpsimd_state;

				if (op == PARADISE_BP_OP_READ)
					r->fpsr = fp->fpsr;
				else {
					fp->fpsr = r->fpsr;
					fp_write = true;
				}
#endif
			}
		} else if (reg == PARADISE_REG_FPCR) {
			if (fp_ok) {
#ifdef CONFIG_ARM64
				struct user_fpsimd_state *fp =
					&current->thread.uw.fpsimd_state;

				if (op == PARADISE_BP_OP_READ)
					r->fpcr = fp->fpcr;
				else {
					fp->fpcr = r->fpcr;
					fp_write = true;
				}
#endif
			}
		} else if (reg >= PARADISE_REG_Q0 && reg <= PARADISE_REG_Q31) {
			if (fp_ok) {
#ifdef CONFIG_ARM64
				struct user_fpsimd_state *fp =
					&current->thread.uw.fpsimd_state;
				u32 qi = reg - PARADISE_REG_Q0;
				u8 *slot = (u8 *)&r->q0 + qi * 16;

				if (op == PARADISE_BP_OP_READ)
					memcpy(slot, &fp->vregs[qi], 16);
				else {
					memcpy(&fp->vregs[qi], slot, 16);
					fp_write = true;
				}
#endif
			}
		}
	}

	if (fp_write) {
#ifdef CONFIG_ARM64
		fpsimd_flush_task_state(current);
#endif
	}
}

/* Perf breakpoint overflow handler: runs in the context of the hitting task. */
static void zen_hwbp_trigger(struct perf_event *event,
			     struct perf_sample_data *data,
			     struct pt_regs *regs)
{
	struct zen_hwbp_point *p = event->overflow_handler_context;
	struct paradise_bp_record *r = NULL;
	u64 pc;
	unsigned long flags;
	u32 count, i, slot;

	if (!p || !regs || !user_mode(regs))
		return;

	pc = instruction_pointer(regs);
	spin_lock_irqsave(&g_hwbp_data_lock, flags);
	if (!p->configured || !p->rec) {
		spin_unlock_irqrestore(&g_hwbp_data_lock, flags);
		return;
	}

	count = min_t(u32, p->count, PARADISE_BP_MAX_RECORDS);
	for (i = 0; i < count; i++) {
		if (p->rec[i].pc == pc) {
			r = &p->rec[i];
			break;
		}
	}
	if (!r) {
		/* Full: ignore new PCs, as the original module does. */
		if (count >= PARADISE_BP_MAX_RECORDS) {
			spin_unlock_irqrestore(&g_hwbp_data_lock, flags);
			return;
		}
		slot = count;
		r = &p->rec[slot];
		memset(r, 0, sizeof(*r));
		zen_hwbp_default_mask(r);
		r->pc = pc;
		p->count = slot + 1;
	}

	r->hit_count++;
	zen_hwbp_apply_mask(r, regs);
	spin_unlock_irqrestore(&g_hwbp_data_lock, flags);
}

static int zen_hwbp_collect_threads(struct task_struct *anchor,
				    struct task_struct ***out,
				    u32 *out_n)
{
	struct task_struct *thr;
	struct task_struct **arr;
	u32 n = 0, i = 0;

	rcu_read_lock();
	for_each_thread(anchor, thr)
		n++;
	rcu_read_unlock();
	if (!n) {
		*out = NULL;
		*out_n = 0;
		return 0;
	}
	arr = kcalloc(n, sizeof(*arr), GFP_KERNEL);
	if (!arr)
		return -ENOMEM;
	rcu_read_lock();
	for_each_thread(anchor, thr) {
		if (i >= n)
			break;
		get_task_struct(thr);
		arr[i++] = thr;
	}
	rcu_read_unlock();
	*out = arr;
	*out_n = i;
	return 0;
}

static void zen_hwbp_put_threads(struct task_struct **arr, u32 n)
{
	u32 i;

	if (!arr)
		return;
	for (i = 0; i < n; i++) {
		if (arr[i])
			put_task_struct(arr[i]);
	}
	kfree(arr);
}

static bool zen_hwbp_scope_match(struct task_struct *thr,
				 struct task_struct *leader, u32 scope)
{
	if (scope == PARADISE_BP_MAIN_THREAD)
		return thr == leader;
	if (scope == PARADISE_BP_OTHER_THREADS)
		return thr != leader;
	return true;
}

/* Remove all installed events.  Must be called with g_hwbp_lock held. */
static void zen_hwbp_remove_all_locked(void)
{
	int i;
	u32 j;

	for (i = 0; i < PARADISE_BP_MAX_POINTS; i++) {
		struct zen_hwbp_point *p = &g_hwbp[i];
		unsigned long flags;

		/* Stop the overflow handler before touching the point. */
		spin_lock_irqsave(&g_hwbp_data_lock, flags);
		p->configured = false;
		spin_unlock_irqrestore(&g_hwbp_data_lock, flags);

		if (p->events) {
			for (j = 0; j < p->n_events; j++) {
				if (p->events[j])
					unregister_hw_breakpoint(p->events[j]);
			}
			kvfree(p->events);
			p->events = NULL;
		}
		p->n_events = 0;
		memset(&p->cfg, 0, sizeof(p->cfg));

		/*
		 * Clear the record state under the data lock.  The buffer itself
		 * is kept allocated so an in-flight handler can never observe a
		 * dangling pointer; a handler that acquires the lock after this
		 * point sees configured == false and bails out.
		 */
		if (p->rec) {
			spin_lock_irqsave(&g_hwbp_data_lock, flags);
			memset(p->rec, 0, PARADISE_BP_MAX_RECORDS *
			       sizeof(*p->rec));
			p->count = 0;
			spin_unlock_irqrestore(&g_hwbp_data_lock, flags);
		}
	}
	g_hwbp_count = 0;
	g_hwbp_tgid = 0;
}

static int zen_hwbp_prepare_point(int i)
{
	struct zen_hwbp_point *p = &g_hwbp[i];
	unsigned long flags;

	if (!p->rec) {
		p->rec = kvzalloc(PARADISE_BP_MAX_RECORDS *
				  sizeof(*p->rec), GFP_KERNEL);
		if (!p->rec)
			return -ENOMEM;
	}
	spin_lock_irqsave(&g_hwbp_data_lock, flags);
	memset(p->rec, 0, PARADISE_BP_MAX_RECORDS * sizeof(*p->rec));
	p->count = 0;
	p->configured = true;
	spin_unlock_irqrestore(&g_hwbp_data_lock, flags);
	return 0;
}

int zen_hwbp_set(struct zen_conn *c, struct paradise_bp_set_req *req)
{
	struct task_struct *t, *leader;
	struct task_struct **threads = NULL;
	u32 nthreads = 0;
	u32 nsel, i, j;
	s32 tgid;
	int err = 0;

	if (req->point_count < 1 || req->point_count > PARADISE_BP_MAX_POINTS)
		return -EINVAL;
	for (i = 0; i < req->point_count; i++) {
		struct paradise_bp_point_config *pc = &req->points[i];

		if (!pc->address)
			return -EINVAL;
		if (pc->type < PARADISE_BP_READ ||
		    pc->type > PARADISE_BP_EXECUTE)
			return -EINVAL;
		if (pc->length < 1 || pc->length > 8)
			return -EINVAL;
		if (pc->scope > PARADISE_BP_ALL_THREADS)
			return -EINVAL;
	}

	t = zen_get_task(c->target_pid);
	if (!t)
		return -ESRCH;
	leader = t->group_leader;
	get_task_struct(leader);

	err = zen_hwbp_collect_threads(t, &threads, &nthreads);
	if (err) {
		put_task_struct(leader);
		put_task_struct(t);
		return err;
	}
	tgid = task_tgid_vnr(t);
	for (i = 0; i < req->point_count; i++) {
		if (req->points[i].address >= TASK_SIZE_OF(t)) {
			zen_hwbp_put_threads(threads, nthreads);
			put_task_struct(leader);
			put_task_struct(t);
			return -EINVAL;
		}
	}

	mutex_lock(&g_hwbp_lock);
	zen_hwbp_remove_all_locked();

	for (i = 0; i < req->point_count && !err; i++) {
		struct zen_hwbp_point *p = &g_hwbp[i];
		struct perf_event_attr attr;

		p->cfg = req->points[i];
		err = zen_hwbp_prepare_point(i);
		if (err)
			break;

		hw_breakpoint_init(&attr);
		attr.bp_addr = req->points[i].address;
		attr.bp_type = req->points[i].type;
		attr.bp_len = req->points[i].length;
		attr.exclude_kernel = 1;

		nsel = 0;
		for (j = 0; j < nthreads; j++) {
			if (threads[j] &&
			    zen_hwbp_scope_match(threads[j], leader,
						 req->points[i].scope))
				nsel++;
		}
		if (nsel) {
			p->events = kcalloc(nsel, sizeof(*p->events),
					    GFP_KERNEL);
			if (!p->events) {
				err = -ENOMEM;
				break;
			}
		}
		p->n_events = 0;
		for (j = 0; j < nthreads; j++) {
			struct perf_event *ev;

			if (!threads[j] ||
			    !zen_hwbp_scope_match(threads[j], leader,
						  req->points[i].scope))
				continue;
			ev = register_user_hw_breakpoint(&attr,
							 zen_hwbp_trigger, p,
							 threads[j]);
			if (IS_ERR(ev)) {
				err = PTR_ERR(ev);
				break;
			}
			if (!ev) {
				err = -EOPNOTSUPP;
				break;
			}
			p->events[p->n_events++] = ev;
		}
		if (err)
			break;
	}

	if (err) {
		zen_hwbp_remove_all_locked();
	} else {
		g_hwbp_count = req->point_count;
		g_hwbp_tgid = tgid;
	}
	mutex_unlock(&g_hwbp_lock);

	zen_hwbp_put_threads(threads, nthreads);
	put_task_struct(leader);
	put_task_struct(t);
	return err;
}

static long do_set(struct file *file, struct paradise_bp_set_req __user *ur)
{
	struct zen_conn *c = zen_conn(file);
	struct paradise_bp_set_req req;

	if (copy_from_user(&req, ur, sizeof(req)))
		return -EFAULT;
	return zen_hwbp_set(c, &req);
}

static long do_remove(struct file *file)
{
	mutex_lock(&g_hwbp_lock);
	zen_hwbp_remove_all_locked();
	mutex_unlock(&g_hwbp_lock);
	return 0;
}

static long do_get_config(struct file *file,
			  struct paradise_bp_config __user *ur)
{
	struct zen_conn *c = zen_conn(file);
	struct paradise_bp_config o;
	u32 i;

	memset(&o, 0, sizeof(o));
#ifdef CONFIG_ARM64
	o.num_brps = (u64)get_num_brps();
	o.num_wrps = (u64)get_num_wrps();
#endif
	mutex_lock(&g_hwbp_lock);
	o.tgid = g_hwbp_count ? g_hwbp_tgid : zen_tgid_of_pid(c->target_pid);
	o.point_count = g_hwbp_count;
	for (i = 0; i < g_hwbp_count && i < PARADISE_BP_MAX_POINTS; i++)
		o.points[i] = g_hwbp[i].cfg;
	mutex_unlock(&g_hwbp_lock);
	return copy_to_user(ur, &o, sizeof(o)) ? -EFAULT : 0;
}

static long do_get_records(struct file *file,
			   struct paradise_bp_records_req __user *ur)
{
	struct paradise_bp_records_req r;
	struct zen_hwbp_point *p;
	struct paradise_bp_record *kb;
	unsigned long flags;
	u32 n, i, start, count;

	if (copy_from_user(&r, ur, sizeof(r)))
		return -EFAULT;
	if (!r.records || r.point_index >= PARADISE_BP_MAX_POINTS ||
	    r.start_index >= PARADISE_BP_MAX_RECORDS ||
	    r.capacity < 1 || r.capacity > PARADISE_BP_MAX_RECORDS)
		return -EINVAL;

	mutex_lock(&g_hwbp_lock);
	if (r.point_index >= g_hwbp_count || !g_hwbp[r.point_index].configured ||
	    !g_hwbp[r.point_index].rec) {
		mutex_unlock(&g_hwbp_lock);
		return -ENOENT;
	}
	p = &g_hwbp[r.point_index];
	spin_lock_irqsave(&g_hwbp_data_lock, flags);
	count = min_t(u32, p->count, PARADISE_BP_MAX_RECORDS);
	spin_unlock_irqrestore(&g_hwbp_data_lock, flags);
	if (r.start_index >= count) {
		mutex_unlock(&g_hwbp_lock);
		r.count_out = 0;
		return copy_to_user(ur, &r, sizeof(r)) ? -EFAULT : 0;
	}

	n = min_t(u32, r.capacity, count - r.start_index);
	kb = kvcalloc(n, sizeof(*kb), GFP_KERNEL);
	if (!kb) {
		mutex_unlock(&g_hwbp_lock);
		return -ENOMEM;
	}
	spin_lock_irqsave(&g_hwbp_data_lock, flags);
	start = r.start_index;
	for (i = 0; i < n; i++)
		memcpy(&kb[i], &p->rec[start + i], sizeof(kb[i]));
	spin_unlock_irqrestore(&g_hwbp_data_lock, flags);
	mutex_unlock(&g_hwbp_lock);

	if (copy_to_user((void __user *)(uintptr_t)r.records, kb,
			 n * sizeof(*kb))) {
		kvfree(kb);
		return -EFAULT;
	}
	kvfree(kb);
	r.count_out = n;
	return copy_to_user(ur, &r, sizeof(r)) ? -EFAULT : 0;
}

int zen_hwbp_set_record(u32 point_index, u32 record_index,
			const struct paradise_bp_record *rec)
{
	struct zen_hwbp_point *p;
	unsigned long flags;

	if (point_index >= PARADISE_BP_MAX_POINTS ||
	    record_index >= PARADISE_BP_MAX_RECORDS)
		return -EINVAL;

	mutex_lock(&g_hwbp_lock);
	if (point_index >= g_hwbp_count || !g_hwbp[point_index].configured ||
	    !g_hwbp[point_index].rec) {
		mutex_unlock(&g_hwbp_lock);
		return -ENOENT;
	}
	p = &g_hwbp[point_index];
	spin_lock_irqsave(&g_hwbp_data_lock, flags);
	memcpy(&p->rec[record_index], rec, sizeof(*rec));
	if (p->count <= record_index)
		p->count = record_index + 1;
	spin_unlock_irqrestore(&g_hwbp_data_lock, flags);
	mutex_unlock(&g_hwbp_lock);
	return 0;
}

static long do_set_record(struct file *file,
			  struct paradise_bp_set_record_req __user *ur)
{
	struct paradise_bp_set_record_req r;
	struct paradise_bp_record rec;

	if (copy_from_user(&r, ur, sizeof(r)))
		return -EFAULT;
	if (r.point_index >= PARADISE_BP_MAX_POINTS ||
	    r.record_index >= PARADISE_BP_MAX_RECORDS)
		return -EINVAL;
	if (!r.record)
		return -EINVAL;
	if (copy_from_user(&rec, (void __user *)(uintptr_t)r.record,
			   sizeof(rec)))
		return -EFAULT;
	return zen_hwbp_set_record(r.point_index, r.record_index, &rec);
}

int zen_hwbp_clear_records(s32 point_index)
{
	unsigned long flags;
	int i, from, to;

	if (point_index < -1 ||
	    point_index >= PARADISE_BP_MAX_POINTS)
		return -EINVAL;

	mutex_lock(&g_hwbp_lock);
	if (!g_hwbp_count) {
		mutex_unlock(&g_hwbp_lock);
		return -ENODEV;
	}
	from = (point_index < 0) ? 0 : point_index;
	to = (point_index < 0) ? PARADISE_BP_MAX_POINTS :
		point_index + 1;
	for (i = from; i < to; i++) {
		struct zen_hwbp_point *p = &g_hwbp[i];

		if (!p->rec)
			continue;
		spin_lock_irqsave(&g_hwbp_data_lock, flags);
		memset(p->rec, 0, PARADISE_BP_MAX_RECORDS *
		       sizeof(*p->rec));
		p->count = 0;
		spin_unlock_irqrestore(&g_hwbp_data_lock, flags);
	}
	mutex_unlock(&g_hwbp_lock);
	return 0;
}

static long do_clear_records(struct file *file,
			     struct paradise_bp_clear_req __user *ur)
{
	struct paradise_bp_clear_req r;

	if (copy_from_user(&r, ur, sizeof(r)))
		return -EFAULT;
	return zen_hwbp_clear_records(r.point_index);
}

long zen_hwbp_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	switch (_IOC_NR(cmd)) {
	case 0x10: return do_set(file, (void __user *)arg);
	case 0x11: return do_remove(file);
	case 0x12: return do_get_config(file, (void __user *)arg);
	case 0x13: return do_get_records(file, (void __user *)arg);
	case 0x14: return do_set_record(file, (void __user *)arg);
	case 0x15: return do_clear_records(file, (void __user *)arg);
	default:   return -ENOTTY;
	}
}
