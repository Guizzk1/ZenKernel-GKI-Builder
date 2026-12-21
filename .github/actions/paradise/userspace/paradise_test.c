// SPDX-License-Identifier: GPL-2.0-only
/*
 * paradise_test.c - exercise the built-in stealth Paradise channel.
 *
 * The channel is an anonymous inode fd returned by a reboot syscall with the
 * magic trigger arguments.  There is no /dev node, no sysfs and no proc entry.
 * Build aarch64 and run as root on the target kernel:
 *
 *   clang --target=aarch64-linux-android -O2 -static \
 *     -o paradise_test paradise_test.c
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "paradise_uapi.h"

/* ---- ABI checks (64-bit little-endian arm64) ---- */
_Static_assert(sizeof(struct paradise_bp_record) == 848,
	       "paradise_bp_record size");
_Static_assert(offsetof(struct paradise_bp_record, hit_count) == 24,
	       "paradise_bp_record hit_count offset");
_Static_assert(offsetof(struct paradise_bp_record, q0) == 336,
	       "paradise_bp_record q0 offset");
_Static_assert(_Alignof(struct paradise_bp_record) == 16,
	       "paradise_bp_record alignment");
_Static_assert(sizeof(struct paradise_bp_point_config) == 24,
	       "paradise_bp_point_config size");
_Static_assert(sizeof(struct paradise_bp_config) == 408,
	       "paradise_bp_config size");
_Static_assert(sizeof(struct paradise_bp_set_req) == 392,
	       "paradise_bp_set_req size");
_Static_assert(sizeof(struct paradise_bp_records_req) == 24,
	       "paradise_bp_records_req size");
_Static_assert(sizeof(struct paradise_ptebp_coord_sample) == 48,
	       "paradise_ptebp_coord_sample size");
_Static_assert(sizeof(struct paradise_ipi_regs) == 280,
	       "paradise_ipi_regs size");
_Static_assert(offsetof(struct paradise_ipi_regs, sp) == 248 &&
	       offsetof(struct paradise_ipi_regs, pc) == 256 &&
	       offsetof(struct paradise_ipi_regs, pstate) == 264 &&
	       offsetof(struct paradise_ipi_regs, valid) == 272 &&
	       offsetof(struct paradise_ipi_regs, is_user) == 276,
	       "paradise_ipi_regs layout");
_Static_assert(sizeof(struct paradise_ipi_fp_regs) == 824,
	       "paradise_ipi_fp_regs size");
_Static_assert(offsetof(struct paradise_ipi_fp_regs, q) == 288 &&
	       offsetof(struct paradise_ipi_fp_regs, fpsr) == 800 &&
	       offsetof(struct paradise_ipi_fp_regs, fpcr) == 804 &&
	       offsetof(struct paradise_ipi_fp_regs, timestamp_ns) == 808 &&
	       offsetof(struct paradise_ipi_fp_regs, valid) == 816 &&
	       offsetof(struct paradise_ipi_fp_regs, fp_source) == 820,
	       "paradise_ipi_fp_regs layout");
_Static_assert(sizeof(struct paradise_ipi_sampler_stats) == 72,
	       "paradise_ipi_sampler_stats size");
_Static_assert(sizeof(struct paradise_udp_packet) == 2088 &&
	       offsetof(struct paradise_udp_packet, payload) == 40,
	       "paradise_udp_packet layout");
_Static_assert(sizeof(struct paradise_udp_bind_req) == 48 &&
	       offsetof(struct paradise_udp_bind_req, out_generation) == 16,
	       "paradise_udp_bind_req layout");
_Static_assert(sizeof(struct paradise_udp_read_req) == 64 &&
	       offsetof(struct paradise_udp_read_req, buf) == 8 &&
	       offsetof(struct paradise_udp_read_req, generation) == 40 &&
	       offsetof(struct paradise_udp_read_req, out_flags) == 56,
	       "paradise_udp_read_req layout");
_Static_assert(sizeof(struct paradise_msm_caps) == 64,
	       "paradise_msm_caps size");

static int drv = -1;

static uint32_t float_bits(float f)
{
	uint32_t bits;

	memcpy(&bits, &f, sizeof(bits));
	return bits;
}

