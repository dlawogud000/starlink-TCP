/* RedHAT fixed/feedback controller plus independent zero-credit experiment. */
/*
 * Ordinary fixed/feedback modes use the same post-H new-payload/timeout gate.
 * The opt-in zero-credit path has its own independent H+delay timer gate.
 * recovery_enable controls ONLY the initial remaining-window -> 1-BDP ramp.
 * Both modes then reopen the ordinary TCP window over two frozen NORMAL RTTs.
 * NORMAL itself has no RedHAT BDP cap. PRE/DRAIN/OUTAGE policy is unchanged.
 */
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/timekeeping.h>
#include <linux/tcp.h>

#include <net/sock.h>
#include <net/tcp.h>
#include <net/tcp_redhat.h>

#include <net/tcp_redhat_zero.h>

static bool leo_zero_requested(struct sock *sk);
static void leo_zero_exit_if_needed(struct sock *sk);
static u32 leo_zero_target(struct sock *sk, u32 normal, u64 real, u64 mono);
static void leo_zero_note_rx(struct sock *sk, u32 seq, u32 end_seq);

#define LEO_USEC_PER_MSEC 1000ULL
#define LEO_USEC_PER_SEC  1000000ULL

static u64 leo_now_real_us(void)
{
	return div_u64(ktime_get_real_ns(), NSEC_PER_USEC);
}

static u64 leo_now_mono_us(void)
{
	return div_u64(ktime_get_ns(), NSEC_PER_USEC);
}

static u32 leo_ewma_u32(u32 old, u32 sample, u32 shift)
{
	if (!old)
		return sample;

	shift = clamp_t(u32, shift, 1, 8);
	return old - (old >> shift) + (sample >> shift);
}

static u64 leo_ewma_u64(u64 old, u64 sample, u32 shift)
{
	if (!old)
		return sample;

	shift = clamp_t(u32, shift, 1, 8);
	return old - (old >> shift) + (sample >> shift);
}

static bool tcp_leo_port_matches(const struct sock *sk)
{
	const struct inet_sock *inet = inet_sk(sk);
	const struct net *net = sock_net(sk);
	u16 sport;
	u16 dport;
	int i;

	sport = ntohs(READ_ONCE(inet->inet_sport));
	dport = ntohs(READ_ONCE(inet->inet_dport));

	for (i = 0; i < 4; i++) {
		u32 port;

		port = READ_ONCE(
			net->ipv4.sysctl_tcp_leo_dynamic_allow_ports[i]);

		/* 0 means unused slot. */
		if (!port)
			continue;

		if (sport == port || dport == port)
			return true;
	}

	return false;
}

/*
 * The existing periodic model should use the same clock base as the old code.
 * Replace this helper with the exact time source currently used by
 * tcp_leo_rwnd_phase_ms().
 */
static u64 leo_period_position_us(struct net *net, u64 now_us)
{
	u64 period_us;
	u64 offset_us;

	period_us = (u64)READ_ONCE(
		net->ipv4.sysctl_tcp_leo_rwnd_period_ms) *
		LEO_USEC_PER_MSEC;
	offset_us = (u64)READ_ONCE(
		net->ipv4.sysctl_tcp_leo_rwnd_offset_ms) *
		LEO_USEC_PER_MSEC;

	if (!period_us)
		return 0;

	return (now_us + period_us - (offset_us % period_us)) % period_us;
}

static u64 leo_period_id(struct net *net, u64 now_us)
{
	u64 period_us;
	u64 offset_us;

	period_us = (u64)READ_ONCE(
		net->ipv4.sysctl_tcp_leo_rwnd_period_ms) *
		LEO_USEC_PER_MSEC;
	offset_us = (u64)READ_ONCE(
		net->ipv4.sysctl_tcp_leo_rwnd_offset_ms) *
		LEO_USEC_PER_MSEC;

	if (!period_us)
		return 0;

	return div64_u64(now_us + period_us - (offset_us % period_us),
			 period_us);
}

/* Per-socket effective factor; the experiment sysctl remains the initial seed. */
static u32 leo_fb_effective_bdp_factor(struct sock *sk)
{
	struct tcp_leo_feedback_state *f = &tcp_sk(sk)->leo_state.feedback;

	if (f->initialized && f->cfg.mode == 2)
		return f->value[0];
	return READ_ONCE(sock_net(sk)->ipv4.sysctl_tcp_leo_dynamic_bdp_factor);
}

static u32 leo_min_rwnd(struct sock *sk, u64 rate_Bps, u32 bdp_rtt_us)
{
	struct net *net = sock_net(sk);
	struct tcp_sock *tp = tcp_sk(sk);
	struct inet_connection_sock *icsk = inet_csk(sk);
	u32 min_segs;
	u32 mss;
	u32 scale;
	u32 bdp_factor;
	u64 mss_floor;
	u64 bdp;
	u64 bdp_floor;
	u64 min_win;
	u64 aligned;

	/* The factor is an absolute BDP percentage, learned only in mode=2. */
	bdp_factor = leo_fb_effective_bdp_factor(sk);

	min_segs = max_t(u32, 1,
		READ_ONCE(net->ipv4.sysctl_tcp_leo_rwnd_min_segs));

	bdp = div64_u64(rate_Bps * (u64)bdp_rtt_us,
			LEO_USEC_PER_SEC);
	bdp_floor = div64_u64(bdp * bdp_factor, 100);

	mss = READ_ONCE(icsk->icsk_ack.rcv_mss);
	if (!mss)
		mss = READ_ONCE(tp->advmss);
	if (!mss)
		mss = TCP_MSS_DEFAULT;

	scale = 1U << tp->rx_opt.rcv_wscale;
	mss_floor = (u64)min_segs * mss;
	min_win = max_t(u64, bdp_floor, mss_floor);

	/* Align without allowing a u32 wrap after ALIGN(). */
	aligned = ALIGN(min_win, (u64)scale);
	return (u32)min_t(u64, aligned, U32_MAX);
}

static u32 leo_read_receiver_rtt_us(struct sock *sk)
{
	struct tcp_sock *tp = tcp_sk(sk);
	struct net *net = sock_net(sk);
	u32 scaled;
	u32 rtt_us;

	scaled = READ_ONCE(tp->rcv_rtt_est.rtt_us);
	rtt_us = scaled >> 3;

	if (!rtt_us) {
		rtt_us = max_t(u32, 1,
			READ_ONCE(
				net->ipv4.sysctl_tcp_leo_dynamic_fallback_rtt_ms)) *
			LEO_USEC_PER_MSEC;
	}

	return rtt_us;
}

