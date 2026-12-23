# 测试程序与脚本使用说明

本仓库用于对比 Linux 下 `epoll`、`SIGIO`、`UINTR` 和 `io_uring` 四种 TCP 就绪通知机制，包含低延迟基准、持续吞吐量基准及配套脚本。

## 1. 环境与构建

要求：

- [Linux 内核](https://github.com/XIPCAcc/uintr-linux-kernel-official/commit/97a79d23dc851a6d9082dddfd5203ce80185f80c) 已启用 UINTR（运行 UINTR 测试时需 `/proc/sys/kernel/uintr_mode` 为 `1`，否则 UINTR 程序返回 `SKIP`，退出码 `77`）；
- gcc 支持 `-muintr`；

构建全部程序：

```bash
cd uintr-tcp-eval
make clean && make
```

生成的可执行文件位于 `build/`：

- 低延迟：`bench_epoll`、`bench_sigio`、`bench_uintr`、`bench_uring`
- 持续吞吐量：`bench_tput_epoll`、`bench_tput_sigio`、`bench_tput_uintr`、`bench_tput_uring`

---

## 2. 低延迟测试程序

### 2.1 程序

| 程序 | 机制 | 默认等待状态 |
| --- | --- | --- |
| `build/bench_epoll` | `epoll_wait` + `recv` | `block` |
| `build/bench_sigio` | `SIGIO` / 实时信号 + `recv` | `spin` |
| `build/bench_uintr` | UINTR + `recv` | `spin` |
| `build/bench_uring` | `io_uring` `POLL_ADD` + `recv` | `block` |

### 2.2 通用参数

```text
--state <auto|spin|block>  接收方等待状态，默认值随机制不同
--rounds N                 每轮测试轮数（默认 2000，最大 100000）
--payload N                每条消息字节数（默认 64）
--burst N                  每轮连续发送的消息数（默认 1）
--hold                     屏蔽通知直到 burst 发送完成（仅 UINTR/SIGIO，用于观察合并）
--sigio-standard           使用标准 SIGIO 而非实时信号
--tx-cpu N                 发送进程绑定 CPU
--rx-cpu N                 接收进程绑定 CPU
--noise N                  绑在接收 CPU 上的 CPU 忙干扰子进程数量（默认 0）
--noise-cpu N              干扰子进程所在 CPU（默认接收 CPU）
--timeout-ms N             单轮等待超时（默认 5000）
--out FILE                 逐轮 CSV 输出文件
-h, --help                 显示帮助
```

### 2.3 示例

核心延迟测试：

```bash
./build/bench_epoll --state block --rounds 2000 --payload 64 \
  --tx-cpu 0 --rx-cpu 1 --out results/epoll_block.csv

./build/bench_sigio --state spin --rounds 2000 --payload 64 \
  --tx-cpu 0 --rx-cpu 1 --out results/sigio_spin.csv

./build/bench_sigio --state block --rounds 2000 --payload 64 \
  --tx-cpu 0 --rx-cpu 1 --out results/sigio_block.csv

./build/bench_uintr --state spin --rounds 2000 --payload 64 \
  --tx-cpu 0 --rx-cpu 1 --out results/uintr_spin.csv

./build/bench_uintr --state block --rounds 2000 --payload 64 \
  --tx-cpu 0 --rx-cpu 1 --out results/uintr_block.csv

./build/bench_uring --state spin --rounds 2000 --payload 64 \
  --tx-cpu 0 --rx-cpu 1 --out results/uring_spin.csv

./build/bench_uring --state block --rounds 2000 --payload 64 \
  --tx-cpu 0 --rx-cpu 1 --out results/uring_block.csv
```

突发合并测试（32 条消息/轮，500 轮）：

```bash
./build/bench_uintr --state spin --rounds 500 --payload 64 --burst 32 \
  --hold --tx-cpu 0 --rx-cpu 1 --out results/uintr_burst_hold.csv

./build/bench_sigio --state spin --rounds 500 --payload 64 --burst 32 \
  --hold --tx-cpu 0 --rx-cpu 1 --out results/sigio_rt_burst_hold.csv

./build/bench_sigio --state spin --rounds 500 --payload 64 --burst 32 \
  --hold --sigio-standard --tx-cpu 0 --rx-cpu 1 \
  --out results/sigio_std_burst_hold.csv

./build/bench_epoll --state block --rounds 500 --payload 64 --burst 32 \
  --tx-cpu 0 --rx-cpu 1 --out results/epoll_burst.csv
```

CPU 竞争测试：

```bash
./build/bench_uintr --state spin --rounds 1000 --noise 1 --noise-cpu 1 \
  --tx-cpu 0 --rx-cpu 1 --out results/uintr_noise.csv
```

`--out` CSV 列包括：

```text
round,valid,notify_cycles,fetch_cycles,notify_ns,data_ns,notifications,bytes
```

运行日志会在标准输出打印 `valid_rounds`、`anomalies`、`notify_latency_ns`、`data_latency_ns`、通知次数、系统调用次数、上下文切换、CPU 时间与墙钟吞吐。

---

## 3. 持续吞吐量测试程序

### 3.1 程序

- `build/bench_tput_epoll`
- `build/bench_tput_sigio`
- `build/bench_tput_uintr`
- `build/bench_tput_uring`

### 3.2 参数

```text
--state <auto|spin|block>  接收方等待状态
--payload N                每条消息字节数（默认 64）
--bytes N                  发送总字节数（默认 33554432，即 32 MiB）
--sigio-standard           使用标准 SIGIO 而非实时信号
--tx-cpu N                 发送进程绑定 CPU
--rx-cpu N                 接收进程绑定 CPU
--noise N                  干扰子进程数量（默认 0）
--noise-cpu N              干扰子进程 CPU
--timeout-ms N             等待超时（默认 5000）
-h, --help                 显示帮助
```

### 3.3 示例

```bash
./build/bench_tput_epoll --state block --payload 64 --bytes 33554432 \
  --tx-cpu 0 --rx-cpu 1

./build/bench_tput_sigio --state spin --payload 64 --bytes 33554432 \
  --tx-cpu 0 --rx-cpu 1

./build/bench_tput_sigio --state block --payload 64 --bytes 33554432 \
  --tx-cpu 0 --rx-cpu 1

./build/bench_tput_uintr --state spin --payload 64 --bytes 33554432 \
  --tx-cpu 0 --rx-cpu 1

./build/bench_tput_uintr --state block --payload 64 --bytes 33554432 \
  --tx-cpu 0 --rx-cpu 1

./build/bench_tput_uring --state spin --payload 64 --bytes 33554432 \
  --tx-cpu 0 --rx-cpu 1

./build/bench_tput_uring --state block --payload 64 --bytes 33554432 \
  --tx-cpu 0 --rx-cpu 1
```

日志包含发送方和接收方的 `throughput_MiB_s`、`throughput_msg_s`、`recv_calls`、`wait_calls`、`notify_count`、`user_us`、`sys_us`，末尾输出 `result: OK bytes_received=... messages=...`。

---

## 4. 脚本用法

### 4.1 `scripts/run_core_latency.sh`

运行核心延迟矩阵，生成：

- `results/core_latency_cpu0_1/rep{1..3}/core_*.csv|log`
- `results/core_latency_cpu6_7/rep{1..3}/core_*.csv|log`
- `results/summary_core_latency.csv`

默认配置：

- 7 个配置：`epoll block`、`SIGIO spin`、`SIGIO block`、`UINTR spin`、`UINTR block`、`io_uring spin`、`io_uring block`
- CPU 对：`0/1`、`6/7`
- 每对 3 次重复 × 2000 轮，payload 64 B

用法：

```bash
./scripts/run_core_latency.sh
```

常用环境变量：

```bash
REPS=3 ROUNDS=2000 PAYLOAD=64 \
CPU_PAIRS="0:1 6:7" \
TIMEOUT_MS=5000 RESULTS_ROOT=results \
./scripts/run_core_latency.sh
```

示例：只在一个 CPU 对上快速试跑：

```bash
RESULTS_ROOT=/tmp/core_try REPS=1 ROUNDS=100 CPU_PAIRS="0:1" \
./scripts/run_core_latency.sh
```

### 4.2 `scripts/run_throughput.sh`

运行持续吞吐量测试，生成：

- `results/tput_p64/`：64 B，默认 5 次 × 32 MiB
- `results/tput_p1024/`：1 KiB，默认 3 次 × 64 MiB
- `results/tput_p4096/`：4 KiB，默认 3 次 × 64 MiB
- `results/summary_tput.csv`

每个目录包含逐次 `.log`、`summary.csv` 和 `status.txt`。

用法：

```bash
./scripts/run_throughput.sh
```

常用环境变量：

```bash
RESULTS_ROOT=results \
TX_CPU=0 RX_CPU=1 \
MODE_SPECS="epoll:block sigio:spin sigio:block uintr:spin uintr:block uring:spin uring:block" \
./scripts/run_throughput.sh
```

只运行单个 payload：

```bash
PAYLOAD=1024 REPS=3 BYTES=67108864 OUTDIR=results/tput_p1024 \
./scripts/run_throughput.sh
```

测试 `run_throughput.sh` 可选变量还包括 `BINDIR`、`TIMEOUT_MS`、`NOISE`、`NOISE_CPU`、`TIMEOUT_SEC`。

### 4.3 `scripts/summarize_core_latency.py`

从核心延迟原始 CSV 生成汇总表：

```bash
python3 scripts/summarize_core_latency.py \
  --results-root results \
  --out results/summary_core_latency.csv
```

### 4.4 `scripts/summarize_tput.py`

解析单个吞吐日志为一行 `summary.csv`：

```bash
python3 scripts/summarize_tput.py \
  results/tput_p64/tput_epoll_block_p64_r1.log \
  1 epoll block 64 33554432 OK
```

汇总目录内 `summary.csv`：

```bash
python3 scripts/summarize_tput.py --summary results/tput_p64/summary.csv
```

参数顺序为：

```text
LOG REP MODE STATE PAYLOAD BYTES STATUS
```

### 4.5 `scripts/aggregate_tput.py`

将各 `tput_p*/summary.csv` 聚合为总表：

```bash
python3 scripts/aggregate_tput.py \
  --results-root results \
  --out results/summary_tput.csv
```

输出列包含均值、样本标准差、最小/最大值，以及每消息通知、等待、`recv` 次数和 CPU 均值。

### 4.6 `scripts/plot_figures.py`

根据 `results/summary_core_latency.csv`、原始核心 CSV 和 `results/summary_tput.csv` 生成图片：

```bash
python3 scripts/plot_figures.py
```

默认输出：

- `figures/fig_core_latency.png`
- `figures/fig_core_cdf.png`
- `figures/fig_throughput.png`

指定结果目录和输出目录：

```bash
python3 scripts/plot_figures.py \
  --results-root results \
  --outdir figures
```

---

## 5. 快速开始

```bash
cd /home/zwp/uintr-tcp-eval
make

# 运行核心延迟测试
./scripts/run_core_latency.sh

# 运行持续吞吐测试
./scripts/run_throughput.sh

# 生成图片
python3 scripts/plot_figures.py
```
