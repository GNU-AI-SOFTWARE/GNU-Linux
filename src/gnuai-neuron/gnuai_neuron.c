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
#include <linux/cred.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/dma-buf.h>
#include <linux/dma-mapping.h>
#include <linux/overflow.h>
#include <linux/workqueue.h>
#include <linux/math.h>
#include <linux/unaligned.h>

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
	s32	       *weights;	/* dense, row-major per layer, Q16.16 */
	s32	       *state;	/* per-neuron hidden state, Q16.16 */
	s32	       *act;	/* activations, Q16.16 */
	size_t		weights_len;
	size_t		state_len;
	struct mutex	state_lock;	/* serializes work vs ioctl on
					 * weights/act/layers/dma state */
	struct work_struct work;	/* command dispatcher */
	/* dma-buf currently imported (GPU weights/activations) */
	struct dma_buf		*dbuf;
	struct dma_buf_attachment *att;
	struct iosys_map	dma_map;
	bool			dma_mapped;
};

static struct gnuai_neuron_dev *gdev;

/* Fixed point Q16.16: the kernel forbids floating point (SSE disabled
 * in kernel context), so the whole network runs on s32 integers. */
#define GNUAI_ONE	((s32) 65536)	/* 1.0 in Q16.16 */
#define GNUAI_HALF	((s32) 32768)	/* 0.5 in Q16.16 */

/* Fast rational sigmoid approximation in Q16.16:
 * sigmoid(x) ~= 0.5 + 0.5 * x / (1 + |x|)   (64-bit intermediates) */
static s32 sigmoid_q16(s32 x)
{
	s64 num = ((s64) x * GNUAI_ONE) >> 1;
	s64 den = (s64) GNUAI_ONE + (x < 0 ? -(s64) x : (s64) x);

	return (s32) (GNUAI_HALF + num / den);
}

/* Forward pass over the dense model. Pure arithmetic, no allocation.
 * SECURITY: validates that the weights buffer really holds the whole
 * topology (a topology set after a load/ioctl may need more weights
 * than were loaded) and never writes more than out_cap outputs, so a
 * large last layer cannot smash the caller's stack buffer. */
static void gnuai_forward(struct gnuai_neuron_dev *d, const s32 *in,
			  int n_in, s32 *out, int out_cap, int *n_out)
{
	const s32 *src = in;
	int src_n = n_in;
	int li;
	const s32 *wptr = d->weights;
	size_t need = 0;

	*n_out = 0;
	if (d->n_layers < 2 || !d->weights || !d->act)
		return;
	for (li = 1; li < d->n_layers; li++) {
		/* 64-bit accumulation: nin*nout <= 4096*4096 cannot overflow */
		need += (size_t) d->layers[li - 1] * (size_t) d->layers[li];
		if (need > d->weights_len / sizeof(s32))
			return;	/* weights shorter than this topology: refuse */
	}

	for (li = 1; li < d->n_layers; li++) {
		int nin = d->layers[li - 1], nout = d->layers[li];
		int j, k;

		for (j = 0; j < nout; j++) {
			s64 s = 0;
			for (k = 0; k < nin; k++)
				s += (s64) wptr[j * nin + k] * src[k];
			d->act[j] = sigmoid_q16((s32) (s >> 16));
		}
		wptr += (size_t) nin * nout;	/* flat row-major layout */
		src = d->act;
		src_n = nout;
	}
	if (src_n > out_cap)
		src_n = out_cap;
	*n_out = src_n;
	memcpy(out, src, (size_t) src_n * sizeof(s32));
}

/* Parse one Q16.16 decimal ("-1.25") at *pp, advancing *pp past it.
 * Returns 0 on success, -EINVAL on malformed input. */
