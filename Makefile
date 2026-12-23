CC ?= gcc
CFLAGS ?= -O2 -g -Wall -Wextra -Wno-unused-parameter
UINTR_CFLAGS := -muintr -mgeneral-regs-only
MODES := epoll sigio uintr uring
BINS := $(addprefix build/bench_,$(MODES))
TPUT_BINS := $(addprefix build/bench_tput_,$(MODES))
TEST_BINS := build/uintr_tcp_stress
COMMON := src/bench_common.c src/bench_common.h

.PHONY: all clean run plot syscalls negative stress help

all: $(BINS) $(TPUT_BINS)

build/uintr_tcp_stress: tests/uintr_tcp_stress.c | build
	$(CC) $(CFLAGS) $(UINTR_CFLAGS) -o $@ $< -lpthread

stress: $(TEST_BINS)
	./build/uintr_tcp_stress

build/bench_tput_epoll: src/bench_tput.c src/bench_common.c src/bench_common.h | build
	$(CC) $(CFLAGS) $(UINTR_CFLAGS) -DTPUT_EPOLL -o $@ src/bench_tput.c src/bench_common.c

build/bench_tput_sigio: src/bench_tput.c src/bench_common.c src/bench_common.h | build
	$(CC) $(CFLAGS) $(UINTR_CFLAGS) -DTPUT_SIGIO -o $@ src/bench_tput.c src/bench_common.c

build/bench_tput_uintr: src/bench_tput.c src/bench_common.c src/bench_common.h | build
	$(CC) $(CFLAGS) $(UINTR_CFLAGS) -DTPUT_UINTR -o $@ src/bench_tput.c src/bench_common.c

build/bench_tput_uring: src/bench_tput.c src/bench_common.c src/bench_common.h src/uring_min.h | build
	$(CC) $(CFLAGS) $(UINTR_CFLAGS) -DTPUT_URING -o $@ src/bench_tput.c src/bench_common.c

build/bench_%: src/bench_%.c src/bench_common.c src/bench_common.h | build
	$(CC) $(CFLAGS) $(UINTR_CFLAGS) -o $@ $< src/bench_common.c

build/bench_uring: src/uring_min.h

build:
	mkdir -p build

clean:
	rm -rf build

run: all
	./scripts/run_experiments.sh

plot:
	@INDIR="$${INDIR:-$$(ls -dt results/*/ 2>/dev/null | head -1)}"; \
	if [ -z "$$INDIR" ]; then echo "no results directory; run 'make run' first"; exit 1; fi; \
	python3 scripts/plot_results.py --indir "$$INDIR"

syscalls: all
	./scripts/run_syscall_count.sh

negative: all
	./scripts/run_negative_control.sh

help:
	@echo "make            - build all benches: $(BINS) $(TPUT_BINS)"
	@echo "make run        - run the full notification experiment matrix"
	@echo "make plot       - plot results (INDIR=results/<dir> to override)"
	@echo "make syscalls   - count syscalls per mode with strace"
	@echo "make negative   - uintr_mode=0/1 negative control (needs root)"
	@echo "make stress     - run TCP UINTR correctness/lifetime stress tests"
	@echo "make clean      - remove build artifacts"
	@echo ""
	@echo "Benchmark usage:"
	@echo "  build/bench_<epoll|sigio|uintr> [options]"
	@echo "      [--state spin|block] [--rounds N] [--payload B] [--burst N]"
	@echo "      [--hold] [--sigio-standard] [--noise N] --out results/x.csv"
