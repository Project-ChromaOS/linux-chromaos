// SPDX-License-Identifier: GPL-2.0-only
/*
 * Xtables: countdown/growing quota2 match with named counters (/proc/net/xt_quota)
 * Compatible with Android 13 netd xt_quota2 revision 3 ABI.
 */
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/netfilter/x_tables.h>
#include <linux/proc_fs.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/user_namespace.h>
#include <net/net_namespace.h>
#include <net/netns/generic.h>

enum {
	XT_QUOTA_INVERT    = 1 << 0,
	XT_QUOTA_GROW      = 1 << 1,
	XT_QUOTA_PACKET    = 1 << 2,
	XT_QUOTA_NO_CHANGE = 1 << 3,
	XT_QUOTA_MASK      = 0x0f,
};

struct xt_quota_counter {
	u64 quota;
	spinlock_t lock;
	struct list_head list;
	struct rcu_head rcu;
	char name[15];
	struct proc_dir_entry *procfs_entry;
	unsigned int refcnt;
};

struct xt_quota_mtinfo2 {
	char name[15];
	u8 flags;
	__aligned_u64 quota;
	struct xt_quota_counter *master;
};

struct xt_quota2_net {
	struct list_head counter_list;
	struct mutex lock;
	struct proc_dir_entry *proc_dir;
};

static unsigned int quota2_net_id __read_mostly;

static inline struct xt_quota2_net *quota2_pernet(struct net *net)
{
	return net_generic(net, quota2_net_id);
}

static ssize_t quota_proc_read(struct file *file, char __user *buf,
			       size_t size, loff_t *ppos)
{
	struct xt_quota_counter *e = pde_data(file_inode(file));
	char tmp[32];
	u64 val;
	int len;

	spin_lock_bh(&e->lock);
	val = e->quota;
	spin_unlock_bh(&e->lock);

	len = scnprintf(tmp, sizeof(tmp), "%llu\n", val);
	return simple_read_from_buffer(buf, size, ppos, tmp, len);
}

static ssize_t quota_proc_write(struct file *file, const char __user *buf,
				size_t size, loff_t *ppos)
{
	struct xt_quota_counter *e = pde_data(file_inode(file));
	char tmp[32];
	u64 val;
	size_t n;
	int ret;

	n = min(size, sizeof(tmp) - 1);
	if (copy_from_user(tmp, buf, n))
		return -EFAULT;
	tmp[n] = '\0';

	ret = kstrtou64(strim(tmp), 10, &val);
	if (ret < 0)
		return ret;

	spin_lock_bh(&e->lock);
	e->quota = val;
	spin_unlock_bh(&e->lock);

	return size;
}

static const struct proc_ops quota2_proc_ops = {
	.proc_read  = quota_proc_read,
	.proc_write = quota_proc_write,
	.proc_lseek = default_llseek,
};

