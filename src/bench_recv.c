/*
 * bench_recv.c - sleep-wait control: pure blocking recv.
 *
 * This is not a readiness notification mechanism. It is kept only as the
 * sleep-wait baseline: the receiver directly sleeps in blocking recv() and
 * there is no separate notification handler or wait syscall.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "bench_common.h"

static int run_receiver(int fd, const struct cfg *cfg, struct shm *sh)
{
	size_t total = (size_t)cfg->payload * (size_t)cfg->burst;
	struct proc_stat p0;
	uint64_t stat_recv = 0, stat_wait = 0;
	char *buf;
	int failed = 0;
	int i;

	if (total > TOTAL_BYTES_MAX) {
		fprintf(stderr, "total transfer too large\n");
		return 1;
	}
	buf = malloc(total ? total : 1);
	if (!buf) {
		perror("malloc");
		return 1;
	}

	set_rcvtimeo(fd, cfg->timeout_ms);
	rx_shm_init(sh);
	proc_stat_get(&p0);

	for (i = 0; i < cfg->rounds; i++) {
		uint64_t t_notify = 0, t_fetch = 0;
		int ok;

		rx_round_begin(sh, i);
		ok = recv_exact_blocking(fd, buf, total, &t_notify, &t_fetch,
					 &stat_recv) == 0;
		if (!rx_round_end(sh, i, ok, t_notify, t_fetch,
				  0, (uint32_t)total)) {
			failed = 1;
			break;
		}
	}
	if (failed)
		__atomic_store_n(&sh->receiver_error, 1, __ATOMIC_RELEASE);
	rx_save_stats(sh, &p0, stat_recv, stat_wait);
	free(buf);
	return failed ? 1 : 0;
}

static const struct bench_ops recv_ops = {
	.name = "recv",
	.allow_block = true,
	.default_state = RX_BLOCK,
	.run_receiver = run_receiver,
};

int main(int argc, char **argv)
{
	return bench_main(&recv_ops, argc, argv);
}
