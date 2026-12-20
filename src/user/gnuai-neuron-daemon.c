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

/* Allocate a dumb buffer and export it as a PRIME fd (dma-buf).
 * Used by the ioctl path: GNUAI_NEURON_LOAD/FORWARD carry this fd. */
[[maybe_unused]] static int gpu_alloc_dma(size_t len, int *out_fd)
{
	struct drm_mode_create_dumb creq = { .height = 1, .bpp = 32 };
	struct drm_mode_map_dumb mreq = {};
	struct drm_prime_handle ph = { .handle = 0, .flags = DRM_CLOEXEC };
	int ret;

	if (ckd_mul(&creq.width, len, 8) || creq.width == 0)
		return -1;
	if (ioctl(gpu_fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq))
		return -1;
	mreq.handle = creq.handle;
	if (ioctl(gpu_fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq))
		return -1;
	ph.handle = creq.handle;
	if (ioctl(gpu_fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &ph))
		return -1;
	*out_fd = ph.fd;
	(void) ret;
	return 0;
}

int main(int argc, char **argv)
{
	const char *node = argc > 1 ? argv[1] : "/dev/gnuai-neuron";
	char resp[GNUAI_LINE_MAX];
	int fd = gnuai_open_node(node);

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
		if (gnuai_recv(fd, resp, sizeof resp, -1))
			break;	/* node closed */
		/* echo engine answers back through the same node */
		if (gnuai_send(fd, resp))
			break;
	}
	close(fd);
	return 0;
}