static u64 leo_fallback_rate_Bps(struct net *net)
{
    u64 mbps;

    mbps = max_t(u32, 1,
        READ_ONCE(net->ipv4.sysctl_tcp_leo_dynamic_fallback_rate_mbps));

    /* Mbps -> bytes/s */
    return div64_u64(mbps * 1000000ULL, 8);
}

static void leo_update_measurements(struct sock *sk, u32 normal_win,
                    u64 now_us, enum tcp_leo_phase phase)
{
    struct tcp_sock *tp = tcp_sk(sk);
    struct tcp_leo_dynamic_state *st = &tp->leo_state;
    struct net *net = sock_net(sk);
    u32 sample_ms;
    u32 shift;
    u32 rtt_sample_us;
    u64 bytes_now;
    u64 delta_bytes;
    u64 delta_us;
    u64 rate_sample_Bps;

    sample_ms = max_t(u32, 1,
        READ_ONCE(net->ipv4.sysctl_tcp_leo_dynamic_sample_ms));
    shift = READ_ONCE(net->ipv4.sysctl_tcp_leo_dynamic_ewma_shift);

    if (!st->initialized) {
        memset(st, 0, offsetof(struct tcp_leo_dynamic_state, zero));
        st->last_sample_us = now_us;
        st->last_bytes_received = READ_ONCE(tp->bytes_received);
        st->normal_rwnd_ewma = normal_win;
        st->rtt_us = leo_read_receiver_rtt_us(sk);
        st->rtt_baseline_us = st->rtt_us;
        st->recv_rate_Bps_ewma = leo_fallback_rate_Bps(net);
        st->current_phase = TCP_LEO_NORMAL;
        st->initialized = 1;
        return;
    }

    delta_us = now_us - st->last_sample_us;
    if (delta_us < (u64)sample_ms * LEO_USEC_PER_MSEC)
        return;

    bytes_now = READ_ONCE(tp->bytes_received);
    delta_bytes = bytes_now - st->last_bytes_received;

    if (phase == TCP_LEO_NORMAL && delta_bytes) {
        /*
         * Keep the 50-ms measurement cadence, but smooth only real
         * receive-rate samples.  Feeding a synthetic zero into the EWMA
         * because one sampling interval happened to contain no data would
         * collapse the BDP estimate and make the controller too aggressive.
         *
         * With sample_ms=50 and ewma_shift=2, the estimate reacts on roughly
         * a few-hundred-ms time scale, which is a useful starting point for
         * Starlink's bursty downlink.
         */
        rate_sample_Bps = div64_u64(
            delta_bytes * LEO_USEC_PER_SEC, delta_us);
        st->recv_rate_Bps_ewma = leo_ewma_u64(
            st->recv_rate_Bps_ewma, rate_sample_Bps, shift);
    }

    rtt_sample_us = leo_read_receiver_rtt_us(sk);
    st->rtt_us = rtt_sample_us;

    if (phase == TCP_LEO_NORMAL) {
        /*
         * rtt_baseline_us is used as a base-RTT estimate for BDP.
         * Do not EWMA queueing delay into the BDP floor: a temporary RTT
         * increase should not make the minimum rwnd larger.  For the current
         * short-lived experiment flows, a per-connection running minimum is
         * a simple and stable baseline.
         */
        if (!st->rtt_baseline_us ||
            rtt_sample_us < st->rtt_baseline_us)
            st->rtt_baseline_us = rtt_sample_us;
    }

    /*
     * Do not learn the window while our own controller is reducing it.
     * Otherwise the controlled rwnd becomes the next 'normal' rwnd.
     */
    if (phase == TCP_LEO_NORMAL)
        st->normal_rwnd_ewma = leo_ewma_u32(
            st->normal_rwnd_ewma, normal_win, shift);

    st->last_bytes_received = bytes_now;
    st->last_sample_us = now_us;
}

/*
 * Final receive-window floor for DRAIN/OUTAGE.
 *
 * This helper returns only the MSS floor. leo_edge_hold_target() combines
 * it with frozen_min_rwnd, so the configured BDP floor still applies during
 * DRAIN/OUTAGE.
 */
static u32 leo_mss_floor_rwnd(struct sock *sk)
{
	struct net *net = sock_net(sk);
	struct tcp_sock *tp = tcp_sk(sk);
	struct inet_connection_sock *icsk = inet_csk(sk);
	u32 min_segs;
	u32 mss;
	u32 scale;
	u64 floor;
	u64 aligned;

	min_segs = max_t(u32, 1,
		READ_ONCE(net->ipv4.sysctl_tcp_leo_rwnd_min_segs));

	mss = READ_ONCE(icsk->icsk_ack.rcv_mss);
	if (!mss)
		mss = READ_ONCE(tp->advmss);
	if (!mss)
		mss = TCP_MSS_DEFAULT;

	scale = 1U << tp->rx_opt.rcv_wscale;

	floor = (u64)min_segs * mss;

	/*
	 * Keep the advertised window aligned to the negotiated
	 * receive-window scale.
	 */
	aligned = ALIGN(floor, (u64)scale);

	return (u32)min_t(u64, aligned, U32_MAX);
}


/*
 * Return how much sequence-space credit remains under the last
 * advertised receive-window right edge.
 *
 * Linux TCP keeps:
 *
 *   rcv_wup = rcv_nxt corresponding to the last window update
 *   rcv_wnd = last advertised window
 *
 * Therefore:
 *
 *   right_edge = rcv_wup + rcv_wnd
 *
 * and the currently remaining credit is:
 *
 *   right_edge - rcv_nxt
 *
 * If we advertise exactly this remaining amount, receiving new
 * in-order data decreases rwnd by the same amount that rcv_nxt
 * advances, keeping the advertised right edge fixed.
 */
static u32 leo_last_advertised_remaining(
	const struct tcp_sock *tp)
{
	return tcp_receive_window(tp);
}


