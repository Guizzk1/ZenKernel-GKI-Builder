// SPDX-License-Identifier: GPL-2.0-only
/* zen_proc.c - process/module/memory helpers (access_remote_vm based) */
#include <linux/kernel.h>
#include <linux/errno.h>
#include <linux/err.h>
#include <linux/limits.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/sched/signal.h>
#include <linux/sched/mm.h>
#include <linux/mm.h>
#include <linux/mm_types.h>
#include <linux/fs.h>
#include <linux/dcache.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/rcupdate.h>
#include <linux/pid.h>
#include <uapi/linux/paradise_uapi.h>
#include "zen_common.h"

pid_t zen_proc_find_pid(const char *name)
{
	struct task_struct *p;
	pid_t found = 0;

	rcu_read_lock();
	for_each_process(p) {
		if (!strcmp(p->comm, name)) {
			found = task_pid_nr(p);
			break;
		}
	}
	rcu_read_unlock();
	return found;
}

static long do_get_pid(struct paradise_pid_req __user *ur)
{
	struct paradise_pid_req r;

	if (copy_from_user(&r, ur, sizeof(r)))
		return -EFAULT;
	r.name[sizeof(r.name) - 1] = 0;
	r.out_pid = zen_proc_find_pid(r.name);
	return copy_to_user(ur, &r, sizeof(r)) ? -EFAULT : 0;
}

static long do_list_procs(struct paradise_proc_list_req __user *ur)
{
	struct paradise_proc_list_req r;
	struct task_struct *p;
	u8 *bitmap;
	unsigned long count = 0;
	int max_bit;

	if (copy_from_user(&r, ur, sizeof(r)))
		return -EFAULT;
	if (r.bitmap_size < PARADISE_PID_BITMAP_MIN ||
	    r.bitmap_size > (64UL * 1024) || !r.bitmap)
		return -EINVAL;

	bitmap = kvzalloc(r.bitmap_size, GFP_KERNEL);
	if (!bitmap)
		return -ENOMEM;

	max_bit = (int)min_t(u64, r.bitmap_size * 8, 65536ULL);
	rcu_read_lock();
	for_each_process(p) {
		int pid = task_pid_nr(p);

		if (pid >= 0 && pid < max_bit) {
			bitmap[pid >> 3] |= 1U << (pid & 7);
			count++;
		}
	}
	rcu_read_unlock();

	r.process_count = count;
	if (copy_to_user((void __user *)(uintptr_t)r.bitmap, bitmap, r.bitmap_size)) {
		kvfree(bitmap);
		return -EFAULT;
	}
	kvfree(bitmap);
	return copy_to_user(ur, &r, sizeof(r)) ? -EFAULT : 0;
}

static long do_is_alive(struct paradise_proc_alive_req __user *ur)
{
	struct paradise_proc_alive_req r;
	struct task_struct *t;

	if (copy_from_user(&r, ur, sizeof(r)))
		return -EFAULT;
	t = zen_get_task(r.pid);
	r.alive = t ? 1 : 0;
	if (t)
		put_task_struct(t);
	return copy_to_user(ur, &r, sizeof(r)) ? -EFAULT : 0;
}

int zen_proc_module_base(pid_t pid, const char *name, u64 *base_out)
{
	struct task_struct *t;
	struct mm_struct *mm;
	struct vm_area_struct *vma;
	char *path;
	unsigned long base = 0;

	if (!name[0])
		return -EINVAL;

	t = zen_get_task(pid);
	if (!t)
		return -ESRCH;
	mm = get_task_mm(t);
	put_task_struct(t);
	if (!mm)
		return -ESRCH;

	path = kmalloc(PATH_MAX, GFP_KERNEL);
	if (!path) {
		mmput(mm);
		return -ENOMEM;
	}

	mmap_read_lock(mm);
	for (vma = mm->mmap; vma; vma = vma->vm_next) {
		struct file *f = vma->vm_file;
		char *p;

		if (!f)
			continue;
		p = d_path(&f->f_path, path, PATH_MAX);
		if (IS_ERR(p))
			continue;
		if (strstr(p, name)) {
			base = vma->vm_start;
			break;
		}
	}
	mmap_read_unlock(mm);
	mmput(mm);
	kfree(path);

	*base_out = base;
	return 0;
}

static long do_module_base(struct zen_conn *c,
			   struct paradise_module_req __user *ur)
{
	struct paradise_module_req r;
	int err;

	if (copy_from_user(&r, ur, sizeof(r)))
		return -EFAULT;
	r.name[sizeof(r.name) - 1] = 0;
	err = zen_proc_module_base(c->target_pid, r.name, &r.base);
	if (err)
		return err;
	return copy_to_user(ur, &r, sizeof(r)) ? -EFAULT : 0;
}

int zen_proc_mem(pid_t pid, u64 addr, void __user *ubuf, u64 size, bool write,
		 u64 *nio)
{
	struct task_struct *t;
	struct mm_struct *mm;
	void *kbuf;
	int len, n;
	int err = 0;

	if (!size || size > 16UL * 1024 * 1024 || !ubuf)
		return -EINVAL;
	len = (int)size;

	t = zen_get_task(pid);
	if (!t)
		return -ESRCH;

	if (write) {
		kbuf = memdup_user(ubuf, len);
		if (IS_ERR(kbuf)) {
			put_task_struct(t);
			return PTR_ERR(kbuf);
		}
	} else {
		kbuf = kvmalloc(len, GFP_KERNEL);
		if (!kbuf) {
			put_task_struct(t);
			return -ENOMEM;
		}
	}

	mm = get_task_mm(t);
	put_task_struct(t);
	if (!mm) {
		err = -ESRCH;
		goto out;
	}

	n = access_remote_vm(mm, (unsigned long)addr, kbuf, len,
			     FOLL_FORCE | (write ? FOLL_WRITE : 0));
	mmput(mm);
	if (n < 0) {
		err = n;
		goto out;
	}

	if (!write && n > 0 && copy_to_user(ubuf, kbuf, n)) {
		err = -EFAULT;
		goto out;
	}
	*nio = n;
out:
	kvfree(kbuf);
	return err;
}

static long do_mem(struct zen_conn *c, struct paradise_mem_req __user *ur,
		   bool write)
{
	struct paradise_mem_req r;
	int err;

	if (copy_from_user(&r, ur, sizeof(r)))
		return -EFAULT;
	err = zen_proc_mem(c->target_pid, r.addr,
			   (void __user *)(uintptr_t)r.buf, r.size, write,
			   &r.nio);
	if (err)
		return err;
	return copy_to_user(ur, &r, sizeof(r)) ? -EFAULT : 0;
}

long zen_proc_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct zen_conn *c = zen_conn(file);

	switch (_IOC_NR(cmd)) {
	case 0x01: return do_get_pid((void __user *)arg);
	case 0x02: return do_list_procs((void __user *)arg);
	case 0x03: return do_is_alive((void __user *)arg);
	case 0x04: return do_module_base(c, (void __user *)arg);
	case 0x05: return do_mem(c, (void __user *)arg, false);
	case 0x06: return do_mem(c, (void __user *)arg, true);
	default:   return -ENOTTY;
	}
}
