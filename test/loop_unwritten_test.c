#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "file_p2p_api.h"

#define PATTERN_SIZE (1U << 20)
#define SEED_OFFSET (8U << 20)
#define SCRATCH_OFFSET (16U << 20)
/* Loop-device offsets inside the unwritten backing file. */
#define WRITE_OFFSET (4U << 20)
#define NEVER_OFFSET (40U << 20)
#define ALIGNMENT 4096UL

static int failures;

static void pass(const char *name, long got, long want)
{
	if (got == want) {
		printf("api=c case=%s ret=%ld expected=%ld\n", name, got, want);
		return;
	}
	fprintf(stderr, "FAIL %s: got %ld, want %ld\n", name, got, want);
	failures++;
}

static void fill_pattern(unsigned char *buffer, size_t length, uint64_t seed)
{
	size_t i;

	for (i = 0; i < length; i++)
		buffer[i] = (unsigned char)((i * 131 + (i >> 8) * 17 + seed * 29) & 0xff);
}

static int full_pread(int fd, void *buffer, size_t length, off_t offset)
{
	unsigned char *out = buffer;
	size_t done = 0;

	while (done < length) {
		ssize_t got = pread(fd, out + done, length - done, offset + (off_t)done);

		if (got < 0)
			return -errno;
		if (got == 0)
			return -EIO;
		done += (size_t)got;
	}
	return 0;
}

static int full_pwrite(int fd, const void *buffer, size_t length, off_t offset)
{
	const unsigned char *in = buffer;
	size_t done = 0;

	while (done < length) {
		ssize_t put = pwrite(fd, in + done, length - done, offset + (off_t)done);

		if (put < 0)
			return -errno;
		if (put == 0)
			return -EIO;
		done += (size_t)put;
	}
	return 0;
}

static int odirect_write(const char *path, const unsigned char *data, size_t length, off_t offset)
{
	unsigned char *window;
	int fd;
	int err = 0;

	fd = open(path, O_WRONLY | O_DIRECT | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	if (posix_memalign((void **)&window, ALIGNMENT, length))
		err = -ENOMEM;
	if (!err) {
		memcpy(window, data, length);
		err = full_pwrite(fd, window, length, offset);
		free(window);
	}
	close(fd);
	return err;
}

static int verify_direct(const char *path, const unsigned char *expected, size_t length,
			 off_t offset, const char *name)
{
	unsigned char *window;
	int fd;
	int err;

	fd = open(path, O_RDONLY | O_DIRECT | O_CLOEXEC);
	if (fd < 0) {
		pass(name, -errno, 0);
		return -errno;
	}
	if (posix_memalign((void **)&window, ALIGNMENT, length)) {
		close(fd);
		pass(name, -ENOMEM, 0);
		return -ENOMEM;
	}
	memset(window, 0, length);
	err = full_pread(fd, window, length, offset);
	close(fd);
	if (!err && memcmp(window, expected, length))
		err = -EILSEQ;
	free(window);
	pass(name, err, 0);
	return err;
}

/* Assert that [offset, offset + length) of the file maps to contiguous
 * FIEMAP extents that are all unwritten.
 */
static int verify_unwritten_range(const char *path, off_t offset, off_t length)
{
	unsigned int max_extents = length / 512 + 1;
	struct fiemap *fm = calloc(1, sizeof(*fm) +
				    max_extents * sizeof(struct fiemap_extent));
	uint64_t next = (uint64_t)offset;
	uint64_t end = (uint64_t)offset + (uint64_t)length;
	unsigned int i;
	int fd;
	int err = -ENOMEM;

	if (!fm)
		return err;
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		err = -errno;
		goto out;
	}
	fm->fm_start = (uint64_t)offset;
	fm->fm_length = (uint64_t)length;
	fm->fm_extent_count = max_extents;
	err = ioctl(fd, FS_IOC_FIEMAP, fm) ? -errno : 0;
	close(fd);
	if (err)
		goto out;
	err = -ENODATA;
	for (i = 0; i < fm->fm_mapped_extents && next < end; i++) {
		const struct fiemap_extent *ex = &fm->fm_extents[i];

		if (ex->fe_logical != next || !ex->fe_length)
			goto out;
		if (!(ex->fe_flags & FIEMAP_EXTENT_UNWRITTEN)) {
			err = -EINVAL;
			goto out;
		}
		next += ex->fe_length < end - next ? ex->fe_length : end - next;
	}
	if (next == end)
		err = 0;
out:
	free(fm);
	return err;
}

