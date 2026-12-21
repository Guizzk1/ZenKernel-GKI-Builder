// SPDX-License-Identifier: GPL-2.0-only
/*
 * zen_core.c - stealth channel + ioctl dispatch
 *
 * Channel (no device node, no sysfs, no /proc entry):
 *   kprobe on __arm64_sys_reboot.  When a process calls
 *     syscall(SYS_reboot, ZEN_MG1, ZEN_MG2, ZEN_CMD)
 *   the pre-handler installs an anonymous inode fd in the current process,
 *   makes the syscall "return" that fd (pc = LR, regs[0] = fd) and skips
 *   the real reboot handler.  Everything else is ioctl on that fd.
 *
 * Built-in via core_initcall: no module metadata, no /sys/module entry,
 * no vermagic and no __this_module.  Neutral zen_* symbol prefix.
 */
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/slab.h>
#include <linux/kprobes.h>
#include <linux/anon_inodes.h>
#include <linux/cred.h>
#include <linux/uaccess.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/pid.h>
#include <linux/rcupdate.h>
#include <linux/task_work.h>
#include <linux/ptrace.h>
#include <asm/ptrace.h>
#include <asm/processor.h>
#include <uapi/linux/paradise_uapi.h>
#include "zen_common.h"

/* Install trigger magic (client/library side) */
#define ZEN_MG1 0x5a454e31U	/* "ZEN1" */
#define ZEN_MG2 0x5a454e32U	/* "ZEN2" */
#define ZEN_CMD 0x5a430001U

long zen_proc_ioctl(struct file *, unsigned int, unsigned long);
long zen_tls_ioctl(struct file *, unsigned int, unsigned long);
long zen_hwbp_ioctl(struct file *, unsigned int, unsigned long);
long zen_ptebp_ioctl(struct file *, unsigned int, unsigned long);
long zen_ipi_ioctl(struct file *, unsigned int, unsigned long);
long zen_udp_ioctl(struct file *, unsigned int, unsigned long);
long zen_touch_ioctl(struct file *, unsigned int, unsigned long);
long zen_gyro_ioctl(struct file *, unsigned int, unsigned long);
long zen_mtk_ovl_ioctl(struct file *, unsigned int, unsigned long);
void zen_ipi_init(void);

struct zen_conn *zen_conn(struct file *f)
{
	return f->private_data;
}

/* Shared task lookup helper (returns a referenced task_struct or NULL) */
struct task_struct *zen_get_task(pid_t pid)
{
	struct task_struct *t;

	rcu_read_lock();
	t = find_task_by_vpid(pid);
	if (t)
		get_task_struct(t);
	rcu_read_unlock();
	return t;
}

/* Access gate: root only (the original library also requires root) */
static inline bool zen_allowed(void)
{
	return uid_eq(current_uid(), GLOBAL_ROOT_UID);
}

static int zen_anon_release(struct inode *inode, struct file *file)
{
	struct zen_conn *c = file->private_data;

	if (c) {
		if (c->udp)
			(void)zen_udp_ioctl(file, PARADISE_IOC_UDP_STOP, 0);
		if (c->ipi)
			zen_ipi_stop();
		kfree(c);
	}
	file->private_data = NULL;
	return 0;
}

static long zen_init_ioctl(struct file *file, unsigned long arg)
{
	struct zen_conn *c = zen_conn(file);
	u32 pid;

	if (copy_from_user(&pid, (void __user *)arg, sizeof(pid)))
		return -EFAULT;
	c->target_pid = (pid_t)pid;
	return 0;
}

static long zen_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	if (!zen_allowed())
		return -EPERM;

	if (_IOC_TYPE(cmd) != PARADISE_MAGIC)
		return -ENOTTY;

	switch (_IOC_NR(cmd)) {
	case 0x00:          return zen_init_ioctl(file, arg);
	case 0x01 ... 0x06: return zen_proc_ioctl(file, cmd, arg);
	case 0x07 ... 0x08: return zen_tls_ioctl(file, cmd, arg);
	case 0x09 ... 0x0a: return zen_touch_ioctl(file, cmd, arg);
	case 0x0b:          return zen_gyro_ioctl(file, cmd, arg);
	case 0x0c ... 0x0e: return zen_touch_ioctl(file, cmd, arg);
	case 0x10 ... 0x15: return zen_hwbp_ioctl(file, cmd, arg);
	case 0x20 ... 0x26: return zen_ptebp_ioctl(file, cmd, arg);
	case 0x30 ... 0x35: return zen_ptebp_ioctl(file, cmd, arg);
	case 0x40 ... 0x47: return zen_ipi_ioctl(file, cmd, arg);
	case 0x50 ... 0x53: return zen_udp_ioctl(file, cmd, arg);
	case 0x60 ... 0x64: return zen_mtk_ovl_ioctl(file, cmd, arg);
	default:            return -ENOTTY;
	}
}

