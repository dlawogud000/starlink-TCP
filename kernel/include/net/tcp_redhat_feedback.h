/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _NET_TCP_REDHAT_FEEDBACK_H
#define _NET_TCP_REDHAT_FEEDBACK_H
#ifndef REDHAT_FB_TEST
#include <linux/types.h>
#endif

#define LEO_FB_VERSION 2
#define LEO_FB_BIN_US 50000ULL
#define LEO_FB_BASELINE_US 500000ULL
#define LEO_FB_BASELINE_MAX_AGE_US 2000000ULL
#define LEO_FB_GAIN_BASE 1000U
#define LEO_FB_BDP_MIN 10U
#define LEO_FB_BDP_MAX 100U
#define LEO_FB_RAMP_MIN 250U
#define LEO_FB_RAMP_MAX 2000U
#define LEO_FB_GAP_WEIGHT 250U

#define LEO_FB_BAD_BASELINE 1U
#define LEO_FB_BAD_PRE_END 2U
#define LEO_FB_BAD_CLOCK 4U
#define LEO_FB_BAD_BUFFER 8U
#define LEO_FB_BAD_TIMEOUT 16U
#define LEO_FB_BAD_SEQUENCE 32U
#define LEO_FB_BAD_OVERLAP 64U
#define LEO_FB_BAD_NO_RELEASE 128U

enum leo_fb_action {
	LEO_FB_COLLECT, LEO_FB_OBSERVE, LEO_FB_SKIP,
	LEO_FB_TRIAL, LEO_FB_ACCEPT, LEO_FB_REJECT,
	LEO_FB_DRIFT, LEO_FB_ABORT, LEO_FB_BOUND
};

struct leo_fb_config {
	u32 mode, block_events, post_ms, step_pct, min_gain_pct;
	u32 recovery_enable, initial_bdp_factor, reserved;
	u64 signature;
};

struct leo_fb_block {
	u64 score, gap, ref_rate;
	u32 count, pre_bad, m1_used;
};

struct leo_fb_event {
	u64 id, h_real_us, h_us, end_us, start_us, last_us;
	u64 bin_start_us, bin_end_us, bin_bytes, ref_rate;
	u64 pre_deficit_us, post_deficit_us, gap_us;
	u64 pre_bytes, post_bytes, post_zero_us;
	u64 pre_boundary_us, pre_late_us, release_post_us;
	u64 finish_late_us;
	u32 last_seq, flags, floor, start_window;
	u32 pre_remaining, last_pre_wire, pre_excess, pre_seen;
	u32 used_value[3], used_pre_us, used_m1_us, used_m2_us;
	u32 active, last_ofo, pre_checked, released, timed_out;
};

/* Embedded in tcp_leo_dynamic_state; no cross-socket mutable policy. */
struct tcp_leo_feedback_state {
	struct leo_fb_config cfg;
	struct leo_fb_event event;
	struct leo_fb_block block, baseline;
	/* value[0]: BDP percent; value[1..2]: recovery permille. */
	u32 value[3], trial_old, trial_coord, trial_active, invalid_trial;
	u32 cursor, direction_mask, initialized, decision_reason;
	u32 frozen_value[3], snapshot_valid;
	u64 normal_start_us, normal_last_good_us, normal_rate;
	u32 normal_start_seq, normal_running;
};

struct sock;
void tcp_leo_feedback_rx(struct sock *sk);
void tcp_leo_feedback_window(struct sock *sk, u32 advertised_win);
#endif
