// SPDX-License-Identifier: GPL-2.0
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#define DEVICE_NAME "sbpipe"
#define DEVICE_COUNT 2
#define ATOMIC_WRITE_SIZE 64

static unsigned int capacity = 4096;
module_param(capacity, uint, 0444);
MODULE_PARM_DESC(capacity, "Buffer capacity per device in bytes (minimum 64)");

struct sbpipe_device {
    struct cdev cdev;
    dev_t devt;
    char *buffer;
    size_t read_pos;
    size_t write_pos;
    size_t used;
    unsigned int writers;
    struct mutex lock;
    wait_queue_head_t read_wait;
    wait_queue_head_t write_wait;
};

static dev_t first_devt;
static struct class *sbpipe_class;
static struct sbpipe_device devices[DEVICE_COUNT];
static bool devices_ready;

static int sbpipe_open(struct inode *inode, struct file *filp)
{
    struct sbpipe_device *dev;
    int ret;

    /* A node may be visible before registration of both devices succeeds. */
    if (!smp_load_acquire(&devices_ready))
        return -ENODEV;

    dev = container_of(inode->i_cdev, struct sbpipe_device, cdev);
    ret = stream_open(inode, filp);
    if (ret)
        return ret;

    filp->private_data = dev;
    if (filp->f_mode & FMODE_WRITE) {
        mutex_lock(&dev->lock);
        WRITE_ONCE(dev->writers, dev->writers + 1);
        mutex_unlock(&dev->lock);
    }

    return 0;
}

static int sbpipe_release(struct inode *inode, struct file *filp)
{
    struct sbpipe_device *dev = filp->private_data;
    bool last_writer;

    if (!(filp->f_mode & FMODE_WRITE))
        return 0;

    mutex_lock(&dev->lock);
    WRITE_ONCE(dev->writers, dev->writers - 1);
    last_writer = dev->writers == 0;
    mutex_unlock(&dev->lock);

    if (last_writer)
        wake_up_interruptible(&dev->read_wait);

    return 0;
}

static ssize_t sbpipe_read(struct file *filp, char __user *buf,
                           size_t count, loff_t *ppos)
{
    struct sbpipe_device *dev = filp->private_data;
    size_t bytes, first;
    int ret;

    if (!count)
        return 0;

    for (;;) {
        mutex_lock(&dev->lock);
        if (dev->used)
            break;

        if (!dev->writers) {
            mutex_unlock(&dev->lock);
            return 0;
        }
        mutex_unlock(&dev->lock);

        if (filp->f_flags & O_NONBLOCK)
            return -EAGAIN;

        ret = wait_event_interruptible(dev->read_wait,
                                      READ_ONCE(dev->used) ||
                                      !READ_ONCE(dev->writers));
        if (ret)
            return ret;
    }

    bytes = min(count, dev->used);
    first = min(bytes, capacity - dev->read_pos);

    /* Consume data only after both parts of the user copy succeed. */
    if (copy_to_user(buf, dev->buffer + dev->read_pos, first) ||
        (bytes > first &&
         copy_to_user(buf + first, dev->buffer, bytes - first))) {
        mutex_unlock(&dev->lock);
        return -EFAULT;
    }

    dev->read_pos = (dev->read_pos + bytes) % capacity;
    WRITE_ONCE(dev->used, dev->used - bytes);
    mutex_unlock(&dev->lock);

    wake_up_interruptible(&dev->write_wait);
    return bytes;
}

static ssize_t sbpipe_write(struct file *filp, const char __user *buf,
                            size_t count, loff_t *ppos)
{
    struct sbpipe_device *dev = filp->private_data;
    char *staging;
    size_t needed, bytes, first;
    ssize_t ret;

    if (!count)
        return 0;

    needed = count <= ATOMIC_WRITE_SIZE ? count : 1;
    for (;;) {
        mutex_lock(&dev->lock);
        if (capacity - dev->used >= needed)
            break;
        mutex_unlock(&dev->lock);

        if (filp->f_flags & O_NONBLOCK)
            return -EAGAIN;

        ret = wait_event_interruptible(dev->write_wait,
                                      capacity - READ_ONCE(dev->used) >= needed);
        if (ret)
            return ret;
    }

    bytes = min(count, capacity - dev->used);
    staging = kvmalloc(bytes, GFP_KERNEL);
    if (!staging) {
        ret = -ENOMEM;
        goto unlock;
    }

    /* A failed user copy must leave the ring buffer untouched. */
    if (copy_from_user(staging, buf, bytes)) {
        ret = -EFAULT;
        goto free_staging;
    }

    first = min(bytes, capacity - dev->write_pos);
    memcpy(dev->buffer + dev->write_pos, staging, first);
    if (bytes > first)
        memcpy(dev->buffer, staging + first, bytes - first);

    dev->write_pos = (dev->write_pos + bytes) % capacity;
    WRITE_ONCE(dev->used, dev->used + bytes);
    ret = bytes;

free_staging:
    kvfree(staging);
unlock:
    mutex_unlock(&dev->lock);
    if (ret > 0)
        wake_up_interruptible(&dev->read_wait);

    return ret;
}

