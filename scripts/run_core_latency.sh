#!/usr/bin/env bash
# Reproduce results/core_latency_cpu* and results/summary_core_latency.csv.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BINDIR="${BINDIR:-$ROOT/build}"
RESULTS_ROOT="${RESULTS_ROOT:-$ROOT/results}"
REPS="${REPS:-3}"
ROUNDS="${ROUNDS:-2000}"
PAYLOAD="${PAYLOAD:-64}"
TIMEOUT_MS="${TIMEOUT_MS:-5000}"
CPU_PAIRS="${CPU_PAIRS:-0:1 6:7}"
TIMEOUT_SEC="${TIMEOUT_SEC:-120}"
MODE_SPECS="${MODE_SPECS:-epoll:block sigio:spin sigio:block uintr:spin uintr:block uring:spin uring:block}"

for mode in epoll sigio uintr uring; do
	if [ ! -x "$BINDIR/bench_$mode" ]; then
		echo "benchmark binary not found: $BINDIR/bench_$mode (run 'make' first)" >&2
		exit 1
	fi
done

mkdir -p "$RESULTS_ROOT"
failed=0

for pair in $CPU_PAIRS; do
	tx_cpu="${pair%%:*}"
	rx_cpu="${pair##*:}"
	outdir="$RESULTS_ROOT/core_latency_cpu${tx_cpu}_${rx_cpu}"
	mkdir -p "$outdir"
	status_file="$outdir/status.txt"
	: > "$status_file"

	for rep in $(seq 1 "$REPS"); do
		repdir="$outdir/rep$rep"
		mkdir -p "$repdir"
		for spec in $MODE_SPECS; do
			mode="${spec%%:*}"
			state="${spec##*:}"
			name="core_${mode}_${state}"
			csv="$repdir/$name.csv"
			log="$repdir/$name.log"

			set +e
			timeout "$TIMEOUT_SEC" "$BINDIR/bench_$mode" \
				--state "$state" --rounds "$ROUNDS" --payload "$PAYLOAD" \
				--timeout-ms "$TIMEOUT_MS" \
				--tx-cpu "$tx_cpu" --rx-cpu "$rx_cpu" \
				--out "$csv" > "$log" 2>&1
			rc=$?
			set -e
			status="FAIL"
			[ "$rc" -eq 0 ] && status="OK"
			[ "$rc" -eq 77 ] && status="SKIP"
			printf '%s rep%s %s\n' "$status" "$rep" "$name" >> "$status_file"
			if [ "$rc" -ne 0 ]; then
				failed=1
				echo "$status rep$rep $name" >&2
			fi
		done
	done
done

python3 "$ROOT/scripts/summarize_core_latency.py" --results-root "$RESULTS_ROOT"
exit "$failed"
