// SPDX-License-Identifier: GPL-2.0-only
/*
 * zen_touch.c - multi-touch (protocol B) injection into the real touchscreen.
 * No device node, no sysfs or proc entry: the input device is located through
 * input_class and fed with input_event().
 */
#include <linux/kernel.h>
#include <linux/errno.h>
#include <linux/slab.h>
#include <linux/input.h>
#include <linux/uaccess.h>
#include <linux/device.h>
#include <linux/mutex.h>
#include <uapi/linux/paradise_uapi.h>
#include "zen_common.h"

#define ZEN_TOUCH_MAX_SLOTS 10

static struct input_dev *g_t;
static DEFINE_MUTEX(g_lock);
static int g_xm[2], g_ym[2];
static u32 g_screen_x, g_screen_y;
static u16 g_active_mask;
static int g_next_tracking_id = 1;

static int zen_t_match(struct device *dev, const void *data)
{
	struct input_dev *idev = to_input_dev(dev);

	if (!idev)
		return 0;
	if (!test_bit(EV_ABS, idev->evbit))
		return 0;
	if (!test_bit(ABS_MT_SLOT, idev->absbit) ||
	    !test_bit(ABS_MT_POSITION_X, idev->absbit) ||
	    !test_bit(ABS_MT_POSITION_Y, idev->absbit))
		return 0;
	if (test_bit(INPUT_PROP_BUTTONPAD, idev->propbit))
		return 0;
	return 1;
}

static void zen_t_find(void)
{
	struct device *d;

	if (g_t)
		return;
	d = class_find_device(&input_class, NULL, NULL, zen_t_match);
	if (d) {
		/* Keep the device reference for the lifetime of the built-in. */
		g_t = to_input_dev(d);
		g_xm[0] = input_abs_get_min(g_t, ABS_MT_POSITION_X);
		g_xm[1] = input_abs_get_max(g_t, ABS_MT_POSITION_X);
		g_ym[0] = input_abs_get_min(g_t, ABS_MT_POSITION_Y);
		g_ym[1] = input_abs_get_max(g_t, ABS_MT_POSITION_Y);
	}
}

static void zen_t_slot_down(struct input_dev *dev, int slot, int x, int y)
{
	input_event(dev, EV_ABS, ABS_MT_SLOT, slot);
	input_event(dev, EV_ABS, ABS_MT_TRACKING_ID, g_next_tracking_id++);
	input_event(dev, EV_ABS, ABS_MT_POSITION_X, x);
	input_event(dev, EV_ABS, ABS_MT_POSITION_Y, y);
}

static void zen_t_slot_move(struct input_dev *dev, int slot, int x, int y)
{
	input_event(dev, EV_ABS, ABS_MT_SLOT, slot);
	input_event(dev, EV_ABS, ABS_MT_POSITION_X, x);
	input_event(dev, EV_ABS, ABS_MT_POSITION_Y, y);
}

static void zen_t_slot_up(struct input_dev *dev, int slot)
{
	input_event(dev, EV_ABS, ABS_MT_SLOT, slot);
	input_event(dev, EV_ABS, ABS_MT_TRACKING_ID, -1);
}

/* Protocol B: one SYN_REPORT per update; BTN_TOUCH only on empty<->non-empty. */
static void zen_t_finish(struct input_dev *dev, u16 old_mask, u16 new_mask)
{
	if ((old_mask == 0) != (new_mask == 0))
		input_event(dev, EV_KEY, BTN_TOUCH, new_mask ? 1 : 0);
	input_event(dev, EV_SYN, SYN_REPORT, 0);
}

static int zen_t_scale(s32 pos, u32 screen, int min, int max)
{
	u64 span, v;

	if (max <= min)
		return min;
	if (screen <= 1)
		return min;
	if (pos <= 0)
		return min;
	if ((u32)pos >= screen)
		return max;
	span = (u64)(max - min);
	v = (u64)(u32)pos * span / (u64)(screen - 1);
	return min + (int)v;
}

static long do_init(struct paradise_touch_init_req __user *ur)
{
	struct paradise_touch_init_req r;

	if (copy_from_user(&r, ur, sizeof(r)))
		return -EFAULT;
	if (r.abs_screen_x <= 1 || r.abs_screen_y <= 1)
		return -EINVAL;

	mutex_lock(&g_lock);
	zen_t_find();
	if (!g_t) {
		mutex_unlock(&g_lock);
		return -ENODEV;
	}
	g_screen_x = r.abs_screen_x;
	g_screen_y = r.abs_screen_y;
	mutex_unlock(&g_lock);
	return 0;
}

int zen_touch_abs_max(u32 *mx, u32 *my)
{
	mutex_lock(&g_lock);
	zen_t_find();
	if (!g_t) {
		mutex_unlock(&g_lock);
		return -ENODEV;
	}
	*mx = (u32)g_xm[1];
	*my = (u32)g_ym[1];
	mutex_unlock(&g_lock);
	return 0;
}

