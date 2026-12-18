#!/usr/bin/env bash
set -euo pipefail

# ============================================================
# Automated NORMAL vs Auto-RedHAT experiment runner
#
# This version is matched to run_experiment.sh, which creates:
#
#   EXP_ID="${TS}_${PROTOCOL}_${CC}_${DIRECTION}_${FLOWS}flow_${RUN_ID}"
#   OUT_DIR="${BASE_DIR}/${LOG_ROOT}/${EXP_ID}"
#
# The RedHAT monitor must start BEFORE run_experiment.sh so that we can wait for
# ACTIVE_SLEEP.  Therefore monitor files are first written to a staging directory.
# Once run_experiment.sh creates its timestamped OUT_DIR, the automation records
# that directory.  After the monitor is stopped, its completed CSV/stdout files
# are moved into the SAME experiment result directory.
#
# Final result directory example:
#
#   <LOG_ROOT>/<timestamp>_tcp_cubic_downlink_2flow_<run_id>/
#       ...
#       redhat_monitor.csv
#       redhat_monitor.out
#       automation_preflight.txt
#       automation_health.log
#
# ============================================================

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BASE_DIR="${BASE_DIR:-$(cd "$SCRIPT_DIR/.." && pwd)}"
PLAN_FILE="${PLAN_FILE:-}"
DRY_RUN=0
usage() {
  cat <<'HELP'
Usage: bash bin/run_auto_exp.sh [--plan FILE] [--dry-run]

CCA is fixed for this invocation; configure the remote sender manually first.
CC is passed to run_experiment.sh; it does not verify the remote sender's CCA.

Plan format (pipe separated, one profile per line):
  name|repetitions|modes|sysctl assignments
  current|5|normal redhat|
  # Add profiles with real keys supported by your kernel, e.g.:
  # profile_b|10|redhat|net.ipv4.tcp_leo_YOUR_KEY=VALUE

Modes: normal, redhat, or "normal redhat". A repetition runs each listed mode
once, optionally in randomized order. Blank lines and # comment lines are ignored.
Default round: baseline (normal), setting_g (C), setting_h (Zero F).
Module parameters: feedback_mode=0..2, zero_rwnd_enable=Y|N, zero_reopen_ms=0..3000.
Deploy the updated monitor and boot the half-RTT Zero kernel before running.
Environment: BASE_DIR, CC, PAIR_RUNS, BETWEEN_RUN_SLEEP, BETWEEN_PROFILE_SLEEP,
RANDOMIZE_PAIR_ORDER, MAX_ATTEMPT and the original monitor settings.
--dry-run validates and prints the plan; it does not use sudo or change settings.
HELP
}
while (($#)); do
  case "$1" in
    --plan) [[ $# -ge 2 ]] || { echo "--plan requires FILE" >&2; exit 2; }; PLAN_FILE="$2"; shift 2 ;;
    --dry-run) DRY_RUN=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *) echo "Unknown argument: $1" >&2; usage >&2; exit 2 ;;
  esac
done
# Keep explicit environment overrides even when experiment.conf sets defaults.
USER_CC="${CC-}"
[[ -f "$BASE_DIR/config/experiment.conf" ]] || { echo "Missing experiment.conf" >&2; exit 2; }
source "$BASE_DIR/config/experiment.conf"
[[ -z "$USER_CC" ]] || CC="$USER_CC"

# ------------------------------------------------------------
# Experiment settings
# ------------------------------------------------------------
CC="${CC:-bbr}"
DIRECTION="${DIRECTION:-downlink}"
FLOWS="${FLOWS:-2}"
TRANSPORT="${TRANSPORT:-tcp}"

PAIR_RUNS="${PAIR_RUNS:-3}"
BETWEEN_RUN_SLEEP="${BETWEEN_RUN_SLEEP:-30}"
BETWEEN_PROFILE_SLEEP="${BETWEEN_PROFILE_SLEEP:-30}"
# Override this multiline variable or use --plan. No guessed kernel keys are used.
# To sweep parameters, replace this default with multiple lines or pass --plan.
# Format: profile_name|repetitions|modes|space-separated key=value assignments
# Example structure (replace YOUR_KEY with an existing integer sysctl first):
# PROFILE_PLAN='baseline|10|normal|
# setting_a|10|redhat|net.ipv4.tcp_leo_YOUR_KEY=100
# setting_b|10|redhat|net.ipv4.tcp_leo_YOUR_KEY=150'
# PROFILE_PLAN='baseline|'$PAIR_RUNS'|normal|
# setting_a|'$PAIR_RUNS'|redhat|net.ipv4.tcp_leo_dynamic_recovery_enable=0 net.ipv4.tcp_leo_dynamic_bdp_factor=25
# setting_b|'$PAIR_RUNS'|redhat|net.ipv4.tcp_leo_dynamic_recovery_enable=0 net.ipv4.tcp_leo_dynamic_bdp_factor=50
# setting_c|'$PAIR_RUNS'|redhat|net.ipv4.tcp_leo_dynamic_recovery_enable=1 net.ipv4.tcp_leo_dynamic_bdp_factor=25
# setting_d|'$PAIR_RUNS'|redhat|net.ipv4.tcp_leo_dynamic_recovery_enable=1 net.ipv4.tcp_leo_dynamic_bdp_factor=50'
# G uses the ordinary C path. H uses the Zero path, which bypasses BDP factor.
PROFILE_PLAN='baseline|'$PAIR_RUNS'|normal|feedback_mode=0 zero_rwnd_enable=N
setting_g|'$PAIR_RUNS'|redhat|feedback_mode=0 zero_rwnd_enable=N net.ipv4.tcp_leo_dynamic_recovery_enable=1 net.ipv4.tcp_leo_dynamic_bdp_factor=25
setting_h|'$PAIR_RUNS'|redhat|feedback_mode=0 zero_rwnd_enable=Y zero_reopen_ms=100 net.ipv4.tcp_leo_dynamic_recovery_enable=1'

if [[ -n "$PLAN_FILE" ]]; then
  [[ -r "$PLAN_FILE" ]] || { echo "Cannot read plan: $PLAN_FILE" >&2; exit 2; }
  PROFILE_PLAN="$(cat "$PLAN_FILE")"
fi
SESSION_ID="$(date +%Y%m%d_%H%M%S)_$$_${RANDOM}"
PROFILE_NAME="current"
PROFILE_ASSIGNMENTS=""
PROFILE_MODES="normal redhat"
SESSION_DIR=""
RESTORE_READY=0
SUDO_KEEPALIVE_PID=""
declare -a PLAN_NAMES=() PLAN_RUNS=() PLAN_MODES=() PLAN_SETTINGS=()
declare -A ORIGINAL_SETTINGS=() ALL_PROFILE_KEYS=() PARAM_PATH=()

GATEWAY_IP="${GATEWAY_IP:-192.168.1.1}"
MAX_ATTEMPT="${MAX_ATTEMPT:-5}"

MONITOR_SCRIPT="${MONITOR_SCRIPT:-$BASE_DIR/bin/redhat_monitor/redhat_auto_monitor.py}"
MONITOR_WAIT_TIMEOUT="${MONITOR_WAIT_TIMEOUT:-300}"
MONITOR_READY_PATTERN="${MONITOR_READY_PATTERN:-ACTIVE_SLEEP}"

# run_experiment.sh should create OUT_DIR almost immediately.
RESULT_DIR_WAIT_TIMEOUT="${RESULT_DIR_WAIT_TIMEOUT:-20}"

# 1: random NORMAL/REDHAT order in each pair.
# 0: fixed NORMAL -> REDHAT.
RANDOMIZE_PAIR_ORDER="${RANDOMIZE_PAIR_ORDER:-1}"

# Monitor arguments common to both NORMAL and REDHAT.
MONITOR_EXTRA_ARGS=(
  --interface "$STARLINK_IFACE"
  --auto-prediction-guard
)

# Staging is needed because the timestamped experiment directory does not exist
# until run_experiment.sh starts.
MONITOR_STAGE_ROOT="${MONITOR_STAGE_ROOT:-$BASE_DIR/tmp/redhat_monitor_stage}"


# ------------------------------------------------------------
# Runtime state
# ------------------------------------------------------------
CURRENT_PGID=""
WATCHER_PID=""
MONITOR_PGID=""

MONITOR_CSV=""
MONITOR_STDOUT=""
CURRENT_RESULT_DIR=""

# ------------------------------------------------------------
# Utilities
# ------------------------------------------------------------
timestamp() {
  date --iso-8601=seconds
}

log() {
  echo "[$(timestamp)] $*"
}

require_file() {
  if [[ ! -f "$1" ]]; then
    echo "[ERROR] required file not found: $1" >&2
    exit 2
  fi
}

require_file "$BASE_DIR/config/experiment.conf"
require_file "$BASE_DIR/bin/run_experiment.sh"
require_file "$MONITOR_SCRIPT"

# Parse all profiles before any network activity or sysctl write.
trim() { local v="$1"; v="${v#"${v%%[![:space:]]*}"}"; v="${v%"${v##*[![:space:]]}"}"; printf '%s' "$v"; }
parse_plan() {
  local line name count modes settings extra assignment key value mode seen line_no=0
  declare -A names=()
  while IFS= read -r line || [[ -n "$line" ]]; do
    line_no=$((line_no + 1)); line="$(trim "${line%$'\r'}")"
    [[ -z "$line" || "$line" == \#* ]] && continue
    [[ "${line//[^|]/}" == '|||' ]] || { log "[ERROR] plan line $line_no needs 4 fields"; return 1; }
    IFS='|' read -r name count modes settings <<< "$line"
    name="$(trim "$name")"; count="$(trim "$count")"
    modes="$(trim "$modes")"; settings="$(trim "$settings")"
    [[ "$name" =~ ^[a-zA-Z0-9][a-zA-Z0-9_-]*$ && -z "${names[$name]+x}" ]] || { log "[ERROR] invalid/duplicate profile: $name"; return 1; }
    [[ "$count" =~ ^[1-9][0-9]*$ ]] || { log "[ERROR] repetitions must be a positive integer"; return 1; }
    names[$name]=1; seen=" "
    local -a mode_list=() assignments=()
    read -r -a mode_list <<< "$modes"
    ((${#mode_list[@]})) || { log "[ERROR] empty modes"; return 1; }
    for mode in "${mode_list[@]}"; do
      [[ "$mode" == normal || "$mode" == redhat ]] || { log "[ERROR] invalid mode: $mode"; return 1; }
      [[ "$seen" != *" $mode "* ]] || { log "[ERROR] duplicate mode: $mode"; return 1; }
      seen+="$mode "
    done
    local -A profile_keys=()
    read -r -a assignments <<< "$settings"
    for assignment in "${assignments[@]}"; do
      if [[ ! "$assignment" =~ ^net\.ipv4\.tcp_leo_[a-zA-Z0-9_]+=-?[0-9]+$ &&
            ! "$assignment" =~ ^feedback_mode=[012]$ &&
            ! "$assignment" =~ ^zero_rwnd_enable=[YN]$ &&
            ! "$assignment" =~ ^zero_reopen_ms=(0|[1-9][0-9]{0,2}|[12][0-9]{3}|3000)$ ]]; then
        log "[ERROR] unsupported assignment: $assignment"; return 1
      fi
      key="${assignment%%=*}"; value="${assignment#*=}"
      case "$key" in
        net.ipv4.tcp_leo_rwnd_enable|net.ipv4.tcp_leo_dynamic_enable|net.ipv4.tcp_leo_rwnd_period_ms|net.ipv4.tcp_leo_rwnd_offset_ms)
          log "[ERROR] $key is managed by the runner/detector"; return 1 ;;
      esac
      [[ -z "${profile_keys[$key]+x}" ]] || { log "[ERROR] duplicate key: $key"; return 1; }
      profile_keys[$key]=1; ALL_PROFILE_KEYS[$key]=1
    done
    PLAN_NAMES+=("$name"); PLAN_RUNS+=("$count"); PLAN_MODES+=("$modes"); PLAN_SETTINGS+=("$settings")
  done <<< "$PROFILE_PLAN"
  ((${#PLAN_NAMES[@]})) || { log "[ERROR] empty plan"; return 1; }
}
print_plan() {
  local i total=0 n
  log "[PLAN] CCA=$CC (set/verify sender manually); session=$SESSION_ID"
  for i in "${!PLAN_NAMES[@]}"; do
    local -a modes=(); read -r -a modes <<< "${PLAN_MODES[$i]}"
    n=$((${PLAN_RUNS[$i]} * ${#modes[@]})); total=$((total+n))
    log "[PLAN] ${PLAN_NAMES[$i]}: repetitions=${PLAN_RUNS[$i]}, modes=${PLAN_MODES[$i]}, runs=$n, settings=${PLAN_SETTINGS[$i]:-(unchanged)}"
  done
  log "[PLAN] total=$total successful runs requested; failed attempts may add traffic"
}
parse_plan
print_plan
[[ "$MAX_ATTEMPT" =~ ^[1-9][0-9]*$ ]] || { log "[ERROR] invalid MAX_ATTEMPT"; exit 2; }
[[ "$RANDOMIZE_PAIR_ORDER" == 0 || "$RANDOMIZE_PAIR_ORDER" == 1 ]] || { log "[ERROR] invalid RANDOMIZE_PAIR_ORDER"; exit 2; }
for delay in "$BETWEEN_RUN_SLEEP" "$BETWEEN_PROFILE_SLEEP"; do
  [[ "$delay" =~ ^[0-9]+([.][0-9]+)?$ ]] || { log "[ERROR] invalid sleep duration"; exit 2; }
done
if ((DRY_RUN)); then exit 0; fi
mkdir -p "$MONITOR_STAGE_ROOT" "$BASE_DIR/tmp"
SESSION_DIR="$BASE_DIR/tmp/redhat_sessions/$SESSION_ID"
mkdir -p "$SESSION_DIR"
printf '%s\n' "$PROFILE_PLAN" > "$SESSION_DIR/plan.txt"
printf 'timestamp\tprofile\trepetition\tmode\tattempt\tstatus\tresult_dir\n' > "$SESSION_DIR/runs.tsv"

# ------------------------------------------------------------
# Process handling
# ------------------------------------------------------------
stop_current_experiment() {
  if [[ -n "${CURRENT_PGID:-}" ]]; then
    log "[STOP] experiment process group=$CURRENT_PGID"
    kill -INT -- "-$CURRENT_PGID" 2>/dev/null || true
    sleep 2
    kill -TERM -- "-$CURRENT_PGID" 2>/dev/null || true
    sleep 2
    kill -KILL -- "-$CURRENT_PGID" 2>/dev/null || true
    CURRENT_PGID=""
  fi
}

stop_monitor() {
  if [[ -n "${MONITOR_PGID:-}" ]]; then
    log "[STOP] monitor process group=$MONITOR_PGID"

    # Ask monitor to exit cleanly so it can generate the ping graph.
    sudo -n kill -INT -- "-$MONITOR_PGID" 2>/dev/null || true

    local waited=0

    while sudo -n kill -0 "$MONITOR_PGID" 2>/dev/null; do
      if (( waited >= 50 )); then
        break
      fi

      sleep 0.1
      waited=$((waited + 1))
    done

    if sudo -n kill -0 "$MONITOR_PGID" 2>/dev/null; then
      log "[WARN] monitor did not exit after SIGINT; sending SIGTERM"
      sudo -n kill -TERM -- "-$MONITOR_PGID" 2>/dev/null || true
      sleep 1
    fi

    if sudo -n kill -0 "$MONITOR_PGID" 2>/dev/null; then
      log "[WARN] monitor still alive; sending SIGKILL"
      sudo -n kill -KILL -- "-$MONITOR_PGID" 2>/dev/null || true
    fi

    wait "$MONITOR_PGID" 2>/dev/null || true
    MONITOR_PGID=""
  fi
}

stop_watcher() {
  if [[ -n "${WATCHER_PID:-}" ]]; then
    kill "$WATCHER_PID" 2>/dev/null || true
    wait "$WATCHER_PID" 2>/dev/null || true
    WATCHER_PID=""
  fi
}

# Move monitor files only after the monitor has stopped.  This is robust even if
# LOG_ROOT and tmp happen to be on different filesystems.
move_monitor_artifacts_into_result() {
  local result_dir="${1:-}"
  local monitor_stage_dir=""
  [[ -z "${MONITOR_CSV:-}" ]] || monitor_stage_dir="$(dirname "$MONITOR_CSV")"

  if [[ -z "$result_dir" || ! -d "$result_dir" ]]; then
    return 0
  fi

  if [[ -n "${MONITOR_CSV:-}" && -f "$MONITOR_CSV" ]]; then
    mv -f "$MONITOR_CSV" "$result_dir/redhat_monitor.csv"
    MONITOR_CSV="$result_dir/redhat_monitor.csv"
  fi

  if [[ -n "${MONITOR_STDOUT:-}" && -f "$MONITOR_STDOUT" ]]; then
    mv -f "$MONITOR_STDOUT" "$result_dir/redhat_monitor.out"
    MONITOR_STDOUT="$result_dir/redhat_monitor.out"
  fi

  log "[ARTIFACT] monitor files -> $result_dir"

  if [[ -n "$monitor_stage_dir" && "$monitor_stage_dir" != "$result_dir" ]]; then
    if [[ -f "$monitor_stage_dir/ping_1.1.1.1_interval.csv" ]]; then
      mv -f \
        "$monitor_stage_dir/ping_1.1.1.1_interval.csv" \
        "$result_dir/ping_1.1.1.1_interval.csv"
    fi

    if [[ -f "$monitor_stage_dir/ping_1.1.1.1_interval.png" ]]; then
      mv -f \
        "$monitor_stage_dir/ping_1.1.1.1_interval.png" \
        "$result_dir/ping_1.1.1.1_interval.png"
    fi
  fi
}

cleanup_after_run() {
  local result_dir="${1:-$CURRENT_RESULT_DIR}"

  stop_watcher
  stop_current_experiment
  stop_monitor
  move_monitor_artifacts_into_result "$result_dir"

  log "[CLEANUP] reload USB + stop experiment monitors"
  bash "$BASE_DIR/bin/reload_usb.sh" || true
  sleep 5
  bash "$BASE_DIR/bin/stop_monitors.sh" || true
  sleep 10

  CURRENT_RESULT_DIR=""


}

cleanup_without_reload() {
  local result_dir="${1:-$CURRENT_RESULT_DIR}"

  stop_watcher
  stop_current_experiment
  stop_monitor
  move_monitor_artifacts_into_result "$result_dir"

  log "[CLEANUP] stop experiment monitors"
  bash "$BASE_DIR/bin/stop_monitors.sh" || true
  sleep 10

  CURRENT_RESULT_DIR=""
 

}

on_exit() {
  stop_watcher
  stop_current_experiment
  stop_monitor
  move_monitor_artifacts_into_result "${CURRENT_RESULT_DIR:-}"
  if ((RESTORE_READY)); then
    prepare_normal_kernel || true
    local key
    for key in "${!ORIGINAL_SETTINGS[@]}"; do
      write_setting "$key" "${ORIGINAL_SETTINGS[$key]}" || log "[WARN] restore failed: $key"
    done
  fi
  if [[ -n "${SUDO_KEEPALIVE_PID:-}" ]]; then
    kill "$SUDO_KEEPALIVE_PID" 2>/dev/null || true
    wait "$SUDO_KEEPALIVE_PID" 2>/dev/null || true
  fi
}

on_int() {
  echo
  log "[INT] Ctrl+C detected"
  exit 130
}

trap on_exit EXIT
trap on_int INT TERM

# ------------------------------------------------------------
# Network/USB health
# ------------------------------------------------------------
health_check_once() {
  ip link show "$STARLINK_IFACE" | grep -q "LOWER_UP" || return 1

  ip addr show "$STARLINK_IFACE" | grep -q "$LOCAL_IP" || return 1

  ip route get "$SERVER_IP" from "$LOCAL_IP" 2>/dev/null \
    | grep -q "dev $STARLINK_IFACE" || return 1

  ping -I "$STARLINK_IFACE" -c 1 -W 1 "$GATEWAY_IP" >/dev/null 2>&1 || return 1

  if ip neigh show "$GATEWAY_IP" dev "$STARLINK_IFACE" \
      | grep -Eq "FAILED|INCOMPLETE"; then
    return 1
  fi

  return 0
}

abort_current_transport_from_watcher() {
  if [[ -n "${CURRENT_PGID:-}" ]]; then
    kill -INT -- "-$CURRENT_PGID" 2>/dev/null || true
    sleep 2
    kill -TERM -- "-$CURRENT_PGID" 2>/dev/null || true
  fi
}

start_health_watcher() {
  local flag_file="$1"
  local log_file="$2"
  local dmesg_start_count

  dmesg_start_count="$(sudo dmesg | grep -c "r8152 .*Tx status -71" || true)"

  (
    while true; do
      sleep 5

      if ! health_check_once; then
        echo "$(timestamp) health_check_failed" >> "$log_file"
        echo "health_check_failed" > "$flag_file"
        abort_current_transport_from_watcher
        exit 0
      fi

      if [[ -n "${MONITOR_PGID:-}" ]] \
          && ! sudo -n kill -0 "$MONITOR_PGID" 2>/dev/null; then
        echo "$(timestamp) monitor_died" >> "$log_file"
        echo "monitor_died" > "$flag_file"
        abort_current_transport_from_watcher
        exit 0
      fi

      local dmesg_now_count
      dmesg_now_count="$(sudo dmesg | grep -c "r8152 .*Tx status -71" || true)"

      if [[ "$dmesg_now_count" -gt "$dmesg_start_count" ]]; then
        echo "$(timestamp) r8152_tx_status_71_detected count=$dmesg_now_count start=$dmesg_start_count" \
          >> "$log_file"
        echo "r8152_tx_status_71" > "$flag_file"
        abort_current_transport_from_watcher
        exit 0
      fi
    done
  ) &

  WATCHER_PID=$!
}

# ------------------------------------------------------------
# Monitor
# ------------------------------------------------------------
start_redhat_monitor() {
  local mode="$1"
  local run_id="$2"
  local attempt="$3"

  local stage_dir
  stage_dir="$(mktemp -d "$MONITOR_STAGE_ROOT/${run_id}_attempt${attempt}_XXXXXX")"

  MONITOR_STDOUT="$stage_dir/redhat_monitor.out"
  MONITOR_CSV="$stage_dir/redhat_monitor.csv"

  local cmd=(
    python3 -u "$MONITOR_SCRIPT"
    "${MONITOR_EXTRA_ARGS[@]}"
    --log "$MONITOR_CSV"
  )

  if [[ "$mode" == "redhat" ]]; then
    cmd+=(--manage-enable)
  fi

  log "[MONITOR] start mode=$mode"
  log "[MONITOR] staging csv=$MONITOR_CSV"

  # setsid outside sudo: $! is the process-group leader used by cleanup.
  local monitor_pidfile="$stage_dir/monitor.pid"
  rm -f "$monitor_pidfile"

  sudo -n setsid bash -c '
      pidfile="$1"
      shift

      echo "$$" > "$pidfile"
      exec "$@"
  ' bash "$monitor_pidfile" "${cmd[@]}" \
      >"$MONITOR_STDOUT" 2>&1 &

  local sudo_launcher_pid=$!

  local waited=0

  while [[ ! -s "$monitor_pidfile" && "$waited" -lt 50 ]]; do
      sleep 0.1
      waited=$((waited + 1))
  done

  if [[ ! -s "$monitor_pidfile" ]]; then
      log "[ERROR] monitor PID file was not created"
      wait "$sudo_launcher_pid" 2>/dev/null || true
      tail -n 100 "$MONITOR_STDOUT" || true
      return 1
  fi

  MONITOR_PGID="$(cat "$monitor_pidfile")"

  sleep 1

  if ! sudo -n kill -0 "$MONITOR_PGID" 2>/dev/null; then
      log "[ERROR] monitor exited immediately"
      tail -n 100 "$MONITOR_STDOUT" || true
      return 1
  fi

  return 0
}

wait_for_monitor_ready() {
  local deadline=$((SECONDS + MONITOR_WAIT_TIMEOUT))

  log "[WAIT] monitor -> $MONITOR_READY_PATTERN"

  while (( SECONDS < deadline )); do
    if [[ -n "${MONITOR_PGID:-}" ]] \
        && ! sudo -n kill -0 "$MONITOR_PGID" 2>/dev/null; then
      log "[ERROR] monitor died before ready"
      tail -n 100 "$MONITOR_STDOUT" || true
      return 1
    fi

    if [[ -f "$MONITOR_CSV" ]] \
        && grep -q "$MONITOR_READY_PATTERN" "$MONITOR_CSV"; then
      log "[READY] monitor reached $MONITOR_READY_PATTERN"
      return 0
    fi

    if [[ -f "$MONITOR_STDOUT" ]] \
        && grep -q "$MONITOR_READY_PATTERN" "$MONITOR_STDOUT"; then
      log "[READY] monitor reached $MONITOR_READY_PATTERN"
      return 0
    fi

    sleep 1
  done

  log "[ERROR] monitor readiness timeout (${MONITOR_WAIT_TIMEOUT}s)"
  tail -n 100 "$MONITOR_STDOUT" || true
  return 1
}

# ------------------------------------------------------------
# Kernel state
# ------------------------------------------------------------
read_sysctl() {
  sysctl -n "$1" 2>/dev/null
}

# Module parameters live in sysfs. Resolve the actual module name once per batch.
resolve_parameters() {
  local key
  local -a paths
  for key in feedback_mode zero_rwnd_enable zero_reopen_ms; do
    [[ -n "${ALL_PROFILE_KEYS[$key]+x}" ]] || continue
    paths=(/sys/module/*/parameters/"$key")
    if (( ${#paths[@]} != 1 )) || [[ ! -f "${paths[0]}" ]]; then
      log "[ERROR] missing or ambiguous module parameter: $key"
      return 1
    fi
    PARAM_PATH[$key]="${paths[0]}"
  done
}

read_setting() {
  if [[ -n "${PARAM_PATH[$1]+x}" ]]; then
    cat "${PARAM_PATH[$1]}"
  else
    read_sysctl "$1"
  fi
}

write_setting() {
  if [[ -n "${PARAM_PATH[$1]+x}" ]]; then
    printf '%s\n' "$2" | sudo -n tee "${PARAM_PATH[$1]}" >/dev/null
  else
    sudo -n sysctl -w "$1=$2" >/dev/null
  fi
}

prepare_normal_kernel() {
  sudo sysctl -w net.ipv4.tcp_leo_rwnd_enable=0 >/dev/null
  sudo sysctl -w net.ipv4.tcp_leo_dynamic_enable=0 >/dev/null
}

validate_kernel_mode() {
  local mode="$1"

  local rwnd_enable dynamic_enable period_ms offset_ms
  rwnd_enable="$(read_sysctl net.ipv4.tcp_leo_rwnd_enable)"
  dynamic_enable="$(read_sysctl net.ipv4.tcp_leo_dynamic_enable)"
  period_ms="$(read_sysctl net.ipv4.tcp_leo_rwnd_period_ms)"
  offset_ms="$(read_sysctl net.ipv4.tcp_leo_rwnd_offset_ms)"

  log "[KERNEL] mode=$mode enable=$rwnd_enable dynamic=$dynamic_enable period_ms=$period_ms offset_ms=$offset_ms"

  case "$mode" in
    redhat)
      [[ "$rwnd_enable" == "1" && "$dynamic_enable" == "1" ]]
      ;;
    normal)
      [[ "$rwnd_enable" == "0" && "$dynamic_enable" == "0" ]]
      ;;
    *)
      return 1
      ;;
  esac
}

# ------------------------------------------------------------
# Locate the exact timestamped OUT_DIR created by run_experiment.sh
# ------------------------------------------------------------
wait_for_result_dir() {
  local run_id="$1"
  local launch_epoch="$2"
  local deadline=$((SECONDS + RESULT_DIR_WAIT_TIMEOUT))
  local log_base="$LOG_ROOT"
  [[ "$log_base" == /* ]] || log_base="$BASE_DIR/$log_base"
  local suffix="${TRANSPORT}_${CC}_${DIRECTION}_${FLOWS}flow_${run_id}"

  while (( SECONDS < deadline )); do
    local matches=()
    local d
    local newest=""
    local newest_mtime=0

    shopt -s nullglob
    matches=("$log_base"/*_"$suffix")
    shopt -u nullglob

    for d in "${matches[@]}"; do
      [[ -d "$d" ]] || continue

      local mt
      mt="$(stat -c %Y "$d" 2>/dev/null || echo 0)"

      # Ignore result directories from previous attempts/runs.
      if (( mt < launch_epoch )); then
        continue
      fi

      if (( mt >= newest_mtime )); then
        newest="$d"
        newest_mtime="$mt"
      fi
    done

    if [[ -n "$newest" ]]; then
      printf '%s\n' "$newest"
      return 0
    fi

    sleep 0.2
  done

  return 1
}


apply_profile() {
  local key assignment actual
  # Unspecified keys start from the same baseline for every profile and retry.
  for key in "${!ORIGINAL_SETTINGS[@]}"; do
    write_setting "$key" "${ORIGINAL_SETTINGS[$key]}" || return 1
  done
  local -a settings=(); read -r -a settings <<< "$PROFILE_ASSIGNMENTS"
  for assignment in "${settings[@]}"; do
    write_setting "${assignment%%=*}" "${assignment#*=}" || return 1
  done
  verify_profile
}
verify_profile() {
  local key actual expected assignment
  local -A desired=()
  for key in "${!ORIGINAL_SETTINGS[@]}"; do desired[$key]="${ORIGINAL_SETTINGS[$key]}"; done
  local -a settings=(); read -r -a settings <<< "$PROFILE_ASSIGNMENTS"
  for assignment in "${settings[@]}"; do desired[${assignment%%=*}]="${assignment#*=}"; done
  for key in "${!desired[@]}"; do
    actual="$(read_setting "$key")" || return 1
    expected="${desired[$key]}"
    [[ "$actual" == "$expected" ]] || { log "[ERROR] $key expected=$expected actual=$actual"; return 1; }
  done
}
record_run() {
  printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\n' "$(timestamp)" "$PROFILE_NAME" "$pair_no" "$mode" "$attempt" "$1" "${CURRENT_RESULT_DIR:-}" >> "$SESSION_DIR/runs.tsv"
  if [[ -n "${CURRENT_RESULT_DIR:-}" ]]; then printf '%s\n' "$1" > "$CURRENT_RESULT_DIR/automation_status.txt"; fi
}

write_preflight() {
  local mode="$1"
  local run_id="$2"
  local result_dir="$3"

  {
    echo "run_id=$run_id"
    echo "session_id=$SESSION_ID"
    echo "profile=$PROFILE_NAME"
    echo "requested_assignments=$PROFILE_ASSIGNMENTS"
    echo "kernel_release=$(uname -r)"
    echo "monitor_script=$MONITOR_SCRIPT"
    echo "monitor_sha256=$(sha256sum "$MONITOR_SCRIPT" | cut -d' ' -f1)"
    echo "cca_label=$CC"
    echo "sender_cca_verified_by_runner=no"
    local key
    for key in "${!ORIGINAL_SETTINGS[@]}"; do echo "$key=$(read_setting "$key")"; done
    echo "mode=$mode"
    echo "timestamp=$(timestamp)"
    echo "rwnd_enable=$(read_sysctl net.ipv4.tcp_leo_rwnd_enable)"
    echo "dynamic_enable=$(read_sysctl net.ipv4.tcp_leo_dynamic_enable)"
    echo "period_ms=$(read_sysctl net.ipv4.tcp_leo_rwnd_period_ms)"
    echo "offset_ms=$(read_sysctl net.ipv4.tcp_leo_rwnd_offset_ms)"
    echo "monitor_staging_csv=$MONITOR_CSV"
    echo "result_dir=$result_dir"
  } > "$result_dir/automation_preflight.txt"
  # Include unmodified controller settings as well, for reproducible analysis.
  sysctl -a 2>/dev/null | grep '^net.ipv4.tcp_leo_' \
    > "$result_dir/automation_kernel_sysctl.txt" || true
}

# ------------------------------------------------------------
# One complete run
# ------------------------------------------------------------
run_one() {
  local mode="$1"       # normal | redhat
  local pair_no="$2"
  local attempt=1

  while (( attempt <= MAX_ATTEMPT )); do
    local run_id="${PROFILE_NAME}_${mode}_${pair_no}_attempt${attempt}"
    local flag_file="$BASE_DIR/tmp/health_fail_${run_id}.flag"

    CURRENT_RESULT_DIR=""
    MONITOR_CSV=""
    MONITOR_STDOUT=""
    rm -f "$flag_file"

    log "============================================================"
    log "[RUN] id=$run_id mode=$mode attempt=$attempt/$MAX_ATTEMPT"
    log "============================================================"

    # Every condition begins from known OFF state.
    prepare_normal_kernel
    if ! apply_profile; then
      log "[ERROR] cannot apply profile; aborting batch"
      record_run profile_apply_failed
      return 1
    fi

    if ! health_check_once; then
      log "[WARN] pre-run health check failed"
      record_run preflight_failed
      cleanup_after_run ""
      attempt=$((attempt + 1))
      continue
    fi

    if ! start_redhat_monitor "$mode" "$run_id" "$attempt"; then
      log "[WARN] monitor startup failed"
      record_run monitor_start_failed
      cleanup_after_run ""
      attempt=$((attempt + 1))
      continue
    fi

    if ! wait_for_monitor_ready; then
      log "[WARN] monitor did not reach stable ACTIVE_SLEEP"
      record_run monitor_timeout
      cleanup_after_run ""
      attempt=$((attempt + 1))
      continue
    fi

    if ! validate_kernel_mode "$mode" || ! verify_profile; then
      log "[WARN] kernel state does not match requested mode=$mode"
      record_run kernel_validation_failed
      cleanup_after_run ""
      attempt=$((attempt + 1))
      continue
    fi

    # run_experiment.sh creates its timestamped OUT_DIR here.
    local launch_epoch
    launch_epoch="$(date +%s)"

    log "[EXPERIMENT] starting run_experiment.sh"

    setsid bash "$BASE_DIR/bin/run_experiment.sh" \
      "$TRANSPORT" "$CC" "$DIRECTION" "$FLOWS" "$run_id" &
    CURRENT_PGID="$!"

    # Find the exact OUT_DIR just created by run_experiment.sh.
    local result_dir
    if ! result_dir="$(wait_for_result_dir "$run_id" "$launch_epoch")"; then
      log "[ERROR] could not locate run_experiment OUT_DIR"
      record_run result_directory_missing
      stop_current_experiment
      cleanup_after_run ""
      attempt=$((attempt + 1))
      continue
    fi

    CURRENT_RESULT_DIR="$result_dir"

    log "[RESULT] $CURRENT_RESULT_DIR"

    # Automation metadata can now go directly into the real experiment folder.
    local health_log="$CURRENT_RESULT_DIR/automation_health.log"
    : > "$health_log"
    write_preflight "$mode" "$run_id" "$CURRENT_RESULT_DIR"

    start_health_watcher "$flag_file" "$health_log"

    local status=0
    wait "$CURRENT_PGID" || status=$?

    stop_watcher
    CURRENT_PGID=""

    if [[ -f "$flag_file" ]]; then
      log "[WARN] run failed by watcher: $(cat "$flag_file")"
      record_run health_failed
      cleanup_after_run "$CURRENT_RESULT_DIR"
      attempt=$((attempt + 1))
      continue
    fi

    if [[ "$status" -eq 0 ]]; then
      log "[OK] $run_id"
      record_run success
      cleanup_without_reload "$CURRENT_RESULT_DIR"
      return 0
    fi

    log "[WARN] run_experiment exited status=$status"
      record_run transport_failed
    cleanup_after_run "$CURRENT_RESULT_DIR"
    attempt=$((attempt + 1))
  done

  log "[ERROR] mode=$mode pair=$pair_no failed after $MAX_ATTEMPT attempts"
  return 1
}

# ------------------------------------------------------------
# Experiment plan
# ------------------------------------------------------------
# sudo lifetime spans the entire batch, including retries and profile changes.
sudo -v
(
  while true; do
    sleep 60
    sudo -n -v || exit
  done
) &
SUDO_KEEPALIVE_PID=$!

# Read every requested key before any mutation: fail early on unsupported kernels.
resolve_parameters
for key in "${!ALL_PROFILE_KEYS[@]}"; do
  if ! value="$(read_setting "$key")"; then
    log "[ERROR] unsupported setting: $key"; exit 2
  fi
  ORIGINAL_SETTINGS[$key]="$value"
done
RESTORE_READY=1
log "[NOTE] Remote sender must already use $CC; this runner does not change/verify it."
log "[SESSION] $SESSION_DIR"
# CCA is passed unchanged to run_experiment.sh. Do not change receiver global CCA.
# 설정별 반복 횟수 중 최대값
max_rounds=0
for repetitions in "${PLAN_RUNS[@]}"; do
  if (( repetitions > max_rounds )); then
    max_rounds="$repetitions"
  fi
done

# 라운드 → 설정 → 모드 순서로 실행
for ((pair=1; pair<=max_rounds; pair++)); do
  log "[ROUND] $pair/$max_rounds"

  for profile_index in "${!PLAN_NAMES[@]}"; do
    repetitions="${PLAN_RUNS[$profile_index]}"

    # 목표 반복 횟수를 채운 설정은 건너뜀
    if (( pair > repetitions )); then
      continue
    fi

    PROFILE_NAME="${PLAN_NAMES[$profile_index]}"
    PROFILE_ASSIGNMENTS="${PLAN_SETTINGS[$profile_index]}"
    PROFILE_MODES="${PLAN_MODES[$profile_index]}"

    read -r -a ORDER <<< "$PROFILE_MODES"

    # 한 설정 내 NORMAL/REDHAT 순서 무작위화
    if [[ "$RANDOMIZE_PAIR_ORDER" == 1 && ${#ORDER[@]} -eq 2 ]] \
        && (( RANDOM % 2 )); then
      ORDER=("${ORDER[1]}" "${ORDER[0]}")
    fi

    log "[PROFILE] $PROFILE_NAME repetition=$pair/$repetitions"

    for mode in "${ORDER[@]}"; do
      run_one "$mode" "$pair"
      sleep "$BETWEEN_RUN_SLEEP"
    done

    sleep "$BETWEEN_PROFILE_SLEEP"
  done
done
log "[DONE] all profiles completed for CCA=$CC; stop here to change sender CCA."
