/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _TCP_REDHAT_ZERO_IMPL_H
#define _TCP_REDHAT_ZERO_IMPL_H
/* Included at the END of tcp_redhat.c, after the ordinary controller. */
#include <linux/jiffies.h>
#include <linux/errno.h>
#include <linux/moduleparam.h>
#include <net/tcp_redhat_zero.h>
#include "tcp_redhat_zero_core.h"

#define LEO_ZERO_TICK_US 10000ULL
#define LEO_ZERO_RETRY_US 1000000ULL
#define LEO_ZERO_MIN_DATA (64U * 1024U)

static bool leo_zero_enable;
static unsigned int leo_zero_features;
module_param_named(zero_features, leo_zero_features, uint, 0644);
MODULE_PARM_DESC(zero_features, "Zero mode bits: 1 early probe, 2 cost feedback, 4 staged drain, 8 near-zero; 0 preserves H");
static unsigned int leo_zero_reopen_ms = 100;
module_param_named(zero_rwnd_enable, leo_zero_enable, bool, 0644);
MODULE_PARM_DESC(zero_rwnd_enable, "Zero-credit experiment; requires feedback_mode=0 and dynamic RedHAT");

static int leo_zero_set_reopen(const char *val, const struct kernel_param *kp)
{
	unsigned int n;
	int err = kstrtouint(val, 0, &n);
	if (err)
		return err;
	if (n > 3000)
		return -ERANGE;
	WRITE_ONCE(*(unsigned int *)kp->arg, n);
	return 0;
}
static const struct kernel_param_ops leo_zero_reopen_ops = {
	.set = leo_zero_set_reopen,
	.get = param_get_uint,
};
module_param_cb(zero_reopen_ms, &leo_zero_reopen_ops, &leo_zero_reopen_ms, 0644);
MODULE_PARM_DESC(zero_reopen_ms, "Open at predicted H + this many ms, 0..3000 (default 100); frozen per event");

static bool leo_zero_requested(struct sock *sk)
{
	return READ_ONCE(leo_zero_enable) && !READ_ONCE(leo_feedback_mode) &&
		sk->sk_state == TCP_ESTABLISHED && tcp_leo_dynamic_active(sk);
}

static void leo_zero_schedule(struct sock *sk, u64 deadline_us)
{
	struct tcp_leo_zero_state *z = &tcp_sk(sk)->leo_state.zero;
	u64 now = leo_now_mono_us();
	u64 delay = deadline_us > now ? deadline_us - now : 1;
	unsigned long ticks = max_t(unsigned long, 1,
		usecs_to_jiffies((unsigned int)min_t(u64, delay, U32_MAX)));
	/* sk_reset_timer owns one socket reference per pending timer. */
	if (z->ready && !z->stopped)
		sk_reset_timer(sk, &z->timer, jiffies + ticks);
}

static void leo_zero_clear_event(struct sock *sk)
{
	struct tcp_leo_dynamic_state *st = &tcp_sk(sk)->leo_state;
	struct tcp_leo_zero_state *z = &st->zero;
	z->planned = z->started = z->released = z->finished = 0;
	st->current_phase = TCP_LEO_NORMAL;
	st->frozen = 0;
}

static void leo_zero_exit_if_needed(struct sock *sk)
{
	struct tcp_leo_zero_state *z = &tcp_sk(sk)->leo_state.zero;
	if (!z->ready)
		return;
	if (z->started)
		pr_info("LEO_ZERO_ABORT sk=%p h_real_us=%llu reason=mode_or_configuration\n",
			sk, (unsigned long long)z->h_real_us);
	if (z->planned || z->started) {
		leo_zero_clear_event(sk);
		sk_stop_timer(sk, &z->timer);
	}
}

static u32 leo_zero_mss(struct sock *sk)
{
	u32 mss = READ_ONCE(inet_csk(sk)->icsk_ack.rcv_mss);
	if (!mss)
		mss = READ_ONCE(tcp_sk(sk)->advmss);
	return mss ? mss : TCP_MSS_DEFAULT;
}