static int open_channel(void)
{
	int fd = -1;

	/*
	 * The original module only schedules the fd installation and leaves
	 * the real reboot handler untouched: the syscall itself fails with
	 * -EPERM/-EINVAL, while the fd is delivered on the return-to-user path.
	 */
	(void)syscall(SYS_reboot, 0x7a3b9c4dU, 0x2f8e1d6bU, 0U, &fd);
	if (fd < 0) {
		fprintf(stderr, "[-] stealth channel unavailable\n");
		return -1;
	}
	return fd;
}

static int init_target(pid_t pid)
{
	uint32_t value = (uint32_t)pid;

	if (ioctl(drv, PARADISE_IOC_INIT, &value) < 0) {
		fprintf(stderr, "[-] init pid %d: %s\n", (int)pid,
			strerror(errno));
		return -1;
	}
	return 0;
}

static void report_ioctl(const char *what, int ret)
{
	if (ret < 0)
		printf("  %-28s: %s\n", what, strerror(errno));
	else
		printf("  %-28s: ok\n", what);
}

static int get_pid_of(const char *name)
{
	struct paradise_pid_req r;

	memset(&r, 0, sizeof(r));
	strncpy(r.name, name, sizeof(r.name) - 1);
	if (ioctl(drv, PARADISE_IOC_GET_PID, &r) < 0)
		return -1;
	return (int)r.out_pid;
}

static int mem_read(uintptr_t addr, void *buf, size_t n)
{
	struct paradise_mem_req r = {
		.addr = (uint64_t)addr,
		.size = (uint64_t)n,
		.buf = (uint64_t)(uintptr_t)buf,
	};

	return ioctl(drv, PARADISE_IOC_MEM_READ, &r);
}

static int mem_write(uintptr_t addr, const void *buf, size_t n)
{
	struct paradise_mem_req r = {
		.addr = (uint64_t)addr,
		.size = (uint64_t)n,
		.buf = (uint64_t)(uintptr_t)buf,
	};

	return ioctl(drv, PARADISE_IOC_MEM_WRITE, &r);
}

static void test_process_memory(pid_t self)
{
	uint8_t bitmap[PARADISE_PID_BITMAP_MIN];
	struct paradise_proc_list_req pl;
	struct paradise_proc_alive_req alive;
	struct paradise_module_req mr;
	int pid;

	printf("[*] process/memory\n");

	memset(bitmap, 0, sizeof(bitmap));
	memset(&pl, 0, sizeof(pl));
	pl.bitmap = (uint64_t)(uintptr_t)bitmap;
	pl.bitmap_size = sizeof(bitmap);
	if (ioctl(drv, PARADISE_IOC_LIST_PROCS, &pl) == 0)
		printf("  list_processes: %llu processes\n",
		       (unsigned long long)pl.process_count);
	else
		report_ioctl("list_processes", -1);

	pid = get_pid_of("system_server");
	printf("  get_pid(system_server): %d\n", pid);

	memset(&alive, 0, sizeof(alive));
	alive.pid = (uint32_t)self;
	if (ioctl(drv, PARADISE_IOC_IS_ALIVE, &alive) == 0)
		printf("  is_alive(self): %u\n", alive.alive);

	memset(&mr, 0, sizeof(mr));
	strncpy(mr.name, "libc.so", sizeof(mr.name) - 1);
	if (ioctl(drv, PARADISE_IOC_GET_MODULE_BASE, &mr) == 0)
		printf("  get_module_base(libc.so): 0x%llx\n",
		       (unsigned long long)mr.base);
	else
		report_ioctl("get_module_base", -1);

	{
		volatile uint64_t v = 0x4a414d4553444152ULL;
		uint64_t out = 0;
		uint64_t newval = 0x1122334455667788ULL;

		if (mem_read((uintptr_t)&v, &out, sizeof(out)) == 0)
			printf("  read(self): 0x%llx (%s)\n",
			       (unsigned long long)out,
			       out == v ? "OK" : "MISMATCH");
		else
			report_ioctl("read", -1);

		if (mem_write((uintptr_t)&v, &newval, sizeof(newval)) == 0 &&
		    mem_read((uintptr_t)&v, &out, sizeof(out)) == 0)
			printf("  write/read(self): 0x%llx (%s)\n",
			       (unsigned long long)out,
			       out == newval ? "OK" : "MISMATCH");
		else
			report_ioctl("write", -1);
	}
}

