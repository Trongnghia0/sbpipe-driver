// SPDX-License-Identifier: GPL-2.0
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include <linux/poll.h>
#include <linux/uaccess.h>
#include <linux/minmax.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/version.h>

#define DEVICE_NAME        "sbpipe"
#define DEVICE_COUNT       2
#define SBPIPE_ATOMIC_SIZE 64

static unsigned int capacity = 4096;
module_param(capacity, uint, 0444);
MODULE_PARM_DESC(capacity, "Ring buffer capacity in bytes per device (default: 4096)");

struct sbpipe_device {
	struct cdev cdev;
	dev_t devt;

	/* Ring buffer: 0 <= count <= capacity, tail = (head + count) % capacity */
	char *buf;
	size_t capacity;
	size_t head;
	size_t tail;
	size_t count;

	/* Open file counters */
	unsigned int readers;
	unsigned int writers;

	/* Concurrency primitives */
	struct mutex lock;
	wait_queue_head_t read_wq;
	wait_queue_head_t write_wq;
};

static struct sbpipe_device sbdevs[DEVICE_COUNT];
static dev_t base_devt;
static struct class *sbclass;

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
		WRITE_ONCE(dev->writers, dev->writers + 1);

	mutex_unlock(&dev->lock);
	return 0;
}

static int sbpipe_release(struct inode *inode, struct file *filp)
{
	struct sbpipe_device *dev = filp->private_data;
	bool wake_readers = false;

	mutex_lock(&dev->lock);

	if ((filp->f_mode & FMODE_READ) && dev->readers > 0)
		dev->readers--;
	if ((filp->f_mode & FMODE_WRITE) && dev->writers > 0) {
		WRITE_ONCE(dev->writers, dev->writers - 1);
		if (dev->writers == 0)
			wake_readers = true;
	}

	mutex_unlock(&dev->lock);

	if (wake_readers)
		wake_up_interruptible_all(&dev->read_wq);

	return 0;
}

static ssize_t sbpipe_read(struct file *filp, char __user *ubuf,
			   size_t len, loff_t *ppos)
{
	struct sbpipe_device *dev = filp->private_data;
	size_t to_read, first, second;

	if (len == 0)
		return 0;

	if (mutex_lock_interruptible(&dev->lock))
		return -ERESTARTSYS;

	while (dev->count == 0) {
		if (dev->writers == 0) {
			mutex_unlock(&dev->lock);
			return 0; /* EOF */
		}

		if (filp->f_flags & O_NONBLOCK) {
			mutex_unlock(&dev->lock);
			return -EAGAIN;
		}

		mutex_unlock(&dev->lock);

		if (wait_event_interruptible(dev->read_wq,
					     READ_ONCE(dev->count) > 0 ||
					     READ_ONCE(dev->writers) == 0))
			return -ERESTARTSYS;

		if (mutex_lock_interruptible(&dev->lock))
			return -ERESTARTSYS;
	}

	to_read = min_t(size_t, len, dev->count);
	first = min_t(size_t, to_read, dev->capacity - dev->head);
	second = to_read - first;

	/* Khong cap nhat head/count neu copy_to_user that bai -> buffer khong doi */
	if (copy_to_user(ubuf, dev->buf + dev->head, first)) {
		mutex_unlock(&dev->lock);
		return -EFAULT;
	}
	if (second > 0 && copy_to_user(ubuf + first, dev->buf, second)) {
		mutex_unlock(&dev->lock);
		return -EFAULT;
	}

	dev->head = (dev->head + to_read) % dev->capacity;
	WRITE_ONCE(dev->count, dev->count - to_read);

	mutex_unlock(&dev->lock);

	wake_up_interruptible_all(&dev->write_wq);
	return to_read;
}

static ssize_t sbpipe_write(struct file *filp, const char __user *ubuf,
			    size_t len, loff_t *ppos)
{
	struct sbpipe_device *dev = filp->private_data;
	bool atomic;
	size_t need, free_space, to_write, first, second;

	if (len == 0)
		return 0;

	/* Ghi <= 64 byte (va <= capacity) phai luu toan bo mot lan, khong xen ke */
	atomic = (len <= SBPIPE_ATOMIC_SIZE && len <= dev->capacity);
	need = atomic ? len : 1;

	if (mutex_lock_interruptible(&dev->lock))
		return -ERESTARTSYS;

	while (dev->capacity - dev->count < need) {
		if (filp->f_flags & O_NONBLOCK) {
			mutex_unlock(&dev->lock);
			return -EAGAIN;
		}

		mutex_unlock(&dev->lock);

		if (wait_event_interruptible(dev->write_wq,
					     dev->capacity - READ_ONCE(dev->count) >= need))
			return -ERESTARTSYS;

		if (mutex_lock_interruptible(&dev->lock))
			return -ERESTARTSYS;
	}

	free_space = dev->capacity - dev->count;
	to_write = min_t(size_t, len, free_space);
	first = min_t(size_t, to_write, dev->capacity - dev->tail);
	second = to_write - first;

	/* Khong cap nhat tail/count neu copy_from_user that bai -> buffer khong doi */
	if (copy_from_user(dev->buf + dev->tail, ubuf, first)) {
		mutex_unlock(&dev->lock);
		return -EFAULT;
	}
	if (second > 0 && copy_from_user(dev->buf, ubuf + first, second)) {
		mutex_unlock(&dev->lock);
		return -EFAULT;
	}

	dev->tail = (dev->tail + to_write) % dev->capacity;
	WRITE_ONCE(dev->count, dev->count + to_write);

	mutex_unlock(&dev->lock);

	wake_up_interruptible_all(&dev->read_wq);
	return to_write;
}

