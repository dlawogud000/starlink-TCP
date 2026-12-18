/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _TCP_REDHAT_FEEDBACK_CORE_H
#define _TCP_REDHAT_FEEDBACK_CORE_H
#include <net/tcp_redhat_feedback.h>

static inline u64 leo_fb_div(u64 a, u64 b)
{
#ifdef REDHAT_FB_TEST
	return a / b;
#else
	return div64_u64(a, b);
#endif
}

static inline u64 leo_fb_min(u64 a, u64 b) { return a < b ? a : b; }
static inline u32 leo_fb_clamp(u32 n, u32 lo, u32 hi)
{
	return n < lo ? lo : (n > hi ? hi : n);
}

static inline void leo_fb_core_init(struct tcp_leo_feedback_state *f,
				    const struct leo_fb_config *cfg)
{
	memset(f, 0, sizeof(*f));
	f->cfg = *cfg;
	f->value[0] = cfg->mode == 2 ?
		leo_fb_clamp(cfg->initial_bdp_factor, LEO_FB_BDP_MIN, LEO_FB_BDP_MAX) :
		cfg->initial_bdp_factor;
	f->value[1] = f->value[2] = LEO_FB_GAIN_BASE;
	/* BDP first tries higher, m1 shorter, m2 longer. */
	f->direction_mask = (1U << 0) | (1U << 2);
	f->cursor = 0;
	f->initialized = 1;
}

static inline u64 leo_fb_score(const struct leo_fb_event *e)
{
	return e->pre_deficit_us + e->post_deficit_us +
		leo_fb_div(e->gap_us * LEO_FB_GAP_WEIGHT, 1000);
}

static inline void leo_fb_close_bin(struct leo_fb_event *e)
{
	u64 dt = e->bin_end_us - e->bin_start_us;
	u64 delivered_us = leo_fb_div(e->bin_bytes * 1000000ULL,
				      e->ref_rate);
	u64 deficit = dt - leo_fb_min(dt, delivered_us);

	if (e->bin_start_us < e->h_us) {
		e->pre_deficit_us += deficit;
		e->pre_bytes += e->bin_bytes;
	} else {
		e->post_deficit_us += deficit;
		e->post_bytes += e->bin_bytes;
		if (!e->bin_bytes)
			e->post_zero_us += dt;
	}
	e->bin_start_us = e->bin_end_us;
	e->bin_end_us = leo_fb_min(e->bin_start_us + LEO_FB_BIN_US,
		 e->bin_start_us < e->h_us ? e->h_us : e->end_us);
	e->bin_bytes = 0;
}

static inline void leo_fb_core_begin(struct tcp_leo_feedback_state *f,
		u64 now, u64 h, u64 h_real, u64 id, u64 rate, u32 seq,
		u32 ofo, u32 floor, u32 start_window, u64 pre_boundary)
{
	struct leo_fb_event *e = &f->event;
	unsigned int i;

	memset(e, 0, sizeof(*e));
	e->active = 1;
	e->id = id;
	e->h_us = h;
	e->h_real_us = h_real;
	e->end_us = h + (u64)f->cfg.post_ms * 1000;
	e->start_us = e->last_us = e->bin_start_us = now;
	e->bin_end_us = leo_fb_min(now + LEO_FB_BIN_US, h);
	e->last_seq = seq;
	e->last_ofo = ofo;
	e->ref_rate = rate ? rate : 1;
	e->floor = floor;
	e->start_window = start_window;
	e->pre_boundary_us = pre_boundary;
	for (i = 0; i < 3; i++)
		e->used_value[i] = f->value[i];
}

/*
 * Call AFTER receive-queue changes. Bytes belong to the callback's bin;
 * empty bins across callback gaps are explicitly closed as zero delivery.
 * Never spread a post-deadline arrival backwards into the observation.
 * Return 1 once, on fixed-horizon completion (possibly a late callback).
 */
static inline int leo_fb_core_tick(struct tcp_leo_feedback_state *f,
				   u64 now, u32 seq, u32 ofo)
{
	struct leo_fb_event *e = &f->event;
	u64 lo, hi;
	u32 delta;

	if (!e->active)
		return 0;
	if (now < e->last_us) {
		e->flags |= LEO_FB_BAD_CLOCK;
		return 0;
	}
	delta = seq - e->last_seq;
	if (delta > 0x7fffffffU) {
		e->flags |= LEO_FB_BAD_SEQUENCE;
		delta = 0;
	}
	lo = e->last_us > e->h_us ? e->last_us : e->h_us;
	hi = leo_fb_min(now, e->end_us);
	if (e->last_ofo && hi > lo)
		e->gap_us += hi - lo;
	while (e->bin_start_us < e->end_us && now >= e->bin_end_us)
		leo_fb_close_bin(e);
	if (now < e->end_us)
		e->bin_bytes += delta;
	e->last_us = now;
	e->last_seq = seq;
	e->last_ofo = ofo;
	if (now < e->end_us)
		return 0;
	e->active = 0;
	e->finish_late_us = now - e->end_us;
	if (!e->pre_checked)
		e->flags |= LEO_FB_BAD_PRE_END;
	if (!e->released)
		e->flags |= LEO_FB_BAD_NO_RELEASE;
	return 1;
}

