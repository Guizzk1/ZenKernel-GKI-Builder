// SPDX-License-Identifier: GPL-2.0-only
/*
 * zen_gyro.c - gyroscope axis offsets applied to outgoing sensor events.
 *
 * The original Paradise module does not hook the input layer.  It places a
 * kprobe on __arm64_sys_sendto, the syscall path used by Android's BitTube
 * (send() -> sendto()) to deliver sensors_event_t batches to applications.
 * Each record is 104 bytes:
 *   +0x08 int32 type   (4 = gyroscope, 16 = uncalibrated gyroscope)
 *   +0x18 float x      (first float of the sensors_event_t data union)
 *   +0x1c float y
 * Matching records get the configured X/Y offsets added (IEEE-754 binary32)
 * before the original syscall copies the user buffer to the socket.
 *
 * The pre-handler runs in kprobe context, where sleeping or touching the FP
 * unit is not safe.  Records are read/written with the *_nofault helpers and
 * the float addition is done with integer arithmetic, matching the original.
 */
#include <linux/kernel.h>
#include <linux/errno.h>
#include <linux/limits.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/kprobes.h>
#include <linux/mutex.h>
#include <linux/atomic.h>
#include <linux/sched.h>
#include <asm/barrier.h>
#include <asm/ptrace.h>
#include <uapi/linux/paradise_uapi.h>
#include "zen_common.h"

#define ZEN_GYRO_RECORD_SIZE	104U
#define ZEN_GYRO_MAX_LEN	(2U * 1024U * 1024U)
#define ZEN_GYRO_TYPE_OFF	8U
#define ZEN_GYRO_X_OFF		24U
#define ZEN_GYRO_Y_OFF		28U
#define ZEN_SENSOR_GYRO		4U
#define ZEN_SENSOR_GYRO_UNCAL	16U

static bool g_probe_ok;
static DEFINE_MUTEX(g_lock);
static bool g_on;
static u32 g_mask;
static u32 g_xf;
static u32 g_yf;
static struct kprobe g_kp = {
	.symbol_name = "__arm64_sys_sendto",
	.pre_handler = NULL,
};

/* Temporary diagnostics (rate-limited) to trace the gyro hook path. */
static atomic_t g_dbg_calls = ATOMIC_INIT(0);
static atomic_t g_dbg_candidates = ATOMIC_INIT(0);
static atomic_t g_dbg_matches = ATOMIC_INIT(0);
static atomic_t g_dbg_errors = ATOMIC_INIT(0);
static atomic_t g_dbg_sets = ATOMIC_INIT(0);

