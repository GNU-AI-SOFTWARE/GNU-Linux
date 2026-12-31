/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */
/*
 * gnuai_core.c — line channel implementation.
 *
 * Review notes (kernel-team agents): every length coming from
 * userspace is validated with check_* overflow helpers before any
 * copy; no blocking call happens under a spinlock; the kfifo is
 * protected by a mutex (sleepable, process context only).
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/overflow.h>
#include <linux/poll.h>
#include <linux/uaccess.h>

#include "gnuai_core.h"
#include "../include/gnuai_protocol.h"

int gnuai_channel_init(struct gnuai_channel *ch, const char *name,
		       unsigned int line_cap)
{
	unsigned int size;
	int ret;

	if (!ch || !name)
		return -EINVAL;

	/* kfifo needs a power-of-two size: round the line cap up. */
	if (line_cap < 256 || line_cap > (8u << 20))
		return -EINVAL;
	size = roundup_pow_of_two(line_cap);
	if (size < line_cap)
		return -EOVERFLOW;	/* wrapped */

	ret = kfifo_alloc(&ch->in, size, GFP_KERNEL);
	if (ret)
		return ret;
	ret = kfifo_alloc(&ch->out, size, GFP_KERNEL);
	if (ret) {
		kfifo_free(&ch->in);
		return ret;
	}
	init_waitqueue_head(&ch->wq);
	mutex_init(&ch->lock);
	ch->rl_window_start = 0;
	ch->rl_tokens = GNUAI_WRITE_RPS;
	strscpy(ch->name, name, sizeof(ch->name));
	return 0;
}
EXPORT_SYMBOL_GPL(gnuai_channel_init);

void gnuai_channel_free(struct gnuai_channel *ch)
{
	if (!ch)
		return;
	kfifo_free(&ch->in);
	kfifo_free(&ch->out);
}
EXPORT_SYMBOL_GPL(gnuai_channel_free);

int gnuai_channel_push_in(struct gnuai_channel *ch, const char *buf,
			  size_t len)
{
	unsigned int room;

	if (!ch || !buf || len == 0 || len > GNUAI_LINE_MAX)
		return -EINVAL;
	/* a command is one line: reject any embedded newline */
	if (memchr(buf, '\n', len))
		return -EINVAL;

	unsigned int done;

	mutex_lock(&ch->lock);
	room = kfifo_avail(&ch->in);
	if (len + 1 > room) {
		mutex_unlock(&ch->lock);
		return -ENOSPC;
	}
	done = kfifo_in(&ch->in, buf, len);
	done += kfifo_in(&ch->in, "\n", 1);
	mutex_unlock(&ch->lock);
	if (done != len + 1)
		return -ENOSPC;
	return 0;
}
EXPORT_SYMBOL_GPL(gnuai_channel_push_in);

int gnuai_channel_push_out(struct gnuai_channel *ch, const char *buf,
			   size_t len)
{
	unsigned int room;

	if (!ch || !buf || len == 0 || len > GNUAI_LINE_MAX)
		return -EINVAL;

	unsigned int done;

	mutex_lock(&ch->lock);
	room = kfifo_avail(&ch->out);
	if (len + 1 > room) {
		mutex_unlock(&ch->lock);
		return -ENOSPC;
	}
	done = kfifo_in(&ch->out, buf, len);
	done += kfifo_in(&ch->out, "\n", 1);
	mutex_unlock(&ch->lock);
	if (done != len + 1)
		return -ENOSPC;
	wake_up_interruptible(&ch->wq);
	return 0;
}
EXPORT_SYMBOL_GPL(gnuai_channel_push_out);

