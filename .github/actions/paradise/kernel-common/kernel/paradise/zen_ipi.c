// SPDX-License-Identifier: GPL-2.0-only
/*
 * zen_ipi.c - cross-CPU user register access (smp_call_function_single) and
 * periodic sampler.  Registers are read/written on the CPU where the target
 * task runs; the sampler uses an asynchronous preallocated CSD so the timer
 * callback can run from hardirq context and naturally coalesces triggers.
 */
#include <linux/kernel.h>
#include <linux/errno.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/smp.h>
#include <linux/hrtimer.h>
#include <linux/ktime.h>
#include <linux/timekeeping.h>
#include <linux/uaccess.h>
#include <linux/pid.h>
#include <linux/prandom.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/thread_info.h>
#include <linux/string.h>
#include <asm/barrier.h>
#include <uapi/linux/paradise_uapi.h>
#include "zen_common.h"

#ifdef CONFIG_ARM64
#include <asm/ptrace.h>
#include <asm/processor.h>
#include <asm/fpsimd.h>
#include <asm/cpufeature.h>
#endif

#ifdef CONFIG_ARM64

enum zen_ipi_mode {
	ZEN_IPI_READ = 0,
	ZEN_IPI_WRITE_REG,
	ZEN_IPI_WRITE_PC,
	ZEN_IPI_WRITE_QREG,
};

struct zen_ipi_job {
	struct task_struct *target;
	struct paradise_ipi_regs regs;
	u8 q[32][16];
	u32 fpsr;
	u32 fpcr;
	u64 timestamp_ns;
	bool fp;
	bool fp_ok;
	bool mine;
	enum zen_ipi_mode mode;
	u32 reg_idx;
	u64 wr_val;
	u8 qval[16];
};

static void zen_dump(void *info)
{
	struct zen_ipi_job *j = info;
	struct pt_regs *regs;
	int i;

	if (current != j->target)
		return;
	regs = task_pt_regs(current);
	if (!user_mode(regs))
		return;

	for (i = 0; i < 31; i++)
		j->regs.x[i] = regs->regs[i];
	j->regs.sp = regs->sp;
	j->regs.pc = regs->pc;
	j->regs.pstate = regs->pstate;
	j->regs.valid = 1;
	j->regs.is_user = 1;

	if (j->fp && system_supports_fpsimd()) {
		/*
		 * If the live FP state is foreign the task's saved state is
		 * already in thread.uw.fpsimd_state; touching the FPSIMD
		 * context here could race with an active kernel NEON user.
		 */
		if (!test_thread_flag(TIF_FOREIGN_FPSTATE))
			fpsimd_preserve_current_state();
		memcpy(j->q, current->thread.uw.fpsimd_state.vregs,
		       sizeof(j->q));
		j->fpsr = current->thread.uw.fpsimd_state.fpsr;
		j->fpcr = current->thread.uw.fpsimd_state.fpcr;
		j->timestamp_ns = ktime_get_mono_fast_ns();
		j->fp_ok = true;
	}
	j->mine = true;
}

static void zen_write(void *info)
{
	struct zen_ipi_job *j = info;
	struct pt_regs *regs;

	if (current != j->target)
		return;
	regs = task_pt_regs(current);
	if (!user_mode(regs))
		return;

	if (j->mode == ZEN_IPI_WRITE_REG) {
		regs->regs[j->reg_idx] = j->wr_val;
		j->mine = true;
	} else if (j->mode == ZEN_IPI_WRITE_PC) {
		if (j->wr_val >= TASK_SIZE_OF(current))
			return;
		regs->pc = j->wr_val;
		j->mine = true;
	} else if (j->mode == ZEN_IPI_WRITE_QREG) {
		u8 *dst;

		if (!system_supports_fpsimd())
			return;
		if (!test_thread_flag(TIF_FOREIGN_FPSTATE))
			fpsimd_preserve_current_state();
		dst = (u8 *)&current->thread.uw.fpsimd_state.vregs[j->reg_idx];
		memcpy(dst, j->qval, sizeof(j->qval));
		fpsimd_flush_task_state(current);
		j->mine = true;
	}
}

