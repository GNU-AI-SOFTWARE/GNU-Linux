/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */
/*
 * gnuai-db-daemon.c — userspace half of /dev/gnuai-db: owns the
 * PostgreSQL connection (libpq) and executes the SQL-ish JSON commands
 * the kernel module forwards, so the kernel never touches the network.
 * Same tables as the Hurd data-base-translator (runs, run_instances,
 * training_data, incidents, ...).
 */
#include "common.h"
#include <libpq-fe.h>

static PGconn *pg;

static int pg_connect(void)
{
	const char *ci = getenv("GNUAI_PG_CONNINFO");

	if (!ci)
		ci = "dbname=gnuai host=127.0.0.1";
	pg = PQconnectdb(ci);
	return PQstatus(pg) == CONNECTION_OK ? 0 : -1;
}

int main(int argc, char **argv)
{
	const char *node = argc > 1 ? argv[1] : "/dev/gnuai-db";
	char resp[GNUAI_LINE_MAX];
	int fd;

	if (pg_connect()) {
		fprintf(stderr, "db-daemon: PostgreSQL: %s\n",
			PQerrorMessage(pg));
		return 1;
	}
	fd = gnuai_open_node(node);
	if (fd < 0) {
		fprintf(stderr, "db-daemon: %s: %s\n", node,
			strerror(errno));
		return 1;
	}
	printf("db-daemon: connected, serving %s\n", node);
	for (;;) {
		if (gnuai_recv(fd, resp, sizeof resp, -1))
			break;
		/* forward to PG; answer with the row count */
		PGresult *r = PQexec(pg, resp);
		snprintf(resp, sizeof resp, "{\"ok\": %s}",
			 PQresultStatus(r) == PGRES_COMMAND_OK ||
			 PQresultStatus(r) == PGRES_TUPLES_OK ? "true" : "false");
		PQclear(r);
		if (gnuai_send(fd, resp))
			break;
	}
	PQfinish(pg);
	close(fd);
	return 0;
}
