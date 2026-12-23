/*
 * bench_uintr.c - TCP readiness notification benchmark: Intel UINTR
 * (SIOCUINTR).
 *
 * Build with -muintr -mgeneral-regs-only (see Makefile) so the UINTR handler
 * never touches floating-point/SIMD state.
 *
 * On UINTR-unavailable hosts (no kernel.uintr_mode sysctl or no hardware
 * support) the benchmark exits with EXIT_SKIP (77) so scripts can continue.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <x86gprintrin.h>

#include "bench_common.h"

#ifndef SIOCUINTR
#define SIOCUINTR	(0x89E0 + 2)
#endif

#ifndef __NR_uintr_register_handler
#define __NR_uintr_register_handler	471
#define __NR_uintr_unregister_handler	472
#define __NR_uintr_vector_fd		473
#define __NR_uintr_register_sender	474
#define __NR_uintr_unregister_sender	475
#define __NR_uintr_wait			476
#define __NR_uintr_register_self	477
#define __NR_uintr_alt_stack		478
#define __NR_uintr_ipi_fd		479
#endif

#define uintr_register_handler(handler, flags) \
	syscall(__NR_uintr_register_handler, handler, flags)
#define uintr_unregister_handler(flags) \
	syscall(__NR_uintr_unregister_handler, flags)
#define uintr_vector_fd(vector, flags) \
	syscall(__NR_uintr_vector_fd, vector, flags)
#define sys_uintr_wait(usec, flags) \
	syscall(__NR_uintr_wait, usec, flags)

struct sock_uintr_bind {
	int		pid;
	unsigned int	uvec;
};

#define UVEC_TCP	1
#define UINTR_WAIT_INDEFINITE	(~0ULL)
#ifndef UINTR_HANDLER_FLAG_WAITING_RECEIVER
#define UINTR_HANDLER_FLAG_WAITING_RECEIVER	0x1000
#endif

static void __attribute__((interrupt)) uintr_handler(struct __uintr_frame *frame,
						     unsigned long long vector)
{
	(void)frame;
	if (vector != UVEC_TCP) {
		if (g_sh)
			__atomic_add_fetch(&g_sh->handler_unexpected, 1,
					   __ATOMIC_RELAXED);
		return;
	}
	record_notify();
}

/*
 * Returns 0 on success, 2 if UINTR is unavailable (skip), 1 on error.
 */
static int setup_uintr(int fd, int *uvec_fd_out, unsigned int handler_flags)
{
	int mode, vfd, saved;

	mode = read_uintr_mode_sysctl();
	if (mode != 1) {
		fprintf(stderr, "[SKIP] kernel.uintr_mode is %d (missing sysctl or not enabled)\n",
			mode);
		return 2;
	}

	if (uintr_register_handler(uintr_handler, handler_flags) < 0) {
		saved = errno;
		fprintf(stderr, "[SKIP] uintr_register_handler: %s\n", strerror(saved));
		return (saved == ENOSYS || saved == EINVAL ||
			saved == EOPNOTSUPP) ? 2 : 1;
	}

	vfd = (int)uintr_vector_fd(UVEC_TCP, 0);
	if (vfd < 0) {
		saved = errno;
		uintr_unregister_handler(0);
		fprintf(stderr, "[SKIP] uintr_vector_fd(%d): %s\n", UVEC_TCP,
			strerror(saved));
		return (saved == ENOSYS || saved == EINVAL ||
			saved == EOPNOTSUPP) ? 2 : 1;
	}

	struct sock_uintr_bind b = { .pid = getpid(), .uvec = UVEC_TCP };

	if (ioctl(fd, SIOCUINTR, &b) < 0) {
		saved = errno;
		close(vfd);
		uintr_unregister_handler(0);
		fprintf(stderr, "[SKIP] SIOCUINTR bind: %s\n", strerror(saved));
		return (saved == ENOSYS || saved == EOPNOTSUPP) ? 2 : 1;
	}

	*uvec_fd_out = vfd;
	return 0;
}

static void teardown_uintr(int fd, int uvec_fd)
{
	struct sock_uintr_bind unbind = { .pid = 0, .uvec = 0 };

	ioctl(fd, SIOCUINTR, &unbind);
	if (uvec_fd >= 0)
		close(uvec_fd);
	uintr_unregister_handler(0);
}

static int run_receiver(int fd, const struct cfg *cfg, struct shm *sh)
{
	size_t total = (size_t)cfg->payload * (size_t)cfg->burst;
	struct proc_stat p0;
	uint64_t stat_recv = 0, stat_wait = 0;
	char *buf;
	int uvec_fd = -1;
	int have_uintr = 0, failed = 0;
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
	{
		unsigned int hflags = (cfg->state == RX_BLOCK) ?
			UINTR_HANDLER_FLAG_WAITING_RECEIVER : 0;
		int r = setup_uintr(fd, &uvec_fd, hflags);

		if (r == 2) {
			free(buf);
			return EXIT_SKIP;
		}
		if (r != 0) {
			failed = 1;
			goto out;
		}
		have_uintr = 1;
		_stui();
	}
	proc_stat_get(&p0);

	for (i = 0; i < cfg->rounds; i++) {
		bool hold = cfg->hold && cfg->burst > 1;
		uint64_t t_notify = 0, t_fetch = 0;
		uint32_t notif_count = 0;
		int ok = 1;

		if (hold)
			_clui();
		rx_round_begin(sh, i);

		if (hold) {
			if (wait_ge(&sh->burst_sent, i + 1, "burst_sent") < 0) {
				ok = 0;
			} else {
				_stui();
				if (spin_wait_notified(sh, "uintr") < 0)
					ok = 0;
			}
		} else if (cfg->state == RX_SPIN) {
			if (spin_wait_notified(sh, "uintr") < 0)
				ok = 0;
		} else {
			/*
			 * Indefinite blocking wait (same variant exercised
			 * by selftests/uintr/syscall_wait_indefinite.c).
			 * Hold CLUI across the user-space check and the
			 * syscall so a notification arriving in that window
			 * cannot run its handler and then let us sleep.
			 */
			long ret;

			_clui();
			if (!__atomic_load_n(&sh->notified, __ATOMIC_ACQUIRE)) {
				ret = sys_uintr_wait(UINTR_WAIT_INDEFINITE, 0);
				stat_wait++;
				_stui();
				if (ret == -1 && errno == EINTR) {
					if (spin_wait_notified(sh, "uintr") < 0)
						ok = 0;
				} else {
					if (ret < 0)
						fprintf(stderr,
							"uintr_wait: %s\n",
							strerror(errno));
					else
						fprintf(stderr,
							"uintr_wait: unexpected return %ld\n",
							ret);
					ok = 0;
				}
			} else {
				_stui();
			}
		}

		if (ok) {
			t_notify = sh->t_notify[i];
			if (recv_exact_blocking(fd, buf, total, NULL, &t_fetch,
						&stat_recv) < 0)
				ok = 0;
		}
		if (ok && cfg->burst > 1 && !hold)
			quiesce_notifications(sh);
		if (ok)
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
	if (have_uintr)
		teardown_uintr(fd, uvec_fd);
	free(buf);
	return failed ? 1 : 0;
}

static const struct bench_ops uintr_ops = {
	.name = "uintr",
	.allow_spin = true,
	.allow_block = true,
	.allow_hold = true,
	.default_state = RX_SPIN,
	.run_receiver = run_receiver,
};

int main(int argc, char **argv)
{
	return bench_main(&uintr_ops, argc, argv);
}
