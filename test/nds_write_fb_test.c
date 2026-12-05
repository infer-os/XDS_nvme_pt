// SPDX-License-Identifier: GPL-2.0
/* Real direct I/O and Linux AIO, with a simulated XDS driver. */
#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/aio_abi.h>
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "nds_api.h"
#include "nds_write_fb_wrap.h"
#include "p2p_dev_uapi.h"

enum { BLOCK = 4096, CHUNK = 2 * BLOCK, POOL = 3 * CHUNK, SIZE = 9 * POOL };

#define ARRAY_SIZE(arr) (sizeof(arr) / sizeof((arr)[0]))

static const struct nds_io_ctx_param params = { .max_io_cnt = 32 };
static const struct timespec wait_time = { .tv_sec = 5 };
static int block_fd = -1;
static int p2p_gets, p2p_submits, p2p_writes, p2p_delay;
static int p2p_count;
static unsigned int p2p_accept_limit;
static struct nds_io_event p2p_events[32];
static pthread_t caller;
static _Atomic int fail_setup, fail_submit, delay_submit, fail_reap, fail_completion;
static int fail_allocate;
static _Atomic int caller_aio_gets, aio_completions;

int __wrap_p2p_open_dev(void)
{
	return open("/dev/null", O_RDWR | O_CLOEXEC);
}

int __wrap_fstat(int fd, struct stat *st)
{
	int ret = __real_fstat(fd, st);

	if (!ret && fd == block_fd)
		st->st_mode = S_IFBLK;
	return ret;
}

int __wrap_fallocate64(int fd, int mode, off64_t off, off64_t len)
{
	if (fail_allocate) {
		errno = fail_allocate;
		fail_allocate = 0;
		return -1;
	}
	return __real_fallocate64(fd, mode, off, len);
}

int __wrap_ioctl(int fd, unsigned long request, ...)
{
	va_list ap;
	void *arg;

	if (request == IOCTL_DRAIN_IO) {
		p2p_count = 0;
		return 0;
	}
	va_start(ap, request);
	arg = va_arg(ap, void *);
	va_end(ap);
	if (request == IOCTL_GET_INFO) {
		((struct p2p_device_info *)arg)->version = P2P_UAPI_VERSION;
		return 0;
	}
	if (request == IOCTL_SUBMIT_IO) {
		struct p2p_io_batch_param *batch = arg;
		struct p2p_io_param *items = (void *)(uintptr_t)batch->items;
		unsigned int nr = batch->nr;
		unsigned int i;

		p2p_submits++;
		if (p2p_accept_limit && nr > p2p_accept_limit)
			nr = p2p_accept_limit;
		for (i = 0; i < nr; i++) {
			assert(p2p_count < 32);
			if (items[i].op == P2P_IO_WRITE) {
				assert(items[i].file_fd == block_fd);
				p2p_writes++;
			}
			p2p_events[p2p_count++] = (struct nds_io_event) {
				.user_data = items[i].user_data, .res = BLOCK,
			};
		}
		return nr;
	}
	if (request == IOCTL_GET_IO_EVENTS) {
		struct p2p_getevents_param *p = arg;
		int count = p2p_count;

		p2p_gets++;
		if (p2p_delay && count) {
			p2p_delay--;
			return 0;
		}
		if (count > p->max_nr)
			count = p->max_nr;
		memcpy((void *)(uintptr_t)p->events, p2p_events, count * sizeof(*p2p_events));
		p2p_count -= count;
		memmove(p2p_events, p2p_events + count, p2p_count * sizeof(*p2p_events));
		return count;
	}
	assert(request == FS_IOC_FIEMAP);
	return __real_ioctl(fd, request, arg);
}

static void check_worker_signal_mask(void)
{
	sigset_t mask;

	assert(pthread_sigmask(SIG_SETMASK, NULL, &mask) == 0);
	assert(sigismember(&mask, SIGUSR1) == 1);
}

