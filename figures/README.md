# 图表展示

本目录保存 CPU 0/1、`block` 模式下 `epoll`、`SIGIO`、`UINTR` 三种方式的延迟与吞吐量测试图。

实验配置：

- CPU 绑定：发送 CPU 0，接收 CPU 1
- 所有 `block` 模式统一通过 `epoll_wait()` 等待
- 核心延迟：每轮 3 次重复 × 2000 轮
- 持续吞吐量：64 B 5 次，1 KiB / 4 KiB 各 3 次
- 延迟单位：μs；吞吐单位：MiB/s

---

## 结果概览与对比

由于三种 `block` 模式当前都统一通过 `epoll_wait()` 等待，延迟中位数非常接近；差异主要来自长尾抖动和运行间吞吐波动。

### 延迟中位数对比

单位：μs

| 轮次 | 配置 | 通知延迟中位数 | 数据完成延迟中位数 | 通知延迟99分位 | 数据完成延迟99分位 |
|---|---|---:|---:|---:|---:|
| run1 | epoll block | 5.40 | 7.73 | 11.73 | 15.11 |
| run1 | SIGIO block | 5.45 | 7.77 | 6.79 | 9.73 |
| run1 | UINTR block | 5.45 | 7.75 | 7.31 | 10.07 |
| run2 | epoll block | 5.51 | 7.91 | 7.58 | 10.54 |
| run2 | SIGIO block | 5.50 | 7.82 | 7.14 | 10.08 |
| run2 | UINTR block | 5.48 | 7.79 | 20.76 | 30.36 |
| run3 | epoll block | 5.31 | 7.64 | 12.60 | 15.88 |
| run3 | SIGIO block | 5.36 | 7.64 | 6.54 | 9.46 |
| run3 | UINTR block | 5.34 | 7.64 | 6.73 | 9.72 |

- 三轮中三种模式的 notify p50 都在 **5.3–5.5 μs**，data p50 都在 **7.6–7.9 μs**，没有稳定差异。
- run2 的 UINTR block 存在长尾：notify p99 达到 **20.76 μs**，data p99 达到 **30.36 μs**；run1/run3 的 epoll block 也存在约 12 μs 的 notify p99 长尾。

### 吞吐量对比

单位：MiB/s

| 轮次 | 配置 | 64 B | 1 KiB | 4 KiB |
|---|---|---:|---:|---:|
| run1 | epoll block | 65.66 | 544.65 | 1691.42 |
| run1 | SIGIO block | 35.52 | 528.10 | 1837.61 |
| run1 | UINTR block | 36.74 | 555.89 | 1727.38 |
| run2 | epoll block | 36.75 | 557.93 | 1425.06 |
| run2 | SIGIO block | 38.58 | 564.24 | 1353.77 |
| run2 | UINTR block | 46.02 | 566.03 | 1502.19 |
| run3 | epoll block | 33.47 | 537.16 | 1677.72 |
| run3 | SIGIO block | 30.05 | 554.82 | 1553.76 |
| run3 | UINTR block | 27.34 | 544.52 | 1545.83 |

- 64 B 吞吐波动最大，均值约 **27–66 MiB/s**，受通知和系统调用开销影响明显。
- 1 KiB 吞吐较为稳定，约 **528–566 MiB/s**，三种模式差距很小。
- 4 KiB 吞吐约 **1354–1838 MiB/s**，各轮不同模式各有高低，没有一致赢家。
- 综合来看，统一 `epoll_wait()` 后三者延迟行为基本一致；吞吐差异主要是运行环境和调度抖动，不能据此单独判定某个机制更优。

---

## 1. 三轮独立重复结果

三轮独立测试分别保存于 `results/cpu01_block_run1`、`results/cpu01_block_run2`、`results/cpu01_block_run3`。

### 第 1 轮

#### 延迟对比

![第 1 轮延迟对比](./fig_cpu01_block_latency_comparison_run1.png)

#### 全量延迟点

![第 1 轮全量延迟点](./fig_cpu01_block_latency_points_run1.png)

#### 吞吐量

![第 1 轮吞吐量](./fig_cpu01_block_throughput_run1.png)

### 第 2 轮

#### 延迟对比

![第 2 轮延迟对比](./fig_cpu01_block_latency_comparison_run2.png)

#### 全量延迟点

![第 2 轮全量延迟点](./fig_cpu01_block_latency_points_run2.png)

#### 吞吐量

![第 2 轮吞吐量](./fig_cpu01_block_throughput_run2.png)

### 第 3 轮

#### 延迟对比

![第 3 轮延迟对比](./fig_cpu01_block_latency_comparison_run3.png)

#### 全量延迟点

![第 3 轮全量延迟点](./fig_cpu01_block_latency_points_run3.png)

#### 吞吐量

![第 3 轮吞吐量](./fig_cpu01_block_throughput_run3.png)
