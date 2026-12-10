// SPDX-License-Identifier: BSD-3-Clause
// ----------------------------------------------------------------------
// Copyright (c) 2016, The Regents of the University of California All
// rights reserved.
// 
// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions are
// met:
// 
//     * Redistributions of source code must retain the above copyright
//       notice, this list of conditions and the following disclaimer.
// 
//     * Redistributions in binary form must reproduce the above
//       copyright notice, this list of conditions and the following
//       disclaimer in the documentation and/or other materials provided
//       with the distribution.
// 
//     * Neither the name of The Regents of the University of California
//       nor the names of its contributors may be used to endorse or
//       promote products derived from this software without specific
//       prior written permission.
// 
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
// "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
// LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
// A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL REGENTS OF THE
// UNIVERSITY OF CALIFORNIA BE LIABLE FOR ANY DIRECT, INDIRECT,
// INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
// BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS
// OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND
// ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR
// TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE
// USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH
// DAMAGE.
// ----------------------------------------------------------------------

/*
 * Filename: riffa.c
 * Version: 2.0
 * Description: Linux PCIe communications API for RIFFA.
 * Author: Matthew Jacobsen
 * History: @mattj: Initial release. Version 2.0.
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <fcntl.h>
#include "riffa.h"

struct fpga_t
{
	int fd;
	int id;
};

// The messages and return values below are the Windows library's (Linux
// prints errno where Windows prints the Win32 error code).

fpga_t * fpga_open(int id) 
{
	fpga_t * fpga;
	fpga_info_list list;
	int i;

	// Allocate space for the fpga_dev
	fpga = (fpga_t *)malloc(sizeof(fpga_t));
	if (fpga == NULL)
		return NULL;
	fpga->id = id;	

	// Open the device file (not inherited by programs this one starts: they
	// would keep the lock and the close-time reset of this handle alive).
	fpga->fd = open("/dev/" DEVICE_NAME, O_RDWR | O_SYNC | O_CLOEXEC);
	if (fpga->fd < 0) {
		printf("Cannot open /dev/" DEVICE_NAME ". Error: %d\n", errno);
		free(fpga); 
		return NULL;
	}

	// The FPGA must exist (as Windows, which finds it by index)
	if (ioctl(fpga->fd, IOCTL_LIST, &list) == 0) {
		for (i = 0; i < list.num_fpgas && i < NUM_FPGAS; ++i) {
			if (list.id[i] == id)
				return fpga;
		}
		printf("No FPGA with id %d\n", id);
	}
	else {
		printf("Error in ioctl: %d\n", errno);
	}
	close(fpga->fd);
	free(fpga);
	return NULL;
}

void fpga_close(fpga_t * fpga) 
{
	if (fpga == NULL) {
		printf("Invalid fpga_t device handle\n");
		return;
	}
	// Close the device file.
	close(fpga->fd);
	free(fpga);
}

/*
 * Converts the result of a send/recv ioctl to the library's return values,
 * the same as the Windows library: words transferred (>= 0); -1000 - words
 * for any error the driver reports for the request (timeout, abort, busy,
 * locked by another handle, invalid argument, device gone, ...); -1 when the
 * request could not reach the driver (bad buffer or handle).
 * The driver reports a timeout or abort as -100 - words. The kernel returns
 * small negative values as errors, so glibc's ioctl() turns -100 - words into
 * -1 with errno = 100 + words; larger word counts arrive unchanged. The other
 * errors the driver and the kernel return on this path are all below 100.
 * Prints the Windows messages ("Operation timed out or was aborted" unless
 * quietTimeout; what = "send" or "recv" for the other errors).
 */
