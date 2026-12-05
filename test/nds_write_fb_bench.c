// SPDX-License-Identifier: GPL-2.0
/* Compare NDS fallback, raw NDS, and host libaio writes to scratch files. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <linux/aio_abi.h>
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "hbm_acl.h"
#include "nds_write_fb.h"
#include "nds_write_fb_wrap.h"
#include "p2p_common.h"

enum { KIB = 1024, MIB = 1024 * KIB, ALIGN = 4096, AIO_CHUNK = 2 * MIB };
enum { DEFAULT_COMPLETION_BATCH = 8 };
enum path_kind { FALLBACK, NDS, LIBAIO };

struct options {
	const char *dir, *file;
	enum path_kind path;
	unsigned int device, vector_kib, iov_batch, iodepth, size_mib, iterations, warmup;
	unsigned int aio_depth, completion_batch, gap_kib, iov_seed;
	bool written, registered, size_is_payload, skip_fallocate;
};

struct nds_queue {
	struct nds_io_ctx *ctx;
	struct nds_io_cb *slots;
	struct nds_io_cb *submit;
	struct nds_io_event *events;
	bool *busy;
	unsigned int *request_slots;
	uintptr_t source_addr;
	size_t iov_size, request_size, stride, request_count;
	unsigned int depth, completion_batch;
};

struct libaio {
	void *handle;
	int (*setup)(int nr_events, aio_context_t *ctxp);
	int (*destroy)(aio_context_t ctx);
	int (*submit)(aio_context_t ctx, long nr, struct iocb **iocbs);
	int (*getevents)(aio_context_t ctx, long min_nr, long nr,
			 struct io_event *events, struct timespec *timeout);
	aio_context_t ctx;
};

/* Only this executable changes path selection. Validate the real UAPI first. */
static bool use_raw_nds;
static bool skip_fallocate;

int __wrap_fallocate(int fd, int mode, off_t offset, off_t len)
{
	return skip_fallocate && !mode ? 0 : __real_fallocate(fd, mode, offset, len);
}

int __wrap_fallocate64(int fd, int mode, off64_t offset, off64_t len)
{
	return skip_fallocate && !mode ? 0 : __real_fallocate64(fd, mode, offset, len);
}

int __real_p2p_check_uapi(int fd, uint32_t *version);

int __wrap_p2p_check_uapi(int fd, uint32_t *version)
{
	int ret = __real_p2p_check_uapi(fd, version);

	if (ret)
		return ret;
	if (*version != NDS_WRITE_FB_UAPI_VERSION)
		return -EPROTONOSUPPORT;
	if (use_raw_nds)
		*version = NDS_WRITE_FB_UAPI_VERSION + 1;
	return 0;
}

static unsigned int number(const char *text, unsigned int low, unsigned int high)
{
	char *end;
	unsigned long value;

	errno = 0;
	value = strtoul(text, &end, 10);
	if (errno || end == text || *end || value < low || value > high)
		return UINT_MAX;
	return value;
}

