/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * Paradise built-in kernel <-> userspace ABI.
 *
 * Public record/config/status structures keep the fixed layouts and names of
 * paradise_api.h so a recompiled client library can share them.  The ioctl
 * command numbers and the small request wrappers below are private to this
 * port.  In addition, zen_compat.c translates the legacy ioctl ABI used by
 * the prebuilt library (command types 'W', 'I' and 'K') into these internal
 * handlers, so the original libparadise_api.a keeps working.
 */
#ifndef _UAPI_PARADISE_H
#define _UAPI_PARADISE_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define PARADISE_MAGIC 'P'

/* Limits mirrored from paradise_api.h */
#define PARADISE_BP_MAX_POINTS			16
#define PARADISE_BP_MAX_RECORDS			256
#define PARADISE_PTEBP_MAX_COORD_SAMPLES	2048
#define PARADISE_IPI_SAMPLE_DEFAULT_INTERVAL_US	8333
#define PARADISE_IPI_SAMPLE_MAX_CAPACITY	4096
#define PARADISE_UDP_MAX_PAYLOAD		2048U
#define PARADISE_UDP_READ_MAX			32U
#define PARADISE_PID_BITMAP_MIN			8192

/* Breakpoint register access operations */
#define PARADISE_BP_OP_NONE	0x0
#define PARADISE_BP_OP_READ	0x1
#define PARADISE_BP_OP_WRITE	0x2

/* Pointer authentication key selectors */
enum {
	PARADISE_PAC_GA = 0,
	PARADISE_PAC_IA = 1,
};

/* Gyro data selection */
#define PARADISE_GYRO_MASK_GYRO		(1U << 0)
#define PARADISE_GYRO_MASK_UNCAL	(1U << 1)
#define PARADISE_GYRO_MASK_ALL		(PARADISE_GYRO_MASK_GYRO | PARADISE_GYRO_MASK_UNCAL)

/* Page-table breakpoint coordinate capture modes */
#define PARADISE_PTEBP_POINT_COORD_X0_Q0_Q1_Q2		(1U << 0)
#define PARADISE_PTEBP_POINT_COORD_X20_XY_X8_Z_X9	(1U << 1)
#define PARADISE_PTEBP_POINT_COORD_X19_XY_X9_Z_X8	(1U << 2)
#define PARADISE_PTEBP_POINT_COORD_X19_Q0_Q1_Q2		(1U << 3)
#define PARADISE_PTEBP_POINT_COORD_X22_XY_X8_Z_X10	(1U << 4)
#define PARADISE_PTEBP_POINT_COORD_MASK \
	(PARADISE_PTEBP_POINT_COORD_X0_Q0_Q1_Q2 | \
	 PARADISE_PTEBP_POINT_COORD_X20_XY_X8_Z_X9 | \
	 PARADISE_PTEBP_POINT_COORD_X19_XY_X9_Z_X8 | \
	 PARADISE_PTEBP_POINT_COORD_X19_Q0_Q1_Q2 | \
	 PARADISE_PTEBP_POINT_COORD_X22_XY_X8_Z_X10)

/* UDP capture */
#define PARADISE_UDP_F_TRUNC		(1U << 0)
#define PARADISE_UDP_BIND_ABI_VERSION	1U
#define PARADISE_UDP_READ_ABI_VERSION	1U
#define PARADISE_UDP_STATE_RUNNING	(1U << 0)
#define PARADISE_UDP_STATE_EXACT_BOUND	(1U << 1)

/* Display overlay */
#define PARADISE_MSM_MAX_COMMANDS	512U
#define PARADISE_MSM_MAX_PACKET		(128U * 1024U)
#define PARADISE_MSM_MAX_GLYPHS		2048U
#define PARADISE_MSM_MAX_WIDTH		4096U
#define PARADISE_MSM_MAX_HEIGHT		4096U
#define PARADISE_MSM_MAX_REFRESH_HZ	240U
#define PARADISE_MSM_BACKEND_MSM	2U
#define PARADISE_MSM_BACKEND_MEDIATEK	3U
#define PARADISE_MSM_PIXEL_ABI		2U
#define PARADISE_MSM_CAP_PIXEL_FRAME	(1U << 0)
#define PARADISE_MSM_CAP_SET_REFRESH	(1U << 1)
#define PARADISE_MSM_FORMAT_ARGB8888_PREMULTIPLIED 1U
#define PARADISE_MSM_MAX_FRAME_BYTES	(4096U * 4096U * 4U)

