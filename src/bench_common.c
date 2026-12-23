/*
 * bench_common.c - Shared harness for the TCP readiness-notification
 * benchmarks: TSC timing, sender/receiver coordination, socket helpers,
 * process statistics and per-round CSV/summary output.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "bench_common.h"

struct shm *g_sh;
int g_max_rounds;
uint64_t cyc_per_us;
uint64_t g_timeout_cycles;

static pid_t g_noise_pids[MAX_NOISE];
static int g_noise_count;

/* ------------------------------------------------------------------ */
/* Timing								*/
/* ------------------------------------------------------------------ */

void calibrate_tsc(void)
{
	struct timespec ts1, ts2;
	uint64_t c1, c2, ns;

	clock_gettime(CLOCK_MONOTONIC, &ts1);
	c1 = rdtsc_now();
	usleep(50000);
	c2 = rdtsc_now();
	clock_gettime(CLOCK_MONOTONIC, &ts2);

	ns = (uint64_t)(ts2.tv_sec - ts1.tv_sec) * 1000000000ULL +
	     (uint64_t)(ts2.tv_nsec - ts1.tv_nsec);
	if (!ns)
		ns = 1;
	cyc_per_us = (c2 - c1) * 1000ULL / ns;
	if (!cyc_per_us)
		cyc_per_us = 1;
}

/* ------------------------------------------------------------------ */
/* Synchronization							*/
/* ------------------------------------------------------------------ */

int wait_ge(int *p, int target, const char *what)
{
	uint64_t deadline = rdtsc_now() + g_timeout_cycles;
	unsigned int cnt = 0;

	while (__atomic_load_n(p, __ATOMIC_ACQUIRE) < target) {
		cpu_relax();
		if ((++cnt & 0x3ff) == 0 && rdtsc_now() > deadline) {
			fprintf(stderr, "timeout waiting for %s >= %d\n", what, target);
			return -1;
		}
	}
	return 0;
}

/*
 * Sender-side wait.  Returns -2 if the receiver has requested skip
 * (receiver_error == 2), -1 on timeout/other receiver error, 0 on success.
 */
int wait_ge_sender(struct shm *sh, int *p, int target, const char *what)
{
	uint64_t deadline = rdtsc_now() + g_timeout_cycles;
	unsigned int cnt = 0;

	while (__atomic_load_n(p, __ATOMIC_ACQUIRE) < target) {
		int err = __atomic_load_n(&sh->receiver_error, __ATOMIC_ACQUIRE);

		if (err == 2)
			return -2;
		if (err)
			return -1;
		cpu_relax();
		if ((++cnt & 0x3ff) == 0 && rdtsc_now() > deadline) {
			fprintf(stderr, "timeout waiting for %s >= %d\n", what, target);
			return -1;
		}
	}
	{
		int err = __atomic_load_n(&sh->receiver_error, __ATOMIC_ACQUIRE);

		if (err == 2)
			return -2;
		if (err)
			return -1;
	}
	return 0;
}

int spin_wait_notified(struct shm *sh, const char *what)
{
	uint64_t deadline = rdtsc_now() + g_timeout_cycles;
	unsigned int cnt = 0;

	while (!__atomic_load_n(&sh->notified, __ATOMIC_ACQUIRE)) {
		cpu_relax();
		if ((++cnt & 0x3ff) == 0 && rdtsc_now() > deadline) {
			fprintf(stderr, "timeout waiting for %s notification\n", what);
			return -1;
		}
	}
	return 0;
}

/*
 * Wait for in-flight notifications of a burst to finish arriving so that no
 * stale notification leaks into the next round.  Only used for burst
 * experiments without --hold (where multiple notifications may be generated
 * while the receiver is already draining the socket).
 */