static bool parse_options(int argc, char **argv, struct options *opt)
{
	static const struct option long_options[] = {
		{ "path", required_argument, NULL, 'p' },
		{ "file", required_argument, NULL, 'f' },
		{ "skip-fallocate", no_argument, NULL, 'F' },
		{ "extent", required_argument, NULL, 'e' },
		{ "device", required_argument, NULL, 'd' },
		{ "iov-kib", required_argument, NULL, 'v' },
		{ "iov-batch", required_argument, NULL, 'b' },
		{ "iov-seed", required_argument, NULL, 'R' },
		{ "gap-kib", required_argument, NULL, 'G' },
		{ "iodepth", required_argument, NULL, 'D' },
		{ "completion-batch", required_argument, NULL, 'c' },
		{ "size-mib", required_argument, NULL, 's' },
		{ "payload-mib", required_argument, NULL, 'P' },
		{ "iterations", required_argument, NULL, 'n' },
		{ "warmup", required_argument, NULL, 'w' },
		{ "aio-depth", required_argument, NULL, 'q' },
		{ "register-hbm", no_argument, NULL, 'r' },
		{ 0 },
	};
	bool have_path = false, have_extent = false, have_size = false;
	bool have_warmup = false, have_iterations = false;
	bool have_gap = false;
	unsigned int depth;
	int c;

	*opt = (struct options) {
		.size_mib = 1024, .iterations = 3, .warmup = 1, .aio_depth = 32, .gap_kib = 4,
	};
	while ((c = getopt_long(argc, argv, "", long_options, NULL)) != -1) {
		switch (c) {
		case 'p':
			if (!strcmp(optarg, "fallback"))
				opt->path = FALLBACK;
			else if (!strcmp(optarg, "nds"))
				opt->path = NDS;
			else if (!strcmp(optarg, "libaio"))
				opt->path = LIBAIO;
			else
				return false;
			have_path = true;
			break;
		case 'e':
			if (strcmp(optarg, "unwritten") && strcmp(optarg, "written"))
				return false;
			opt->written = !strcmp(optarg, "written");
			have_extent = true;
			break;
		case 'f':
			opt->file = optarg;
			break;
		case 'F':
			opt->skip_fallocate = true;
			break;
		case 'd':
			opt->device = number(optarg, 0, INT_MAX);
			break;
		case 'v':
			opt->vector_kib = number(optarg, 4, 2048U * (MIB / KIB));
			break;
		case 'b':
			opt->iov_batch = number(optarg, 1, NDS_IO_MAX_IOV);
			break;
		case 'R':
			opt->iov_seed = number(optarg, 1, UINT_MAX - 1);
			break;
		case 'G':
			opt->gap_kib = number(optarg, 0, MIB);
			have_gap = true;
			break;
		case 'D':
			opt->iodepth = number(optarg, 1, NDS_IO_MAX_IO_CNT);
			break;
		case 'c':
			opt->completion_batch = number(optarg, 1, NDS_IO_MAX_IO_CNT);
			break;
		case 's':
		case 'P':
			if (have_size)
				return false;
			opt->size_mib = number(optarg, 2, 8192);
			opt->size_is_payload = c == 'P';
			have_size = true;
			break;
		case 'n':
			opt->iterations = number(optarg, 1, 1000);
			have_iterations = true;
			break;
		case 'w':
			opt->warmup = number(optarg, 0, 1000);
			have_warmup = true;
			break;
		case 'q':
			opt->aio_depth = number(optarg, 1, 256);
			break;
		case 'r':
			opt->registered = true;
			break;
		default:
			return false;
		}
	}
	if (!have_path || !have_extent || argc - optind != (opt->file ? 0 : 1) ||
	    opt->device == UINT_MAX || opt->size_mib == UINT_MAX ||
	    (uint64_t)opt->size_mib * MIB > SIZE_MAX - ALIGN ||
	    opt->iterations == UINT_MAX || opt->warmup == UINT_MAX || opt->aio_depth == UINT_MAX)
		return false;
	if (opt->skip_fallocate && (!opt->file || opt->path == LIBAIO))
		return false;
	if (opt->file && !opt->written) {
		/* One pass converts the unwritten extents. */
		if (!have_warmup)
			opt->warmup = 0;
		if (!have_iterations)
			opt->iterations = 1;
		if (opt->warmup || opt->iterations != 1)
			return false;
	}
	opt->dir = opt->file ? NULL : argv[optind];
	if (opt->path == LIBAIO) {
		if (opt->written || opt->vector_kib || opt->iov_batch ||
		    opt->iov_seed || have_gap || opt->iodepth || opt->registered)
			return false;
		depth = opt->aio_depth;
	} else {
		if ((opt->path == NDS && !opt->written) || opt->vector_kib % (ALIGN / KIB) ||
		    opt->iov_batch == UINT_MAX || opt->iodepth == UINT_MAX ||
		    opt->iov_seed == UINT_MAX || opt->gap_kib % (ALIGN / KIB))
			return false;
		if (!opt->vector_kib)
			opt->vector_kib = 16;
		if (!opt->iov_batch)
			opt->iov_batch = 16;
		if (!opt->iodepth)
			opt->iodepth = 32;
		depth = opt->iodepth;
	}
	if (!opt->completion_batch)
		opt->completion_batch = depth < DEFAULT_COMPLETION_BATCH ?
					depth : DEFAULT_COMPLETION_BATCH;
	return opt->completion_batch <= depth;
}