enum paradise_bp_type {
	PARADISE_BP_EMPTY = 0,
	PARADISE_BP_READ = 1,
	PARADISE_BP_WRITE = 2,
	PARADISE_BP_READ_WRITE = 3,
	PARADISE_BP_EXECUTE = 4,
};

enum paradise_bp_scope {
	PARADISE_BP_MAIN_THREAD = 0,
	PARADISE_BP_OTHER_THREADS = 1,
	PARADISE_BP_ALL_THREADS = 2,
};

enum paradise_bp_register {
	PARADISE_REG_PC = 0,
	PARADISE_REG_HIT_COUNT,
	PARADISE_REG_LR,
	PARADISE_REG_SP,
	PARADISE_REG_ORIG_X0,
	PARADISE_REG_SYSCALLNO,
	PARADISE_REG_PSTATE,
	PARADISE_REG_X0,
	PARADISE_REG_X1,
	PARADISE_REG_X2,
	PARADISE_REG_X3,
	PARADISE_REG_X4,
	PARADISE_REG_X5,
	PARADISE_REG_X6,
	PARADISE_REG_X7,
	PARADISE_REG_X8,
	PARADISE_REG_X9,
	PARADISE_REG_X10,
	PARADISE_REG_X11,
	PARADISE_REG_X12,
	PARADISE_REG_X13,
	PARADISE_REG_X14,
	PARADISE_REG_X15,
	PARADISE_REG_X16,
	PARADISE_REG_X17,
	PARADISE_REG_X18,
	PARADISE_REG_X19,
	PARADISE_REG_X20,
	PARADISE_REG_X21,
	PARADISE_REG_X22,
	PARADISE_REG_X23,
	PARADISE_REG_X24,
	PARADISE_REG_X25,
	PARADISE_REG_X26,
	PARADISE_REG_X27,
	PARADISE_REG_X28,
	PARADISE_REG_X29,
	PARADISE_REG_FPSR,
	PARADISE_REG_FPCR,
	PARADISE_REG_Q0,
	PARADISE_REG_Q1,
	PARADISE_REG_Q2,
	PARADISE_REG_Q3,
	PARADISE_REG_Q4,
	PARADISE_REG_Q5,
	PARADISE_REG_Q6,
	PARADISE_REG_Q7,
	PARADISE_REG_Q8,
	PARADISE_REG_Q9,
	PARADISE_REG_Q10,
	PARADISE_REG_Q11,
	PARADISE_REG_Q12,
	PARADISE_REG_Q13,
	PARADISE_REG_Q14,
	PARADISE_REG_Q15,
	PARADISE_REG_Q16,
	PARADISE_REG_Q17,
	PARADISE_REG_Q18,
	PARADISE_REG_Q19,
	PARADISE_REG_Q20,
	PARADISE_REG_Q21,
	PARADISE_REG_Q22,
	PARADISE_REG_Q23,
	PARADISE_REG_Q24,
	PARADISE_REG_Q25,
	PARADISE_REG_Q26,
	PARADISE_REG_Q27,
	PARADISE_REG_Q28,
	PARADISE_REG_Q29,
	PARADISE_REG_Q30,
	PARADISE_REG_Q31,
	PARADISE_REG_COUNT,
};

#define PARADISE_BP_SET_MASK(record, reg, op)				\
	do {								\
		int __bi = (reg) >> 2;					\
		int __bo = ((reg) & 0x3) << 1;				\
		(record)->mask[__bi] &= ~(0x3 << __bo);			\
		(record)->mask[__bi] |= ((op) & 0x3) << __bo;		\
	} while (0)