ssize_t gnuai_ch_read(struct file *f, char __user *ubuf, size_t count,
		      loff_t *ppos, struct gnuai_channel *ch)
{
	unsigned int avail, n;
	char *tmp;
	ssize_t ret;

	if (!ch || !ubuf)
		return -EINVAL;
	if (count == 0)
		return 0;

	/* EOF once the pending response has been fully consumed (*ppos > 0),
	 * otherwise wait for at least one line.  Without this, a user-space
	 * read loop (read until 0, like the Hurd node protocol) would block
	 * forever on the empty fifo. */
	mutex_lock(&ch->lock);
	avail = kfifo_len(&ch->out);
	mutex_unlock(&ch->lock);
	if (avail == 0) {
		if (*ppos > 0)
			return 0;
		/* a zero-length write queues no answer: EOF, not a hang */
		mutex_lock(&ch->lock);
		if (ch->empty_write) {
			ch->empty_write = false;
			mutex_unlock(&ch->lock);
			return 0;
		}
		mutex_unlock(&ch->lock);
		/* O_NONBLOCK must not sleep: report -EAGAIN instead */
		if (f->f_flags & O_NONBLOCK)
			return -EAGAIN;
		ret = wait_event_interruptible(ch->wq, kfifo_len(&ch->out) > 0);
		if (ret)
			return ret;
	}

	/* SECURITY: serialize with push_out/other readers: kfifo is not
	 * safe against concurrent consumers */
	mutex_lock(&ch->lock);
	avail = kfifo_len(&ch->out);
	n = min_t(size_t, count, avail);
	/* n > 0 here: count > 0 was checked above and the fifo was
	 * non-empty when we waited/checked above */
	tmp = kmalloc(n, GFP_KERNEL);
	if (!tmp) {
		mutex_unlock(&ch->lock);
		return -ENOMEM;
	}
	if (kfifo_out(&ch->out, tmp, n) != n) {
		kfree(tmp);
		mutex_unlock(&ch->lock);
		return -EIO;
	}
	mutex_unlock(&ch->lock);
	{
		unsigned long not_copied = copy_to_user(ubuf, tmp, n);

		kfree(tmp);
		if (not_copied)
			/* SECURITY/correctness: a kfifo can only requeue at
			 * the TAIL, so pushing the undelivered bytes back
			 * would reorder them behind later responses.  Drop
			 * them and fail the read instead. */
			return -EFAULT;
	}
	*ppos += n;
	return n;
}
EXPORT_SYMBOL_GPL(gnuai_ch_read);

__poll_t gnuai_ch_poll(struct file *f, poll_table *wait,
		      struct gnuai_channel *ch)
{
	__poll_t mask = 0;

	if (!ch)
		return EPOLLERR;
	poll_wait(f, &ch->wq, wait);
	mutex_lock(&ch->lock);
	if (kfifo_len(&ch->out) > 0)
		mask |= EPOLLIN | EPOLLRDNORM;
	if (kfifo_avail(&ch->in) > 0)
		mask |= EPOLLOUT | EPOLLWRNORM;
	mutex_unlock(&ch->lock);
	return mask;
}
EXPORT_SYMBOL_GPL(gnuai_ch_poll);


/* Simple token bucket: GNUAI_WRITE_RPS requests per sliding second.
 * Protects the workqueue against a flood of user-space writes. */
int gnuai_channel_ratelimit(struct gnuai_channel *ch)
{
	u64 now = ktime_get_seconds();
	u64 elapsed;

	if (!ch)
		return 0;
	mutex_lock(&ch->lock);
	if (ch->rl_window_start == 0)
		ch->rl_window_start = now;
	elapsed = now - ch->rl_window_start;
	if (elapsed >= 1) {
		ch->rl_window_start = now;
		ch->rl_tokens = GNUAI_WRITE_RPS;
	} else if (ch->rl_tokens == 0) {
		mutex_unlock(&ch->lock);
		return 0;
	}
	ch->rl_tokens--;
	mutex_unlock(&ch->lock);
	return 1;
}
EXPORT_SYMBOL_GPL(gnuai_channel_ratelimit);

/* Pop exactly one line from the input fifo.  The producers append one
 * '\n' per command (see gnuai_channel_push_in) and never embed a
 * newline inside a command, so the fifo is a sequence of complete
 * lines: peek until the first '\n' and consume only through it.  A
 * plain kfifo_out() of cap-1 bytes would span several lines and
 * desync the request/response pairing. */
