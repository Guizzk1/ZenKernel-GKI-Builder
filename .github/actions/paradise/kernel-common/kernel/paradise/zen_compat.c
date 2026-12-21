// SPDX-License-Identifier: GPL-2.0-only
/*
 * zen_compat.c - translation for the prebuilt Paradise library ioctl ABI.
 *
 * The library speaks the legacy command types 'W', 'I' and 'K' with their
 * own request layouts.  Each handler copies the legacy request into a kernel
 * buffer, translates it to the port's internal request layout (or calls a
 * kernel-side helper) and writes the expected results back.  The native 'P'
 * ABI in paradise_uapi.h is left untouched.
 */
#include <linux/kernel.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/pid.h>
#include <uapi/linux/paradise_uapi.h>
#include "zen_common.h"

#define ZEN_LEGACY_W 'W'
#define ZEN_LEGACY_I 'I'
#define ZEN_LEGACY_K 'K'

/* ---- legacy request layouts ---- */

struct zen_legacy_pid_req {
	__u32 pid;
	char name[256];
};

struct zen_legacy_module_req {
	__u32 pid;
	char name[256];
	__u32 reserved0;
	__u64 base;
	__u64 reserved1;
	__u32 flags;
	__u32 reserved2;
};

struct zen_legacy_mem_read_req {
	__u32 pid;
	__u32 reserved;
	__u64 addr;
	__u64 buf;
	__u64 size;
	__u64 nio;
};

struct zen_legacy_mem_write_req {
	__u32 pid;
	__u32 reserved;
	__u64 buf;
	__u64 addr;
	__u64 size;
	__u64 nio;
};

struct zen_legacy_pac_req {
	__u32 tid;
	__u32 reserved;
	__u64 lo;
	__u64 hi;
	__u32 algo;
	__u32 reserved2;
};

struct zen_legacy_bind_pac_req {
	__u32 tid;
	__u32 target_tid;
};

struct zen_legacy_touch_init_req {
	__u32 x;
	__u32 y;
};

struct zen_legacy_touch_event_req {
	__u32 command;
	__u32 reserved;
	__u32 x;
	__u32 y;
	__u32 mask;
	__u32 reserved2;
};

struct zen_legacy_gyro_req {
	__u32 enable;
	__u32 type_mask;
	__u32 xf;
	__u32 yf;
};

struct zen_legacy_bp_set_record_req {
	__u32 point_index;
	__u32 record_index;
	__u32 reserved[2];
	struct paradise_bp_record record;
};

struct zen_legacy_coord_req {
	__u64 after_sequence;
	__u64 newest_sequence;
	__u32 capacity;
	__u32 count_out;
	__u64 samples;
};

struct zen_legacy_ipi_write_req {
	__u32 tid;
	__u32 mode;
	__u32 reg_idx;
	__u32 reserved;
	__u64 value;
	__u64 target_pc;
	__u32 valid;
	__u32 reserved2;
};

struct zen_legacy_ipi_write_qreg_req {
	__u32 tid;
	__u32 reg_idx;
	__u8 value[16];
	__u32 valid;
	__u32 reserved;
};

struct zen_legacy_udp_init_req {
	__s32 pid;
	__u32 reserved;
	__u16 min_payload;
	__u16 max_payload;
	__u32 reserved2;
};

/* ---- process / memory ---- */

static long compat_get_pid(unsigned long arg)
{
	struct zen_legacy_pid_req r;

	if (copy_from_user(&r, (void __user *)arg, sizeof(r)))
		return -EFAULT;
	r.name[sizeof(r.name) - 1] = 0;
	r.pid = (u32)zen_proc_find_pid(r.name);
	return copy_to_user((void __user *)arg, &r, sizeof(r)) ?
		-EFAULT : 0;
}

static long compat_module_base(struct zen_conn *c, unsigned long arg)
{
	struct zen_legacy_module_req r;
	u64 base = 0;
	int err;

	if (copy_from_user(&r, (void __user *)arg, sizeof(r)))
		return -EFAULT;
	r.name[sizeof(r.name) - 1] = 0;
	if ((s32)r.pid < 1)
		return -EINVAL;
	c->target_pid = (pid_t)r.pid;
	err = zen_proc_module_base(c->target_pid, r.name, &base);
	if (err)
		return err;
	r.base = base;
	return copy_to_user((void __user *)arg, &r, sizeof(r)) ?
		-EFAULT : 0;
}

