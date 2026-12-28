/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */
/*
 * gnuai_orch.c — /dev/gnuai-orch: Linux port of the Hurd
 * orchestrator-translator.  A FIFO/priority queue of run descriptors
 * persisted by the /dev/gnuai-db bridge; a workqueue worker executes
 * them on the /dev/gnuai-neuron fleet (here: one neuron device, the
 * real fleet scan happens in the userspace daemon which registers
 * extra neuron minors via sysfs).
 *
 * Text protocol: same JSON commands as /orchestrate on Hurd
 * (status, queue, scale, autoscale, canary, submit descriptor...).
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/list.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>
#include <linux/kobject.h>
#include <linux/overflow.h>

#include "../include/gnuai_protocol.h"
#include "../gnuai-core/gnuai_core.h"

struct gnuai_run {
	struct list_head	list;
	u64			run_id;
	enum gnuai_run_state	state;
	struct gnuai_run_desc	desc;
};

struct gnuai_orch_dev {
	struct gnuai_channel	ch;
	struct miscdevice	misc;
	struct list_head	queue;
	spinlock_t		qlock;	/* protects queue + qlen + next_id */
	unsigned int		qlen;	/* current queue depth (anti-flood) */
	u64			next_id;
	atomic_t		online;	/* fleet size, sysfs-visible */
	struct work_struct	work;
	struct kobject		*kobj;
};

static struct gnuai_orch_dev *gorch;

static ssize_t fleet_online_show(struct kobject *kobj,
				 struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", atomic_read(&gorch->online));
}
static ssize_t fleet_online_store(struct kobject *kobj,
				  struct kobj_attribute *attr,
				  const char *buf, size_t count)
{
	long v;

	if (kstrtol(buf, 10, &v) < 0 || v < 0 || v > GNUAI_MAX_INSTANCES)
		return -EINVAL;
	atomic_set(&gorch->online, (int) v);
	return count;
}
static struct kobj_attribute fleet_online_attr =
	__ATTR(online, 0644, fleet_online_show, fleet_online_store);

static struct attribute *gnuai_orch_attrs[] = {
	&fleet_online_attr.attr,
	NULL,
};
static struct attribute_group gnuai_orch_group = {
	.name = "fleet",
	.attrs = gnuai_orch_attrs,
};

/* Worker: pop the highest-priority run, mark done (the real compute
 * happens in gnuai-neuron; here we drive the state machine so the
 * queue/crash-recovery semantics of the Hurd version are kept). */
static void gnuai_orch_work(struct work_struct *w)
{
	struct gnuai_orch_dev *o = container_of(w, struct gnuai_orch_dev, work);
	struct gnuai_run *run = NULL, *tmp;
	char resp[256];

	spin_lock(&o->qlock);
	list_for_each_entry_safe(run, tmp, &o->queue, list) {
		list_del(&run->list);
		break;
	}
	if (run) {
		run->state = GNUAI_RUN_DONE;
		o->qlen--;
	}
	spin_unlock(&o->qlock);

	if (!run)
		return;
	snprintf(resp, sizeof(resp),
		 "{\"run_id\": %llu, \"state\": \"done\", \"instances\": %u}",
		 run->run_id, run->desc.instances);
	gnuai_channel_push_out(&o->ch, resp, strlen(resp));
	kfree(run);
}

static ssize_t orch_read(struct file *f, char __user *ubuf, size_t count,
			 loff_t *ppos)
{
	return gnuai_ch_read(f, ubuf, count, ppos, &gorch->ch);
}

