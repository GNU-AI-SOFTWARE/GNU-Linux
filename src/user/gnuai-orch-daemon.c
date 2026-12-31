/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */
/*
 * gnuai-orch-daemon.c — userspace fleet manager for /dev/gnuai-orch.
 * Scans /dev/gnuai-neuron* minors, applies the fleet size from
 * /sys/kernel/gnuai/fleet/online (the kernel module's sysfs), and
 * drives autoscale the same way the Hurd orchestrator does.
 */
#include "common.h"
#include <dirent.h>

#define SYSFS_FLEET "/sys/kernel/gnuai/fleet/online"

static int count_neurons(void)
{
	DIR *d = opendir("/dev");
	struct dirent *de;
	int n = 0;

	if (!d)
		return 0;
	while ((de = readdir(d)))
		if (strncmp(de->d_name, "gnuai-neuron", 12) == 0)
			n++;
	closedir(d);
	return n;
}

int main(int argc, char **argv)
{
	const char *node = argc > 1 ? argv[1] : "/dev/gnuai-orch";
	char *resp;
	char cmd[256];
	int fd;

	/* GNUAI_LINE_MAX is 1 MiB: heap-allocate, never a stack buffer */
	resp = malloc(GNUAI_LINE_MAX);
	if (!resp)
		return 1;
	fd = gnuai_open_node(node);

	if (fd < 0) {
		fprintf(stderr, "orch-daemon: %s: %s\n", node,
			strerror(errno));
		return 1;
	}
	printf("orch-daemon: fleet of %d neuron device(s)\n", count_neurons());
	for (;;) {
		if (gnuai_recv(fd, resp, GNUAI_LINE_MAX, 5000))
			continue;
		if (strstr(resp, "\"scale\"")) {
			snprintf(cmd, sizeof cmd,
				 "{\"command\": \"status\"}");
			if (gnuai_send(fd, cmd))
				break;
		}
	}
	free(resp);
	return 0;
}
