/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */
/*
 * gnuai_protocol.h — shared UAPI between the GNU AI Linux kernel
 * modules and the userspace daemons.
 *
 * The protocol is the SAME line protocol as the GNU/Hurd translators
 * of the GNU AI project (see orchestrator-translator SPEC.md): one
 * JSON command per line written on the node, one JSON response line
 * read back.  On Linux the "nodes" are character devices:
 *
 *   /dev/gnuai-orch    {"command": "status"} / run descriptors ...
 *   /dev/gnuai-db      {"select": ...} / {"insert": ...} ...
 *   /dev/gnuai-neuron  reset | <topology> | input <v...> | load <path>
 *
 * plus ioctls for the binary/GPU paths (model weights, input/output
 * vectors as dma-buf).
 */
#ifndef _GNUAI_PROTOCOL_H
#define _GNUAI_PROTOCOL_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define GNUAI_DEV_ORCH		"gnuai-orch"
#define GNUAI_DEV_DB		"gnuai-db"
#define GNUAI_DEV_NEURON	"gnuai-neuron"
#define GNUAI_FS_NAME		"gnuai"

/* One command line cap, same as the Hurd translators (1 MiB). */
#define GNUAI_LINE_MAX		(1u << 20)

/* Max inputs/outputs of a run descriptor (same bounds as the Hurd). */
#define GNUAI_MAX_IO		1024
#define GNUAI_MAX_TOPO		64
#define GNUAI_MAX_INSTANCES	256
#define GNUAI_MAX_NODES		32
#define GNUAI_MAX_MODELS	64

/* Security (kernel-team / offensive-team agents):
 * - cap on the weights of a loaded model (anti-DoS CPU forward pass);
 * - cap on the size of a read .nn file (anti-flood kvmalloc);
 * - per-channel write rate limit (token bucket, CPU anti-flood). */
#define GNUAI_MAX_WEIGHTS	(1u << 20)	/* 1M poids max */
#define GNUAI_NN_FILE_MAX	(8u << 20)	/* 8 MiB max par fichier .nn */
#define GNUAI_WRITE_RPS		1000u		/* max writes / second / channel */
#define GNUAI_ORCH_QUEUE_MAX	1024u		/* max queued runs in /dev/gnuai-orch */

/* Run states, mirroring the /orchestrate JSON answers. */
enum gnuai_run_state {
	GNUAI_RUN_IDLE = 0,
	GNUAI_RUN_SUBMITTED,
	GNUAI_RUN_RUNNING,
	GNUAI_RUN_DONE,
	GNUAI_RUN_FAILED,
};

/*
 * ioctl(2) interface of /dev/gnuai-neuron for the binary paths.
 * The text protocol (write/read of JSON lines) stays primary; the
 * ioctls carry the heavy data (weights, activations) as dma-buf so
 * they can live in GPU memory.
 */
struct gnuai_dma_xfer {
	__u32	buf_fd;		/* dma-buf fd (GPU or udmabuf) */
	__u32	buf_len;	/* bytes */
	__u32	nelem;		/* number of float32 elements */
	__u32	reserved;
};

#define GNUAI_NEURON_MAGIC	'G'
#define GNUAI_NEURON_LOAD	_IOW(GNUAI_NEURON_MAGIC, 1, struct gnuai_dma_xfer)
#define GNUAI_NEURON_FORWARD	_IOWR(GNUAI_NEURON_MAGIC, 2, struct gnuai_dma_xfer)
/* NB: GNUAI_NEURON_SET_TOPO (nr 3) was dead code and has been removed;
 * the ioctl handler rejects any unknown nr with -ENOTTY. */

/* ioctl of /dev/gnuai-orch: submit a run descriptor as a fixed struct */
struct gnuai_run_desc {
	__u32	instances;
	__u32	n_topologies;
	char	topologies[GNUAI_MAX_TOPO];	/* "4,4,2;10,20,5" */
	__u32	n_input;
	__s32	input[GNUAI_MAX_IO];/* fixed point Q32.32 like the .nn */
	char	aggregate[16];		/* "mean" | "majority" | ... */
	__u32	priority;
};
#define GNUAI_ORCH_MAGIC	'O'
#define GNUAI_ORCH_SUBMIT	_IOW(GNUAI_ORCH_MAGIC, 1, struct gnuai_run_desc)
#define GNUAI_ORCH_CANCEL	_IOW(GNUAI_ORCH_MAGIC, 2, __u64)	/* run_id */

#endif /* _GNUAI_PROTOCOL_H */