#define PARADISE_BP_GET_MASK(record, reg) \
	(((record)->mask[(reg) >> 2] >> (((reg) & 0x3) << 1)) & 0x3)

enum paradise_ipi_fp_source {
	PARADISE_IPI_FP_SOURCE_MEMORY = 0,
	PARADISE_IPI_FP_SOURCE_HARDWARE = 1,
	PARADISE_IPI_FP_SOURCE_UNSUPPORTED = 2,
};

/* ---- Public structures (same layout as paradise_api.h) ---- */

struct paradise_bp_record {
	__u8 mask[18];
	__u64 hit_count;
	__u64 pc;
	__u64 lr;
	__u64 sp;
	__u64 orig_x0;
	__s32 syscallno;
	__u32 syscallno_padding;
	__u64 pstate;
	__u64 x0, x1, x2, x3, x4, x5, x6, x7, x8, x9;
	__u64 x10, x11, x12, x13, x14, x15, x16, x17, x18, x19;
	__u64 x20, x21, x22, x23, x24, x25, x26, x27, x28, x29;
	__u32 fpsr;
	__u32 fpcr;
	unsigned __int128 q0, q1, q2, q3, q4, q5, q6, q7, q8, q9;
	unsigned __int128 q10, q11, q12, q13, q14, q15, q16, q17, q18, q19;
	unsigned __int128 q20, q21, q22, q23, q24, q25, q26, q27, q28, q29;
	unsigned __int128 q30, q31;
};

struct paradise_bp_point_config {
	__u64 address;
	__u32 type;
	__u32 length;
	__u32 scope;
	__u32 reserved;
};

struct paradise_bp_config {
	__s32 tgid;
	__u32 point_count;
	__u64 num_brps;
	__u64 num_wrps;
	struct paradise_bp_point_config points[PARADISE_BP_MAX_POINTS];
};

struct paradise_ptebp_coord_sample {
	__u64 sequence;
	__u64 hit_count;
	__u64 pc;
	__u64 component;
	__u32 x_bits;
	__u32 y_bits;
	__u32 z_bits;
	__u32 reserved;
};

struct paradise_ipi_regs {
	__u64 x[31];
	__u64 sp;
	__u64 pc;
	__u64 pstate;
	__u32 valid;
	__u32 is_user;
};

struct paradise_ipi_fp_regs {
	struct paradise_ipi_regs gp;
	__u8 q_pad[8];
	__u8 q[32][16];
	__u32 fpsr;
	__u32 fpcr;
	__u64 timestamp_ns;
	__u32 valid;
	__u32 fp_source;
};

struct paradise_ipi_sampler_stats {
	__u64 attempts;
	__u64 valid;
	__u64 not_running;
	__u64 invalid;
	__u64 send_errors;
	__u64 coalesced;
	__u64 overwritten;
	__u32 tid;
	__u32 running;
	__u32 capacity;
	__u32 buffered;
};

struct paradise_udp_packet {
	__u64 seq;
	__u64 ts_ns;
	__u32 src_ip;
	__u32 dst_ip;
	__u16 src_port;
	__u16 dst_port;
	__u16 payload_len;
	__u16 flags;
	__u32 sock_uid;
	__u32 reserved;
	__u8 payload[PARADISE_UDP_MAX_PAYLOAD];
};

struct paradise_udp_bind_req {
	__u32 version;
	__s32 pid;
	__s32 target_fd;
	__u32 flags;
	__u64 out_generation;
	__u64 out_cutover_ns;
	__u64 reserved[2];
};

struct paradise_udp_read_req {
	__u32 version;
	__u32 reserved;
	__u64 buf;
	__u32 max_count;
	__u32 out_count;
	__u64 overflow;
	__u64 captured;
	__u64 generation;
	__u64 cutover_ns;
	__u32 out_flags;
	__u32 reserved2;
};

struct paradise_msm_status {
	__u32 abi;
	__u32 width;
	__u32 height;
	__u32 backend;
	__u32 attached;
	__u32 enabled;
	__u32 visible;
	__u32 blocked;
	__s32 last_error;
	__u32 plane;
	__u32 max_commands;
	__u32 max_packet;
	__u64 published;
	__u64 accepted;
	__u64 commits;
	__u64 failures;
	__u32 reserved[4];
};