static inline void leo_fb_block_add(struct leo_fb_block *b,
				    const struct leo_fb_event *e)
{
	b->count++;
	b->score += leo_fb_score(e);
	b->gap += e->gap_us;
	b->ref_rate += e->ref_rate;
	b->pre_bad += !!e->pre_excess;
	b->m1_used += !!e->used_m1_us;
}

static inline void leo_fb_rollback(struct tcp_leo_feedback_state *f)
{
	if (f->trial_active) {
		f->value[f->trial_coord] = f->trial_old;
	}
	f->trial_active = 0;
	f->invalid_trial = 0;
	memset(&f->block, 0, sizeof(f->block));
	memset(&f->baseline, 0, sizeof(f->baseline));
}

/* Change BDP percent or one recovery multiplier for the NEXT snapshot. */
static inline enum leo_fb_action
leo_fb_core_feedback(struct tcp_leo_feedback_state *f)
{
	struct leo_fb_event *e = &f->event;
	u64 base_score, trial_score, base_gap, trial_gap, rb, rt, diff;
	u32 coord, n, value, step, lo, hi, selected = 0;
	int positive;

	f->decision_reason = 0;
	if (f->cfg.mode != 2)
		return LEO_FB_OBSERVE;
	if (e->flags) {
		f->decision_reason = 32;
		if (f->trial_active && ++f->invalid_trial >= f->cfg.block_events) {
			leo_fb_rollback(f);
			return LEO_FB_ABORT;
		}
		return LEO_FB_SKIP;
	}
	f->invalid_trial = 0;
	leo_fb_block_add(&f->block, e);
	if (f->block.count < f->cfg.block_events)
		return LEO_FB_COLLECT;

	if (!f->trial_active) {
		f->baseline = f->block;
		/* Explore BDP even when PRE reliably reaches its target. */
		coord = 0;
		positive = 1;
		for (n = 0; !selected && n < 3; n++) {
			coord = f->cursor;
			f->cursor = (f->cursor + 1) % 3;
			if (coord == 1 && (!f->cfg.recovery_enable ||
			    f->baseline.m1_used * 2 < f->baseline.count))
				continue;
			positive = !!(f->direction_mask & (1U << coord));
			lo = coord ? LEO_FB_RAMP_MIN : LEO_FB_BDP_MIN;
			hi = coord ? LEO_FB_RAMP_MAX : LEO_FB_BDP_MAX;
			if ((positive && f->value[coord] >= hi) ||
			    (!positive && f->value[coord] <= lo))
				positive = !positive;
			selected = (positive && f->value[coord] < hi) ||
				(!positive && f->value[coord] > lo);
		}
		memset(&f->block, 0, sizeof(f->block));
		if (!selected) {
			f->decision_reason = 64;
			memset(&f->baseline, 0, sizeof(f->baseline));
			return LEO_FB_BOUND;
		}
		value = f->value[coord];
		/* Integer percent BDP: nearest point, at least one percentage point. */
		step = (u32)leo_fb_div((u64)value * f->cfg.step_pct + 50, 100);
		if (!step)
			step = 1;
		lo = coord ? LEO_FB_RAMP_MIN : LEO_FB_BDP_MIN;
		hi = coord ? LEO_FB_RAMP_MAX : LEO_FB_BDP_MAX;
		value = positive ? value + step : value - step;
		f->trial_old = f->value[coord];
		f->trial_coord = coord;
		f->value[coord] = leo_fb_clamp(value, lo, hi);
		f->trial_active = 1;
		/* Reverse the next probe of this coordinate, including at bounds. */
		if (positive)
			f->direction_mask &= ~(1U << coord);
		else
			f->direction_mask |= 1U << coord;
		return LEO_FB_TRIAL;
	}

	base_score = leo_fb_div(f->baseline.score, f->baseline.count);
	trial_score = leo_fb_div(f->block.score, f->block.count);
	base_gap = leo_fb_div(f->baseline.gap, f->baseline.count);
	trial_gap = leo_fb_div(f->block.gap, f->block.count);
	rb = leo_fb_div(f->baseline.ref_rate, f->baseline.count);
	rt = leo_fb_div(f->block.ref_rate, f->block.count);
	diff = rb > rt ? rb - rt : rt - rb;
	if (diff > leo_fb_div(rb * 20, 100)) {
		f->decision_reason = 16;
		leo_fb_rollback(f);
		return LEO_FB_DRIFT;
	}
	/* Bits: 1=no improvement, 2=margin, 4=PRE, 8=OFO, 16=rate drift. */
	if (trial_score >= base_score)
		f->decision_reason |= 1;
	if (trial_score * 100 > base_score * (100 - f->cfg.min_gain_pct))
		f->decision_reason |= 2;
	if (f->block.pre_bad > f->baseline.pre_bad)
		f->decision_reason |= 4;
	if (trial_gap > base_gap + (base_gap / 5 > 10000 ? base_gap / 5 : 10000))
		f->decision_reason |= 8;
	if (!f->decision_reason) {
		f->trial_active = 0;
		f->invalid_trial = 0;
		memset(&f->block, 0, sizeof(f->block));
		memset(&f->baseline, 0, sizeof(f->baseline));
		return LEO_FB_ACCEPT;
	}
	leo_fb_rollback(f);
	return LEO_FB_REJECT;
}
#endif