static long compat_mem_read(struct zen_conn *c, unsigned long arg)
{
	struct zen_legacy_mem_read_req r;
	u64 nio = 0;
	int err;

	if (copy_from_user(&r, (void __user *)arg, sizeof(r)))
		return -EFAULT;
	if ((s32)r.pid < 1)
		return -EINVAL;
	c->target_pid = (pid_t)r.pid;
	err = zen_proc_mem(c->target_pid, r.addr,
			   (void __user *)(uintptr_t)r.buf, r.size, false,
			   &nio);
	if (err)
		return err;
	r.nio = nio;
	return copy_to_user((void __user *)arg, &r, sizeof(r)) ?
		-EFAULT : 0;
}

static long compat_mem_write(struct zen_conn *c, unsigned long arg)
{
	struct zen_legacy_mem_write_req r;
	u64 nio = 0;
	int err;

	if (copy_from_user(&r, (void __user *)arg, sizeof(r)))
		return -EFAULT;
	if ((s32)r.pid < 1)
		return -EINVAL;
	c->target_pid = (pid_t)r.pid;
	err = zen_proc_mem(c->target_pid, r.addr,
			   (void __user *)(uintptr_t)r.buf, r.size, true,
			   &nio);
	if (err)
		return err;
	r.nio = nio;
	return copy_to_user((void __user *)arg, &r, sizeof(r)) ?
		-EFAULT : 0;
}

/* ---- TLS / pointer authentication ---- */

static long compat_pac(unsigned long arg, u32 key)
{
	struct zen_legacy_pac_req r;
	u64 lo = 0, hi = 0;
	u32 algo = 0;
	int err;

	if (copy_from_user(&r, (void __user *)arg, sizeof(r)))
		return -EFAULT;
	if (!r.tid)
		return -EINVAL;
	err = zen_tls_pac_get(r.tid, key, &lo, &hi, &algo);
	if (err)
		return err;
	r.lo = lo;
	r.hi = hi;
	r.algo = algo;
	r.reserved2 = 0;
	return copy_to_user((void __user *)arg, &r, sizeof(r)) ?
		-EFAULT : 0;
}

static long compat_bind_pac(unsigned long arg)
{
	struct zen_legacy_bind_pac_req r;

	if (copy_from_user(&r, (void __user *)arg, sizeof(r)))
		return -EFAULT;
	if (!r.tid || !r.target_tid)
		return -EINVAL;
	return zen_tls_pac_bind(r.tid, r.target_tid, PARADISE_PAC_GA);
}

/* ---- touch / gyro ---- */

static long compat_touch_init(unsigned long arg)
{
	struct zen_legacy_touch_init_req r;
	int err;

	err = zen_touch_abs_max(&r.x, &r.y);
	if (err)
		return err;
	return copy_to_user((void __user *)arg, &r, sizeof(r)) ?
		-EFAULT : 0;
}

static long compat_touch_event(unsigned long arg)
{
	struct zen_legacy_touch_event_req r;

	if (copy_from_user(&r, (void __user *)arg, sizeof(r)))
		return -EFAULT;
	return zen_touch_event(r.command, (s32)r.x, (s32)r.y,
			       (u16)r.mask);
}

static long compat_gyro(unsigned long arg)
{
	struct zen_legacy_gyro_req r;
	int err;

	if (copy_from_user(&r, (void __user *)arg, sizeof(r)))
		return -EFAULT;
	err = zen_gyro_set(r.xf, r.yf, r.type_mask, r.enable);
	if (err)
		return err;
	/* Original do_config_gyro_hook writes back the normalized request. */
	r.enable = r.enable ? 1 : 0;
	if (!r.type_mask)
		r.type_mask = PARADISE_GYRO_MASK_ALL;
	return copy_to_user((void __user *)arg, &r, sizeof(r)) ?
		-EFAULT : 0;
}

