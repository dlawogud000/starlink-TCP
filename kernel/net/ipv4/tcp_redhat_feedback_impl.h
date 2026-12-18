/* SPDX-License-Identifier: GPL-2.0 */
/* Private implementation, included only from tcp_redhat.c. */
#ifndef _TCP_REDHAT_FEEDBACK_IMPL_H
#define _TCP_REDHAT_FEEDBACK_IMPL_H
#include <linux/module.h>
#include <linux/moduleparam.h>
#include "tcp_redhat_feedback_core.h"

static unsigned int leo_feedback_mode = 0;
static unsigned int leo_feedback_block_events = 3;
static unsigned int leo_feedback_post_ms = 1500;
static unsigned int leo_feedback_step_pct = 10;
static unsigned int leo_feedback_min_gain_pct = 3;
module_param_named(feedback_mode, leo_feedback_mode, uint, 0644);
module_param_named(feedback_block_events, leo_feedback_block_events, uint, 0644);
module_param_named(feedback_post_ms, leo_feedback_post_ms, uint, 0644);
module_param_named(feedback_step_pct, leo_feedback_step_pct, uint, 0644);
module_param_named(feedback_min_gain_pct, leo_feedback_min_gain_pct, uint, 0644);
MODULE_PARM_DESC(feedback_mode, "0=original policy, 1=observe only, 2=per-socket event feedback");
MODULE_PARM_DESC(feedback_block_events, "Valid events per baseline/trial block (2..8)");
MODULE_PARM_DESC(feedback_post_ms, "Fixed post-H measurement horizon (500..3000 ms)");
MODULE_PARM_DESC(feedback_step_pct, "One-coordinate trial step (1..50 percent)");
MODULE_PARM_DESC(feedback_min_gain_pct, "Required mean-score improvement (0..30 percent)");

static u64 leo_fb_signature(struct net *net)
{
	u64 x = 1469598103934665603ULL;
#define LEO_FB_MIX(field) do { x ^= (u64)READ_ONCE(net->ipv4.field); \
	x *= 1099511628211ULL; } while (0)
	LEO_FB_MIX(sysctl_tcp_leo_rwnd_period_ms);
	LEO_FB_MIX(sysctl_tcp_leo_rwnd_offset_ms);
	LEO_FB_MIX(sysctl_tcp_leo_rwnd_min_segs);
	LEO_FB_MIX(sysctl_tcp_leo_dynamic_bdp_factor);
	LEO_FB_MIX(sysctl_tcp_leo_dynamic_recovery_enable);
	LEO_FB_MIX(sysctl_tcp_leo_dynamic_pre_min_ms);
	LEO_FB_MIX(sysctl_tcp_leo_dynamic_pre_max_ms);
	LEO_FB_MIX(sysctl_tcp_leo_dynamic_drain_min_ms);
	LEO_FB_MIX(sysctl_tcp_leo_dynamic_drain_max_ms);
	LEO_FB_MIX(sysctl_tcp_leo_dynamic_prediction_guard_ms);
	LEO_FB_MIX(sysctl_tcp_leo_dynamic_freeze_guard_ms);
	LEO_FB_MIX(sysctl_tcp_leo_dynamic_outage_max_ms);
	LEO_FB_MIX(sysctl_tcp_leo_dynamic_quickack_pkts);
	LEO_FB_MIX(sysctl_tcp_leo_dynamic_sample_ms);
	LEO_FB_MIX(sysctl_tcp_leo_dynamic_ewma_shift);
#undef LEO_FB_MIX
	return x;
}

static void leo_fb_sync(struct sock *sk)
{
	struct tcp_sock *tp = tcp_sk(sk);
	struct tcp_leo_feedback_state *f = &tp->leo_state.feedback;
	struct net *net = sock_net(sk);
	struct leo_fb_config c = { 0 };

	c.mode = min_t(u32, READ_ONCE(leo_feedback_mode), 2);
	c.block_events = clamp_t(u32, READ_ONCE(leo_feedback_block_events), 2, 8);
	c.post_ms = clamp_t(u32, READ_ONCE(leo_feedback_post_ms), 500, 3000);
	c.step_pct = clamp_t(u32, READ_ONCE(leo_feedback_step_pct), 1, 50);
	c.min_gain_pct = min_t(u32, READ_ONCE(leo_feedback_min_gain_pct), 30);
	c.recovery_enable = !!READ_ONCE(net->ipv4.sysctl_tcp_leo_dynamic_recovery_enable);
	c.initial_bdp_factor = READ_ONCE(net->ipv4.sysctl_tcp_leo_dynamic_bdp_factor);
	c.signature = leo_fb_signature(net);
	if (!f->initialized || memcmp(&c, &f->cfg, sizeof(c))) {
		pr_info("LEO_FB_RESET sk=%p version=%u mode=%u block=%u post_ms=%u step_pct=%u min_gain_pct=%u initial_bdp_factor=%u discarded_event=%u\n",
			sk, LEO_FB_VERSION, c.mode, c.block_events, c.post_ms,
			c.step_pct, c.min_gain_pct, c.initial_bdp_factor,
			f->initialized && f->event.active);
		leo_fb_core_init(f, &c);
		/* Finish the already frozen policy, but do not score it after a reset. */
	}
}