static struct xt_quota_counter *
q2_get_counter(struct net *net, const char *name, u64 init_quota, bool named)
{
	struct xt_quota2_net *qnet = quota2_pernet(net);
	struct xt_quota_counter *e;

	if (!named) {
		e = kzalloc(sizeof(*e), GFP_KERNEL);
		if (!e)
			return ERR_PTR(-ENOMEM);
		spin_lock_init(&e->lock);
		e->quota = init_quota;
		e->refcnt = 1;
		return e;
	}

	if (strchr(name, '/') || strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
		return ERR_PTR(-EINVAL);

	mutex_lock(&qnet->lock);
	list_for_each_entry(e, &qnet->counter_list, list) {
		if (strcmp(e->name, name) == 0) {
			e->refcnt++;
			mutex_unlock(&qnet->lock);
			return e;
		}
	}

	e = kzalloc(sizeof(*e), GFP_KERNEL);
	if (!e) {
		mutex_unlock(&qnet->lock);
		return ERR_PTR(-ENOMEM);
	}
	spin_lock_init(&e->lock);
	strscpy(e->name, name, sizeof(e->name));
	e->quota = init_quota;
	e->refcnt = 1;

	if (qnet->proc_dir) {
		e->procfs_entry = proc_create_data(e->name, 0644,
						   qnet->proc_dir,
						   &quota2_proc_ops, e);
		if (!e->procfs_entry) {
			kfree(e);
			mutex_unlock(&qnet->lock);
			return ERR_PTR(-ENOMEM);
		}
		proc_set_user(e->procfs_entry,
			      make_kuid(net->user_ns, 0),
			      make_kgid(net->user_ns, 0));
	}

	list_add_tail(&e->list, &qnet->counter_list);
	mutex_unlock(&qnet->lock);
	return e;
}

static bool quota_mt2(const struct sk_buff *skb, struct xt_action_param *par)
{
	struct xt_quota_mtinfo2 *q = (void *)par->matchinfo;
	struct xt_quota_counter *e = q->master;
	bool ret = q->flags & XT_QUOTA_INVERT;
	u64 delta = (q->flags & XT_QUOTA_PACKET) ? 1 : skb->len;

	spin_lock_bh(&e->lock);
	if (q->flags & XT_QUOTA_GROW) {
		if (!(q->flags & XT_QUOTA_NO_CHANGE))
			e->quota += delta;
		ret = !ret;
	} else {
		if (e->quota >= delta) {
			if (!(q->flags & XT_QUOTA_NO_CHANGE))
				e->quota -= delta;
			ret = !ret;
		} else {
			if (!(q->flags & XT_QUOTA_NO_CHANGE))
				e->quota = 0;
		}
	}
	spin_unlock_bh(&e->lock);

	return ret;
}

static int quota_mt2_check(const struct xt_mtchk_param *par)
{
	struct xt_quota_mtinfo2 *q = par->matchinfo;
	struct xt_quota_counter *e;

	if (q->flags & ~XT_QUOTA_MASK)
		return -EINVAL;

	q->name[sizeof(q->name) - 1] = '\0';
	e = q2_get_counter(par->net, q->name, q->quota, q->name[0] != '\0');
	if (IS_ERR(e))
		return PTR_ERR(e);

	q->master = e;
	return 0;
}

static void quota_mt2_destroy(const struct xt_mtdtor_param *par)
{
	const struct xt_quota_mtinfo2 *q = par->matchinfo;
	struct xt_quota_counter *e = q->master;
	struct xt_quota2_net *qnet;

	if (!e)
		return;

	if (e->name[0] == '\0') {
		kfree(e);
		return;
	}

	qnet = quota2_pernet(par->net);
	mutex_lock(&qnet->lock);
	if (--e->refcnt == 0) {
		list_del(&e->list);
		if (qnet->proc_dir)
			remove_proc_entry(e->name, qnet->proc_dir);
		kfree_rcu(e, rcu);
	}
	mutex_unlock(&qnet->lock);
}

static struct xt_match quota_mt2_reg __read_mostly = {
	.name       = "quota2",
	.revision   = 3,
	.family     = NFPROTO_UNSPEC,
	.match      = quota_mt2,
	.checkentry = quota_mt2_check,
	.destroy    = quota_mt2_destroy,
	.matchsize  = sizeof(struct xt_quota_mtinfo2),
	.usersize   = offsetof(struct xt_quota_mtinfo2, master),
	.me         = THIS_MODULE,
};

static int __net_init quota2_net_init(struct net *net)
{
	struct xt_quota2_net *qnet = quota2_pernet(net);

	INIT_LIST_HEAD(&qnet->counter_list);
	mutex_init(&qnet->lock);
	qnet->proc_dir = proc_net_mkdir(net, "xt_quota", net->proc_net);
	if (qnet->proc_dir) {
		proc_set_user(qnet->proc_dir,
			      make_kuid(net->user_ns, 0),
			      make_kgid(net->user_ns, 0));
	}
	return 0;
}

static void __net_exit quota2_net_exit(struct net *net)
{
	struct xt_quota2_net *qnet = quota2_pernet(net);

	if (qnet->proc_dir)
		remove_proc_entry("xt_quota", net->proc_net);
}

static struct pernet_operations quota2_net_ops = {
	.init = quota2_net_init,
	.exit = quota2_net_exit,
	.id   = &quota2_net_id,
	.size = sizeof(struct xt_quota2_net),
};

static int __init quota_mt2_init(void)
{
	int ret;

	ret = register_pernet_subsys(&quota2_net_ops);
	if (ret < 0)
		return ret;
	ret = xt_register_match(&quota_mt2_reg);
	if (ret < 0)
		unregister_pernet_subsys(&quota2_net_ops);
	return ret;
}

static void __exit quota_mt2_exit(void)
{
	xt_unregister_match(&quota_mt2_reg);
	unregister_pernet_subsys(&quota2_net_ops);
}

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Android / FydeOS port");
MODULE_DESCRIPTION("Xtables: countdown/named quota2 match (rev 3)");
MODULE_ALIAS("ipt_quota2");
MODULE_ALIAS("ip6t_quota2");

module_init(quota_mt2_init);
module_exit(quota_mt2_exit);
