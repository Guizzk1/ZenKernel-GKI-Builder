// SPDX-License-Identifier: GPL-2.0-only
/*
 * zen_ptebp.c - page-table execute breakpoints and clone breakpoints.
 *
 * The GKI 5.10 arm64 fault path has no hook point that can be reached without
 * patching arch/arm64/mm/fault.c, so this port keeps the complete ioctl state
 * machine (configuration, per-point records, coordinate sample ring and the
 * zen_exec_trap() entry point) but does not install PTE traps.  A point that
 * is configured therefore validates and reports its configuration, while no
 * trap notifications are generated until the hook is wired into the fault
 * path of the target tree.
 */
#include <linux/kernel.h>
#include <linux/errno.h>
#include <linux/slab.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/pid.h>
#include <linux/fs.h>
#include <linux/mm.h>
#include <linux/mm_types.h>
#include <linux/uaccess.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/thread_info.h>
#include <linux/string.h>
#include <asm/ptrace.h>
#include <uapi/linux/paradise_uapi.h>
#include "zen_common.h"

#ifdef CONFIG_ARM64
#include <asm/fpsimd.h>
#include <asm/cpufeature.h>
#include <asm/processor.h>
#endif

struct zen_ptebp_point {
	bool configured;
	struct paradise_bp_point_config cfg;
	struct paradise_bp_record *rec;
	u32 count;		/* valid records [0, count), dense */
	u64 hits;
};

struct zen_ptebp_state {
	bool active;
	u32 point_count;
	u32 record_points;
	pid_t target_pid;
	s32 tgid;
	struct zen_ptebp_point points[PARADISE_BP_MAX_POINTS];
	struct paradise_ptebp_coord_sample *samples;
	u32 sample_head;
	u32 sample_count;
	u64 seq;
};

static struct zen_ptebp_state g_ptebp;
static struct zen_ptebp_state g_clone;
static DEFINE_MUTEX(g_ptebp_lock);
static DEFINE_SPINLOCK(g_ptebp_data_lock);

static s32 zen_ptebp_tgid_of_pid(pid_t pid)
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

static bool zen_ptebp_fp_supported(void)
{
#ifdef CONFIG_ARM64
	return system_supports_fpsimd() && !system_supports_sve();
#else
	return false;
#endif
}

static void zen_ptebp_sync_fp(void)
{
#ifdef CONFIG_ARM64
	/*
	 * Only save the live FPSIMD state when it belongs to this task.  If
	 * the state is foreign, thread.uw.fpsimd_state already holds the
	 * task's saved registers and taking the FPSIMD context could race
	 * with an active kernel NEON region.
	 */
	if (zen_ptebp_fp_supported() &&
	    !test_thread_flag(TIF_FOREIGN_FPSTATE))
		fpsimd_preserve_current_state();
#endif
}

static void zen_ptebp_default_mask(struct paradise_bp_record *r)
{
	int reg;

	for (reg = 0; reg < PARADISE_REG_COUNT; reg++)
		PARADISE_BP_SET_MASK(r, reg, PARADISE_BP_OP_READ);
}

static void zen_ptebp_apply_mask(struct paradise_bp_record *r,
				 struct pt_regs *regs)
{
	bool fp_ok = false;
	bool fp_write = false;
	int reg;

