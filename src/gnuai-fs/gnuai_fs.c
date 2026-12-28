/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */
/*
 * gnuai_fs.c — the "kernel translator" module: a small in-kernel
 * filesystem exposing the GNU AI nodes as files, in the spirit of
 * fusefs (fs/fuse) but self-contained: the VFS nodes map 1:1 onto the
 * char devices of the other modules, so a FUSE-like mount gives
 *
 *   mount -t gnuai none /gnuai
 *   /gnuai/orchestrate   == /dev/gnuai-orch
 *   /gnuai/db            == /dev/gnuai-db
 *   /gnuai/llm1..llmN    == /dev/gnuai-neuron (fleet)
 *
 * read/write on those files are forwarded to the device fops, so the
 * Hurd "translator node" scripting interface (one JSON line in, one
 * line out) works unchanged on Linux.
 */
#include <linux/module.h>
#include <linux/fs.h>
#include <linux/pagemap.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include "../include/gnuai_protocol.h"

#define GNUAI_FS_MAGIC		0x67a1a1
#define GNUAI_ROOT_INO		2

/* which node a file represents */
enum gnuai_node_kind { NODE_ORCH, NODE_DB, NODE_LLM };

struct gnuai_inode_info {
	enum gnuai_node_kind kind;
	int instance;		/* for NODE_LLM */
};

/* forward declarations: fill_super needs the ops defined below */
static const struct super_operations gnuai_sops;
static const struct inode_operations gnuai_dir_iops;
static const struct file_operations gnuai_dir_fops;
static const struct file_operations gnuai_node_fops;

static int gnuai_fill_super(struct super_block *sb, void *data, int silent)
{
	struct inode *root;

	sb->s_magic = GNUAI_FS_MAGIC;
	sb->s_op = &gnuai_sops;
	root = new_inode(sb);
	if (!root)
		return -ENOMEM;
	root->i_ino = GNUAI_ROOT_INO;
	root->i_mode = S_IFDIR | 0755;
	root->i_op = &gnuai_dir_iops;
	root->i_fop = &gnuai_dir_fops;
	sb->s_root = d_make_root(root);
	if (!sb->s_root)
		return -ENOMEM;
	return 0;
}

/* --- file operations: forward to the char device ------------------- */

static const char *node_dev(enum gnuai_node_kind kind, int instance)
{
	switch (kind) {
	case NODE_ORCH:	return GNUAI_DEV_ORCH;
	case NODE_DB:		return GNUAI_DEV_DB;
	default:		return GNUAI_DEV_NEURON;
	}
}

/* vfs_read/vfs_write are not exported to modules, and since 6.12
 * kernel_read/kernel_write go through ->write_iter only: call the
 * device fops directly instead.  They take the __user pointer as-is
 * (they do their own copy_from/to_user), so no bounce buffer. */
static ssize_t gnuai_node_xfer(struct file *f, void __user *ubuf,
			       size_t count, loff_t *ppos, bool is_read)
{
	struct inode *inode = file_inode(f);
	enum gnuai_node_kind kind = (enum gnuai_node_kind)
				     (unsigned long) inode->i_private;
	char devpath[32];
	struct file *dev;
	ssize_t ret;

	if (count == 0)
		return 0;
	if (count > GNUAI_LINE_MAX)
		return -EMSGSIZE;
	snprintf(devpath, sizeof(devpath), "/dev/%s", node_dev(kind, 0));
	dev = filp_open(devpath, O_RDWR, 0);
	if (IS_ERR(dev))
		return PTR_ERR(dev);
	if (is_read)
		ret = dev->f_op->read(dev, ubuf, count, ppos);
	else
		ret = dev->f_op->write(dev, ubuf, count, ppos);
	filp_close(dev, NULL);
	return ret;
}

static ssize_t gnuai_node_read(struct file *f, char __user *ubuf,
			       size_t count, loff_t *ppos)
{
	return gnuai_node_xfer(f, ubuf, count, ppos, true);
}

static ssize_t gnuai_node_write(struct file *f, const char __user *ubuf,
				size_t count, loff_t *ppos)
{
	return gnuai_node_xfer(f, (void __user *) ubuf, count, ppos, false);
}

static const struct file_operations gnuai_node_fops = {
	.owner	= THIS_MODULE,
	.read	= gnuai_node_read,
	.write	= gnuai_node_write,
	.llseek	= noop_llseek,
};

static struct dentry *gnuai_lookup(struct inode *dir, struct dentry *dentry,
				   unsigned int flags)
{
	struct inode *inode = new_inode(dir->i_sb);

	if (!inode)
		return ERR_PTR(-ENOMEM);
	inode->i_ino = get_next_ino();
	inode->i_mode = S_IFREG | 0660;
	inode->i_fop = &gnuai_node_fops;
	if (strcmp(dentry->d_name.name, "orchestrate") == 0)
		inode->i_private = (void *) (unsigned long) NODE_ORCH;
	else if (strcmp(dentry->d_name.name, "db") == 0)
		inode->i_private = (void *) (unsigned long) NODE_DB;
	else
		inode->i_private = (void *) (unsigned long) NODE_LLM;
	d_add(dentry, inode);
	return NULL;
}

static const struct inode_operations gnuai_dir_iops = {
	.lookup = gnuai_lookup,
};

static int gnuai_iterate(struct file *f, struct dir_context *ctx)
{
	if (!dir_emit_dots(f, ctx))
		return 0;
	if (ctx->pos == 2 && dir_emit(ctx, "orchestrate", 11, 3, DT_REG))
		ctx->pos = 3;
	if (ctx->pos == 3 && dir_emit(ctx, "db", 2, 4, DT_REG))
		ctx->pos = 4;
	if (ctx->pos == 4 && dir_emit(ctx, "llm1", 4, 5, DT_REG))
		ctx->pos = 5;
	return 0;
}

static const struct file_operations gnuai_dir_fops = {
	.owner		= THIS_MODULE,
	.iterate_shared	= gnuai_iterate,
	.llseek		= noop_llseek,
};

static const struct super_operations gnuai_sops = {
	.statfs		= simple_statfs,
	.drop_inode	= generic_delete_inode,
};


static struct dentry *gnuai_mount(struct file_system_type *fs_type,
				  int flags, const char *dev_name, void *data)
{
	return mount_nodev(fs_type, flags, data, gnuai_fill_super);
}

static struct file_system_type gnuai_fs_type = {
	.owner		= THIS_MODULE,
	.name		= GNUAI_FS_NAME,
	.mount		= gnuai_mount,
	.kill_sb	= kill_anon_super,
	/* no FS_USERNS_MOUNT: an unprivileged userns must not be able to
	 * mount this fs and reach the /dev/gnuai-* backends */
};

static int __init gnuai_fs_init(void)
{
	return register_filesystem(&gnuai_fs_type);
}

static void __exit gnuai_fs_exit(void)
{
	unregister_filesystem(&gnuai_fs_type);
}

module_init(gnuai_fs_init);
module_exit(gnuai_fs_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("GNU AI translator filesystem: /gnuai/{orchestrate,db,llmN}");
MODULE_AUTHOR("Claire Marie Coralie Énée <claire@gnu-ai.org>");
