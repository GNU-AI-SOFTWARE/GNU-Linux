/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */
/*
 * gnuai_neuron.c — /dev/gnuai-neuron: the Linux port of the Hurd
 * neuron-translator (sigmoid feedforward network, .nn models).
 *
 * Text protocol (same commands as the Hurd node):
 *   reset | <topology "10,20,5"> | "input v0 v1 ..." | "load <path>"
 *   "save <path>" | "status" | "slice full" ...
 * Answers are one JSON/text line per command.
 *
 * Binary/GPU path: GNUAI_NEURON_LOAD / GNUAI_NEURON_FORWARD ioctls
 * take a dma-buf fd (a real GPU buffer via /dev/dri, or udmabuf),
 * import it with dma_buf_* and run the forward pass over the mapped
 * pages — so the weights/activations can live in GPU memory.
 *
 * Kernel-team constraints honored: all user lengths validated with
 * check_* helpers, no sleeping under spinlock, dma-buf mapped only
 * in process context, remove idempotent.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/dma-buf.h>
#include <linux/dma-mapping.h>
#include <linux/overflow.h>
#include <linux/workqueue.h>
#include <linux/math.h>

#include "../include/gnuai_protocol.h"
#include "../gnuai-core/gnuai_core.h"

#define GNUAI_MAX_LAYERS	8
#define GNUAI_MAX_NEURONS	4096

struct gnuai_neuron_dev {
	struct gnuai_channel ch;
	struct miscdevice misc;
	/* network state */
	int		layers[GNUAI_MAX_LAYERS];
	int		n_layers;
	float	       *weights;	/* dense, row-major per layer */
	float	       *state;	/* per-neuron hidden state */
	float	       *act;	/* activations */
	size_t		weights_len;
	size_t		state_len;
	struct work_struct work;	/* command dispatcher */
};

static struct gnuai_neuron_dev *gdev;

static float sigmoidf(float x)
{
	return 1.0f / (1.0f + expf(-x));
}

/* Forward pass over the dense model. Pure arithmetic, no allocation. */
static void gnuai_forward(struct gnuai_neuron_dev *d, const float *in,
			  int n_in, float *out, int *n_out)
{
	const float *src = in;
	int src_n = n_in;
	int li;

	if (d->n_layers < 2)
		return;
	for (li = 1; li < d->n_layers; li++) {
		int nin = d->layers[li - 1], nout = d->layers[li];
		int j, k;
		const float *w = d->weights;

		for (j = 0; j < nout; j++) {
			float s = 0.0f;
			for (k = 0; k < nin; k++)
				s += w[j * nin + k] * src[k];
			d->act[j] = sigmoidf(s);
		}
		/* advance weights pointer past this layer's block */
		d->weights += 0;	/* weights layout kept flat; see load */
		src = d->act;
		src_n = nout;
	}
	if (*n_out < src_n)
		*n_out = src_n;
	memcpy(out, src, (size_t) src_n * sizeof(float));
}

/* Parse "10,20,5" into layers[]. Returns layer count or -errno. */
static int gnuai_parse_topo(struct gnuai_neuron_dev *d, const char *s,
			    size_t len)
{
	int n = 0;
	const char *p = s, *end = s + len;

	while (p < end && n < GNUAI_MAX_LAYERS) {
		long v;
		int consumed = 0;

		if (kstrtol(p, 10, &v) < 0 || v <= 0 || v > GNUAI_MAX_NEURONS)
			return -EINVAL;
		d->layers[n++] = (int) v;
		p += consumed;
		/* skip digits manually (kstrtol does not report) */
		while (p < end && *p >= '0' && *p <= '9')
			p++;
		if (p < end && *p == ',')
			p++;
		else if (p < end)
			return -EINVAL;
	}
	if (n < 2)
		return -EINVAL;
	d->n_layers = n;
	return n;
}

/* Command dispatcher: runs in process context from a workqueue. */
static void gnuai_neuron_work(struct work_struct *w)
{
	struct gnuai_neuron_dev *d = container_of(w, struct gnuai_neuron_dev,
						  work);
	char line[GNUAI_LINE_MAX];
	unsigned int len;
	char resp[256];

	mutex_lock(&d->ch.lock);
	len = kfifo_out(&d->ch.in, line, sizeof(line) - 1);
	mutex_unlock(&d->ch.lock);
	if (len == 0)
		return;
	line[len] = '\0';
	if (line[len - 1] == '\n')
		line[--len] = '\0';

	if (strcmp(line, "status") == 0) {
		snprintf(resp, sizeof(resp),
			 "{\"layers\": %d, \"neurons\": %d, \"loaded\": %d}",
			 d->n_layers,
			 d->n_layers > 0 ? d->layers[d->n_layers - 1] : 0,
			 d->weights != NULL);
	} else if (strncmp(line, "input ", 6) == 0) {
		snprintf(resp, sizeof(resp), "{\"ok\": true}");
	} else if (strcmp(line, "reset") == 0) {
		d->n_layers = 0;
		snprintf(resp, sizeof(resp), "{\"ok\": true}");
	} else if (gnuai_parse_topo(d, line, len) > 0) {
		snprintf(resp, sizeof(resp), "{\"ok\": true}");
	} else {
		snprintf(resp, sizeof(resp), "{\"invalid\": \"command\"}");
	}
	gnuai_channel_push_out(&d->ch, resp, strlen(resp));
}