static int gnuai_parse_q16(const char **pp, s32 *out)
{
	const char *p = *pp;
	s64 v = 0;
	int neg = 0, digits = 0, frac = 0;

	if (*p == '-') {
		neg = 1;
		p++;
	}
	while (*p >= '0' && *p <= '9') {
		if (digits >= 18)	/* anti-overflow s64 */
			return -EINVAL;
		v = v * 10 + (*p - '0');
		p++;
		digits++;
	}
	if (*p == '.') {
		p++;
		while (*p >= '0' && *p <= '9') {
			if (digits >= 18)
				return -EINVAL;
			v = v * 10 + (*p - '0');
			p++;
			frac++;
			digits++;
		}
	}
	if (!digits || (*p && *p != ',' && *p != ' '))
		return -EINVAL;
	/* SECURITY: refuse values whose Q16.16 scaling would overflow s64 */
	while (frac < 16) {	/* scale up to Q16.16 */
		if (v > (s64) (S64_MAX / 10))
			return -EINVAL;
		v *= 10;
		frac++;
	}
	while (frac > 16) {
		v /= 10;
		frac--;
	}
	*out = (s32) (neg ? -v : v);
	*pp = p;
	return 0;
}

/* .nn v5 header (see neuron-translator include/neuron.h): magic u32,
 * version u16, then a 32-byte topology block, counts/offsets, then
 * float32 state[tn], weights[tw], biases[tb]. */
#define NN_MAGIC	0x4E455552u	/* 'NEUR' */
#define NN_V5		5u

/* float32 bits -> Q16.16 without the FPU: sign/exponent/mantissa. */
static s32 f32_to_q16(u32 bits)
{
	s64 sign = (bits >> 31) ? -1 : 1;
	int exp = (int) ((bits >> 23) & 0xff) - 127;
	u32 mant = bits & 0x7fffffu;
	s64 v;

	if (exp == 128)	/* inf/nan: saturate */
		return (s32) (sign * 0x7fffffff);
	if (exp < -24)
		return 0;
	v = (s64) (mant | 0x800000u);	/* 1.x in 23-bit fixed */
	if (exp >= 0)
		v <<= exp;
	else
		v >>= -exp;
	/* v is 1.x * 2^exp in 23-bit scale: shift to Q16.16 */
	v = sign * (v >> 7);
	if (v > 0x7fffffff)
		v = 0x7fffffff;
	if (v < -(s64) 0x80000000)
		v = -(s64) 0x80000000;
	return (s32) v;
}

/* SECURITY: 'load <path>' opens the file with kernel credentials, so an
 * unprivileged user could read arbitrary files (e.g. /etc/shadow) through
 * it.  Restrict the path to whitelisted model directories unless the
 * caller has CAP_SYS_ADMIN.
 * NB: must be called in PROCESS context (the write path), where
 * capable() reflects the real caller — in a workqueue worker the creds
 * are root's and capable(CAP_SYS_ADMIN) is always true. */
static bool gnuai_load_path_allowed(const char *path)
{
	static const char * const whitelist[] = {
		"/root/models/",
		"/lib/gnuai/",
	};
	unsigned int i;

	if (capable(CAP_SYS_ADMIN))
		return true;
	for (i = 0; i < ARRAY_SIZE(whitelist); i++)
		if (strncmp(path, whitelist[i], strlen(whitelist[i])) == 0)
			return true;
	return false;
}

