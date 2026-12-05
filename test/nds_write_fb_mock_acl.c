// SPDX-License-Identifier: GPL-2.0
/* Mock CANN ABI for the thread backend tests. */
#define _POSIX_C_SOURCE 200809L
#undef NDEBUG
#include <assert.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

static _Thread_local int bound_device = -1;
static _Atomic int failed_copy, failed_bind, batches, copies;
static _Atomic size_t batch_entries;

void mock_acl_fail_copy(void)
{
	atomic_store(&failed_copy, 1);
}

void mock_acl_fail_bind(void)
{
	atomic_store(&failed_bind, 1);
}

int mock_acl_batch_count(void)
{
	return atomic_load(&batches);
}

int mock_acl_copy_count(void)
{
	return atomic_load(&copies);
}

size_t mock_acl_batch_entries(void)
{
	return atomic_load(&batch_entries);
}

int aclrtGetDevice(int32_t *device)
{
	const char *id = getenv("NDS_TEST_ACL_DEVICE");

	*device = id ? atoi(id) : 0;
	return 0;
}

int aclrtSetDevice(int32_t device)
{
	assert(bound_device == -1);
	if (atomic_exchange(&failed_bind, 0))
		return 70;
	bound_device = device;
	return 0;
}

int aclrtResetDevice(int32_t device)
{
	assert(bound_device == device);
	bound_device = -1;
	return 0;
}

int aclrtMemcpy(void *dst, size_t max, const void *src, size_t size, int kind)
{
	assert(bound_device >= 0 && kind == 2 && max == size);
	atomic_fetch_add(&copies, 1);
	if (atomic_exchange(&failed_copy, 0))
		return 73;
	memcpy(dst, src, size);
	return 0;
}

#ifndef NDS_MOCK_ACL_NO_BATCH
struct mock_location {
	uint32_t id;
	int type;
};

struct mock_attr {
	struct mock_location dst, src;
	uint8_t reserved[16];
};

int aclrtMemcpyBatch(void **dsts, size_t *max_sizes, void **srcs, size_t *sizes,
		     size_t count, struct mock_attr *attrs, size_t *indices,
		     size_t nr_attrs, size_t *failed_index)
{
	size_t i;

	assert(bound_device >= 0 && nr_attrs == 1 && indices[0] == 0 && count > 0);
	assert(attrs[0].src.type == 1 && attrs[0].src.id == (uint32_t)bound_device);
	assert(attrs[0].dst.id == 0);
	if (attrs[0].dst.type != 0) {
		*failed_index = 0;
		return 107000;
	}
	for (i = 0; i < sizeof(attrs[0].reserved); i++)
		assert(attrs[0].reserved[i] == 0);
	atomic_fetch_add(&batches, 1);
	atomic_store(&batch_entries, count);
	if (atomic_exchange(&failed_copy, 0)) {
		*failed_index = 0;
		return 72;
	}
	for (i = 0; i < count; i++) {
		assert(sizes[i] > 0 && max_sizes[i] >= sizes[i]);
		memcpy(dsts[i], srcs[i], sizes[i]);
	}
	return 0;
}
#endif