long __wrap_syscall(long number, ...)
{
	va_list ap;
	long ret;

	va_start(ap, number);
	switch (number) {
	case SYS_io_setup: {
		unsigned int nr = va_arg(ap, unsigned int);
		aio_context_t *aio = va_arg(ap, aio_context_t *);

		if (atomic_exchange(&fail_setup, 0)) {
			errno = EAGAIN;
			ret = -1;
		} else {
			ret = __real_syscall(number, nr, aio);
		}
		break;
	}
	case SYS_io_submit: {
		aio_context_t aio = va_arg(ap, aio_context_t);
		long nr = va_arg(ap, long);
		struct iocb **list = va_arg(ap, struct iocb **);
		int delay = atomic_exchange(&delay_submit, 0);
		int err = atomic_exchange(&fail_submit, 0);

		check_worker_signal_mask();
		if (delay)
			usleep(delay);
		if (err) {
			errno = err;
			ret = -1;
		} else {
			ret = __real_syscall(number, aio, nr, list);
		}
		break;
	}
	case SYS_io_getevents: {
		aio_context_t aio = va_arg(ap, aio_context_t);
		long min = va_arg(ap, long);
		long max = va_arg(ap, long);
		struct io_event *events = va_arg(ap, struct io_event *);
		int err = atomic_exchange(&fail_reap, 0);
		(void)va_arg(ap, void *);

		check_worker_signal_mask();
		if (pthread_equal(caller, pthread_self()))
			atomic_fetch_add(&caller_aio_gets, 1);
		if (err) {
			errno = err;
			ret = -1;
			break;
		}
		ret = __real_syscall(number, aio, min, max, events, NULL);
		if (ret > 0) {
			err = atomic_exchange(&fail_completion, 0);
			if (err)
				events[0].res = -err;
			atomic_fetch_add(&aio_completions, ret);
		}
		break;
	}
	case SYS_io_destroy:
		ret = __real_syscall(number, va_arg(ap, aio_context_t));
		break;
	default:
		abort();
	}
	va_end(ap);
	return ret;
}

static struct nds_io_ctx *new_ctx(void)
{
	struct nds_io_ctx *ctx;

	assert(nds_io_new_ctx(&params, &ctx) == 0);
	return ctx;
}

static struct nds_io_cb write_cb(int fd, const struct nds_io_vec *iov)
{
	return (struct nds_io_cb) {
		.opcode = NDS_IO_OP_PWRITE, .obj.fd = fd, .iov = iov, .iov_cnt = 1,
	};
}

static void check_event(struct nds_io_ctx *ctx, struct timespec *timeout,
			uint64_t cookie, int64_t result)
{
	struct nds_io_event event;

	assert(nds_io_getevents(ctx, 1, 1, &event, timeout) == 1);
	assert(event.user_data == cookie && event.res == result);
	assert(!event.reserved[0] && !event.reserved[1] &&
	       !event.reserved[2] && !event.reserved[3]);
}

static void check_fiemap(int fd, size_t bytes)
{
	struct fiemap *fm = calloc(1, sizeof(*fm) + 64 * sizeof(struct fiemap_extent));
	uint64_t end = 0;
	unsigned int i;

	assert(fm);
	fm->fm_length = bytes;
	fm->fm_extent_count = 64;
	assert(ioctl(fd, FS_IOC_FIEMAP, fm) == 0);
	for (i = 0; i < fm->fm_mapped_extents && end < bytes; i++) {
		const struct fiemap_extent *e = &fm->fm_extents[i];

		assert(e->fe_logical == end);
		assert(!(e->fe_flags & FIEMAP_EXTENT_UNWRITTEN));
		end += e->fe_length;
	}
	assert(end >= bytes);
	free(fm);
}

static void check_data(int fd, const void *src, size_t bytes)
{
	void *dst = NULL;

	assert(posix_memalign(&dst, BLOCK, bytes) == 0);
	assert(pread(fd, dst, bytes, 0) == (ssize_t)bytes);
	assert(memcmp(src, dst, bytes) == 0);
	free(dst);
}