/*
 * DRAIN/OUTAGE target.
 *
 * PRE has already reduced rwnd toward frozen_min_rwnd
 * (for example 0.25 BDP).
 *
 * From DRAIN onward, do not keep advertising that same fixed
 * window.  A fixed rwnd would move the advertised right edge
 * forward whenever rcv_nxt advances and therefore continuously
 * grant new sender credit.
 *
 * Instead hold the previously advertised right edge fixed.
 *
 * Example:
 *
 *   rcv_nxt = 100 KB, rwnd = 100 KB -> edge = 200 KB
 *   receive 30 KB
 *   rcv_nxt = 130 KB, rwnd =  70 KB -> edge = 200 KB
 *
 * Hold the right edge while the remaining credit exceeds frozen_min_rwnd.
 * At the effective floor, keep a nonzero moving window; this grants some
 * new credit as data arrives and is not a complete transmission stop.
 */

static u32 leo_edge_hold_target(struct sock *sk)
{
    struct tcp_sock *tp = tcp_sk(sk);
    struct tcp_leo_dynamic_state *st = &tp->leo_state;

    u32 remaining;
    u32 floor;

    remaining =
        leo_last_advertised_remaining(tp);

    floor = max(
        leo_mss_floor_rwnd(sk),
        st->frozen_min_rwnd
    );

    return max(remaining, floor);
}


static u32 leo_calc_pre_us(struct net *net,
			   u32 start_rwnd,
			   u32 min_rwnd,
			   u64 rate_Bps,
			   u32 rtt_us)
{
	u32 min_ms;
	u32 max_ms;
	u64 min_us;
	u64 max_us;

	u32 delta_bytes;
	u64 bdp_bytes;

	u64 avg_rate_Bps;
	u64 pre_us;

	min_ms = max_t(u32, 1,
		READ_ONCE(
			net->ipv4.sysctl_tcp_leo_dynamic_pre_min_ms));

	max_ms = max_t(u32, 1,
		READ_ONCE(
			net->ipv4.sysctl_tcp_leo_dynamic_pre_max_ms));

	if (min_ms > max_ms)
		swap(min_ms, max_ms);

	min_us = (u64)min_ms * LEO_USEC_PER_MSEC;
	max_us = (u64)max_ms * LEO_USEC_PER_MSEC;

	/*
	 * Nothing to drain, or no usable rate/RTT estimate.
	 */
	if (start_rwnd <= min_rwnd ||
	    !rate_Bps ||
	    !rtt_us)
		return (u32)min_us;

	delta_bytes = start_rwnd - min_rwnd;

	/*
	 * BDP = rate * RTT
	 *
	 * mul_u64_u32_div() avoids an unnecessary intermediate
	 * multiplication overflow.
	 */
	bdp_bytes = mul_u64_u32_div(
		rate_Bps,
		rtt_us,
		(u32)LEO_USEC_PER_SEC);

	if (!bdp_bytes) {
		pre_us = div64_u64(
			(u64)delta_bytes * LEO_USEC_PER_SEC,
			rate_Bps);

		return (u32)clamp_t(
			u64,
			pre_us,
			min_us,
			max_us);
	}

	/*
	 * Case 1:
	 *
	 *   W_min >= BDP
	 *
	 * The entire PRE trajectory stays above BDP, so reducing rwnd
	 * should not itself limit throughput.
	 *
	 * This is identical to the old calculation:
	 *
	 *   T = delta_window / R0
	 */
	if ((u64)min_rwnd >= bdp_bytes) {

		avg_rate_Bps = rate_Bps;

	/*
	 * Case 2:
	 *
	 *   W_start <= BDP
	 *
	 * The entire PRE trajectory is rwnd-limited.
	 *
	 * Since W(t) decreases linearly, W / RTT also decreases
	 * linearly.  Its average over the trajectory is:
	 *
	 *       W_start + W_min
	 *   R = -----------------
	 *            2 RTT
	 */
	} else if ((u64)start_rwnd <= bdp_bytes) {

		u64 avg_wnd;

		avg_wnd =
			((u64)start_rwnd + (u64)min_rwnd) / 2;

		avg_rate_Bps = mul_u64_u32_div(
			avg_wnd,
			(u32)LEO_USEC_PER_SEC,
			rtt_us);

		/*
		 * Numerical/sanity protection:
		 * the rwnd-limited model must never predict a rate above
		 * the measured pre-handover receive rate.
		 */
		avg_rate_Bps =
			min_t(u64, avg_rate_Bps, rate_Bps);

	/*
	 * Case 3:
	 *
	 *   W_start > BDP > W_min
	 *
	 * First part:
	 *
	 *   W_start -> BDP
	 *
	 * receives at approximately R0.
	 *
	 * Second part:
	 *
	 *   BDP -> W_min
	 *
	 * becomes rwnd-limited, with average rate:
	 *
	 *       BDP + W_min
	 *   R = ---------------
	 *          2 RTT
	 *
	 * Because the existing desired window trajectory is linear in
	 * window space, calculate the average rate weighted by the
	 * amount of window reduction in each region.
	 */
	} else {

		u32 bdp_u32;
		u32 high_bytes;
		u32 low_bytes;

		u64 avg_low_wnd;
		u64 avg_low_rate_Bps;

		u64 high_component;
		u64 low_component;

		/*
		 * We are in start_rwnd > BDP, therefore BDP is guaranteed
		 * to fit below the u32 start window in this branch.
		 */
		bdp_u32 = (u32)bdp_bytes;

		high_bytes =
			start_rwnd - bdp_u32;

		low_bytes =
			bdp_u32 - min_rwnd;

		avg_low_wnd =
			((u64)bdp_u32 +
			 (u64)min_rwnd) / 2;

		avg_low_rate_Bps =
			mul_u64_u32_div(
				avg_low_wnd,
				(u32)LEO_USEC_PER_SEC,
				rtt_us);

		avg_low_rate_Bps =
			min_t(u64,
			      avg_low_rate_Bps,
			      rate_Bps);

		/*
		 * Weighted average:
		 *
		 * R_avg =
		 *   R0 * high_bytes / delta
		 * + R_low_avg * low_bytes / delta
		 *
		 * mul_u64_u32_div() avoids large intermediate products.
		 */
		high_component =
			mul_u64_u32_div(
				rate_Bps,
				high_bytes,
				delta_bytes);

		low_component =
			mul_u64_u32_div(
				avg_low_rate_Bps,
				low_bytes,
				delta_bytes);

		avg_rate_Bps =
			high_component +
			low_component;
	}

	/*
	 * Defensive fallback.
	 */
	if (!avg_rate_Bps)
		avg_rate_Bps = 1;

	/*
	 * Required PRE duration:
	 *
	 *   T_pre =
	 *       required receive-window advancement
	 *       ------------------------------------
	 *       expected average receive rate
	 */
	pre_us = div64_u64(
		(u64)delta_bytes * LEO_USEC_PER_SEC,
		avg_rate_Bps);

	return (u32)clamp_t(
		u64,
		pre_us,
		min_us,
		max_us);
}

