/*
 * uring_min.h - minimal io_uring readiness helper used by the benchmarks.
 * Only needs IORING_OP_POLL_ADD, shared SQ/CQ rings and optional GETEVENTS
 * timeout; no liburing dependency.
 */
#ifndef URING_MIN_H
#define URING_MIN_H

#include <errno.h>
#include <linux/io_uring.h>
#include <poll.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef __NR_io_uring_setup
#define __NR_io_uring_setup	425
#define __NR_io_uring_enter	426
#endif

#ifndef IORING_ENTER_GETEVENTS
#define IORING_ENTER_GETEVENTS	1U
#endif
#ifndef IORING_ENTER_EXT_ARG
#define IORING_ENTER_EXT_ARG	(1U << 3)
#endif

struct uring_min {
	int			fd;
	unsigned		*sq_head;
	unsigned		*sq_tail;
	unsigned		*sq_mask;
	unsigned		*sq_entries;
	unsigned		*sq_flags;
	unsigned		*sq_array;
	struct io_uring_sqe	*sqes;
	unsigned		*cq_head;
	unsigned		*cq_tail;
	unsigned		*cq_mask;
	struct io_uring_cqe	*cqes;
	void			*sq_ptr;
	void			*cq_ptr;
	void			*sqes_ptr;
	size_t			sq_ring_sz;
	size_t			cq_ring_sz;
	size_t			sqes_sz;
	unsigned		sqe_tail;
};

static inline int uring_min_init(struct uring_min *r, unsigned entries)
{
	struct io_uring_params p;
	void *sqp, *cqp;

	memset(r, 0, sizeof(*r));
	memset(&p, 0, sizeof(p));
	r->fd = (int)syscall(__NR_io_uring_setup, entries, &p);
	if (r->fd < 0)
		return -errno;

	r->sq_ring_sz = p.sq_off.array + p.sq_entries * sizeof(unsigned);
	r->cq_ring_sz = p.cq_off.cqes +
			p.cq_entries * sizeof(struct io_uring_cqe);
	if (p.features & IORING_FEAT_SINGLE_MMAP) {
		r->sq_ring_sz = r->sq_ring_sz > r->cq_ring_sz ?
				r->sq_ring_sz : r->cq_ring_sz;
		r->cq_ring_sz = r->sq_ring_sz;
		sqp = mmap(NULL, r->sq_ring_sz, PROT_READ | PROT_WRITE,
			   MAP_SHARED | MAP_POPULATE, r->fd,
			   IORING_OFF_SQ_RING);
		if (sqp == MAP_FAILED) {
			int e = errno;

			close(r->fd);
			return -e;
		}
		r->sq_ptr = sqp;
		r->cq_ptr = sqp;
	} else {
		sqp = mmap(NULL, r->sq_ring_sz, PROT_READ | PROT_WRITE,
			   MAP_SHARED | MAP_POPULATE, r->fd,
			   IORING_OFF_SQ_RING);
		if (sqp == MAP_FAILED) {
			int e = errno;

			close(r->fd);
			return -e;
		}
		cqp = mmap(NULL, r->cq_ring_sz, PROT_READ | PROT_WRITE,
			   MAP_SHARED | MAP_POPULATE, r->fd,
			   IORING_OFF_CQ_RING);
		if (cqp == MAP_FAILED) {
			int e = errno;

			munmap(sqp, r->sq_ring_sz);
			close(r->fd);
			return -e;
		}
		r->sq_ptr = sqp;
		r->cq_ptr = cqp;
	}

	r->sqes_sz = p.sq_entries * sizeof(struct io_uring_sqe);
	r->sqes_ptr = mmap(NULL, r->sqes_sz, PROT_READ | PROT_WRITE,
			   MAP_SHARED | MAP_POPULATE, r->fd,
			   IORING_OFF_SQES);
	if (r->sqes_ptr == MAP_FAILED) {
		int e = errno;

		if (r->sq_ptr == r->cq_ptr)
			munmap(r->sq_ptr, r->sq_ring_sz);
		else {
			munmap(r->sq_ptr, r->sq_ring_sz);
			munmap(r->cq_ptr, r->cq_ring_sz);
		}
		close(r->fd);
		return -e;
	}

	r->sq_head = (unsigned *)((char *)r->sq_ptr + p.sq_off.head);
	r->sq_tail = (unsigned *)((char *)r->sq_ptr + p.sq_off.tail);
	r->sq_mask = (unsigned *)((char *)r->sq_ptr + p.sq_off.ring_mask);
	r->sq_entries = (unsigned *)((char *)r->sq_ptr + p.sq_off.ring_entries);
	r->sq_flags = (unsigned *)((char *)r->sq_ptr + p.sq_off.flags);
	r->sq_array = (unsigned *)((char *)r->sq_ptr + p.sq_off.array);
	r->sqes = (struct io_uring_sqe *)r->sqes_ptr;

	r->cq_head = (unsigned *)((char *)r->cq_ptr + p.cq_off.head);
	r->cq_tail = (unsigned *)((char *)r->cq_ptr + p.cq_off.tail);
	r->cq_mask = (unsigned *)((char *)r->cq_ptr + p.cq_off.ring_mask);
	r->cqes = (struct io_uring_cqe *)((char *)r->cq_ptr + p.cq_off.cqes);
	return 0;
}