static void test_pipeline(int direct, int buffered, void *src)
{
	struct nds_io_vec iov = { .buf_addr = (uintptr_t)src };
	struct nds_io_vec *gather = malloc(3 * sizeof(*gather));
	struct nds_io_cb cb = write_cb(direct, &iov);
	struct nds_io_ctx *ctx = new_ctx();
	struct timespec zero = { 0 };
	struct timespec finite = wait_time;
	sigset_t mask;
	int before, tries, submitted_fd;

	sigemptyset(&mask);
	sigaddset(&mask, SIGUSR1);
	assert(pthread_sigmask(SIG_UNBLOCK, &mask, NULL) == 0);
	cb.rw_flags = NDS_IO_F_REGISTERED_MEM;
	cb.host_pid = getpid();
	iov.buf_len = BLOCK;
	assert(nds_io_submit(ctx, 1, &cb) == 1);
	assert(pthread_sigmask(SIG_SETMASK, NULL, &mask) == 0);
	assert(sigismember(&mask, SIGUSR1) == 0);
	check_event(ctx, NULL, 0, BLOCK);
	iov.buf_len = POOL;
	assert(nds_io_submit(ctx, 1, &cb) == 1);
	check_event(ctx, &finite, 0, POOL);

	assert(ftruncate(direct, 0) == 0);
	assert(gather);
	gather[0] = (struct nds_io_vec) { (uintptr_t)src, 3 * BLOCK, 0 };
	gather[1] = (struct nds_io_vec) { (uintptr_t)src + 3 * BLOCK, BLOCK, 0 };
	gather[2] = (struct nds_io_vec) { (uintptr_t)src + 4 * BLOCK, SIZE - 4 * BLOCK, 0 };
	cb.iov = gather;
	cb.iov_cnt = 3;
	cb.user_data = 77;
	submitted_fd = dup(direct);
	assert(submitted_fd >= 0);
	cb.obj.fd = submitted_fd;
	before = atomic_load(&aio_completions);
	assert(nds_io_submit(ctx, 1, &cb) == 1);
	assert(close(submitted_fd) == 0);
	free(gather);
	for (tries = 0; tries < 5000 && atomic_load(&aio_completions) - before < SIZE / CHUNK;
	     tries++)
		usleep(1000);
	assert(tries < 5000);
	/* File data is ready before the caller asks for an event. */
	check_data(buffered, src, SIZE);
	for (tries = 0; tries < 5000; tries++) {
		struct nds_io_event event;
		int ret = nds_io_getevents(ctx, 1, 1, &event, &zero);

		if (ret) {
			assert(ret == 1 && event.user_data == 77 && event.res == SIZE);
			break;
		}
		usleep(1000);
	}
	assert(tries < 5000);
	check_data(direct, src, SIZE);
	check_fiemap(direct, SIZE);
	assert(p2p_gets == 0 && !atomic_load(&caller_aio_gets));

	/* Destroy drains a batch larger than the pool. */
	{
		struct nds_io_cb batch[12];
		int i;

		iov.buf_len = BLOCK;
		for (i = 0; i < 12; i++) {
			batch[i] = write_cb(direct, &iov);
			batch[i].offset = (uint64_t)i * BLOCK;
		}
		assert(nds_io_submit(ctx, 12, batch) == 12);
	}
	assert(nds_io_destroy_ctx(ctx) == 0);
}

