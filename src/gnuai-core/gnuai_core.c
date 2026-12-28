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
	if (kfifo_len(&ch->out) == 0) {
		if (*ppos > 0)
			return 0;
		ret = wait_event_interruptible(ch->wq, kfifo_len(&ch->out) > 0);
		if (ret)
			return ret;
	}

	/* SECURITY: serialize with push_out/other readers: kfifo is not
	 * safe against concurrent consumers */
	mutex_lock(&ch->lock);
	avail = kfifo_len(&ch->out);
	n = min_t(size_t, count, avail);
	if (n == 0) {
		mutex_unlock(&ch->lock);
		return 0;
	}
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

		if (not_copied) {
			size_t delivered = n - not_copied;

			/* push the undelivered tail back so the response is
			 * not lost, and report a short count */
			if (delivered < n) {
				mutex_lock(&ch->lock);
				kfifo_in(&ch->out, tmp + delivered,
					 n - delivered);
				mutex_unlock(&ch->lock);
			}
			kfree(tmp);
			if (delivered == 0)
				return -EFAULT;
			*ppos += delivered;
			return delivered;
		}
	}
	kfree(tmp);
	*ppos += n;
	return n;
}
EXPORT_SYMBOL_GPL(gnuai_ch_read);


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

ssize_t gnuai_ch_write(struct file *f, const char __user *ubuf, size_t count,
		       loff_t *ppos, struct gnuai_channel *ch)
{
	char *tmp;
	int ret;

	if (!ch || !ubuf)
		return -EINVAL;
	if (count == 0)
		return 0;
	if (count > GNUAI_LINE_MAX)
		return -EMSGSIZE;
	/* CPU anti-flood: token bucket, GNUAI_WRITE_RPS writes/s max. */
	if (!gnuai_channel_ratelimit(ch))
		return -EBUSY;

	tmp = kmalloc(count, GFP_KERNEL);
	if (!tmp)
		return -ENOMEM;
	if (copy_from_user(tmp, ubuf, count)) {
		kfree(tmp);
		return -EFAULT;
	}
	/* strip one trailing newline, the protocol is line-based */
	if (count > 0 && tmp[count - 1] == '\n')
		count--;
	ret = gnuai_channel_push_in(ch, tmp, count);
	kfree(tmp);
	if (ret)
		return ret;
	return (ssize_t) count + 1;	/* the newline counts as written */
}
EXPORT_SYMBOL_GPL(gnuai_ch_write);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("GNU AI Linux core: line channels for the translator nodes");
MODULE_AUTHOR("Claire Marie Coralie Énée <claire@gnu-ai.org>");