#include "tcp_redhat_feedback_impl.h"

static u32 leo_prediction_guard_us(struct net *net)
{
    return (u32)(
        (u64)READ_ONCE(
            net->ipv4.sysctl_tcp_leo_dynamic_prediction_guard_ms)
        * LEO_USEC_PER_MSEC
    );
}

static u32 leo_calc_drain_us(struct net *net, u32 rtt_us)
{
    u64 min_us;
    u64 max_us;
    u64 drain_us;

    min_us =
        (u64)READ_ONCE(
            net->ipv4.sysctl_tcp_leo_dynamic_drain_min_ms) *
        LEO_USEC_PER_MSEC;

    max_us =
        (u64)READ_ONCE(
            net->ipv4.sysctl_tcp_leo_dynamic_drain_max_ms) *
        LEO_USEC_PER_MSEC;

    if (min_us > max_us)
        swap(min_us, max_us);

    drain_us = rtt_us / 2;

    return (u32)clamp_t(
        u64,
        drain_us,
        min_us,
        max_us);
}

/* Common finite interval used by both restoration stages. */
static u32 leo_normal_restore_us(u32 rtt_us)
{
	/* Two stages must fit in frozen_recovery_us without overflow. */
	return (u32)min_t(u64, 2ULL * max_t(u32, rtt_us, 1), U32_MAX / 2);
}

static u32 leo_calc_recovery_us(struct net *net, u32 rtt_us)
{
	if (!READ_ONCE(net->ipv4.sysctl_tcp_leo_dynamic_recovery_enable))
		return 0;

	return leo_normal_restore_us(rtt_us);
}

/* Use the NORMAL snapshot, never a rate learned during OUTAGE. */
static u32 leo_resume_bdp_rwnd(struct sock *sk)
{
	struct tcp_sock *tp = tcp_sk(sk);
	struct tcp_leo_dynamic_state *st = &tp->leo_state;
	u64 bdp;
	u64 scale = 1U << tp->rx_opt.rcv_wscale;

	bdp = mul_u64_u32_div(st->frozen_recv_rate_Bps,
			     st->frozen_bdp_rtt_us, (u32)LEO_USEC_PER_SEC);
	bdp = max_t(u64, bdp, max(leo_mss_floor_rwnd(sk),
				st->frozen_min_rwnd));
	return (u32)min_t(u64, ALIGN(bdp, scale), U32_MAX);
}

/*
 * Called after receive validation/window/memory checks, BEFORE insertion
 * into either receive queue. Check the existing OFO intervals so a duplicate
 * OFO segment cannot falsely terminate OUTAGE. A newly filled hole counts
 * even when it is below the highest sequence number received so far.
 */
static bool leo_has_new_payload(const struct tcp_sock *tp, u32 seq, u32 end_seq)
{
	struct rb_node *node = tp->out_of_order_queue.rb_node;
	struct sk_buff *skb;
	u32 cursor = seq;

	if (!after(end_seq, tp->rcv_nxt))
		return false;
	if (!after(seq, tp->rcv_nxt))
		return true;

	/* Find the interval containing cursor, if there is one. */
	while (node) {
		skb = rb_entry(node, struct sk_buff, rbnode);
		if (before(cursor, TCP_SKB_CB(skb)->seq)) {
			node = node->rb_left;
		} else if (!before(cursor, TCP_SKB_CB(skb)->end_seq)) {
			node = node->rb_right;
		} else {
			break;
		}
	}
	if (!node)
		return true;

	for (;;) {
		skb = rb_entry(node, struct sk_buff, rbnode);
		cursor = TCP_SKB_CB(skb)->end_seq;
		if (!before(cursor, end_seq))
			return false;
		node = rb_next(node);
		if (!node)
			return true;
		skb = rb_entry(node, struct sk_buff, rbnode);
		if (before(cursor, TCP_SKB_CB(skb)->seq))
			return true;
	}
}

void tcp_leo_dynamic_note_rx_data(struct sock *sk, u32 seq, u32 end_seq)
{
	struct tcp_sock *tp = tcp_sk(sk);
	struct tcp_leo_dynamic_state *st = &tp->leo_state;

	leo_zero_note_rx(sk, seq, end_seq);

	if (!st->initialized || !st->frozen || st->recovery_started ||
	    !tcp_leo_dynamic_active(sk))
		return;
	/* Ignore pre-H traffic and pure ACK/FIN-only segments. */
	if (seq == end_seq ||
	    leo_period_id(sock_net(sk), leo_now_real_us()) <= st->frozen_period_id)
		return;
	if (!leo_has_new_payload(tp, seq, end_seq))
		return;

	st->post_handover_data_seen = 1;
	/* Send the new window in this packet's ACK, including on the fast path.
	 * Do not call tcp_send_ack() here: the data/SACK queues are not updated yet.
	 */
	inet_csk_schedule_ack(sk);
	inet_csk(sk)->icsk_ack.pending |= ICSK_ACK_NOW;
}

static u32 leo_calc_outage_us(struct net *net,
                              u32 rtt_us,
                              u32 rtt_min_us)
{
    u64 outage_us;
    u64 min_us;
    u64 max_us;
    u64 guard_us;
    u64 theoretical_min;
    u64 prediction_guard_us;
    u64 max_bound_us;

    min_us =
        (u64)READ_ONCE(
            net->ipv4.sysctl_tcp_leo_dynamic_outage_min_ms) *
        LEO_USEC_PER_MSEC;

    max_us =
        (u64)READ_ONCE(
            net->ipv4.sysctl_tcp_leo_dynamic_outage_max_ms) *
        LEO_USEC_PER_MSEC;

    guard_us =
        (u64)READ_ONCE(
            net->ipv4.sysctl_tcp_leo_dynamic_outage_guard_ms) *
        LEO_USEC_PER_MSEC;
    prediction_guard_us = leo_prediction_guard_us(net);

    if (min_us > max_us)
        swap(min_us, max_us);

    if (rtt_us > rtt_min_us)
        theoretical_min =
            (rtt_us - rtt_min_us) / 2;
    else
        theoretical_min = 0;

    if (READ_ONCE(
            net->ipv4.sysctl_tcp_leo_dynamic_pred_guard_to_outage)) {
        outage_us =
            theoretical_min + guard_us + prediction_guard_us;
        max_bound_us = max_us + prediction_guard_us;
    } else {
        /*
         * Recommended CUBIC setting: prediction_guard is used only on the
         * pre-handover side.  OUTAGE then contains only the RTT-derived
         * minimum plus outage_guard.
         */
        outage_us = theoretical_min + guard_us;
        max_bound_us = max_us;
    }

    outage_us = clamp_t(
        u64,
        outage_us,
        min_us,
        max_bound_us);

    /*
     * Bound this scheduled parameter. Actual OUTAGE release after predicted
     * H is controlled separately by new-payload arrival or the fallback.
     */
    outage_us =
        min_t(u64, outage_us, rtt_us / 2);

    return (u32)outage_us;
}