static void test_reject_and_errors(int direct, int buffered, int readonly, void *src)
{
	struct nds_io_vec iov = { .buf_addr = (uintptr_t)src, .buf_len = BLOCK };
	struct nds_io_cb cb = write_cb(direct, &iov);
	struct nds_io_ctx *ctx = new_ctx();
	struct nds_io_event event;
	struct timespec zero = { 0 }, short_wait = { .tv_nsec = 1000 };

	cb.obj.fd = buffered;
	assert(nds_io_submit(ctx, 1, &cb) == -EINVAL);
	cb.obj.fd = readonly;
	assert(nds_io_submit(ctx, 1, &cb) == -EBADF);
	cb.obj.fd = direct;
	cb.host_pid = getpid() + 1;
	assert(nds_io_submit(ctx, 1, &cb) == -EINVAL);
	cb.host_pid = 0;
	assert(fcntl(direct, F_SETFL, O_APPEND | O_DIRECT) == 0);
	assert(nds_io_submit(ctx, 1, &cb) == -EINVAL);
	assert(fcntl(direct, F_SETFL, O_DIRECT) == 0);
	cb.offset = 1;
	assert(nds_io_submit(ctx, 1, &cb) == -EINVAL);
	cb.offset = (uint64_t)INT64_MAX + 1;
	assert(nds_io_submit(ctx, 1, &cb) == -EOVERFLOW);
	cb.offset = (uint64_t)INT64_MAX - 511;
	assert(nds_io_submit(ctx, 1, &cb) == -EOVERFLOW);
	cb.offset = 0;
	iov.buf_len--;
	assert(nds_io_submit(ctx, 1, &cb) == -EINVAL);
	iov.buf_len++;
	iov.buf_addr++;
	assert(nds_io_submit(ctx, 1, &cb) == -EINVAL);
	iov.buf_addr--;
	fail_allocate = EINTR;
	assert(nds_io_submit(ctx, 1, &cb) == -EINTR);
	fail_allocate = ENOSPC;
	assert(nds_io_submit(ctx, 1, &cb) == -ENOSPC);
	atomic_store(&fail_setup, 1);
	assert(nds_io_submit(ctx, 1, &cb) == -EAGAIN);

	atomic_store(&delay_submit, 100000);
	atomic_store(&fail_submit, EIO);
	assert(nds_io_submit(ctx, 1, &cb) == 1);
	assert(nds_io_getevents(ctx, 1, 1, &event, &zero) == 0);
	assert(nds_io_getevents(ctx, 1, 1, &event, &short_wait) == 0);
	check_event(ctx, NULL, 0, -EIO);
	atomic_store(&fail_completion, ENOSPC);
	assert(nds_io_submit(ctx, 1, &cb) == 1);
	check_event(ctx, NULL, 0, -ENOSPC);
	atomic_store(&fail_submit, EAGAIN);
	assert(nds_io_submit(ctx, 1, &cb) == 1);
	check_event(ctx, NULL, 0, -EAGAIN);
	atomic_store(&fail_submit, EINTR);
	assert(nds_io_submit(ctx, 1, &cb) == 1);
	check_event(ctx, NULL, 0, -EINTR);
	assert(nds_io_submit(ctx, 1, &cb) == 1);
	check_event(ctx, NULL, 0, BLOCK);
	atomic_store(&fail_reap, EINTR);
	assert(nds_io_submit(ctx, 1, &cb) == 1);
	check_event(ctx, NULL, 0, -EINTR);
	assert(nds_io_destroy_ctx(ctx) == -EINTR);
}

static void test_mixed(int direct, int buffered, void *src, struct timespec *timeout)
{
	struct nds_io_vec iov = { .buf_addr = (uintptr_t)src, .buf_len = BLOCK };
	struct nds_io_cb cb[4];
	struct nds_io_event events[4];
	struct nds_io_ctx *ctx = new_ctx();
	struct timespec finite = wait_time;
	int before = p2p_submits, gets, got, i;

	for (i = 0; i < 4; i++) {
		cb[i] = write_cb(direct, &iov);
		cb[i].user_data = i + 11;
	}
	cb[0].opcode = cb[3].opcode = NDS_IO_OP_PREAD;
	cb[2].obj.fd = buffered;
	assert(nds_io_submit(ctx, 4, cb) == 2);
	assert(p2p_submits == before + 1);
	p2p_delay = 2;
	got = nds_io_getevents(ctx, 2, 4, events, timeout);
	assert(got >= 0 && got <= 2);
	if (got < 2) {
		assert(timeout && !timeout->tv_sec && !timeout->tv_nsec);
		assert(nds_io_getevents(ctx, 2 - got, 4 - got, events + got, &finite) == 2 - got);
	}
	assert(events[0].res == BLOCK && events[1].res == BLOCK);
	assert(events[0].user_data + events[1].user_data == 23);
	assert(events[0].user_data != events[1].user_data);

	/* A simulated raw block fd bypasses the fallback at the active UAPI. */
	block_fd = buffered;
	cb[1].obj.fd = block_fd;
	assert(nds_io_submit(ctx, 2, cb) == 2);
	assert(p2p_writes > 0 && p2p_submits == before + 2);
	gets = p2p_gets;
	assert(nds_io_getevents(ctx, 2, 4, events, &finite) == 2);
	assert(p2p_gets == gets + 1);
	block_fd = -1;
	assert(nds_io_destroy_ctx(ctx) == 0);
}