struct paradise_msm_refresh_status {
	__u64 requested;
	__u64 handled;
	__u64 attempts;
	__u64 commits;
	__u64 retries;
	__u64 noops;
	__u32 target_hz;
	__u32 running;
	__s32 last_error;
	__u32 reserved;
};

struct paradise_msm_glyph {
	__u32 codepoint;
	__u32 width;
	__u32 height;
	__u32 advance;
	__u8 bits[512];
};

struct paradise_msm_caps {
	__u32 abi;
	__u32 features;
	__u32 max_width;
	__u32 max_height;
	__u32 max_frame_bytes;
	__u32 format;
	__u32 width;
	__u32 height;
	__u32 refresh_hz;
	__u32 attached;
	__u32 reserved[6];
};

/* ---- Private request wrappers for this port ---- */

struct paradise_pid_req {
	char name[64];
	__u64 out_pid;
};

struct paradise_proc_list_req {
	__u64 bitmap;
	__u64 bitmap_size;
	__u64 process_count;
};

struct paradise_proc_alive_req {
	__u32 pid;
	__u32 alive;
};

struct paradise_module_req {
	char name[128];
	__u64 base;
	__u32 pid;
	__u32 reserved;
};

struct paradise_mem_req {
	__u64 addr;
	__u64 size;
	__u64 buf;
	__u64 nio;
};

struct paradise_tpidr_req {
	__u32 tid;
	__u32 reserved;
	__u64 value;
};

struct paradise_pac_req {
	__u32 tid;
	__u32 target_tid;
	__u32 key;
	__u32 algo;
	__u64 lo;
	__u64 hi;
	__u32 bind;
	__u32 reserved;
};

struct paradise_touch_init_req {
	__u32 abs_screen_x;
	__u32 abs_screen_y;
};

struct paradise_touch_req {
	__u32 command;
	__u32 x;
	__u32 y;
	__u16 mask;
	__u16 reserved;
};

struct paradise_touch_slot_req {
	__u32 slot;
	__s32 x;
	__s32 y;
};

struct paradise_gyro_req {
	__u32 xf;
	__u32 yf;
	__u32 type_mask;
	__u32 enable;
};

struct paradise_bp_set_req {
	__u32 point_count;
	__u32 reserved;
	struct paradise_bp_point_config points[PARADISE_BP_MAX_POINTS];
};

struct paradise_bp_records_req {
	__u32 point_index;
	__u32 start_index;
	__u32 capacity;
	__u32 count_out;
	__u64 records;
};

struct paradise_bp_set_record_req {
	__u32 point_index;
	__u32 record_index;
	__u64 record;
};

struct paradise_bp_clear_req {
	__s32 point_index;
	__u32 reserved;
};

struct paradise_coord_req {
	__u64 after_sequence;
	__u32 capacity;
	__u32 count_out;
	__u64 newest_sequence_out;
	__u64 samples;
	__u32 kind;
	__u32 reserved;
};

struct paradise_ipi_read_req {
	__u32 tid;
	__u32 fp;
	__u64 out;
};

struct paradise_ipi_write_reg_req {
	__u32 tid;
	__u32 reg_idx;
	__u64 value;
};

struct paradise_ipi_write_qreg_req {
	__u32 tid;
	__u32 reg_idx;
	__u8 value[16];
};

struct paradise_ipi_write_pc_req {
	__u32 tid;
	__u32 reserved;
	__u64 target_pc;
};

struct paradise_ipi_sample_start_req {
	__u32 tid;
	__u32 interval_us;
	__u32 jitter_pct;
	__u32 max_samples;
};

struct paradise_ipi_sample_fetch_req {
	__u64 out;
	__u32 capacity;
	__u32 fetched;
	__u32 dropped;
	__u32 reserved;
};

struct paradise_udp_init_req {
	__u16 min_payload;
	__u16 max_payload;
	__u32 reserved;
};

