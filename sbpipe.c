// SPDX-License-Identifier: GPL-2.0
/*
 * sbpipe - Concurrent pipe-like character device driver
 *
 * Developed from simplebuf.c (Lab 5 - Modern Character Driver).
 * Provides two independent stream devices (/dev/sbpipe0 and /dev/sbpipe1),
 * each backed by a per-device ring buffer protected by a per-device mutex
 * and synchronized with separate read/write wait queues.
 */

#include <linux/module.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/version.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/uaccess.h>
#include <linux/errno.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include <linux/sched/signal.h>
#include <linux/poll.h>
#include <linux/minmax.h>

#define DEVICE_NAME         "sbpipe"
#define SBPIPE_NUM_DEVS     2
#define SBPIPE_DEFAULT_CAP  4096U
#define SBPIPE_MAX_CAP      (16U * 1024U * 1024U)
#define SBPIPE_ATOMIC_WRITE 64U

static unsigned int capacity = SBPIPE_DEFAULT_CAP;
module_param(capacity, uint, 0444);
MODULE_PARM_DESC(capacity, "Ring buffer capacity in bytes per device (default: 4096)");

struct sbpipe_device {
	struct cdev cdev;
	dev_t devt;
	int id;

	u8 *buf;
	size_t capacity;
	size_t head;
	size_t tail;
	size_t count;

	unsigned int readers;
	unsigned int writers;

	struct mutex lock;
	wait_queue_head_t read_wq;
	wait_queue_head_t write_wq;
};

static dev_t first_dev;
static struct class *sbpipe_class;
static struct sbpipe_device sbpipe_devs[SBPIPE_NUM_DEVS];

#ifdef SBPIPE_BUG_NO_LOCK
/*
 * Intentional bug mode (compile with BUG_NO_LOCK=1) to verify that the
 * test suite catches real concurrency defects when locking is omitted.
 */
static inline int sbpipe_lock_interruptible(struct sbpipe_device *dev)
{
	return 0;
}

static inline void sbpipe_lock(struct sbpipe_device *dev)
{
}

static inline void sbpipe_unlock(struct sbpipe_device *dev)
{
}
#else
static inline int sbpipe_lock_interruptible(struct sbpipe_device *dev)
{
	return mutex_lock_interruptible(&dev->lock);
}

static inline void sbpipe_lock(struct sbpipe_device *dev)
{
	mutex_lock(&dev->lock);
}

static inline void sbpipe_unlock(struct sbpipe_device *dev)
{
	mutex_unlock(&dev->lock);
}
#endif

static int sbpipe_open(struct inode *inode, struct file *filp)
{
	struct sbpipe_device *dev;
	int ret;

	ret = stream_open(inode, filp);
	if (ret)
		return ret;

	dev = container_of(inode->i_cdev, struct sbpipe_device, cdev);
	filp->private_data = dev;

	if (mutex_lock_interruptible(&dev->lock))
		return -ERESTARTSYS;

	if (filp->f_mode & FMODE_READ)
		dev->readers++;
	if (filp->f_mode & FMODE_WRITE)
		dev->writers++;

	mutex_unlock(&dev->lock);
	return 0;
}

static int sbpipe_release(struct inode *inode, struct file *filp)
{
	struct sbpipe_device *dev = filp->private_data;
	bool wake_eof = false;

	mutex_lock(&dev->lock);

	if ((filp->f_mode & FMODE_READ) && dev->readers > 0)
		dev->readers--;
	if ((filp->f_mode & FMODE_WRITE) && dev->writers > 0) {
		dev->writers--;
		if (dev->writers == 0)
			wake_eof = true;
	}

	mutex_unlock(&dev->lock);

	if (wake_eof)
		wake_up_interruptible_all(&dev->read_wq);

	return 0;
}

