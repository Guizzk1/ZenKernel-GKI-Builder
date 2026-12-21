// SPDX-License-Identifier: GPL-2.0-only
/*
 * zen_udp.c - IPv4 UDP receive capture through a kprobe on the exported
 * __udp_enqueue_schedule_skb(sk, skb) helper.
 *
 * At that point udp_csum_pull_header() has already pulled the UDP header:
 * skb->data/skb->len describe the UDP payload, while ip_hdr(skb) and
 * udp_hdr(skb) still resolve the headers in skb->head.  The packet keeps
 * flowing untouched; capture only clones the payload into a per-session ring.
 */
#include <linux/kernel.h>
#include <linux/errno.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <linux/string.h>
#include <linux/spinlock.h>
#include <linux/kprobes.h>
#include <linux/net.h>
#include <linux/in.h>
#include <linux/ip.h>
#include <linux/udp.h>
#include <linux/skbuff.h>
#include <linux/file.h>
#include <linux/cred.h>
#include <linux/ktime.h>
#include <linux/timekeeping.h>
#include <linux/uaccess.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/pid.h>
#include <linux/user_namespace.h>
#include <net/sock.h>
#include <asm/ptrace.h>
#include <uapi/linux/paradise_uapi.h>
#include "zen_common.h"

#define ZEN_UDP_QUEUE 4096

struct zen_udp {
	bool running;
	bool exact;
	struct sock *bound_sk;
	struct file *bound_file;
	struct zen_conn *owner;
	kuid_t uid;
	u16 min_payload;
	u16 max_payload;
	u64 generation;
	u64 cutover_ns;
	struct paradise_udp_packet *ring;
	u32 head;
	u32 count;
	u64 overflow;
	u64 captured;
	u64 seq;
};

static struct zen_udp g_u;
static bool g_udp_probe_ok;
static DEFINE_SPINLOCK(g_u_lock);
static struct kprobe g_udp_kp = {
	.symbol_name = "__udp_enqueue_schedule_skb",
	.pre_handler = NULL,
};

/* pre-handler: x0 = struct sock *, x1 = struct sk_buff * */
static int zen_udp_pre(struct kprobe *kp, struct pt_regs *regs)
{
	struct sock *sk = (struct sock *)regs->regs[0];
	struct sk_buff *skb = (struct sk_buff *)regs->regs[1];
	struct zen_udp *s = &g_u;
	struct paradise_udp_packet *p;
	struct iphdr *ih;
	struct udphdr *uh;
	u32 plen, copy_len;
	unsigned long flags;

	if (!READ_ONCE(s->running) || !sk || !skb)
		return 0;
	if (READ_ONCE(sk->sk_family) != AF_INET)
		return 0;

	spin_lock_irqsave(&g_u_lock, flags);
	if (!s->running || !s->ring)
		goto out;
	if (s->exact) {
		if (s->bound_sk != sk)
			goto out;
	} else if (!uid_eq(sk->sk_uid, s->uid)) {
		goto out;
	}

	plen = skb->len;
	if (plen < s->min_payload)
		goto out;

	ih = ip_hdr(skb);
	uh = udp_hdr(skb);
	p = &s->ring[s->head];
	memset(p, 0, sizeof(*p));
	p->seq = ++s->seq;
	p->ts_ns = ktime_get_mono_fast_ns();
	p->src_ip = ih->saddr;
	p->dst_ip = ih->daddr;
	p->src_port = ntohs(uh->source);
	p->dst_port = ntohs(uh->dest);
	p->sock_uid = from_kuid_munged(&init_user_ns, sk->sk_uid);

	copy_len = plen;
	if (copy_len > s->max_payload) {
		copy_len = s->max_payload;
		p->flags = PARADISE_UDP_F_TRUNC;
	}
	p->payload_len = (u16)copy_len;
	if (copy_len && skb_copy_bits(skb, 0, p->payload, copy_len))
		memset(p->payload, 0, copy_len);

	s->head = (s->head + 1) % ZEN_UDP_QUEUE;
	if (s->count < ZEN_UDP_QUEUE)
		s->count++;
	else
		s->overflow++;
	s->captured++;
out:
	spin_unlock_irqrestore(&g_u_lock, flags);
	return 0;		/* packet continues through the stack */
}

/* Release the session if it belongs to @c.  Never sleeps under the lock. */
static void zen_udp_stop_owned(struct zen_conn *c)
{
	struct file *old_file = NULL;
	unsigned long flags;

	spin_lock_irqsave(&g_u_lock, flags);
	if (g_u.owner == c) {
		old_file = g_u.bound_file;
		g_u.bound_file = NULL;
		g_u.bound_sk = NULL;
		g_u.exact = false;
		g_u.running = false;
		g_u.count = 0;
		g_u.head = 0;
		g_u.owner = NULL;
		if (c)
			c->udp = NULL;
	}
	spin_unlock_irqrestore(&g_u_lock, flags);
	if (old_file)
		fput(old_file);
}