static u64 leo_required_freeze_ahead_us(
	struct sock *sk,
	u32 normal_win)
{
	struct tcp_sock *tp = tcp_sk(sk);
	struct tcp_leo_dynamic_state *st = &tp->leo_state;
	struct net *net = sock_net(sk);
	u32 min_rwnd;
	u32 start_rwnd;
	u32 rtt_us;
	u32 bdp_rtt_us;
	u32 pre_us;
	u64 rate_Bps;
	u64 guard_us;
	u64 drain_us;
	u64 prediction_guard_us;

	rtt_us = st->rtt_us ?
		st->rtt_us : leo_read_receiver_rtt_us(sk);

	/* Use base RTT, not queue-inflated RTT, for the BDP floor. */
	bdp_rtt_us = st->rtt_baseline_us ?
		st->rtt_baseline_us : rtt_us;

	rate_Bps = st->recv_rate_Bps_ewma ?
		st->recv_rate_Bps_ewma : leo_fallback_rate_Bps(net);

	min_rwnd = leo_min_rwnd(sk, rate_Bps, bdp_rtt_us);
	min_rwnd = min(min_rwnd, normal_win);

	start_rwnd = st->normal_rwnd_ewma ?
		st->normal_rwnd_ewma : normal_win;
	start_rwnd = min(start_rwnd, normal_win);
	start_rwnd = max(start_rwnd, min_rwnd);
	start_rwnd = max(start_rwnd, tcp_receive_window(tp));

    pre_us = leo_calc_pre_us(net,
                start_rwnd,
                min_rwnd,
                rate_Bps,
                rtt_us);

	drain_us = leo_calc_drain_us(net, rtt_us);
	prediction_guard_us = leo_prediction_guard_us(net);

	guard_us =
		(u64)READ_ONCE(
			net->ipv4.sysctl_tcp_leo_dynamic_freeze_guard_ms) *
		LEO_USEC_PER_MSEC;

	/*
	 * Do not shorten PRE here merely because the BDP is small.  Without a
	 * normal-rwnd cap, the receiver may already have advertised several MB
	 * of sequence-space credit.  The shrink-safe PRE still needs enough ACK
	 * advancement to consume that previously advertised window.
	 */
	return (u64)pre_us + rtt_us / 2 + drain_us +
		guard_us + prediction_guard_us;
}

static void leo_freeze_parameters(struct sock *sk, u32 normal_win,
				  u64 now_us)
{
	struct tcp_sock *tp = tcp_sk(sk);
	struct tcp_leo_dynamic_state *st = &tp->leo_state;
	struct net *net = sock_net(sk);
	u32 min_rwnd;
	u32 start_rwnd;
	u32 rtt_us;
	u32 bdp_rtt_us;
	u64 rate_Bps;
	u32 pre_start_rwnd;

	/*
	 * Compute RTT/rate/min_rwnd before start_rwnd.  The previous version
	 * used min_rwnd in max(start_rwnd, min_rwnd) before initializing it.
	 */
	rtt_us = st->rtt_us ?
		st->rtt_us : leo_read_receiver_rtt_us(sk);
	bdp_rtt_us = st->rtt_baseline_us ?
		st->rtt_baseline_us : rtt_us;
	rate_Bps = st->recv_rate_Bps_ewma ?
		st->recv_rate_Bps_ewma : leo_fallback_rate_Bps(net);

	min_rwnd = leo_min_rwnd(sk, rate_Bps, bdp_rtt_us);
	/* Ordinary TCP remains the absolute upper bound. */
	min_rwnd = min(min_rwnd, normal_win);

	start_rwnd = st->normal_rwnd_ewma ?
		st->normal_rwnd_ewma : normal_win;
	start_rwnd = min(start_rwnd, normal_win);
	start_rwnd = max(start_rwnd, min_rwnd);

	st->frozen_period_id = leo_period_id(net, now_us);
	st->frozen_rtt_us = rtt_us;
	st->frozen_bdp_rtt_us = bdp_rtt_us;
	st->frozen_rtt_half_us = rtt_us / 2;
	st->frozen_recv_rate_Bps = rate_Bps;
	st->frozen_start_rwnd = start_rwnd;
	pre_start_rwnd = max(start_rwnd, tcp_receive_window(tp));
	st->frozen_min_rwnd = min_rwnd;
	st->frozen_pre_us = leo_calc_pre_us(net, pre_start_rwnd, min_rwnd,
				       rate_Bps, rtt_us);
	st->frozen_outage_us = leo_calc_outage_us(net, rtt_us,
					       bdp_rtt_us);
	st->frozen_drain_us = leo_calc_drain_us(net, rtt_us);
	st->frozen_bdp_recovery_us = leo_fb_ramp_duration(sk,
		leo_calc_recovery_us(net, rtt_us), 1);
	st->frozen_normal_restore_us = leo_fb_ramp_duration(sk,
		leo_normal_restore_us(rtt_us), 2);
	st->frozen_recovery_us = st->frozen_bdp_recovery_us +
		st->frozen_normal_restore_us;
	/* Fallback is evaluated on the next TCP/window callback, not a new timer. */
	st->frozen_resume_timeout_us = (u32)min_t(u64,
		max_t(u64, 2ULL * rtt_us,
			(u64)READ_ONCE(net->ipv4.sysctl_tcp_leo_dynamic_outage_max_ms) *
			LEO_USEC_PER_MSEC), U32_MAX);
	st->post_handover_data_seen = 0;
	st->frozen_prediction_guard_us = leo_prediction_guard_us(net);
	st->pre_started = 0;
	st->recovery_started = 0;
	st->recovery_start_real_us = 0;
	st->recovery_start_mono_us = 0;
	st->recovery_start_wnd = 0;
	st->recovery_end_wnd = 0;
	st->frozen_pre_start_wnd = 0;
	st->frozen_pre_start_rcv_nxt = 0;
	st->pre_handover_rcv_nxt = READ_ONCE(tp->rcv_nxt);
	st->frozen = 1;
	leo_fb_snapshot(sk);

	pr_info_ratelimited(
		"LEO freeze: rtt=%lluus base_rtt=%lluus half=%lluus "
		"rate=%lluBps rwnd=%llu min=%llu pre=%lluus "
		"drain=%lluus pred_guard=%lluus "
		"effective_drain=%lluus outage=%lluus recovery=%lluus\n",
		(unsigned long long)st->frozen_rtt_us,
		(unsigned long long)bdp_rtt_us,
		(unsigned long long)st->frozen_rtt_half_us,
		(unsigned long long)st->frozen_recv_rate_Bps,
		(unsigned long long)st->frozen_start_rwnd,
		(unsigned long long)st->frozen_min_rwnd,
		(unsigned long long)st->frozen_pre_us,
		(unsigned long long)st->frozen_drain_us,
		(unsigned long long)st->frozen_prediction_guard_us,
		(unsigned long long)(
			st->frozen_drain_us +
			st->frozen_prediction_guard_us),
		(unsigned long long)st->frozen_outage_us,
		(unsigned long long)st->frozen_recovery_us);
}