static inline void uring_min_exit(struct uring_min *r)
{
	if (r->fd >= 0)
		close(r->fd);
	if (r->sqes_ptr && r->sqes_ptr != MAP_FAILED)
		munmap(r->sqes_ptr, r->sqes_sz);
	if (r->sq_ptr && r->sq_ptr != MAP_FAILED) {
		if (r->sq_ptr == r->cq_ptr)
			munmap(r->sq_ptr, r->sq_ring_sz);
		else {
			munmap(r->sq_ptr, r->sq_ring_sz);
			if (r->cq_ptr && r->cq_ptr != MAP_FAILED)
				munmap(r->cq_ptr, r->cq_ring_sz);
		}
	}
	memset(r, 0, sizeof(*r));
	r->fd = -1;
}

static inline void uring_min_prep_poll_in(struct uring_min *r, int fd,
					  __u64 user_data)
{
	unsigned idx = r->sqe_tail & *r->sq_mask;
	struct io_uring_sqe *sqe = &r->sqes[idx];

	memset(sqe, 0, sizeof(*sqe));
	sqe->opcode = IORING_OP_POLL_ADD;
	sqe->fd = fd;
	sqe->poll_events = POLLIN;
	sqe->user_data = user_data;
	r->sq_array[idx] = idx;
	r->sqe_tail++;
	__atomic_store_n(r->sq_tail, r->sqe_tail, __ATOMIC_RELEASE);
}

static inline int uring_min_submit(struct uring_min *r, unsigned to_submit)
{
	int ret;

	do {
		ret = (int)syscall(__NR_io_uring_enter, r->fd, to_submit, 0,
				   0, NULL, 0);
	} while (ret < 0 && errno == EINTR);
	return ret < 0 ? -errno : ret;
}

static inline int uring_min_submit_wait(struct uring_min *r,
					unsigned to_submit,
					int timeout_ms)
{
	struct __kernel_timespec ts;
	struct io_uring_getevents_arg arg;
	int ret;

	memset(&ts, 0, sizeof(ts));
	if (timeout_ms > 0) {
		ts.tv_sec = timeout_ms / 1000;
		ts.tv_nsec = (long)(timeout_ms % 1000) * 1000000L;
	}
	memset(&arg, 0, sizeof(arg));
	arg.ts = (unsigned long)&ts;
	if (timeout_ms > 0) {
		do {
			ret = (int)syscall(__NR_io_uring_enter, r->fd,
					   to_submit, 1,
					   IORING_ENTER_GETEVENTS |
					   IORING_ENTER_EXT_ARG,
					   &arg, sizeof(arg));
		} while (ret < 0 && errno == EINTR);
	} else {
		do {
			ret = (int)syscall(__NR_io_uring_enter, r->fd,
					   to_submit, 1,
					   IORING_ENTER_GETEVENTS,
					   NULL, 0);
		} while (ret < 0 && errno == EINTR);
	}
	return ret < 0 ? -errno : ret;
}

static inline int uring_min_peek_cqe(struct uring_min *r,
				     struct io_uring_cqe *out)
{
	unsigned head = __atomic_load_n(r->cq_head, __ATOMIC_ACQUIRE);
	unsigned tail = __atomic_load_n(r->cq_tail, __ATOMIC_ACQUIRE);

	if (head == tail)
		return 0;
	*out = r->cqes[head & *r->cq_mask];
	__atomic_store_n(r->cq_head, head + 1, __ATOMIC_RELEASE);
	return 1;
}

#endif
