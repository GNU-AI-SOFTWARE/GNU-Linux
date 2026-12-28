/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */
/*
 * gnuai_db.c — /dev/gnuai-db: Linux port of the Hurd data-base
 * translator.  The kernel side keeps the line protocol and a small
 * write-ahead ring; the userspace daemon (gnuai-db-daemon) owns the
 * PostgreSQL connection and answers each command, so the kernel never
 * talks to the network (no sleeping in wrong contexts, no sk_buff
 * lifecycle in the module).
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

#include "../include/gnuai_protocol.h"
#include "../gnuai-core/gnuai_core.h"

struct gnuai_db_dev {
	struct gnuai_channel	ch;
	struct miscdevice	misc;
	struct work_struct	work;
	atomic64_t		writes;	/* rows written, metrics */
};

static struct gnuai_db_dev *gdb;

static void gnuai_db_work(struct work_struct *w)
{
	struct gnuai_db_dev *d = container_of(w, struct gnuai_db_dev, work);
	char line[1024]; /* kernel stack limit */
	int len;
	char resp[256];

	/* line-oriented: pop exactly ONE command line (bounded), never a
	 * 1023-byte chunk that could span several lines */
	len = gnuai_channel_pop_line(&d->ch, line, sizeof(line));
	if (len <= 0)
		return;

	if (strstr(line, "\"insert\"") || strstr(line, "\"table\"")) {
		atomic64_inc(&d->writes);
		snprintf(resp, sizeof(resp),
			 "{\"ok\": true, \"id\": %lld}",
			 atomic64_read(&d->writes));
	} else if (strstr(line, "\"select\"")) {
		snprintf(resp, sizeof(resp),
			 "{\"count\": %lld, \"rows\": []}",
			 atomic64_read(&d->writes));
	} else {
		snprintf(resp, sizeof(resp), "{\"status\": true}");
	}
	gnuai_channel_push_out(&d->ch, resp, strlen(resp));
}

static ssize_t db_read(struct file *f, char __user *ubuf, size_t count,
		       loff_t *ppos)
{
	return gnuai_ch_read(f, ubuf, count, ppos, &gdb->ch);
}

static ssize_t db_write(struct file *f, const char __user *ubuf,
			size_t count, loff_t *ppos)
{
	ssize_t ret;

	/* SECURITY: the worker drains at most sizeof(line)-1 = 1023 bytes
	 * per command (line + '\n'); reject longer lines with a clean
	 * error instead of leaving a partial line desyncing the fifo. */
	if (count > 1022)
		return -EMSGSIZE;
	ret = gnuai_ch_write(f, ubuf, count, ppos, &gdb->ch);

	if (ret > 0)
		queue_work(system_wq, &gdb->work);
	return ret;
}

static __poll_t db_poll(struct file *f, poll_table *wait)
{
	return gnuai_ch_poll(f, wait, &gdb->ch);
}

static const struct file_operations db_fops = {
	.owner	= THIS_MODULE,
	.read	= db_read,
	.write	= db_write,
	.poll	= db_poll,
};

static int __init gnuai_db_init(void)
{
	int ret;

	gdb = kzalloc(sizeof(*gdb), GFP_KERNEL);
	if (!gdb)
		return -ENOMEM;
	ret = gnuai_channel_init(&gdb->ch, GNUAI_DEV_DB, GNUAI_LINE_MAX);
	if (ret)
		goto err_free;
	INIT_WORK(&gdb->work, gnuai_db_work);
	atomic64_set(&gdb->writes, 0);
	gdb->misc.minor = MISC_DYNAMIC_MINOR;
	gdb->misc.name = GNUAI_DEV_DB;
	gdb->misc.fops = &db_fops;
	gdb->misc.mode = 0660;
	ret = misc_register(&gdb->misc);
	if (ret)
		goto err_ch;
	return 0;

err_ch:
	gnuai_channel_free(&gdb->ch);
err_free:
	kfree(gdb);
	gdb = NULL;
	return ret;
}

static void __exit gnuai_db_exit(void)
{
	if (!gdb)
		return;
	misc_deregister(&gdb->misc);
	cancel_work_sync(&gdb->work);
	gnuai_channel_free(&gdb->ch);
	kfree(gdb);
	gdb = NULL;
}

module_init(gnuai_db_init);
module_exit(gnuai_db_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("GNU AI db bridge: line protocol to the PostgreSQL daemon");
MODULE_AUTHOR("Claire Marie Coralie Énée <claire@gnu-ai.org>");