/* ---- breakpoints ---- */

static long compat_bp_set(struct file *file, unsigned long arg,
			  bool is_ptebp, bool clone)
{
	struct zen_conn *c = zen_conn(file);
	struct paradise_bp_config cfg;
	struct paradise_bp_set_req req;
	u32 i;

	if (copy_from_user(&cfg, (void __user *)arg, sizeof(cfg)))
		return -EFAULT;
	pr_info("zen_compat_bp: tgid=%d points=%u ptebp=%d clone=%d first=%llx t=%u l=%u s=%u\n",
		(s32)cfg.tgid, cfg.point_count, is_ptebp, clone,
		cfg.points[0].address, cfg.points[0].type,
		cfg.points[0].length, cfg.points[0].scope);
	if ((s32)cfg.tgid < 1)
		return -EINVAL;
	if (cfg.point_count < 1 ||
	    cfg.point_count > PARADISE_BP_MAX_POINTS)
		return -EINVAL;
	memset(&req, 0, sizeof(req));
	req.point_count = cfg.point_count;
	for (i = 0; i < cfg.point_count; i++)
		req.points[i] = cfg.points[i];
	c->target_pid = (pid_t)cfg.tgid;
	if (is_ptebp)
		return zen_ptebp_set(c, &req, clone);
	return zen_hwbp_set(c, &req);
}

static long compat_ptebp_set(struct file *file, unsigned long arg)
{
	return compat_bp_set(file, arg, true, false);
}

static long compat_clonebp_set(struct file *file, unsigned long arg)
{
	return compat_bp_set(file, arg, true, true);
}

static long compat_hwbp_set_record(unsigned long arg)
{
	struct zen_legacy_bp_set_record_req r;

	if (copy_from_user(&r, (void __user *)arg, sizeof(r)))
		return -EFAULT;
	return zen_hwbp_set_record(r.point_index, r.record_index,
				   &r.record);
}

static long compat_ptebp_set_record(unsigned long arg, bool clone)
{
	struct zen_legacy_bp_set_record_req r;

	if (copy_from_user(&r, (void __user *)arg, sizeof(r)))
		return -EFAULT;
	return zen_ptebp_set_record(clone, r.point_index, r.record_index,
				    &r.record);
}

static long compat_hwbp_clear_records(unsigned long arg)
{
	s32 point_index;

	if (copy_from_user(&point_index, (void __user *)arg,
			   sizeof(point_index)))
		return -EFAULT;
	return zen_hwbp_clear_records(point_index);
}

static long compat_ptebp_clear_records(unsigned long arg, bool clone)
{
	s32 point_index;

	if (copy_from_user(&point_index, (void __user *)arg,
			   sizeof(point_index)))
		return -EFAULT;
	return zen_ptebp_clear_records(clone, point_index);
}

static long compat_ptebp_coords(unsigned long arg)
{
	struct zen_legacy_coord_req r;
	struct paradise_coord_req req;
	u64 newest = 0;
	int err;

	if (copy_from_user(&r, (void __user *)arg, sizeof(r)))
		return -EFAULT;
	memset(&req, 0, sizeof(req));
	req.after_sequence = r.after_sequence;
	req.capacity = r.capacity;
	req.samples = r.samples;
	req.kind = 0;
	err = zen_ptebp_coords(&req, &newest);
	if (err)
		return err;
	r.newest_sequence = newest;
	r.count_out = req.count_out;
	return copy_to_user((void __user *)arg, &r, sizeof(r)) ?
		-EFAULT : 0;
}

/* ---- IPI ---- */

static long compat_ipi_read_regs(unsigned long arg)
{
	struct paradise_ipi_regs regs;
	u32 tid;
	int err;

	if (copy_from_user(&tid, (void __user *)arg, sizeof(tid)))
		return -EFAULT;
	if (!tid)
		return -EINVAL;
	err = zen_ipi_read_regs(tid, &regs);
	if (err)
		return err;
	return copy_to_user((void __user *)(arg + 8), &regs,
			    sizeof(regs)) ? -EFAULT : 0;
}