static int xds_rw(int dev_fd, unsigned int op, const char *path, unsigned long offset,
		  unsigned long cmb_va, unsigned long length)
{
	struct p2p_iov iov = { .addr = cmb_va, .size = length };
	struct io_parameter param = {
		.op = op,
		.file_name = path,
		.file_offset = offset,
		.iov = &iov,
		.iov_nr = 1,
		.host_pid = getpid(),
	};
	int err = rw_file(dev_fd, &param);

	if (err)
		return err;
	return drain_io(dev_fd);
}

/* Poison the CMB through the scratch device, XDS-read the loop range into
 * the CMB, XDS-write the result to the scratch device, and compare the
 * scratch content against the expected pattern through O_DIRECT.
 */
static int read_loop_via_scratch(int dev_fd, const char *loop_dev,
				 const char *scratch_dev, unsigned long offset,
				 unsigned long cmb_va,
				 const unsigned char *poison, size_t length,
				 const unsigned char *expected, const char *name)
{
	int err;

	err = odirect_write(scratch_dev, poison, length, SEED_OFFSET);
	if (!err)
		err = xds_rw(dev_fd, P2P_IO_READ, scratch_dev, SEED_OFFSET,
			     cmb_va, length);
	if (!err)
		err = xds_rw(dev_fd, P2P_IO_READ, loop_dev, offset, cmb_va, length);
	if (!err)
		err = xds_rw(dev_fd, P2P_IO_WRITE, scratch_dev, SCRATCH_OFFSET,
			     cmb_va, length);
	if (err) {
		pass(name, err, 0);
		return err;
	}
	return verify_direct(scratch_dev, expected, length, SCRATCH_OFFSET, name);
}