static int scratch_fd(const char *dir)
{
	char *path = NULL;
	int fd, direct;

	if (asprintf(&path, "%s/nds-write-bench.XXXXXX", dir) < 0)
		return -ENOMEM;
	fd = mkostemp(path, O_CLOEXEC);
	if (fd < 0) {
		direct = -errno;
	} else {
		direct = open(path, O_RDWR | O_DIRECT | O_CLOEXEC);
		if (direct < 0)
			direct = -errno;
		close(fd);
		if (unlink(path) < 0 && direct >= 0) {
			int err = -errno;

			close(direct);
			direct = err;
		}
	}
	free(path);
	return direct;
}

static int check_file_size(int fd, size_t size)
{
	struct stat st;

	if (fstat(fd, &st) < 0)
		return -errno;
	if (!S_ISREG(st.st_mode) || st.st_size < 0 || (uint64_t)st.st_size != size) {
		fprintf(stderr, "preallocated target must be a regular file of %zu bytes\n", size);
		return -EINVAL;
	}
	return 0;
}

static bool overlaps_nds_payload(const struct nds_queue *queue, uint64_t start, uint64_t end)
{
	uint64_t request = start / queue->stride;

	if (request >= queue->request_count)
		return false;
	if (start % queue->stride < queue->request_size)
		return true;
	return ++request < queue->request_count && end > request * queue->stride;
}

static int check_extents(int fd, uint64_t size, bool written, const struct nds_queue *queue)
{
	enum { MAX_EXTENTS = 128 };
	struct fiemap *map = calloc(1, sizeof(*map) + MAX_EXTENTS * sizeof(struct fiemap_extent));
	uint64_t position = 0;
	int ret = 0;

	if (!map)
		return -ENOMEM;
	while (position < size) {
		unsigned int i;

		map->fm_start = position;
		map->fm_length = size - position;
		map->fm_extent_count = MAX_EXTENTS;
		if (ioctl(fd, FS_IOC_FIEMAP, map) < 0) {
			ret = -errno;
			break;
		}
		if (!map->fm_mapped_extents || map->fm_mapped_extents > MAX_EXTENTS) {
			ret = -ENODATA;
			break;
		}
		for (i = 0; i < map->fm_mapped_extents && position < size; i++) {
			const struct fiemap_extent *extent = &map->fm_extents[i];
			uint64_t end = extent->fe_logical + extent->fe_length;
			uint32_t invalid = FIEMAP_EXTENT_UNKNOWN | FIEMAP_EXTENT_DELALLOC |
					   FIEMAP_EXTENT_SHARED;
			bool unwritten = extent->fe_flags & FIEMAP_EXTENT_UNWRITTEN;
			bool check_state = !queue || overlaps_nds_payload(queue, position, end);

			if (extent->fe_logical > position || end <= position ||
			    (extent->fe_flags & invalid) || (check_state && unwritten == written)) {
				fprintf(stderr,
					"FIEMAP: expected %s extent at byte %llu, flags 0x%x\n",
					written ? "written" : "unwritten",
					(unsigned long long)position, extent->fe_flags);
				ret = -ENODATA;
				goto out;
			}
			position = end;
		}
	}
out:
	free(map);
	return ret;
}

static size_t block_size(size_t size, size_t offset)
{
	size_t remaining = size - offset;

	return remaining < AIO_CHUNK ? remaining : AIO_CHUNK;
}

static int prepare_file(int fd, size_t size, bool written, void *buffer)
{
	size_t offset;

	if (ftruncate(fd, 0) < 0 || fallocate(fd, 0, 0, size) < 0)
		return -errno;
	if (written) {
		memset(buffer, 0, AIO_CHUNK);
		for (offset = 0; offset < size; offset += AIO_CHUNK) {
			size_t count = block_size(size, offset);
			ssize_t ret = pwrite(fd, buffer, count, offset);

			if (ret != (ssize_t)count)
				return ret < 0 ? -errno : -EIO;
		}
		if (fdatasync(fd) < 0)
			return -errno;
	}
	return check_extents(fd, size, written, NULL);
}