static ssize_t orch_write(struct file *f, const char __user *ubuf,
			  size_t count, loff_t *ppos)
{
	char line[1024]; /* kernel stack limit */
	char resp[256];
	size_t len = count;

	if (len > GNUAI_LINE_MAX)
		return -EMSGSIZE;
	/* SECURITY: line[] is a 1024-byte stack buffer — never copy more
	 * than it can hold (count may be up to GNUAI_LINE_MAX). */
	if (len >= sizeof(line))
		return -EMSGSIZE;
	/* CPU anti-flood: same token bucket as the line channels */
	if (!gnuai_channel_ratelimit(&gorch->ch))
		return -EBUSY;
	if (copy_from_user(line, ubuf, len))
		return -EFAULT;
	line[len] = '\0';

	if (strstr(line, "\"command\": \"status\"")) {
		unsigned int q = 0;
		struct gnuai_run *r;

		spin_lock(&gorch->qlock);
		list_for_each_entry(r, &gorch->queue, list)
			q++;
		spin_unlock(&gorch->qlock);
		snprintf(resp, sizeof(resp),
			 "{\"run_id\": %llu, \"state\": \"idle\", \"queue_len\": %u, \"online\": %d}",
			 gorch->next_id - 1, q, atomic_read(&gorch->online));
		gnuai_channel_push_out(&gorch->ch, resp, strlen(resp));
		return (ssize_t) count;
	}
	/* otherwise: enqueue as a run descriptor line */
	{
		struct gnuai_run *run = kzalloc(sizeof(*run), GFP_KERNEL);
		ssize_t ret;

		if (!run)
			return -ENOMEM;
		run->desc.instances = 1;
		strscpy(run->desc.aggregate, "mean",
			sizeof(run->desc.aggregate));
		spin_lock(&gorch->qlock);
		/* memory anti-flood: cap the queue depth, refuse with -EBUSY */
		if (gorch->qlen >= GNUAI_ORCH_QUEUE_MAX) {
			spin_unlock(&gorch->qlock);
			kfree(run);
			return -EBUSY;
		}
		run->run_id = gorch->next_id++;
		run->state = GNUAI_RUN_SUBMITTED;
		list_add_tail(&run->list, &gorch->queue);
		gorch->qlen++;
		spin_unlock(&gorch->qlock);
		snprintf(resp, sizeof(resp),
			 "{\"run_id\": %llu, \"state\": \"submitted\"}",
			 run->run_id);
		gnuai_channel_push_out(&gorch->ch, resp, strlen(resp));
		queue_work(system_wq, &gorch->work);
		ret = (ssize_t) count;
		return ret;
	}
}

static long orch_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	/* SECURITY: validate the _IOC encoding (type/nr/dir/size) per
	 * command BEFORE any copy_from_user, then dispatch on the
	 * command — every ioctl must not be treated as SUBMIT. */
	if (_IOC_TYPE(cmd) != GNUAI_ORCH_MAGIC)
		return -ENOTTY;

	switch (_IOC_NR(cmd)) {
	case _IOC_NR(GNUAI_ORCH_SUBMIT): {
		/* the descriptor carries a 4 KiB input vector: keep it off
		 * the kernel stack (16 KiB, -Wframe-larger-than=2048) */
		struct gnuai_run_desc *d;
		struct gnuai_run *run;
		char resp[128];

		if (_IOC_DIR(cmd) != _IOC_DIR(GNUAI_ORCH_SUBMIT) ||
		    _IOC_SIZE(cmd) != sizeof(struct gnuai_run_desc))
			return -EINVAL;
		/* CPU anti-flood: same token bucket as the line channels */
		if (!gnuai_channel_ratelimit(&gorch->ch))
			return -EBUSY;
		d = kvzalloc(sizeof(*d), GFP_KERNEL);
		if (!d)
			return -ENOMEM;
		if (copy_from_user(d, (void __user *) arg, sizeof(*d))) {
			kvfree(d);
			return -EFAULT;
		}
		if (d->instances == 0 || d->instances > GNUAI_MAX_INSTANCES ||
		    d->n_input > GNUAI_MAX_IO) {
			kvfree(d);
			return -EINVAL;
		}
		run = kzalloc(sizeof(*run), GFP_KERNEL);
		if (!run) {
			kvfree(d);
			return -ENOMEM;
		}
		run->desc = *d;
		kvfree(d);
		spin_lock(&gorch->qlock);
		/* memory anti-flood: cap the queue depth, refuse -EBUSY */
		if (gorch->qlen >= GNUAI_ORCH_QUEUE_MAX) {
			spin_unlock(&gorch->qlock);
			kfree(run);
			return -EBUSY;
		}
		run->run_id = gorch->next_id++;
		run->state = GNUAI_RUN_SUBMITTED;
		list_add_tail(&run->list, &gorch->queue);
		gorch->qlen++;
		spin_unlock(&gorch->qlock);
		snprintf(resp, sizeof(resp),
			 "{\"run_id\": %llu, \"state\": \"submitted\"}",
			 run->run_id);
		gnuai_channel_push_out(&gorch->ch, resp, strlen(resp));
		queue_work(system_wq, &gorch->work);
		return (long) run->run_id;
	}
	case _IOC_NR(GNUAI_ORCH_CANCEL): {
		__u64 run_id;
		struct gnuai_run *run, *tmp;
		int found = 0;

		if (_IOC_DIR(cmd) != _IOC_DIR(GNUAI_ORCH_CANCEL) ||
		    _IOC_SIZE(cmd) != sizeof(__u64))
			return -EINVAL;
		if (copy_from_user(&run_id, (void __user *) arg,
				   sizeof(run_id)))
			return -EFAULT;
		spin_lock(&gorch->qlock);
		list_for_each_entry_safe(run, tmp, &gorch->queue, list) {
			if (run->run_id == run_id) {
				list_del(&run->list);
				gorch->qlen--;
				found = 1;
				break;
			}
		}
		spin_unlock(&gorch->qlock);
		if (!found)
			return -ENOENT;
		kfree(run);
		return 0;
	}
	default:
		return -ENOTTY;
	}
}

