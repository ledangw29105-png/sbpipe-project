// SPDX-License-Identifier: GPL-2.0
/* Developed from Lab5/simplebuf_indep/simplebuf.c. */
#include <linux/module.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/uaccess.h>
#include <linux/errno.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include <linux/jiffies.h>
#include <linux/poll.h>

#define DEVICE_NAME  "sbpipe"
#define DEVICE_COUNT 2
#define ATOMIC_SIZE  64

static unsigned int capacity = 4096;
module_param(capacity, uint, 0444);
MODULE_PARM_DESC(capacity, "Ring buffer capacity in bytes (minimum 64)");

struct sbpipe_device {
	struct cdev cdev;
	dev_t devt;
	char *buffer;
	char *scratch; /* Staging area for all-or-nothing user copies. */
	size_t capacity;
	size_t head;
	size_t tail;
	size_t count;
	unsigned int writers;
	struct mutex lock;
	wait_queue_head_t read_queue;
	wait_queue_head_t write_queue;
};

static struct sbpipe_device devices[DEVICE_COUNT];
static dev_t first_dev;
static struct class *sbclass;

static int sbpipe_open(struct inode *inode, struct file *filp)
{
	struct sbpipe_device *dev;
	int ret;

	dev = container_of(inode->i_cdev, struct sbpipe_device, cdev);
	filp->private_data = dev;
	ret = stream_open(inode, filp);
	if (ret)
		return ret;

	if (filp->f_mode & FMODE_WRITE) {
		if (mutex_lock_interruptible(&dev->lock))
			return -ERESTARTSYS;
		WRITE_ONCE(dev->writers, dev->writers + 1);
		mutex_unlock(&dev->lock);
	}
	return 0;
}

static int sbpipe_release(struct inode *inode, struct file *filp)
{
	struct sbpipe_device *dev = filp->private_data;
	bool last_writer = false;

	if (filp->f_mode & FMODE_WRITE) {
		mutex_lock(&dev->lock);
		WRITE_ONCE(dev->writers, dev->writers - 1);
		last_writer = dev->writers == 0;
		mutex_unlock(&dev->lock);
		if (last_writer)
			wake_up_interruptible(&dev->read_queue);
	}
	return 0;
}

static ssize_t sbpipe_read(struct file *filp, char __user *buf,
			   size_t len, loff_t *ppos)
{
	struct sbpipe_device *dev = filp->private_data;
	size_t n, first;
	ssize_t ret;

	if (!len)
		return 0;
	if (mutex_lock_interruptible(&dev->lock))
		return -ERESTARTSYS;

	while (!dev->count) {
		if (!dev->writers) {
			ret = 0;
			goto out;
		}
		if (filp->f_flags & O_NONBLOCK) {
			ret = -EAGAIN;
			goto out;
		}
		/* INTENTIONAL BUG: sleep while holding mutex. */
		ret = wait_event_interruptible_timeout(
				dev->read_queue,
				READ_ONCE(dev->count) > 0 ||
				READ_ONCE(dev->writers) == 0,
				msecs_to_jiffies(1000));

		if (ret <= 0) {
			if (ret == 0)
				ret = -ETIMEDOUT;
			goto out;
		}
	}

	n = min(len, dev->count);
	first = min(n, dev->capacity - dev->tail);
	memcpy(dev->scratch, dev->buffer + dev->tail, first);
	memcpy(dev->scratch + first, dev->buffer, n - first);
	if (copy_to_user(buf, dev->scratch, n)) {
		ret = -EFAULT;
		goto out;
	}
	/* Commit only after the entire user copy succeeds. */
	dev->tail = (dev->tail + n) % dev->capacity;
	WRITE_ONCE(dev->count, dev->count - n);
	mutex_unlock(&dev->lock);
	wake_up_interruptible(&dev->write_queue);
	return n;
out:
	mutex_unlock(&dev->lock);
	return ret;
}

static ssize_t sbpipe_write(struct file *filp, const char __user *buf,
			    size_t len, loff_t *ppos)
{
	struct sbpipe_device *dev = filp->private_data;
	size_t n, first, needed;
	ssize_t ret;

	if (!len)
		return 0;
	needed = len <= ATOMIC_SIZE ? len : 1;
	if (mutex_lock_interruptible(&dev->lock))
		return -ERESTARTSYS;

	while (dev->capacity - dev->count < needed) {
		if (filp->f_flags & O_NONBLOCK) {
			ret = -EAGAIN;
			goto out;
		}
		mutex_unlock(&dev->lock);
		if (wait_event_interruptible(dev->write_queue,
				dev->capacity - READ_ONCE(dev->count) >= needed))
			return -ERESTARTSYS;
		if (mutex_lock_interruptible(&dev->lock))
			return -ERESTARTSYS;
	}

	n = min(len, dev->capacity - dev->count);
	if (copy_from_user(dev->scratch, buf, n)) {
		ret = -EFAULT;
		goto out;
	}
	first = min(n, dev->capacity - dev->head);
	memcpy(dev->buffer + dev->head, dev->scratch, first);
	memcpy(dev->buffer, dev->scratch + first, n - first);
	dev->head = (dev->head + n) % dev->capacity;
	WRITE_ONCE(dev->count, dev->count + n);
	mutex_unlock(&dev->lock);
	wake_up_interruptible(&dev->read_queue);
	return n;
out:
	mutex_unlock(&dev->lock);
	return ret;
}

