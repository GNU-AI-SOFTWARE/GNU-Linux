/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */
/*
 * gnuaictl.c — the scripting CLI, same role as scripts/gnuai.sh on
 * Hurd: one JSON command on a node, one response line printed.
 *
 *   gnuaictl /dev/gnuai-orch '{"command": "status"}'
 *   gnuaictl /gnuai/orchestrate '{"instances": 2, ...}'
 *   gnuaictl --mount /gnuai        # mount -t gnuai none /gnuai
 */
#include "common.h"
#include <sys/mount.h>
#include <sys/stat.h>

static int do_mount(const char *dir)
{
	if (mkdir(dir, 0755) && errno != EEXIST)
		return 1;
	if (mount("none", dir, "gnuai", 0, nullptr) && errno != EBUSY) {
		fprintf(stderr, "gnuaictl: mount %s: %s\n", dir,
			strerror(errno));
		return 1;
	}
	printf("mounted gnuai on %s\n", dir);
	return 0;
}

int main(int argc, char **argv)
{
	char *resp;
	int fd;

	/* GNUAI_LINE_MAX is 1 MiB: heap-allocate, never a stack buffer */
	resp = malloc(GNUAI_LINE_MAX);
	if (!resp)
		return 1;
	if (argc >= 3 && strcmp(argv[1], "--mount") == 0)
		return do_mount(argv[2]);
	if (argc < 3) {
		fprintf(stderr,
			"usage: gnuaictl <node> '<json>'\n"
			"       gnuaictl --mount <dir>\n");
		return 2;
	}
	fd = gnuai_open_node(argv[1]);
	if (fd < 0) {
		fprintf(stderr, "gnuaictl: %s: %s\n", argv[1],
			strerror(errno));
		return 1;
	}
	if (gnuai_send(fd, argv[2])) {
		fprintf(stderr, "gnuaictl: write failed\n");
		close(fd);
		return 1;
	}
	if (gnuai_recv(fd, resp, GNUAI_LINE_MAX, 30000)) {
		fprintf(stderr, "gnuaictl: no answer\n");
		close(fd);
		free(resp);
		return 1;
	}
	printf("%s\n", resp);
	close(fd);
	free(resp);
	return 0;
}