void quiesce_notifications(struct shm *sh)
{
	uint64_t overall_deadline = rdtsc_now() + g_timeout_cycles;
	uint64_t last = __atomic_load_n(&sh->handler_total, __ATOMIC_ACQUIRE);
	uint64_t quiet_deadline = rdtsc_now() + 20ULL * cyc_per_us;
	unsigned int cnt = 0;

	for (;;) {
		uint64_t now = rdtsc_now();
		uint64_t cur;

		if (now > overall_deadline)
			break;
		cur = __atomic_load_n(&sh->handler_total, __ATOMIC_ACQUIRE);
		if (cur != last) {
			last = cur;
			quiet_deadline = now + 20ULL * cyc_per_us;
		} else if (now > quiet_deadline) {
			break;
		}
		if ((++cnt & 0xff) == 0)
			cpu_relax();
	}
}

void record_notify(void)
{
	struct shm *sh = g_sh;
	int r;

	if (!sh)
		return;
	r = sh->cur_round;
	if (r >= 0 && r < g_max_rounds) {
		if (!__atomic_load_n(&sh->notified, __ATOMIC_RELAXED)) {
			sh->t_notify[r] = rdtsc_now();
			__atomic_store_n(&sh->notified, 1, __ATOMIC_RELEASE);
		}
		__atomic_add_fetch(&sh->handler_round_count, 1, __ATOMIC_RELAXED);
	}
	__atomic_add_fetch(&sh->handler_total, 1, __ATOMIC_RELAXED);
}

/* ------------------------------------------------------------------ */
/* Receiver round bookkeeping						*/
/* ------------------------------------------------------------------ */

void rx_shm_init(struct shm *sh)
{
	sh->cur_round = 0;
	sh->armed = 0;
	sh->round_done = 0;
	sh->burst_sent = 0;
	sh->notified = 0;
	sh->handler_round_count = 0;
	sh->receiver_error = 0;
}

void rx_round_begin(struct shm *sh, int round)
{
	__atomic_store_n(&sh->cur_round, round, __ATOMIC_RELAXED);
	__atomic_store_n(&sh->notified, 0, __ATOMIC_RELAXED);
	__atomic_store_n(&sh->handler_round_count, 0, __ATOMIC_RELAXED);
	sh->notifications[round] = 0;
	sh->bytes_rx[round] = 0;
	sh->valid[round] = 0;
	/* Arm: sender observes this before sending round's data. */
	__atomic_store_n(&sh->armed, round + 1, __ATOMIC_RELEASE);
}

bool rx_round_end(struct shm *sh, int round, int ok,
		  uint64_t t_notify, uint64_t t_fetch, uint32_t notif_count,
		  uint32_t bytes)
{
	if (ok) {
		if (!t_notify)
			t_notify = t_fetch;
		sh->t_notify[round] = t_notify;
		sh->t_fetch[round] = t_fetch;
		sh->notifications[round] = notif_count;
		sh->bytes_rx[round] = bytes;
		sh->valid[round] = 1;
	} else {
		__atomic_store_n(&sh->receiver_error, 1, __ATOMIC_RELEASE);
	}
	__atomic_store_n(&sh->round_done, round + 1, __ATOMIC_RELEASE);
	return ok;
}

/* Blocking recv of exactly @total bytes. Records when first data arrived and
 * when the last byte was copied. */