static long zen_ipi_call(pid_t tid, smp_call_func_t fn, struct zen_ipi_job *j)
{
	struct task_struct *t;
	int cpu, ret;

	t = zen_get_task(tid);
	if (!t)
		return -ESRCH;
	j->target = t;
	j->mine = false;
	cpu = task_cpu(t);
	if (cpu < 0 || cpu >= nr_cpu_ids || !cpu_online(cpu)) {
		put_task_struct(t);
		return -EAGAIN;
	}
	ret = smp_call_function_single(cpu, fn, j, 1);
	put_task_struct(t);
	if (ret || !j->mine)
		return -EAGAIN;
	return 0;
}

int zen_ipi_read_regs(pid_t tid, struct paradise_ipi_regs *out)
{
	struct zen_ipi_job j;
	long err;

	memset(&j, 0, sizeof(j));
	j.fp = false;
	err = zen_ipi_call(tid, zen_dump, &j);
	if (err)
		return err;
	if (!j.regs.valid || !j.regs.is_user)
		return -EAGAIN;
	*out = j.regs;
	return 0;
}

int zen_ipi_read_fp(pid_t tid, struct paradise_ipi_fp_regs *out)
{
	struct zen_ipi_job j;
	long err;

	if (!system_supports_fpsimd() || system_supports_sve())
		return -EOPNOTSUPP;
	memset(&j, 0, sizeof(j));
	j.fp = true;
	err = zen_ipi_call(tid, zen_dump, &j);
	if (err)
		return err;
	if (!j.regs.valid || !j.regs.is_user)
		return -EAGAIN;
	if (!j.fp_ok)
		return -EOPNOTSUPP;

	memset(out, 0, sizeof(*out));
	out->gp = j.regs;
	memcpy(out->q, j.q, sizeof(out->q));
	out->fpsr = j.fpsr;
	out->fpcr = j.fpcr;
	out->timestamp_ns = j.timestamp_ns;
	out->valid = 1;
	out->fp_source = PARADISE_IPI_FP_SOURCE_MEMORY;
	return 0;
}

static long do_read(struct paradise_ipi_read_req __user *ur)
{
	struct paradise_ipi_read_req r;
	struct paradise_ipi_regs regs;
	struct paradise_ipi_fp_regs fp;
	long err;

	if (copy_from_user(&r, ur, sizeof(r)))
		return -EFAULT;
	if (!r.tid || !r.out)
		return -EINVAL;
	if (r.fp) {
		err = zen_ipi_read_fp(r.tid, &fp);
		if (err)
			return err;
		if (copy_to_user((void __user *)(uintptr_t)r.out, &fp,
				 sizeof(fp)))
			return -EFAULT;
		return 0;
	}
	err = zen_ipi_read_regs(r.tid, &regs);
	if (err)
		return err;
	if (copy_to_user((void __user *)(uintptr_t)r.out, &regs,
			 sizeof(regs)))
		return -EFAULT;
	return 0;
}

int zen_ipi_write_reg(pid_t tid, u32 reg_idx, u64 value)
{
	struct zen_ipi_job j;

	if (!tid || reg_idx > 30)
		return -EINVAL;
	memset(&j, 0, sizeof(j));
	j.mode = ZEN_IPI_WRITE_REG;
	j.reg_idx = reg_idx;
	j.wr_val = value;
	return zen_ipi_call(tid, zen_write, &j);
}

int zen_ipi_write_pc(pid_t tid, u64 target_pc)
{
	struct zen_ipi_job j;
	struct task_struct *t;
	bool ok;

	if (!tid || (target_pc & 3))
		return -EINVAL;
	t = zen_get_task(tid);
	if (!t)
		return -ESRCH;
	ok = target_pc < TASK_SIZE_OF(t);
	put_task_struct(t);
	if (!ok)
		return -EINVAL;

	memset(&j, 0, sizeof(j));
	j.mode = ZEN_IPI_WRITE_PC;
	j.wr_val = target_pc;
	return zen_ipi_call(tid, zen_write, &j);
}