static void leo_maybe_arm_post_handover_quickack(
	struct sock *sk,
	u64 old_period_id,
	u64 current_period_id)
{
	struct tcp_sock *tp = tcp_sk(sk);
	struct tcp_leo_dynamic_state *st = &tp->leo_state;
	struct net *net = sock_net(sk);

	if (current_period_id <= old_period_id)
		return;

	if (READ_ONCE(
		net->ipv4.sysctl_tcp_leo_dynamic_quickack_pkts) <= 0)
		return;

	/*
	 * QUICKACK must be armed only once for each handover period.
	 *
	 * tcp_input.c consumes leo_post_ho_quickack and resets it,
	 * so that flag alone cannot be used to detect whether QUICKACK
	 * has already been armed during the current handover.
	 */
	if (st->quickack_armed_period_id == current_period_id)
		return;

	st->quickack_armed_period_id = current_period_id;
	tp->leo_post_ho_quickack = 1;

	if (READ_ONCE(net->ipv4.sysctl_tcp_leo_rwnd_debug))
		pr_info_ratelimited(
			"LEO quickack armed: period=%llu -> %llu\n",
			(unsigned long long)old_period_id,
			(unsigned long long)current_period_id);
}

static void leo_maybe_freeze(struct sock *sk, u32 normal_win, u64 now_us)
{
	struct tcp_sock *tp = tcp_sk(sk);
	struct tcp_leo_dynamic_state *st = &tp->leo_state;
	struct net *net = sock_net(sk);
	u64 period_us;
	u64 pos_us;
	u64 current_period_id;
	u64 until_handover_us;
	u64 freeze_ahead_us;

	period_us = (u64)READ_ONCE(
		net->ipv4.sysctl_tcp_leo_rwnd_period_ms) *
		LEO_USEC_PER_MSEC;
	if (!period_us)
		return;

	pos_us = leo_period_position_us(net, now_us);
	current_period_id = leo_period_id(net, now_us);
	until_handover_us = period_us - pos_us;
	freeze_ahead_us = leo_required_freeze_ahead_us(sk, normal_win);

	/*
	 * Boundary crossing is an event; phase observation is only a lazy sample
	 * of the time-based state machine.  Arm post-handover QUICKACK from the
	 * boundary crossing so skipped phases cannot suppress it.
	 */
	if (st->frozen && current_period_id > st->frozen_period_id &&
	    (!st->frozen_recovery_us || !st->recovery_started))
		leo_maybe_arm_post_handover_quickack(
			sk, st->frozen_period_id, current_period_id);

	/*
	 * Keep the snapshot through the common receive-resumption gate and ramp.
	 * A disabled ramp must NOT bypass the OUTAGE gate.
	 */
	if (st->frozen && st->recovery_started) {
		u64 recovery_elapsed_us =
			leo_now_mono_us() - st->recovery_start_mono_us;

		if (recovery_elapsed_us >= st->frozen_recovery_us)
			st->frozen = 0;
	}

	if (!st->frozen && until_handover_us <= freeze_ahead_us)
		leo_freeze_parameters(sk, normal_win, now_us);
}