static __poll_t sbpipe_poll(struct file *filp, poll_table *wait)
{
	struct sbpipe_device *dev = filp->private_data;
	__poll_t mask = 0;

	poll_wait(filp, &dev->read_wq, wait);
	poll_wait(filp, &dev->write_wq, wait);

	mutex_lock(&dev->lock);
	if (dev->count > 0)
		mask |= EPOLLIN | EPOLLRDNORM;
	if (dev->writers == 0)
		mask |= EPOLLHUP;
	if (dev->count < dev->capacity)
		mask |= EPOLLOUT | EPOLLWRNORM;
	mutex_unlock(&dev->lock);

	return mask;
}

static const struct file_operations sbpipe_fops = {
	.owner   = THIS_MODULE,
	.open    = sbpipe_open,
	.release = sbpipe_release,
	.read    = sbpipe_read,
	.write   = sbpipe_write,
	.poll    = sbpipe_poll,
};

static int __init sbpipe_init(void)
{
	struct device *dev;
	int ret, i;

	if (capacity == 0) {
		pr_err("sbpipe: capacity must be greater than 0\n");
		return -EINVAL;
	}

	ret = alloc_chrdev_region(&base_devt, 0, DEVICE_COUNT, DEVICE_NAME);
	if (ret < 0)
		return ret;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
	sbclass = class_create(DEVICE_NAME);
#else
	sbclass = class_create(THIS_MODULE, DEVICE_NAME);
#endif
	if (IS_ERR(sbclass)) {
		ret = PTR_ERR(sbclass);
		goto err_region;
	}

	for (i = 0; i < DEVICE_COUNT; i++) {
		sbdevs[i].devt = MKDEV(MAJOR(base_devt), MINOR(base_devt) + i);
		sbdevs[i].capacity = capacity;
		sbdevs[i].head = 0;
		sbdevs[i].tail = 0;
		sbdevs[i].count = 0;
		sbdevs[i].readers = 0;
		sbdevs[i].writers = 0;
		mutex_init(&sbdevs[i].lock);
		init_waitqueue_head(&sbdevs[i].read_wq);
		init_waitqueue_head(&sbdevs[i].write_wq);

		sbdevs[i].buf = kzalloc(capacity, GFP_KERNEL);
		if (!sbdevs[i].buf) {
			ret = -ENOMEM;
			goto err_devices;
		}

		cdev_init(&sbdevs[i].cdev, &sbpipe_fops);
		sbdevs[i].cdev.owner = THIS_MODULE;
		ret = cdev_add(&sbdevs[i].cdev, sbdevs[i].devt, 1);
		if (ret < 0) {
			kfree(sbdevs[i].buf);
			sbdevs[i].buf = NULL;
			goto err_devices;
		}

		dev = device_create(sbclass, NULL, sbdevs[i].devt, NULL,
				    "%s%d", DEVICE_NAME, i);
		if (IS_ERR(dev)) {
			ret = PTR_ERR(dev);
			cdev_del(&sbdevs[i].cdev);
			kfree(sbdevs[i].buf);
			sbdevs[i].buf = NULL;
			goto err_devices;
		}
	}

	pr_info("sbpipe: registered %d devices (major=%u, minor=%u..%u, capacity=%u)\n",
		DEVICE_COUNT, MAJOR(base_devt),
		MINOR(base_devt), MINOR(base_devt) + DEVICE_COUNT - 1, capacity);
	return 0;

err_devices:
	while (--i >= 0) {
		device_destroy(sbclass, sbdevs[i].devt);
		cdev_del(&sbdevs[i].cdev);
		kfree(sbdevs[i].buf);
		sbdevs[i].buf = NULL;
	}
	class_destroy(sbclass);
err_region:
	unregister_chrdev_region(base_devt, DEVICE_COUNT);
	return ret;
}

static void __exit sbpipe_exit(void)
{
	int i;

	for (i = DEVICE_COUNT - 1; i >= 0; i--) {
		device_destroy(sbclass, sbdevs[i].devt);
		cdev_del(&sbdevs[i].cdev);
		kfree(sbdevs[i].buf);
		sbdevs[i].buf = NULL;
	}
	class_destroy(sbclass);
	unregister_chrdev_region(base_devt, DEVICE_COUNT);
	pr_info("sbpipe: unregistered %d devices\n", DEVICE_COUNT);
}

module_init(sbpipe_init);
module_exit(sbpipe_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Dang Trong Nghia");
MODULE_DESCRIPTION("sbpipe character device driver with lock, wait queue, O_NONBLOCK and poll");