int zen_ipi_write_qreg(pid_t tid, u32 reg_idx, const u8 *value)
{
	struct zen_ipi_job j;

	if (!tid || reg_idx > 31)
		return -EINVAL;
	if (!system_supports_fpsimd() || system_supports_sve())
		return -EOPNOTSUPP;

	memset(&j, 0, sizeof(j));
	j.mode = ZEN_IPI_WRITE_QREG;
	j.reg_idx = reg_idx;
	memcpy(j.qval, value, sizeof(j.qval));
	return zen_ipi_call(tid, zen_write, &j);
}

static long do_write_reg(struct paradise_ipi_write_reg_req __user *ur)
{
	struct paradise_ipi_write_reg_req r;

	if (copy_from_user(&r, ur, sizeof(r)))
		return -EFAULT;
	return zen_ipi_write_reg(r.tid, r.reg_idx, r.value);
}

static long do_write_pc(struct paradise_ipi_write_pc_req __user *ur)
{
	struct paradise_ipi_write_pc_req r;

	if (copy_from_user(&r, ur, sizeof(r)))
		return -EFAULT;
	return zen_ipi_write_pc(r.tid, r.target_pc);
}

static long do_write_qreg(struct paradise_ipi_write_qreg_req __user *ur)
{
	struct paradise_ipi_write_qreg_req r;

	if (copy_from_user(&r, ur, sizeof(r)))
		return -EFAULT;
	return zen_ipi_write_qreg(r.tid, r.reg_idx, r.value);
}

/* ---------------------------- sampler ---------------------------- */

struct zen_sampler {
	pid_t tid;
	struct task_struct *target;
	struct zen_conn *owner;
	struct hrtimer timer;
	call_single_data_t csd;
	struct paradise_ipi_regs *ring;
	u32 max_cap;
	u32 interval_us;
	u32 jitter_pct;
	u64 enq;
	u64 deq;
	u64 overwritten;
	u64 reported;
	u64 attempts;
	u64 valid_cnt;
	u64 not_running_cnt;
	u64 invalid_cnt;
	u64 send_errors_cnt;
	u64 coalesced_cnt;
	bool running;
	bool auto_stopped;
	int job_pending;
};

static struct zen_sampler g_s;
static DEFINE_SPINLOCK(g_s_lock);
static DEFINE_MUTEX(g_s_ctl_lock);

static void zen_fill_user_regs(struct pt_regs *regs,
			       struct paradise_ipi_regs *out)
{
	int i;

	memset(out, 0, sizeof(*out));
	for (i = 0; i < 31; i++)
		out->x[i] = regs->regs[i];
	out->sp = regs->sp;
	out->pc = regs->pc;
	out->pstate = regs->pstate;
	out->valid = 1;
	out->is_user = 1;
}

static void zen_sampler_push_locked(struct zen_sampler *s,
				    const struct paradise_ipi_regs *regs)
{
	if (s->enq - s->deq >= s->max_cap) {
		s->deq++;
		s->overwritten++;
	}
	s->ring[s->enq % s->max_cap] = *regs;
	s->enq++;
	s->valid_cnt++;
}

/* Runs on the target CPU as an async IPI callback. */
static void zen_sample_ipi(void *info)
{
	struct zen_sampler *s = info;
	struct task_struct *target = READ_ONCE(s->target);
	struct pt_regs *regs;
	struct paradise_ipi_regs sample;
	unsigned long flags;
	bool hit_user = false;

	if (current == target) {
		regs = task_pt_regs(current);
		if (user_mode(regs)) {
			zen_fill_user_regs(regs, &sample);
			hit_user = true;
		}
	}

	spin_lock_irqsave(&g_s_lock, flags);
	if (s->running) {
		if (current != target) {
			s->not_running_cnt++;
		} else if (!hit_user) {
			s->invalid_cnt++;
		} else {
			zen_sampler_push_locked(s, &sample);
		}
	}
	spin_unlock_irqrestore(&g_s_lock, flags);
	smp_store_release(&s->job_pending, 0);
}

static enum hrtimer_restart zen_sample_cb(struct hrtimer *t)
{
	struct zen_sampler *s = &g_s;
	unsigned long flags;
	u64 ns = 0;
	u32 jit = 0;
	bool running = false;

