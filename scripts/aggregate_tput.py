#!/usr/bin/env python3
"""Aggregate per-payload throughput CSV files into results/summary_tput.csv."""
import argparse
import csv
import glob
import os
import statistics


OUT_FIELDS = [
    "payload", "mode", "state", "reps", "mib_s_mean", "mib_s_std",
    "mib_s_min", "mib_s_max", "msg_s_mean", "notify_per_msg",
    "wait_per_msg", "recv_per_msg", "user_us_mean", "sys_us_mean",
]
MODE_ORDER = {"epoll": 0, "sigio": 1, "uintr": 2, "uring": 3}
STATE_ORDER = {"spin": 0, "block": 1}


def fmt2(v):
    return str(round(v, 2))


def main():
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    ap = argparse.ArgumentParser()
    ap.add_argument("--results-root", default=os.path.join(root, "results"))
    ap.add_argument("--out", default=None)
    ns = ap.parse_args()
    out_path = ns.out or os.path.join(ns.results_root, "summary_tput.csv")

    groups = {}
    for path in sorted(glob.glob(os.path.join(ns.results_root, "tput_p*", "summary.csv"))):
        for r in csv.DictReader(open(path, newline="", encoding="utf-8")):
            if r.get("status", "OK") != "OK":
                continue
            key = (int(r["payload"]), r["mode"], r["state"])
            groups.setdefault(key, []).append(r)

    out_rows = []
    for key in sorted(groups, key=lambda k: (k[0], MODE_ORDER.get(k[1], 99), STATE_ORDER.get(k[2], 99))):
        payload, mode, state = key
        rs = groups[key]
        n = len(rs)
        mib = [float(r["rx_mib_s"]) for r in rs]
        msg_s = [float(r["rx_msg_s"]) for r in rs]
        msgs = sum(int(r["bytes"]) // max(int(r["payload"]), 1) for r in rs)
        notify = sum(int(r["notify_count"]) for r in rs)
        wait = sum(int(r["wait_calls"]) for r in rs)
        recv = sum(int(r["recv_calls"]) for r in rs)
        out_rows.append({
            "payload": payload,
            "mode": mode,
            "state": state,
            "reps": n,
            "mib_s_mean": fmt2(statistics.mean(mib)),
            "mib_s_std": fmt2(statistics.stdev(mib)) if n > 1 else "0.0",
            "mib_s_min": fmt2(min(mib)),
            "mib_s_max": fmt2(max(mib)),
            "msg_s_mean": f"{round(statistics.mean(msg_s)):.1f}",
            "notify_per_msg": fmt2(notify / msgs if msgs else 0),
            "wait_per_msg": fmt2(wait / msgs if msgs else 0),
            "recv_per_msg": fmt2(recv / msgs if msgs else 0),
            "user_us_mean": f"{round(statistics.mean([float(r['user_us']) for r in rs])):.1f}",
            "sys_us_mean": f"{round(statistics.mean([float(r['sys_us']) for r in rs])):.1f}",
        })

    with open(out_path, "w", newline="", encoding="utf-8") as f:
        w = csv.DictWriter(f, fieldnames=OUT_FIELDS)
        w.writeheader()
        w.writerows(out_rows)
    print(f"wrote {out_path} ({len(out_rows)} rows)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