/* IEEE-754 binary32 addition using integer math only (kprobe-safe). */
static u32 zen_fadd_bits(u32 a, u32 b)
{
	u32 sa = a & 0x80000000U;
	u32 sb = b & 0x80000000U;
	s32 ea = (s32)((a >> 23) & 0xffU);
	s32 eb = (s32)((b >> 23) & 0xffU);
	u32 fa = a & 0x7fffffU;
	u32 fb = b & 0x7fffffU;
	u32 ma, mb, sign;
	u32 guard, rest, frac, rem, half, rmask;
	u64 x, y, s, mant;
	s32 diff, k;

	/* NaN / infinity handling. */
	if (ea == 0xff || eb == 0xff) {
		if (ea == 0xff && fa)
			return a | 0x00400000U;
		if (eb == 0xff && fb)
			return b | 0x00400000U;
		if (ea == 0xff && eb == 0xff)
			return (sa != sb) ? 0x7fc00000U : a;
		return (ea == 0xff) ? a : b;
	}

	/* Zero operands. */
	if ((a & 0x7fffffffU) == 0) {
		if ((b & 0x7fffffffU) == 0)
			return (sa == sb) ? sa : 0;
		return b;
	}
	if ((b & 0x7fffffffU) == 0)
		return a;

	/* Normalize subnormals so both significands have bit 23 set. */
	if (ea == 0) {
		ma = fa;
		ea = 1;
		while (!(ma & 0x800000U)) {
			ma <<= 1;
			ea--;
		}
	} else {
		ma = fa | 0x800000U;
	}
	if (eb == 0) {
		mb = fb;
		eb = 1;
		while (!(mb & 0x800000U)) {
			mb <<= 1;
			eb--;
		}
	} else {
		mb = fb | 0x800000U;
	}

	/* Order by magnitude so (ea, ma) >= (eb, mb). */
	if (ea < eb || (ea == eb && ma < mb)) {
		u32 ts = sa;
		u32 tm;
		s32 te = ea;

		sa = sb;
		sb = ts;
		ea = eb;
		eb = te;
		tm = ma;
		ma = mb;
		mb = tm;
	}

	/* Scale to 27 bits: 24-bit significand plus 3 rounding bits. */
	x = (u64)ma << 3;
	diff = ea - eb;
	if (diff >= 27) {
		y = 1;	/* smaller operand collapses into sticky */
	} else {
		u64 m = (u64)mb << 3;

		y = m >> diff;
		if (diff > 0 && (m & ((1ULL << diff) - 1)))
			y |= 1;
	}

	if (sa == sb) {
		s = x + y;
		if (s & (1ULL << 27)) {
			s = (s >> 1) | (s & 1);
			ea++;
		}
	} else {
		s = x - y;
		if (s == 0)
			return 0;	/* exact cancellation rounds to +0 */
		while (!(s & (1ULL << 26))) {
			s <<= 1;
			ea--;
		}
	}

	/* Round to nearest, ties to even. */
	guard = (u32)((s >> 2) & 1);
	rest = (u32)(s & 3);
	mant = (s >> 3) & 0xffffffULL;
	if (guard && (rest || (mant & 1))) {
		mant++;
		if (mant == 0x1000000ULL) {
			mant >>= 1;
			ea++;
		}
	}
	sign = sa;

	/* Subnormal result (or underflow to signed zero). */
	if (ea <= 0) {
		k = 1 - ea;
		if (k >= 32)
			return sign;
		rmask = (1U << k) - 1;
		half = 1U << (k - 1);
		rem = (u32)mant & rmask;
		frac = (u32)mant >> k;
		if (rem > half || (rem == half && (frac & 1)))
			frac++;
		if (frac & 0x800000U)
			return sign | (1U << 23);
		return sign | frac;
	}
	if (ea >= 255)
		return sign | 0x7f800000U;
	return sign | ((u32)ea << 23) | (u32)(mant & 0x7fffffU);
}

/*
 * __arm64_sys_sendto(const struct pt_regs *regs): regs->regs[0] at probe
 * entry is the pointer to the syscall pt_regs.  The syscall arguments are
 * regs[1] = buf, regs[2] = len.
 */