	spin_lock_irqsave(&g_s_lock, flags);
	if (!s->running) {
		spin_unlock_irqrestore(&g_s_lock, flags);
		return HRTIMER_NORESTART;
	}
	s->attempts++;

	if (!s->target ||
	    READ_ONCE(s->target->exit_state) ||
	    (READ_ONCE(s->target->flags) & PF_EXITING)) {
		s->running = false;
		s->auto_stopped = true;
	} else if (s->job_pending) {
		s->coalesced_cnt++;
	} else {
		int cpu = task_cpu(s->target);

		if (cpu == smp_processor_id()) {
			struct pt_regs *regs = task_pt_regs(current);

			if (current != s->target) {
				s->not_running_cnt++;
			} else if (!user_mode(regs)) {
				s->invalid_cnt++;
			} else {
				struct paradise_ipi_regs sample;

				zen_fill_user_regs(regs, &sample);
				zen_sampler_push_locked(s, &sample);
			}
		} else if (cpu < 0 || cpu >= nr_cpu_ids ||
			   !cpu_online(cpu)) {
			s->not_running_cnt++;
		} else {
			int err;

			s->job_pending = 1;
			smp_wmb();
			err = smp_call_function_single_async(cpu, &s->csd);
			if (err) {
				s->job_pending = 0;
				if (err == -EBUSY)
					s->coalesced_cnt++;
				else if (err == -ENXIO)
					s->not_running_cnt++;
				else
					s->send_errors_cnt++;
			}
		}
	}

	if (s->running) {
		jit = s->jitter_pct;
		ns = (u64)s->interval_us * 1000UL;
		running = true;
	}
	spin_unlock_irqrestore(&g_s_lock, flags);

	if (!running)
		return HRTIMER_NORESTART;
	if (jit) {
		u32 r = prandom_u32() % (jit + 1);
		u64 delta = (ns * r) / 100;

		if (r & 1)
			ns += delta;
		else if (ns > delta)
			ns -= delta;
	}
	hrtimer_forward_now(t, ns_to_ktime(ns));
	return HRTIMER_RESTART;
}

/* Stop the timer and wait until any queued IPI callback has finished. */
static void zen_sampler_quiesce(void)
{
	hrtimer_cancel(&g_s.timer);
	while (smp_load_acquire(&g_s.job_pending)) {
		cpu_relax();
		cond_resched();
	}
}

static long do_sample_start(struct file *file,
			    struct paradise_ipi_sample_start_req __user *ur)
{
	struct zen_conn *c = zen_conn(file);
	struct paradise_ipi_sample_start_req r;
	struct paradise_ipi_regs *ring;
	struct task_struct *t, *old_target = NULL;
	struct paradise_ipi_regs *old_ring = NULL;
	unsigned long flags;
	bool was_mine;
	long err = 0;

	if (copy_from_user(&r, ur, sizeof(r)))
		return -EFAULT;
	if (!r.tid)
		return -EINVAL;
	if (r.interval_us && (r.interval_us < 100 || r.interval_us > 1000000))
		return -EINVAL;
	if (r.jitter_pct > 50)
		return -EINVAL;
	if (!r.max_samples || r.max_samples > PARADISE_IPI_SAMPLE_MAX_CAPACITY)
		return -EINVAL;

	t = zen_get_task(r.tid);
	if (!t)
		return -ESRCH;
	ring = kvcalloc(r.max_samples, sizeof(*ring), GFP_KERNEL);
	if (!ring) {
		put_task_struct(t);
		return -ENOMEM;
	}

	mutex_lock(&g_s_ctl_lock);
	spin_lock_irqsave(&g_s_lock, flags);
	if (g_s.owner && g_s.owner != c) {
		spin_unlock_irqrestore(&g_s_lock, flags);
		mutex_unlock(&g_s_ctl_lock);
		kvfree(ring);
		put_task_struct(t);
		return -EBUSY;
	}
	was_mine = (g_s.owner == c);
	if (was_mine)
		g_s.running = false;
	spin_unlock_irqrestore(&g_s_lock, flags);