static void test_tls(pid_t self)
{
	struct paradise_tpidr_req tr;
	struct paradise_pac_req pac;

	printf("[*] tls/pac\n");

	memset(&tr, 0, sizeof(tr));
	tr.tid = (uint32_t)self;
	if (ioctl(drv, PARADISE_IOC_GET_TPIDR, &tr) == 0)
		printf("  tpidr_el0(self): 0x%llx\n",
		       (unsigned long long)tr.value);
	else
		report_ioctl("get_tpidr", -1);

	memset(&pac, 0, sizeof(pac));
	pac.tid = (uint32_t)self;
	pac.key = PARADISE_PAC_IA;
	if (ioctl(drv, PARADISE_IOC_PAC, &pac) == 0)
		printf("  pacia(self): %016llx%016llx algo=%u\n",
		       (unsigned long long)pac.hi,
		       (unsigned long long)pac.lo, pac.algo);
	else
		report_ioctl("pac get", -1);

	memset(&pac, 0, sizeof(pac));
	pac.tid = (uint32_t)self;
	pac.target_tid = (uint32_t)self;
	pac.key = PARADISE_PAC_IA;
	pac.bind = 1;
	report_ioctl("pac bind(self,self)", ioctl(drv, PARADISE_IOC_PAC, &pac));
}

static void build_sensor_event(uint8_t rec[104], uint32_t type,
			       float x, float y)
{
	uint32_t bits;

	memset(rec, 0, 104);
	memcpy(rec + 8, &type, sizeof(type));	/* sensors_event_t.type */
	bits = float_bits(x);
	memcpy(rec + 24, &bits, sizeof(bits));	/* data[0] (gyro x) */
	bits = float_bits(y);
	memcpy(rec + 28, &bits, sizeof(bits));	/* data[1] (gyro y) */
}

static int sensor_float_is(const uint8_t rec[104], size_t off, float expect)
{
	uint32_t bits;

	memcpy(&bits, rec + off, sizeof(bits));
	return bits == float_bits(expect);
}

/*
 * Exercises the gyro hook end to end: send() reaches __arm64_sys_sendto, the
 * kprobe edits matching sensors_event_t records in place before the syscall
 * copies the buffer into the socket.  Type 4 (gyro) and 16 (uncalibrated
 * gyro) must be offset; other types stay untouched.
 */
static void test_gyro_sendto(void)
{
	uint8_t tx[3 * 104], rx[3 * 104], expect[3 * 104];
	int sv[2];
	ssize_t n;
	int ok = 1;

	if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) != 0) {
		printf("  %-28s: %s\n", "gyro sendto socketpair",
		       strerror(errno));
		return;
	}

	build_sensor_event(tx, 5, 1.0f, 2.0f);		/* accel: untouched */
	build_sensor_event(tx + 104, 4, 1.0f, 2.0f);	/* gyro */
	build_sensor_event(tx + 208, 16, -3.0f, 0.5f);	/* uncal gyro */

	n = send(sv[0], tx, sizeof(tx), 0);
	if (n != (ssize_t)sizeof(tx)) {
		printf("  %-28s: send failed (%zd)\n", "gyro sendto", n);
		close(sv[0]);
		close(sv[1]);
		return;
	}
	n = recv(sv[1], rx, sizeof(rx), 0);
	close(sv[0]);
	close(sv[1]);
	if (n != (ssize_t)sizeof(rx)) {
		printf("  %-28s: recv failed (%zd)\n", "gyro sendto", n);
		return;
	}

	build_sensor_event(expect, 5, 1.0f, 2.0f);
	build_sensor_event(expect + 104, 4, 1.25f, 1.75f);
	build_sensor_event(expect + 208, 16, -2.75f, 0.25f);
	if (memcmp(rx, expect, sizeof(expect)) != 0) {
		printf("  %-28s: mismatch (gyro=%d/%d uncal=%d/%d)\n",
		       "gyro sendto",
		       sensor_float_is(rx + 104, 24, 1.25f),
		       sensor_float_is(rx + 104, 28, 1.75f),
		       sensor_float_is(rx + 208, 24, -2.75f),
		       sensor_float_is(rx + 208, 28, 0.25f));
		ok = 0;
	}
	printf("  %-28s: %s\n", "gyro sendto", ok ? "ok" : "failed");
}