static void test_partial_p2p_before_fallback(int fd, void *src)
{
	struct nds_io_vec iov = { .buf_addr = (uintptr_t)src, .buf_len = BLOCK };
	struct nds_io_ctx *ctx = new_ctx();
	struct nds_io_event events[4];
	struct nds_io_cb cb[4];
	struct timespec finite = wait_time;
	unsigned int i;

	for (i = 0; i < 4; i++) {
		cb[i] = write_cb(fd, &iov);
		cb[i].user_data = i + 1;
	}
	cb[1].opcode = cb[2].opcode = NDS_IO_OP_PREAD;
	cb[0].offset = BLOCK;
	p2p_accept_limit = 1;
	assert(nds_io_submit(ctx, 4, cb) == 2);
	p2p_accept_limit = 0;

	assert(nds_io_getevents(ctx, 2, 4, events, &finite) == 2);
	assert(events[0].res == BLOCK && events[1].res == BLOCK);
	assert((events[0].user_data == 1 && events[1].user_data == 2) ||
	       (events[0].user_data == 2 && events[1].user_data == 1));
	assert(nds_io_destroy_ctx(ctx) == 0);
}

static void test_acl(const char *library, int fd, void *src)
{
	struct nds_init_param init = { 0 };
	struct nds_io_vec iov = { .buf_addr = (uintptr_t)src, .buf_len = CHUNK };
	struct nds_io_vec gather[] = {
		{ (uintptr_t)src + CHUNK, 6 * 1024, 0 },
		{ (uintptr_t)src + CHUNK + 6 * 1024, 2 * 1024, 0 },
	};
	struct nds_io_cb cb = write_cb(fd, &iov);
	struct nds_io_ctx *ctx;
	void *mock = dlopen(library, RTLD_NOW | RTLD_LOCAL);
	void (*fail_copy)(void);
	void (*fail_bind)(void);
	int (*batch_count)(void);
	int (*copy_count)(void);
	size_t (*batch_entries)(void);
	bool has_batch;

	assert(mock);
	fail_copy = dlsym(mock, "mock_acl_fail_copy");
	fail_bind = dlsym(mock, "mock_acl_fail_bind");
	batch_count = dlsym(mock, "mock_acl_batch_count");
	copy_count = dlsym(mock, "mock_acl_copy_count");
	batch_entries = dlsym(mock, "mock_acl_batch_entries");
	has_batch = dlsym(mock, "aclrtMemcpyBatch") != NULL;
	assert(fail_copy && fail_bind && batch_count && copy_count && batch_entries);
	assert(setenv("NDS_LIB_ENV_ASCEND_ACL_LIB", library, 1) == 0);
	assert(setenv("NDS_LIB_ENV_WRITE_FB_D2H", "thread", 1) == 0);

	assert(ftruncate(fd, 0) == 0);
	assert(nds_init(&init) == 0);
	ctx = new_ctx();
	fail_bind();
	assert(nds_io_submit(ctx, 1, &cb) == -ENODEV);
	fail_copy();
	assert(nds_io_submit(ctx, 1, &cb) == 1);
	check_event(ctx, NULL, 0, -EIO);
	assert(setenv("NDS_TEST_ACL_DEVICE", "1", 1) == 0);
	assert(nds_io_submit(ctx, 1, &cb) == -EXDEV);
	assert(unsetenv("NDS_TEST_ACL_DEVICE") == 0);
	assert(nds_io_submit(ctx, 1, &cb) == 1);
	check_event(ctx, NULL, 0, CHUNK);
	assert(batch_count() == (has_batch ? 2 : 0));
	assert(copy_count() == (has_batch ? 0 : 2));
	assert(batch_entries() == (has_batch ? 1 : 0));
	check_data(fd, src, CHUNK);

	cb.iov = gather;
	cb.iov_cnt = 2;
	assert(nds_io_submit(ctx, 1, &cb) == 1);
	check_event(ctx, NULL, 0, CHUNK);
	assert(batch_count() == (has_batch ? 3 : 0));
	assert(copy_count() == (has_batch ? 0 : 4));
	assert(batch_entries() == (has_batch ? 2 : 0));
	check_data(fd, (char *)src + CHUNK, CHUNK);
	assert(nds_io_destroy_ctx(ctx) == 0);
	assert(nds_exit() == 0);
	assert(dlclose(mock) == 0);
}

