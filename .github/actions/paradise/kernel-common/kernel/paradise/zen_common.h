/* SPDX-License-Identifier: GPL-2.0-only */
/* zen_common.h - shared state for the stealth Paradise port */
#ifndef _ZEN_COMMON_H
#define _ZEN_COMMON_H

#include <linux/pid.h>
#include <linux/types.h>
#include <linux/uaccess.h>

struct file;
struct task_struct;
struct mm_struct;
struct pt_regs;
struct paradise_bp_set_req;
struct paradise_bp_record;
struct paradise_coord_req;
struct paradise_ipi_regs;
struct paradise_ipi_fp_regs;
struct paradise_udp_init_req;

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

/* Per-capability ioctl dispatchers (called from zen_core.c). */
long zen_proc_ioctl(struct file *f, unsigned int cmd, unsigned long arg);
long zen_tls_ioctl(struct file *f, unsigned int cmd, unsigned long arg);
long zen_hwbp_ioctl(struct file *f, unsigned int cmd, unsigned long arg);
long zen_ptebp_ioctl(struct file *f, unsigned int cmd, unsigned long arg);
long zen_ipi_ioctl(struct file *f, unsigned int cmd, unsigned long arg);
long zen_udp_ioctl(struct file *f, unsigned int cmd, unsigned long arg);
long zen_touch_ioctl(struct file *f, unsigned int cmd, unsigned long arg);
long zen_gyro_ioctl(struct file *f, unsigned int cmd, unsigned long arg);
long zen_mtk_ovl_ioctl(struct file *f, unsigned int cmd, unsigned long arg);

/* Legacy prebuilt-library ABI translation (types 'W', 'I', 'K'). */
long zen_compat_ioctl(struct file *f, unsigned int cmd, unsigned long arg);

/* Kernel-side helpers used by both the native and legacy dispatchers. */
pid_t zen_proc_find_pid(const char *name);
int zen_proc_module_base(pid_t pid, const char *name, u64 *base);
int zen_proc_mem(pid_t pid, u64 addr, void __user *buf, u64 size, bool write,
		 u64 *nio);

int zen_tls_pac_get(pid_t tid, u32 key, u64 *lo, u64 *hi, u32 *algo);
int zen_tls_pac_bind(pid_t tid, pid_t src_tid, u32 key);

int zen_touch_abs_max(u32 *mx, u32 *my);
int zen_touch_event(u32 command, s32 x, s32 y, u16 mask);

int zen_gyro_set(u32 xf, u32 yf, u32 type_mask, u32 enable);

int zen_hwbp_set(struct zen_conn *c, struct paradise_bp_set_req *req);
int zen_hwbp_set_record(u32 point_index, u32 record_index,
			const struct paradise_bp_record *rec);
int zen_hwbp_clear_records(s32 point_index);

int zen_ptebp_set(struct zen_conn *c, struct paradise_bp_set_req *req,
		  bool clone);
int zen_ptebp_set_record(bool clone, u32 point_index, u32 record_index,
			 const struct paradise_bp_record *rec);
int zen_ptebp_clear_records(bool clone, s32 point_index);
int zen_ptebp_coords(struct paradise_coord_req *r, u64 *newest_out);

int zen_ipi_read_regs(pid_t tid, struct paradise_ipi_regs *out);
int zen_ipi_read_fp(pid_t tid, struct paradise_ipi_fp_regs *out);
int zen_ipi_write_reg(pid_t tid, u32 reg_idx, u64 value);
int zen_ipi_write_pc(pid_t tid, u64 target_pc);
int zen_ipi_write_qreg(pid_t tid, u32 reg_idx, const u8 *value);

int zen_udp_init_req(struct zen_conn *c, u16 min_payload, u16 max_payload);

/* One-time probe/init helpers called from zen_core.c. */
void zen_ipi_init(void);
int zen_udp_init(void);
int zen_gyro_init(void);

/* IPI sampler teardown used when the owning connection is released. */
void zen_ipi_stop(void);

/* Page-table/clone breakpoint trap entry point (no fault.c hook in GKI). */
bool zen_exec_trap(struct mm_struct *mm, unsigned long addr,
		   struct pt_regs *regs, bool exec);

#endif /* _ZEN_COMMON_H */