static void test_touch_gyro(pid_t self)
{
	struct paradise_touch_init_req ti = {
		.abs_screen_x = 1080,
		.abs_screen_y = 2400,
	};
	struct paradise_touch_req te;
	struct paradise_touch_slot_req ts;
	struct paradise_gyro_req gy;
	int touch_ok;
	int gyro_ok;

	(void)self;
	printf("[*] touch/gyro\n");

	touch_ok = ioctl(drv, PARADISE_IOC_TOUCH_INIT, &ti) == 0;
	report_ioctl("touch_init", touch_ok ? 0 : -1);
	if (touch_ok) {
		memset(&te, 0, sizeof(te));
		te.command = 2;
		te.x = 540;
		te.y = 1200;
		te.mask = 1;
		report_ioctl("touch_event(down)",
			     ioctl(drv, PARADISE_IOC_TOUCH_EVENT, &te));
		te.command = 3;
		te.x = 600;
		report_ioctl("touch_event(move)",
			     ioctl(drv, PARADISE_IOC_TOUCH_EVENT, &te));
		te.command = 4;
		report_ioctl("touch_event(up)",
			     ioctl(drv, PARADISE_IOC_TOUCH_EVENT, &te));

		memset(&ts, 0, sizeof(ts));
		ts.slot = 1;
		ts.x = 500;
		ts.y = 1000;
		report_ioctl("touch_down(slot 1)",
			     ioctl(drv, PARADISE_IOC_TOUCH_DOWN, &ts));
		ts.x = 550;
		ts.y = 1050;
		report_ioctl("touch_move(slot 1)",
			     ioctl(drv, PARADISE_IOC_TOUCH_MOVE, &ts));
		report_ioctl("touch_up(slot 1)",
			     ioctl(drv, PARADISE_IOC_TOUCH_UP, &ts));
	}

	memset(&gy, 0, sizeof(gy));
	gy.xf = float_bits(0.25f);
	gy.yf = float_bits(-0.25f);
	gy.type_mask = PARADISE_GYRO_MASK_ALL;
	gy.enable = 1;
	gyro_ok = ioctl(drv, PARADISE_IOC_GYRO, &gy);
	report_ioctl("gyro enable", gyro_ok);
	if (gyro_ok == 0)
		test_gyro_sendto();
	gy.enable = 0;
	report_ioctl("gyro disable", ioctl(drv, PARADISE_IOC_GYRO, &gy));
}

