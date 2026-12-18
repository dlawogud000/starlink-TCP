/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _TCP_REDHAT_ZERO_CORE_H
#define _TCP_REDHAT_ZERO_CORE_H
/* Small pure helpers, also used by the executable timing/credit tests. */
static inline u32 leo_zero_bootstrap(u32 bdp, u32 mss, u32 scale)
{
	u64 w = min_t(u64, bdp, (u64)mss * 4);
	u64 aligned = w ? ((w + scale - 1) / scale) * scale : 0;
	return (u32)min_t(u64, aligned, bdp);
}

static inline u32 leo_zero_ramp(u32 start, u32 end, u64 elapsed, u32 duration)
{
	if (!duration || end <= start)
		return end;
	return start + (u32)div64_u64((u64)(end - start) *
		min_t(u64, elapsed, duration), duration);
}

static inline u32 leo_zero_recovery_window(u32 start, u32 bdp, u32 normal,
					 u64 elapsed, u32 first, u32 second)
{
	u32 w;
	if (elapsed < first)
		w = leo_zero_ramp(start, max_t(u32, start, bdp), elapsed, first);
	else
		w = leo_zero_ramp(min_t(u32, max_t(u32, start, bdp), normal),
				 normal, elapsed - first, second);
	return min_t(u32, normal, w);
}
/* Independent opt-ins for the Zero path, frozen at PRE. */
#define LEO_Z_PROBE 1U
#define LEO_Z_COST  2U
#define LEO_Z_DRAIN 4U
#define LEO_Z_NEAR  8U
#define LEO_Z_LATE  1U /* credit above the probe size at OUTAGE */
#define LEO_Z_IDLE  2U /* no probe confirmation at fallback */
#define LEO_Z_FAST  8U /* delivered above PRE snapshot */
#define LEO_Z_GAP   4U /* stalled ACK progress or an OFO gap */

/* PRE can replenish only ahead of a linear depletion schedule. Bound
 * cumulative extra credit by BDP/8. Stop replenishing half an RTT before
 * OUTAGE. Use actual rcv_nxt progress, including bytes in coalesced SKBs.
 */
static inline u32 leo_trial_hold(struct tcp_leo_zero_state *z, u64 now,
				 u32 nxt, u32 left)
{
	struct leo_zero_trial *a = &z->trial;
	u64 cutoff = z->outage_mono_us;
	u32 used = nxt - a->entry_seq;
	u32 extra = used + left - z->start_credit;
	u32 budget = z->bdp_wnd / 8;
	u32 target = left;

	if ((a->flags & LEO_Z_DRAIN) && !a->near_active && cutoff > a->rtt / 2 &&
	    now < cutoff - a->rtt / 2 && extra < budget) {
		u32 span, want;

		cutoff -= a->rtt / 2;
		span = min_t(u64, cutoff - a->entry_us, U32_MAX);
		want = z->start_credit - leo_zero_ramp(0, z->start_credit,
						      now - a->entry_us, span);
		if (want > left)
			target += min_t(u32, want - left, budget - extra);
	}
	/* A moving 1-MSS floor with at most four MSS beyond the last
	 * drain edge. Once exhausted, hold the edge until the probe. */
	if ((a->flags & LEO_Z_NEAR) && target < a->mss) {
		u32 spent;

		if (!a->near_active) {
			a->near_active = true;
			a->near_seq = nxt;
		}
		spent = nxt - a->near_seq;
		if (spent < 4 * a->mss)
			target = max_t(u32, target,
				min_t(u32, a->mss, 4 * a->mss - spent));
	}
	return target;
}

/* One fixed probe right edge, never a replenishing probe window.
 * Confirm only when cumulative progress exceeds all previously granted
 * credit. Old in-flight data and out-of-order arrivals cannot unlock it. */
static inline bool leo_trial_probe(struct tcp_leo_zero_state *z, u64 now,
				    u32 nxt, u32 left, u32 normal, u32 *target)
{
	struct leo_zero_trial *a = &z->trial;
	u32 used;

	if (!a->probing && now >= a->probe_us && now < z->reopen_mono_us &&
	    left < min_t(u32, normal, z->bootstrap_wnd)) {
		a->probing = true;
		a->probe_seq = nxt;
		a->probe_bytes = left;
	}
	if (!a->probing)
		return false;
	used = nxt - a->probe_seq;
	if (used > a->probe_bytes) {
		a->confirmed = true;
		return true;
	}
	*target = max_t(u32, left, z->bootstrap_wnd - used);
	return false;
}

/* Slow the ramp by 50% during evidence of a gap or stalled delivery.
 * A failed probe costs half an RTT. Total extension never exceeds 2 RTT.
 * Even if the receiver is silent, timer ticks guarantee progress. */
static inline u64 leo_trial_elapsed(struct tcp_leo_zero_state *z, u64 now,
				     u32 nxt, bool gap)
{
	struct leo_zero_trial *a = &z->trial;
	u64 elapsed = now - z->recovery_start_us;
	u64 delta = now - a->last_us;
	u64 limit = 2ULL * a->rtt;
	u64 old = a->penalty_us;
	u64 span = now - a->sample_us;

	/* Compare cumulative advancement against 125% of the NORMAL rate.
	 * This is a pressure signal, not a claim of packet loss. */
	if (span >= clamp_t(u32, a->rtt / 4, 5000, 25000)) {
		u64 rate = div64_u64((u64)(nxt - a->sample_seq) * 1000000, span);

		a->fast = a->rate_Bps && rate > a->rate_Bps + a->rate_Bps / 4;
		if (a->fast)
			a->costs |= LEO_Z_FAST;
		a->sample_seq = nxt;
		a->sample_us = now;
	}

	if (nxt != a->last_seq) {
		a->last_seq = nxt;
		a->progress_us = now;
	}
	if (gap || now - a->progress_us >= a->rtt) {
		a->costs |= LEO_Z_GAP;
		a->penalty_us += delta / 2;
	} else if (a->fast) {
		a->penalty_us += delta / 2;
	} else if (a->costs & LEO_Z_IDLE) {
		/* Charge only the overlap with the first RTT. */
		u64 prev = a->last_us - z->recovery_start_us;

		if (prev < a->rtt)
			a->penalty_us += min_t(u64, delta, a->rtt - prev) / 2;
	}
	a->last_us = now;
	a->penalty_us = min_t(u64, limit, a->penalty_us);
	z->finish_us += a->penalty_us - old;
	z->retry_end_us += a->penalty_us - old;
	return elapsed - min_t(u64, elapsed, a->penalty_us);
}
#endif