int zen_udp_init(void)
{
	int ret;

	g_udp_kp.pre_handler = zen_udp_pre;
	ret = register_kprobe(&g_udp_kp);
	g_udp_probe_ok = (ret == 0);
	return ret;
}

int zen_udp_init_req(struct zen_conn *c, u16 min_payload, u16 max_payload)
{
	struct zen_udp *s = &g_u;
	struct paradise_udp_packet *ring_alloc = NULL;
	struct task_struct *t;
	const struct cred *cred;
	kuid_t uid;
	struct file *old_file = NULL;
	unsigned long flags;
	int err = 0;

	if (!min_payload)
		min_payload = 16;
	if (!max_payload)
		max_payload = PARADISE_UDP_MAX_PAYLOAD;
	if (min_payload > max_payload ||
	    max_payload > PARADISE_UDP_MAX_PAYLOAD)
		return -EINVAL;
	if (!READ_ONCE(g_udp_probe_ok))
		return -EOPNOTSUPP;

	t = zen_get_task(c->target_pid);
	if (!t)
		return -ESRCH;
	cred = get_task_cred(t);
	uid = cred->uid;
	put_cred(cred);
	put_task_struct(t);

	if (!READ_ONCE(s->ring)) {
		ring_alloc = kvcalloc(ZEN_UDP_QUEUE, sizeof(*ring_alloc),
				      GFP_KERNEL);
		if (!ring_alloc)
			return -ENOMEM;
	}

	spin_lock_irqsave(&g_u_lock, flags);
	if (s->owner && s->owner != c) {
		err = -EBUSY;
	} else {
		if (!s->ring) {
			s->ring = ring_alloc;
			ring_alloc = NULL;
		}
		old_file = s->bound_file;
		s->bound_file = NULL;
		s->bound_sk = NULL;
		s->min_payload = min_payload;
		s->max_payload = max_payload;
		s->exact = false;
		s->uid = uid;
		s->head = 0;
		s->count = 0;
		s->overflow = 0;
		s->captured = 0;
		s->seq = 0;
		s->cutover_ns = 0;
		s->generation++;
		s->owner = c;
		c->udp = s;
		WRITE_ONCE(s->running, true);
	}
	spin_unlock_irqrestore(&g_u_lock, flags);

	if (ring_alloc)
		kvfree(ring_alloc);
	if (old_file)
		fput(old_file);
	return err;
}

static long do_init(struct file *file, struct paradise_udp_init_req __user *ur)
{
	struct zen_conn *c = zen_conn(file);
	struct paradise_udp_init_req r;

	if (copy_from_user(&r, ur, sizeof(r)))
		return -EFAULT;
	return zen_udp_init_req(c, r.min_payload, r.max_payload);
}

static long do_bind(struct file *file, struct paradise_udp_bind_req __user *ur)
{
	struct zen_conn *c = zen_conn(file);
	struct paradise_udp_bind_req r;
	struct zen_udp *s = &g_u;
	struct task_struct *t;
	struct file *f, *old_file = NULL;
	struct socket *sock;
	int sock_err = 0;
	int err = 0;
	unsigned long flags;
	u64 gen, cut;

	if (copy_from_user(&r, ur, sizeof(r)))
		return -EFAULT;
	if (r.version != PARADISE_UDP_BIND_ABI_VERSION || r.flags)
		return -EINVAL;

	spin_lock_irqsave(&g_u_lock, flags);
	if (s->owner && s->owner != c) {
		spin_unlock_irqrestore(&g_u_lock, flags);
		return -EBUSY;
	}
	if (!s->owner || !s->running) {
		spin_unlock_irqrestore(&g_u_lock, flags);
		return -EINVAL;
	}
	spin_unlock_irqrestore(&g_u_lock, flags);

	if (r.target_fd < 0) {
		err = -EBADF;
		goto fail_stop;
	}
	t = zen_get_task(c->target_pid);
	if (!t) {
		err = -ESRCH;
		goto fail_stop;
	}
	f = fget_task(t, r.target_fd);
	put_task_struct(t);
	if (!f) {
		err = -EBADF;
		goto fail_stop;
	}
	sock = sock_from_file(f, &sock_err);
	if (!sock) {
		fput(f);
		err = sock_err ? sock_err : -EBADF;
		goto fail_stop;
	}
	if (!sock->sk) {
		fput(f);
		err = -EINVAL;
		goto fail_stop;
	}
	if (sock->sk->sk_family != AF_INET) {
		fput(f);
		err = -EAFNOSUPPORT;
		goto fail_stop;
	}
	if (sock->sk->sk_type != SOCK_DGRAM ||
	    sock->sk->sk_protocol != IPPROTO_UDP) {
		fput(f);
		err = -EPROTOTYPE;
		goto fail_stop;
	}

	spin_lock_irqsave(&g_u_lock, flags);
	if (s->owner != c || !s->running) {
		spin_unlock_irqrestore(&g_u_lock, flags);
		fput(f);
		return -EINVAL;
	}
	if (!s->exact || s->bound_sk != sock->sk) {
		/*
		 * Rebind to a different socket, or switch from UID filtering
		 * to an exact socket: drop the old queue and bump the session.
		 */
		s->generation++;
		s->head = 0;
		s->count = 0;
		s->overflow = 0;
		s->captured = 0;
		s->seq = 0;
	}
	s->exact = true;
	old_file = s->bound_file;
	s->bound_file = f;
	s->bound_sk = sock->sk;
	s->cutover_ns = ktime_get_mono_fast_ns();
	gen = s->generation;
	cut = s->cutover_ns;
	spin_unlock_irqrestore(&g_u_lock, flags);

	if (old_file)
		fput(old_file);
	r.out_generation = gen;
	r.out_cutover_ns = cut;
	r.reserved[0] = 0;
	r.reserved[1] = 0;
	return copy_to_user(ur, &r, sizeof(r)) ? -EFAULT : 0;

fail_stop:
	zen_udp_stop_owned(c);
	return err;
}