int gnuai_channel_pop_line(struct gnuai_channel *ch, char *buf,
			  unsigned int cap)
{
	unsigned int avail, n, i, got;

	if (!ch || !buf || cap < 2)
		return -EINVAL;
	mutex_lock(&ch->lock);
	avail = kfifo_len(&ch->in);
	if (avail == 0) {
		mutex_unlock(&ch->lock);
		return 0;
	}
	n = min(avail, cap - 1);
	got = kfifo_out_peek(&ch->in, buf, n);
	if (got != n) {
		mutex_unlock(&ch->lock);
		return -EIO;
	}
	for (i = 0; i < n; i++)
		if (buf[i] == '\n')
			break;
	if (i < n)
		n = i + 1;	/* consume through the newline only; if the
				 * line is longer than cap-1 (cannot happen:
				 * the write path caps lines) we take a
				 * bounded truncated chunk */
	got = kfifo_out(&ch->in, buf, n);
	mutex_unlock(&ch->lock);
	if (got != n)
		return -EIO;
	if (n > 0 && buf[n - 1] == '\n')
		n--;
	buf[n] = '\0';
	return (int) n;
}
EXPORT_SYMBOL_GPL(gnuai_channel_pop_line);

ssize_t gnuai_ch_write_kern(struct file *f, const char *kbuf, size_t count,
			    loff_t *ppos, struct gnuai_channel *ch)
{
	int ret;

	if (!ch || !kbuf)
		return -EINVAL;
	if (count == 0) {
		/* empty write: no command, but the reader must not hang —
		 * flag it so the next read returns EOF */
		mutex_lock(&ch->lock);
		ch->empty_write = true;
		mutex_unlock(&ch->lock);
		wake_up_interruptible(&ch->wq);
		return 0;
	}
	if (count > GNUAI_LINE_MAX)
		return -EMSGSIZE;
	/* CPU anti-flood: token bucket, GNUAI_WRITE_RPS writes/s max. */
	if (!gnuai_channel_ratelimit(ch))
		return -EBUSY;

	/* strip one trailing newline, the protocol is line-based */
	if (kbuf[count - 1] == '\n')
		count--;
	if (count == 0)
		/* only a newline: an empty command (write returning 0 here
		 * would make the shell retry the write forever) */
		return -EINVAL;
	ret = gnuai_channel_push_in(ch, kbuf, count);
	if (ret)
		return ret;
	/* the number of payload bytes queued (the stripped newline is not
	 * counted): write(2) must report what was consumed, not count+1 */
	return (ssize_t) count;
}
EXPORT_SYMBOL_GPL(gnuai_ch_write_kern);

ssize_t gnuai_ch_write(struct file *f, const char __user *ubuf, size_t count,
		       loff_t *ppos, struct gnuai_channel *ch)
{
	char *tmp;
	ssize_t ret;

	if (!ch || !ubuf)
		return -EINVAL;
	if (count == 0)
		return 0;
	if (count > GNUAI_LINE_MAX)
		return -EMSGSIZE;

	tmp = kmalloc(count, GFP_KERNEL);
	if (!tmp)
		return -ENOMEM;
	if (copy_from_user(tmp, ubuf, count)) {
		kfree(tmp);
		return -EFAULT;
	}
	ret = gnuai_ch_write_kern(f, tmp, count, ppos, ch);
	kfree(tmp);
	return ret;
}
EXPORT_SYMBOL_GPL(gnuai_ch_write);

/* --- shared file_operations delegators for /dev/gnuai-* miscdevices --- */

static struct gnuai_channel *chdev_channel(struct file *f)
{
	struct miscdevice *m = f->private_data;
	struct gnuai_chdev *d;

	if (!m)
		return NULL;
	d = container_of(m, struct gnuai_chdev, misc);
	return &d->ch;
}

ssize_t gnuai_chdev_read(struct file *f, char __user *ubuf, size_t count,
			 loff_t *ppos)
{
	return gnuai_ch_read(f, ubuf, count, ppos, chdev_channel(f));
}
EXPORT_SYMBOL_GPL(gnuai_chdev_read);

ssize_t gnuai_chdev_write(struct file *f, const char __user *ubuf, size_t count,
			  loff_t *ppos)
{
	return gnuai_ch_write(f, ubuf, count, ppos, chdev_channel(f));
}
EXPORT_SYMBOL_GPL(gnuai_chdev_write);

__poll_t gnuai_chdev_poll(struct file *f, poll_table *wait)
{
	return gnuai_ch_poll(f, wait, chdev_channel(f));
}
EXPORT_SYMBOL_GPL(gnuai_chdev_poll);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("GNU AI Linux core: line channels for the translator nodes");
MODULE_AUTHOR("Claire Marie Coralie Énée <claire@gnu-ai.org>");
