#!/usr/bin/env python3
"""Generate figures/fig_core_latency.png, fig_core_cdf.png and fig_throughput.png."""
import argparse
import csv
import glob
import os
import statistics

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import numpy as np


MODES = [
    "epoll_block", "sigio_spin", "sigio_block", "uintr_spin", "uintr_block",
    "uring_spin", "uring_block",
]
LABELS = {
    "epoll_block": "epoll\nblock",
    "sigio_spin": "SIGIO\nspin",
    "sigio_block": "SIGIO\nblock",
    "uintr_spin": "UINTR\nspin",
    "uintr_block": "UINTR\nblock",
    "uring_spin": "io_uring\nspin",
    "uring_block": "io_uring\nblock",
}
COLORS = {
    "epoll_block": "#2e8b57",
    "sigio_spin": "#d95f02",
    "sigio_block": "#ffb347",
    "uintr_spin": "#1f5aa6",
    "uintr_block": "#4a90e2",
    "uring_spin": "#6a3d9a",
    "uring_block": "#b39ddb",
}


def read_core_summary(path):
    groups = {}
    for r in csv.DictReader(open(path, newline="", encoding="utf-8")):
        key = (r["cpu_pair"], r["mode"])
        groups.setdefault(key, []).append(r)
    return groups


def read_core_raw(results_root, pair):
    name = "core_latency_cpu" + pair.replace("/", "_")
    data = {m: [] for m in MODES}
    for path in sorted(glob.glob(os.path.join(results_root, name, "rep*", "core_*.csv"))):
        base = os.path.basename(path)[5:-4]
        if base not in data:
            continue
        for r in csv.DictReader(open(path, newline="", encoding="utf-8")):
            if r.get("valid") == "1":
                data[base].append(int(r["notify_ns"]) / 1000.0)
    return data


def plot_core_latency(summary_path, out_path):
    rows = read_core_summary(summary_path)
    pairs = sorted({p for p, _ in rows}, key=lambda x: tuple(int(v) for v in x.split("/")))
    metrics = [("notify", "notify_p50_ns", "notify_p99_ns"),
               ("data", "data_p50_ns", "data_p99_ns")]
    fig, axes = plt.subplots(2, 2, figsize=(13.0, 7.0))
    for col, pair in enumerate(pairs[:2]):
        for row, (label, p50_key, p99_key) in enumerate(metrics):
            ax = axes[row, col]
            x = np.arange(len(MODES))
            p50_mean, p50_std, p99_mean, p99_std = [], [], [], []
            for mode in MODES:
                rs = rows.get((pair, mode), [])
                v50 = [float(r[p50_key]) / 1000.0 for r in rs]
                v99 = [float(r[p99_key]) / 1000.0 for r in rs]
                p50_mean.append(statistics.mean(v50) if v50 else 0)
                p50_std.append(statistics.stdev(v50) if len(v50) > 1 else 0)
                p99_mean.append(statistics.mean(v99) if v99 else 0)
                p99_std.append(statistics.stdev(v99) if len(v99) > 1 else 0)
            colors = [COLORS[m] for m in MODES]
            ax.bar(x - 0.18, p50_mean, width=0.36, color=colors,
                   edgecolor=colors, alpha=0.9, label="p50",
                   yerr=p50_std, capsize=4, error_kw={"elinewidth": 1.2})
            ax.bar(x + 0.18, p99_mean, width=0.36, color=colors,
                   edgecolor=colors, alpha=0.55, hatch="//", label="p99",
                   yerr=p99_std, capsize=4, error_kw={"elinewidth": 1.2})
            ax.set_xticks(x)
            ax.set_xticklabels([LABELS[m] for m in MODES], fontsize=6.5)
            ax.set_title(f"CPU {pair}: {label} latency (reps, mean ± std)", fontsize=10)
            ax.set_ylabel("latency (us)", fontsize=8)
            ax.grid(axis="y", alpha=0.3)
            ax.legend(fontsize=6, loc="upper right")
    fig.tight_layout()
    fig.savefig(out_path, dpi=130)
    plt.close(fig)


