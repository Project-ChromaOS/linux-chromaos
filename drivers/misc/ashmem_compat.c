// SPDX-License-Identifier: GPL-2.0
/*
 * Minimal Android ashmem compatibility driver for Linux 7.4+ (FydeOS ARC++).
 * Backed by shmem_file_setup() and vfs_mmap().
 */

#include <linux/compat.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/memfd.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/shmem_fs.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#define ASHMEM_NAME_LEN		256
#define ASHMEM_NAME_DEF		"dev/ashmem"
#define ASHMEM_NAME_PREFIX	"dev/ashmem/"
#define ASHMEM_NAME_PREFIX_LEN	(sizeof(ASHMEM_NAME_PREFIX) - 1)
#define ASHMEM_FULL_NAME_LEN	(ASHMEM_NAME_LEN + ASHMEM_NAME_PREFIX_LEN)

#define ASHMEM_NOT_PURGED	0
#define ASHMEM_IS_PINNED	1

struct ashmem_pin {
	__u32 offset;
	__u32 len;
};

#define __ASHMEMIOC		0x77
#define ASHMEM_SET_NAME		_IOW(__ASHMEMIOC, 1, char[ASHMEM_NAME_LEN])
#define ASHMEM_GET_NAME		_IOR(__ASHMEMIOC, 2, char[ASHMEM_NAME_LEN])
#define ASHMEM_SET_SIZE		_IOW(__ASHMEMIOC, 3, size_t)
#define ASHMEM_GET_SIZE		_IO(__ASHMEMIOC, 4)
#define ASHMEM_SET_PROT_MASK	_IOW(__ASHMEMIOC, 5, unsigned long)
#define ASHMEM_GET_PROT_MASK	_IO(__ASHMEMIOC, 6)
#define ASHMEM_PIN		_IOW(__ASHMEMIOC, 7, struct ashmem_pin)
#define ASHMEM_UNPIN		_IOW(__ASHMEMIOC, 8, struct ashmem_pin)
#define ASHMEM_GET_PIN_STATUS	_IO(__ASHMEMIOC, 9)
#define ASHMEM_PURGE_ALL_CACHES	_IO(__ASHMEMIOC, 10)
#define ASHMEM_GET_FILE_ID	_IOR(__ASHMEMIOC, 11, unsigned long)

#ifdef CONFIG_COMPAT
#define COMPAT_ASHMEM_SET_SIZE		_IOW(__ASHMEMIOC, 3, compat_size_t)
#define COMPAT_ASHMEM_SET_PROT_MASK	_IOW(__ASHMEMIOC, 5, unsigned int)
#define COMPAT_ASHMEM_GET_FILE_ID	_IOR(__ASHMEMIOC, 11, compat_ulong_t)
#endif

#define ASHMEM_PROT_MASK	(PROT_EXEC | PROT_READ | PROT_WRITE)

struct ashmem_area {
	struct mutex lock;
	char name[ASHMEM_FULL_NAME_LEN];
	struct file *file;
	size_t size;
	unsigned long prot_mask;
};

static int ashmem_open(struct inode *inode, struct file *file)
{
	struct ashmem_area *asma;

	asma = kzalloc(sizeof(*asma), GFP_KERNEL);
	if (!asma)
		return -ENOMEM;

	mutex_init(&asma->lock);
	memcpy(asma->name, ASHMEM_NAME_PREFIX, ASHMEM_NAME_PREFIX_LEN);
	asma->prot_mask = ASHMEM_PROT_MASK;
	file->private_data = asma;
	return 0;
}

static int ashmem_release(struct inode *inode, struct file *file)
{
	struct ashmem_area *asma = file->private_data;

	if (asma) {
		if (asma->file)
			fput(asma->file);
		kfree(asma);
	}
	return 0;
}

static loff_t ashmem_llseek(struct file *file, loff_t offset, int origin)
{
	struct ashmem_area *asma = file->private_data;
	loff_t ret;

	mutex_lock(&asma->lock);
	if (!asma->file || !asma->size) {
		ret = -EINVAL;
		goto out_unlock;
	}
	ret = vfs_llseek(asma->file, offset, origin);
	if (ret >= 0)
		file->f_pos = asma->file->f_pos;
out_unlock:
	mutex_unlock(&asma->lock);
	return ret;
}