int zen_touch_event(u32 cmd, s32 x, s32 y, u16 mask_in)
{
	struct input_dev *dev;
	u16 mask, old_mask, new_mask;
	int slot;
	bool changed = false;

	if (cmd < 2 || cmd > 4)
		return -EINVAL;

	mask = mask_in & ((1U << ZEN_TOUCH_MAX_SLOTS) - 1);
	if (!mask)
		mask = 1U << (ZEN_TOUCH_MAX_SLOTS - 1);

	mutex_lock(&g_lock);
	zen_t_find();
	if (!g_t) {
		mutex_unlock(&g_lock);
		return -ENODEV;
	}
	dev = g_t;
	old_mask = g_active_mask;
	new_mask = old_mask;
	for (slot = 0; slot < ZEN_TOUCH_MAX_SLOTS; slot++) {
		u16 bit = 1U << slot;

		if (!(mask & bit))
			continue;
		if (cmd == 2) {
			if (old_mask & bit)
				continue;
			zen_t_slot_down(dev, slot, x, y);
			new_mask |= bit;
			changed = true;
		} else if (cmd == 3) {
			if (!(old_mask & bit))
				continue;
			zen_t_slot_move(dev, slot, x, y);
			changed = true;
		} else {
			if (!(old_mask & bit))
				continue;
			zen_t_slot_up(dev, slot);
			new_mask &= ~bit;
			changed = true;
		}
	}
	if (changed) {
		g_active_mask = new_mask;
		zen_t_finish(dev, old_mask, new_mask);
	}
	mutex_unlock(&g_lock);
	return 0;
}

static long do_event(struct paradise_touch_req __user *ur)
{
	struct paradise_touch_req r;

	if (copy_from_user(&r, ur, sizeof(r)))
		return -EFAULT;
	return zen_touch_event(r.command, (s32)r.x, (s32)r.y, r.mask);
}

static long do_slot(unsigned int nr, struct paradise_touch_slot_req __user *ur)
{
	struct paradise_touch_slot_req r;
	struct input_dev *dev;
	u16 old_mask, new_mask, bit;
	int x, y;
	bool down = (nr == 0x0c);
	bool move = (nr == 0x0d);

	if (copy_from_user(&r, ur, sizeof(r)))
		return -EFAULT;
	if (r.slot >= ZEN_TOUCH_MAX_SLOTS)
		return -EINVAL;

	mutex_lock(&g_lock);
	zen_t_find();
	if (!g_t) {
		mutex_unlock(&g_lock);
		return -ENODEV;
	}
	dev = g_t;
	old_mask = g_active_mask;
	new_mask = old_mask;
	bit = 1U << r.slot;

	if (down) {
		/* A second touch_down on an active slot must not move it. */
		if (old_mask & bit) {
			mutex_unlock(&g_lock);
			return 0;
		}
		if (g_screen_x <= 1 || g_screen_y <= 1) {
			mutex_unlock(&g_lock);
			return -EINVAL;
		}
		x = zen_t_scale(r.x, g_screen_x, g_xm[0], g_xm[1]);
		y = zen_t_scale(r.y, g_screen_y, g_ym[0], g_ym[1]);
		zen_t_slot_down(dev, r.slot, x, y);
		new_mask |= bit;
		g_active_mask = new_mask;
		zen_t_finish(dev, old_mask, new_mask);
	} else if (move) {
		if (!(old_mask & bit)) {
			mutex_unlock(&g_lock);
			return 0;
		}
		if (g_screen_x <= 1 || g_screen_y <= 1) {
			mutex_unlock(&g_lock);
			return -EINVAL;
		}
		x = zen_t_scale(r.x, g_screen_x, g_xm[0], g_xm[1]);
		y = zen_t_scale(r.y, g_screen_y, g_ym[0], g_ym[1]);
		zen_t_slot_move(dev, r.slot, x, y);
		g_active_mask = new_mask;
		zen_t_finish(dev, old_mask, new_mask);
	} else {
		if (!(old_mask & bit)) {
			mutex_unlock(&g_lock);
			return 0;
		}
		zen_t_slot_up(dev, r.slot);
		new_mask &= ~bit;
		g_active_mask = new_mask;
		zen_t_finish(dev, old_mask, new_mask);
	}
	mutex_unlock(&g_lock);
	return 0;
}

long zen_touch_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	(void)file;

	switch (_IOC_NR(cmd)) {
	case 0x09: return do_init((void __user *)arg);
	case 0x0a: return do_event((void __user *)arg);
	case 0x0c:
	case 0x0d:
	case 0x0e: return do_slot(_IOC_NR(cmd), (void __user *)arg);
	default:   return -ENOTTY;
	}
}
