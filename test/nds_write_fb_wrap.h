/* SPDX-License-Identifier: GPL-2.0 */
#ifndef NDS_WRITE_FB_WRAP_H_
#define NDS_WRITE_FB_WRAP_H_

#include <sys/stat.h>
#include <sys/types.h>

/* Linker targets for the functions that the tests replace with --wrap. */
int __real_ioctl(int fd, unsigned long request, ...);
int __real_fstat(int fd, struct stat *st);
int __real_fallocate(int fd, int mode, off_t offset, off_t len);
int __real_fallocate64(int fd, int mode, off64_t offset, off64_t len);
long __real_syscall(long n, ...);

#endif