/* Each 4 KiB block carries its source offset and a nonzero fill pattern. */
static void fill_payload(void *buffer, size_t offset, size_t length, uint64_t seed)
{
	size_t block;

	memset(buffer, 0xa5, length);
	for (block = 0; block < length; block += ALIGN) {
		uint64_t tag = (offset + block) ^ seed;

		memcpy((char *)buffer + block, &tag, sizeof(tag));
	}
}

static int seed_payload(const struct xds_hbm_buf *hbm, void *host, size_t size,
			void *buffer, uint64_t seed)
{
	size_t offset;

	for (offset = 0; offset < size; offset += AIO_CHUNK) {
		size_t count = block_size(size, offset);
		int ret;

		if (host) {
			fill_payload((char *)host + offset, offset, count, seed);
			continue;
		}
		fill_payload(buffer, offset, count, seed);
		ret = xds_hbm_memcpy_h2d((char *)hbm->addr + offset, buffer, count);
		if (ret)
			return ret;
	}
	return 0;
}

/* Shuffle the HBM offsets once. Each vector still has its own source buffer. */
static void shuffle_iov(struct nds_io_vec *iov, size_t count, uint32_t seed)
{
	while (count > 1) {
		uint64_t addr = iov[count - 1].buf_addr;
		size_t other;

		seed ^= seed << 13;
		seed ^= seed >> 17;
		seed ^= seed << 5;
		other = seed % count;
		iov[count - 1].buf_addr = iov[other].buf_addr;
		iov[other].buf_addr = addr;
		count--;
	}
}

static void expected_nds_data(const struct nds_queue *queue, void *buf, size_t offset,
			      size_t len, uint64_t seed)
{
	size_t block;

	memset(buf, 0, len);
	for (block = 0; block < len; block += ALIGN) {
		size_t file_offset = offset + block;
		size_t request = file_offset / queue->stride;
		size_t within = file_offset % queue->stride;
		const struct nds_io_vec *iov;
		size_t source_offset;

		if (request >= queue->request_count)
			break;
		if (within >= queue->request_size)
			continue;
		iov = queue->slots[queue->request_slots[request]].iov;
		source_offset = iov[within / queue->iov_size].buf_addr - queue->source_addr;
		source_offset += within % queue->iov_size;
		fill_payload((char *)buf + block, source_offset, ALIGN, seed);
	}
}

static int verify_file(int fd, size_t size, void *expected, void *readback,
		       const struct nds_queue *queue, bool written, uint64_t seed)
{
	size_t offset;
	int ret = check_extents(fd, size, true, written ? NULL : queue);

	if (ret)
		return ret;
	for (offset = 0; offset < size; offset += AIO_CHUNK) {
		size_t count = block_size(size, offset);
		ssize_t bytes = pread(fd, readback, count, offset);

		if (bytes != (ssize_t)count)
			return bytes < 0 ? -errno : -EIO;
		if (queue)
			expected_nds_data(queue, expected, offset, count, seed);
		else
			fill_payload(expected, offset, count, seed);
		if (memcmp(expected, readback, count)) {
			fprintf(stderr, "readback mismatch at or after byte %zu\n", offset);
			return -EIO;
		}
	}
	return 0;
}

static int load_libaio(struct libaio *aio, unsigned int depth)
{
	aio->handle = dlopen("libaio.so.1", RTLD_NOW | RTLD_LOCAL);
	if (!aio->handle) {
		fprintf(stderr, "libaio: %s\n", dlerror());
		return -ENOENT;
	}
	aio->setup = dlsym(aio->handle, "io_setup");
	aio->destroy = dlsym(aio->handle, "io_destroy");
	aio->submit = dlsym(aio->handle, "io_submit");
	aio->getevents = dlsym(aio->handle, "io_getevents");
	if (!aio->setup || !aio->destroy || !aio->submit || !aio->getevents)
		return -EOPNOTSUPP;
	return aio->setup(depth, &aio->ctx);
}

static int write_libaio(const struct libaio *aio, int fd, const void *host,
			size_t size, unsigned int depth, unsigned int completion_batch,
			struct io_event *events)
{
	size_t offset = 0;
	unsigned int pending = 0;