static const char *leo_fb_action_name(enum leo_fb_action action)
{
	switch (action) {
	case LEO_FB_COLLECT: return "collect";
	case LEO_FB_OBSERVE: return "observe";
	case LEO_FB_SKIP: return "skip";
	case LEO_FB_TRIAL: return "trial";
	case LEO_FB_ACCEPT: return "accept";
	case LEO_FB_REJECT: return "reject";
	case LEO_FB_DRIFT: return "drift_rollback";
	case LEO_FB_ABORT: return "invalid_rollback";
	case LEO_FB_BOUND: return "bound";
	}
	return "unknown";
}

static void leo_fb_finish(struct sock *sk)
{
	struct tcp_leo_feedback_state *f = &tcp_sk(sk)->leo_state.feedback;
	struct leo_fb_event *e = &f->event;
	u64 score = leo_fb_score(e);
	u64 baseline_mean = f->baseline.count ?
		leo_fb_div(f->baseline.score, f->baseline.count) : 0;
	u64 candidate_mean = e->flags ? 0 :
		leo_fb_div(f->block.score + score, f->block.count + 1);
	u64 baseline_gap = f->baseline.count ?
		leo_fb_div(f->baseline.gap, f->baseline.count) : 0;
	u64 block_gap = e->flags ? 0 :
		leo_fb_div(f->block.gap + e->gap_us, f->block.count + 1);
	u64 baseline_ref = f->baseline.count ?
		leo_fb_div(f->baseline.ref_rate, f->baseline.count) : 0;
	u64 block_ref = e->flags ? 0 :
		leo_fb_div(f->block.ref_rate + e->ref_rate, f->block.count + 1);
	u32 base_bad = f->baseline.pre_bad;
	u32 block_bad = f->block.pre_bad + (!e->flags && !!e->pre_excess);
	u32 coord = f->trial_coord;
	u32 old_value[3] = { f->value[0], f->value[1], f->value[2] };
	u32 collected = f->block.count + !e->flags;
	enum leo_fb_action action;

	pr_info("LEO_FB_EVENT sk=%p event=%llu valid=%u flags=%u bdp_factor=%u ref_Bps=%llu pre_us=%llu post_us=%u pre_deficit_us=%llu post_deficit_us=%llu gap_us=%llu zero_us=%llu score_us=%llu pre_bytes=%llu post_bytes=%llu pre_remaining=%u floor=%u pre_excess=%u last_pre_wire=%u pre_late_us=%llu release_us=%llu timeout=%u applied_m1_us=%u applied_m2_us=%u finish_late_us=%llu\n",
		sk, (unsigned long long)e->id, !e->flags, e->flags, e->used_value[0],
		(unsigned long long)e->ref_rate,
		(unsigned long long)(e->h_us - e->start_us), f->cfg.post_ms * 1000,
		(unsigned long long)e->pre_deficit_us,
		(unsigned long long)e->post_deficit_us,
		(unsigned long long)e->gap_us, (unsigned long long)e->post_zero_us,
		(unsigned long long)score, (unsigned long long)e->pre_bytes,
		(unsigned long long)e->post_bytes, e->pre_remaining, e->floor,
		e->pre_excess, e->last_pre_wire,
		(unsigned long long)e->pre_late_us,
		(unsigned long long)e->release_post_us, e->timed_out,
		e->used_m1_us, e->used_m2_us,
		(unsigned long long)e->finish_late_us);
	action = leo_fb_core_feedback(f);
	if (action == LEO_FB_TRIAL) {
		coord = f->trial_coord;
		baseline_mean = leo_fb_div(f->baseline.score, f->baseline.count);
		baseline_gap = leo_fb_div(f->baseline.gap, f->baseline.count);
		baseline_ref = leo_fb_div(f->baseline.ref_rate, f->baseline.count);
		base_bad = f->baseline.pre_bad;
	}
	pr_info("LEO_FB_DECISION sk=%p event=%llu action=%s coord=%u collected=%u baseline_mean_us=%llu block_mean_us=%llu old_bdp_factor=%u old_m1=%u old_m2=%u next_bdp_factor=%u next_m1=%u next_m2=%u trial_active=%u reason_mask=%u baseline_gap_us=%llu block_gap_us=%llu baseline_pre_bad=%u block_pre_bad=%u baseline_ref_Bps=%llu block_ref_Bps=%llu\n",
		sk, (unsigned long long)e->id, leo_fb_action_name(action), coord,
		collected, (unsigned long long)baseline_mean,
		(unsigned long long)candidate_mean, old_value[0], old_value[1],
		old_value[2], f->value[0], f->value[1], f->value[2], f->trial_active,
		f->decision_reason, (unsigned long long)baseline_gap,
		(unsigned long long)block_gap, base_bad, block_bad,
		(unsigned long long)baseline_ref, (unsigned long long)block_ref);
}

