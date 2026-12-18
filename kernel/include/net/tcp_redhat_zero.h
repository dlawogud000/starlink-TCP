/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _NET_TCP_REDHAT_ZERO_H
#define _NET_TCP_REDHAT_ZERO_H
#include <linux/types.h>
#include <linux/timer.h>

struct sock;

/* Event-local only. Never learn a policy from a previous handover. */
struct leo_zero_trial {
	u64 entry_us, probe_us, last_us, penalty_us, progress_us;
	u64 sample_us, rate_Bps;
	u32 sample_seq;
	u32 flags, rtt, mss, entry_seq, probe_seq, probe_bytes;
	u32 last_seq, costs, near_seq;
	bool probing, confirmed, near_active, fast;
};

/* Must be the LAST member of tcp_leo_dynamic_state.  Controller measurement
 * resets preserve this timer, which is initialized along with TCP's timers.
 */
struct tcp_leo_zero_state {
	struct timer_list timer;
	struct sock *sk;
	struct leo_zero_trial trial;
	u64 h_real_us, h_mono_us, pre_mono_us, outage_mono_us;
	u64 reopen_mono_us, recovery_start_us, finish_us, retry_end_us;
	u64 first_zero_us, first_open_us;
	u32 period_ms, offset_ms, reopen_ms;
	u32 bdp_wnd, bootstrap_wnd, start_wnd, first_us, second_us;
	u32 start_credit, h_credit, outage_credit;
	u32 ready, stopped, planned, started, released, finished;
	u32 zero_seen, h_logged, outage_logged, resume_seen;
	u32 last_wire, pre_fail, recovery_enable, normal_limit, wire_open_logged;
};

void tcp_leo_zero_timer_init(struct sock *sk);
void tcp_leo_zero_timer_stop(struct sock *sk);
void tcp_leo_zero_window(struct sock *sk, u32 window);
#endif