struct paradise_msm_init_req {
	__u32 width;
	__u32 height;
	__u32 refresh_hz;
	__u32 reserved;
};

struct paradise_msm_pixel_req {
	__u64 pixels;
	__u32 width;
	__u32 height;
	__u32 stride;
	__u32 reserved;
	__u64 bytes;
	__u64 sequence_out;
};

struct paradise_msm_refresh_req {
	__u32 refresh_hz;
	__u32 reserved;
};

/* ---- ioctls (private numbering; one nr per capability) ---- */

#define PARADISE_IOC_INIT			_IOW(PARADISE_MAGIC, 0x00, __u32)
#define PARADISE_IOC_GET_PID			_IOWR(PARADISE_MAGIC, 0x01, struct paradise_pid_req)
#define PARADISE_IOC_LIST_PROCS			_IOWR(PARADISE_MAGIC, 0x02, struct paradise_proc_list_req)
#define PARADISE_IOC_IS_ALIVE			_IOWR(PARADISE_MAGIC, 0x03, struct paradise_proc_alive_req)
#define PARADISE_IOC_GET_MODULE_BASE		_IOWR(PARADISE_MAGIC, 0x04, struct paradise_module_req)
#define PARADISE_IOC_MEM_READ			_IOWR(PARADISE_MAGIC, 0x05, struct paradise_mem_req)
#define PARADISE_IOC_MEM_WRITE			_IOWR(PARADISE_MAGIC, 0x06, struct paradise_mem_req)
#define PARADISE_IOC_GET_TPIDR			_IOWR(PARADISE_MAGIC, 0x07, struct paradise_tpidr_req)
#define PARADISE_IOC_PAC			_IOWR(PARADISE_MAGIC, 0x08, struct paradise_pac_req)
#define PARADISE_IOC_TOUCH_INIT			_IOW(PARADISE_MAGIC, 0x09, struct paradise_touch_init_req)
#define PARADISE_IOC_TOUCH_EVENT		_IOW(PARADISE_MAGIC, 0x0a, struct paradise_touch_req)
#define PARADISE_IOC_GYRO			_IOW(PARADISE_MAGIC, 0x0b, struct paradise_gyro_req)
#define PARADISE_IOC_TOUCH_DOWN			_IOW(PARADISE_MAGIC, 0x0c, struct paradise_touch_slot_req)
#define PARADISE_IOC_TOUCH_MOVE			_IOW(PARADISE_MAGIC, 0x0d, struct paradise_touch_slot_req)
#define PARADISE_IOC_TOUCH_UP			_IOW(PARADISE_MAGIC, 0x0e, struct paradise_touch_slot_req)

#define PARADISE_IOC_HWBP_SET			_IOW(PARADISE_MAGIC, 0x10, struct paradise_bp_set_req)
#define PARADISE_IOC_HWBP_REMOVE		_IO(PARADISE_MAGIC, 0x11)
#define PARADISE_IOC_HWBP_GET_CONFIG		_IOR(PARADISE_MAGIC, 0x12, struct paradise_bp_config)
#define PARADISE_IOC_HWBP_GET_RECORDS		_IOWR(PARADISE_MAGIC, 0x13, struct paradise_bp_records_req)
#define PARADISE_IOC_HWBP_SET_RECORD		_IOW(PARADISE_MAGIC, 0x14, struct paradise_bp_set_record_req)
#define PARADISE_IOC_HWBP_CLEAR_RECORDS		_IOW(PARADISE_MAGIC, 0x15, struct paradise_bp_clear_req)