static ssize_t sbpipe_read(struct file *filp, char __user *buf,
			   size_t len, loff_t *ppos)
{
	struct sbpipe_device *dev = filp->private_data;
	size_t to_read, first, second;
	size_t tail_snap;

	if (len == 0)
		return 0;

	if (!access_ok(buf, len))
		return -EFAULT;

	if (sbpipe_lock_interruptible(dev))
		return -ERESTARTSYS;

	while (dev->count == 0) {
		DEFINE_WAIT(wait);

		if (dev->writers == 0) {
			sbpipe_unlock(dev);
			return 0; /* EOF */
		}

		if (filp->f_flags & O_NONBLOCK) {
			sbpipe_unlock(dev);
			return -EAGAIN;
		}

		/*
		 * Register on read_wq BEFORE releasing dev->lock to prevent
		 * lost wakeups, then release lock before calling schedule().
		 */
		prepare_to_wait(&dev->read_wq, &wait, TASK_INTERRUPTIBLE);
		sbpipe_unlock(dev);

		if (!signal_pending(current))
			schedule();

		finish_wait(&dev->read_wq, &wait);

		if (signal_pending(current))
			return -ERESTARTSYS;

		if (sbpipe_lock_interruptible(dev))
			return -ERESTARTSYS;
	}

	tail_snap = dev->tail;
	to_read = min(len, dev->count);
#ifdef SBPIPE_BUG_NO_LOCK
	/* Keep kernel memory accesses in-bounds even if races corrupt count/tail */
	tail_snap %= dev->capacity;
	if (to_read > dev->capacity)
		to_read = dev->capacity;
#endif

	first = min(to_read, dev->capacity - tail_snap);
	second = to_read - first;

	/*
	 * Copy to user space BEFORE mutating ring buffer indices/count so that
	 * any -EFAULT leaves the buffer state completely unchanged.
	 */
	if (copy_to_user(buf, dev->buf + tail_snap, first)) {
		sbpipe_unlock(dev);
		return -EFAULT;
	}

	if (second > 0 && copy_to_user(buf + first, dev->buf, second)) {
		sbpipe_unlock(dev);
		return -EFAULT;
	}

	dev->tail = (tail_snap + to_read) % dev->capacity;
#ifdef SBPIPE_BUG_NO_LOCK
	if (dev->count >= to_read)
		dev->count -= to_read;
	else
		dev->count = 0;
#else
	dev->count -= to_read;
#endif

	sbpipe_unlock(dev);
	wake_up_interruptible_all(&dev->write_wq);

	return (ssize_t)to_read;
}

static ssize_t sbpipe_write(struct file *filp, const char __user *buf,
			    size_t len, loff_t *ppos)
{
	struct sbpipe_device *dev = filp->private_data;
	size_t need, free_space, to_write, first, second;
	size_t head_snap;

	if (len == 0)
		return 0;

	if (!access_ok(buf, len))
		return -EFAULT;

	/*
	 * Atomic write guarantee: any write of up to 64 bytes (when capacity
	 * permits) must fit completely in a single contiguous critical section
	 * without interleaving with other writers.
	 */
	need = (len <= SBPIPE_ATOMIC_WRITE && len <= dev->capacity) ? len : 1;

	if (sbpipe_lock_interruptible(dev))
		return -ERESTARTSYS;

	while (dev->capacity - dev->count < need) {
		DEFINE_WAIT(wait);

		if (filp->f_flags & O_NONBLOCK) {
			sbpipe_unlock(dev);
			return -EAGAIN;
		}

		/*
		 * Register on write_wq BEFORE releasing dev->lock to prevent
		 * lost wakeups, then release lock before calling schedule().
		 */
		prepare_to_wait(&dev->write_wq, &wait, TASK_INTERRUPTIBLE);
		sbpipe_unlock(dev);

		if (!signal_pending(current))
			schedule();

		finish_wait(&dev->write_wq, &wait);

		if (signal_pending(current))
			return -ERESTARTSYS;

		if (sbpipe_lock_interruptible(dev))
			return -ERESTARTSYS;
	}

	head_snap = dev->head;
#ifdef SBPIPE_BUG_NO_LOCK
	head_snap %= dev->capacity;
	free_space = (dev->count < dev->capacity) ? (dev->capacity - dev->count) : 0;
	if (free_space == 0)
		free_space = min(len, dev->capacity);
#else
	free_space = dev->capacity - dev->count;
#endif
	to_write = min(len, free_space);
	first = min(to_write, dev->capacity - head_snap);
	second = to_write - first;

	/*
	 * Write into the currently unused region starting at head_snap BEFORE
	 * advancing head/count so that any -EFAULT leaves buffer state unchanged.
	 */
	if (copy_from_user(dev->buf + head_snap, buf, first)) {
		sbpipe_unlock(dev);
		return -EFAULT;
	}

	if (second > 0 && copy_from_user(dev->buf, buf + first, second)) {
		sbpipe_unlock(dev);
		return -EFAULT;
	}

	dev->head = (head_snap + to_write) % dev->capacity;
#ifdef SBPIPE_BUG_NO_LOCK
	dev->count = min(dev->count + to_write, dev->capacity);
#else
	dev->count += to_write;
#endif

	sbpipe_unlock(dev);
	wake_up_interruptible_all(&dev->read_wq);

	return (ssize_t)to_write;
}

static __poll_t sbpipe_poll(struct file *filp, poll_table *wait)
{
	struct sbpipe_device *dev = filp->private_data;
	__poll_t mask = 0;

	poll_wait(filp, &dev->read_wq, wait);
	poll_wait(filp, &dev->write_wq, wait);

	sbpipe_lock(dev);
	if (dev->count > 0)
		mask |= EPOLLIN | EPOLLRDNORM;
	else if (dev->writers == 0)
		mask |= EPOLLHUP;

	if (dev->count < dev->capacity)
		mask |= EPOLLOUT | EPOLLWRNORM;
	sbpipe_unlock(dev);

	return mask;
}