static __poll_t sbpipe_poll(struct file *filp, poll_table *wait)
{
    struct sbpipe_device *dev = filp->private_data;
    __poll_t mask = 0;

    poll_wait(filp, &dev->read_wait, wait);
    poll_wait(filp, &dev->write_wait, wait);

    mutex_lock(&dev->lock);
    if (dev->used)
        mask |= EPOLLIN | EPOLLRDNORM;
    if (dev->used < capacity)
        mask |= EPOLLOUT | EPOLLWRNORM;
    mutex_unlock(&dev->lock);

    return mask;
}

static const struct file_operations sbpipe_fops = {
    .owner = THIS_MODULE,
    .open = sbpipe_open,
    .release = sbpipe_release,
    .read = sbpipe_read,
    .write = sbpipe_write,
    .poll = sbpipe_poll,
};

static void sbpipe_remove_devices(int count)
{
    struct sbpipe_device *dev;

    while (count > 0) {
        dev = &devices[--count];
        device_destroy(sbpipe_class, dev->devt);
        cdev_del(&dev->cdev);
        kvfree(dev->buffer);
    }
}

static int __init sbpipe_init(void)
{
    struct sbpipe_device *dev;
    struct device *node;
    int ret, i;

    if (capacity < ATOMIC_WRITE_SIZE) {
        pr_err("sbpipe: capacity must be at least %u bytes\n",
               ATOMIC_WRITE_SIZE);
        return -EINVAL;
    }

    ret = alloc_chrdev_region(&first_devt, 0, DEVICE_COUNT, DEVICE_NAME);
    if (ret)
        return ret;

    sbpipe_class = class_create(DEVICE_NAME);
    if (IS_ERR(sbpipe_class)) {
        ret = PTR_ERR(sbpipe_class);
        goto unregister_region;
    }

    for (i = 0; i < DEVICE_COUNT; i++) {
        dev = &devices[i];
        dev->devt = first_devt + i;
        dev->buffer = kvzalloc(capacity, GFP_KERNEL);
        if (!dev->buffer) {
            ret = -ENOMEM;
            goto remove_devices;
        }

        mutex_init(&dev->lock);
        init_waitqueue_head(&dev->read_wait);
        init_waitqueue_head(&dev->write_wait);
        cdev_init(&dev->cdev, &sbpipe_fops);
        dev->cdev.owner = THIS_MODULE;

        ret = cdev_add(&dev->cdev, dev->devt, 1);
        if (ret)
            goto free_buffer;

        node = device_create(sbpipe_class, NULL, dev->devt, NULL,
                             DEVICE_NAME "%d", i);
        if (IS_ERR(node)) {
            ret = PTR_ERR(node);
            goto del_cdev;
        }
    }

    smp_store_release(&devices_ready, true);
    pr_info("sbpipe: registered %d devices, capacity=%u, major=%u\n",
            DEVICE_COUNT, capacity, MAJOR(first_devt));
    return 0;

del_cdev:
    cdev_del(&dev->cdev);
free_buffer:
    kvfree(dev->buffer);
remove_devices:
    sbpipe_remove_devices(i);
    class_destroy(sbpipe_class);
unregister_region:
    unregister_chrdev_region(first_devt, DEVICE_COUNT);
    return ret;
}

static void __exit sbpipe_exit(void)
{
    sbpipe_remove_devices(DEVICE_COUNT);
    class_destroy(sbpipe_class);
    unregister_chrdev_region(first_devt, DEVICE_COUNT);
    pr_info("sbpipe: unregistered both devices\n");
}

module_init(sbpipe_init);
module_exit(sbpipe_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Two independent FIFO character devices");