	if (was_mine) {
		zen_sampler_quiesce();
		spin_lock_irqsave(&g_s_lock, flags);
		old_ring = g_s.ring;
		old_target = g_s.target;
		g_s.ring = NULL;
		g_s.target = NULL;
		spin_unlock_irqrestore(&g_s_lock, flags);
		if (old_ring)
			kvfree(old_ring);
		if (old_target)
			put_task_struct(old_target);
	}

	spin_lock_irqsave(&g_s_lock, flags);
	g_s.tid = r.tid;
	g_s.interval_us = r.interval_us ?
		r.interval_us : PARADISE_IPI_SAMPLE_DEFAULT_INTERVAL_US;
	g_s.jitter_pct = r.jitter_pct;
	g_s.max_cap = r.max_samples;
	g_s.ring = ring;
	g_s.enq = 0;
	g_s.deq = 0;
	g_s.overwritten = 0;
	g_s.reported = 0;
	g_s.attempts = 0;
	g_s.valid_cnt = 0;
	g_s.not_running_cnt = 0;
	g_s.invalid_cnt = 0;
	g_s.send_errors_cnt = 0;
	g_s.coalesced_cnt = 0;
	g_s.auto_stopped = false;
	g_s.job_pending = 0;
	g_s.target = t;
	g_s.owner = c;
	g_s.running = true;
	c->ipi = &g_s;
	spin_unlock_irqrestore(&g_s_lock, flags);

	hrtimer_start(&g_s.timer,
		      ns_to_ktime((u64)g_s.interval_us * 1000UL),
		      HRTIMER_MODE_REL_PINNED_HARD);
	mutex_unlock(&g_s_ctl_lock);
	return err;
}

static long do_sample_stop(struct file *file)
{
	struct zen_conn *c = zen_conn(file);
	struct paradise_ipi_regs *ring = NULL;
	struct task_struct *target = NULL;
	unsigned long flags;

	mutex_lock(&g_s_ctl_lock);
	spin_lock_irqsave(&g_s_lock, flags);
	if (g_s.owner && g_s.owner != c) {
		spin_unlock_irqrestore(&g_s_lock, flags);
		mutex_unlock(&g_s_ctl_lock);
		return -EBUSY;
	}
	if (g_s.owner != c) {
		spin_unlock_irqrestore(&g_s_lock, flags);
		mutex_unlock(&g_s_ctl_lock);
		return 0;
	}
	g_s.running = false;
	spin_unlock_irqrestore(&g_s_lock, flags);

	zen_sampler_quiesce();

	spin_lock_irqsave(&g_s_lock, flags);
	ring = g_s.ring;
	g_s.ring = NULL;
	target = g_s.target;
	g_s.target = NULL;
	g_s.enq = 0;
	g_s.deq = 0;
	g_s.reported = g_s.overwritten;
	g_s.tid = 0;
	g_s.max_cap = 0;
	g_s.auto_stopped = false;
	spin_unlock_irqrestore(&g_s_lock, flags);

	if (ring)
		kvfree(ring);
	if (target)
		put_task_struct(target);
	mutex_unlock(&g_s_ctl_lock);
	return 0;
}

static long do_sample_fetch(struct file *file,
			    struct paradise_ipi_sample_fetch_req __user *ur)
{
	struct zen_conn *c = zen_conn(file);
	struct paradise_ipi_sample_fetch_req r;
	struct paradise_ipi_regs *kb = NULL;
	struct paradise_ipi_regs *ring;
	unsigned long flags;
	u32 max_cap, alloc_n = 0, n = 0;
	u64 start_seq = 0, target_seq, dropped;
	long ret = 0, err;

	if (copy_from_user(&r, ur, sizeof(r)))
		return -EFAULT;
	if (r.capacity < 1 || r.capacity > PARADISE_IPI_SAMPLE_MAX_CAPACITY ||
	    !r.out)
		return -EINVAL;