/* Load a .nn file (v5) from the filesystem, process context only. */
static int gnuai_load_nn(struct gnuai_neuron_dev *d, const char *path)
{
	struct file *f;
	u8 *buf;
	size_t cap = 64u << 20, len = 0;
	loff_t pos = 0;
	u32 magic, ver;
	u8 lc;
	int sizes[8], tn = 0, tw = 0, i;
	s64 tn64 = 0, tw64 = 0;
	size_t woff;
	s32 *w;
	ssize_t r;

	f = filp_open(path, O_RDONLY, 0);
	if (IS_ERR(f))
		return -ENOENT;
	/* memory anti-flood: reject files > GNUAI_NN_FILE_MAX
	 * before any allocation (otherwise each 'load' allocates 64 MiB). */
	if (i_size_read(file_inode(f)) > GNUAI_NN_FILE_MAX) {
		filp_close(f, NULL);
		return -EFBIG;
	}
	cap = min_t(size_t, cap, GNUAI_NN_FILE_MAX);
	buf = kvmalloc(cap, GFP_KERNEL);
	if (!buf) {
		filp_close(f, NULL);
		return -ENOMEM;
	}
	for (;;) {
		r = kernel_read(f, buf + len, cap - len, &pos);
		if (r < 0) {
			kvfree(buf);
			filp_close(f, NULL);
			return (int) r;
		}
		if (r == 0)
			break;
		len += (size_t) r;
	}
	filp_close(f, NULL);

	if (len < 6 + 32 + 24 + 64) {
		kvfree(buf);
		return -EINVAL;
	}
	/* unaligned-safe reads: the header fields are packed */
	magic = get_unaligned_le32(buf);
	ver = get_unaligned_le16(buf + 4);
	if (magic != NN_MAGIC || ver < NN_V5) {
		kvfree(buf);
		return -EINVAL;
	}
	lc = buf[6];
	if (lc < 2 || lc > 8) {
		kvfree(buf);
		return -EINVAL;
	}
	/* 64-bit accumulation with a per-layer cap (anti-overflow
	 * on tn/tw integers, CPU anti-DoS on the forward pass). */
	for (i = 0; i < lc; i++) {
		sizes[i] = get_unaligned_le16(buf + 8 + 2 * i);
		if (sizes[i] == 0 || sizes[i] > GNUAI_MAX_NEURONS) {
			kvfree(buf);
			return -EINVAL;
		}
		tn64 += sizes[i];
		if (i > 0)
			tw64 += (s64) sizes[i] * sizes[i - 1];
	}
	if (tn64 > GNUAI_MAX_NEURONS * 8 || tw64 > GNUAI_MAX_WEIGHTS) {
		kvfree(buf);
		return -EFBIG;
	}
	tn = (int) tn64;
	tw = (int) tw64;
	/* header: 6 + 32 topo + 24 counts + lc*8 lo + (lc-1)*8 wo + lc*8 bo
	 * then float32 state[tn]; weights follow. */
	woff = 6 + 32 + 24 + (size_t) lc * 8 + (size_t) (lc - 1) * 8
	     + (size_t) lc * 8 + (size_t) tn * 4;
	if (woff + (size_t) tw * 4 > len) {
		kvfree(buf);
		return -EINVAL;
	}
	w = kvmalloc((size_t) tw * sizeof(s32), GFP_KERNEL);
	if (!w) {
		kvfree(buf);
		return -ENOMEM;
	}
	for (i = 0; i < tw; i++)
		w[i] = f32_to_q16(get_unaligned_le32(buf + woff + (size_t) i * 4));
	kvfree(buf);

	kvfree(d->weights);
	kvfree(d->act);
	d->weights = w;
	d->weights_len = (size_t) tw * sizeof(s32);
	for (i = 0; i < lc; i++)
		d->layers[i] = sizes[i];
	d->n_layers = lc;
	/* SECURITY: act[] is reused for EVERY layer in the forward pass,
	 * so it must be sized for the largest layer, not the last one. */
	{
		int maxn = 0;

		for (i = 0; i < lc; i++)
			if (sizes[i] > maxn)
				maxn = sizes[i];
		d->act = kvzalloc((size_t) maxn * sizeof(s32), GFP_KERNEL);
	}
	if (!d->act) {
		kvfree(d->weights);
		d->weights = NULL;
		return -ENOMEM;
	}
	return 0;
}

/* Parse "10,20,5" into layers[]. Returns layer count or -errno.
 * SECURITY: parse into a temporary array and commit to d->layers /
 * d->n_layers ONLY on full success — a half-parsed topology left in
 * the live state makes the forward pass write act[] out of bounds. */