int recv_exact_blocking(int fd, char *buf, size_t total,
			uint64_t *first_ts, uint64_t *done_ts,
			uint64_t *recv_calls)
{
	size_t got = 0;

	while (got < total) {
		uint64_t ts;
		ssize_t n = recv(fd, buf + got, total - got, 0);

		(*recv_calls)++;
		if (n > 0) {
			ts = rdtsc_now();
			if (got == 0 && first_ts)
				*first_ts = ts;
			got += (size_t)n;
			if (got >= total && done_ts)
				*done_ts = ts;
		} else if (n < 0 && errno == EINTR) {
			continue;
		} else {
			if (n == 0)
				fprintf(stderr, "recv: peer closed\n");
			else
				fprintf(stderr, "recv: %s\n", strerror(errno));
			return -1;
		}
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* Process statistics							*/
/* ------------------------------------------------------------------ */

static unsigned long read_status_field(const char *name)
{
	FILE *f = fopen("/proc/self/status", "r");
	char line[256];
	size_t len = strlen(name);
	unsigned long val = 0;

	if (!f)
		return 0;
	while (fgets(line, sizeof(line), f)) {
		if (!strncmp(line, name, len)) {
			char *p = line + len;

			while (*p == ' ' || *p == '\t' || *p == ':')
				p++;
			val = strtoul(p, NULL, 10);
			break;
		}
	}
	fclose(f);
	return val;
}

void proc_stat_get(struct proc_stat *s)
{
	struct rusage ru;

	memset(s, 0, sizeof(*s));
	if (!getrusage(RUSAGE_SELF, &ru)) {
		s->utime_us = (uint64_t)ru.ru_utime.tv_sec * 1000000ULL +
			      (uint64_t)ru.ru_utime.tv_usec;
		s->stime_us = (uint64_t)ru.ru_stime.tv_sec * 1000000ULL +
			      (uint64_t)ru.ru_stime.tv_usec;
	}
	s->vol_ctx = read_status_field("voluntary_ctxt_switches:");
	s->nonvol_ctx = read_status_field("nonvoluntary_ctxt_switches:");
}

void rx_save_stats(struct shm *sh, const struct proc_stat *p0,
		   uint64_t recv_calls, uint64_t wait_calls)
{
	struct proc_stat p1;

	proc_stat_get(&p1);
	sh->rx_utime_us = p1.utime_us >= p0->utime_us ?
			  p1.utime_us - p0->utime_us : 0;
	sh->rx_stime_us = p1.stime_us >= p0->stime_us ?
			  p1.stime_us - p0->stime_us : 0;
	sh->rx_vol_ctx = p1.vol_ctx >= p0->vol_ctx ?
			 p1.vol_ctx - p0->vol_ctx : 0;
	sh->rx_nonvol_ctx = p1.nonvol_ctx >= p0->nonvol_ctx ?
			    p1.nonvol_ctx - p0->nonvol_ctx : 0;
	sh->rx_recv_calls = recv_calls;
	sh->rx_wait_calls = wait_calls;
}

/* ------------------------------------------------------------------ */
/* CPU pinning / sysctl / socket helpers / noise			*/
/* ------------------------------------------------------------------ */

int pin_cpu(int cpu)
{
	cpu_set_t set;

	CPU_ZERO(&set);
	CPU_SET(cpu, &set);
	if (sched_setaffinity(0, sizeof(set), &set) < 0) {
		fprintf(stderr, "sched_setaffinity(%d): %s\n", cpu, strerror(errno));
		return -1;
	}
	return 0;
}

int epoll_reader_create(int fd)
{
	struct epoll_event ev;
	int epfd = epoll_create1(0);

	if (epfd < 0)
		return -1;
	memset(&ev, 0, sizeof(ev));
	ev.events = EPOLLIN;
	if (epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &ev) < 0) {
		int saved = errno;

		close(epfd);
		errno = saved;
		return -1;
	}
	return epfd;
}

int epoll_reader_wait(int epfd, int timeout_ms)
{
	struct epoll_event ev;
	int n;

	do {
		n = epoll_wait(epfd, &ev, 1, timeout_ms);
	} while (n < 0 && errno == EINTR);
	return n;
}

int read_uintr_mode_sysctl(void)
{
	int fd, n;
	char buf[32];

	fd = open("/proc/sys/kernel/uintr_mode", O_RDONLY);
	if (fd < 0)
		return -1;
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return -1;
	buf[n] = '\0';
	return atoi(buf);
}

int get_allowed_cpus(int *first, int *second)
{
	cpu_set_t set;
	int i, n = 0;

	CPU_ZERO(&set);
	if (sched_getaffinity(0, sizeof(set), &set) < 0)
		return -1;
	for (i = 0; i < CPU_SETSIZE; i++) {
		if (!CPU_ISSET(i, &set))
			continue;
		if (n == 0)
			*first = i;
		else if (n == 1)
			*second = i;
		n++;
		if (n == 2)
			break;
	}
	if (n == 0)
		return -1;
	if (n == 1)
		*second = *first;
	return 0;
}

int make_listener(unsigned short *port)
{
	struct sockaddr_in a;
	socklen_t alen = sizeof(a);
	int fd, on = 1;

	fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		perror("socket");
		return -1;
	}
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));

	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	a.sin_port = 0;
	if (bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0 ||
	    listen(fd, 8) < 0 ||
	    getsockname(fd, (struct sockaddr *)&a, &alen) < 0) {
		perror("bind/listen/getsockname");
		close(fd);
		return -1;
	}
	*port = ntohs(a.sin_port);
	return fd;
}