static bool leo_zero_plan(struct sock *sk, u32 normal, u64 real, u64 mono)
{
	struct tcp_sock *tp = tcp_sk(sk);
	struct tcp_leo_dynamic_state *st = &tp->leo_state;
	struct tcp_leo_zero_state *z = &st->zero;
	struct net *net = sock_net(sk);
	u64 period = (u64)READ_ONCE(net->ipv4.sysctl_tcp_leo_rwnd_period_ms) * 1000;
	u64 rate, until, drain, lead, bdp;
	u32 rtt, base, lower, upper, credit;
	u32 delay = READ_ONCE(leo_zero_reopen_ms);
	u32 flags = READ_ONCE(leo_zero_features) & 15U;

	if (!period || (u64)delay * 1000 >= period / 2)
		return false;
	rtt = max_t(u32, 1, st->rtt_us ? st->rtt_us : leo_read_receiver_rtt_us(sk));
	base = st->rtt_baseline_us ? st->rtt_baseline_us : rtt;
	rate = st->recv_rate_Bps_ewma ? st->recv_rate_Bps_ewma : leo_fallback_rate_Bps(net);
	rate = max_t(u64, rate, 1);
	credit = max_t(u32, normal, tcp_receive_window(tp));
	lower = max_t(u32, 1, READ_ONCE(net->ipv4.sysctl_tcp_leo_dynamic_pre_min_ms));
	upper = max_t(u32, 1, READ_ONCE(net->ipv4.sysctl_tcp_leo_dynamic_pre_max_ms));
	if (lower > upper)
		swap(lower, upper);
	/* Hold the edge immediately, not a linear moving-window ramp. Include
	 * half a NORMAL RTT for the final credit/ACK tail, separate from lead.
	 */
	drain = div64_u64((u64)credit * 1000000 + rate - 1, rate) + rtt / 2;
	drain = clamp_t(u64, drain, (u64)lower * 1000, (u64)upper * 1000);
	lead = (u64)rtt / 2 + leo_prediction_guard_us(net);
	/* Leave time for NORMAL and avoid crossing the next event. */
	if (drain + lead + (u64)delay * 1000 +
	    ((flags & LEO_Z_COST) ? 6ULL : 4ULL) * rtt >= period)
		return false;
	until = period - leo_period_position_us(net, real);
	z->h_real_us = real + until;
	z->h_mono_us = mono + until;
	z->outage_mono_us = z->h_mono_us > lead ? z->h_mono_us - lead : 0;
	z->pre_mono_us = z->outage_mono_us > drain ? z->outage_mono_us - drain : 0;
	z->reopen_mono_us = z->h_mono_us + (u64)delay * 1000;
	z->period_ms = READ_ONCE(net->ipv4.sysctl_tcp_leo_rwnd_period_ms);
	z->offset_ms = READ_ONCE(net->ipv4.sysctl_tcp_leo_rwnd_offset_ms);
	z->reopen_ms = delay;
	bdp = mul_u64_u32_div(rate, base, 1000000);
	bdp = max_t(u64, bdp, 4ULL * leo_zero_mss(sk));
	bdp = ALIGN(bdp, (u64)(1U << tp->rx_opt.rcv_wscale));
	z->bdp_wnd = (u32)min_t(u64, bdp, U32_MAX);
	z->bootstrap_wnd = leo_zero_bootstrap(z->bdp_wnd,
		leo_zero_mss(sk), 1U << tp->rx_opt.rcv_wscale);
	z->recovery_enable = !!READ_ONCE(net->ipv4.sysctl_tcp_leo_dynamic_recovery_enable);
	z->first_us = z->recovery_enable ? leo_normal_restore_us(rtt) : 0;
	z->second_us = leo_normal_restore_us(rtt);
	z->trial.flags = flags;
	z->planned = 1;
	return true;
}