static long do_read(struct file *file, unsigned long arg)
{
	struct zen_conn *c = zen_conn(file);
	struct paradise_udp_read_req r;
	struct zen_udp *s = &g_u;
	struct paradise_udp_packet *kb;
	unsigned long flags;
	u32 n = 0;

	if (copy_from_user(&r, (void __user *)arg, sizeof(r)))
		return -EFAULT;
	if (r.version != PARADISE_UDP_READ_ABI_VERSION)
		return -EINVAL;
	if (r.max_count < 1 || r.max_count > PARADISE_UDP_READ_MAX || !r.buf)
		return -EINVAL;

	kb = kvcalloc(r.max_count, sizeof(*kb), GFP_KERNEL);
	if (!kb)
		return -ENOMEM;

	spin_lock_irqsave(&g_u_lock, flags);
	if (s->owner && s->owner != c) {
		spin_unlock_irqrestore(&g_u_lock, flags);
		kvfree(kb);
		return -EBUSY;
	}
	if (!s->owner || !s->running) {
		spin_unlock_irqrestore(&g_u_lock, flags);
		kvfree(kb);
		return -EINVAL;
	}
	n = min_t(u32, r.max_count, s->count);
	if (n) {
		u32 start = (s->head + ZEN_UDP_QUEUE - s->count) % ZEN_UDP_QUEUE;
		u32 i;

		for (i = 0; i < n; i++)
			kb[i] = s->ring[(start + i) % ZEN_UDP_QUEUE];
		s->count -= n;
	}
	r.out_count = n;
	r.overflow = s->overflow;
	r.captured = s->captured;
	r.generation = s->generation;
	r.cutover_ns = ktime_get_mono_fast_ns();
	r.out_flags = (s->running ? PARADISE_UDP_STATE_RUNNING : 0) |
		      (s->exact ? PARADISE_UDP_STATE_EXACT_BOUND : 0);
	r.reserved = 0;
	r.reserved2 = 0;
	spin_unlock_irqrestore(&g_u_lock, flags);

	if (n && copy_to_user((void __user *)(uintptr_t)r.buf, kb,
			      n * sizeof(*kb))) {
		kvfree(kb);
		return -EFAULT;
	}
	kvfree(kb);
	return copy_to_user((void __user *)arg, &r, sizeof(r)) ? -EFAULT : 0;
}

static long do_stop(struct file *file)
{
	struct zen_conn *c = zen_conn(file);
	struct zen_udp *s = &g_u;
	struct file *old_file = NULL;
	unsigned long flags;

	spin_lock_irqsave(&g_u_lock, flags);
	if (s->owner && s->owner != c) {
		spin_unlock_irqrestore(&g_u_lock, flags);
		return -EBUSY;
	}
	if (s->owner == c) {
		old_file = s->bound_file;
		s->bound_file = NULL;
		s->bound_sk = NULL;
		s->exact = false;
		s->running = false;
		s->head = 0;
		s->count = 0;
		s->owner = NULL;
		c->udp = NULL;
	}
	spin_unlock_irqrestore(&g_u_lock, flags);
	if (old_file)
		fput(old_file);
	return 0;
}

long zen_udp_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	switch (_IOC_NR(cmd)) {
	case 0x50: return do_init(file, (void __user *)arg);
	case 0x51: return do_bind(file, (void __user *)arg);
	case 0x52: return do_read(file, arg);
	case 0x53: return do_stop(file);
	default:   return -ENOTTY;
	}
}