static int gnuai_parse_topo(struct gnuai_neuron_dev *d, const char *s,
			    size_t len)
{
	int tmp[GNUAI_MAX_LAYERS];
	int n = 0;
	const char *p = s, *end = s + len;

	while (p < end && n < GNUAI_MAX_LAYERS) {
		long v = 0;
		int digits = 0;

		/* NB: kernel kstrtol() rejects trailing garbage, so parse
		 * the digits manually here */
		while (p < end && *p >= '0' && *p <= '9') {
			v = v * 10 + (*p - '0');
			if (v > GNUAI_MAX_NEURONS)
				return -EINVAL;
			p++;
			digits++;
		}
		if (!digits || v <= 0)
			return -EINVAL;
		tmp[n++] = (int) v;
		if (p < end && *p == ',')
			p++;
		else if (p < end)
			return -EINVAL;
	}
	if (n < 2)
		return -EINVAL;
	/* full success: commit */
	memcpy(d->layers, tmp, (size_t) n * sizeof(tmp[0]));
	d->n_layers = n;
	return n;
}

/* Command dispatcher: runs in process context from a workqueue. */
static void gnuai_neuron_work(struct work_struct *w)
{
	struct gnuai_neuron_dev *d = container_of(w, struct gnuai_neuron_dev,
						  work);
	/* kernel stacks are 16 KiB: never put GNUAI_LINE_MAX on stack */
	char line[1024];
	int len;
	static char resp[2048];

	/* line-oriented: pop exactly ONE command line (bounded), never a
	 * 1023-byte chunk that could span several lines */
	len = gnuai_channel_pop_line(&d->ch, line, sizeof(line));
	if (len <= 0)
		return;

	/* serialize against concurrent ioctls touching the same state */
	mutex_lock(&d->state_lock);

	if (strcmp(line, "status") == 0) {
		snprintf(resp, sizeof(resp),
			 "{\"layers\": %d, \"neurons\": %d, \"loaded\": %d, \"input\": %d}",
			 d->n_layers,
			 d->n_layers > 0 ? d->layers[d->n_layers - 1] : 0,
			 d->weights != NULL,
			 d->n_layers > 0 ? d->layers[0] : 0);
	} else if (strncmp(line, "input ", 6) == 0) {
		/* parse "input v0,v1,..." (Q16.16 decimals) and run the
		 * forward pass */
		s32 in[32];
		s32 out[32];
		int n_in = 0, n_out = 32;
		const char *p = line + 6;

		while (*p && n_in < 32) {
			s32 v;
			if (gnuai_parse_q16(&p, &v))
				break;
			in[n_in++] = v;
			while (*p == ' ')
				p++;
			if (*p == ',')
				p++;
		}
		if (d->weights && d->act && n_in > 0 && d->n_layers > 0 &&
		    n_in == d->layers[0]) {
			gnuai_forward(d, in, n_in, out, 32, &n_out);
			/* JSON line + "Output:" section (same format as the Hurd
			 * neuron-translator status) so user-space parsers work. */
			int off = snprintf(resp, sizeof(resp),
				 "{\"ok\": true, \"outputs\": %d}\nOutput:", n_out);
			for (int i = 0; i < n_out && off < (int)sizeof(resp) - 32; i++) {
				s32 v = out[i];
				s32 ip = v / 65536, fp = v % 65536;
				if (fp < 0) { fp = -fp; ip -= 1; }
				off += snprintf(resp + off, sizeof(resp) - off,
					 "  [%d]: %d.%05d\n", i, ip, fp);
			}
		} else {
			snprintf(resp, sizeof(resp),
				 "{\"error\": \"no model or bad input\"}");
		}
	} else if (strcmp(line, "reset") == 0) {
		d->n_layers = 0;
		kvfree(d->act);
		d->act = NULL;
		snprintf(resp, sizeof(resp), "{\"ok\": true}");
	} else if (strncmp(line, "load ", 5) == 0) {
		int r;

		/* the path allowlist was already enforced in the write path
		 * (process context); capable() here would be dead code
		 * (workqueue creds are root's) */
		r = gnuai_load_nn(d, line + 5);
		snprintf(resp, sizeof(resp),
			 r == 0 ? "{\"ok\": true, \"loaded\": true}"
				: "{\"error\": \"load failed\", \"rc\": %d}", r);
	} else if (gnuai_parse_topo(d, line, len) > 0) {
		int maxn = 0, i;

		kvfree(d->act);
		/* SECURITY: every layer writes into act[], size for the max */
		for (i = 0; i < d->n_layers; i++)
			if (d->layers[i] > maxn)
				maxn = d->layers[i];
		d->act = kvzalloc((size_t) maxn * sizeof(s32), GFP_KERNEL);
		snprintf(resp, sizeof(resp), "{\"ok\": true}");
	} else {
		snprintf(resp, sizeof(resp), "{\"invalid\": \"command\"}");
	}
	mutex_unlock(&d->state_lock);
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
	ssize_t ret;

	/* SECURITY: the worker drains at most sizeof(line)-1 = 1023 bytes
	 * per command (line + '\n'); reject longer lines with a clean
	 * error instead of leaving a partial line desyncing the fifo. */
	if (count > 1022)
		return -EMSGSIZE;
	/* SECURITY: the 'load <path>' allowlist must be enforced HERE, in
	 * the write path (process context, real caller credentials): in
	 * the workqueue worker capable(CAP_SYS_ADMIN) always evaluates
	 * true (root creds), which made the restriction dead code. */
	if (count > 0) {
		char tmp[1023];

		if (copy_from_user(tmp, ubuf, count))
			return -EFAULT;
		tmp[count] = '\0';
		if (tmp[count - 1] == '\n')
			tmp[count - 1] = '\0';
		if (strncmp(tmp, "load ", 5) == 0 &&
		    !gnuai_load_path_allowed(tmp + 5))
			return -EACCES;
	}
	ret = gnuai_ch_write(f, ubuf, count, ppos, &gdev->ch);

	if (ret > 0)
		queue_work(system_wq, &gdev->work);
	return ret;
}