static u32 leo_zero_target(struct sock *sk, u32 normal, u64 real, u64 mono)
{
	struct tcp_sock *tp = tcp_sk(sk);
	struct tcp_leo_dynamic_state *st = &tp->leo_state;
	struct tcp_leo_zero_state *z = &st->zero;
	struct net *net = sock_net(sk);
	u64 next, elapsed;
	u32 remaining = tcp_receive_window(tp);
	struct leo_zero_trial *a = &z->trial;
	bool early = false;
	u32 target;
	enum tcp_leo_phase phase;
	z->normal_limit = normal;

	/* Avoid controlling iperf's small control sockets. */
	if (!z->ready || READ_ONCE(tp->bytes_received) < LEO_ZERO_MIN_DATA)
		return normal;
	z->stopped = 0;
	if (z->planned &&
	    (z->period_ms != READ_ONCE(net->ipv4.sysctl_tcp_leo_rwnd_period_ms) ||
	     z->offset_ms != READ_ONCE(net->ipv4.sysctl_tcp_leo_rwnd_offset_ms)))
		leo_zero_exit_if_needed(sk);
	if (!z->started) {
		/* Re-estimate while NORMAL, then freeze at PRE entry. */
		leo_update_measurements(sk, normal, mono, TCP_LEO_NORMAL);
		if (!leo_zero_plan(sk, normal, real, mono)) {
			leo_zero_exit_if_needed(sk);
			pr_warn_ratelimited("LEO_ZERO_SKIP sk=%p reason=period_or_timing_limits\n", sk);
			return normal;
		}
		if (mono < z->pre_mono_us) {
			leo_zero_schedule(sk, z->pre_mono_us);
			return normal;
		}
		z->started = 1;
		z->released = z->finished = z->zero_seen = z->resume_seen = 0;
		z->h_logged = z->outage_logged = z->pre_fail = 0;
		z->first_zero_us = 0;
		z->first_open_us = 0;
		z->wire_open_logged = 0;
		z->start_credit = remaining;
		*a = (struct leo_zero_trial){ .flags = a->flags };
		a->entry_us = mono;
		a->rate_Bps = st->recv_rate_Bps_ewma;
		a->entry_seq = tp->rcv_nxt;
		a->mss = leo_zero_mss(sk);
		a->rtt = max_t(u32, 1, z->second_us / 2);
		a->probe_us = z->h_mono_us + 25000;
		if (a->flags)
			pr_info("LEO_ZERO_TRIAL sk=%p flags=%u rtt_us=%u mss=%u\n",
				sk, a->flags, a->rtt, a->mss);
		z->last_wire = tp->rcv_wnd;
		st->frozen = 0; /* keep ordinary cross-event feedback disabled */
		pr_info("LEO_ZERO_START sk=%p h_real_us=%llu pre_lead_us=%llu reopen_ms=%u credit=%u bdp=%u bootstrap=%u m1_us=%u m2_us=%u\n",
			sk, (unsigned long long)z->h_real_us,
			(unsigned long long)(z->h_mono_us - mono), z->reopen_ms,
			remaining, z->bdp_wnd, z->bootstrap_wnd, z->first_us, z->second_us);
	}

	if (!z->outage_logged && mono >= z->outage_mono_us) {
		z->outage_logged = 1;
		z->outage_credit = remaining;
		z->pre_fail = remaining != 0;
		if ((a->flags & LEO_Z_COST) && remaining > z->bootstrap_wnd) {
			a->costs |= LEO_Z_LATE;
			a->probe_us += 25000;
		}
		pr_info("LEO_ZERO_OUTAGE sk=%p h_real_us=%llu remaining=%u pre_zero=%u\n",
			sk, (unsigned long long)z->h_real_us, remaining, !remaining);
	}
	if (!z->h_logged && mono >= z->h_mono_us) {
		u64 id = leo_period_id(net, z->h_real_us);
		if (id)
			leo_maybe_arm_post_handover_quickack(sk, id - 1, id);
		z->h_logged = 1;
		z->h_credit = remaining;
		pr_info("LEO_ZERO_H sk=%p h_real_us=%llu remaining=%u zero_seen=%u\n",
			sk, (unsigned long long)z->h_real_us, remaining, z->zero_seen);
	}
	target = remaining;
	if (!z->released && (a->flags & LEO_Z_PROBE)) {
		bool pending = a->probing;

		early = leo_trial_probe(z, mono, tp->rcv_nxt, remaining,
					normal, &target);
		if (pending != a->probing)
			pr_info("LEO_ZERO_PROBE sk=%p post_h_us=%llu old=%u target=%u costs=%u\n",
				sk, (unsigned long long)(mono - z->h_mono_us),
				remaining, target, a->costs);
	}
	if (!z->released && !early && mono < z->reopen_mono_us) {
		phase = mono < z->outage_mono_us ? TCP_LEO_PRE_HANDOVER : TCP_LEO_OUTAGE;
		if (!a->probing && a->flags)
			target = leo_trial_hold(z, mono, tp->rcv_nxt, remaining);
		next = z->reopen_mono_us;
		if ((a->flags & LEO_Z_PROBE) && mono < a->probe_us)
			next = min_t(u64, next, a->probe_us);
		if (mono < z->outage_mono_us)
			next = min_t(u64, next, z->outage_mono_us);
		else if (mono < z->h_mono_us)
			next = min_t(u64, next, z->h_mono_us);
		/* Periodic ACKs continue PRE even when input becomes quiet. */
		if (remaining)
			next = min_t(u64, next, mono + LEO_ZERO_TICK_US);
	} else {
		if (!z->released) {
			z->released = 1;
			z->recovery_start_us = mono;
			a->last_us = a->progress_us = mono;
			a->last_seq = a->sample_seq = tp->rcv_nxt;
			a->sample_us = mono;
			if ((a->flags & LEO_Z_COST) && a->probing && !a->confirmed)
				a->costs |= LEO_Z_IDLE;
			z->finish_us = mono + z->first_us + z->second_us;
			z->retry_end_us = z->finish_us + LEO_ZERO_RETRY_US;
			z->start_wnd = max_t(u32, remaining, z->bootstrap_wnd);
			pr_info("LEO_ZERO_OPEN sk=%p h_real_us=%llu post_h_us=%llu early=%u late_us=%llu remaining=%u zero_seen=%u pre_fail=%u\n",
				sk, (unsigned long long)z->h_real_us,
				(unsigned long long)(mono - z->h_mono_us),
				a->confirmed, (unsigned long long)(mono > z->reopen_mono_us ?
					mono - z->reopen_mono_us : 0),
				remaining, z->zero_seen, z->pre_fail);
		}
		elapsed = mono - z->recovery_start_us;
		if ((a->flags & LEO_Z_COST) && !z->finished)
			elapsed = leo_trial_elapsed(z, mono, tp->rcv_nxt,
					!RB_EMPTY_ROOT(&tp->out_of_order_queue));
		phase = mono < z->finish_us ? TCP_LEO_RECOVERY : TCP_LEO_NORMAL;
		target = phase == TCP_LEO_NORMAL ? normal :
			leo_zero_recovery_window(z->start_wnd, z->bdp_wnd,
				normal, elapsed, z->first_us, z->second_us);
		if (phase == TCP_LEO_NORMAL && !z->finished) {
			z->finished = 1;
			if (a->flags)
				pr_info("LEO_ZERO_COST sk=%p costs=%u confirmed=%u penalty_us=%llu near=%u\n",
					sk, a->costs, a->confirmed,
					(unsigned long long)a->penalty_us, a->near_active);
			pr_info("LEO_ZERO_DONE sk=%p h_real_us=%llu zero_seen=%u pre_fail=%u h_credit=%u resumed=%u\n",
				sk, (unsigned long long)z->h_real_us, z->zero_seen,
				z->pre_fail, z->h_credit, z->resume_seen);
		}
		if (phase == TCP_LEO_NORMAL &&
		    (z->resume_seen || mono >= z->retry_end_us)) {
			leo_zero_clear_event(sk);
			/* Next packet or timer plans the next boundary. */
			leo_zero_schedule(sk, mono + LEO_ZERO_TICK_US);
			return normal;
		}
		next = mono + (phase == TCP_LEO_RECOVERY ? LEO_ZERO_TICK_US :
			clamp_t(u64, st->rtt_baseline_us, 20000, 200000));
		if (phase == TCP_LEO_RECOVERY)
			next = min_t(u64, next, z->finish_us);
		else
			next = min_t(u64, next, z->retry_end_us);
	}
	st->current_phase = phase;
	leo_update_measurements(sk, normal, mono, phase);
	leo_zero_schedule(sk, next);
	return min_t(u32, target, normal);
}