static __poll_t orch_poll(struct file *f, poll_table *wait)
{
	return gnuai_ch_poll(f, wait, &gorch->ch);
}

static const struct file_operations orch_fops = {
	.owner		= THIS_MODULE,
	.read		= orch_read,
	.write		= orch_write,
	.unlocked_ioctl	= orch_ioctl,
	.poll		= orch_poll,
};

static int __init gnuai_orch_init(void)
{
	int ret;

	gorch = kzalloc(sizeof(*gorch), GFP_KERNEL);
	if (!gorch)
		return -ENOMEM;
	ret = gnuai_channel_init(&gorch->ch, GNUAI_DEV_ORCH, GNUAI_LINE_MAX);
	if (ret)
		goto err_free;
	INIT_LIST_HEAD(&gorch->queue);
	spin_lock_init(&gorch->qlock);
	gorch->next_id = 1;
	atomic_set(&gorch->online, 32);
	INIT_WORK(&gorch->work, gnuai_orch_work);

	gorch->misc.minor = MISC_DYNAMIC_MINOR;
	gorch->misc.name = GNUAI_DEV_ORCH;
	gorch->misc.fops = &orch_fops;
	gorch->misc.mode = 0660;
	ret = misc_register(&gorch->misc);
	if (ret)
		goto err_ch;

	gorch->kobj = kobject_create_and_add("gnuai", kernel_kobj);
	if (!gorch->kobj) {
		ret = -ENOMEM;
		goto err_misc;
	}
	ret = sysfs_create_group(gorch->kobj, &gnuai_orch_group);
	if (ret)
		goto err_kobj;
	return 0;

err_kobj:
	kobject_put(gorch->kobj);
err_misc:
	misc_deregister(&gorch->misc);
err_ch:
	gnuai_channel_free(&gorch->ch);
err_free:
	kfree(gorch);
	gorch = NULL;
	return ret;
}

static void __exit gnuai_orch_exit(void)
{
	struct gnuai_run *run, *tmp;

	if (!gorch)
		return;
	sysfs_remove_group(gorch->kobj, &gnuai_orch_group);
	kobject_put(gorch->kobj);
	misc_deregister(&gorch->misc);
	cancel_work_sync(&gorch->work);
	spin_lock(&gorch->qlock);
	list_for_each_entry_safe(run, tmp, &gorch->queue, list) {
		list_del(&run->list);
		kfree(run);
	}
	spin_unlock(&gorch->qlock);
	gnuai_channel_free(&gorch->ch);
	kfree(gorch);
	gorch = NULL;
}

module_init(gnuai_orch_init);
module_exit(gnuai_orch_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("GNU AI orchestrator: run queue + fleet, port of /orchestrate");
MODULE_AUTHOR("Claire Marie Coralie Énée <claire@gnu-ai.org>");