int connect_client(unsigned short port)
{
	struct sockaddr_in a;
	int fd, on = 1;

	fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		perror("socket");
		return -1;
	}
	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));

	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	a.sin_port = htons(port);
	if (connect(fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
		perror("connect");
		close(fd);
		return -1;
	}
	return fd;
}

void set_nodelay(int fd)
{
	int on = 1;

	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
}

void set_rcvtimeo(int fd, int ms)
{
	struct timeval tv;

	tv.tv_sec = ms / 1000;
	tv.tv_usec = (ms % 1000) * 1000;
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
}

static void kill_noise(void)
{
	int i;

	for (i = 0; i < g_noise_count; i++) {
		if (g_noise_pids[i] > 0)
			kill(g_noise_pids[i], SIGKILL);
	}
	for (i = 0; i < g_noise_count; i++) {
		if (g_noise_pids[i] > 0)
			waitpid(g_noise_pids[i], NULL, 0);
	}
	g_noise_count = 0;
}

static void noise_child(int cpu, int listen_fd)
{
	/* Die when parent dies so Ctrl-C does not leave spinning children. */
	prctl(PR_SET_PDEATHSIG, SIGKILL);
	if (pin_cpu(cpu) < 0)
		_exit(1);
	if (listen_fd >= 0)
		close(listen_fd);
	for (;;)
		cpu_relax();
}