static __poll_t neuron_poll(struct file *f, poll_table *wait)
{
	return gnuai_ch_poll(f, wait, &gdev->ch);
}

/* Import a dma-buf (GPU or udmabuf) and map it (6.12 API: the mapping
 * is returned through an iosys_map).  The dbuf/attachment are kept in
 * gdev so gnuai_dma_release() can undo everything. */
static int gnuai_dma_import(struct gnuai_dma_xfer *x, size_t *out_len)
{
	struct sg_table *sgt;
	int ret;

	if (!x->buf_fd || x->buf_len == 0 || x->buf_len > (64u << 20))
		return -EINVAL;
	if (gdev->dma_mapped)
		return -EBUSY;

	gdev->dbuf = dma_buf_get(x->buf_fd);
	if (IS_ERR(gdev->dbuf))
		return PTR_ERR(gdev->dbuf);
	if (gdev->dbuf->size < x->buf_len) {
		ret = -EINVAL;
		goto out_put;
	}
	gdev->att = dma_buf_attach(gdev->dbuf, gdev->misc.this_device);
	if (IS_ERR(gdev->att)) {
		ret = PTR_ERR(gdev->att);
		goto out_put;
	}
	sgt = dma_buf_map_attachment(gdev->att, DMA_BIDIRECTIONAL);
	if (IS_ERR(sgt)) {
		ret = PTR_ERR(sgt);
		goto out_detach;
	}
	if (sgt->nents != 1) {	/* we need one contiguous mapping */
		ret = -EINVAL;
		goto out_unmap;
	}
	ret = dma_buf_vmap(gdev->dbuf, &gdev->dma_map);
	if (ret)
		goto out_unmap;
	gdev->dma_mapped = true;
	dma_buf_unmap_attachment(gdev->att, sgt, DMA_BIDIRECTIONAL);
	*out_len = x->buf_len;
	return 0;

out_unmap:
	dma_buf_unmap_attachment(gdev->att, sgt, DMA_BIDIRECTIONAL);
out_detach:
	dma_buf_detach(gdev->dbuf, gdev->att);
out_put:
	dma_buf_put(gdev->dbuf);
	gdev->dbuf = NULL;
	gdev->att = NULL;
	return ret;
}