	while (offset < size || pending) {
		unsigned int batch;
		int ret, i;

		while (offset < size && pending < depth) {
			size_t count = block_size(size, offset);
			struct iocb cb = {
				.aio_data = count,
				.aio_lio_opcode = IOCB_CMD_PWRITE,
				.aio_fildes = fd,
				.aio_buf = (uintptr_t)((const char *)host + offset),
				.aio_nbytes = count,
				.aio_offset = offset,
			};
			struct iocb *list[] = { &cb };

			ret = aio->submit(aio->ctx, 1, list);
			if (ret == -EINTR)
				continue;
			if (ret == -EAGAIN && pending)
				break;
			if (ret != 1)
				return ret < 0 ? ret : -EIO;
			offset += count;
			pending++;
		}
		batch = pending < completion_batch ? pending : completion_batch;
		do {
			struct timespec timeout = { .tv_sec = 120 };

			ret = aio->getevents(aio->ctx, batch, batch, events, &timeout);
		} while (ret == -EINTR);
		if (ret <= 0)
			return ret ? ret : -ETIMEDOUT;
		if ((unsigned int)ret > batch)
			return -EIO;
		for (i = 0; i < ret; i++) {
			if (events[i].res < 0)
				return events[i].res;
			if ((uint64_t)events[i].res != events[i].data || events[i].res2)
				return -EIO;
		}
		pending -= ret;
	}
	return 0;
}

static int reap_nds(struct nds_queue *queue, unsigned int batch)
{
	int ret, i;

	do {
		struct timespec timeout = { .tv_sec = 120 };

		ret = nds_io_getevents(queue->ctx, batch, batch, queue->events, &timeout);
	} while (ret == -EINTR);
	if (ret <= 0)
		return ret ? ret : -ETIMEDOUT;
	if ((unsigned int)ret > batch)
		return -EIO;
	for (i = 0; i < ret; i++) {
		const struct nds_io_event *event = &queue->events[i];

		if (event->res < 0)
			return event->res;
		if (event->user_data >= queue->depth || !queue->busy[event->user_data] ||
		    (uint64_t)event->res != queue->request_size)
			return -EIO;
		queue->busy[event->user_data] = false;
	}
	return ret;
}

static int submit_nds(struct nds_queue *queue, size_t request, unsigned int count)
{
	unsigned int i;
	int ret;

	for (i = 0; i < count; i++)
		queue->submit[i].offset = (request + i) * queue->stride;
	ret = nds_io_submit(queue->ctx, count, queue->submit);
	if (ret < 0)
		return ret;
	if ((unsigned int)ret != count) {
		fprintf(stderr, "NDS submit at request %zu accepted %d of %u IOCBs\n",
			request, ret, count);
		return -EIO;
	}
	for (i = 0; i < count; i++) {
		unsigned int slot = queue->submit[i].user_data;

		queue->busy[slot] = true;
		queue->request_slots[request + i] = slot;
	}
	return 0;
}

static int write_nds(struct nds_queue *queue)
{
	size_t request = queue->depth;
	unsigned int pending = queue->depth;
	int ret;

	memcpy(queue->submit, queue->slots, queue->depth * sizeof(*queue->slots));
	ret = submit_nds(queue, 0, pending);
	if (ret)
		return ret;

	while (pending) {
		unsigned int batch = pending < queue->completion_batch ? pending :
				     queue->completion_batch;
		size_t remaining = queue->request_count - request;
		unsigned int refill, i;

		ret = reap_nds(queue, batch);
		if (ret < 0)
			return ret;
		pending -= ret;
		refill = remaining < (size_t)ret ? remaining : (unsigned int)ret;
		if (!refill)
			continue;
		for (i = 0; i < refill; i++)
			queue->submit[i] = queue->slots[queue->events[i].user_data];
		ret = submit_nds(queue, request, refill);
		if (ret)
			return ret;
		request += refill;
		pending += refill;
	}
	return 0;
}

static double seconds(const struct timespec *start, const struct timespec *end)
{
	return (double)(end->tv_sec - start->tv_sec) +
	       (double)(end->tv_nsec - start->tv_nsec) / 1e9;
}