static const struct file_operations zen_anon_fops = {
	.release	= zen_anon_release,
	.unlocked_ioctl	= zen_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl	= zen_ioctl,
#endif
};

/* Install an anonymous inode fd into the current process's file table. */
static int zen_connect(void)
{
	struct zen_conn *c;
	struct file *file;
	int fd;

	c = kzalloc(sizeof(*c), GFP_KERNEL);
	if (!c)
		return -ENOMEM;

	fd = get_unused_fd_flags(O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		kfree(c);
		return fd;
	}

	/* /proc/pid/fd/N reads "anon_inode:[eventpoll]" for discretion. */
	file = anon_inode_getfile("[eventpoll]", &zen_anon_fops, c, O_RDWR);
	if (IS_ERR(file)) {
		put_unused_fd(fd);
		kfree(c);
		return PTR_ERR(file);
	}
	fd_install(fd, file);
	return fd;
}

/*
 * The kprobe pre-handler runs in exception context and must not sleep, so
 * the anon-inode fd is installed from a task_work callback which executes on
 * the return-to-user path of the calling task (IRQs enabled, process
 * context).  The callback patches the syscall return register before the
 * task returns to EL0.
 */
struct zen_trigger_work {
	struct callback_head cb;
};

static void zen_trigger_work_fn(struct callback_head *cb)
{
	struct zen_trigger_work *w =
		container_of(cb, struct zen_trigger_work, cb);
	struct pt_regs *regs = task_pt_regs(current);
	int fd;

	if (!(current->flags & PF_EXITING)) {
		fd = zen_connect();
		regs->regs[0] = (unsigned long)(long)fd;
	}
	kfree(w);
}

/*
 * Trigger: syscall(SYS_reboot, ZEN_MG1, ZEN_MG2, ZEN_CMD) -> returns fd.
 * The arm64 syscall wrapper ABI passes a pointer to the syscall pt_regs in
 * x0, so the arguments live in that pt_regs, not in the kprobe frame.
 */
static int zen_reboot_pre(struct kprobe *kp, struct pt_regs *regs)
{
	const struct pt_regs *uregs;
	u32 m1, m2, cmd;
	struct zen_trigger_work *w;

	if (!uid_eq(current_uid(), GLOBAL_ROOT_UID))
		return 0;
	uregs = (const struct pt_regs *)regs->regs[0];
	if (!uregs)
		return 0;
	m1 = (u32)uregs->regs[0];
	m2 = (u32)uregs->regs[1];
	cmd = (u32)uregs->regs[2];
	if (m1 != ZEN_MG1 || m2 != ZEN_MG2 || cmd != ZEN_CMD)
		return 0;

	/* Skip the real reboot handler: return immediately to LR. */
	regs->pc = regs->regs[30];

	w = kzalloc(sizeof(*w), GFP_ATOMIC);
	if (!w) {
		regs->regs[0] = (unsigned long)(long)-ENOMEM;
		return 1;
	}
	init_task_work(&w->cb, zen_trigger_work_fn);
	if (task_work_add(current, &w->cb, TWA_RESUME)) {
		kfree(w);
		regs->regs[0] = (unsigned long)(long)-EAGAIN;
		return 1;
	}
	/* Replaced with the fd (or error) by zen_trigger_work_fn(). */
	regs->regs[0] = (unsigned long)(long)-EAGAIN;
	/* Non-zero tells arm64 kprobes not to single-step the original insn. */
	return 1;
}

static struct kprobe zen_reboot_kp = {
	.symbol_name	= "__arm64_sys_reboot",
	.pre_handler	= zen_reboot_pre,
};

int zen_udp_init(void);
int zen_gyro_init(void);

static int __init zen_init(void)
{
	if (register_kprobe(&zen_reboot_kp))
		return 0;	/* no KPROBES/symbol: channel absent, nothing exposed */

	zen_ipi_init();

	/* Best-effort kprobe hooks: one failing does not disable the rest. */
	(void)zen_udp_init();
	(void)zen_gyro_init();

	return 0;
}

core_initcall(zen_init);