static const struct file_operations ashmem_fops;

int ashmem_check_mmap_flags(struct file *file, vma_flags_t *vma_flags_ptr)
{
	struct ashmem_area *asma;
	unsigned long prot_mask;

	if (file->f_op != &ashmem_fops)
		return 0;

	asma = file->private_data;
	mutex_lock(&asma->lock);
	prot_mask = asma->prot_mask;
	mutex_unlock(&asma->lock);

	if ((vma_flags_test(vma_flags_ptr, VMA_READ_BIT) && !(prot_mask & PROT_READ)) ||
	    (vma_flags_test(vma_flags_ptr, VMA_WRITE_BIT) && !(prot_mask & PROT_WRITE)) ||
	    (vma_flags_test(vma_flags_ptr, VMA_EXEC_BIT) && !(prot_mask & PROT_EXEC)))
		return -EPERM;

	if (!(prot_mask & PROT_READ))
		vma_flags_clear(vma_flags_ptr, VMA_MAYREAD_BIT);
	if (!(prot_mask & PROT_WRITE))
		vma_flags_clear(vma_flags_ptr, VMA_MAYWRITE_BIT);
	if (!(prot_mask & PROT_EXEC))
		vma_flags_clear(vma_flags_ptr, VMA_MAYEXEC_BIT);

	return 0;
}

static int ashmem_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct ashmem_area *asma = file->private_data;
	int ret = 0;

	mutex_lock(&asma->lock);
	if (!asma->size) {
		ret = -EINVAL;
		goto out_unlock;
	}

	if ((vma->vm_flags & ~calc_vm_prot_bits(asma->prot_mask, 0)) &
	    calc_vm_prot_bits(ASHMEM_PROT_MASK, 0)) {
		ret = -EPERM;
		goto out_unlock;
	}

	if (!asma->file) {
		const char *name = ASHMEM_NAME_DEF;
		struct file *vmfile;

		if (asma->name[ASHMEM_NAME_PREFIX_LEN] != '\0')
			name = asma->name;

		vmfile = shmem_file_setup(name, asma->size, EMPTY_VMA_FLAGS);
		if (IS_ERR(vmfile)) {
			ret = PTR_ERR(vmfile);
			goto out_unlock;
		}
		vmfile->f_mode |= FMODE_LSEEK;
		asma->file = vmfile;
	}

	vma_set_file(vma, asma->file);
	ret = vfs_mmap(asma->file, vma);
out_unlock:
	mutex_unlock(&asma->lock);
	return ret;
}

static int set_name(struct ashmem_area *asma, void __user *name)
{
	char local_name[ASHMEM_NAME_LEN];
	int ret = 0;

	if (copy_from_user(local_name, name, ASHMEM_NAME_LEN))
		return -EFAULT;
	local_name[ASHMEM_NAME_LEN - 1] = '\0';

	mutex_lock(&asma->lock);
	if (asma->file) {
		ret = -EINVAL;
		goto out_unlock;
	}
	strscpy(asma->name + ASHMEM_NAME_PREFIX_LEN, local_name, ASHMEM_NAME_LEN);
out_unlock:
	mutex_unlock(&asma->lock);
	return ret;
}

static int get_name(struct ashmem_area *asma, void __user *name)
{
	char local_name[ASHMEM_NAME_LEN];

	mutex_lock(&asma->lock);
	if (asma->name[ASHMEM_NAME_PREFIX_LEN] != '\0')
		strscpy(local_name, asma->name + ASHMEM_NAME_PREFIX_LEN,
			ASHMEM_NAME_LEN);
	else
		strscpy(local_name, ASHMEM_NAME_DEF, ASHMEM_NAME_LEN);
	mutex_unlock(&asma->lock);

	if (copy_to_user(name, local_name, ASHMEM_NAME_LEN))
		return -EFAULT;
	return 0;
}