static int chnl_io_result(int rc, const char * what, int chnl, int destoff,
	long long timeout, int quietTimeout)
{
	int err = errno;

	if (rc >= 0)
		return rc;
	if ((rc == -1 && err >= 100) || rc <= -100) {
		if (!quietTimeout)
			printf("Operation timed out or was aborted\n");
		return (rc == -1 ? -1000 - (err - 100) : -1000 - (-100 - rc));
	}
	if (err == EFAULT || err == EBADF || err == ENOTTY) {
		printf("Error in ioctl: %d\n", err);
		return -1;
	}
	if (destoff >= 0)
		printf("Error in %s. Chnl: %d, offset: %d, Timeout: %lld, errno: %d\n", what, chnl, destoff, timeout, err);
	else
		printf("Error in %s. Chnl: %d, Timeout: %lld, errno: %d\n", what, chnl, timeout, err);
	return -1000;
}

int fpga_send(fpga_t * fpga, int chnl, void * data, int len, int destoff,
	int last, long long timeout)
{
	fpga_chnl_io io;

	if (fpga == NULL) {
		printf("Invalid fpga_t device handle\n");
		return -1;
	}
	io.id = fpga->id;
	io.chnl = chnl;
	io.len = len;
	io.offset = destoff;
	io.last = last;
	io.timeout = timeout;
	io.data = (char *)data;

	return chnl_io_result(ioctl(fpga->fd, IOCTL_SEND, &io), "send", chnl,
		destoff < 0 ? 0 : destoff, timeout, 0);
}

static int fpga_recv_topt(fpga_t * fpga, int chnl, void * data, int len,
	long long timeout, int quietTimeout)
{
	fpga_chnl_io io;

	if (fpga == NULL) {
		printf("Invalid fpga_t device handle\n");
		return -1;
	}
	io.id = fpga->id;
	io.chnl = chnl;
	io.len = len;
	io.timeout = timeout;
	io.data = (char *)data;

	return chnl_io_result(ioctl(fpga->fd, IOCTL_RECV, &io), "recv", chnl, -1,
		timeout, quietTimeout);
}

int fpga_recv(fpga_t * fpga, int chnl, void * data, int len, long long timeout)
{
	return fpga_recv_topt(fpga, chnl, data, len, timeout, 0);
}

int fpga_recv_noTimeoutMsg(fpga_t * fpga, int chnl, void * data, int len,
	long long timeout)
{
	return fpga_recv_topt(fpga, chnl, data, len, timeout, 1);
}

/*
 * Reset, lock, unlock and reload request: 0 on success, -1 otherwise. Errors
 * are printed, except "not allowed" ones when quietDenied (lock refused
 * because another handle holds it, unlock or reload by a non-owner).
 */
static int riffa_simple_ioctl(fpga_t * fpga, unsigned long code, int quietDenied)
{
	if (fpga == NULL) {
		printf("Invalid fpga_t device handle\n");
		return -1;
	}
	if (ioctl(fpga->fd, code, fpga->id) != 0) {
		if (!quietDenied || (errno != EPERM && errno != EACCES))
			printf("Error in ioctl: %d\n", errno);
		return -1;
	}
	return 0;
}

void fpga_reset(fpga_t * fpga)
{
	riffa_simple_ioctl(fpga, IOCTL_RESET, 0);
}

int fpga_list(fpga_info_list * list) {
	int fd;
	int err;

	fd = open("/dev/" DEVICE_NAME, O_RDWR | O_SYNC | O_CLOEXEC);
	if (fd < 0) {
		err = errno;
		printf("Cannot open /dev/" DEVICE_NAME ". Error: %d\n", err);
		return -err;
	}
	if (ioctl(fd, IOCTL_LIST, list) != 0) {
		err = errno;
		printf("Error in ioctl: %d\n", err);
		close(fd);
		return -err;
	}
	close(fd);
	return 0;
}

int fpga_lock(fpga_t * fpga)
{
	return riffa_simple_ioctl(fpga, IOCTL_LOCK, 1);
}

int fpga_unlock(fpga_t * fpga)
{
	return riffa_simple_ioctl(fpga, IOCTL_UNLOCK, 1);
}

int fpga_driver_request_reload(fpga_t * fpga)
{
	return riffa_simple_ioctl(fpga, IOCTL_RELOADRQ, 1);
}
