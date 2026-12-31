/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */
/*
 * gnuai_core.h — shared helpers for the GNU AI Linux kernel modules.
 *
 * A "line channel" is the kernel side of one Hurd translator node:
 * userspace writes one JSON command line (O_APPEND semantics), the
 * kernel answers with one response line readable back.  Built on a
 * kfifo + wait queue, exactly in the spirit of fs/fuse/dev.c's
 * /dev/fuse request queue but one-directional per node.
 */
#ifndef _GNUAI_CORE_H
#define _GNUAI_CORE_H

#include <linux/kfifo.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include <linux/miscdevice.h>
#include <linux/poll.h>
#include <linux/uaccess.h>

struct gnuai_channel {
	struct kfifo	in;		/* commands from userspace */
	struct kfifo	out;		/* responses to userspace */
	wait_queue_head_t wq;		/* out became non-empty */
	struct mutex	lock;		/* serializes producers */
	char		name[32];
	/* CPU anti-flood: token bucket (GNUAI_WRITE_RPS / s) */
	u64		rl_window_start;
	unsigned int	rl_tokens;
	/* set by a zero-length write: the next read must return EOF (0)
	 * instead of blocking forever on the empty out fifo */
	bool		empty_write;
};

/* Common prefix of every /dev/gnuai-* device: embedding it first in the
 * module's private struct lets the shared file_operations delegators
 * recover the channel from file->private_data (misc_open() sets it to
 * the miscdevice) via container_of(). */
struct gnuai_chdev {
	struct gnuai_channel	ch;
	struct miscdevice	misc;
};

int gnuai_channel_init(struct gnuai_channel *ch, const char *name,
		       unsigned int line_cap);
void gnuai_channel_free(struct gnuai_channel *ch);

/* Called by the module's write path: queue one command line. */
int gnuai_channel_push_in(struct gnuai_channel *ch, const char *buf,
			  size_t len);

/* Called by the engine (workqueue/ioctl handler) to answer. */
int gnuai_channel_push_out(struct gnuai_channel *ch, const char *buf,
			   size_t len);

/* Token bucket anti-flood: 1 if the write is allowed, 0 otherwise. */
int gnuai_channel_ratelimit(struct gnuai_channel *ch);

/* Pop exactly ONE command line (up to and including its '\n') from
 * ch->in into buf (cap bytes).  Returns the line length without the
 * trailing newline, 0 if the fifo is empty, -errno on bad args.
 * Never returns a chunk spanning several lines. */
int gnuai_channel_pop_line(struct gnuai_channel *ch, char *buf,
			   unsigned int cap);

/* file_operations helpers shared by all /dev/gnuai-* nodes. */
ssize_t gnuai_ch_read(struct file *f, char __user *ubuf, size_t count,
		      loff_t *ppos, struct gnuai_channel *ch);
ssize_t gnuai_ch_write(struct file *f, const char __user *ubuf, size_t count,
		       loff_t *ppos, struct gnuai_channel *ch);

/* Same as gnuai_ch_write but the line has ALREADY been copied into a
 * kernel buffer by the caller (single copy_from_user, no TOCTOU). */
ssize_t gnuai_ch_write_kern(struct file *f, const char *kbuf, size_t count,
			    loff_t *ppos, struct gnuai_channel *ch);

/* file_operations .poll helper: EPOLLIN when a response is pending,
 * EPOLLOUT while the input fifo has room. */
__poll_t gnuai_ch_poll(struct file *f, poll_table *wait,
		       struct gnuai_channel *ch);

/* Ready-made file_operations delegators for a miscdevice whose owning
 * struct embeds struct gnuai_chdev as its first member: they recover the
 * channel from file->private_data (set by misc_open()).  Modules whose
 * read/write/poll need extra logic keep their own wrapper. */
ssize_t gnuai_chdev_read(struct file *f, char __user *ubuf, size_t count,
			 loff_t *ppos);
ssize_t gnuai_chdev_write(struct file *f, const char __user *ubuf, size_t count,
			  loff_t *ppos);
__poll_t gnuai_chdev_poll(struct file *f, poll_table *wait);

#endif /* _GNUAI_CORE_H */