	mutex_lock(&g_s_ctl_lock);
	spin_lock_irqsave(&g_s_lock, flags);
	if (g_s.owner && g_s.owner != c) {
		spin_unlock_irqrestore(&g_s_lock, flags);
		mutex_unlock(&g_s_ctl_lock);
		return -EBUSY;
	}
	if (!g_s.owner) {
		spin_unlock_irqrestore(&g_s_lock, flags);
		mutex_unlock(&g_s_ctl_lock);
		r.fetched = 0;
		r.dropped = 0;
		r.reserved = 0;
		return copy_to_user(ur, &r, sizeof(r)) ? -EFAULT : 0;
	}
	if (!g_s.ring || !g_s.max_cap) {
		/* Active sampling was stopped; its cache is already empty. */
		spin_unlock_irqrestore(&g_s_lock, flags);
		mutex_unlock(&g_s_ctl_lock);
		r.fetched = 0;
		r.dropped = 0;
		r.reserved = 0;
		return copy_to_user(ur, &r, sizeof(r)) ? -EFAULT : 0;
	}
	max_cap = g_s.max_cap;
	spin_unlock_irqrestore(&g_s_lock, flags);

	if (max_cap) {
		alloc_n = min_t(u32, r.capacity, max_cap);
		kb = kvcalloc(alloc_n, sizeof(*kb), GFP_KERNEL);
		if (!kb) {
			mutex_unlock(&g_s_ctl_lock);
			return -ENOMEM;
		}
	}

	spin_lock_irqsave(&g_s_lock, flags);
	if (g_s.owner != c) {
		err = g_s.owner ? -EBUSY : -EAGAIN;
		spin_unlock_irqrestore(&g_s_lock, flags);
		kvfree(kb);
		mutex_unlock(&g_s_ctl_lock);
		return err;
	}
	if (!g_s.ring || !g_s.max_cap || g_s.max_cap != max_cap) {
		spin_unlock_irqrestore(&g_s_lock, flags);
		kvfree(kb);
		mutex_unlock(&g_s_ctl_lock);
		return -EAGAIN;
	}
	ring = g_s.ring;
	max_cap = g_s.max_cap;
	if (g_s.enq > g_s.deq) {
		u64 buffered = g_s.enq - g_s.deq;

		n = min_t(u32, r.capacity, max_cap);
		if (buffered < n)
			n = (u32)buffered;
		if (n > alloc_n)
			n = alloc_n;
	}
	start_seq = g_s.deq;
	if (n) {
		u32 i;

		for (i = 0; i < n; i++)
			kb[i] = ring[(start_seq + i) % max_cap];
	}
	spin_unlock_irqrestore(&g_s_lock, flags);

	if (n && copy_to_user((void __user *)(uintptr_t)r.out, kb,
			      n * sizeof(*kb))) {
		kvfree(kb);
		mutex_unlock(&g_s_ctl_lock);
		return -EFAULT;
	}

	spin_lock_irqsave(&g_s_lock, flags);
	target_seq = start_seq + n;
	if (g_s.deq < target_seq)
		g_s.deq = min_t(u64, target_seq, g_s.enq);
	dropped = g_s.overwritten - g_s.reported;
	g_s.reported = g_s.overwritten;
	spin_unlock_irqrestore(&g_s_lock, flags);

	kvfree(kb);
	r.fetched = n;
	r.dropped = (u32)((dropped > 0xffffffffULL) ? 0xffffffffULL : dropped);
	r.reserved = 0;
	mutex_unlock(&g_s_ctl_lock);
	if (copy_to_user(ur, &r, sizeof(r))) {
		ret = -EFAULT;
	}
	return ret;
}

static long do_sample_stats(struct file *file, unsigned long arg)
{
	struct zen_conn *c = zen_conn(file);
	struct paradise_ipi_sampler_stats st;
	unsigned long flags;

	memset(&st, 0, sizeof(st));
	mutex_lock(&g_s_ctl_lock);
	spin_lock_irqsave(&g_s_lock, flags);
	if (g_s.owner && g_s.owner != c) {
		spin_unlock_irqrestore(&g_s_lock, flags);
		mutex_unlock(&g_s_ctl_lock);
		return -EBUSY;
	}
	if (g_s.owner == c) {
		st.attempts = g_s.attempts;
		st.valid = g_s.valid_cnt;
		st.not_running = g_s.not_running_cnt;
		st.invalid = g_s.invalid_cnt;
		st.send_errors = g_s.send_errors_cnt;
		st.coalesced = g_s.coalesced_cnt;
		st.overwritten = g_s.overwritten;
		st.tid = g_s.tid;
		st.running = g_s.running ? 1 : 0;
		st.capacity = g_s.max_cap;
		st.buffered = (u32)(g_s.enq - g_s.deq);
	}
	spin_unlock_irqrestore(&g_s_lock, flags);
	mutex_unlock(&g_s_ctl_lock);
	return copy_to_user((void __user *)arg, &st, sizeof(st)) ? -EFAULT : 0;
}