static int spawn_noise(const struct cfg *cfg, int listen_fd)
{
	int i;

	for (i = 0; i < cfg->noise && i < MAX_NOISE; i++) {
		pid_t pid = fork();

		if (pid < 0) {
			perror("fork noise");
			return -1;
		}
		if (pid == 0)
			noise_child(cfg->noise_cpu, listen_fd);
		g_noise_pids[g_noise_count++] = pid;
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* Sender								*/
/* ------------------------------------------------------------------ */

static int send_one_message(int fd, const char *payload, size_t len,
			    uint64_t *send_calls)
{
	size_t sent = 0;

	while (sent < len) {
		ssize_t n = send(fd, payload + sent, len - sent, 0);

		(*send_calls)++;
		if (n > 0) {
			sent += (size_t)n;
		} else if (n < 0 && errno == EINTR) {
			continue;
		} else {
			if (n < 0)
				fprintf(stderr, "send: %s\n", strerror(errno));
			return -1;
		}
	}
	return 0;
}

int run_sender(int fd, const struct cfg *cfg, struct shm *sh,
	       uint64_t *send_calls, uint64_t *wall_cycles)
{
	char *payload;
	size_t len = (size_t)cfg->payload;
	int i, b;
	uint64_t t_start, t_end;

	payload = malloc(len);
	if (!payload) {
		perror("malloc");
		return 1;
	}
	for (size_t k = 0; k < len; k++)
		payload[k] = (char)('A' + (k % 26));

	t_start = rdtsc_now();
	for (i = 0; i < cfg->rounds; i++) {
		int w = wait_ge_sender(sh, &sh->armed, i + 1, "armed");

		if (w == -2) {
			free(payload);
			return 2;
		}
		if (w < 0)
			goto fail;

		/*
		 * For sleeping/pull receivers, give the receiver time to
		 * actually enter its blocking syscall after publishing armed.
		 */
		if (cfg->state == RX_BLOCK && !(cfg->hold && cfg->burst > 1)) {
			uint64_t delay_until = rdtsc_now() + 20000ULL;

			while (rdtsc_now() < delay_until)
				cpu_relax();
		}

		sh->t_send[i] = rdtsc_now();
		for (b = 0; b < cfg->burst; b++) {
			if (send_one_message(fd, payload, len, send_calls) < 0)
				goto fail;
		}
		if (cfg->hold && cfg->burst > 1)
			__atomic_store_n(&sh->burst_sent, i + 1, __ATOMIC_RELEASE);

		w = wait_ge_sender(sh, &sh->round_done, i + 1, "round_done");
		if (w == -2) {
			free(payload);
			return 2;
		}
		if (w < 0)
			goto fail;
	}
	t_end = rdtsc_now();
	*wall_cycles = t_end - t_start;
	free(payload);
	return 0;

fail:
	free(payload);
	return 1;
}

/* ------------------------------------------------------------------ */
/* Statistics / output							*/
/* ------------------------------------------------------------------ */

static int cmp_u64(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a;
	uint64_t y = *(const uint64_t *)b;

	return x < y ? -1 : (x > y ? 1 : 0);
}

static void print_distribution(const char *label, uint64_t *arr, int n)
{
	uint64_t sum = 0;
	int i;

	if (n <= 0) {
		printf("%s: no samples\n", label);
		return;
	}
	qsort(arr, n, sizeof(uint64_t), cmp_u64);
	for (i = 0; i < n; i++)
		sum += arr[i];
#define PCT(p, q) arr[((int)(((long long)n * (p)) / (q))) >= n ? n - 1 : \
		       (int)(((long long)n * (p)) / (q))]
	printf("%s: samples=%d min=%llu p50=%llu p90=%llu p99=%llu "
	       "p99.9=%llu max=%llu avg=%llu\n",
	       label, n,
	       (unsigned long long)arr[0],
	       (unsigned long long)PCT(50, 100),
	       (unsigned long long)PCT(90, 100),
	       (unsigned long long)PCT(99, 100),
	       (unsigned long long)PCT(999, 1000),
	       (unsigned long long)arr[n - 1],
	       (unsigned long long)(sum / (uint64_t)n));
#undef PCT
}

static void write_csv(const char *path, const struct shm *sh, const struct cfg *cfg)
{
	FILE *f = fopen(path, "w");
	int i;

	if (!f) {
		perror("open csv output");
		return;
	}
	fprintf(f, "round,valid,notify_cycles,fetch_cycles,notify_ns,data_ns,"
		   "notifications,bytes\n");
	for (i = 0; i < cfg->rounds; i++) {
		if (sh->valid[i] && sh->t_notify[i] >= sh->t_send[i] &&
		    sh->t_fetch[i] >= sh->t_notify[i]) {
			uint64_t ncyc = sh->t_notify[i] - sh->t_send[i];
			uint64_t fcyc = sh->t_fetch[i] - sh->t_notify[i];
			uint64_t dcyc = sh->t_fetch[i] - sh->t_send[i];

			fprintf(f, "%d,1,%llu,%llu,%llu,%llu,%u,%u\n",
				i,
				(unsigned long long)ncyc,
				(unsigned long long)fcyc,
				(unsigned long long)cycles_to_ns(ncyc),
				(unsigned long long)cycles_to_ns(dcyc),
				sh->notifications[i], sh->bytes_rx[i]);
		} else {
			fprintf(f, "%d,0,0,0,0,0,0,0\n", i);
		}
	}
	fclose(f);
}

/* ------------------------------------------------------------------ */
/* Argument parsing / main driver					*/
/* ------------------------------------------------------------------ */

static void usage(const struct bench_ops *ops, const char *prog)
{
	fprintf(stderr,
"Usage: %s [options]   (mechanism: %s)\n"
"  --state <auto|spin|block>  receiver waiting state (default %s)\n"
"  --rounds N       rounds per run (default 2000, max %d)\n"
"  --payload N      bytes per message (default 64)\n"
"  --burst N        messages per round (default 1)\n"
"  --hold           mask notification delivery until burst send finishes\n"
"                   (uintr/sigio only; used to observe coalescing)\n"
"  --sigio-standard use plain SIGIO instead of a real-time signal\n"
"  --tx-cpu N       CPU to pin sender (default: first allowed CPU)\n"
"  --rx-cpu N       CPU to pin receiver (default: second allowed CPU)\n"
"  --noise N        number of CPU-bound noise children (default 0)\n"
"  --noise-cpu N    CPU for noise children (default: rx cpu)\n"
"  --timeout-ms N   per-round wait timeout in ms (default 5000)\n"
"  --out FILE       write per-round CSV to FILE\n"
"  -h, --help       show this help\n",
		prog, ops->name,
		ops->default_state == RX_SPIN ? "spin" : "block", MAX_ROUNDS);
}

static int parse_args(const struct bench_ops *ops, int argc, char **argv,
		      struct cfg *c)
{
	int i;

	memset(c, 0, sizeof(*c));
	c->mode_name = ops->name;
	c->state = (enum rx_state)-1;	/* auto */
	c->rounds = 2000;
	c->payload = 64;
	c->burst = 1;
	c->tx_cpu = -1;
	c->rx_cpu = -1;
	c->noise_cpu = -1;
	c->timeout_ms = 5000;
	c->out = NULL;

	for (i = 1; i < argc; i++) {
		const char *a = argv[i];

		if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
			usage(ops, argv[0]);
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
		} else if (!strcmp(a, "--rounds") && i + 1 < argc) {
			c->rounds = atoi(argv[++i]);
		} else if (!strcmp(a, "--payload") && i + 1 < argc) {
			c->payload = atoi(argv[++i]);
		} else if (!strcmp(a, "--burst") && i + 1 < argc) {
			c->burst = atoi(argv[++i]);
		} else if (!strcmp(a, "--hold")) {
			c->hold = true;
		} else if (!strcmp(a, "--sigio-standard")) {
			c->sigio_standard = true;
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
		} else if (!strcmp(a, "--out") && i + 1 < argc) {
			c->out = argv[++i];
		} else {
			fprintf(stderr, "invalid or incomplete option: %s\n", a);
			usage(ops, argv[0]);
			return -1;
		}
	}

	if (c->rounds <= 0 || c->rounds > MAX_ROUNDS) {
		fprintf(stderr, "rounds must be in 1..%d\n", MAX_ROUNDS);
		return -1;
	}
	if (c->payload <= 0 || c->payload > (1 << 20)) {
		fprintf(stderr, "payload must be in 1..%d\n", 1 << 20);
		return -1;
	}
	if (c->burst <= 0 || c->burst > 1024) {
		fprintf(stderr, "burst must be in 1..1024\n");
		return -1;
	}
	if ((long long)c->payload * c->burst > TOTAL_BYTES_MAX) {
		fprintf(stderr, "payload * burst exceeds %u bytes\n", TOTAL_BYTES_MAX);
		return -1;
	}
	if (c->timeout_ms <= 0)
		c->timeout_ms = 5000;
	if (c->noise < 0 || c->noise > MAX_NOISE) {
		fprintf(stderr, "noise must be in 0..%d\n", MAX_NOISE);
		return -1;
	}

	if (c->state == (enum rx_state)-1)
		c->state = ops->default_state;

	if ((c->state == RX_SPIN && !ops->allow_spin) ||
	    (c->state == RX_BLOCK && !ops->allow_block)) {
		fprintf(stderr, "mode %s only supports --state %s\n",
			ops->name, ops->allow_spin ? "spin" : "block");
		return -1;
	}
	if (c->hold && !ops->allow_hold) {
		fprintf(stderr, "--hold is only meaningful for uintr/sigio\n");
		return -1;
	}
	if (c->burst > 1 && !c->hold && c->state == RX_BLOCK &&
	    ops->allow_hold) {
		fprintf(stderr,
			"burst>1 without --hold requires --state spin for %s\n",
			ops->name);
		return -1;
	}
	return 0;
}

