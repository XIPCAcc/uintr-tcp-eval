#!/usr/bin/env python3
"""Parse bench_tput_* logs into per-run and per-suite throughput summaries."""
import argparse
import csv
import re
import sys


FIELDS = [
    "rep", "mode", "state", "payload", "bytes", "elapsed_ms",
    "tx_mib_s", "rx_mib_s", "rx_msg_s", "tx_msg_s",
    "notify_count", "wait_calls", "recv_calls", "user_us", "sys_us",
    "status",
]


def get_num(pattern, text, default="0"):
    m = re.search(pattern, text, re.M)
    return m.group(1) if m else default


def parse_log(path):
    text = open(path, "r", encoding="utf-8", errors="replace").read()
    tx_line = re.search(r"^tx:.*$", text, re.M)
    rx_line = re.search(r"^rx:.*$", text, re.M)
    tx = tx_line.group(0) if tx_line else ""
    rx = rx_line.group(0) if rx_line else ""
    return {
        "elapsed_ms": get_num(r"\belapsed_ms=([0-9.]+)", rx, "0"),
        "tx_mib_s": get_num(r"^tx:.*?\bthroughput_MiB_s=([0-9.]+)", text, "0"),
        "rx_mib_s": get_num(r"^rx:.*?\bthroughput_MiB_s=([0-9.]+)", text, "0"),
        "rx_msg_s": get_num(r"^rx:.*?\bthroughput_msg_s=(\d+)", text, "0"),
        "tx_msg_s": get_num(r"^tx:.*?\bthroughput_msg_s=(\d+)", text, "0"),
        "notify_count": get_num(r"\bnotify_count=(\d+)", rx, "0"),
        "wait_calls": get_num(r"\bwait_calls=(\d+)", rx, "0"),
        "recv_calls": get_num(r"\brecv_calls=(\d+)", rx, "0"),
        "user_us": get_num(r"^rx:.*?\buser_us=(\d+)", text, "0"),
        "sys_us": get_num(r"^rx:.*?\bsys_us=(\d+)", text, "0"),
    }


def print_row(log_path, rep, mode, state, payload, total_bytes, status):
    parsed = parse_log(log_path)
    row = {
        "rep": rep, "mode": mode, "state": state,
        "payload": payload, "bytes": total_bytes,
        "status": status, **parsed,
    }
    print(",".join(str(row[k]) for k in FIELDS))


def print_summary(summary_path):
    rows = list(csv.DictReader(open(summary_path, newline="", encoding="utf-8")))
    groups = {}
    for r in rows:
        if r.get("status", "OK") != "OK":
            continue
        key = (r["mode"], r["state"])
        groups.setdefault(key, []).append(r)

    print("mode,state,reps,rx_MiB_s_mean,rx_msg_s_mean,"
          "notify_per_msg,wait_per_msg,recv_per_msg,user_us_mean,sys_us_mean")
    for (mode, state), rs in groups.items():
        n = len(rs)
        msgs = sum(int(r["bytes"]) // max(int(r["payload"]), 1) for r in rs)
        rx_mib = sum(float(r["rx_mib_s"]) for r in rs) / n if n else 0.0
        rx_msgs = sum(float(r["rx_msg_s"]) for r in rs) / n if n else 0.0
        notify = sum(int(r["notify_count"]) for r in rs)
        wait = sum(int(r["wait_calls"]) for r in rs)
        recv = sum(int(r["recv_calls"]) for r in rs)
        user = sum(float(r["user_us"]) for r in rs) / n if n else 0.0
        sys_us = sum(float(r["sys_us"]) for r in rs) / n if n else 0.0
        print(",".join([
            mode, state, str(n), f"{rx_mib:.2f}", f"{rx_msgs:.1f}",
            f"{notify / msgs if msgs else 0:.2f}",
            f"{wait / msgs if msgs else 0:.2f}",
            f"{recv / msgs if msgs else 0:.2f}",
            f"{user:.1f}", f"{sys_us:.1f}",
        ]))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("args", nargs="*")
    ap.add_argument("--summary", metavar="FILE")
    ns = ap.parse_args()
    if ns.summary:
        print_summary(ns.summary)
        return 0
    if len(ns.args) != 7:
        print("usage: summarize_tput.py LOG REP MODE STATE PAYLOAD BYTES STATUS\n"
              "       summarize_tput.py --summary SUMMARY.csv", file=sys.stderr)
        return 2
    print_row(*ns.args)
    return 0


if __name__ == "__main__":
    sys.exit(main())
