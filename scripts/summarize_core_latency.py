#!/usr/bin/env python3
"""Summarize per-run core latency CSV files into results/summary_core_latency.csv."""
import argparse
import csv
import os
import statistics


MODE_ORDER = [
    "epoll_block", "sigio_spin", "sigio_block", "uintr_spin", "uintr_block",
    "uring_spin", "uring_block",
]
OUT_FIELDS = [
    "cpu_pair", "rep", "mode", "valid_rounds", "bad_rounds",
    "notify_p50_ns", "notify_p99_ns", "data_p50_ns", "data_p99_ns",
    "notif_mean",
]


def percentile(values, q):
    """Use the same integer-index percentile convention as the saved summary."""
    if not values:
        return 0
    a = sorted(values)
    idx = min(len(a) - 1, int(q * len(a)))
    return a[idx]


def pair_sort_key(name):
    parts = name.replace("core_latency_cpu", "").split("_")
    try:
        return tuple(int(p) for p in parts)
    except ValueError:
        return (name,)


def discover_pairs(results_root):
    pairs = []
    for name in os.listdir(results_root):
        path = os.path.join(results_root, name)
        if name.startswith("core_latency_cpu") and os.path.isdir(path):
            pairs.append(name)
    return sorted(pairs, key=pair_sort_key)


def main():
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    ap = argparse.ArgumentParser()
    ap.add_argument("--results-root", default=os.path.join(root, "results"))
    ap.add_argument("--out", default=None)
    ns = ap.parse_args()
    out_path = ns.out or os.path.join(ns.results_root, "summary_core_latency.csv")

    out_rows = []
    for dirname in discover_pairs(ns.results_root):
        pair = dirname.replace("core_latency_cpu", "").replace("_", "/")
        pair_dir = os.path.join(ns.results_root, dirname)
        reps = sorted(
            [d for d in os.listdir(pair_dir)
             if d.startswith("rep") and os.path.isdir(os.path.join(pair_dir, d))],
            key=lambda x: int(x[3:]) if x[3:].isdigit() else x,
        )
        for rep in reps:
            rep_dir = os.path.join(pair_dir, rep)
            for mode in MODE_ORDER:
                csv_path = os.path.join(rep_dir, f"core_{mode}.csv")
                if not os.path.exists(csv_path):
                    continue
                rows = list(csv.DictReader(open(csv_path, newline="", encoding="utf-8")))
                valid = [r for r in rows if r.get("valid") == "1"]
                valid_rounds = len(valid)
                bad_rounds = len(rows) - valid_rounds
                notify = [int(r["notify_ns"]) for r in valid]
                data = [int(r["data_ns"]) for r in valid]
                notif = [int(r["notifications"]) for r in valid]
                out_rows.append({
                    "cpu_pair": pair,
                    "rep": rep[3:] if rep.startswith("rep") else rep,
                    "mode": mode,
                    "valid_rounds": valid_rounds,
                    "bad_rounds": bad_rounds,
                    "notify_p50_ns": percentile(notify, 0.50),
                    "notify_p99_ns": percentile(notify, 0.99),
                    "data_p50_ns": percentile(data, 0.50),
                    "data_p99_ns": percentile(data, 0.99),
                    "notif_mean": f"{statistics.mean(notif) if notif else 0:.1f}",
                })

    with open(out_path, "w", newline="", encoding="utf-8") as f:
        w = csv.DictWriter(f, fieldnames=OUT_FIELDS)
        w.writeheader()
        w.writerows(out_rows)
    print(f"wrote {out_path} ({len(out_rows)} rows)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