static int set_prot_mask(struct ashmem_area *asma, unsigned long prot)
{
	int ret = 0;

	mutex_lock(&asma->lock);
	if ((asma->prot_mask & prot) != prot)
		ret = -EINVAL;
	else
		asma->prot_mask = prot;
	mutex_unlock(&asma->lock);
	return ret;
}

static long ashmem_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct ashmem_area *asma = file->private_data;
	long ret = -ENOTTY;

	switch (cmd) {
	case ASHMEM_SET_NAME:
		ret = set_name(asma, (void __user *)arg);
		break;
	case ASHMEM_GET_NAME:
		ret = get_name(asma, (void __user *)arg);
		break;
	case ASHMEM_SET_SIZE:
		mutex_lock(&asma->lock);
		if (asma->file) {
			ret = -EINVAL;
		} else {
			asma->size = (size_t)arg;
			ret = 0;
		}
		mutex_unlock(&asma->lock);
		break;
	case ASHMEM_GET_SIZE:
		mutex_lock(&asma->lock);
		ret = (long)asma->size;
		mutex_unlock(&asma->lock);
		break;
	case ASHMEM_SET_PROT_MASK:
		ret = set_prot_mask(asma, arg);
		break;
	case ASHMEM_GET_PROT_MASK:
		mutex_lock(&asma->lock);
		ret = (long)asma->prot_mask;
		mutex_unlock(&asma->lock);
		break;
	case ASHMEM_PIN:
	case ASHMEM_UNPIN: {
		struct ashmem_pin pin;

		if (copy_from_user(&pin, (void __user *)arg, sizeof(pin)))
			return -EFAULT;
		ret = ASHMEM_NOT_PURGED;
		break;
	}
	case ASHMEM_GET_PIN_STATUS:
		ret = ASHMEM_IS_PINNED;
		break;
	case ASHMEM_PURGE_ALL_CACHES:
		ret = 0;
		break;
	case ASHMEM_GET_FILE_ID: {
		unsigned long id;

		mutex_lock(&asma->lock);
		if (!asma->file) {
			mutex_unlock(&asma->lock);
			return -EINVAL;
		}
		id = (unsigned long)file_inode(asma->file)->i_ino;
		mutex_unlock(&asma->lock);
		if (copy_to_user((void __user *)arg, &id, sizeof(id)))
			return -EFAULT;
		ret = 0;
		break;
	}
	}

	return ret;
}

#ifdef CONFIG_COMPAT
static long ashmem_compat_ioctl(struct file *file, unsigned int cmd,
				unsigned long arg)
{
	struct ashmem_area *asma = file->private_data;

	switch (cmd) {
	case COMPAT_ASHMEM_SET_SIZE:
		return ashmem_ioctl(file, ASHMEM_SET_SIZE, (compat_size_t)arg);
	case COMPAT_ASHMEM_SET_PROT_MASK:
		return ashmem_ioctl(file, ASHMEM_SET_PROT_MASK, (unsigned int)arg);
	case COMPAT_ASHMEM_GET_FILE_ID: {
		compat_ulong_t id;

		mutex_lock(&asma->lock);
		if (!asma->file) {
			mutex_unlock(&asma->lock);
			return -EINVAL;
		}
		id = (compat_ulong_t)file_inode(asma->file)->i_ino;
		mutex_unlock(&asma->lock);
		if (copy_to_user(compat_ptr(arg), &id, sizeof(id)))
			return -EFAULT;
		return 0;
	}
	default:
		return ashmem_ioctl(file, cmd, (unsigned long)compat_ptr(arg));
	}
}
#endif

static const struct file_operations ashmem_fops = {
	.owner = THIS_MODULE,
	.open = ashmem_open,
	.release = ashmem_release,
	.llseek = ashmem_llseek,
	.mmap = ashmem_mmap,
	.unlocked_ioctl = ashmem_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = ashmem_compat_ioctl,
#endif
};

static struct miscdevice ashmem_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "ashmem",
	.fops = &ashmem_fops,
};

static int __init ashmem_compat_init(void)
{
	return misc_register(&ashmem_misc);
}
device_initcall(ashmem_compat_init);

MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("Android ashmem compatibility driver");