static void leo_fb_normal_sample(struct sock *sk, u64 now)
{
	struct tcp_sock *tp = tcp_sk(sk);
	struct tcp_leo_dynamic_state *st = &tp->leo_state;
	struct tcp_leo_feedback_state *f = &st->feedback;
	u64 dt;
	u32 delta;

	if (st->current_phase != TCP_LEO_NORMAL || st->frozen) {
		f->normal_running = 0;
		return;
	}
	if (!f->normal_running) {
		f->normal_start_us = now;
		f->normal_start_seq = READ_ONCE(tp->rcv_nxt);
		f->normal_running = 1;
		return;
	}
	dt = now - f->normal_start_us;
	if (dt < LEO_FB_BASELINE_US)
		return;
	delta = (u32)(READ_ONCE(tp->rcv_nxt) - f->normal_start_seq);
	f->normal_rate = delta <= 0x7fffffffU ?
		leo_fb_div((u64)delta * 1000000, dt) : 0;
	f->normal_last_good_us = now;
	f->normal_start_us = now;
	f->normal_start_seq = READ_ONCE(tp->rcv_nxt);
}

static void leo_fb_observe(struct sock *sk, u64 now)
{
	struct tcp_sock *tp = tcp_sk(sk);
	struct tcp_leo_feedback_state *f = &tp->leo_state.feedback;

	if (!f->initialized || !f->cfg.mode)
		return;
	if (leo_fb_core_tick(f, now, READ_ONCE(tp->rcv_nxt),
			     !RB_EMPTY_ROOT(&tp->out_of_order_queue)))
		leo_fb_finish(sk);
	leo_fb_normal_sample(sk, now);
}

void tcp_leo_feedback_rx(struct sock *sk)
{
	if (!tcp_leo_dynamic_active(sk) || !tcp_sk(sk)->leo_state.initialized)
		return;
	leo_fb_observe(sk, leo_now_mono_us());
}

/* Called only after tcp_leo_finalize_window(), before tp->rcv_wnd assignment. */
void tcp_leo_feedback_window(struct sock *sk, u32 advertised_win)
{
	struct tcp_leo_dynamic_state *st = &tcp_sk(sk)->leo_state;
	struct leo_fb_event *e = &st->feedback.event;

	if (st->feedback.cfg.mode && e->active &&
	    st->current_phase == TCP_LEO_PRE_HANDOVER) {
		e->last_pre_wire = advertised_win;
		e->pre_seen = 1;
	}
}

static u32 leo_fb_ramp_duration(struct sock *sk, u32 original, u32 coord)
{
	struct tcp_leo_feedback_state *f = &tcp_sk(sk)->leo_state.feedback;

	if (!original || !f->initialized || f->cfg.mode != 2)
		return original;
	return (u32)min_t(u64,
		max_t(u64, 1, leo_fb_div((u64)original * f->value[coord], 1000)),
		U32_MAX / 2);
}

static void leo_fb_snapshot(struct sock *sk)
{
	struct tcp_leo_feedback_state *f = &tcp_sk(sk)->leo_state.feedback;
	u32 i;

	for (i = 0; i < 3; i++)
		f->frozen_value[i] = f->value[i];
	f->snapshot_valid = 1;
}

static void leo_fb_on_phase(struct sock *sk, enum tcp_leo_phase old_phase,
		enum tcp_leo_phase phase, u64 real, u64 mono, u32 normal_win)
{
	struct tcp_sock *tp = tcp_sk(sk);
	struct tcp_leo_dynamic_state *st = &tp->leo_state;
	struct tcp_leo_feedback_state *f = &st->feedback;
	struct leo_fb_event *e = &f->event;
	u64 until_h, h, boundary, drift, real_elapsed, mono_elapsed;
	u32 remaining, tolerance;