static int zen_gyro_pre(struct kprobe *kp, struct pt_regs *regs)
{
	struct pt_regs *uregs;
	u8 __user *ubuf;
	u64 len, off;
	u32 mask, xb, yb;

	(void)kp;
	if (!READ_ONCE(g_on))
		return 0;
	/* Paired with smp_wmb() after the writes in zen_gyro_set(). */
	smp_rmb();
	mask = READ_ONCE(g_mask);
	xb = READ_ONCE(g_xf);
	yb = READ_ONCE(g_yf);
	if (!mask)
		return 0;

	uregs = (struct pt_regs *)regs->regs[0];
	if (!uregs)
		return 0;
	ubuf = (u8 __user *)uregs->regs[1];
	len = uregs->regs[2];
	if (!ubuf || !len || len > ZEN_GYRO_MAX_LEN)
		return 0;

	if (atomic_inc_return(&g_dbg_calls) <= 8) {
		u32 first_type = 0;
		int cerr = -EINVAL;

		if (len >= ZEN_GYRO_TYPE_OFF + sizeof(first_type))
			cerr = copy_from_user_nofault(&first_type,
						      ubuf + ZEN_GYRO_TYPE_OFF,
						      sizeof(first_type));
		pr_info("zen_gyro_pre: call comm=%s len=%llu buf=%px type0=%u err=%d\n",
			current->comm, len, ubuf, first_type, cerr);
	}
	if (len % ZEN_GYRO_RECORD_SIZE)
		return 0;
	if (atomic_inc_return(&g_dbg_candidates) <= 8)
		pr_info("zen_gyro_pre: candidate comm=%s len=%llu buf=%px\n",
			current->comm, len, ubuf);

	for (off = 0; off < len; off += ZEN_GYRO_RECORD_SIZE) {
		u8 rec[ZEN_GYRO_RECORD_SIZE];
		u32 type, v, oldx, oldy, newx, newy;

		if (copy_from_user_nofault(rec, ubuf + off, sizeof(rec))) {
			if (atomic_inc_return(&g_dbg_errors) <= 8)
				pr_info("zen_gyro_pre: copy_from failed off=%llu len=%llu\n",
					off, len);
			break;
		}
		memcpy(&type, rec + ZEN_GYRO_TYPE_OFF, sizeof(type));
		if (!((type == ZEN_SENSOR_GYRO &&
		       (mask & PARADISE_GYRO_MASK_GYRO)) ||
		      (type == ZEN_SENSOR_GYRO_UNCAL &&
		       (mask & PARADISE_GYRO_MASK_UNCAL))))
			continue;

		memcpy(&v, rec + ZEN_GYRO_X_OFF, sizeof(v));
		oldx = v;
		newx = zen_fadd_bits(v, xb);
		memcpy(rec + ZEN_GYRO_X_OFF, &newx, sizeof(newx));
		memcpy(&v, rec + ZEN_GYRO_Y_OFF, sizeof(v));
		oldy = v;
		newy = zen_fadd_bits(v, yb);
		memcpy(rec + ZEN_GYRO_Y_OFF, &newy, sizeof(newy));

		if (atomic_inc_return(&g_dbg_matches) <= 12)
			pr_info("zen_gyro_pre: hit comm=%s type=%u x=%08x->%08x y=%08x->%08x mask=%x xf=%08x yf=%08x\n",
				current->comm, type, oldx, newx, oldy, newy,
				mask, xb, yb);

		if (copy_to_user_nofault(ubuf + off, rec, sizeof(rec))) {
			if (atomic_inc_return(&g_dbg_errors) <= 8)
				pr_info("zen_gyro_pre: copy_to failed off=%llu len=%llu\n",
					off, len);
			break;
		}
	}
	return 0;
}

int zen_gyro_init(void)
{
	int ret;

	g_kp.pre_handler = zen_gyro_pre;
	ret = register_kprobe(&g_kp);
	g_probe_ok = (ret == 0);
	pr_info("zen_gyro_init: register_kprobe(%s)=%d\n",
		g_kp.symbol_name, ret);
	return ret;
}

int zen_gyro_set(u32 xf, u32 yf, u32 type_mask, u32 enable)
{
	u32 mask;
	bool probe_ok = READ_ONCE(g_probe_ok);

	if (atomic_inc_return(&g_dbg_sets) <= 16 || (enable && !probe_ok))
		pr_info("zen_gyro_set: probe_ok=%d enable=%u mask=%u xf=%08x yf=%08x\n",
			probe_ok, enable, type_mask, xf, yf);

	mutex_lock(&g_lock);
	if (enable && !probe_ok) {
		mutex_unlock(&g_lock);
		return -EOPNOTSUPP;
	}
	mask = type_mask ? type_mask : PARADISE_GYRO_MASK_ALL;
	WRITE_ONCE(g_xf, xf);
	WRITE_ONCE(g_yf, yf);
	WRITE_ONCE(g_mask, mask);
	smp_wmb();
	WRITE_ONCE(g_on, enable ? true : false);
	mutex_unlock(&g_lock);
	return 0;
}

static long do_gyro(struct file *file, struct paradise_gyro_req __user *ur)
{
	struct paradise_gyro_req r;

	(void)file;
	if (copy_from_user(&r, ur, sizeof(r)))
		return -EFAULT;
	return zen_gyro_set(r.xf, r.yf, r.type_mask, r.enable);
}

long zen_gyro_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	(void)file;

	switch (_IOC_NR(cmd)) {
	case 0x0b: return do_gyro(file, (void __user *)arg);
	default:   return -ENOTTY;
	}
}
