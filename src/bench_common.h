#ifndef BENCH_COMMON_H
#define BENCH_COMMON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define MAX_ROUNDS	100000
#define MAX_NOISE	64
#define EXIT_SKIP	77
#define TOTAL_BYTES_MAX	(4u << 20)

enum rx_state {
	RX_SPIN,
	RX_BLOCK,
};

struct cfg {
	const char	*mode_name;
	enum rx_state	state;
	int		rounds;
	int		payload;
	int		burst;
	bool		hold;
	bool		sigio_standard;
	int		tx_cpu;
	int		rx_cpu;
	int		noise;
	int		noise_cpu;
	int		timeout_ms;
	const char	*out;
};

/* Shared memory between sender (parent) and receiver (child) */
struct shm {
	/* Synchronization (accessed with C11 atomics) */
	int		armed;		/* receiver armed for round i => i+1 */
	int		round_done;	/* receiver finished round i => i+1 */
	int		burst_sent;	/* sender finished burst of round i => i+1 */
	int		cur_round;
	int		notified;
	int		handler_round_count;
	int		receiver_error;

	/* Statistics written by receiver before exit */
	uint64_t	handler_total;
	uint64_t	handler_unexpected;
	uint64_t	rx_recv_calls;
	uint64_t	rx_wait_calls;
	uint64_t	rx_utime_us;
	uint64_t	rx_stime_us;
	uint64_t	rx_vol_ctx;
	uint64_t	rx_nonvol_ctx;

	/* Per-round timestamps (TSC cycles) and outcomes */
	uint64_t	t_send[MAX_ROUNDS];
	uint64_t	t_notify[MAX_ROUNDS];
	uint64_t	t_fetch[MAX_ROUNDS];
	uint32_t	notifications[MAX_ROUNDS];
	uint32_t	bytes_rx[MAX_ROUNDS];
	uint8_t		valid[MAX_ROUNDS];
};

struct proc_stat {
	uint64_t	utime_us;
	uint64_t	stime_us;
	uint64_t	vol_ctx;
	uint64_t	nonvol_ctx;
};

struct bench_ops {
	const char	*name;
	bool		allow_spin;
	bool		allow_block;
	bool		allow_hold;
	enum rx_state	default_state;
	int		(*run_receiver)(int fd, const struct cfg *cfg,
					struct shm *sh);
};

extern struct shm *g_sh;
extern int g_max_rounds;
extern uint64_t cyc_per_us;
extern uint64_t g_timeout_cycles;

static inline uint64_t rdtsc_now(void)
{
	unsigned int lo, hi;

	asm volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi) :: "memory");
	return ((uint64_t)hi << 32) | lo;
}

static inline uint64_t cycles_to_ns(uint64_t cyc)
{
	return cyc * 1000ULL / cyc_per_us;
}

static inline void cpu_relax(void)
{
	asm volatile("rep; nop" ::: "memory");
}

/* main driver */
int bench_main(const struct bench_ops *ops, int argc, char **argv);

/* timing / synchronization */
void calibrate_tsc(void);
int wait_ge(int *p, int target, const char *what);
int wait_ge_sender(struct shm *sh, int *p, int target, const char *what);
int spin_wait_notified(struct shm *sh, const char *what);
void quiesce_notifications(struct shm *sh);
void record_notify(void);

/* receiver round bookkeeping */
void rx_shm_init(struct shm *sh);
void rx_round_begin(struct shm *sh, int round);
bool rx_round_end(struct shm *sh, int round, int ok,
		  uint64_t t_notify, uint64_t t_fetch, uint32_t notif_count,
		  uint32_t bytes);
int recv_exact_blocking(int fd, char *buf, size_t total,
			uint64_t *first_ts, uint64_t *done_ts,
			uint64_t *recv_calls);
void rx_save_stats(struct shm *sh, const struct proc_stat *p0,
		   uint64_t recv_calls, uint64_t wait_calls);

/* sender */
int run_sender(int fd, const struct cfg *cfg, struct shm *sh,
	       uint64_t *send_calls, uint64_t *wall_cycles);

/* system / socket helpers */
int pin_cpu(int cpu);
int get_allowed_cpus(int *first, int *second);
int read_uintr_mode_sysctl(void);
int make_listener(unsigned short *port);
int connect_client(unsigned short port);
int epoll_reader_create(int fd);
int epoll_reader_wait(int epfd, int timeout_ms);
void set_nodelay(int fd);
void set_rcvtimeo(int fd, int ms);
void proc_stat_get(struct proc_stat *s);

#endif
