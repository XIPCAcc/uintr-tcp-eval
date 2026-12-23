/*
 * bench_tput.c - sustained TCP throughput benchmark for one notification
 * mechanism, selected at compile time:
 *   -DTPUT_EPOLL, -DTPUT_SIGIO, -DTPUT_UINTR, -DTPUT_URING,
 *   or -DTPUT_RECV (pure blocking recv sleep-wait control)
 *
 * The sender streams a fixed number of bytes over one TCP connection as fast
 * as the kernel accepts them. The receiver drains the socket in nonblocking
 * mode. In block state SIGIO/UINTR/io_uring wait with epoll_wait(); in spin
 * state they use their own notification path: io_uring CQE polling or the
 * SIGIO/UINTR handler flag. Both processes count syscalls, notifications,
 * CPU time and wall time.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(TPUT_UINTR)
#include <x86gprintrin.h>
#endif
#if defined(TPUT_URING)
#include "uring_min.h"
#endif

#include "bench_common.h"

#if !defined(TPUT_EPOLL) && !defined(TPUT_SIGIO) && \
    !defined(TPUT_UINTR) && !defined(TPUT_URING) && !defined(TPUT_RECV)
#error "select one of TPUT_EPOLL, TPUT_SIGIO, TPUT_UINTR, TPUT_URING, TPUT_RECV"
#endif

struct tput_shm {
	int	ready;
	int	start;
	int	done;
	int	error;
	int	notify_flag;
	uint64_t rx_bytes;
	uint64_t rx_recv_calls;
	uint64_t rx_wait_calls;
	uint64_t rx_notify_count;
	uint64_t rx_utime_us;
	uint64_t rx_stime_us;
	uint64_t rx_vol_ctx;
	uint64_t rx_nonvol_ctx;
	uint64_t rx_elapsed_cycles;
	uint64_t tx_elapsed_cycles;
};

struct tput_cfg {
	const char	*mode_name;
	enum rx_state	state;
	int		payload;
	uint64_t	total_bytes;
	int		sigio_standard;
	int		tx_cpu;
	int		rx_cpu;
	int		noise;
	int		noise_cpu;
	int		timeout_ms;
};

static struct tput_shm *g_tput;
#if defined(TPUT_EPOLL)
static void *g_tput_unused __attribute__((unused)) = &g_tput;
#endif

#if defined(TPUT_SIGIO)
static void sigio_handler(int sig, siginfo_t *si, void *ucontext)
{
	(void)sig;
	(void)si;
	(void)ucontext;
	__atomic_add_fetch(&g_tput->rx_notify_count, 1, __ATOMIC_RELAXED);
	__atomic_store_n(&g_tput->notify_flag, 1, __ATOMIC_RELEASE);
}
#endif

#if defined(TPUT_UINTR)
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
		if (g_tput)
			__atomic_add_fetch(&g_tput->error, 1, __ATOMIC_RELAXED);
		return;
	}
	__atomic_add_fetch(&g_tput->rx_notify_count, 1, __ATOMIC_RELAXED);
	__atomic_store_n(&g_tput->notify_flag, 1, __ATOMIC_RELEASE);
}

static int setup_uintr(int fd, int *uvec_fd_out, unsigned int handler_flags)
{
	int mode, vfd, saved;
	struct sock_uintr_bind b = { .pid = getpid(), .uvec = UVEC_TCP };

	mode = read_uintr_mode_sysctl();
	if (mode != 1) {
		fprintf(stderr, "[SKIP] kernel.uintr_mode is %d\n", mode);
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
		fprintf(stderr, "[SKIP] uintr_vector_fd: %s\n", strerror(saved));
		return (saved == ENOSYS || saved == EINVAL ||
			saved == EOPNOTSUPP) ? 2 : 1;
	}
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
#endif

static int __attribute__((unused)) set_nonblocking(int fd)
{
	int fl = fcntl(fd, F_GETFL);

	if (fl < 0)
		return -1;
	return fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

#if defined(TPUT_SIGIO)
static int setup_sigio(int fd, int use_standard, sigset_t *sigset, int *signo)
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
		if (fcntl(fd, F_SETOWN, getpid()) < 0) {
			perror("fcntl F_SETOWN");
			return -1;
		}
	}
	if (!use_standard && fcntl(fd, F_SETSIG, sig) < 0) {
		perror("fcntl F_SETSIG");
		return -1;
	}
	fl = fcntl(fd, F_GETFL);
	if (fl < 0 || fcntl(fd, F_SETFL, fl | O_ASYNC) < 0) {
		perror("fcntl O_ASYNC");
		return -1;
	}
	return 0;
}
#endif

#if !defined(TPUT_EPOLL) && !defined(TPUT_URING)
static int __attribute__((unused))
wait_for_notification(struct tput_shm *sh, const struct tput_cfg *cfg,
				 uint64_t deadline, uint64_t *wait_calls)
{
	if (cfg->state == RX_SPIN) {
		while (!__atomic_load_n(&sh->notify_flag, __ATOMIC_ACQUIRE)) {
			if (rdtsc_now() > deadline)
				return -1;
			cpu_relax();
		}
		__atomic_store_n(&sh->notify_flag, 0, __ATOMIC_RELEASE);
		return 0;
	}

#if defined(TPUT_SIGIO)
	{
		sigset_t sigset, oldmask;
		int sig = cfg->sigio_standard ? SIGIO : (SIGRTMIN + 1);

		sigemptyset(&sigset);
		sigaddset(&sigset, sig);
		if (sigprocmask(SIG_BLOCK, &sigset, &oldmask) < 0)
			return -1;
		while (!__atomic_load_n(&sh->notify_flag, __ATOMIC_ACQUIRE)) {
			if (rdtsc_now() > deadline) {
				sigprocmask(SIG_SETMASK, &oldmask, NULL);
				return -1;
			}
			if (sigsuspend(&oldmask) < 0 && errno != EINTR) {
				sigprocmask(SIG_SETMASK, &oldmask, NULL);
				return -1;
			}
			(*wait_calls)++;
		}
		sigprocmask(SIG_SETMASK, &oldmask, NULL);
		__atomic_store_n(&sh->notify_flag, 0, __ATOMIC_RELEASE);
		return 0;
	}
#elif defined(TPUT_UINTR)
	{
		long ret;

		_clui();
		if (!__atomic_load_n(&sh->notify_flag, __ATOMIC_ACQUIRE)) {
			ret = sys_uintr_wait(UINTR_WAIT_INDEFINITE, 0);
			(*wait_calls)++;
			_stui();
			if (ret < 0 && errno == EINTR) {
				while (!__atomic_load_n(&sh->notify_flag,
							 __ATOMIC_ACQUIRE)) {
					if (rdtsc_now() > deadline)
						return -1;
					cpu_relax();
				}
			} else if (ret < 0) {
				return -1;
			}
		} else {
			_stui();
		}
		__atomic_store_n(&sh->notify_flag, 0, __ATOMIC_RELEASE);
		return 0;
	}
#endif
}
#endif

static int run_receiver(int fd, const struct tput_cfg *cfg, struct tput_shm *sh)
{
	size_t payload = (size_t)cfg->payload;
	char *buf;
	struct proc_stat p0, p1;
	uint64_t bytes = 0, recv_calls = 0, wait_calls = 0;
	uint64_t t0, t1, deadline;
	int epfd __attribute__((unused)) = -1;
#if defined(TPUT_URING)
	struct uring_min ring;
	int have_uring = 0;
#endif
	int failed = 0;

	(void)deadline;

	buf = malloc(payload);
	if (!buf) {
		perror("malloc");
		return 1;
	}

#if !defined(TPUT_RECV)
	if (set_nonblocking(fd) < 0) {
		perror("set_nonblocking");
		free(buf);
		return 1;
	}
#endif

#if defined(TPUT_EPOLL)
	epfd = epoll_reader_create(fd);
	if (epfd < 0) {
		perror("epoll_reader_create");
		free(buf);
		return 1;
	}
#elif defined(TPUT_SIGIO)
	sigset_t sigset;
	int sig = 0, have_sigio = 0;

	if (cfg->state == RX_BLOCK) {
		epfd = epoll_reader_create(fd);
		if (epfd < 0) {
			perror("epoll_reader_create");
			free(buf);
			return 1;
		}
	} else {
		if (setup_sigio(fd, cfg->sigio_standard, &sigset, &sig) < 0) {
			free(buf);
			return 1;
		}
		have_sigio = 1;
	}
#elif defined(TPUT_UINTR)
	int uvec_fd = -1, have_uintr = 0;
	if (cfg->state == RX_BLOCK) {
		epfd = epoll_reader_create(fd);
		if (epfd < 0) {
			perror("epoll_reader_create");
			free(buf);
			return 1;
		}
	} else {
		unsigned int hflags = 0;
		int r = setup_uintr(fd, &uvec_fd, hflags);

		if (r == 2) {
			__atomic_store_n(&sh->error, 2, __ATOMIC_RELEASE);
			free(buf);
			return EXIT_SKIP;
		}
		if (r != 0) {
			free(buf);
			return 1;
		}
		have_uintr = 1;
		_stui();
	}
#elif defined(TPUT_URING)
	if (cfg->state == RX_BLOCK) {
		epfd = epoll_reader_create(fd);
		if (epfd < 0) {
			perror("epoll_reader_create");
			free(buf);
			return 1;
		}
	} else {
		int r = uring_min_init(&ring, 16);

		if (r < 0) {
			fprintf(stderr, "[SKIP] io_uring_setup: %s\n",
				strerror(-r));
			__atomic_store_n(&sh->error, 2, __ATOMIC_RELEASE);
			free(buf);
			return EXIT_SKIP;
		}
		have_uring = 1;
	}
#endif

	__atomic_store_n(&sh->ready, 1, __ATOMIC_RELEASE);
	{
		uint64_t start_deadline = rdtsc_now() + g_timeout_cycles;

		while (!__atomic_load_n(&sh->start, __ATOMIC_ACQUIRE)) {
			if (rdtsc_now() > start_deadline) {
				failed = 1;
				break;
			}
			cpu_relax();
		}
	}
	deadline = rdtsc_now() + g_timeout_cycles;
	t0 = rdtsc_now();
	proc_stat_get(&p0);

#if defined(TPUT_RECV)
	while (!failed && bytes < cfg->total_bytes) {
		size_t want = payload;
		size_t left = (size_t)(cfg->total_bytes - bytes);
		ssize_t n;

		if (want > left)
			want = left;
		n = recv(fd, buf, want, 0);
		recv_calls++;
		if (n > 0) {
			bytes += (uint64_t)n;
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		if (n == 0) {
			fprintf(stderr, "receiver: peer closed at %llu/%llu bytes\n",
				(unsigned long long)bytes,
				(unsigned long long)cfg->total_bytes);
			failed = 1;
			break;
		}
		fprintf(stderr, "receiver: recv: %s\n", strerror(errno));
		failed = 1;
		break;
	}
#else
	while (!failed && bytes < cfg->total_bytes) {
		ssize_t n;

		__atomic_store_n(&sh->notify_flag, 0, __ATOMIC_RELAXED);
		for (;;) {
			size_t want = payload;
			size_t left = (size_t)(cfg->total_bytes - bytes);

			if (want > left)
				want = left;
			n = recv(fd, buf, want, 0);
			recv_calls++;
			if (n > 0) {
				bytes += (uint64_t)n;
				if (bytes >= cfg->total_bytes)
					break;
				continue;
			}
			if (n < 0 && (errno == EINTR))
				continue;
			if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
				break;
			if (n == 0) {
				fprintf(stderr, "receiver: peer closed at %llu/%llu bytes\n",
					(unsigned long long)bytes,
					(unsigned long long)cfg->total_bytes);
				failed = 1;
				break;
			}
			fprintf(stderr, "receiver: recv: %s\n", strerror(errno));
			failed = 1;
			break;
		}
		if (failed || bytes >= cfg->total_bytes)
			break;
		deadline = rdtsc_now() + g_timeout_cycles;

#if defined(TPUT_EPOLL)
		{
			int n = epoll_reader_wait(epfd, cfg->timeout_ms);

			wait_calls++;
			if (n <= 0) {
				fprintf(stderr, "epoll_wait: %s\n",
					n == 0 ? "timeout" : strerror(errno));
				failed = 1;
				break;
			}
			__atomic_add_fetch(&sh->rx_notify_count, 1, __ATOMIC_RELAXED);
		}
#else
# if defined(TPUT_SIGIO) || defined(TPUT_UINTR) || defined(TPUT_URING)
		if (cfg->state == RX_BLOCK) {
			int n = epoll_reader_wait(epfd, cfg->timeout_ms);

			wait_calls++;
			if (n <= 0) {
				fprintf(stderr, "epoll_wait: %s\n",
					n == 0 ? "timeout" : strerror(errno));
				failed = 1;
				break;
			}
			__atomic_add_fetch(&sh->rx_notify_count, 1,
					   __ATOMIC_RELAXED);
		} else {
#  if defined(TPUT_URING)
			{
				struct io_uring_cqe cqe;
				int ret;

				uring_min_prep_poll_in(&ring, fd,
						       (uint64_t)bytes);
				wait_calls++;
				ret = uring_min_submit(&ring, 1);
				if (ret < 0) {
					fprintf(stderr,
						"io_uring submit: %s\n",
						strerror(-ret));
					failed = 1;
					break;
				}
				while (!uring_min_peek_cqe(&ring, &cqe)) {
					if (rdtsc_now() > deadline) {
						fprintf(stderr,
							"io_uring spin timeout\n");
						failed = 1;
						break;
					}
					cpu_relax();
				}
				if (failed)
					break;
				if (cqe.res < 0) {
					fprintf(stderr,
						"io_uring CQE error: %s\n",
						strerror(-(int)cqe.res));
					failed = 1;
					break;
				}
				__atomic_add_fetch(&sh->rx_notify_count, 1,
						   __ATOMIC_RELAXED);
			}
#  else
			if (wait_for_notification(sh, cfg, deadline,
						  &wait_calls) < 0) {
				fprintf(stderr,
					"timeout waiting for notification at %llu bytes\n",
					(unsigned long long)bytes);
				failed = 1;
				break;
			}
#  endif
		}
# endif
#endif
	}
#endif
	t1 = rdtsc_now();
	proc_stat_get(&p1);

	__atomic_store_n(&sh->rx_bytes, bytes, __ATOMIC_RELEASE);
	__atomic_store_n(&sh->rx_recv_calls, recv_calls, __ATOMIC_RELEASE);
	__atomic_store_n(&sh->rx_wait_calls, wait_calls, __ATOMIC_RELEASE);
	__atomic_store_n(&sh->rx_notify_count,
			 __atomic_load_n(&sh->rx_notify_count, __ATOMIC_RELAXED),
			 __ATOMIC_RELEASE);
	__atomic_store_n(&sh->rx_elapsed_cycles, t1 - t0, __ATOMIC_RELEASE);
	__atomic_store_n(&sh->rx_utime_us, p1.utime_us - p0.utime_us, __ATOMIC_RELEASE);
	__atomic_store_n(&sh->rx_stime_us, p1.stime_us - p0.stime_us, __ATOMIC_RELEASE);
	__atomic_store_n(&sh->rx_vol_ctx, p1.vol_ctx - p0.vol_ctx, __ATOMIC_RELEASE);
	__atomic_store_n(&sh->rx_nonvol_ctx, p1.nonvol_ctx - p0.nonvol_ctx, __ATOMIC_RELEASE);
	if (failed)
		__atomic_store_n(&sh->error, 1, __ATOMIC_RELEASE);
	__atomic_store_n(&sh->done, 1, __ATOMIC_RELEASE);

	if (epfd >= 0)
		close(epfd);
#if defined(TPUT_SIGIO)
	if (have_sigio) {
		int fl = fcntl(fd, F_GETFL);

		if (fl >= 0)
			fcntl(fd, F_SETFL, fl & ~O_ASYNC);
	}
#elif defined(TPUT_UINTR)
	if (have_uintr)
		teardown_uintr(fd, uvec_fd);
#elif defined(TPUT_URING)
	if (have_uring)
		uring_min_exit(&ring);
#endif
	free(buf);
	return failed ? 1 : 0;
}

static void usage(const char *prog)
{
	fprintf(stderr,
"Usage: %s [options] (mechanism: %s)\n"
"  --state <auto|spin|block>  receiver waiting state\n"
"  --payload N       bytes per message (default 64)\n"
"  --bytes N         total bytes to stream (default 33554432)\n"
"  --sigio-standard  use plain SIGIO instead of real-time signal\n"
"  --tx-cpu N        CPU for sender\n"
"  --rx-cpu N        CPU for receiver\n"
"  --noise N         number of CPU-bound noise children\n"
"  --noise-cpu N     CPU for noise children\n"
"  --timeout-ms N    wait timeout in ms\n"
"  -h, --help        show help\n",
		prog,
#if defined(TPUT_EPOLL)
		"epoll"
#elif defined(TPUT_SIGIO)
		"sigio"
#elif defined(TPUT_URING)
		"uring"
#elif defined(TPUT_RECV)
		"recv"
#else
		"uintr"
#endif
	);
}

static int parse_args(int argc, char **argv, struct tput_cfg *c)
{
	int i;

	memset(c, 0, sizeof(*c));
#if defined(TPUT_EPOLL)
	c->mode_name = "epoll";
	c->state = RX_BLOCK;
#elif defined(TPUT_SIGIO)
	c->mode_name = "sigio";
	c->state = RX_SPIN;
#elif defined(TPUT_URING)
	c->mode_name = "uring";
	c->state = RX_BLOCK;
#elif defined(TPUT_RECV)
	c->mode_name = "recv";
	c->state = RX_BLOCK;
#else
	c->mode_name = "uintr";
	c->state = RX_SPIN;
#endif
	c->payload = 64;
	c->total_bytes = 32ULL << 20;
	c->tx_cpu = -1;
	c->rx_cpu = -1;
	c->noise_cpu = -1;
	c->timeout_ms = 5000;

	for (i = 1; i < argc; i++) {
		const char *a = argv[i];

		if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
			usage(argv[0]);
			exit(0);
		} else if (!strcmp(a, "--state") && i + 1 < argc) {
			const char *s = argv[++i];

			if (!strcmp(s, "spin"))
				c->state = RX_SPIN;
			else if (!strcmp(s, "block"))
				c->state = RX_BLOCK;
			else if (!strcmp(s, "auto"))
				c->state = (enum rx_state)-1;
			else {
				fprintf(stderr, "unknown state: %s\n", s);
				return -1;
			}
		} else if (!strcmp(a, "--payload") && i + 1 < argc) {
			c->payload = atoi(argv[++i]);
		} else if (!strcmp(a, "--bytes") && i + 1 < argc) {
			c->total_bytes = strtoull(argv[++i], NULL, 0);
		} else if (!strcmp(a, "--sigio-standard")) {
			c->sigio_standard = 1;
		} else if (!strcmp(a, "--tx-cpu") && i + 1 < argc) {
			c->tx_cpu = atoi(argv[++i]);
		} else if (!strcmp(a, "--rx-cpu") && i + 1 < argc) {
			c->rx_cpu = atoi(argv[++i]);
		} else if (!strcmp(a, "--noise") && i + 1 < argc) {
			c->noise = atoi(argv[++i]);
		} else if (!strcmp(a, "--noise-cpu") && i + 1 < argc) {
			c->noise_cpu = atoi(argv[++i]);
		} else if (!strcmp(a, "--timeout-ms") && i + 1 < argc) {
			c->timeout_ms = atoi(argv[++i]);
		} else {
			fprintf(stderr, "invalid option: %s\n", a);
			usage(argv[0]);
			return -1;
		}
	}
	if (c->state == (enum rx_state)-1) {
#if defined(TPUT_EPOLL) || defined(TPUT_URING) || defined(TPUT_RECV)
		c->state = RX_BLOCK;
#else
		c->state = RX_SPIN;
#endif
	}
#if defined(TPUT_EPOLL) || defined(TPUT_RECV)
	if (c->state != RX_BLOCK) {
		fprintf(stderr, "%s only supports --state block\n",
			c->mode_name);
		return -1;
	}
#endif
	if (c->payload <= 0 || c->payload > (1 << 20)) {
		fprintf(stderr, "invalid payload\n");
		return -1;
	}
	if (c->total_bytes == 0) {
		fprintf(stderr, "bytes must be > 0\n");
		return -1;
	}
	if (c->timeout_ms <= 0)
		c->timeout_ms = 5000;
	if (c->noise < 0 || c->noise > MAX_NOISE) {
		fprintf(stderr, "noise must be in 0..%d\n", MAX_NOISE);
		return -1;
	}
	return 0;
}

static pid_t g_noise_pids[MAX_NOISE];
static int g_noise_count;

static int spawn_noise_tput(const struct tput_cfg *cfg)
{
	int i;

	if (cfg->noise <= 0)
		return 0;
	for (i = 0; i < cfg->noise; i++) {
		pid_t p = fork();

		if (p == 0) {
			pin_cpu(cfg->noise_cpu);
			for (;;)
				cpu_relax();
		}
		if (p < 0) {
			for (int j = 0; j < i; j++)
				kill(g_noise_pids[j], SIGKILL);
			g_noise_count = 0;
			return -1;
		}
		g_noise_pids[g_noise_count++] = p;
	}
	return 0;
}

static void kill_noise_tput(void)
{
	int i;

	for (i = 0; i < g_noise_count; i++) {
		kill(g_noise_pids[i], SIGKILL);
		waitpid(g_noise_pids[i], NULL, 0);
	}
	g_noise_count = 0;
}

int main(int argc, char **argv)
{
	struct tput_cfg cfg;
	struct tput_shm *sh;
	int lfd = -1, cfd = -1;
	unsigned short port = 0;
	pid_t pid = -1;
	int status = 0, first_cpu = 0, second_cpu = 1;
	int rc = 1;
	char *tx_buf;
	uint64_t tx_sent = 0, tx_send_calls = 0;
	uint64_t t_tx0, t_tx1;
	struct proc_stat tp0, tp1;
	uint64_t rx_elapsed_ns, tx_elapsed_ns;
	uint64_t rx_ms_i, rx_ms_f, tx_ms_i, tx_ms_f;
	uint64_t rx_mib_x100, rx_msg_s, tx_mib_x100, tx_msg_s;
	uint64_t messages;

	if (parse_args(argc, argv, &cfg) < 0)
		return 1;

	signal(SIGPIPE, SIG_IGN);
	calibrate_tsc();
	g_timeout_cycles = (uint64_t)cfg.timeout_ms * 1000ULL * cyc_per_us;

	if (cfg.tx_cpu < 0 || cfg.rx_cpu < 0) {
		if (get_allowed_cpus(&first_cpu, &second_cpu) < 0) {
			fprintf(stderr, "cannot determine allowed CPUs\n");
			return 1;
		}
		if (cfg.tx_cpu < 0)
			cfg.tx_cpu = first_cpu;
		if (cfg.rx_cpu < 0)
			cfg.rx_cpu = second_cpu;
	}
	if (cfg.noise_cpu < 0)
		cfg.noise_cpu = cfg.rx_cpu;

	sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE,
		  MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (sh == MAP_FAILED) {
		perror("mmap");
		return 1;
	}
	memset(sh, 0, sizeof(*sh));
	g_tput = sh;

	tx_buf = malloc((size_t)cfg.payload);
	if (!tx_buf) {
		perror("malloc");
		munmap(sh, sizeof(*sh));
		return 1;
	}
	for (int i = 0; i < cfg.payload; i++)
		tx_buf[i] = (char)('A' + (i % 26));

	lfd = make_listener(&port);
	if (lfd < 0) {
		free(tx_buf);
		munmap(sh, sizeof(*sh));
		return 1;
	}
	if (cfg.noise > 0 && spawn_noise_tput(&cfg) < 0) {
		close(lfd);
		free(tx_buf);
		munmap(sh, sizeof(*sh));
		return 1;
	}

	printf("=== bench_tput_%s ===\n", cfg.mode_name);
	printf("mode=%s state=%s payload=%d bytes=%llu tx_cpu=%d rx_cpu=%d "
	       "noise=%d noise_cpu=%d\n",
	       cfg.mode_name, cfg.state == RX_SPIN ? "spin" : "block",
	       cfg.payload, (unsigned long long)cfg.total_bytes,
	       cfg.tx_cpu, cfg.rx_cpu, cfg.noise, cfg.noise_cpu);
	fflush(NULL);

	pid = fork();
	if (pid < 0) {
		perror("fork");
		close(lfd);
		free(tx_buf);
		munmap(sh, sizeof(*sh));
		return 1;
	}
	if (pid == 0) {
		int rfd;

		if (pin_cpu(cfg.rx_cpu) < 0)
			_exit(1);
		rfd = accept(lfd, NULL, NULL);
		if (rfd < 0) {
			perror("accept");
			_exit(1);
		}
		close(lfd);
		set_nodelay(rfd);
		rc = run_receiver(rfd, &cfg, sh);
		close(rfd);
		fflush(NULL);
		_exit(rc);
	}

	close(lfd);
	if (pin_cpu(cfg.tx_cpu) < 0) {
		kill(pid, SIGKILL);
		waitpid(pid, NULL, 0);
		free(tx_buf);
		munmap(sh, sizeof(*sh));
		return 1;
	}
	cfd = connect_client(port);
	if (cfd < 0) {
		kill(pid, SIGKILL);
		waitpid(pid, NULL, 0);
		free(tx_buf);
		munmap(sh, sizeof(*sh));
		return 1;
	}
	set_nodelay(cfd);
	while (!__atomic_load_n(&sh->ready, __ATOMIC_ACQUIRE))
		cpu_relax();
	__atomic_store_n(&sh->start, 1, __ATOMIC_RELEASE);

	proc_stat_get(&tp0);
	t_tx0 = rdtsc_now();
	while (tx_sent < cfg.total_bytes) {
		size_t want = (size_t)cfg.payload;
		ssize_t n;

		if ((uint64_t)want > cfg.total_bytes - tx_sent)
			want = (size_t)(cfg.total_bytes - tx_sent);
		n = send(cfd, tx_buf, want, 0);
		tx_send_calls++;
		if (n < 0) {
			if (errno == EINTR)
				continue;
			perror("sender: send");
			break;
		}
		tx_sent += (uint64_t)n;
	}
	t_tx1 = rdtsc_now();
	proc_stat_get(&tp1);
	__atomic_store_n(&sh->tx_elapsed_cycles, t_tx1 - t_tx0, __ATOMIC_RELEASE);

	/* Wait for receiver to drain all bytes before closing. */
	while (!__atomic_load_n(&sh->done, __ATOMIC_ACQUIRE)) {
		if (rdtsc_now() > t_tx1 + g_timeout_cycles) {
			if (!__atomic_load_n(&sh->error, __ATOMIC_ACQUIRE))
				fprintf(stderr, "timeout waiting for receiver done\n");
			break;
		}
		cpu_relax();
	}
	close(cfd);
	waitpid(pid, &status, 0);

	rc = 1;
	if (__atomic_load_n(&sh->error, __ATOMIC_ACQUIRE) == 2) {
		printf("[SKIP] mode %s unavailable on this host\n", cfg.mode_name);
		rc = EXIT_SKIP;
		goto out;
	}
	if (tx_sent != cfg.total_bytes ||
	    __atomic_load_n(&sh->rx_bytes, __ATOMIC_ACQUIRE) != cfg.total_bytes ||
	    !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		fprintf(stderr, "throughput failed: tx_sent=%llu rx_bytes=%llu status=0x%x\n",
			(unsigned long long)tx_sent,
			(unsigned long long)__atomic_load_n(&sh->rx_bytes, __ATOMIC_ACQUIRE),
			status);
		goto out;
	}

	rx_elapsed_ns = cycles_to_ns(__atomic_load_n(&sh->rx_elapsed_cycles,
						      __ATOMIC_ACQUIRE));
	tx_elapsed_ns = cycles_to_ns(__atomic_load_n(&sh->tx_elapsed_cycles,
						      __ATOMIC_ACQUIRE));
	rx_ms_i = rx_elapsed_ns / 1000000ULL;
	rx_ms_f = (rx_elapsed_ns % 1000000ULL) / 1000ULL;
	tx_ms_i = tx_elapsed_ns / 1000000ULL;
	tx_ms_f = (tx_elapsed_ns % 1000000ULL) / 1000ULL;
	messages = (cfg.total_bytes + cfg.payload - 1) / cfg.payload;
	rx_mib_x100 = (uint64_t)(((__uint128_t)cfg.total_bytes * 100000000000ULL) /
				 ((__uint128_t)(1ULL << 20) * rx_elapsed_ns));
	tx_mib_x100 = (uint64_t)(((__uint128_t)cfg.total_bytes * 100000000000ULL) /
				 ((__uint128_t)(1ULL << 20) * tx_elapsed_ns));
	rx_msg_s = (uint64_t)(((__uint128_t)messages * 1000000000ULL) /
			      rx_elapsed_ns);
	tx_msg_s = (uint64_t)(((__uint128_t)messages * 1000000000ULL) /
			      tx_elapsed_ns);

	printf("tx: send_calls=%llu wall_ms=%llu.%03llu throughput_MiB_s=%llu.%02llu "
	       "throughput_msg_s=%llu user_us=%llu sys_us=%llu\n",
	       (unsigned long long)tx_send_calls,
	       (unsigned long long)tx_ms_i, (unsigned long long)tx_ms_f,
	       (unsigned long long)(tx_mib_x100 / 100),
	       (unsigned long long)(tx_mib_x100 % 100),
	       (unsigned long long)tx_msg_s,
	       (unsigned long long)(tp1.utime_us - tp0.utime_us),
	       (unsigned long long)(tp1.stime_us - tp0.stime_us));
	printf("rx: recv_calls=%llu wait_calls=%llu notify_count=%llu "
	       "elapsed_ms=%llu.%03llu throughput_MiB_s=%llu.%02llu "
	       "throughput_msg_s=%llu user_us=%llu sys_us=%llu "
	       "vol_ctx=%llu nonvol_ctx=%llu\n",
	       (unsigned long long)__atomic_load_n(&sh->rx_recv_calls, __ATOMIC_ACQUIRE),
	       (unsigned long long)__atomic_load_n(&sh->rx_wait_calls, __ATOMIC_ACQUIRE),
	       (unsigned long long)__atomic_load_n(&sh->rx_notify_count, __ATOMIC_ACQUIRE),
	       (unsigned long long)rx_ms_i, (unsigned long long)rx_ms_f,
	       (unsigned long long)(rx_mib_x100 / 100),
	       (unsigned long long)(rx_mib_x100 % 100),
	       (unsigned long long)rx_msg_s,
	       (unsigned long long)__atomic_load_n(&sh->rx_utime_us, __ATOMIC_ACQUIRE),
	       (unsigned long long)__atomic_load_n(&sh->rx_stime_us, __ATOMIC_ACQUIRE),
	       (unsigned long long)__atomic_load_n(&sh->rx_vol_ctx, __ATOMIC_ACQUIRE),
	       (unsigned long long)__atomic_load_n(&sh->rx_nonvol_ctx, __ATOMIC_ACQUIRE));
	printf("result: OK bytes_received=%llu messages=%llu\n",
	       (unsigned long long)__atomic_load_n(&sh->rx_bytes, __ATOMIC_ACQUIRE),
	       (unsigned long long)messages);
	rc = 0;
out:
	kill_noise_tput();
	free(tx_buf);
	munmap(sh, sizeof(*sh));
	return rc;
}