int main(int argc, char **argv)
{
	static const struct option options[] = {
		{ "topology", required_argument, NULL, 't' },
		{ "backing", required_argument, NULL, 'b' },
		{ "scratch", required_argument, NULL, 's' },
		{ "cmb-va", required_argument, NULL, 'a' },
		{ NULL, 0, NULL, 0 },
	};
	const char *topology = NULL;
	const char *backing = NULL;
	const char *scratch = NULL;
	unsigned long cmb_va = 0;
	unsigned char *pattern;
	unsigned char *poison;
	int dev_fd = -1;
	int option;
	int err;

	while ((option = getopt_long(argc, argv, "t:b:s:a:h", options, NULL)) != -1) {
		switch (option) {
		case 't':
			topology = optarg;
			break;
		case 'b':
			backing = optarg;
			break;
		case 's':
			scratch = optarg;
			break;
		case 'a':
			cmb_va = strtoul(optarg, NULL, 0);
			break;
		default:
			fprintf(stderr,
				"Usage: %s --topology <loop-dev> "
				"--backing <backing-file> --scratch <raw-bdev> "
				"--cmb-va <bytes>\n",
				argv[0]);
			return EXIT_FAILURE;
		}
	}
	if (!topology || !backing || !scratch || !cmb_va || optind != argc)
		return EXIT_FAILURE;

	{
		struct stat loop_st, backing_st, scratch_st;

		if (stat(topology, &loop_st) || stat(backing, &backing_st) ||
		    stat(scratch, &scratch_st))
			return EXIT_FAILURE;
		if (!S_ISBLK(loop_st.st_mode) || !S_ISREG(backing_st.st_mode) ||
		    !S_ISBLK(scratch_st.st_mode) ||
		    loop_st.st_rdev == scratch_st.st_rdev) {
			fprintf(stderr,
				"require a loop block device, a regular backing "
				"file, and a distinct scratch device\n");
			return EXIT_FAILURE;
		}
	}

	pattern = malloc(PATTERN_SIZE);
	poison = malloc(PATTERN_SIZE);
	if (!pattern || !poison) {
		fprintf(stderr, "pattern allocation failed\n");
		free(pattern);
		free(poison);
		return EXIT_FAILURE;
	}
	fill_pattern(pattern, PATTERN_SIZE, 0x2222);
	fill_pattern(poison, PATTERN_SIZE, 0xDEAD);

	dev_fd = new_p2p_fd();
	if (dev_fd < 0) {
		fprintf(stderr, "new_p2p_fd failed: %d\n", dev_fd);
		free(pattern);
		free(poison);
		return EXIT_FAILURE;
	}

	pass("backing-unwritten-before",
	     verify_unwritten_range(backing, WRITE_OFFSET, PATTERN_SIZE), 0);

	err = add_topo(dev_fd, scratch);
	pass("add-scratch-topo", err, 0);
	if (!err)
		err = add_topo(dev_fd, topology);
	pass("add-loop-topo", err, 0);

	/* Seed the CMB with the pattern through the scratch device, then
	 * raw XDS-write it into the unwritten extent of the backing file.
	 * The write bypasses the filesystem, so the extent must stay
	 * unwritten.
	 */
	if (!err)
		err = odirect_write(scratch, pattern, PATTERN_SIZE, SEED_OFFSET);
	pass("seed-scratch", err, 0);
	if (!err)
		err = xds_rw(dev_fd, P2P_IO_READ, scratch, SEED_OFFSET, cmb_va,
			     PATTERN_SIZE);
	pass("seed-cmb", err, 0);
	if (!err)
		err = xds_rw(dev_fd, P2P_IO_WRITE, topology, WRITE_OFFSET, cmb_va,
			     PATTERN_SIZE);
	pass("unwritten-xds-write", err, 0);

	pass("backing-still-unwritten",
	     verify_unwritten_range(backing, WRITE_OFFSET, PATTERN_SIZE), 0);

	if (!err)
		read_loop_via_scratch(dev_fd, topology, scratch, WRITE_OFFSET,
				      cmb_va, poison, PATTERN_SIZE, pattern,
				      "unwritten-readback-initial");

	/* Drop the only topology pin and register again. Before the
	 * unwritten-bitmap removal the rebuilt topology lost the shadow
	 * write state and this read returned zeros.
	 */
	if (!err)
		err = del_topo(dev_fd, topology);
	pass("del-loop-topo", err, 0);
	if (!err)
		err = add_topo(dev_fd, topology);
	pass("re-add-loop-topo", err, 0);
	if (!err)
		read_loop_via_scratch(dev_fd, topology, scratch, WRITE_OFFSET,
				      cmb_va, poison, PATTERN_SIZE, pattern,
				      "unwritten-readback-readd");

	/* A read of a never-written unwritten range must complete. The
	 * content is undefined by contract, so only assert completion.
	 */
	if (!err) {
		int read_err = xds_rw(dev_fd, P2P_IO_READ, topology, NEVER_OFFSET,
				      cmb_va, PATTERN_SIZE);

		pass("never-written-read-completes", read_err, 0);
	}

	del_topo(dev_fd, topology);
	del_topo(dev_fd, scratch);
	close_p2p_fd(dev_fd);
	free(pattern);
	free(poison);
	if (failures) {
		fprintf(stderr, "loop_unwritten_test: %d failure(s)\n", failures);
		return EXIT_FAILURE;
	}
	return EXIT_SUCCESS;
}