void tcp_leo_zero_window(struct sock *sk, u32 window)
{
	struct tcp_leo_zero_state *z = &tcp_sk(sk)->leo_state.zero;
	u64 now;
	if (!z->ready || !z->started)
		return;
	z->last_wire = window;
	if (z->released && window && !z->wire_open_logged) {
		z->wire_open_logged = 1;
		z->first_open_us = leo_now_mono_us();
		pr_info("LEO_ZERO_WIRE_OPEN sk=%p h_real_us=%llu post_h_us=%llu window=%u normal_win=%u\n",
			sk, (unsigned long long)z->h_real_us,
			(unsigned long long)(z->first_open_us - z->h_mono_us),
			window, z->normal_limit);
	}
	if (!z->released && !window && !z->zero_seen) {
		now = leo_now_mono_us();
		z->zero_seen = 1;
		z->first_zero_us = now;
		pr_info("LEO_ZERO_ZERO sk=%p h_real_us=%llu before_h=%u distance_us=%llu normal_win=%u\n",
			sk, (unsigned long long)z->h_real_us, now <= z->h_mono_us,
			(unsigned long long)(now <= z->h_mono_us ?
				z->h_mono_us - now : now - z->h_mono_us), z->normal_limit);
	}
}

static void leo_zero_note_rx(struct sock *sk, u32 seq, u32 end_seq)
{
	struct tcp_sock *tp = tcp_sk(sk);
	struct tcp_leo_zero_state *z = &tp->leo_state.zero;
	if (!z->ready || !z->started || !z->released || z->resume_seen ||
	    !leo_zero_requested(sk) ||
	    seq == end_seq || !leo_has_new_payload(tp, seq, end_seq))
		return;
	z->resume_seen = 1;
	pr_info("LEO_ZERO_RX sk=%p h_real_us=%llu since_open_us=%llu\n",
		sk, (unsigned long long)z->h_real_us,
		(unsigned long long)(leo_now_mono_us() - z->recovery_start_us));
}