static const struct file_operations sbpipe_fops = {
	.owner   = THIS_MODULE,
	.open    = sbpipe_open,
	.release = sbpipe_release,
	.read    = sbpipe_read,
	.write   = sbpipe_write,
	.poll    = sbpipe_poll,
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 12, 0)
	.llseek  = no_llseek,
#endif
};

static int __init sbpipe_init(void)
{
	struct device *dev_node;
	int i, ret;

	if (capacity == 0 || capacity > SBPIPE_MAX_CAP) {
		pr_err("sbpipe: invalid capacity=%u (valid range: 1..%u)\n",
		       capacity, SBPIPE_MAX_CAP);
		return -EINVAL;
	}

	ret = alloc_chrdev_region(&first_dev, 0, SBPIPE_NUM_DEVS, DEVICE_NAME);
	if (ret < 0) {
		pr_err("sbpipe: alloc_chrdev_region failed: %d\n", ret);
		return ret;
	}

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 4, 0)
	sbpipe_class = class_create(THIS_MODULE, DEVICE_NAME);
#else
	sbpipe_class = class_create(DEVICE_NAME);
#endif
	if (IS_ERR(sbpipe_class)) {
		ret = PTR_ERR(sbpipe_class);
		pr_err("sbpipe: class_create failed: %d\n", ret);
		goto err_region;
	}

	for (i = 0; i < SBPIPE_NUM_DEVS; i++) {
		struct sbpipe_device *dev = &sbpipe_devs[i];

		memset(dev, 0, sizeof(*dev));
		dev->id = i;
		dev->capacity = capacity;
		dev->devt = MKDEV(MAJOR(first_dev), i);

		dev->buf = kmalloc(dev->capacity, GFP_KERNEL);
		if (!dev->buf) {
			ret = -ENOMEM;
			goto err_devs;
		}

		mutex_init(&dev->lock);
		init_waitqueue_head(&dev->read_wq);
		init_waitqueue_head(&dev->write_wq);

		cdev_init(&dev->cdev, &sbpipe_fops);
		dev->cdev.owner = THIS_MODULE;
		ret = cdev_add(&dev->cdev, dev->devt, 1);
		if (ret < 0) {
			pr_err("sbpipe: cdev_add failed for sbpipe%d: %d\n", i, ret);
			mutex_destroy(&dev->lock);
			kfree(dev->buf);
			dev->buf = NULL;
			goto err_devs;
		}

		dev_node = device_create(sbpipe_class, NULL, dev->devt, NULL,
					 "sbpipe%d", i);
		if (IS_ERR(dev_node)) {
			ret = PTR_ERR(dev_node);
			pr_err("sbpipe: device_create failed for sbpipe%d: %d\n", i, ret);
			cdev_del(&dev->cdev);
			mutex_destroy(&dev->lock);
			kfree(dev->buf);
			dev->buf = NULL;
			goto err_devs;
		}
	}

#ifdef SBPIPE_BUG_NO_LOCK
	pr_info("sbpipe: built with SBPIPE_BUG_NO_LOCK (intentional lock-omission test mode)\n");
#endif
	pr_info("sbpipe: registered %d devices (major=%u, capacity=%u)\n",
		SBPIPE_NUM_DEVS, MAJOR(first_dev), capacity);
	return 0;

err_devs:
	while (--i >= 0) {
		device_destroy(sbpipe_class, sbpipe_devs[i].devt);
		cdev_del(&sbpipe_devs[i].cdev);
		mutex_destroy(&sbpipe_devs[i].lock);
		kfree(sbpipe_devs[i].buf);
		sbpipe_devs[i].buf = NULL;
	}
	class_destroy(sbpipe_class);
err_region:
	unregister_chrdev_region(first_dev, SBPIPE_NUM_DEVS);
	return ret;
}

static void __exit sbpipe_exit(void)
{
	int i;

	for (i = SBPIPE_NUM_DEVS - 1; i >= 0; i--) {
		device_destroy(sbpipe_class, sbpipe_devs[i].devt);
		cdev_del(&sbpipe_devs[i].cdev);
		mutex_destroy(&sbpipe_devs[i].lock);
		kfree(sbpipe_devs[i].buf);
		sbpipe_devs[i].buf = NULL;
	}

	class_destroy(sbpipe_class);
	unregister_chrdev_region(first_dev, SBPIPE_NUM_DEVS);
	pr_info("sbpipe: unregistered\n");
}

module_init(sbpipe_init);
module_exit(sbpipe_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("UET-VNU Student");
MODULE_DESCRIPTION("Concurrent pipe-like character device driver (sbpipe)");
