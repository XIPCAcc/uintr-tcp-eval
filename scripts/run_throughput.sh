#!/usr/bin/env bash
# Reproduce results/tput_p{64,1024,4096} and results/summary_tput.csv.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BINDIR="${BINDIR:-$ROOT/build}"
RESULTS_ROOT="${RESULTS_ROOT:-$ROOT/results}"
TIMEOUT_MS="${TIMEOUT_MS:-5000}"
TIMEOUT_SEC="${TIMEOUT_SEC:-120}"
TX_CPU="${TX_CPU:-0}"
RX_CPU="${RX_CPU:-1}"
NOISE="${NOISE:-0}"
NOISE_CPU="${NOISE_CPU:-}"
MODE_SPECS="${MODE_SPECS:-epoll:block sigio:spin sigio:block uintr:spin uintr:block uring:spin uring:block}"

mkdir -p "$RESULTS_ROOT"
failed=0

run_suite()
{
	local payload="$1"
	local reps="$2"
	local total_bytes="$3"
	local outdir="$4"
	mkdir -p "$outdir"
	printf 'rep,mode,state,payload,bytes,elapsed_ms,tx_mib_s,rx_mib_s,rx_msg_s,tx_msg_s,notify_count,wait_calls,recv_calls,user_us,sys_us,status\n' > "$outdir/summary.csv"
	: > "$outdir/status.txt"

	for rep in $(seq 1 "$reps"); do
		for spec in $MODE_SPECS; do
			local mode="${spec%%:*}"
			local state="${spec##*:}"
			local name="tput_${mode}_${state}_p${payload}_r${rep}"
			local log="$outdir/$name.log"
			local -a args=(
				--state "$state"
				--payload "$payload"
				--bytes "$total_bytes"
				--timeout-ms "$TIMEOUT_MS"
				--noise "$NOISE"
			)
			[ -n "$TX_CPU" ] && args+=(--tx-cpu "$TX_CPU")
			[ -n "$RX_CPU" ] && args+=(--rx-cpu "$RX_CPU")
			[ -n "$NOISE_CPU" ] && args+=(--noise-cpu "$NOISE_CPU")

			set +e
			timeout "$TIMEOUT_SEC" "$BINDIR/bench_tput_${mode}" "${args[@]}" > "$log" 2>&1
			local rc=$?
			set -e
			local status="FAIL"
			[ "$rc" -eq 0 ] && status="OK"
			[ "$rc" -eq 77 ] && status="SKIP"
			printf '%s %s\n' "$status" "$name" >> "$outdir/status.txt"
			python3 "$ROOT/scripts/summarize_tput.py" \
				"$log" "$rep" "$mode" "$state" "$payload" "$total_bytes" "$status" \
				>> "$outdir/summary.csv"
			if [ "$rc" -ne 0 ]; then
				failed=1
				echo "$status $name" >&2
			fi
		done
	done

	echo "results directory: $outdir"
	python3 "$ROOT/scripts/summarize_tput.py" --summary "$outdir/summary.csv"
}

if [ -n "${PAYLOAD:-}" ]; then
	default_bytes=67108864
	[ "$PAYLOAD" = "64" ] && default_bytes=33554432
	default_reps=3
	[ "$PAYLOAD" = "64" ] && default_reps=5
	run_suite "$PAYLOAD" "${REPS:-$default_reps}" "${BYTES:-$default_bytes}" \
		"${OUTDIR:-$RESULTS_ROOT/tput_p${PAYLOAD}}"
else
	run_suite 64 5 33554432 "$RESULTS_ROOT/tput_p64"
	run_suite 1024 3 67108864 "$RESULTS_ROOT/tput_p1024"
	run_suite 4096 3 67108864 "$RESULTS_ROOT/tput_p4096"
fi

python3 "$ROOT/scripts/aggregate_tput.py" --results-root "$RESULTS_ROOT"
exit "$failed"
