/* SPDX-License-Identifier: GPL-2.0-only */
/* zen_common.h - shared state for the stealth Paradise port */
#ifndef _ZEN_COMMON_H
#define _ZEN_COMMON_H

#include <linux/pid.h>
#include <linux/types.h>

struct file;
struct task_struct;
struct mm_struct;
struct pt_regs;

/* Per-open-file connection (anon inode fd); equivalent to the old this->pid */
struct zen_conn {
	pid_t target_pid;	/* initialize(pid) */
	void *udp;		/* active UDP capture owned by this connection */
	void *ipi;		/* active IPI sampler owned by this connection */
};

/* Resolve the per-open-file connection; defined in zen_core.c. */
struct zen_conn *zen_conn(struct file *f);

/* Find a task by pid/tid, returning a referenced task_struct or NULL. */
struct task_struct *zen_get_task(pid_t pid);

/* IPI sampler teardown used when the owning connection is released. */
void zen_ipi_stop(void);

/* Page-table/clone breakpoint trap entry point (no fault.c hook in GKI). */
bool zen_exec_trap(struct mm_struct *mm, unsigned long addr,
		   struct pt_regs *regs, bool exec);

#endif /* _ZEN_COMMON_H */