static int run(const struct options *opt, int fd)
{
	size_t size = (size_t)opt->size_mib * MIB;
	size_t iov_size = (size_t)opt->vector_kib * KIB;
	struct nds_io_ctx_param params = { .max_io_cnt = opt->iodepth };
	struct nds_init_param init = { 0 };
	struct nds_fs_desc fs = { .fs_fd = &fd, .fs_fd_cnt = 1 };
	struct nds_mem_range range = { 0 };
	struct nds_mem_desc mem = { .ranges = &range, .nr = 1 };
	struct nds_queue queue = {
		.depth = opt->iodepth,
		.completion_batch = opt->completion_batch,
	};
	size_t payload_size = size, source_size = size;
	struct xds_hbm_buf hbm = { 0 };
	struct nds_io_vec *iov = NULL;
	struct io_event *events = NULL;
	struct libaio aio = { 0 };
	void *expected = NULL, *readback = NULL, *host = NULL;
	bool initialized = false, fs_registered = false, mem_registered = false;
	const char *step = "allocate verification buffers";
	double total_rate = 0;
	unsigned int i;
	int ret, cleanup;

	if (opt->path != LIBAIO) {
		size_t gap = (size_t)opt->gap_kib * KIB;

		step = "validate NDS file and queue geometry";
		if (opt->iov_batch > size / iov_size) {
			ret = -EINVAL;
			goto out;
		}
		queue.iov_size = iov_size;
		queue.request_size = opt->iov_batch * iov_size;
		if (gap > SIZE_MAX - queue.request_size) {
			ret = -EOVERFLOW;
			goto out;
		}
		queue.stride = queue.request_size + gap;
		if (opt->size_is_payload) {
			if (size % queue.request_size) {
				fprintf(stderr, "payload must be a multiple of the IOCB size\n");
				ret = -EINVAL;
				goto out;
			}
			queue.request_count = size / queue.request_size;
		} else {
			queue.request_count = (size - queue.request_size) / queue.stride + 1;
		}
		if (queue.request_count < queue.depth) {
			fprintf(stderr, "file needs room for %u full IOCBs and their gaps\n",
				queue.depth);
			ret = -EINVAL;
			goto out;
		}
		payload_size = queue.request_count * queue.request_size;
		source_size = queue.depth * queue.request_size;
		if (opt->size_is_payload) {
			if (gap && queue.request_count - 1 > (SIZE_MAX - size) / gap) {
				ret = -EOVERFLOW;
				goto out;
			}
			size += (queue.request_count - 1) * gap;
		}
	}
	if (opt->file) {
		step = "validate preallocated file";
		ret = check_file_size(fd, size);
		if (ret)
			goto out;
	}

	step = "allocate verification buffers";
	ret = -posix_memalign(&expected, ALIGN, AIO_CHUNK);
	if (ret)
		goto out;
	ret = -posix_memalign(&readback, ALIGN, AIO_CHUNK);
	if (ret)
		goto out;
	if (opt->path == LIBAIO) {
		step = "set up libaio";
		ret = load_libaio(&aio, opt->aio_depth);
		if (ret)
			goto out;
		step = "allocate libaio buffers";
		ret = -posix_memalign(&host, ALIGN, size);
		if (ret)
			goto out;
		events = calloc(opt->completion_batch, sizeof(*events));
		if (!events) {
			ret = -ENOMEM;
			goto out;
		}
	} else {
		size_t vector_count = (size_t)opt->iodepth * opt->iov_batch;

		step = "allocate HBM and vectors";
		ret = xds_hbm_alloc_with_acl(&hbm, opt->device, source_size,
					     XDS_ACL_MEM_MALLOC_HUGE_FIRST,
					     getenv("NDS_LIB_ENV_ASCEND_ACL_LIB"));
		if (ret)
			goto out;
		range.addr = (uintptr_t)hbm.addr;
		range.size = source_size;
		queue.source_addr = range.addr;
		iov = calloc(vector_count, sizeof(*iov));
		queue.slots = calloc(queue.depth, sizeof(*queue.slots));
		queue.submit = calloc(queue.depth, sizeof(*queue.submit));
		queue.events = calloc(queue.completion_batch, sizeof(*queue.events));
		queue.busy = calloc(queue.depth, sizeof(*queue.busy));
		queue.request_slots = calloc(queue.request_count, sizeof(*queue.request_slots));
		if (!iov || !queue.slots || !queue.submit || !queue.events ||
		    !queue.busy || !queue.request_slots) {
			ret = -ENOMEM;
			goto out;
		}
		for (i = 0; i < vector_count; i++) {
			iov[i].buf_addr = range.addr + i * iov_size;
			iov[i].buf_len = iov_size;
		}
		if (opt->iov_seed)
			shuffle_iov(iov, vector_count, opt->iov_seed);
		for (i = 0; i < queue.depth; i++) {
			queue.slots[i] = (struct nds_io_cb) {
				.opcode = NDS_IO_OP_PWRITE, .obj.fd = fd, .user_data = i,
				.rw_flags = opt->registered ? NDS_IO_F_REGISTERED_MEM : 0,
				.iov = &iov[(size_t)i * opt->iov_batch], .iov_cnt = opt->iov_batch,
			};
		}
		step = "initialize NDS";
		ret = nds_init(&init);
		if (ret)
			goto out;
		initialized = true;
		if (opt->path == NDS) {
			step = "register scratch filesystem";
			ret = nds_register_fs(&fs);
			if (ret)
				goto out;
			fs_registered = true;
		}
		if (opt->registered) {
			step = "register HBM";
			ret = nds_register_mem(&mem);
			if (ret)
				goto out;
			mem_registered = true;
		}
		step = "create NDS context";
		ret = nds_io_new_ctx(&params, &queue.ctx);
		if (ret)
			goto out;
	}
	if (!opt->file) {
		step = "seed write payload";
		ret = seed_payload(&hbm, host, source_size, expected, 0);
		if (ret)
			goto out;
	}
	printf("path=%s extent=%s size=%zu payload_bytes=%zu completion_batch=%u",
	       opt->path == FALLBACK ? "fallback" : opt->path == NDS ? "nds" : "libaio",
	       opt->written ? "written" : "unwritten", size, payload_size, opt->completion_batch);
	if (opt->path == LIBAIO) {
		printf(" aio_chunk_bytes=%d aio_depth=%u", AIO_CHUNK, opt->aio_depth);
	} else {
		printf(" iov_bytes=%zu iov_count=%u iodepth=%u hbm_bytes=%zu registered=%d",
		       iov_size, opt->iov_batch, queue.depth, source_size, opt->registered);
		printf(" requests=%zu gap_bytes=%zu iov_seed=%u",
		       queue.request_count, queue.stride - queue.request_size, opt->iov_seed);
	}
	if (opt->file)
		printf(" preallocated=1 skip_fallocate=%d", opt->skip_fallocate);
	putchar('\n');
	for (i = 0; i < opt->warmup + opt->iterations; i++) {
		struct timespec start, end;
		uint64_t seed = opt->file ? i + 1 : 0;
		double elapsed, rate;

		if (opt->file) {
			step = "verify external file extents";
			ret = check_extents(fd, size, opt->written, NULL);
			if (ret)
				goto out;
			step = "seed write payload";
			ret = seed_payload(&hbm, host, source_size, expected, seed);
		} else {
			step = "prepare and verify initial file extents";
			ret = prepare_file(fd, size, opt->written, expected);
		}
		if (ret)
			goto out;
		step = "write and reap completion";
		skip_fallocate = opt->skip_fallocate;
		clock_gettime(CLOCK_MONOTONIC, &start);
		if (opt->path == LIBAIO)
			ret = write_libaio(&aio, fd, host, size, opt->aio_depth,
					   opt->completion_batch, events);
		else
			ret = write_nds(&queue);
		clock_gettime(CLOCK_MONOTONIC, &end);
		skip_fallocate = false;
		if (ret)
			goto out;
		step = "verify written extents and direct readback";
		ret = verify_file(fd, size, expected, readback,
				  queue.ctx ? &queue : NULL, opt->written, seed);
		if (ret)
			goto out;
		elapsed = seconds(&start, &end);
		rate = payload_size / elapsed / 1e9;
		printf("%s %u: %.3f GB/s in %.6f s (data verified)\n",
		       i < opt->warmup ? "warmup" : "run",
		       i < opt->warmup ? i + 1 : i - opt->warmup + 1,
		       rate, elapsed);
		fflush(stdout);
		if (i >= opt->warmup)
			total_rate += rate;
	}
	printf("mean: %.3f GB/s\n", total_rate / opt->iterations);
out:
	if (ret)
		fprintf(stderr, "%s failed: %d\n", step, ret);
	if (queue.ctx) {
		cleanup = nds_io_destroy_ctx(queue.ctx);
		if (!ret)
			ret = cleanup;
	}
	if (mem_registered) {
		cleanup = nds_unregister_mem(&mem);
		if (!ret)
			ret = cleanup;
	}
	if (fs_registered) {
		cleanup = nds_unregister_fs(&fs);
		if (!ret)
			ret = cleanup;
	}
	if (initialized)
		nds_exit();
	if (aio.ctx) {
		cleanup = aio.destroy(aio.ctx);
		if (!ret)
			ret = cleanup;
	}
	if (aio.handle)
		dlclose(aio.handle);
	xds_hbm_free(&hbm);
	free(events);
	free(queue.request_slots);
	free(queue.busy);
	free(queue.events);
	free(queue.submit);
	free(queue.slots);
	free(iov);
	free(host);
	free(readback);
	free(expected);
	return ret;
}