int bench_main(const struct bench_ops *ops, int argc, char **argv)
{
	struct cfg cfg;
	struct shm *sh;
	int lfd = -1, cfd = -1;
	unsigned short port = 0;
	pid_t pid = -1;
	int status = 0, sender_error = 0;
	uint64_t tx_send_calls = 0, tx_wall_cycles = 0;
	struct proc_stat tp0, tp1;
	int first_cpu = 0, second_cpu = 1;
	int uintr_mode;
	int rc = 1;

	if (parse_args(ops, argc, argv, &cfg) < 0)
		return 1;

	/* Peer may close while a skipped/aborted receiver is shutting down. */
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

	uintr_mode = read_uintr_mode_sysctl();

	sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE,
		  MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (sh == MAP_FAILED) {
		perror("mmap");
		return 1;
	}
	memset(sh, 0, sizeof(*sh));
	g_sh = sh;
	g_max_rounds = cfg.rounds;

	lfd = make_listener(&port);
	if (lfd < 0) {
		munmap(sh, sizeof(*sh));
		return 1;
	}

	if (cfg.noise > 0 && spawn_noise(&cfg, lfd) < 0) {
		close(lfd);
		munmap(sh, sizeof(*sh));
		return 1;
	}

	printf("=== bench_%s ===\n", ops->name);
	printf("mode=%s state=%s rounds=%d payload=%d burst=%d hold=%d "
	       "sigio_sig=%s tx_cpu=%d rx_cpu=%d noise=%d noise_cpu=%d "
	       "uintr_mode=%d\n",
	       cfg.mode_name, cfg.state == RX_SPIN ? "spin" : "block",
	       cfg.rounds, cfg.payload, cfg.burst, cfg.hold ? 1 : 0,
	       cfg.sigio_standard ? "SIGIO" : "RT",
	       cfg.tx_cpu, cfg.rx_cpu, cfg.noise, cfg.noise_cpu, uintr_mode);
	fflush(NULL);

	pid = fork();
	if (pid < 0) {
		perror("fork");
		kill_noise();
		close(lfd);
		munmap(sh, sizeof(*sh));
		return 1;
	}

	if (pid == 0) {
		int crc;
		int rfd;

		if (pin_cpu(cfg.rx_cpu) < 0)
			_exit(1);
		rfd = accept(lfd, NULL, NULL);
		if (rfd < 0) {
			perror("accept");
			fflush(NULL);
			_exit(1);
		}
		close(lfd);
		set_nodelay(rfd);
		crc = ops->run_receiver(rfd, &cfg, sh);
		if (crc == EXIT_SKIP) {
			/* Release a sender that may be waiting for armed/round_done. */
			__atomic_store_n(&sh->receiver_error, 2, __ATOMIC_RELEASE);
			__atomic_store_n(&sh->armed, cfg.rounds, __ATOMIC_RELEASE);
			__atomic_store_n(&sh->round_done, cfg.rounds, __ATOMIC_RELEASE);
		}
		close(rfd);
		fflush(NULL);
		_exit(crc);
	}

	close(lfd);
	if (pin_cpu(cfg.tx_cpu) < 0) {
		kill(pid, SIGKILL);
		waitpid(pid, NULL, 0);
		kill_noise();
		munmap(sh, sizeof(*sh));
		return 1;
	}

	cfd = connect_client(port);
	if (cfd < 0) {
		kill(pid, SIGKILL);
		waitpid(pid, NULL, 0);
		kill_noise();
		munmap(sh, sizeof(*sh));
		return 1;
	}

	proc_stat_get(&tp0);
	sender_error = run_sender(cfd, &cfg, sh, &tx_send_calls, &tx_wall_cycles);
	proc_stat_get(&tp1);

	close(cfd);

	if (sender_error && sender_error != 2)
		kill(pid, SIGKILL);
	waitpid(pid, &status, 0);
	kill_noise();

	if (WIFEXITED(status) && WEXITSTATUS(status) == EXIT_SKIP) {
		printf("[SKIP] mode %s unavailable on this host\n", ops->name);
		munmap(sh, sizeof(*sh));
		return EXIT_SKIP;
	}
	if (sender_error || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		fprintf(stderr, "benchmark failed (sender_error=%d status=0x%x)\n",
			sender_error, status);
		munmap(sh, sizeof(*sh));
		return 1;
	}

	/* Collect latencies */
	uint64_t *notify_ns = malloc((size_t)cfg.rounds * sizeof(uint64_t));
	uint64_t *data_ns = malloc((size_t)cfg.rounds * sizeof(uint64_t));
	uint64_t *fetch_ns = malloc((size_t)cfg.rounds * sizeof(uint64_t));
	int nvalid = 0, scanomaly = 0;
	uint32_t cmin = UINT32_MAX, cmax = 0;
	uint64_t csum = 0;

	if (!notify_ns || !data_ns || !fetch_ns) {
		perror("malloc stats");
		rc = 1;
		goto free_stats;
	}

	for (int i = 0; i < cfg.rounds; i++) {
		uint64_t ncyc, fcyc, dcyc;

		if (!sh->valid[i]) {
			scanomaly++;
			continue;
		}
		if (sh->t_send[i] == 0 || sh->t_notify[i] < sh->t_send[i] ||
		    sh->t_fetch[i] < sh->t_notify[i]) {
			scanomaly++;
			continue;
		}
		ncyc = sh->t_notify[i] - sh->t_send[i];
		fcyc = sh->t_fetch[i] - sh->t_notify[i];
		dcyc = sh->t_fetch[i] - sh->t_send[i];
		notify_ns[nvalid] = cycles_to_ns(ncyc);
		data_ns[nvalid] = cycles_to_ns(dcyc);
		fetch_ns[nvalid] = cycles_to_ns(fcyc);
		nvalid++;
		if (sh->notifications[i] < cmin)
			cmin = sh->notifications[i];
		if (sh->notifications[i] > cmax)
			cmax = sh->notifications[i];
		csum += sh->notifications[i];
	}

	uint64_t wall_ns = cycles_to_ns(tx_wall_cycles);
	uint64_t wall_ms = wall_ns / 1000000ULL;
	uint64_t wall_us_frac = (wall_ns / 1000ULL) % 1000ULL;

	printf("--- summary ---\n");
	printf("valid_rounds=%d/%d anomalies=%d\n", nvalid, cfg.rounds, scanomaly);
	print_distribution("notify_latency_ns", notify_ns, nvalid);
	print_distribution("data_latency_ns", data_ns, nvalid);
	print_distribution("fetch_gap_ns", fetch_ns, nvalid);
	if (nvalid > 0) {
		printf("notifications_per_round: min=%u avg=%llu max=%u "
		       "handler_total=%llu unexpected_vectors=%llu\n",
		       cmin, (unsigned long long)(csum / (uint64_t)nvalid),
		       cmax,
		       (unsigned long long)sh->handler_total,
		       (unsigned long long)sh->handler_unexpected);
		printf("rx: recv_calls=%llu (per_round=%llu) wait_calls=%llu "
		       "(per_round=%llu) vol_ctx=%llu nonvol_ctx=%llu "
		       "user_us=%llu sys_us=%llu\n",
		       (unsigned long long)sh->rx_recv_calls,
		       (unsigned long long)(sh->rx_recv_calls /
					    (uint64_t)nvalid),
		       (unsigned long long)sh->rx_wait_calls,
		       (unsigned long long)(sh->rx_wait_calls /
					    (uint64_t)nvalid),
		       (unsigned long long)sh->rx_vol_ctx,
		       (unsigned long long)sh->rx_nonvol_ctx,
		       (unsigned long long)sh->rx_utime_us,
		       (unsigned long long)sh->rx_stime_us);
		printf("tx: send_calls=%llu (per_round=%llu) vol_ctx=%llu "
		       "nonvol_ctx=%llu user_us=%llu sys_us=%llu\n",
		       (unsigned long long)tx_send_calls,
		       (unsigned long long)(tx_send_calls /
					    (uint64_t)(cfg.rounds * cfg.burst)),
		       (unsigned long long)(tp1.vol_ctx - tp0.vol_ctx),
		       (unsigned long long)(tp1.nonvol_ctx - tp0.nonvol_ctx),
		       (unsigned long long)(tp1.utime_us - tp0.utime_us),
		       (unsigned long long)(tp1.stime_us - tp0.stime_us));
		printf("wall_ms=%llu.%03llu throughput_rounds_per_s=%llu\n",
		       (unsigned long long)wall_ms,
		       (unsigned long long)wall_us_frac,
		       (unsigned long long)((uint64_t)cfg.rounds *
					    1000000000ULL / (wall_ns ? wall_ns : 1)));
	}
	fflush(stdout);

	if (cfg.out)
		write_csv(cfg.out, sh, &cfg);

	rc = 0;
free_stats:
	free(notify_ns);
	free(data_ns);
	free(fetch_ns);
	munmap(sh, sizeof(*sh));
	return rc;
}