static void leo_zero_timer(struct timer_list *timer)
{
	struct tcp_leo_zero_state *z = from_timer(z, timer, timer);
	struct sock *sk = z->sk;

	bh_lock_sock(sk);
	if (z->stopped || sock_flag(sk, SOCK_DEAD) || sk->sk_state != TCP_ESTABLISHED)
		goto out;
	if (sock_owned_by_user(sk)) {
		/* Never race TCP process-context state. Retry one jiffy later. */
		leo_zero_schedule(sk, leo_now_mono_us() + 1);
		goto out;
	}
	if (!leo_zero_requested(sk)) {
		bool was_started = z->started;
		leo_zero_exit_if_needed(sk);
		if (was_started)
			tcp_send_ack(sk);
		goto out;
	}
	/* This recomputes the target, finalizes the representable window, sends
	 * its ACK, and schedules the next independent phase/ramp tick.
	 */
	tcp_send_ack(sk);
	/* ACK allocation failure or the emergency NOMEM output path may return
	 * before tcp_select_window(). Do not lose our only independent wakeup.
	 */
	if (!z->stopped && (z->planned || z->started) && !timer_pending(&z->timer))
		leo_zero_schedule(sk, leo_now_mono_us() + LEO_ZERO_TICK_US);
out:
	bh_unlock_sock(sk);
	sock_put(sk);
}

void tcp_leo_zero_timer_init(struct sock *sk)
{
	struct tcp_leo_zero_state *z = &tcp_sk(sk)->leo_state.zero;
	/* TCP calls this for active sockets AND freshly cloned accepted sockets. */
	tcp_leo_dynamic_init(sk);
	memset(z, 0, sizeof(*z));
	z->sk = sk;
	timer_setup(&z->timer, leo_zero_timer, 0);
	z->ready = 1;
}

void tcp_leo_zero_timer_stop(struct sock *sk)
{
	struct tcp_leo_zero_state *z = &tcp_sk(sk)->leo_state.zero;
	if (!z->ready)
		return;
	z->stopped = 1;
	leo_zero_clear_event(sk);
	sk_stop_timer(sk, &z->timer);
}
#endif