int main(int argc, char **argv)
{
	struct options opt;
	const char *d2h = getenv("NDS_LIB_ENV_WRITE_FB_D2H");
	int fd, ret;

	if (argc == 2 && !strcmp(argv[1], "--help")) {
		fprintf(stdout, "Usage: %s (SCRATCH_DIR | --file PATH) ",
			argv[0]);
		fputs("--path fallback|nds|libaio ", stdout);
		fputs("--extent written|unwritten [--size-mib N | --payload-mib N]\n", stdout);
		fputs("[--iterations N] [--warmup N] [--device N] [--register-hbm] ", stdout);
		fputs("[--aio-depth N]\n", stdout);
		fputs("NDS options: --iodepth N (32), --iov-batch N (16), ", stdout);
		fputs("--iov-kib N (16, multiple of 4), --gap-kib N (4, multiple of 4).\n", stdout);
		fputs("--iov-seed N shuffles HBM vector addresses with a fixed seed.\n", stdout);
		fputs("--completion-batch N waits for N completions before refilling.\n", stdout);
		fputs("It defaults to the smaller of 8 and the queue depth.\n", stdout);
		fputs("--size-mib counts gaps. --payload-mib adds gaps to file size.\n", stdout);
		fputs("The file must fit one full queue and the gaps between writes.\n", stdout);
		fputs("--file writes an existing file with the exact calculated size.\n", stdout);
		fputs("Prepare unwritten files for one measured pass with no warmup.\n", stdout);
		fputs("--skip-fallocate skips per-IOCB allocation in NDS --file mode.\n", stdout);
		return 0;
	}
	if (!parse_options(argc, argv, &opt)) {
		fputs("Invalid benchmark arguments. See --help. ", stderr);
		fputs("NDS requires written extents. libaio requires unwritten extents. ", stderr);
		fputs("NDS vector sizes must be multiples of 4 KiB.\n", stderr);
		return 2;
	}
	if (opt.path == FALLBACK && d2h && strcmp(d2h, "thread")) {
		fprintf(stderr, "The HBM fallback benchmark requires the ACL thread backend.\n");
		return 2;
	}

	if (opt.file) {
		fd = open(opt.file, O_RDWR | O_DIRECT | O_CLOEXEC | O_NONBLOCK);
		if (fd < 0)
			fd = -errno;
	} else {
		fd = scratch_fd(opt.dir);
	}
	if (fd < 0) {
		fprintf(stderr, "open benchmark direct-I/O file failed: %d\n", fd);
		return 1;
	}
	use_raw_nds = opt.path == NDS;
	ret = run(&opt, fd);
	close(fd);
	return ret ? 1 : 0;
}
