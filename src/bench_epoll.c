/*
 * bench_epoll.c - TCP readiness notification benchmark: epoll.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <unistd.h>

#include "bench_common.h"

static int run_receiver(int fd, const struct cfg *cfg, struct shm *sh)
{
	size_t total = (size_t)cfg->payload * (size_t)cfg->burst;
	struct proc_stat p0;
	uint64_t stat_recv = 0, stat_wait = 0;
	char *buf;
	int epfd = -1;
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

	rx_shm_init(sh);
	epfd = epoll_create1(0);
	if (epfd < 0) {
		perror("epoll_create1");
		failed = 1;
		goto out;
	}
	{
		struct epoll_event ev;

		memset(&ev, 0, sizeof(ev));
		ev.events = EPOLLIN;
		if (epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &ev) < 0) {
			perror("epoll_ctl");
			failed = 1;
			goto out;
		}
	}
	set_rcvtimeo(fd, cfg->timeout_ms);
	proc_stat_get(&p0);

	for (i = 0; i < cfg->rounds; i++) {
		struct epoll_event ev;
		uint64_t t_notify = 0, t_fetch = 0;
		int n, ok;

		rx_round_begin(sh, i);
		do {
			n = epoll_wait(epfd, &ev, 1, cfg->timeout_ms);
			stat_wait++;
		} while (n < 0 && errno == EINTR);
		if (n <= 0) {
			if (n == 0)
				fprintf(stderr, "epoll_wait: timeout\n");
			else
				fprintf(stderr, "epoll_wait: %s\n",
					strerror(errno));
			ok = 0;
		} else {
			t_notify = rdtsc_now();
			ok = recv_exact_blocking(fd, buf, total, NULL, &t_fetch,
						 &stat_recv) == 0;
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

out:
	if (epfd >= 0)
		close(epfd);
	free(buf);
	return failed ? 1 : 0;
}

static const struct bench_ops epoll_ops = {
	.name = "epoll",
	.allow_block = true,
	.default_state = RX_BLOCK,
	.run_receiver = run_receiver,
};

int main(int argc, char **argv)
{
	return bench_main(&epoll_ops, argc, argv);
}
