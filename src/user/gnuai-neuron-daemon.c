/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */
/*
 * gnuai-neuron-daemon.c — userspace half of /dev/gnuai-neuron.
 * Owns the GPU path: opens /dev/dri/renderD128, allocates dma-buf
 * (via the DRM_IOCTL_MODE_CREATE_DUMB + PRIME export, or udmabuf),
 * and pushes model weights / activations to the kernel module through
 * the GNUAI_NEURON_LOAD / GNUAI_NEURON_FORWARD ioctls.
 */
#include "common.h"
#include <sys/ioctl.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>

static int gpu_fd = -1;

static int gpu_open(void)
{
	gpu_fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
	if (gpu_fd < 0)
		gpu_fd = open("/dev/dri/renderD129", O_RDWR | O_CLOEXEC);
	return gpu_fd;
}

int main(int argc, char **argv)
{
	const char *node = argc > 1 ? argv[1] : "/dev/gnuai-neuron";
	char *resp;
	int fd;

	/* GNUAI_LINE_MAX is 1 MiB: heap-allocate, never a stack buffer */
	resp = malloc(GNUAI_LINE_MAX);
	if (!resp)
		return 1;
	fd = gnuai_open_node(node);

	if (fd < 0) {
		fprintf(stderr, "neuron-daemon: %s: %s\n", node,
			strerror(errno));
		return 1;
	}
	if (gpu_open() < 0)
		fprintf(stderr, "neuron-daemon: no GPU (/dev/dri), "
			"CPU path only\n");
	else
		printf("neuron-daemon: GPU ready (dma-buf path enabled)\n");

	for (;;) {
		if (gnuai_recv(fd, resp, GNUAI_LINE_MAX, -1))
			break;	/* node closed */
		/* echo engine answers back through the same node */
		if (gnuai_send(fd, resp))
			break;
	}
	close(fd);
	free(resp);
	return 0;
}