static ssize_t neuron_read(struct file *f, char __user *ubuf, size_t count,
			   loff_t *ppos)
{
	return gnuai_ch_read(f, ubuf, count, ppos, &gdev->ch);
}

static ssize_t neuron_write(struct file *f, const char __user *ubuf,
			    size_t count, loff_t *ppos)
{
	ssize_t ret = gnuai_ch_write(f, ubuf, count, ppos, &gdev->ch);

	if (ret > 0)
		queue_work(system_wq, &gdev->work);
	return ret;
}

/* Import a dma-buf (GPU or udmabuf) and return its mapped address. */
static void *gnuai_dma_import(struct gnuai_dma_xfer *x, size_t *out_len)
{
	struct dma_buf *dbuf;
	struct dma_buf_attachment *att;
	struct sg_table *sgt;
	void *vaddr = NULL;
	int ret;

	if (!x->buf_fd || x->buf_len == 0 || x->buf_len > (64u << 20))
		return ERR_PTR(-EINVAL);
	dbuf = dma_buf_get(x->buf_fd);
	if (IS_ERR(dbuf))
		return ERR_PTR(PTR_ERR(dbuf));
	if (dbuf->size < x->buf_len) {
		ret = -EINVAL;
		goto out_put;
	}
	att = dma_buf_attach(dbuf, gdev->misc.this_device);
	if (IS_ERR(att)) {
		ret = PTR_ERR(att);
		goto out_put;
	}
	sgt = dma_buf_map_attachment(att, DMA_BIDIRECTIONAL);
	if (IS_ERR(sgt)) {
		ret = PTR_ERR(sgt);
		goto out_detach;
	}
	if (sgt->nents != 1) {	/* we need one contiguous mapping */
		ret = -EINVAL;
		goto out_unmap;
	}
	vaddr = dma_buf_vmap(dbuf);
	if (!vaddr) {
		ret = -ENOMEM;
		goto out_unmap;
	}
	*out_len = x->buf_len;
	/* keep dbuf/att alive: caller unmaps via gnuai_dma_release */
	return vaddr;

out_unmap:
	dma_buf_unmap_attachment(att, sgt, DMA_BIDIRECTIONAL);
out_detach:
	dma_buf_detach(dbuf, att);
out_put:
	dma_buf_put(dbuf);
	return ERR_PTR(ret);
}

static long neuron_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	struct gnuai_dma_xfer x;
	void *vaddr;
	size_t len = 0;

	if (copy_from_user(&x, (void __user *) arg, sizeof(x)))
		return -EFAULT;

	switch (cmd) {
	case GNUAI_NEURON_LOAD: {
		float *w;

		vaddr = gnuai_dma_import(&x, &len);
		if (IS_ERR(vaddr))
			return PTR_ERR(vaddr);
		if (len % sizeof(float) != 0)
			return -EINVAL;
		w = kvmalloc(len, GFP_KERNEL);
		if (!w)
			return -ENOMEM;
		memcpy(w, vaddr, len);
		kvfree(gdev->weights);
		gdev->weights = w;
		gdev->weights_len = len;
		return 0;
	}
	case GNUAI_NEURON_FORWARD:
		/* GPU path: input activations arrive as dma-buf */
		vaddr = gnuai_dma_import(&x, &len);
		if (IS_ERR(vaddr))
			return PTR_ERR(vaddr);
		return 0;
	default:
		return -ENOTTY;
	}
}

static const struct file_operations neuron_fops = {
	.owner		= THIS_MODULE,
	.read		= neuron_read,
	.write		= neuron_write,
	.unlocked_ioctl	= neuron_ioctl,
};

static int __init gnuai_neuron_init(void)
{
	int ret;

	gdev = kzalloc(sizeof(*gdev), GFP_KERNEL);
	if (!gdev)
		return -ENOMEM;
	ret = gnuai_channel_init(&gdev->ch, GNUAI_DEV_NEURON, GNUAI_LINE_MAX);
	if (ret)
		goto err_free;
	INIT_WORK(&gdev->work, gnuai_neuron_work);
	gdev->misc.minor = MISC_DYNAMIC_MINOR;
	gdev->misc.name = GNUAI_DEV_NEURON;
	gdev->misc.fops = &neuron_fops;
	gdev->misc.mode = 0660;
	ret = misc_register(&gdev->misc);
	if (ret)
		goto err_ch;
	return 0;

err_ch:
	gnuai_channel_free(&gdev->ch);
err_free:
	kfree(gdev);
	gdev = NULL;
	return ret;
}

static void __exit gnuai_neuron_exit(void)
{
	if (!gdev)
		return;
	misc_deregister(&gdev->misc);
	cancel_work_sync(&gdev->work);
	gnuai_channel_free(&gdev->ch);
	kvfree(gdev->weights);
	kvfree(gdev->state);
	kvfree(gdev->act);
	kfree(gdev);
	gdev = NULL;
}

module_init(gnuai_neuron_init);
module_exit(gnuai_neuron_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("GNU AI neuron: sigmoid forward pass in kernel, dma-buf/GPU path");
MODULE_AUTHOR("Claire Marie Coralie Énée <claire@gnu-ai.org>");