static enum tcp_leo_phase leo_phase(struct sock *sk, u64 now_us,
                    u64 *elapsed_us)
{
    struct tcp_sock *tp = tcp_sk(sk);
    struct tcp_leo_dynamic_state *st = &tp->leo_state;
    struct net *net = sock_net(sk);
    u64 period_us;
    u64 pos_us;
    u64 current_period_id;
    u64 pre_start_us;
    u64 outage_start_us;
    u64 drain_start_us;
    u64 prediction_guard_us;

    *elapsed_us = 0;

    if (!st->frozen)
        return TCP_LEO_NORMAL;

    period_us = (u64)READ_ONCE(
        net->ipv4.sysctl_tcp_leo_rwnd_period_ms) *
        LEO_USEC_PER_MSEC;
    if (!period_us)
        return TCP_LEO_NORMAL;

    pos_us = leo_period_position_us(net, now_us);
    current_period_id = leo_period_id(net, now_us);
    prediction_guard_us = st->frozen_prediction_guard_us;

    /*
     * Before the predicted handover boundary, use the original
     * scheduled PRE -> DRAIN -> OUTAGE timeline.
     */
    if (current_period_id == st->frozen_period_id) {
		st->pre_handover_rcv_nxt = READ_ONCE(tp->rcv_nxt);
        outage_start_us =
            period_us > st->frozen_rtt_half_us ?
            period_us - st->frozen_rtt_half_us : 0;

        drain_start_us =
            outage_start_us >
                st->frozen_drain_us + prediction_guard_us ?
            outage_start_us -
                st->frozen_drain_us -
                prediction_guard_us : 0;

        pre_start_us =
            drain_start_us > st->frozen_pre_us ?
            drain_start_us - st->frozen_pre_us : 0;

        if (pos_us >= pre_start_us &&
            pos_us < drain_start_us) {
            *elapsed_us = pos_us - pre_start_us;
            return TCP_LEO_PRE_HANDOVER;
        }

        if (pos_us >= drain_start_us &&
            pos_us < outage_start_us) {
            *elapsed_us = pos_us - drain_start_us;
            return TCP_LEO_DRAIN;
        }

        if (pos_us >= outage_start_us) {
			*elapsed_us = pos_us - outage_start_us;
			return TCP_LEO_OUTAGE;
		}

        /*
         * Do not start recovery before predicted H even if the
         * configured OUTAGE is shorter than RTT/2.
         */
        return TCP_LEO_NORMAL;
    }

    /*
     * Both enable modes wait for the SAME post-H new-payload event.
     * No rcv_nxt gate: valid OFO data can prove receive resumption while a
     * preceding hole is still waiting for retransmission.
     */
	if (current_period_id > st->frozen_period_id) {
		if (!st->recovery_started) {
			u64 post_h_us;
			u32 remaining;
			u32 resume_bdp;
			bool timed_out;

			post_h_us = (current_period_id - st->frozen_period_id - 1) *
				period_us + pos_us;
			timed_out = post_h_us >= st->frozen_resume_timeout_us;
			if (!st->post_handover_data_seen && !timed_out)
				return TCP_LEO_OUTAGE;

			/* This latch records OUTAGE release even when the ramp is off. */
			st->recovery_started = 1;
			st->recovery_start_real_us = now_us;
			st->recovery_start_mono_us = leo_now_mono_us();
			remaining = leo_last_advertised_remaining(tp);
			resume_bdp = leo_resume_bdp_rwnd(sk);
			/* Both modes have the same initial 1-BDP target. Do not make the
			 * initial jump to BDP when the ramp is enabled.
			 */
			st->recovery_end_wnd = resume_bdp;
			st->recovery_start_wnd = max(remaining,
				max(leo_mss_floor_rwnd(sk), st->frozen_min_rwnd));
			if (st->recovery_start_wnd >= st->recovery_end_wnd)
				st->frozen_bdp_recovery_us = 0;
			st->frozen_recovery_us = st->frozen_bdp_recovery_us +
				st->frozen_normal_restore_us;

			if (READ_ONCE(net->ipv4.sysctl_tcp_leo_rwnd_debug))
				pr_info("LEO outage release: reason=%s post_h=%lluus "
					"start=%u end=%u bdp_target=%u remaining=%u "
					"bdp_ramp=%uus normal_restore=%uus total=%uus "
					"rtt=%uus base_rtt=%uus\n",
					st->post_handover_data_seen ? "new_payload" : "timeout",
					(unsigned long long)post_h_us,
					st->recovery_start_wnd, st->recovery_end_wnd,
					resume_bdp, remaining, st->frozen_bdp_recovery_us,
					st->frozen_normal_restore_us, st->frozen_recovery_us,
					st->frozen_rtt_us, st->frozen_bdp_rtt_us);
		}

		*elapsed_us = leo_now_mono_us() - st->recovery_start_mono_us;
		if (*elapsed_us < st->frozen_recovery_us)
			return TCP_LEO_RECOVERY;
		st->frozen = 0;
	}
	return TCP_LEO_NORMAL;
}

static u32 leo_pre_target(
	const struct tcp_sock *tp,
	const struct tcp_leo_dynamic_state *st,
	u64 elapsed_us)
{
	u64 planned;
	u64 received;
	u64 reduction;
	u32 delta_wnd;

	if (!st->pre_started)
		return st->frozen_start_rwnd;

	if (st->frozen_pre_start_wnd <= st->frozen_min_rwnd)
		return st->frozen_min_rwnd;

	if (!st->frozen_pre_us)
		return st->frozen_pre_start_wnd;

	delta_wnd =
		st->frozen_pre_start_wnd -
		st->frozen_min_rwnd;

	planned = div64_u64(
		(u64)delta_wnd *
		min_t(u64, elapsed_us, st->frozen_pre_us),
		st->frozen_pre_us);

	received =
		(u32)(READ_ONCE(tp->rcv_nxt) -
		      st->frozen_pre_start_rcv_nxt);

	reduction = min(planned, received);
	reduction = min_t(u64, reduction, delta_wnd);

	return st->frozen_pre_start_wnd -
	       (u32)reduction;
}

static u32 leo_window_lerp(u32 start, u32 end, u64 elapsed_us, u32 duration_us)
{
	if (end <= start || !duration_us)
		return end;
	return start + (u32)div64_u64((u64)(end - start) *
		min_t(u64, elapsed_us, duration_us), duration_us);
}

static u32 leo_recovery_target(
	const struct tcp_leo_dynamic_state *st,
	u32 normal_win,
	u64 elapsed_us)
{
	u32 start_wnd = st->recovery_start_wnd;
	u32 bdp_wnd = st->recovery_end_wnd;
	u32 first_us = st->frozen_bdp_recovery_us;

	/* Enabled: restore remaining OUTAGE credit to BDP over two RTTs.
	 * Disabled: first_us is zero, so the first update opens to BDP.
	 */
	if (elapsed_us < first_us)
		return min(normal_win, leo_window_lerp(start_wnd, bdp_wnd,
						 elapsed_us, first_us));

	/* A finite, shared return to the live ordinary TCP window follows.
	 * This is not a persistent NORMAL cap, nor a ramp to an EWMA window
	 * that could leave an extra jump when ordinary TCP resumes.
	 * Preserve any larger credit that was already outstanding at release.
	 */
	start_wnd = max(start_wnd, bdp_wnd);
	return leo_window_lerp(min(start_wnd, normal_win), normal_win,
		elapsed_us - first_us, st->frozen_normal_restore_us);
}

// static u32 leo_safe_target(
//     const struct tcp_sock *tp,
// 	const struct tcp_leo_dynamic_state *st,
// 	u32 desired)
// {
// 	u32 received;
// 	u32 max_reduction;
// 	u32 safe_target;

// 	/* Defensive guard for a skipped PRE callback or an empty window. */
// 	if (!st->pre_started ||
// 	    st->frozen_pre_start_wnd <= st->frozen_min_rwnd)
// 		return max(desired, st->frozen_min_rwnd);

// 	received = READ_ONCE(tp->rcv_nxt) -
// 		   st->frozen_pre_start_rcv_nxt;

