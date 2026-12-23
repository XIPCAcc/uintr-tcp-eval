/*
 * bench_sigio.c - TCP readiness notification benchmark: SIGIO (O_ASYNC).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "bench_common.h"

static void sigio_handler(int sig, siginfo_t *si, void *ucontext)
{
	(void)sig;
	(void)si;
	(void)ucontext;
	record_notify();
}

static int setup_sigio(int fd, bool use_standard, sigset_t *sigset, int *signo)
{
	struct sigaction sa;
	struct f_owner_ex owner;
	int sig, fl;

	sig = use_standard ? SIGIO : (SIGRTMIN + 1);
	*signo = sig;
	sigemptyset(sigset);
	sigaddset(sigset, sig);

	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = sigio_handler;
	sa.sa_flags = SA_SIGINFO | SA_RESTART;
	sigemptyset(&sa.sa_mask);
	if (sigaction(sig, &sa, NULL) < 0) {
		perror("sigaction");
		return -1;
	}

	memset(&owner, 0, sizeof(owner));
	owner.type = F_OWNER_TID;
	owner.pid = (pid_t)syscall(SYS_gettid);
	if (fcntl(fd, F_SETOWN_EX, &owner) < 0) {
		/* Fallback for older kernels that lack F_SETOWN_EX */
		if (fcntl(fd, F_SETOWN, getpid()) < 0) {
			perror("fcntl F_SETOWN");
			return -1;
		}
	}

	if (!use_standard) {
		if (fcntl(fd, F_SETSIG, sig) < 0) {
			perror("fcntl F_SETSIG");
			return -1;
		}
	}

	fl = fcntl(fd, F_GETFL);
	if (fl < 0 || fcntl(fd, F_SETFL, fl | O_ASYNC) < 0) {
		perror("fcntl O_ASYNC");
		return -1;
	}
	return 0;
}

static int run_receiver(int fd, const struct cfg *cfg, struct shm *sh)
{
	size_t total = (size_t)cfg->payload * (size_t)cfg->burst;
	struct proc_stat p0;
	sigset_t sigset;
	uint64_t stat_recv = 0, stat_wait = 0;
	char *buf;
	int sig = 0;
	int have_sigio = 0, failed = 0;
	int epfd = -1;
	bool epoll_block = cfg->state == RX_BLOCK;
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
	if (epoll_block) {
		epfd = epoll_reader_create(fd);
		if (epfd < 0) {
			perror("epoll_reader_create");
			failed = 1;
			goto out;
		}
	} else if (setup_sigio(fd, cfg->sigio_standard, &sigset, &sig) < 0) {
		failed = 1;
		goto out;
	} else {
		have_sigio = 1;
	}
	proc_stat_get(&p0);

	for (i = 0; i < cfg->rounds; i++) {
		bool hold = !epoll_block && cfg->hold && cfg->burst > 1;
		uint64_t t_notify = 0, t_fetch = 0;
		uint32_t notif_count = 0;
		int ok = 1;

		if (hold) {
			if (sigprocmask(SIG_BLOCK, &sigset, NULL) < 0) {
				perror("sigprocmask block");
				failed = 1;
				break;
			}
		}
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
				notif_count = 1;
			}
		} else if (hold) {
			if (wait_ge(&sh->burst_sent, i + 1, "burst_sent") < 0) {
				ok = 0;
			} else if (sigprocmask(SIG_UNBLOCK, &sigset, NULL) < 0) {
				perror("sigprocmask unblock");
				ok = 0;
			} else if (spin_wait_notified(sh, "sigio") < 0) {
				ok = 0;
			}
		} else if (spin_wait_notified(sh, "sigio") < 0) {
			ok = 0;
		}

		if (ok) {
			if (!epoll_block)
				t_notify = sh->t_notify[i];
			if (recv_exact_blocking(fd, buf, total, NULL, &t_fetch,
						&stat_recv) < 0)
				ok = 0;
		}
		if (ok && !epoll_block && cfg->burst > 1 && !hold)
			quiesce_notifications(sh);
		if (ok && !epoll_block)
			notif_count = (uint32_t)__atomic_load_n(
				&sh->handler_round_count, __ATOMIC_RELAXED);
		if (!rx_round_end(sh, i, ok, t_notify, t_fetch,
				  notif_count, (uint32_t)total)) {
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
	if (have_sigio) {
		/* Best effort: leave O_ASYNC disabled before returning */
		int fl = fcntl(fd, F_GETFL);

		if (fl >= 0)
			fcntl(fd, F_SETFL, fl & ~O_ASYNC);
	}
	free(buf);
	return failed ? 1 : 0;
}

static const struct bench_ops sigio_ops = {
	.name = "sigio",
	.allow_spin = true,
	.allow_block = true,
	.allow_hold = true,
	.default_state = RX_SPIN,
	.run_receiver = run_receiver,
};

int main(int argc, char **argv)
{
	return bench_main(&sigio_ops, argc, argv);
}