def plot_core_cdf(results_root, pairs, out_path):
    fig, axes = plt.subplots(1, len(pairs[:2]), figsize=(11, 4.5), sharey=True)
    if len(pairs) == 1:
        axes = [axes]
    for ax, pair in zip(axes, pairs):
        data = read_core_raw(results_root, pair)
        for mode in MODES:
            vals = np.sort(np.asarray(data.get(mode, []), dtype=float))
            if vals.size == 0:
                continue
            cdf = np.arange(1, vals.size + 1) / vals.size
            ax.plot(vals, cdf, label=LABELS[mode].replace("\n", " "),
                    color=COLORS[mode], linewidth=1.2)
        ax.set_xscale("log")
        ax.set_title(f"CPU {pair}: pooled notify latency CDF", fontsize=10)
        ax.set_xlabel("notify latency (us)", fontsize=8)
        ax.set_ylabel("CDF", fontsize=8)
        ax.grid(True, which="both", alpha=0.25)
        ax.legend(fontsize=6, loc="lower right")
    fig.tight_layout()
    fig.savefig(out_path, dpi=130)
    plt.close(fig)


def plot_throughput(summary_path, out_path):
    rows = list(csv.DictReader(open(summary_path, newline="", encoding="utf-8")))
    payloads = sorted({int(r["payload"]) for r in rows})
    fig, axes = plt.subplots(1, len(payloads), figsize=(15, 3.8))
    if len(payloads) == 1:
        axes = [axes]
    for ax, payload in zip(axes, payloads):
        sub = {r["mode"] + "_" + r["state"]: r for r in rows if int(r["payload"]) == payload}
        means, stds, labels = [], [], []
        for mode in MODES:
            r = sub.get(mode)
            if not r:
                continue
            means.append(float(r["mib_s_mean"]))
            stds.append(float(r["mib_s_std"]))
            labels.append(LABELS[mode])
        x = np.arange(len(labels))
        colors = [COLORS[m] for m in MODES if m in sub][:len(labels)]
        ax.bar(x, means, yerr=stds, capsize=3, color=colors, alpha=0.9)
        for xi, m in zip(x, means):
            ax.text(xi, m, f"{m:.1f}", ha="center", va="bottom", fontsize=6)
        ax.set_xticks(x)
        ax.set_xticklabels(labels, fontsize=6.5)
        ax.set_title(f"Payload = {payload} B", fontsize=9)
        ax.set_ylabel("throughput (MiB/s)", fontsize=8)
        ax.grid(axis="y", alpha=0.3)
    fig.suptitle("Sustained single-connection throughput (mean ± std; 64 B: 5 runs, 1/4 KiB: 3 runs)",
                 fontsize=10)
    fig.tight_layout(rect=(0, 0, 1, 0.94))
    fig.savefig(out_path, dpi=130)
    plt.close(fig)


def main():
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    ap = argparse.ArgumentParser()
    ap.add_argument("--results-root", default=os.path.join(root, "results"))
    ap.add_argument("--outdir", default=os.path.join(root, "figures"))
    ns = ap.parse_args()
    os.makedirs(ns.outdir, exist_ok=True)

    core_summary = os.path.join(ns.results_root, "summary_core_latency.csv")
    tput_summary = os.path.join(ns.results_root, "summary_tput.csv")
    rows = read_core_summary(core_summary)
    pairs = sorted({p for p, _ in rows}, key=lambda x: tuple(int(v) for v in x.split("/")))

    p1 = os.path.join(ns.outdir, "fig_core_latency.png")
    p2 = os.path.join(ns.outdir, "fig_core_cdf.png")
    p3 = os.path.join(ns.outdir, "fig_throughput.png")
    plot_core_latency(core_summary, p1)
    plot_core_cdf(ns.results_root, pairs, p2)
    plot_throughput(tput_summary, p3)
    print("generated:")
    for p in (p1, p2, p3):
        print(" ", p)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
