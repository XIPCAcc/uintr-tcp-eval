/*
 * bench_uring.c - TCP readiness notification benchmark using io_uring
 * IORING_OP_POLL_ADD. Spin waits by polling the shared CQ ring; block uses
 * the unified epoll_wait() wait path.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "bench_common.h"
#include "uring_min.h"

static int wait_poll_cqe(struct uring_min *r, const struct cfg *cfg,
			 int spin, struct io_uring_cqe *cqe)
{
	uint64_t deadline = rdtsc_now() + g_timeout_cycles;

	if (spin) {
		int ret = uring_min_submit(r, 1);

		if (ret < 0)
			return ret == -ENOSYS ? -ENOSYS : ret;
		while (!uring_min_peek_cqe(r, cqe)) {
			if (rdtsc_now() > deadline)
				return -ETIME;
			cpu_relax();
		}
		return 0;
	}

	int ret = uring_min_submit_wait(r, 1, cfg->timeout_ms);
	if (ret < 0)
		return ret;
	if (!uring_min_peek_cqe(r, cqe))
		return -ETIME;
	return 0;
}

static int run_receiver(int fd, const struct cfg *cfg, struct shm *sh)
{
	size_t total = (size_t)cfg->payload * (size_t)cfg->burst;
	struct uring_min ring;
	struct proc_stat p0;
	uint64_t stat_recv = 0, stat_wait = 0;
	char *buf;
	int failed = 0;
	int i;
	int ret;
	int spin = cfg->state == RX_SPIN;
	int epfd = -1;
	int have_ring = 0;
	bool epoll_block = !spin;

	if (total > TOTAL_BYTES_MAX) {
		fprintf(stderr, "total transfer too large\n");
		return 1;
	}
	buf = malloc(total ? total : 1);
	if (!buf) {
		perror("malloc");
		return 1;
	}
	if (epoll_block) {
		epfd = epoll_reader_create(fd);
		if (epfd < 0) {
			perror("epoll_reader_create");
			free(buf);
			return 1;
		}
	} else {
		ret = uring_min_init(&ring, 16);
		if (ret < 0) {
			fprintf(stderr, "[SKIP] io_uring_setup: %s\n", strerror(-ret));
			free(buf);
			return EXIT_SKIP;
		}
		have_ring = 1;
	}
	set_rcvtimeo(fd, cfg->timeout_ms);
	rx_shm_init(sh);
	proc_stat_get(&p0);

	for (i = 0; i < cfg->rounds; i++) {
		struct io_uring_cqe cqe;
		uint64_t t_notify = 0, t_fetch = 0;
		int ok = 1;

		rx_round_begin(sh, i);
		if (epoll_block) {
			int n = epoll_reader_wait(epfd, cfg->timeout_ms);

			stat_wait++;
			if (n <= 0) {
				fprintf(stderr, "epoll_wait block: %s\n",
					n == 0 ? "timeout" : strerror(errno));
				ok = 0;
			} else {
				t_notify = rdtsc_now();
				ok = recv_exact_blocking(fd, buf, total, NULL,
							 &t_fetch,
							 &stat_recv) == 0;
			}
		} else {
			uring_min_prep_poll_in(&ring, fd, (uint64_t)i);
			stat_wait++;
			ret = wait_poll_cqe(&ring, cfg, spin, &cqe);
			if (ret < 0 || cqe.user_data != (uint64_t)i) {
				if (ret == -ENOSYS || ret == -EOPNOTSUPP) {
					failed = 1;
					__atomic_store_n(&sh->receiver_error, 2,
							 __ATOMIC_RELEASE);
					break;
				}
				fprintf(stderr, "io_uring poll wait failed: %s\n",
					ret < 0 ? strerror(-ret) : "bad user_data");
				ok = 0;
			} else {
				t_notify = rdtsc_now();
				if ((int)cqe.res < 0) {
					fprintf(stderr, "io_uring poll CQE error: %s\n",
						strerror(-(int)cqe.res));
					ok = 0;
				} else {
					ok = recv_exact_blocking(fd, buf, total, NULL,
								 &t_fetch,
								 &stat_recv) == 0;
				}
			}
		}
		if (!rx_round_end(sh, i, ok, t_notify, t_fetch,
				  ok ? 1 : 0, (uint32_t)total)) {
			failed = 1;
			break;
		}
	}
	if (failed)
		__atomic_store_n(&sh->receiver_error, 1, __ATOMIC_RELEASE);
	rx_save_stats(sh, &p0, stat_recv, stat_wait);
	if (have_ring)
		uring_min_exit(&ring);
	if (epfd >= 0)
		close(epfd);
	free(buf);
	return failed ? 1 : 0;
}

static const struct bench_ops uring_ops = {
	.name = "uring",
	.allow_spin = true,
	.allow_block = true,
	.allow_hold = false,
	.default_state = RX_BLOCK,
	.run_receiver = run_receiver,
};

int main(int argc, char **argv)
{
	return bench_main(&uring_ops, argc, argv);
}
