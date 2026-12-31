/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */
/*
 * common.h — shared helpers for the GNU AI Linux userspace daemons.
 * C23, strict warnings (kernel-team agent rules apply to userspace
 * too): nullptr, [[nodiscard]], ckd_* where sizes are computed.
 */
#ifndef GNUAI_USER_COMMON_H
#define GNUAI_USER_COMMON_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <poll.h>
#include <stdckdint.h>

#define GNUAI_LINE_MAX (1u << 20)

/* Open a translator node read-write; returns fd or -1. */
static inline int gnuai_open_node(const char *path)
{
	return open(path, O_RDWR);
}

/* Write one JSON command line on the node. */
[[nodiscard]] static inline int gnuai_send(int fd, const char *cmd)
{
	size_t len = strlen(cmd);
	size_t total;
	char *buf;
	ssize_t n;

	if (ckd_add(&total, len, 1))
		return -1;
	if (total > GNUAI_LINE_MAX)
		return -1;
	/* heap-allocate: up to 1 MiB, too big for a stack frame */
	buf = malloc(total);
	if (!buf)
		return -1;
	memcpy(buf, cmd, len);
	buf[len] = '\n';
	/* the kernel write path counts the payload bytes, not the
	 * stripped trailing newline */
	n = write(fd, buf, total);
	free(buf);
	return (n == (ssize_t) total || n == (ssize_t) len) ? 0 : -1;
}

/* Read one response line (poll with timeout ms). */
[[nodiscard]] static inline int gnuai_recv(int fd, char *out, size_t cap,
					   int timeout_ms)
{
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	size_t used = 0;

	for (;;) {
		int pr = poll(&pfd, 1, timeout_ms);
		if (pr <= 0)
			return pr == 0 ? -2 : -1;
		ssize_t n = read(fd, out + used, cap - 1 - used);
		if (n < 0)
			return -1;
		if (n == 0)
			return -2;
		used += (size_t) n;
		out[used] = '\0';
		char *nl = memchr(out, '\n', used);
		if (nl) {
			*nl = '\0';
			return 0;
		}
		if (used >= cap - 1)
			return -3;
	}
}

#endif /* GNUAI_USER_COMMON_H */