	if (zen_ptebp_fp_supported()) {
		for (reg = PARADISE_REG_FPSR; reg <= PARADISE_REG_Q31; reg++) {
			if (PARADISE_BP_GET_MASK(r, reg)) {
				zen_ptebp_sync_fp();
				fp_ok = true;
				break;
			}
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

static void zen_ptebp_pt_record_locked(struct zen_ptebp_point *p,
					struct pt_regs *regs, u64 pc)
{
	struct paradise_bp_record *r = NULL;
	u32 count, i;

	if (!p->rec)
		return;

	count = min_t(u32, p->count, PARADISE_BP_MAX_RECORDS);
	for (i = 0; i < count; i++) {
		if (p->rec[i].pc == pc) {
			r = &p->rec[i];
			break;
		}
	}
	if (!r) {
		/* Full: ignore new PCs, as the hardware breakpoint path does. */
		if (count >= PARADISE_BP_MAX_RECORDS)
			return;
		r = &p->rec[count];
		memset(r, 0, sizeof(*r));
		zen_ptebp_default_mask(r);
		r->pc = pc;
		p->count = count + 1;
	}

	r->hit_count++;
	zen_ptebp_apply_mask(r, regs);
}

static void zen_ptebp_take_coord(struct pt_regs *regs, u32 mode,
				 struct paradise_ptebp_coord_sample *s)
{
	u64 x, y, z;

	memset(s, 0, sizeof(*s));
	s->pc = regs->pc;
	x = 0;
	y = 0;
	z = 0;

	switch (mode) {
	case PARADISE_PTEBP_POINT_COORD_X0_Q0_Q1_Q2:
		if (zen_ptebp_fp_supported()) {
#ifdef CONFIG_ARM64
			struct user_fpsimd_state *fp =
				&current->thread.uw.fpsimd_state;

			zen_ptebp_sync_fp();
			x = (u64)fp->vregs[0];
			y = (u64)fp->vregs[1];
			z = (u64)fp->vregs[2];
#endif
		}
		s->component = regs->regs[0];
		break;
	case PARADISE_PTEBP_POINT_COORD_X20_XY_X8_Z_X9:
		s->component = regs->regs[9];
		x = (u32)regs->regs[20];
		y = (u32)(regs->regs[20] >> 32);
		z = (u32)regs->regs[8];
		break;
	case PARADISE_PTEBP_POINT_COORD_X19_XY_X9_Z_X8:
		s->component = regs->regs[8];
		x = (u32)regs->regs[19];
		y = (u32)(regs->regs[19] >> 32);
		z = (u32)regs->regs[9];
		break;
	case PARADISE_PTEBP_POINT_COORD_X19_Q0_Q1_Q2:
		if (zen_ptebp_fp_supported()) {
#ifdef CONFIG_ARM64
			struct user_fpsimd_state *fp =
				&current->thread.uw.fpsimd_state;

			zen_ptebp_sync_fp();
			x = (u64)fp->vregs[0];
			y = (u64)fp->vregs[1];
			z = (u64)fp->vregs[2];
#endif
		}
		s->component = regs->regs[19];
		break;
	case PARADISE_PTEBP_POINT_COORD_X22_XY_X8_Z_X10:
		s->component = regs->regs[10];
		x = (u32)regs->regs[22];
		y = (u32)(regs->regs[22] >> 32);
		z = (u32)regs->regs[8];
		break;
	default:
		break;
	}
	s->x_bits = (u32)x;
	s->y_bits = (u32)y;
	s->z_bits = (u32)z;
}

static void zen_ptebp_append_coord_locked(struct zen_ptebp_state *st,
					  struct zen_ptebp_point *p,
					  struct pt_regs *regs)
{
	struct paradise_ptebp_coord_sample *slot;
	u32 mode = p->cfg.reserved;

	if (!mode || !st->samples)
		return;
	if (st->sample_count < PARADISE_PTEBP_MAX_COORD_SAMPLES) {
		slot = &st->samples[(st->sample_head + st->sample_count) %
				    PARADISE_PTEBP_MAX_COORD_SAMPLES];
		st->sample_count++;
	} else {
		slot = &st->samples[st->sample_head];
		st->sample_head = (st->sample_head + 1) %
				  PARADISE_PTEBP_MAX_COORD_SAMPLES;
	}
	zen_ptebp_take_coord(regs, mode, slot);
	st->seq++;
	slot->sequence = st->seq;
	slot->hit_count = p->hits;
}

static void zen_ptebp_hit_state_locked(struct zen_ptebp_state *st,
				       unsigned long addr,
				       struct pt_regs *regs)
{
	struct zen_ptebp_point *p = NULL;
	int i;

	if (!st->active)
		return;
	for (i = 0; i < (int)st->point_count; i++) {
		if (st->points[i].cfg.address == addr) {
			p = &st->points[i];
			break;
		}
	}
	if (!p)
		return;
	p->hits++;
	zen_ptebp_pt_record_locked(p, regs, regs->pc);
	if (p->cfg.reserved & PARADISE_PTEBP_POINT_COORD_MASK)
		zen_ptebp_append_coord_locked(st, p, regs);
}

/*
 * Exec-trap entry point for a future fault.c call-site.  It records the hit
 * and an optional coordinate sample, but does not suppress the fault or
 * single-step (returns false).
 */
bool zen_exec_trap(struct mm_struct *mm, unsigned long addr,
		   struct pt_regs *regs, bool exec)
{
	unsigned long flags;

	(void)mm;
	if (!exec || !regs || !user_mode(regs))
		return false;

	spin_lock_irqsave(&g_ptebp_data_lock, flags);
	zen_ptebp_hit_state_locked(&g_ptebp, addr, regs);
	zen_ptebp_hit_state_locked(&g_clone, addr, regs);
	spin_unlock_irqrestore(&g_ptebp_data_lock, flags);
	return false;
}

static long zen_ptebp_validate(struct paradise_bp_set_req *req, bool clone)
{
	u32 i;

	if (req->point_count < 1 || req->point_count > PARADISE_BP_MAX_POINTS)
		return -EINVAL;
	for (i = 0; i < req->point_count; i++) {
		struct paradise_bp_point_config *pc = &req->points[i];

		if (!pc->address || (pc->address & 3))
			return -EINVAL;
		if (pc->type != PARADISE_BP_EXECUTE || pc->length != 4)
			return -EINVAL;
		if (pc->scope > PARADISE_BP_ALL_THREADS)
			return -EINVAL;
		if (clone) {
			if (pc->reserved != 0)
				return -EINVAL;
		} else {
			u32 mode = pc->reserved;

			if (mode && ((mode & ~PARADISE_PTEBP_POINT_COORD_MASK) ||
				     (mode & (mode - 1))))
				return -EINVAL;
		}
	}
	return 0;
}

int zen_ptebp_set(struct zen_conn *c, struct paradise_bp_set_req *req,
		  bool clone)
{
	struct zen_ptebp_state *st = clone ? &g_clone : &g_ptebp;
	unsigned long flags;
	u32 i;
	long err;
	s32 tgid;

	err = zen_ptebp_validate(req, clone);
	if (err)
		return err;

	/*
	 * Resolve the TGID before taking the data spinlock: zen_get_task()
	 * and put_task_struct() must not be called with IRQs disabled.
	 */
	tgid = clone ? (s32)c->target_pid :
		zen_ptebp_tgid_of_pid(c->target_pid);

	mutex_lock(&g_ptebp_lock);
	if (!st->samples) {
		st->samples = kvzalloc(PARADISE_PTEBP_MAX_COORD_SAMPLES *
				       sizeof(*st->samples), GFP_KERNEL);
		if (!st->samples) {
			mutex_unlock(&g_ptebp_lock);
			return -ENOMEM;
		}
	}
	for (i = 0; i < req->point_count; i++) {
		if (!st->points[i].rec) {
			st->points[i].rec =
				kvzalloc(PARADISE_BP_MAX_RECORDS *
					 sizeof(struct paradise_bp_record),
					 GFP_KERNEL);
			if (!st->points[i].rec) {
				mutex_unlock(&g_ptebp_lock);
				return -ENOMEM;
			}
		}
	}

	/* Disable the old view while records are cleared. */
	spin_lock_irqsave(&g_ptebp_data_lock, flags);
	st->active = false;
	st->point_count = 0;
	st->record_points = 0;
	spin_unlock_irqrestore(&g_ptebp_data_lock, flags);

	for (i = 0; i < PARADISE_BP_MAX_POINTS; i++) {
		struct zen_ptebp_point *p = &st->points[i];

		if (p->rec)
			memset(p->rec, 0, PARADISE_BP_MAX_RECORDS *
			       sizeof(struct paradise_bp_record));
		p->configured = false;
		p->count = 0;
		p->hits = 0;
		memset(&p->cfg, 0, sizeof(p->cfg));
	}
	if (st->samples)
		memset(st->samples, 0, PARADISE_PTEBP_MAX_COORD_SAMPLES *
		       sizeof(*st->samples));

	spin_lock_irqsave(&g_ptebp_data_lock, flags);
	st->point_count = req->point_count;
	st->record_points = req->point_count;
	st->target_pid = c->target_pid;
	st->tgid = tgid;
	for (i = 0; i < req->point_count; i++) {
		st->points[i].cfg = req->points[i];
		st->points[i].configured = true;
	}
	st->sample_head = 0;
	st->sample_count = 0;
	st->seq = 0;
	st->active = true;
	spin_unlock_irqrestore(&g_ptebp_data_lock, flags);
	mutex_unlock(&g_ptebp_lock);
	return 0;
}

static long do_set(struct file *file, struct paradise_bp_set_req __user *ur,
		   bool clone)
{
	struct zen_conn *c = zen_conn(file);
	struct paradise_bp_set_req req;

	if (copy_from_user(&req, ur, sizeof(req)))
		return -EFAULT;
	return zen_ptebp_set(c, &req, clone);
}

static long do_remove(bool clone)
{
	struct zen_ptebp_state *st = clone ? &g_clone : &g_ptebp;
	unsigned long flags;
	int i;

	mutex_lock(&g_ptebp_lock);
	spin_lock_irqsave(&g_ptebp_data_lock, flags);
	st->active = false;
	st->point_count = 0;
	st->record_points = 0;
	st->target_pid = 0;
	st->tgid = 0;
	st->sample_head = 0;
	st->sample_count = 0;
	st->seq = 0;
	for (i = 0; i < PARADISE_BP_MAX_POINTS; i++) {
		struct zen_ptebp_point *p = &st->points[i];

		p->configured = false;
		p->count = 0;
		p->hits = 0;
		memset(&p->cfg, 0, sizeof(p->cfg));
	}
	spin_unlock_irqrestore(&g_ptebp_data_lock, flags);

	/*
	 * active is false, so zen_exec_trap() cannot touch the record or
	 * sample arrays; clear them without holding the data spinlock.
	 */
	for (i = 0; i < PARADISE_BP_MAX_POINTS; i++) {
		struct zen_ptebp_point *p = &st->points[i];

		if (p->rec)
			memset(p->rec, 0, PARADISE_BP_MAX_RECORDS *
			       sizeof(*p->rec));
	}
	if (st->samples)
		memset(st->samples, 0, PARADISE_PTEBP_MAX_COORD_SAMPLES *
		       sizeof(*st->samples));
	mutex_unlock(&g_ptebp_lock);
	return 0;
}

static long do_get_config(struct file *file,
			  struct paradise_bp_config __user *ur, bool clone)
{
	struct zen_conn *c = zen_conn(file);
	struct zen_ptebp_state *st = clone ? &g_clone : &g_ptebp;
	struct paradise_bp_config o;
	unsigned long flags;
	u32 i;
	s32 fallback_tgid;

	memset(&o, 0, sizeof(o));
	fallback_tgid = clone ? (s32)c->target_pid :
		zen_ptebp_tgid_of_pid(c->target_pid);
	mutex_lock(&g_ptebp_lock);
	spin_lock_irqsave(&g_ptebp_data_lock, flags);
	if (st->active) {
		o.tgid = st->tgid;
		o.point_count = st->point_count;
		for (i = 0; i < st->point_count &&
			    i < PARADISE_BP_MAX_POINTS; i++)
			o.points[i] = st->points[i].cfg;
	} else {
		o.point_count = 0;
		o.tgid = fallback_tgid;
	}
	o.num_brps = 0;
	o.num_wrps = 0;
	spin_unlock_irqrestore(&g_ptebp_data_lock, flags);
	mutex_unlock(&g_ptebp_lock);
	return copy_to_user(ur, &o, sizeof(o)) ? -EFAULT : 0;
}

static long do_get_records(struct paradise_bp_records_req __user *ur,
			   bool clone)
{
	struct zen_ptebp_state *st = clone ? &g_clone : &g_ptebp;
	struct paradise_bp_records_req r;
	struct zen_ptebp_point *p;
	struct paradise_bp_record *kb;
	unsigned long flags;
	u32 count, n, i, start;

	if (copy_from_user(&r, ur, sizeof(r)))
		return -EFAULT;
	if (r.point_index >= PARADISE_BP_MAX_POINTS ||
	    r.capacity < 1 || r.capacity > PARADISE_BP_MAX_RECORDS ||
	    r.start_index >= PARADISE_BP_MAX_RECORDS || !r.records)
		return -EINVAL;

	mutex_lock(&g_ptebp_lock);
	if (r.point_index >= st->record_points ||
	    !st->points[r.point_index].configured ||
	    !st->points[r.point_index].rec) {
		mutex_unlock(&g_ptebp_lock);
		return -ENOENT;
	}
	p = &st->points[r.point_index];
	spin_lock_irqsave(&g_ptebp_data_lock, flags);
	count = min_t(u32, p->count, PARADISE_BP_MAX_RECORDS);
	spin_unlock_irqrestore(&g_ptebp_data_lock, flags);
	if (r.start_index >= count) {
		mutex_unlock(&g_ptebp_lock);
		r.count_out = 0;
		return copy_to_user(ur, &r, sizeof(r)) ? -EFAULT : 0;
	}

	n = min_t(u32, r.capacity, count - r.start_index);
	kb = kvcalloc(n, sizeof(*kb), GFP_KERNEL);
	if (!kb) {
		mutex_unlock(&g_ptebp_lock);
		return -ENOMEM;
	}
	spin_lock_irqsave(&g_ptebp_data_lock, flags);
	start = r.start_index;
	for (i = 0; i < n; i++)
		memcpy(&kb[i], &p->rec[start + i], sizeof(kb[i]));
	spin_unlock_irqrestore(&g_ptebp_data_lock, flags);
	mutex_unlock(&g_ptebp_lock);

	if (copy_to_user((void __user *)(uintptr_t)r.records, kb,
			 n * sizeof(*kb))) {
		kvfree(kb);
		return -EFAULT;
	}
	kvfree(kb);
	r.count_out = n;
	return copy_to_user(ur, &r, sizeof(r)) ? -EFAULT : 0;
}

int zen_ptebp_set_record(bool clone, u32 point_index, u32 record_index,
			 const struct paradise_bp_record *rec)
{
	struct zen_ptebp_state *st = clone ? &g_clone : &g_ptebp;
	struct zen_ptebp_point *p;
	unsigned long flags;

	if (point_index >= PARADISE_BP_MAX_POINTS ||
	    record_index >= PARADISE_BP_MAX_RECORDS)
		return -EINVAL;

	mutex_lock(&g_ptebp_lock);
	if (point_index >= st->record_points ||
	    !st->points[point_index].configured ||
	    !st->points[point_index].rec) {
		mutex_unlock(&g_ptebp_lock);
		return -ENOENT;
	}
	p = &st->points[point_index];
	spin_lock_irqsave(&g_ptebp_data_lock, flags);
	memcpy(&p->rec[record_index], rec, sizeof(*rec));
	if (p->count <= record_index)
		p->count = record_index + 1;
	spin_unlock_irqrestore(&g_ptebp_data_lock, flags);
	mutex_unlock(&g_ptebp_lock);
	return 0;
}

static long do_set_record(struct paradise_bp_set_record_req __user *ur,
			  bool clone)
{
	struct paradise_bp_set_record_req r;
	struct paradise_bp_record rec;

	if (copy_from_user(&r, ur, sizeof(r)))
		return -EFAULT;
	if (r.point_index >= PARADISE_BP_MAX_POINTS ||
	    r.record_index >= PARADISE_BP_MAX_RECORDS || !r.record)
		return -EINVAL;
	if (copy_from_user(&rec, (void __user *)(uintptr_t)r.record,
			   sizeof(rec)))
		return -EFAULT;
	return zen_ptebp_set_record(clone, r.point_index, r.record_index,
				    &rec);
}

int zen_ptebp_clear_records(bool clone, s32 point_index)
{
	struct zen_ptebp_state *st = clone ? &g_clone : &g_ptebp;
	unsigned long flags;
	int i, from, to;

	if (point_index < -1 ||
	    point_index >= PARADISE_BP_MAX_POINTS)
		return -EINVAL;

	mutex_lock(&g_ptebp_lock);
	if (!st->record_points) {
		mutex_unlock(&g_ptebp_lock);
		return -ENODEV;
	}
	from = (point_index < 0) ? 0 : point_index;
	to = (point_index < 0) ? PARADISE_BP_MAX_POINTS :
		point_index + 1;
	for (i = from; i < to; i++) {
		struct zen_ptebp_point *p = &st->points[i];

		if (!p->rec)
			continue;
		spin_lock_irqsave(&g_ptebp_data_lock, flags);
		memset(p->rec, 0, PARADISE_BP_MAX_RECORDS *
		       sizeof(struct paradise_bp_record));
		p->count = 0;
		p->hits = 0;
		spin_unlock_irqrestore(&g_ptebp_data_lock, flags);
	}
	mutex_unlock(&g_ptebp_lock);
	return 0;
}

static long do_clear_records(struct paradise_bp_clear_req __user *ur,
			     bool clone)
{
	struct paradise_bp_clear_req r;

	if (copy_from_user(&r, ur, sizeof(r)))
		return -EFAULT;
	return zen_ptebp_clear_records(clone, r.point_index);
}

int zen_ptebp_coords(struct paradise_coord_req *r, u64 *newest_out)
{
	struct zen_ptebp_state *st;
	struct paradise_ptebp_coord_sample *kb;
	unsigned long flags;
	u32 total = 0, n = 0, i;
	u64 newest = 0;

	if (r->kind > 1)
		return -EINVAL;
	if (r->capacity < 1 ||
	    r->capacity > PARADISE_PTEBP_MAX_COORD_SAMPLES)
		return -EINVAL;
	if (!r->samples)
		return -EINVAL;

	kb = kvcalloc(r->capacity, sizeof(*kb), GFP_KERNEL);
	if (!kb)
		return -ENOMEM;

	st = r->kind ? &g_clone : &g_ptebp;
	mutex_lock(&g_ptebp_lock);
	spin_lock_irqsave(&g_ptebp_data_lock, flags);
	if (st->samples) {
		for (i = 0; i < st->sample_count; i++) {
			struct paradise_ptebp_coord_sample *s =
				&st->samples[(st->sample_head + i) %
					     PARADISE_PTEBP_MAX_COORD_SAMPLES];

			if (s->sequence > r->after_sequence)
				total++;
		}
		if (total > r->capacity) {
			spin_unlock_irqrestore(&g_ptebp_data_lock, flags);
			mutex_unlock(&g_ptebp_lock);
			kvfree(kb);
			return -ENOSPC;
		}
		for (i = 0; i < st->sample_count; i++) {
			struct paradise_ptebp_coord_sample *s =
				&st->samples[(st->sample_head + i) %
					     PARADISE_PTEBP_MAX_COORD_SAMPLES];

			if (s->sequence > r->after_sequence) {
				memcpy(&kb[n], s, sizeof(*s));
				n++;
			}
		}
	}
	newest = st->seq;
	spin_unlock_irqrestore(&g_ptebp_data_lock, flags);
	mutex_unlock(&g_ptebp_lock);

	if (n && copy_to_user((void __user *)(uintptr_t)r->samples, kb,
			      n * sizeof(*kb))) {
		kvfree(kb);
		return -EFAULT;
	}
	kvfree(kb);
	if (newest_out)
		*newest_out = newest;
	r->count_out = n;
	return 0;
}

static long do_coords(struct file *file, struct paradise_coord_req __user *ur)
{
	struct paradise_coord_req r;
	u64 newest = 0;
	int err;

	(void)file;
	if (copy_from_user(&r, ur, sizeof(r)))
		return -EFAULT;
	err = zen_ptebp_coords(&r, &newest);
	if (err)
		return err;
	if (r.newest_sequence_out) {
		if (copy_to_user((void __user *)(uintptr_t)r.newest_sequence_out,
				 &newest, sizeof(newest)))
			return -EFAULT;
	}
	return copy_to_user(ur, &r, sizeof(r)) ? -EFAULT : 0;
}

long zen_ptebp_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	bool clone = (_IOC_NR(cmd) >= 0x30 && _IOC_NR(cmd) <= 0x35);

	switch (_IOC_NR(cmd)) {
	case 0x20:
	case 0x30: return do_set(file, (void __user *)arg, clone);
	case 0x21:
	case 0x31: return do_remove(clone);
	case 0x22:
	case 0x32: return do_get_config(file, (void __user *)arg, clone);
	case 0x23:
	case 0x33: return do_get_records((void __user *)arg, clone);
	case 0x24:
	case 0x34: return do_set_record((void __user *)arg, clone);
	case 0x25:
	case 0x35: return do_clear_records((void __user *)arg, clone);
	case 0x26: return do_coords(file, (void __user *)arg);
	default:   return -ENOTTY;
	}
}