static __poll_t sbpipe_poll(struct file *filp, poll_table *wait)
{
	struct sbpipe_device *dev = filp->private_data;
	__poll_t mask = 0;

	poll_wait(filp, &dev->read_queue, wait);
	poll_wait(filp, &dev->write_queue, wait);
	mutex_lock(&dev->lock);
	if (dev->count > 0)
		mask |= EPOLLIN | EPOLLRDNORM;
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
	int ret;
	int i;
	int added_cdevs = 0;
	int created_devs = 0;

	if (capacity < ATOMIC_SIZE)
		return -EINVAL;

	ret = alloc_chrdev_region(&first_dev, 0, DEVICE_COUNT, DEVICE_NAME);
	if (ret < 0)
		return ret;

	for (i = 0; i < DEVICE_COUNT; i++) {
		struct sbpipe_device *dev = &devices[i];

		dev->devt = MKDEV(MAJOR(first_dev), MINOR(first_dev) + i);
		dev->capacity = capacity;
		dev->head = 0;
		dev->tail = 0;
		dev->count = 0;
		dev->writers = 0;
		mutex_init(&dev->lock);
		init_waitqueue_head(&dev->read_queue);
		init_waitqueue_head(&dev->write_queue);
		dev->buffer = kvmalloc(capacity, GFP_KERNEL);
		dev->scratch = kvmalloc(capacity, GFP_KERNEL);
		if (!dev->buffer || !dev->scratch) {
			ret = -ENOMEM;
			goto err_buffers;
		}
	}

	for (i = 0; i < DEVICE_COUNT; i++) {
		cdev_init(&devices[i].cdev, &sbpipe_fops);
		devices[i].cdev.owner = THIS_MODULE;
		ret = cdev_add(&devices[i].cdev, devices[i].devt, 1);
		if (ret < 0)
			goto err_cdevs;
		added_cdevs++;
	}

	sbclass = class_create(DEVICE_NAME);
	if (IS_ERR(sbclass)) {
		ret = PTR_ERR(sbclass);
		goto err_cdevs;
	}

	for (i = 0; i < DEVICE_COUNT; i++) {
		struct device *dev;

		dev = device_create(sbclass, NULL, devices[i].devt, NULL,
				    "sbpipe%d", i);
		if (IS_ERR(dev)) {
			ret = PTR_ERR(dev);
			goto err_devs;
		}
		created_devs++;
		pr_info("sbpipe: registered sbpipe%d (major=%u, minor=%u)\n",
			i, MAJOR(devices[i].devt), MINOR(devices[i].devt));
	}
	return 0;

err_devs:
	for (i = created_devs - 1; i >= 0; i--)
		device_destroy(sbclass, devices[i].devt);
	class_destroy(sbclass);
err_cdevs:
	for (i = added_cdevs - 1; i >= 0; i--)
		cdev_del(&devices[i].cdev);
err_buffers:
	for (i = 0; i < DEVICE_COUNT; i++) {
		kvfree(devices[i].scratch);
		kvfree(devices[i].buffer);
	}
	unregister_chrdev_region(first_dev, DEVICE_COUNT);
	return ret;
}

static void __exit sbpipe_exit(void)
{
	int i;

	for (i = DEVICE_COUNT - 1; i >= 0; i--)
		device_destroy(sbclass, devices[i].devt);
	class_destroy(sbclass);
	for (i = DEVICE_COUNT - 1; i >= 0; i--) {
		cdev_del(&devices[i].cdev);
		kvfree(devices[i].scratch);
		kvfree(devices[i].buffer);
	}
	unregister_chrdev_region(first_dev, DEVICE_COUNT);
	pr_info("sbpipe: unregistered\n");
}

module_init(sbpipe_init);
module_exit(sbpipe_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("LDD Teaching Laboratory (original simplebuf)");
MODULE_DESCRIPTION("Independent sbpipe character devices with synchronized ring buffers");