// 	max_reduction = min_t(u32,
// 			      received,
// 			      st->frozen_pre_start_wnd -
// 			      st->frozen_min_rwnd);

// 	safe_target = st->frozen_pre_start_wnd -
// 		      max_reduction;

// 	return max(desired, safe_target);
// }

void tcp_leo_dynamic_init(struct sock *sk)
{
    struct tcp_sock *tp = tcp_sk(sk);

    memset(&tp->leo_state, 0, offsetof(struct tcp_leo_dynamic_state, zero));
    tp->leo_state.current_phase = TCP_LEO_NORMAL;
}

bool tcp_leo_dynamic_active(const struct sock *sk)
{
	struct net *net = sock_net(sk);

	if (!READ_ONCE(
		net->ipv4.sysctl_tcp_leo_rwnd_enable))
		return false;

	if (!READ_ONCE(
		net->ipv4.sysctl_tcp_leo_dynamic_enable))
		return false;

	return tcp_leo_port_matches(sk);
}

u32 tcp_leo_dynamic_target(struct sock *sk, u32 normal_win)
{
    struct tcp_sock *tp = tcp_sk(sk);
    struct tcp_leo_dynamic_state *st = &tp->leo_state;
    struct net *net = sock_net(sk);
    enum tcp_leo_phase phase;
    enum tcp_leo_phase old_phase;
    u64 elapsed_us;
    u64 now_real_us;
    u64 now_mono_us;
    u32 target;
    u32 progress_pct;
    u32 received;
    u32 required;
    u32 safe_target;
    bool min_reached;

	if (!tcp_leo_dynamic_active(sk))
		return normal_win;

    if (!leo_zero_requested(sk))
        leo_zero_exit_if_needed(sk);

    old_phase = st->current_phase;

    now_real_us = leo_now_real_us();
    now_mono_us = leo_now_mono_us();

    if (!st->initialized){
        leo_update_measurements(sk, normal_win, now_mono_us, TCP_LEO_NORMAL);
    }
    if (leo_zero_requested(sk))
        return leo_zero_target(sk, normal_win, now_real_us, now_mono_us);

    leo_fb_sync(sk);
    leo_fb_observe(sk, now_mono_us);
    leo_maybe_freeze(sk, normal_win, now_real_us);
    phase = leo_phase(sk, now_real_us, &elapsed_us);
    if (old_phase != phase) {
        pr_info_ratelimited(
            "LEO phase %d -> %d, elapsed=%lluus\n",
            old_phase,
            phase,
            (unsigned long long)elapsed_us);
    }
    leo_update_measurements(sk, normal_win, now_mono_us, phase);
	if (old_phase != phase &&
		(phase == TCP_LEO_DRAIN ||
		phase == TCP_LEO_OUTAGE) &&
		READ_ONCE(
			net->ipv4.sysctl_tcp_leo_rwnd_debug)) {

		pr_info(
			"LEO edge_hold: phase=%d "
			"remaining=%u mss_floor=%u "
			"bdp_floor=%u effective_floor=%u\n",
			phase,
			leo_last_advertised_remaining(tp),
			leo_mss_floor_rwnd(sk),
			st->frozen_min_rwnd,
			max(leo_mss_floor_rwnd(sk),
				st->frozen_min_rwnd)
		);
	}
    if (phase == TCP_LEO_PRE_HANDOVER &&
        old_phase != TCP_LEO_PRE_HANDOVER) {
		st->frozen_pre_start_wnd =
			max(
				st->frozen_start_rwnd,
				tcp_receive_window(tp));

		st->frozen_pre_start_wnd =
			max(
				st->frozen_pre_start_wnd,
				st->frozen_min_rwnd);

		st->frozen_pre_start_rcv_nxt =
			READ_ONCE(tp->rcv_nxt);

		st->pre_started = 1;
    }
	if ((phase == TCP_LEO_PRE_HANDOVER ||
		phase == TCP_LEO_OUTAGE ||
		phase == TCP_LEO_DRAIN) &&
		!st->pre_started) {

		st->frozen_pre_start_wnd =
			max(
				st->frozen_start_rwnd,
				tcp_receive_window(tp));

		st->frozen_pre_start_wnd =
			max(
				st->frozen_pre_start_wnd,
				st->frozen_min_rwnd);

		st->frozen_pre_start_rcv_nxt =
			READ_ONCE(tp->rcv_nxt);

		st->pre_started = 1;
	}
    if (st->pre_started &&
        old_phase == TCP_LEO_PRE_HANDOVER &&
        phase != TCP_LEO_PRE_HANDOVER) {

        if (st->frozen_pre_start_wnd >
            st->frozen_min_rwnd) {

            required =
                st->frozen_pre_start_wnd -
                st->frozen_min_rwnd;

            received =
                (u32)(READ_ONCE(tp->rcv_nxt) -
                    st->frozen_pre_start_rcv_nxt);

            safe_target =
                st->frozen_pre_start_wnd -
                min_t(u32, received, required);

            min_reached =
                received >= required;

        } else {
            required = 0;
            received = 0;
            safe_target = st->frozen_min_rwnd;
            min_reached = true;
        }
        if (required)
            progress_pct =
                min_t(u32, 100,
                    div_u64((u64)received * 100, required));
        else
            progress_pct = 100;

        pr_info(
            "LEO pre_end: received=%u required=%u progress=%u%% "
            "safe_target=%u min=%u min_reached=%u "
            "old_phase=%d new_phase=%d\n",
            received,
            required,
            progress_pct,
            safe_target,
            st->frozen_min_rwnd,
            min_reached ? 1 : 0,
            old_phase,
            phase);
    }

    leo_fb_on_phase(sk, old_phase, phase, now_real_us, now_mono_us, normal_win);
    st->current_phase = phase;

	switch (phase) {
	case TCP_LEO_PRE_HANDOVER:
		target = leo_pre_target(
			tp, st, elapsed_us);
		break;
	case TCP_LEO_DRAIN:
	case TCP_LEO_OUTAGE:
		target = leo_edge_hold_target(sk);
		break;
	case TCP_LEO_RECOVERY:
		target = leo_recovery_target(
			st, normal_win, elapsed_us);
		break;
	case TCP_LEO_NORMAL:
	default:
		target = normal_win;
		break;
	}

    /* Never advertise more than ordinary TCP currently allows. */
    return min(target, normal_win);
}
#include "tcp_redhat_zero_impl.h"