#define PARADISE_IOC_PTEBP_SET			_IOW(PARADISE_MAGIC, 0x20, struct paradise_bp_set_req)
#define PARADISE_IOC_PTEBP_REMOVE		_IO(PARADISE_MAGIC, 0x21)
#define PARADISE_IOC_PTEBP_GET_CONFIG		_IOR(PARADISE_MAGIC, 0x22, struct paradise_bp_config)
#define PARADISE_IOC_PTEBP_GET_RECORDS		_IOWR(PARADISE_MAGIC, 0x23, struct paradise_bp_records_req)
#define PARADISE_IOC_PTEBP_SET_RECORD		_IOW(PARADISE_MAGIC, 0x24, struct paradise_bp_set_record_req)
#define PARADISE_IOC_PTEBP_CLEAR_RECORDS	_IOW(PARADISE_MAGIC, 0x25, struct paradise_bp_clear_req)
#define PARADISE_IOC_COORD_SAMPLES		_IOWR(PARADISE_MAGIC, 0x26, struct paradise_coord_req)

#define PARADISE_IOC_CLONEBP_SET		_IOW(PARADISE_MAGIC, 0x30, struct paradise_bp_set_req)
#define PARADISE_IOC_CLONEBP_REMOVE		_IO(PARADISE_MAGIC, 0x31)
#define PARADISE_IOC_CLONEBP_GET_CONFIG		_IOR(PARADISE_MAGIC, 0x32, struct paradise_bp_config)
#define PARADISE_IOC_CLONEBP_GET_RECORDS	_IOWR(PARADISE_MAGIC, 0x33, struct paradise_bp_records_req)
#define PARADISE_IOC_CLONEBP_SET_RECORD		_IOW(PARADISE_MAGIC, 0x34, struct paradise_bp_set_record_req)
#define PARADISE_IOC_CLONEBP_CLEAR_RECORDS	_IOW(PARADISE_MAGIC, 0x35, struct paradise_bp_clear_req)

#define PARADISE_IOC_IPI_READ			_IOWR(PARADISE_MAGIC, 0x40, struct paradise_ipi_read_req)
#define PARADISE_IOC_IPI_WRITE_REG		_IOW(PARADISE_MAGIC, 0x41, struct paradise_ipi_write_reg_req)
#define PARADISE_IOC_IPI_WRITE_QREG		_IOW(PARADISE_MAGIC, 0x42, struct paradise_ipi_write_qreg_req)
#define PARADISE_IOC_IPI_WRITE_PC		_IOW(PARADISE_MAGIC, 0x43, struct paradise_ipi_write_pc_req)
#define PARADISE_IOC_IPI_SAMPLE_START		_IOW(PARADISE_MAGIC, 0x44, struct paradise_ipi_sample_start_req)
#define PARADISE_IOC_IPI_SAMPLE_STOP		_IO(PARADISE_MAGIC, 0x45)
#define PARADISE_IOC_IPI_SAMPLE_FETCH		_IOWR(PARADISE_MAGIC, 0x46, struct paradise_ipi_sample_fetch_req)
#define PARADISE_IOC_IPI_SAMPLE_STATS		_IOR(PARADISE_MAGIC, 0x47, struct paradise_ipi_sampler_stats)

#define PARADISE_IOC_UDP_INIT			_IOW(PARADISE_MAGIC, 0x50, struct paradise_udp_init_req)
#define PARADISE_IOC_UDP_BIND_FD		_IOWR(PARADISE_MAGIC, 0x51, struct paradise_udp_bind_req)
#define PARADISE_IOC_UDP_READ			_IOWR(PARADISE_MAGIC, 0x52, struct paradise_udp_read_req)
#define PARADISE_IOC_UDP_STOP			_IO(PARADISE_MAGIC, 0x53)

#define PARADISE_IOC_MSM_GET_CAPS		_IOR(PARADISE_MAGIC, 0x60, struct paradise_msm_caps)
#define PARADISE_IOC_MSM_INIT			_IOW(PARADISE_MAGIC, 0x61, struct paradise_msm_init_req)
#define PARADISE_IOC_MSM_SUBMIT_PIXELS		_IOWR(PARADISE_MAGIC, 0x62, struct paradise_msm_pixel_req)
#define PARADISE_IOC_MSM_SET_REFRESH		_IOW(PARADISE_MAGIC, 0x63, struct paradise_msm_refresh_req)
#define PARADISE_IOC_MSM_CLOSE			_IO(PARADISE_MAGIC, 0x64)

#endif /* _UAPI_PARADISE_H */
