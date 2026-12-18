#ifndef _NET_TCP_REDHAT_H
#define _NET_TCP_REDHAT_H

#include <linux/types.h>
#include <net/tcp_redhat_feedback.h>
#include <net/tcp_redhat_zero.h>

struct sock;

enum tcp_leo_phase {
	TCP_LEO_NORMAL = 0,
	TCP_LEO_PRE_HANDOVER,
	TCP_LEO_DRAIN,
	TCP_LEO_OUTAGE,
	TCP_LEO_RECOVERY,
};

/*
 * Per-socket state. This structure is embedded in struct tcp_sock.
 * All time values use microseconds unless the field name ends with _ms.
 */
struct tcp_leo_dynamic_state {
	/* Measurement state */
	u64 last_sample_us;
	u64 last_bytes_received;
	u64 recv_rate_Bps_ewma;
	u32 rtt_us;
	u32 rtt_baseline_us;
	u32 normal_rwnd_ewma;


	/* Parameters frozen for one predicted handover */
	u64 frozen_period_id;
	u32 frozen_rtt_us;
	u32 frozen_bdp_rtt_us;
	u32 frozen_rtt_half_us;
	u64 frozen_recv_rate_Bps;
	u32 frozen_start_rwnd;
	u32 frozen_min_rwnd;
	u32 frozen_pre_us;
	u32 frozen_outage_us;
	u32 frozen_drain_us;
	/* Initial BDP ramp (enable-dependent), then shared NORMAL restoration. */
	u32 frozen_bdp_recovery_us;
	u32 frozen_normal_restore_us;
	u32 frozen_recovery_us;
	u32 frozen_resume_timeout_us;
	u32 frozen_prediction_guard_us;


	u32 frozen_pre_start_wnd;
	u32 frozen_pre_start_rcv_nxt;
	u8 pre_started;
	/* OUTAGE-release latch, also used when recovery is disabled. */
	u8 recovery_started;
	u8 post_handover_data_seen;
	u64 recovery_start_real_us;
	u64 recovery_start_mono_us;
	u32 recovery_start_wnd;
	u32 recovery_end_wnd;
	u32 pre_handover_rcv_nxt;
	u64 quickack_armed_period_id;

	/* Debug/current state */
	u8 initialized;
	u8 frozen;
	u8 current_phase;

	struct tcp_leo_feedback_state feedback;
	/* Timer tail: preserved by controller measurement resets. */
	struct tcp_leo_zero_state zero;
};

/* Accepted payload, before queue insertion; end_seq excludes FIN. */
void tcp_leo_dynamic_note_rx_data(struct sock *sk, u32 seq, u32 end_seq);

void tcp_leo_dynamic_init(struct sock *sk);
bool tcp_leo_dynamic_active(const struct sock *sk);

/*
 * Called before selecting the advertised receive window.
 * normal_win is the window that ordinary TCP would advertise.
 */
u32 tcp_leo_dynamic_target(struct sock *sk, u32 normal_win);

#endif /* _TCP_LEO_DYNAMIC_H */