static long compat_ipi_read_fp(unsigned long arg)
{
	struct paradise_ipi_fp_regs fp;
	u32 tid;
	int err;

	if (copy_from_user(&tid, (void __user *)arg, sizeof(tid)))
		return -EFAULT;
	if (!tid)
		return -EINVAL;
	err = zen_ipi_read_fp(tid, &fp);
	if (err)
		return err;
	return copy_to_user((void __user *)(arg + 8), &fp,
			    sizeof(fp)) ? -EFAULT : 0;
}

static long compat_ipi_write(unsigned long arg)
{
	struct zen_legacy_ipi_write_req r;
	int err;

	if (copy_from_user(&r, (void __user *)arg, sizeof(r)))
		return -EFAULT;
	if (!r.tid)
		return -EINVAL;
	if (r.mode == 1)
		err = zen_ipi_write_reg(r.tid, r.reg_idx, r.value);
	else if (r.mode == 2)
		err = zen_ipi_write_pc(r.tid, r.target_pc);
	else
		return -EINVAL;
	r.valid = err ? 0 : 1;
	r.reserved2 = 0;
	if (copy_to_user((void __user *)arg, &r, sizeof(r)))
		return -EFAULT;
	return err;
}

static long compat_ipi_write_qreg(unsigned long arg)
{
	struct zen_legacy_ipi_write_qreg_req r;
	int err;

	if (copy_from_user(&r, (void __user *)arg, sizeof(r)))
		return -EFAULT;
	if (!r.tid)
		return -EINVAL;
	err = zen_ipi_write_qreg(r.tid, r.reg_idx, r.value);
	r.valid = err ? 0 : 1;
	r.reserved = 0;
	if (copy_to_user((void __user *)arg, &r, sizeof(r)))
		return -EFAULT;
	return err;
}

/* ---- UDP ---- */

static long compat_udp_init(struct file *file, unsigned long arg)
{
	struct zen_conn *c = zen_conn(file);
	struct zen_legacy_udp_init_req r;

	if (copy_from_user(&r, (void __user *)arg, sizeof(r)))
		return -EFAULT;
	if (r.pid < 1)
		return -EINVAL;
	c->target_pid = (pid_t)r.pid;
	return zen_udp_init_req(c, r.min_payload, r.max_payload);
}

static long compat_udp_bind(struct file *file, unsigned long arg)
{
	struct zen_conn *c = zen_conn(file);
	s32 pid;

	if (get_user(pid, (s32 __user *)arg + 1))
		return -EFAULT;
	if (pid < 1)
		return -EINVAL;
	c->target_pid = (pid_t)pid;
	return zen_udp_ioctl(file, PARADISE_IOC_UDP_BIND_FD, arg);
}

/* ---- dispatchers ---- */