static void test_breakpoints_config(pid_t self)
{
	struct paradise_bp_config cfg;
	struct paradise_bp_set_req set;
	static uint32_t aligned_word __attribute__((aligned(4)));
	struct paradise_bp_records_req rr;
	struct paradise_bp_record records[2];

	(void)self;
	printf("[*] breakpoints (config/state)\n");

	memset(&cfg, 0, sizeof(cfg));
	if (ioctl(drv, PARADISE_IOC_HWBP_GET_CONFIG, &cfg) == 0)
		printf("  hwbp config: tgid=%d brps=%llu wrps=%llu points=%u\n",
		       cfg.tgid, (unsigned long long)cfg.num_brps,
		       (unsigned long long)cfg.num_wrps, cfg.point_count);
	else
		report_ioctl("hwbp_get_config", -1);

	memset(&set, 0, sizeof(set));
	set.point_count = 1;
	set.points[0].address = (uint64_t)(uintptr_t)&aligned_word;
	set.points[0].type = PARADISE_BP_EXECUTE;
	set.points[0].length = 4;
	set.points[0].scope = PARADISE_BP_ALL_THREADS;
	set.points[0].reserved = 0;
	report_ioctl("ptebp_set(state only)",
		     ioctl(drv, PARADISE_IOC_PTEBP_SET, &set));

	memset(&cfg, 0, sizeof(cfg));
	if (ioctl(drv, PARADISE_IOC_PTEBP_GET_CONFIG, &cfg) == 0)
		printf("  ptebp config: tgid=%d points=%u\n",
		       cfg.tgid, cfg.point_count);

	memset(records, 0, sizeof(records));
	memset(&rr, 0, sizeof(rr));
	rr.point_index = 0;
	rr.start_index = 0;
	rr.capacity = 2;
	rr.records = (uint64_t)(uintptr_t)records;
	report_ioctl("ptebp_get_records",
		     ioctl(drv, PARADISE_IOC_PTEBP_GET_RECORDS, &rr));
	report_ioctl("ptebp_clear_records",
		     ioctl(drv, PARADISE_IOC_PTEBP_CLEAR_RECORDS, &(struct paradise_bp_clear_req){ .point_index = -1 }));
	report_ioctl("ptebp_remove",
		     ioctl(drv, PARADISE_IOC_PTEBP_REMOVE, NULL));

	memset(&cfg, 0, sizeof(cfg));
	report_ioctl("clonebp_get_config",
		     ioctl(drv, PARADISE_IOC_CLONEBP_GET_CONFIG, &cfg));
}

static void test_ipi(pid_t self)
{
	struct paradise_ipi_read_req ir;
	struct paradise_ipi_regs regs;
	struct paradise_ipi_fp_regs fp;
	struct paradise_ipi_read_req ifr;
	struct paradise_ipi_sample_start_req ss;
	struct paradise_ipi_sampler_stats st;
	struct paradise_ipi_regs samples[64];
	struct paradise_ipi_sample_fetch_req sf;

	printf("[*] ipi\n");

	memset(&regs, 0, sizeof(regs));
	memset(&ir, 0, sizeof(ir));
	ir.tid = (uint32_t)self;
	ir.out = (uint64_t)(uintptr_t)&regs;
	if (ioctl(drv, PARADISE_IOC_IPI_READ, &ir) == 0)
		printf("  ipi_read_regs: pc=0x%llx sp=0x%llx valid=%u\n",
		       (unsigned long long)regs.pc,
		       (unsigned long long)regs.sp, regs.valid);
	else
		report_ioctl("ipi_read_regs", -1);

	memset(&fp, 0, sizeof(fp));
	memset(&ifr, 0, sizeof(ifr));
	ifr.tid = (uint32_t)self;
	ifr.fp = 1;
	ifr.out = (uint64_t)(uintptr_t)&fp;
	if (ioctl(drv, PARADISE_IOC_IPI_READ, &ifr) == 0)
		printf("  ipi_read_fp_regs: valid=%u source=%u fpsr=0x%x\n",
		       fp.valid, fp.fp_source, fp.fpsr);
	else
		report_ioctl("ipi_read_fp_regs", -1);

	memset(&ss, 0, sizeof(ss));
	ss.tid = (uint32_t)self;
	ss.interval_us = 10000;
	ss.jitter_pct = 0;
	ss.max_samples = 64;
	if (ioctl(drv, PARADISE_IOC_IPI_SAMPLE_START, &ss) == 0) {
		usleep(30000);
		memset(&st, 0, sizeof(st));
		if (ioctl(drv, PARADISE_IOC_IPI_SAMPLE_STATS, &st) == 0)
			printf("  sampler stats: attempts=%llu valid=%llu running=%u buffered=%u\n",
			       (unsigned long long)st.attempts,
			       (unsigned long long)st.valid,
			       st.running, st.buffered);

		memset(samples, 0, sizeof(samples));
		memset(&sf, 0, sizeof(sf));
		sf.out = (uint64_t)(uintptr_t)samples;
		sf.capacity = 64;
		if (ioctl(drv, PARADISE_IOC_IPI_SAMPLE_FETCH, &sf) == 0)
			printf("  sampler fetch: fetched=%u dropped=%u\n",
			       sf.fetched, sf.dropped);
		else
			report_ioctl("ipi_sample_fetch", -1);

		report_ioctl("ipi_sample_stop",
			     ioctl(drv, PARADISE_IOC_IPI_SAMPLE_STOP, NULL));
	} else {
		report_ioctl("ipi_sample_start", -1);
	}
}

