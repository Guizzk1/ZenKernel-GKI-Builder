// SPDX-License-Identifier: GPL-2.0-only
/*
 * zen_gyro.c - offsets gyroscope X/Y axes through a kprobe on input_event().
 * No edits to drivers/input/input.c: the EV_ABS value argument is adjusted
 * before the input core processes it.
 */
#include <linux/kernel.h>
#include <linux/errno.h>
#include <linux/limits.h>
#include <linux/input.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/kprobes.h>
#include <linux/mutex.h>
#include <linux/device/class.h>
#include <asm/barrier.h>
#include <asm/ptrace.h>
#include <uapi/linux/paradise_uapi.h>
#include "zen_common.h"

static struct input_dev *g_dev;
static bool g_probe_ok;
static DEFINE_MUTEX(g_lock);
static s32 g_ox, g_oy;
static u32 g_mask;
static bool g_on;
static struct kprobe g_kp = {
	.symbol_name = "input_event",
	.pre_handler = NULL,
};

static int zen_g_match(struct device *dev, const void *data)
{
	struct input_dev *idev = to_input_dev(dev);
	const char *name;

	if (!idev)
		return 0;
	if (!test_bit(EV_ABS, idev->evbit))
		return 0;
	if (test_bit(ABS_MT_SLOT, idev->absbit))
		return 0;
	if (test_bit(INPUT_PROP_ACCELEROMETER, idev->propbit))
		return 0;
	name = idev->name;
	if (name && (strstr(name, "gyro") || strstr(name, "Gyro") ||
		     strstr(name, "GYRO")))
		return 1;
	if (name && (strstr(name, "accel") || strstr(name, "Accel") ||
		     strstr(name, "ACCEL")))
		return 0;
	if (test_bit(ABS_RX, idev->absbit) && test_bit(ABS_RY, idev->absbit))
		return 1;
	if (test_bit(ABS_X, idev->absbit) && test_bit(ABS_Y, idev->absbit))
		return 1;
	return 0;
}

static void zen_g_find(void)
{
	struct device *d;

	if (g_dev)
		return;
	d = class_find_device(&input_class, NULL, NULL, zen_g_match);
	if (d) {
		/* Keep the device reference for the lifetime of the built-in. */
		g_dev = to_input_dev(d);
	}
}

/* Decode IEEE-754 binary32 bits to a signed integer using integer math. */
static s32 zen_float_bits_to_s32(u32 bits)
{
	u32 sign = bits >> 31;
	u32 exp = (bits >> 23) & 0xff;
	u32 frac = bits & 0x7fffff;
	u64 mant, mag;
	u64 limit;
	int shift;
	s64 val;

	if (exp == 0)
		return 0;	/* zero or denormal rounds to 0 */
	if (exp == 0xff)
		return 0;	/* NaN/Inf: no sane offset */
	mant = (1ULL << 23) | frac;
	shift = (int)exp - 127 - 23;
	if (shift >= 0) {
		if (shift > 40 || mant > (U64_MAX >> shift))
			return sign ? INT_MIN : INT_MAX;
		mag = mant << shift;
	} else {
		int rshift = -shift;

		mag = (rshift >= 64) ? 0 : (mant >> rshift);
	}
	limit = sign ? 2147483648ULL : 2147483647ULL;
	if (mag > limit)
		return sign ? INT_MIN : INT_MAX;
	val = (s64)mag;
	if (sign)
		val = -val;
	return (s32)val;
}

/* input_event(struct input_dev *dev, unsigned type, unsigned code, int value)
 * x0=dev x1=type x2=code x3=value */
static int zen_g_pre(struct kprobe *kp, struct pt_regs *regs)
{
	struct input_dev *dev;
	unsigned int type, code;
	u32 mask;
	s32 ox, oy;

	if (!READ_ONCE(g_on))
		return 0;
	/* Paired with smp_wmb() after the offsets/mask writes in do_gyro(). */
	smp_rmb();
	type = (unsigned int)regs->regs[1];
	if (type != EV_ABS)
		return 0;
	dev = (struct input_dev *)regs->regs[0];
	if (dev != READ_ONCE(g_dev))
		return 0;

	code = (unsigned int)regs->regs[2];
	mask = READ_ONCE(g_mask);
	ox = READ_ONCE(g_ox);
	oy = READ_ONCE(g_oy);

	if (code == ABS_X && (mask & PARADISE_GYRO_MASK_GYRO))
		regs->regs[3] = (u32)((u32)regs->regs[3] + (u32)ox);
	else if (code == ABS_Y && (mask & PARADISE_GYRO_MASK_GYRO))
		regs->regs[3] = (u32)((u32)regs->regs[3] + (u32)oy);
	else if (code == ABS_RX && (mask & PARADISE_GYRO_MASK_UNCAL))
		regs->regs[3] = (u32)((u32)regs->regs[3] + (u32)ox);
	else if (code == ABS_RY && (mask & PARADISE_GYRO_MASK_UNCAL))
		regs->regs[3] = (u32)((u32)regs->regs[3] + (u32)oy);
	return 0;
}

int zen_gyro_init(void)
{
	int ret;

	g_kp.pre_handler = zen_g_pre;
	ret = register_kprobe(&g_kp);
	g_probe_ok = (ret == 0);
	return ret;
}

int zen_gyro_set(u32 xf, u32 yf, u32 type_mask, u32 enable)
{
	s32 x, y;
	u32 mask;

	mutex_lock(&g_lock);
	if (enable) {
		if (!READ_ONCE(g_probe_ok)) {
			mutex_unlock(&g_lock);
			return -EOPNOTSUPP;
		}
		zen_g_find();
		if (!g_dev) {
			mutex_unlock(&g_lock);
			return -ENODEV;
		}
	}
	x = zen_float_bits_to_s32(xf);
	y = zen_float_bits_to_s32(yf);
	mask = type_mask ? type_mask : PARADISE_GYRO_MASK_ALL;
	WRITE_ONCE(g_ox, x);
	WRITE_ONCE(g_oy, y);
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