static void test_environment(void)
{
	struct nds_init_param init = { 0 };
	const char *vars[][2] = {
		{ "NDS_LIB_ENV_WRITE_FB_BUF_SIZE", "17K" },
		{ "NDS_LIB_ENV_WRITE_FB_CHUNK_SIZE", "4294967296G" },
		{ "NDS_LIB_ENV_WRITE_FB_POLL_US", "9" },
		{ "NDS_LIB_ENV_WRITE_FB_D2H", "unknown" },
	};
	size_t i;

	for (i = 0; i < ARRAY_SIZE(vars); i++) {
		assert(setenv(vars[i][0], vars[i][1], 1) == 0);
		assert(nds_init(&init) == -EINVAL);
		assert(unsetenv(vars[i][0]) == 0);
	}
	assert(nds_init(&init) == 0);
	assert(init.version == P2P_UAPI_VERSION);
	assert(nds_exit() == 0);
}

int main(int argc, char **argv)
{
	struct nds_init_param init = { 0 };
	struct timespec zero = { 0 }, finite = wait_time;
	char *path = NULL;
	void *src = NULL;
	int buffered, direct, readonly, i;

	assert(argc == 2 || argc == 3);
	caller = pthread_self();
	test_environment();
	assert(setenv("NDS_LIB_ENV_WRITE_FB_D2H", "host", 1) == 0);
	assert(setenv("NDS_LIB_ENV_WRITE_FB_BUF_SIZE", "24k", 1) == 0);
	assert(setenv("NDS_LIB_ENV_WRITE_FB_CHUNK_SIZE", "8192", 1) == 0);
	assert(setenv("NDS_LIB_ENV_ASCEND_ACL_LIB", "/no-such-acl.so", 1) == 0);
	assert(nds_init(&init) == 0);
	assert(asprintf(&path, "%s/nds-write-fb.XXXXXX", argv[1]) >= 0);
	buffered = mkstemp(path);
	assert(buffered >= 0);
	direct = open(path, O_RDWR | O_DIRECT);
	readonly = open(path, O_RDONLY | O_DIRECT);
	assert(unlink(path) == 0);
	assert(direct >= 0 && readonly >= 0);
	free(path);
	assert(posix_memalign(&src, BLOCK, SIZE) == 0);
	for (i = 0; i < SIZE; i++)
		((unsigned char *)src)[i] = (i ^ (i >> 12)) & 255;

	test_pipeline(direct, buffered, src);
	test_reject_and_errors(direct, buffered, readonly, src);
	test_mixed(direct, buffered, src, &zero);
	test_mixed(direct, buffered, src, &finite);
	test_mixed(direct, buffered, src, NULL);
	test_partial_p2p_before_fallback(direct, src);
	assert(nds_exit() == 0);
	if (argc == 3)
		test_acl(argv[2], direct, src);
	free(src);
	close(readonly);
	close(direct);
	close(buffered);
	puts("nds write fallback: all host tests passed");
	return 0;
}