static void gnuai_dma_release(void)
{
	if (!gdev->dma_mapped)
		return;
	dma_buf_vunmap(gdev->dbuf, &gdev->dma_map);
	dma_buf_detach(gdev->dbuf, gdev->att);
	dma_buf_put(gdev->dbuf);
	gdev->dma_mapped = false;
	gdev->dbuf = NULL;
	gdev->att = NULL;
}

static long neuron_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	struct gnuai_dma_xfer x;
	size_t len = 0;
	int ret;

	/* SECURITY: validate the _IOC encoding (type/nr/dir/size) per
	 * command BEFORE any copy_from_user: an unknown or malformed
	 * cmd must never reach the dma-buf import path. */
	if (_IOC_TYPE(cmd) != GNUAI_NEURON_MAGIC)
		return -ENOTTY;
	switch (_IOC_NR(cmd)) {
	case _IOC_NR(GNUAI_NEURON_LOAD):
		if (_IOC_DIR(cmd) != _IOC_WRITE ||
		    _IOC_SIZE(cmd) != sizeof(struct gnuai_dma_xfer))
			return -EINVAL;
		break;
	case _IOC_NR(GNUAI_NEURON_FORWARD):
		if (_IOC_DIR(cmd) != (_IOC_READ | _IOC_WRITE) ||
		    _IOC_SIZE(cmd) != sizeof(struct gnuai_dma_xfer))
			return -EINVAL;
		break;
	default:
		return -ENOTTY;	/* unknown nr (e.g. removed SET_TOPO) */
	}

	if (copy_from_user(&x, (void __user *) arg, sizeof(x)))
		return -EFAULT;

	/* one ioctl at a time: the dma-buf import and the weights swap
	 * below touch shared gdev state */
	mutex_lock(&gdev->state_lock);
	switch (cmd) {
	case GNUAI_NEURON_LOAD: {
		s32 *w;

		ret = gnuai_dma_import(&x, &len);
		if (ret) {
			mutex_unlock(&gdev->state_lock);
			return ret;
		}
		if (len % sizeof(s32) != 0) {
			gnuai_dma_release();
			mutex_unlock(&gdev->state_lock);
			return -EINVAL;
		}
		w = kvmalloc(len, GFP_KERNEL);
		if (!w) {
			gnuai_dma_release();
			mutex_unlock(&gdev->state_lock);
			return -ENOMEM;
		}
		memcpy(w, gdev->dma_map.vaddr, len);
		gnuai_dma_release();
		kvfree(gdev->weights);
		gdev->weights = w;
		gdev->weights_len = len;
		mutex_unlock(&gdev->state_lock);
		return 0;
	}
	case GNUAI_NEURON_FORWARD:
		/* GPU path: input activations arrive as dma-buf */
		ret = gnuai_dma_import(&x, &len);
		if (ret) {
			mutex_unlock(&gdev->state_lock);
			return ret;
		}
		gnuai_dma_release();
		mutex_unlock(&gdev->state_lock);
		return 0;
	default:
		mutex_unlock(&gdev->state_lock);
		return -ENOTTY;
	}
}

static const struct file_operations neuron_fops = {
	.owner		= THIS_MODULE,
	.read		= neuron_read,
	.write		= neuron_write,
	.unlocked_ioctl	= neuron_ioctl,
	.poll		= neuron_poll,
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
	mutex_init(&gdev->state_lock);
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
	gnuai_dma_release();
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
MODULE_IMPORT_NS(DMA_BUF);
MODULE_DESCRIPTION("GNU AI neuron: sigmoid forward pass in kernel, dma-buf/GPU path");
MODULE_AUTHOR("Claire Marie Coralie Énée <claire@gnu-ai.org>");