static void test_udp(pid_t self)
{
	struct paradise_udp_init_req ui;
	struct paradise_udp_bind_req ub;
	struct paradise_udp_packet packets[4];
	struct paradise_udp_read_req ur;
	struct sockaddr_in addr;
	socklen_t alen = sizeof(addr);
	int sock;

	(void)self;
	printf("[*] udp capture\n");

	memset(&ui, 0, sizeof(ui));
	ui.min_payload = 16;
	ui.max_payload = PARADISE_UDP_MAX_PAYLOAD;
	if (ioctl(drv, PARADISE_IOC_UDP_INIT, &ui) < 0) {
		report_ioctl("udp_capture_init", -1);
		return;
	}
	printf("  udp_capture_init: ok\n");

	sock = socket(AF_INET, SOCK_DGRAM, 0);
	if (sock < 0) {
		perror("socket");
		ioctl(drv, PARADISE_IOC_UDP_STOP, NULL);
		return;
	}
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	addr.sin_port = 0;
	if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		perror("bind");
		close(sock);
		ioctl(drv, PARADISE_IOC_UDP_STOP, NULL);
		return;
	}

	memset(&ub, 0, sizeof(ub));
	ub.version = PARADISE_UDP_BIND_ABI_VERSION;
	ub.target_fd = sock;
	if (ioctl(drv, PARADISE_IOC_UDP_BIND_FD, &ub) == 0)
		printf("  udp_bind_fd: generation=%llu cutover=%llu\n",
		       (unsigned long long)ub.out_generation,
		       (unsigned long long)ub.out_cutover_ns);
	else
		report_ioctl("udp_capture_bind_fd", -1);

	memset(packets, 0, sizeof(packets));
	memset(&ur, 0, sizeof(ur));
	ur.version = PARADISE_UDP_READ_ABI_VERSION;
	ur.buf = (uint64_t)(uintptr_t)packets;
	ur.max_count = 4;
	if (ioctl(drv, PARADISE_IOC_UDP_READ, &ur) == 0)
		printf("  udp_read: count=%u captured=%llu overflow=%llu flags=0x%x\n",
		       ur.out_count, (unsigned long long)ur.captured,
		       (unsigned long long)ur.overflow, ur.out_flags);
	else
		report_ioctl("udp_capture_read", -1);

	report_ioctl("udp_capture_stop",
		     ioctl(drv, PARADISE_IOC_UDP_STOP, NULL));
	close(sock);
}

static void test_msm(void)
{
	struct paradise_msm_caps caps;
	struct paradise_msm_init_req init = {
		.width = 1080,
		.height = 2400,
		.refresh_hz = 60,
	};

	printf("[*] msm overlay contract\n");

	memset(&caps, 0, sizeof(caps));
	if (ioctl(drv, PARADISE_IOC_MSM_GET_CAPS, &caps) == 0)
		printf("  caps: abi=%u features=0x%x max=%ux%u frame=%u format=%u\n",
		       caps.abi, caps.features, caps.max_width, caps.max_height,
		       caps.max_frame_bytes, caps.format);
	else
		report_ioctl("msm_get_caps", -1);

	report_ioctl("msm_init(stub)",
		     ioctl(drv, PARADISE_IOC_MSM_INIT, &init));
	report_ioctl("msm_close", ioctl(drv, PARADISE_IOC_MSM_CLOSE, NULL));
}

int main(void)
{
	pid_t self = getpid();

	drv = open_channel();
	if (drv < 0)
		return 1;

	printf("[*] connected fd=%d pid=%d\n", drv, (int)self);
	if (init_target(self) < 0) {
		close(drv);
		return 1;
	}

	test_process_memory(self);
	test_tls(self);
	test_touch_gyro(self);
	test_breakpoints_config(self);
	test_ipi(self);
	test_udp(self);
	test_msm();

	close(drv);
	printf("[*] done\n");
	return 0;
}