	if (!f->cfg.mode || !f->snapshot_valid)
		return;
	if (phase == TCP_LEO_PRE_HANDOVER && old_phase != phase) {
		if (e->active) {
			e->active = 0;
			e->flags |= LEO_FB_BAD_OVERLAP;
			leo_fb_finish(sk);
		}
		until_h = (u64)READ_ONCE(sock_net(sk)->ipv4.sysctl_tcp_leo_rwnd_period_ms) *
			1000 - leo_period_position_us(sock_net(sk), real);
		h = mono + until_h;
		boundary = h - min_t(u64, until_h, (u64)st->frozen_rtt_half_us +
			st->frozen_drain_us + st->frozen_prediction_guard_us);
		leo_fb_core_begin(f, mono, h, real + until_h, st->frozen_period_id + 1,
			st->frozen_recv_rate_Bps, READ_ONCE(tp->rcv_nxt),
			!RB_EMPTY_ROOT(&tp->out_of_order_queue), st->frozen_min_rwnd,
			tcp_receive_window(tp), boundary);
		e->used_value[0] = f->frozen_value[0];
		e->used_value[1] = f->frozen_value[1];
		e->used_value[2] = f->frozen_value[2];
		e->used_pre_us = st->frozen_pre_us;
		e->used_m1_us = st->frozen_bdp_recovery_us;
		e->used_m2_us = st->frozen_normal_restore_us;
		if (!f->normal_last_good_us ||
		    mono - f->normal_last_good_us > LEO_FB_BASELINE_MAX_AGE_US ||
		    f->normal_rate < leo_fb_div(e->ref_rate * 70, 100) ||
		    f->normal_rate > leo_fb_div(e->ref_rate * 130, 100))
			e->flags |= LEO_FB_BAD_BASELINE;
		pr_info("LEO_FB_START sk=%p event=%llu h_real_us=%llu ref_Bps=%llu normal_Bps=%llu flags=%u effective_bdp_factor=%u gain_m1=%u gain_m2=%u pre_us=%u m1_us=%u m2_us=%u floor=%u recovery_enable=%u initial_bdp_factor=%u rtt_us=%u base_rtt_us=%u\n",
			sk, (unsigned long long)e->id, (unsigned long long)e->h_real_us,
			(unsigned long long)e->ref_rate, (unsigned long long)f->normal_rate,
			e->flags, e->used_value[0], e->used_value[1], e->used_value[2],
			e->used_pre_us, e->used_m1_us, e->used_m2_us, e->floor,
			f->cfg.recovery_enable,
			f->cfg.initial_bdp_factor,
			st->frozen_rtt_us, st->frozen_bdp_rtt_us);
	}
	if (!e->active)
		return;
	/* Both elapsed values have the same origin; unsigned subtraction is safe
	 * here because each clock is later than the PRE-start snapshot. */
	real_elapsed = real - (e->h_real_us - (e->h_us - e->start_us));
	mono_elapsed = mono - e->start_us;
	drift = real_elapsed > mono_elapsed ? real_elapsed - mono_elapsed :
		mono_elapsed - real_elapsed;
	if (drift > LEO_FB_BIN_US)
		e->flags |= LEO_FB_BAD_CLOCK;
	if (normal_win < e->floor ||
	    (e->start_window && normal_win < e->start_window / 2))
		e->flags |= LEO_FB_BAD_BUFFER;
	if (old_phase == TCP_LEO_PRE_HANDOVER && phase != old_phase && !e->pre_checked) {
		remaining = tcp_receive_window(tp);
		tolerance = max_t(u32, e->floor / 20, 1U << tp->rx_opt.rcv_wscale);
		e->pre_remaining = remaining;
		e->pre_excess = remaining > e->floor && remaining - e->floor > tolerance ?
			remaining - e->floor : 0;
		e->pre_late_us = mono > e->pre_boundary_us ? mono - e->pre_boundary_us : 0;
		e->pre_checked = 1;
		if (!e->pre_seen || e->pre_late_us > LEO_FB_BIN_US)
			e->flags |= LEO_FB_BAD_PRE_END;
	}
	if (st->recovery_started && !e->released) {
		e->released = 1;
		e->used_m1_us = st->frozen_bdp_recovery_us;
		e->used_m2_us = st->frozen_normal_restore_us;
		e->timed_out = !st->post_handover_data_seen;
		e->release_post_us = st->recovery_start_mono_us > e->h_us ?
			st->recovery_start_mono_us - e->h_us : 0;
		if (e->timed_out)
			e->flags |= LEO_FB_BAD_TIMEOUT;
	}
}
#endif
