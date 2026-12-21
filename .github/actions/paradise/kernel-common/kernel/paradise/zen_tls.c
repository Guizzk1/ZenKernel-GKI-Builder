// SPDX-License-Identifier: GPL-2.0-only
/* zen_tls.c - TPIDR_EL0 and Pointer Authentication keys (arm64 5.10) */
#include <linux/kernel.h>
#include <linux/errno.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/uaccess.h>
#include <linux/pid.h>
#include <uapi/linux/paradise_uapi.h>
#include "zen_common.h"

#ifdef CONFIG_ARM64
#include <asm/barrier.h>
#include <asm/processor.h>
#include <asm/pointer_auth.h>
#include <asm/cpufeature.h>
#include <asm/cputype.h>
#include <asm/sysreg.h>

static unsigned long zen_tpidr(struct task_struct *t)
{
	/* 5.10 arm64 keeps TPIDR_EL0 in thread.uw.tp_value across switches */
	return READ_ONCE(t->thread.uw.tp_value);
}

#ifdef CONFIG_ARM64_PTR_AUTH
/*
 * PAC algorithm probe matching the original module: ID_AA64ISAR2_EL1
 * bits [11:8] -> 3, else ID_AA64ISAR1_EL1 bits [27:24] -> 5, else a MIDR
 * PartNum table fallback (3 for the listed cores, 5 otherwise).
 */
static u32 zen_pac_algo(void)
{
	u32 part;

	if (read_cpuid(ID_AA64ISAR2_EL1) & 0xf00)
		return 3;
	if (read_cpuid(ID_AA64ISAR1_EL1) & 0xf000000)
		return 5;
	part = MIDR_PARTNUM(read_cpuid_id());
	if (part >= 0xd4d && part <= 0xd87 &&
	    ((0x0538000000000003ULL >> (part - 0xd4d)) & 1))
		return 3;
	return 5;
}

static int zen_pac_get(struct task_struct *t, u32 key, u64 *lo, u64 *hi,
		       u32 *algo)
{
	if (key == PARADISE_PAC_GA) {
		if (!system_supports_generic_auth())
			return -EOPNOTSUPP;
		*lo = t->thread.keys_user.apga.lo;
		*hi = t->thread.keys_user.apga.hi;
	} else if (key == PARADISE_PAC_IA) {
		if (!system_supports_address_auth())
			return -EOPNOTSUPP;
		*lo = t->thread.keys_user.apia.lo;
		*hi = t->thread.keys_user.apia.hi;
	} else {
		return -EINVAL;
	}

	if (algo)
		*algo = zen_pac_algo();
	return 0;
}

static int zen_pac_set(struct task_struct *t, u32 key, u64 lo, u64 hi)
{
	if (key == PARADISE_PAC_GA) {
		if (!system_supports_generic_auth())
			return -EOPNOTSUPP;
		t->thread.keys_user.apga.lo = lo;
		t->thread.keys_user.apga.hi = hi;
		if (t == current) {
			write_sysreg_s(lo, SYS_APGAKEYLO_EL1);
			write_sysreg_s(hi, SYS_APGAKEYHI_EL1);
			isb();
		}
	} else if (key == PARADISE_PAC_IA) {
		if (!system_supports_address_auth())
			return -EOPNOTSUPP;
		t->thread.keys_user.apia.lo = lo;
		t->thread.keys_user.apia.hi = hi;
		if (t == current) {
			write_sysreg_s(lo, SYS_APIAKEYLO_EL1);
			write_sysreg_s(hi, SYS_APIAKEYHI_EL1);
			isb();
		}
	} else {
		return -EINVAL;
	}
	return 0;
}
#endif /* CONFIG_ARM64_PTR_AUTH */
#endif /* CONFIG_ARM64 */

static long do_tpidr(struct paradise_tpidr_req __user *ur)
{
	struct paradise_tpidr_req r;
	struct task_struct *t;

	if (copy_from_user(&r, ur, sizeof(r)))
		return -EFAULT;
	t = zen_get_task(r.tid);
	if (!t)
		return -ESRCH;
#ifdef CONFIG_ARM64
	r.value = zen_tpidr(t);
#else
	r.value = 0;
#endif
	put_task_struct(t);
	return copy_to_user(ur, &r, sizeof(r)) ? -EFAULT : 0;
}