static long zen_compat_w(struct file *file, unsigned int cmd,
			 unsigned long arg)
{
	struct zen_conn *c = zen_conn(file);

	switch (_IOC_NR(cmd)) {
	case 0x09: return compat_mem_read(c, arg);
	case 0x0a: return compat_module_base(c, arg);
	case 0x0b: return compat_get_pid(arg);
	case 0x0c: return compat_mem_write(c, arg);
	case 0x0d: return zen_proc_ioctl(file, PARADISE_IOC_IS_ALIVE, arg);
	case 0x13: return zen_proc_ioctl(file, PARADISE_IOC_LIST_PROCS, arg);
	case 0x15: return compat_gyro(arg);
	case 0x1e: return compat_touch_init(arg);
	case 0x1f: return compat_touch_event(arg);
	case 0x28: return compat_bp_set(file, arg, false, false);
	case 0x29: return zen_hwbp_ioctl(file, PARADISE_IOC_HWBP_REMOVE, arg);
	case 0x2a: return zen_hwbp_ioctl(file, PARADISE_IOC_HWBP_GET_CONFIG,
					arg);
	case 0x2b: return zen_hwbp_ioctl(file, PARADISE_IOC_HWBP_GET_RECORDS,
					arg);
	case 0x2c: return compat_hwbp_set_record(arg);
	case 0x2d: return compat_hwbp_clear_records(arg);
	case 0x38:
	case 0x39: return zen_tls_ioctl(file, PARADISE_IOC_GET_TPIDR, arg);
	case 0x3a: return compat_pac(arg, PARADISE_PAC_GA);
	case 0x3b: return compat_pac(arg, PARADISE_PAC_IA);
	case 0x3c: return compat_bind_pac(arg);
	case 0x46: return compat_ptebp_set(file, arg);
	case 0x47: return zen_ptebp_ioctl(file, PARADISE_IOC_PTEBP_REMOVE,
					 arg);
	case 0x48: return zen_ptebp_ioctl(file, PARADISE_IOC_PTEBP_GET_CONFIG,
					 arg);
	case 0x49: return zen_ptebp_ioctl(file, PARADISE_IOC_PTEBP_GET_RECORDS,
					 arg);
	case 0x4a: return compat_ptebp_set_record(arg, false);
	case 0x4b: return compat_ptebp_clear_records(arg, false);
	case 0x4c: return compat_ptebp_coords(arg);
	case 0x50: return compat_clonebp_set(file, arg);
	case 0x51: return zen_ptebp_ioctl(file, PARADISE_IOC_CLONEBP_REMOVE,
					 arg);
	case 0x52: return zen_ptebp_ioctl(file,
					  PARADISE_IOC_CLONEBP_GET_CONFIG, arg);
	case 0x53: return zen_ptebp_ioctl(file,
					  PARADISE_IOC_CLONEBP_GET_RECORDS,
					  arg);
	case 0x54: return compat_ptebp_set_record(arg, true);
	case 0x55: return compat_ptebp_clear_records(arg, true);
	case 0x5a: return compat_udp_init(file, arg);
	case 0x5c: return zen_udp_ioctl(file, PARADISE_IOC_UDP_STOP, arg);
	case 0x5d: return compat_udp_bind(file, arg);
	case 0x5e: return zen_udp_ioctl(file, PARADISE_IOC_UDP_READ, arg);
	case 0x64: return -EOPNOTSUPP;	/* display overlay init */
	case 0x65: return zen_mtk_ovl_ioctl(file,
					    PARADISE_IOC_MSM_GET_CAPS, arg);
	default:   return -ENOTTY;
	}
}

static long zen_compat_i(struct file *file, unsigned int cmd,
			 unsigned long arg)
{
	switch (_IOC_NR(cmd)) {
	case 0x01: return compat_ipi_read_regs(arg);
	case 0x02: return compat_ipi_write(arg);
	case 0x03: return zen_ipi_ioctl(file,
					PARADISE_IOC_IPI_SAMPLE_START, arg);
	case 0x04: return zen_ipi_ioctl(file,
					PARADISE_IOC_IPI_SAMPLE_STOP, arg);
	case 0x05: return zen_ipi_ioctl(file,
					PARADISE_IOC_IPI_SAMPLE_FETCH, arg);
	case 0x06: return compat_ipi_read_fp(arg);
	case 0x07: return zen_ipi_ioctl(file,
					PARADISE_IOC_IPI_SAMPLE_STATS, arg);
	case 0x08: return compat_ipi_write_qreg(arg);
	default:   return -ENOTTY;
	}
}

static long zen_compat_k(struct file *file, unsigned int cmd,
			 unsigned long arg)
{
	(void)file;
	(void)arg;

	switch (_IOC_NR(cmd)) {
	case 0x01:	/* status */
	case 0x02:	/* hide */
	case 0x03:	/* glyph */
	case 0x04:	/* refresh status */
	case 0x05:	/* submit pixels */
	case 0x06:	/* set refresh */
		return -EOPNOTSUPP;
	default:
		return -ENOTTY;
	}
}

long zen_compat_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	switch (_IOC_TYPE(cmd)) {
	case ZEN_LEGACY_W:
		return zen_compat_w(file, cmd, arg);
	case ZEN_LEGACY_I:
		return zen_compat_i(file, cmd, arg);
	case ZEN_LEGACY_K:
		return zen_compat_k(file, cmd, arg);
	default:
		return -ENOTTY;
	}
}
