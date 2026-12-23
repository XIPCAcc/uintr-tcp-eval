CC ?= gcc
CFLAGS ?= -O2 -g -Wall -Wextra -Wno-unused-parameter
UINTR_CFLAGS := -muintr -mgeneral-regs-only
MODES := epoll sigio uintr uring
BINS := $(addprefix build/bench_,$(MODES))
TPUT_BINS := $(addprefix build/bench_tput_,$(MODES))

.PHONY: all clean help

all: $(BINS) $(TPUT_BINS)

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

help:
	@echo "make            - build all benches: $(BINS) $(TPUT_BINS)"
	@echo "make clean      - remove build artifacts"
	@echo ""
	@echo "Benchmark usage:"
	@echo "  build/bench_<epoll|sigio|uintr|uring> [options]"
	@echo "      [--state spin|block] [--rounds N] [--payload B] [--burst N]"
	@echo "      [--hold] [--sigio-standard] [--noise N] --out results/x.csv"