static long do_pac(struct paradise_pac_req __user *ur)
{
	struct paradise_pac_req r;
	struct task_struct *t, *src;
	int err = 0;

	if (copy_from_user(&r, ur, sizeof(r)))
		return -EFAULT;
	if (r.key != PARADISE_PAC_GA && r.key != PARADISE_PAC_IA)
		return -EINVAL;

	t = zen_get_task(r.tid);
	if (!t)
		return -ESRCH;

	if (r.bind) {
		src = zen_get_task(r.target_tid);
		if (!src) {
			put_task_struct(t);
			return -ESRCH;
		}
#ifdef CONFIG_ARM64_PTR_AUTH
		if (r.key == PARADISE_PAC_GA) {
			if (!system_supports_generic_auth()) {
				err = -EOPNOTSUPP;
			} else {
				r.lo = src->thread.keys_user.apga.lo;
				r.hi = src->thread.keys_user.apga.hi;
				err = zen_pac_set(t, r.key, r.lo, r.hi);
			}
		} else {
			if (!system_supports_address_auth()) {
				err = -EOPNOTSUPP;
			} else {
				r.lo = src->thread.keys_user.apia.lo;
				r.hi = src->thread.keys_user.apia.hi;
				err = zen_pac_set(t, r.key, r.lo, r.hi);
			}
		}
#else
		err = -EOPNOTSUPP;
#endif
		put_task_struct(src);
	} else {
#ifdef CONFIG_ARM64_PTR_AUTH
		err = zen_pac_get(t, r.key, &r.lo, &r.hi, &r.algo);
#else
		err = -EOPNOTSUPP;
#endif
	}
	put_task_struct(t);
	if (err)
		return err;
	r.reserved = 0;
	return copy_to_user(ur, &r, sizeof(r)) ? -EFAULT : 0;
}

int zen_tls_pac_get(pid_t tid, u32 key, u64 *lo, u64 *hi, u32 *algo)
{
	struct task_struct *t;
	int err;

	if (key != PARADISE_PAC_GA && key != PARADISE_PAC_IA)
		return -EINVAL;
	t = zen_get_task(tid);
	if (!t)
		return -ESRCH;
#ifdef CONFIG_ARM64_PTR_AUTH
	err = zen_pac_get(t, key, lo, hi, algo);
#else
	err = -EOPNOTSUPP;
#endif
	put_task_struct(t);
	return err;
}

int zen_tls_pac_bind(pid_t tid, pid_t src_tid, u32 key)
{
	struct task_struct *t, *src;
	int err = 0;

	if (key != PARADISE_PAC_GA && key != PARADISE_PAC_IA)
		return -EINVAL;
	t = zen_get_task(tid);
	if (!t)
		return -ESRCH;
	src = zen_get_task(src_tid);
	if (!src) {
		put_task_struct(t);
		return -ESRCH;
	}
#ifdef CONFIG_ARM64_PTR_AUTH
	if (key == PARADISE_PAC_GA) {
		if (!system_supports_generic_auth())
			err = -EOPNOTSUPP;
		else
			err = zen_pac_set(t, key, src->thread.keys_user.apga.lo,
					  src->thread.keys_user.apga.hi);
	} else {
		if (!system_supports_address_auth())
			err = -EOPNOTSUPP;
		else
			err = zen_pac_set(t, key, src->thread.keys_user.apia.lo,
					  src->thread.keys_user.apia.hi);
	}
#else
	err = -EOPNOTSUPP;
#endif
	put_task_struct(src);
	put_task_struct(t);
	return err;
}

long zen_tls_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	(void)file;

	switch (_IOC_NR(cmd)) {
	case 0x07: return do_tpidr((void __user *)arg);
	case 0x08: return do_pac((void __user *)arg);
	default:   return -ENOTTY;
	}
}