void zen_ipi_init(void)
{
	g_s.csd.func = zen_sample_ipi;
	g_s.csd.info = &g_s;
	hrtimer_init(&g_s.timer, CLOCK_MONOTONIC,
		     HRTIMER_MODE_REL_PINNED_HARD);
	g_s.timer.function = zen_sample_cb;
}

/* Full teardown when the owning connection is released. */
void zen_ipi_stop(void)
{
	struct zen_conn *owner;
	struct paradise_ipi_regs *ring;
	struct task_struct *target;
	unsigned long flags;

	mutex_lock(&g_s_ctl_lock);
	spin_lock_irqsave(&g_s_lock, flags);
	g_s.running = false;
	spin_unlock_irqrestore(&g_s_lock, flags);

	zen_sampler_quiesce();

	spin_lock_irqsave(&g_s_lock, flags);
	owner = g_s.owner;
	ring = g_s.ring;
	target = g_s.target;
	g_s.owner = NULL;
	g_s.ring = NULL;
	g_s.target = NULL;
	g_s.enq = 0;
	g_s.deq = 0;
	g_s.overwritten = 0;
	g_s.reported = 0;
	g_s.attempts = 0;
	g_s.valid_cnt = 0;
	g_s.not_running_cnt = 0;
	g_s.invalid_cnt = 0;
	g_s.send_errors_cnt = 0;
	g_s.coalesced_cnt = 0;
	g_s.tid = 0;
	g_s.max_cap = 0;
	g_s.running = false;
	g_s.auto_stopped = false;
	g_s.job_pending = 0;
	if (owner)
		owner->ipi = NULL;
	spin_unlock_irqrestore(&g_s_lock, flags);

	if (ring)
		kvfree(ring);
	if (target)
		put_task_struct(target);
	mutex_unlock(&g_s_ctl_lock);
}

long zen_ipi_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	switch (_IOC_NR(cmd)) {
	case 0x40: return do_read((void __user *)arg);
	case 0x41: return do_write_reg((void __user *)arg);
	case 0x42: return do_write_qreg((void __user *)arg);
	case 0x43: return do_write_pc((void __user *)arg);
	case 0x44: return do_sample_start(file, (void __user *)arg);
	case 0x45: return do_sample_stop(file);
	case 0x46: return do_sample_fetch(file, (void __user *)arg);
	case 0x47: return do_sample_stats(file, arg);
	default:   return -ENOTTY;
	}
}

#else /* !CONFIG_ARM64 */

void zen_ipi_init(void) { }
void zen_ipi_stop(void) { }

long zen_ipi_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	(void)file;
	(void)cmd;
	(void)arg;
	return -EOPNOTSUPP;
}

int zen_ipi_read_regs(pid_t tid, struct paradise_ipi_regs *out)
{
	(void)tid;
	(void)out;
	return -EOPNOTSUPP;
}

int zen_ipi_read_fp(pid_t tid, struct paradise_ipi_fp_regs *out)
{
	(void)tid;
	(void)out;
	return -EOPNOTSUPP;
}

int zen_ipi_write_reg(pid_t tid, u32 reg_idx, u64 value)
{
	(void)tid;
	(void)reg_idx;
	(void)value;
	return -EOPNOTSUPP;
}

int zen_ipi_write_pc(pid_t tid, u64 target_pc)
{
	(void)tid;
	(void)target_pc;
	return -EOPNOTSUPP;
}

int zen_ipi_write_qreg(pid_t tid, u32 reg_idx, const u8 *value)
{
	(void)tid;
	(void)reg_idx;
	(void)value;
	return -EOPNOTSUPP;
}

#endif /* CONFIG_ARM64 */
